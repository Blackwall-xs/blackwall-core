// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/console_insn.h"
#include "blackwall/core/memory_hotspots.h"
#include "blackwall/kernel/guest_virtual_query.h"
#include "blackwall/kernel/xmem_dirty_watch.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#  include <windows.h>
#  include <immintrin.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#  if defined(_MSC_VER)
#    include <intrin.h>
#  elif defined(__GNUC__) || defined(__clang__)
#    include <cpuid.h>
#  endif
#endif

namespace blackwall::console_insn {

namespace {

uint32_t FieldLen(uint8_t len) {
    const uint32_t v = static_cast<uint32_t>(len & 63u);
    return v == 0u ? 64u : v;
}

std::optional<size_t> ModRmLength(const uint8_t* b, size_t avail) {
    if (avail < 1) return std::nullopt;
    const uint8_t modrm = b[0];
    const uint8_t md = modrm >> 6;
    const uint8_t rm = modrm & 7u;
    if (md == 3u) return 1u;

    size_t len = 1u;
    uint8_t base = rm;
    if (rm == 4u) {
        if (avail < 2) return std::nullopt;
        base = b[1] & 7u;
        len += 1u;
    }
    if (md == 0u && base == 5u) {
        len += 4u;
    } else if (md == 1u) {
        len += 1u;
    } else if (md == 2u) {
        len += 4u;
    }
    if (avail < len) return std::nullopt;
    return len;
}

std::atomic<uint64_t> g_emulated_count{0};
std::atomic<uint64_t> g_patched_count{0};
std::atomic<uint64_t> g_flush_skip_count{0};

// F75 (#221): how many bytes one exception may zero for a detected tight
// CLZERO loop. The default bounds one exception's work to 2 MiB; the ceiling
// is the pre-F75 hard bound, so a caller cannot ask for more than the
// emulator was ever willing to do in one go.
constexpr size_t kClzeroBatchDefault = 2u * 1024u * 1024u;
constexpr size_t kClzeroBatchCeiling = 2u * 1024u * 1024u * 1024u;
std::atomic<size_t> g_clzero_batch_limit{kClzeroBatchDefault};

// F75 (#221): the permission epoch every VirtualAlloc/VirtualProtect/VirtualFree
// the title routes through the HLE hooks - and every protection change the
// kernel memory manager makes itself - bumps lives in
// kernel/guest_virtual_query.h, so the VEH cache and the guest memory query
// cache observe one counter across every module of the process. These two
// counters record how the VEH cache answered its permission questions.
std::atomic<uint64_t> g_permission_cache_hits{0};
std::atomic<uint64_t> g_permission_cache_misses{0};

// The compare of a tight CLZERO loop, in either direction, REX.B and REX.R
// honoured: `39 /r` puts the line counter RAX in r/m, `3B /r` puts it in reg,
// and the other operand is the loop's end register. `cmp RAX, RAX` is not a
// loop. Returns the end register in CONTEXT order (0..15).
bool LoopCompare(const uint8_t* c, uint8_t* end_reg) {
    if (c[0] < 0x48u || c[0] > 0x4Fu) return false;  // REX.W required
    if (c[1] != 0x39u && c[1] != 0x3Bu) return false;
    const uint8_t modrm = c[2];
    if ((modrm >> 6) != 3u) return false;  // register operands only
    const uint8_t reg = static_cast<uint8_t>(((modrm >> 3) & 7u) | ((c[0] & 4u) != 0u ? 8u : 0u));
    const uint8_t rm = static_cast<uint8_t>((modrm & 7u) | ((c[0] & 1u) != 0u ? 8u : 0u));
    if (c[1] == 0x39u) {
        // cmp r/m64, r64: the counter RAX is r/m, the end register is reg.
        if (rm != 0u || reg == 0u) return false;
        *end_reg = reg;
    } else {
        // cmp r64, r/m64: the counter RAX is reg, the end register is r/m.
        if (reg != 0u || rm == 0u) return false;
        *end_reg = rm;
    }
    return true;
}

#if defined(_WIN32)
std::mutex g_veh_mutex;
std::mutex g_patch_mutex;
void* g_veh_handle = nullptr;

uintptr_t g_stub_pool = 0;
size_t g_stub_used = 0;
size_t g_stub_count = 0;
bool g_stub_table_registered = false;
constexpr size_t kStubPoolBytes = 64u * 1024u;
constexpr size_t kStubMaxEntries = 1024u;
constexpr size_t kStubTableOffset = kStubPoolBytes;
constexpr size_t kStubTableBytes = kStubMaxEntries * sizeof(RUNTIME_FUNCTION);
constexpr size_t kStubUnwindOffset = kStubTableOffset + kStubTableBytes;
constexpr size_t kStubAllocBytes = kStubUnwindOffset + 64u;

bool EncodeJumpRel32(uintptr_t from, uintptr_t to, uint8_t out_jmp[5]) {
    const int64_t diff = static_cast<int64_t>(to) - (static_cast<int64_t>(from) + 5ll);
    if (diff < INT32_MIN || diff > INT32_MAX) return false;
    const int32_t rel = static_cast<int32_t>(diff);
    out_jmp[0] = 0xE9u;
    std::memcpy(out_jmp + 1, &rel, 4);
    return true;
}

uintptr_t AllocNearStubPool(uintptr_t near_addr) {
    const uintptr_t base = near_addr & ~static_cast<uintptr_t>(0xFFFFu);
    for (uintptr_t d = 0x100000u; d < 0x70000000u; d += 0x100000u) {
        if (base > d) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(base - d), kStubAllocBytes,
                                   MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return reinterpret_cast<uintptr_t>(p);
        }
        if (base + d > base) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(base + d), kStubAllocBytes,
                                   MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return reinterpret_cast<uintptr_t>(p);
        }
    }
    return 0;
}

bool AtomicPatchCode(uintptr_t at, const uint8_t* expected, const uint8_t* patch, size_t n) {
    const uintptr_t off = at & 15u;
    if (off + n > 16u || n == 0 || n > 16u) return false;
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    uintptr_t word_addr = at & ~static_cast<uintptr_t>(15u);
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(word_addr), 16u, PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    bool done = false;
#if defined(_MSC_VER) && (defined(_M_X64) || defined(__x86_64__))
    alignas(16) int64_t cur[2] = {};
    std::memcpy(cur, reinterpret_cast<const void*>(word_addr), 16u);
    for (int tries = 0; tries < 8; ++tries) {
        uint8_t bytes[16] = {};
        std::memcpy(bytes, cur, 16u);
        if (std::memcmp(bytes + off, patch, n) == 0) {
            done = true;
            break;
        }
        if (std::memcmp(bytes + off, expected, n) != 0) {
            break;
        }
        std::memcpy(bytes + off, patch, n);
        int64_t next[2] = {};
        std::memcpy(next, bytes, 16u);
        if (_InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(word_addr),
                                            next[1], next[0], reinterpret_cast<long long*>(cur))) {
            done = true;
            break;
        }
    }
#else
    uint8_t* ptr = reinterpret_cast<uint8_t*>(at);
    if (std::memcmp(ptr, expected, n) == 0) {
        std::memcpy(ptr, patch, n);
        done = true;
    }
#endif
    VirtualProtect(reinterpret_cast<void*>(word_addr), 16u, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(word_addr), 16u);
    if (done) g_patched_count.fetch_add(1, std::memory_order_relaxed);
    return done;
}

bool TryPatchClzeroLoop(uintptr_t rip, const uint8_t* code12) {
    if ((rip & 15u) + 5u > 16u) return false;
    const uint8_t cmp[3] = {code12[7], code12[8], code12[9]};
    uint8_t cmp_end_reg = 0;
    if (!LoopCompare(cmp, &cmp_end_reg)) {
        return false;
    }
    (void)cmp_end_reg;
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    if (!g_stub_pool) {
        g_stub_pool = AllocNearStubPool(rip);
        g_stub_used = 0;
        g_stub_count = 0;
        g_stub_table_registered = false;
        if (g_stub_pool) {
            // One UNWIND_INFO shared by every stub: Version 1, prologue
            // `push rcx` at offset 1 (UWOP_PUSH_NONVOL rcx), physical pad slot
            // after the odd code count kept out of CountOfCodes.
            const uint8_t unwind_info[8] = {0x01, 0x01, 0x01, 0x00,
                                            0x01, 0x10, 0x00, 0x00};
            std::memcpy(reinterpret_cast<void*>(g_stub_pool + kStubUnwindOffset),
                        unwind_info, sizeof(unwind_info));
        }
    }
    if (!g_stub_pool) return false;
    if (g_stub_count >= kStubMaxEntries) return false;

    const uintptr_t stub = g_stub_pool + g_stub_used;
    uint8_t body[128] = {};
    size_t len = 0;
    auto push = [&](std::initializer_list<uint8_t> bs) {
        for (uint8_t b : bs) body[len++] = b;
    };
    push({0x51u, 0x48u, 0x89u, 0xC1u, 0x48u, 0x83u, 0xE1u, 0xC0u});  // push rcx; mov rcx, rax; and rcx, -64
    for (uint8_t k = 0; k < 8u; ++k) {
        push({0x48u, 0xC7u, 0x41u, static_cast<uint8_t>(k * 8u), 0u, 0u, 0u, 0u});
    }
    push({0x59u, 0x48u, 0x83u, 0xC0u, 0x40u});  // pop rcx; add rax, 0x40
    push({cmp[0], cmp[1], cmp[2]});             // cmp rax, <end_reg>
    const int8_t back = static_cast<int8_t>(-static_cast<int>(len + 2u));
    push({0x72u, static_cast<uint8_t>(back)});  // jb start
    uint8_t jmp_back[5] = {};
    if (!EncodeJumpRel32(stub + len, rip + 12u, jmp_back)) return false;
    for (uint8_t b : jmp_back) body[len++] = b;

    if (g_stub_used + len > kStubPoolBytes) return false;
    uint8_t jmp_to_stub[5] = {};
    if (!EncodeJumpRel32(rip, stub, jmp_to_stub)) return false;

    std::memcpy(reinterpret_cast<void*>(stub), body, len);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(stub), len);
    g_stub_used += (len + 15u) & ~static_cast<size_t>(15u);

    // Register the new stub with the OS unwinder as a dynamic function table
    // entry so SEH and stack dumps unwind through the stub frame instead of
    // treating it as a leaf function with no metadata.
    auto* table = reinterpret_cast<PRUNTIME_FUNCTION>(g_stub_pool + kStubTableOffset);
    table[g_stub_count].BeginAddress = static_cast<DWORD>(stub - g_stub_pool);
    table[g_stub_count].EndAddress = static_cast<DWORD>(stub - g_stub_pool) +
                                     static_cast<DWORD>(len);
    table[g_stub_count].UnwindData = static_cast<DWORD>(kStubUnwindOffset);
    ++g_stub_count;
    if (g_stub_table_registered) {
        RtlDeleteFunctionTable(table);
        g_stub_table_registered = false;
    }
    if (RtlAddFunctionTable(table, static_cast<DWORD>(g_stub_count),
                            static_cast<DWORD64>(g_stub_pool))) {
        g_stub_table_registered = true;
    }

    // Release g_patch_mutex temporarily? No, avoid deadlock by calling AtomicPatchCode-like body inline:
    uintptr_t word_addr = rip & ~static_cast<uintptr_t>(15u);
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(word_addr), 16u, PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    bool patched = false;
#if defined(_MSC_VER) && (defined(_M_X64) || defined(__x86_64__))
    const uintptr_t off = rip & 15u;
    alignas(16) int64_t cur[2] = {};
    std::memcpy(cur, reinterpret_cast<const void*>(word_addr), 16u);
    uint8_t bytes[16] = {};
    std::memcpy(bytes, cur, 16u);
    if (std::memcmp(bytes + off, code12, 5u) == 0) {
        std::memcpy(bytes + off, jmp_to_stub, 5u);
        int64_t next[2] = {};
        std::memcpy(next, bytes, 16u);
        patched = _InterlockedCompareExchange128(
            reinterpret_cast<volatile long long*>(word_addr),
            next[1], next[0], reinterpret_cast<long long*>(cur)) != 0;
    }
#endif
    VirtualProtect(reinterpret_cast<void*>(word_addr), 16u, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(word_addr), 16u);
    if (patched) g_patched_count.fetch_add(1, std::memory_order_relaxed);
    return patched;
}

// F75 (#221): one region's commit/protection answer, as VirtualQuery reports
// it, kept per thread so a tight CLZERO loop stopped by the VEH emulator does
// not pay a kernel round-trip per 64-byte line. Issue #697 wires the bounded
// 16-slot VirtualQueryRegionCache in front of the query: a thread that
// alternates between several regions hits one of the 16 cached answers instead
// of querying every line, and the least-recently-used slot is evicted past 16.
// The cache is thread-local, so it is also its own lock scope: no other thread
// reaches it, and the cache's caller-locked contract is met by construction.
// LockedVirtualQueryCache compares the process-wide permission epoch under its
// lock before every query and drops every slot when the epoch moved, so a
// cached answer cannot outlive a map, unmap or protection change.
struct PermissionRegion {
    uintptr_t base = 0;
    uintptr_t end = 0;  // exclusive
    bool committed = false;
    bool readable = false;
    bool writable = false;
};

Status VehPermissionBackend(void* /*ctx*/, uintptr_t va, VirtualRegionInfo* out) {
    MEMORY_BASIC_INFORMATION mbi{};
    {
        MemoryStallTimer timer(MemoryStallKind::VirtualQuery);
        if (VirtualQuery(reinterpret_cast<const void*>(va), &mbi, sizeof(mbi)) == 0) {
            return Status::Error(StatusCode::NotFound, "VirtualQuery found no region");
        }
    }
    out->base_address = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    out->region_size = static_cast<size_t>(mbi.RegionSize);
    out->state = mbi.State;
    out->protect = mbi.Protect;
    out->type = mbi.Type;
    out->allocation_base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
    out->allocation_protect = mbi.AllocationProtect;
    out->partition_id = mbi.PartitionId;
    return Status::Ok();
}

// One backend and one address space (the current process, ctx null) per thread.
thread_local LockedVirtualQueryCache t_permission_cache(&VehPermissionBackend);

bool QueryRegionPermissions(uintptr_t va, PermissionRegion* out) {
    VirtualRegionInfo info;
    bool hit = false;
    if (!t_permission_cache.Query(nullptr, va, &info, &hit).ok()) {
        return false;
    }
    if (hit) {
        g_permission_cache_hits.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_permission_cache_misses.fetch_add(1, std::memory_order_relaxed);
    }
    PermissionRegion region;
    region.base = info.base_address;
    region.end = info.base_address + info.region_size;
    region.committed = (info.state == MEM_COMMIT);
    const bool guarded = (info.protect & PAGE_GUARD) != 0;
    region.readable = region.committed && !guarded && (info.protect & PAGE_NOACCESS) == 0;
    // A copy-on-write view (PAGE_WRITECOPY / PAGE_EXECUTE_WRITECOPY) is a
    // writable page: the write makes a private copy instead of faulting, and
    // the HLE memory hooks hand such views to titles.
    region.writable = region.committed && !guarded &&
                      (info.protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE |
                                       PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0;
    *out = region;
    return true;
}

bool IsReadable(uintptr_t va, size_t bytes) {
    if (va + bytes < va) return false;
    PermissionRegion region;
    if (!QueryRegionPermissions(va, &region)) {
        return false;
    }
    if (!region.committed || !region.readable) return false;
    return region.end >= va + bytes;
}

bool WritableEnd(uintptr_t va, uintptr_t max_end, uintptr_t* out_end) {
    PermissionRegion region;
    if (!QueryRegionPermissions(va, &region)) {
        return false;
    }
    if (!region.committed || !region.writable) return false;
    *out_end = region.end < max_end ? region.end : max_end;
    return *out_end > va;
}

// CLZERO targeting a committed page that is readable but not writable: the
// write would fault on real hardware with an access violation, and the page's
// owner is entitled to see that fault. Watched XMem pages are protected
// read-only, and the dirty-page watch answers the write fault by marking the
// page dirty and making it writable for the retry. The VEH was entered for the
// illegal instruction instead, so raise the write access violation the
// instruction would have produced and let the exception chain answer it. When
// a handler answers, the raise returns and the caller retries its permission
// query. Issue #1066: a read-only page nobody watches is not handed a raised
// exception, because the raise would report kernelbase!RaiseException and the
// host VEH frame as the fault origin instead of the guest CLZERO RIP; the
// caller leaves that fault to continue search so the hardware fault unwinds
// from the CLZERO itself, exactly as on the console. Returns false when the
// page is not a committed read-only page or is not watched, so the caller
// leaves the fault alone.
bool RaiseClzeroWriteFault(uintptr_t address) {
    PermissionRegion region;
    if (!QueryRegionPermissions(address, &region)) {
        return false;
    }
    if (!region.committed || !region.readable || region.writable) {
        return false;
    }
    if (!XMemDirtyPageWatch::Instance().IsWatched(reinterpret_cast<const void*>(address))) {
        return false;
    }
    const ULONG_PTR arguments[2] = {1u /* write */, static_cast<ULONG_PTR>(address)};
    RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 2, arguments);
    return true;
}

uint32_t ComputeCmpFlags(uint64_t a, uint64_t b) {
    const uint64_t diff = a - b;
    uint32_t flags = 0;
    if (a < b) flags |= 0x0001u;                     // CF
    if (diff == 0) flags |= 0x0040u;                 // ZF
    if ((diff >> 63) & 1u) flags |= 0x0080u;         // SF
    if (((a ^ b) & (a ^ diff) & (1ull << 63)) != 0) flags |= 0x0800u;  // OF
    if (((a ^ b ^ diff) & 0x10u) != 0) flags |= 0x0010u;               // AF
    uint8_t lo = static_cast<uint8_t>(diff & 0xFFu);
    lo ^= lo >> 4;
    lo ^= lo >> 2;
    lo ^= lo >> 1;
    if ((lo & 1u) == 0u) flags |= 0x0004u;           // PF
    return flags;
}

LONG WINAPI ConsoleInsnVeh(PEXCEPTION_POINTERS info) {
    if (!info || !info->ExceptionRecord || !info->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    CONTEXT* ctx = info->ContextRecord;
#if defined(_M_X64) || defined(__x86_64__)
    // A CLWB or CLFLUSH aimed at an address this process never mapped - the
    // console GPU address space a title flushes between frames - raises an
    // access violation, not an illegal instruction. When the instruction at
    // Rip is a flush and the faulted address is memory that is not there,
    // the flush says nothing the host needs: step over it and let the run
    // continue. Everything else stays somebody else's fault.
    if (info->ExceptionRecord->ExceptionCode == STATUS_ACCESS_VIOLATION) {
        if (info->ExceptionRecord->NumberParameters < 2 ||
            info->ExceptionRecord->ExceptionInformation[0] != 0 /* read */) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const uintptr_t fault_rip = static_cast<uintptr_t>(ctx->Rip);
        if (!IsReadable(fault_rip, 1)) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        size_t fault_avail = 0;
        for (size_t n = 16; n >= 1; --n) {
            if (IsReadable(fault_rip, n)) {
                fault_avail = n;
                break;
            }
        }
        if (fault_avail == 0) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const auto flushed = Decode(reinterpret_cast<const uint8_t*>(fault_rip), fault_avail);
        if (!flushed.has_value() ||
            (flushed->kind != Kind::Clwb && flushed->kind != Kind::Clflush)) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const uint64_t fault_address = info->ExceptionRecord->ExceptionInformation[1];
        if (IsReadable(static_cast<uintptr_t>(fault_address), 1)) {
            // The flush aimed at memory that exists: a real fault, not ours.
            return EXCEPTION_CONTINUE_SEARCH;
        }
        ctx->Rip += static_cast<DWORD64>(flushed->length);
        g_flush_skip_count.fetch_add(1, std::memory_order_relaxed);
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (info->ExceptionRecord->ExceptionCode != STATUS_ILLEGAL_INSTRUCTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const uintptr_t rip = static_cast<uintptr_t>(ctx->Rip);
    if (!IsReadable(rip, 1)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    size_t avail = 0;
    for (size_t n = 16; n >= 1; --n) {
        if (IsReadable(rip, n)) {
            avail = n;
            break;
        }
    }
    if (avail == 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const auto decoded = Decode(reinterpret_cast<const uint8_t*>(rip), avail);
    if (!decoded.has_value() || decoded->kind == Kind::Ud2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    uint64_t* gprs[16] = {
        &ctx->Rax, &ctx->Rcx, &ctx->Rdx, &ctx->Rbx,
        &ctx->Rsp, &ctx->Rbp, &ctx->Rsi, &ctx->Rdi,
        &ctx->R8,  &ctx->R9,  &ctx->R10, &ctx->R11,
        &ctx->R12, &ctx->R13, &ctx->R14, &ctx->R15,
    };

    const uint8_t* code_ptr = reinterpret_cast<const uint8_t*>(rip);
    switch (decoded->kind) {
        case Kind::Clwb: {
            // A host without CLWB faults on every CLWB the title runs. The
            // site is patched in place to CLFLUSH - same length, same
            // operand - and the instruction is re-run, so the cache line is
            // still flushed the way the title meant it. When the patch does
            // not apply, or the host has CLWB after all, the instruction is
            // removed instead: host memory is cache coherent, and a skipped
            // flush loses nothing.
            if (decoded->length <= 16u && !HostHasClwb()) {
                const auto patch = ClwbToClflushPatch(code_ptr, avail);
                if (patch.has_value() &&
                    AtomicPatchCode(rip, code_ptr, patch->data(), decoded->length)) {
                    // Re-execute the site: the CLFLUSH runs natively, or
                    // faults once into the access-violation skip above when
                    // it was aimed at an unmapped console GPU address.
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
            if (decoded->length <= 16u) {
                uint8_t nops[16] = {};
                std::memset(nops, 0x90, decoded->length);
                AtomicPatchCode(rip, code_ptr, nops, decoded->length);
            }
            break;
        }
        case Kind::Monitorx:
        case Kind::Mwaitx: {
            if (decoded->length == 3u) {
                const uint8_t patch[3] = {
                    decoded->kind == Kind::Monitorx ? uint8_t{0x0Fu} : uint8_t{0xF3u},
                    decoded->kind == Kind::Monitorx ? uint8_t{0x1Fu} : uint8_t{0x90u},
                    decoded->kind == Kind::Monitorx ? uint8_t{0x00u} : uint8_t{0x90u},
                };
                AtomicPatchCode(rip, code_ptr, patch, 3u);
            }
            _mm_pause();
            break;
        }
        case Kind::Clzero: {
            const uintptr_t raw = decoded->addr_size_32
                                      ? static_cast<uintptr_t>(ctx->Rax & 0xFFFFFFFFull)
                                      : static_cast<uintptr_t>(ctx->Rax);
            const uintptr_t line = raw & ~static_cast<uintptr_t>(63u);
            uintptr_t w_end = 0;
            if (!WritableEnd(line, line + 64u, &w_end) || w_end < line + 64u) {
                // A watched or otherwise read-only page: hand the write fault
                // to the page's own handler, then emulate once it has made the
                // line writable.
                if (RaiseClzeroWriteFault(line) && WritableEnd(line, line + 64u, &w_end) &&
                    w_end >= line + 64u) {
                    std::memset(reinterpret_cast<void*>(line), 0, 64u);
                    break;
                }
                return EXCEPTION_CONTINUE_SEARCH;
            }
            std::memset(reinterpret_cast<void*>(line), 0, 64u);
            break;
        }
        case Kind::ClzeroLoop: {
            if (decoded->length == 12u) {
                TryPatchClzeroLoop(rip, code_ptr);
            }
            const uintptr_t start = static_cast<uintptr_t>(ctx->Rax);
            const uintptr_t end = static_cast<uintptr_t>(*gprs[decoded->reg & 15u]);
            const size_t wanted = (end > start) ? ((end - start + 63u) / 64u) : 1u;
            // F75 (#221): one exception zeroes the whole bounded contiguous
            // span up to the configurable batch limit instead of one line,
            // and the batch limit - not a fixed constant - decides how much
            // work a single exception may do.
            const size_t batch_passes = ClzeroBatchLimit() / 64u;
            const size_t hard_passes = kClzeroBatchCeiling / 64u;
            size_t passes = wanted < batch_passes ? wanted : batch_passes;
            if (passes > hard_passes) passes = hard_passes;
            if (passes == 0) passes = 1;
            const uintptr_t first = start & ~static_cast<uintptr_t>(63u);
            const uintptr_t stop = first + passes * 64u;
            if (stop < first) return EXCEPTION_CONTINUE_SEARCH;

            uintptr_t at = first;
            bool raised_write_fault = false;
            while (at < stop) {
                uintptr_t to = 0;
                if (!WritableEnd(at, stop, &to)) {
                    // A watched or read-only page inside the span: raise the
                    // write fault once so the page's own handler can answer
                    // it, then re-query. A page nobody answers for stops the
                    // pass at that boundary, the way the console's own CLZERO
                    // would.
                    if (!raised_write_fault && RaiseClzeroWriteFault(at)) {
                        raised_write_fault = true;
                        continue;
                    }
                    break;
                }
                std::memset(reinterpret_cast<void*>(at), 0, to - at);
                at = to;
            }
            const size_t done = (at - first) / 64u;
            if (done == 0) return EXCEPTION_CONTINUE_SEARCH;
            // The pass zeroed whole lines from `first = start & ~63`, so the
            // counter lands on the same in-line offset past them: a start that
            // is not 64-byte aligned keeps its phase instead of drifting by
            // the difference between `start` and `first`.
            ctx->Rax = first + (start - first) + static_cast<uint64_t>(done * 64u);
            if (done < wanted) {
                g_emulated_count.fetch_add(1, std::memory_order_relaxed);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            constexpr uint32_t kCmpMask = 0x08D5u;  // OF|SF|ZF|AF|PF|CF
            ctx->EFlags = (ctx->EFlags & ~kCmpMask) | ComputeCmpFlags(ctx->Rax, static_cast<uint64_t>(end));
            break;
        }
        case Kind::Rdpru: {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            const uint64_t v = (static_cast<uint32_t>(ctx->Rcx) <= 1u) ? static_cast<uint64_t>(qpc.QuadPart) : 0ull;
            ctx->Rax = v & 0xFFFFFFFFull;
            ctx->Rdx = v >> 32;
            break;
        }
        case Kind::Rdpid: {
            *gprs[decoded->reg & 15u] = static_cast<uint64_t>(GetCurrentProcessorNumber());
            break;
        }
        case Kind::Extrq: {
            M128A* xmms = ctx->FltSave.XmmRegisters;
            uint8_t flen = decoded->len;
            uint8_t fidx = decoded->idx;
            if (decoded->has_src) {
                const uint64_t ctrl = xmms[decoded->src & 15u].Low;
                flen = static_cast<uint8_t>(ctrl & 0xFFu);
                fidx = static_cast<uint8_t>((ctrl >> 8) & 0xFFu);
            }
            M128A& d = xmms[decoded->dst & 15u];
            d.Low = EvalExtrq(d.Low, flen, fidx);
            d.High = 0;
            break;
        }
        case Kind::Insertq: {
            M128A* xmms = ctx->FltSave.XmmRegisters;
            const M128A s = xmms[decoded->src & 15u];
            uint8_t flen = decoded->len;
            uint8_t fidx = decoded->idx;
            if (decoded->has_src) {
                flen = static_cast<uint8_t>(static_cast<uint64_t>(s.High) & 0xFFu);
                fidx = static_cast<uint8_t>((static_cast<uint64_t>(s.High) >> 8) & 0xFFu);
            }
            M128A& d = xmms[decoded->dst & 15u];
            d.Low = EvalInsertq(d.Low, s.Low, flen, fidx);
            d.High = 0;
            break;
        }
        case Kind::Ud2:
            return EXCEPTION_CONTINUE_SEARCH;
    }

    ctx->Rip += static_cast<DWORD64>(decoded->length);
    g_emulated_count.fetch_add(1, std::memory_order_relaxed);
    return EXCEPTION_CONTINUE_EXECUTION;
#else
    return EXCEPTION_CONTINUE_SEARCH;
#endif
}
#endif

}  // namespace

bool PatchClzeroLoopForTest(uintptr_t rip, const uint8_t* code12) {
#if defined(_WIN32)
    return TryPatchClzeroLoop(rip, code12);
#else
    (void)rip;
    (void)code12;
    return false;
#endif
}

// The linear address a flush instruction targets, from the instruction bytes
// and the faulting thread's registers. Only the forms console code emits are
// evaluated: base [+ index*scale] [+ disp], and the RIP-relative form. A
// segmented or 16-bit-addressed flush cannot be evaluated and answers null;
// the VEH then leaves the fault alone instead of guessing.
std::optional<uint64_t> FlushTarget(const uint8_t* code, size_t avail,
                                    uint64_t* const* gprs, uintptr_t next_rip) {
    if (!code || avail < 3) return std::nullopt;
    size_t i = 0;
    uint8_t rex = 0;
    while (i < avail) {
        const uint8_t b = code[i];
        if (b == 0x66u || b == 0x67u || b == 0xF2u || b == 0xF3u) {
            ++i;
        } else if (b == 0x2Eu || b == 0x3Eu || b == 0x26u || b == 0x36u || b == 0x64u ||
                   b == 0x65u) {
            // Segmented flushes are not evaluated.
            return std::nullopt;
        } else if (b >= 0x40u && b <= 0x4Fu) {
            rex = b;
            ++i;
        } else {
            break;
        }
    }
    if (i + 3 > avail || code[i] != 0x0Fu || code[i + 1] != 0xAEu) return std::nullopt;
    const uint8_t modrm = code[i + 2];
    const uint8_t md = modrm >> 6;
    const uint8_t rm = (modrm & 7u) | ((rex & 1u) << 3);
    if (md == 3u) return std::nullopt;  // register form: a fence, not a flush

    int64_t disp = 0;
    uint64_t address = 0;
    if (rm == 4u) {
        // SIB byte follows.
        if (i + 4 > avail) return std::nullopt;
        const uint8_t sib = code[i + 3];
        const uint8_t scale = static_cast<uint8_t>(1u << (sib >> 6));
        // REX.X is bit 3 of the index register number. With REX.X clear,
        // index field 4 names no index at all (RSP cannot be an index); with
        // REX.X set the same field is register 12, R12, which is a live index.
        // Index field 0 is RAX and is a live index too, so the check is on the
        // full register number rather than the raw field.
        const uint8_t index = static_cast<uint8_t>(((sib >> 3) & 7u) | ((rex & 2u) ? 8u : 0u));
        const uint8_t base = (sib & 7u) | ((rex & 1u) << 3);
        if (base == 5u && md == 0u) {
            // disp32 with no base.
            if (i + 8 > avail) return std::nullopt;
            int32_t d32 = 0;
            std::memcpy(&d32, code + i + 4, sizeof(d32));
            disp = d32;
        } else {
            address = *gprs[base];
            if (md == 1u) {
                if (i + 5 > avail) return std::nullopt;
                disp = static_cast<int8_t>(code[i + 4]);
            } else if (md == 2u) {
                if (i + 8 > avail) return std::nullopt;
                int32_t d32 = 0;
                std::memcpy(&d32, code + i + 4, sizeof(d32));
                disp = d32;
            }
            if (index != 4u) {
                address += *gprs[index] * scale;
            }
        }
    } else if (md == 0u && rm == 5u) {
        // RIP-relative: the displacement counts from the next instruction.
        if (i + 7 > avail) return std::nullopt;
        int32_t d32 = 0;
        std::memcpy(&d32, code + i + 3, sizeof(d32));
        disp = d32;
        address = static_cast<uint64_t>(next_rip);
    } else {
        address = *gprs[rm];
        if (md == 1u) {
            if (i + 4 > avail) return std::nullopt;
            disp = static_cast<int8_t>(code[i + 3]);
        } else if (md == 2u) {
            if (i + 7 > avail) return std::nullopt;
            int32_t d32 = 0;
            std::memcpy(&d32, code + i + 3, sizeof(d32));
            disp = d32;
        }
    }
    return static_cast<uint64_t>(static_cast<int64_t>(address) + disp);
}

uint64_t EvalExtrq(uint64_t value, uint8_t len, uint8_t idx) {
    const uint32_t flen = FieldLen(len);
    const uint32_t fidx = static_cast<uint32_t>(idx & 63u);
    const uint64_t shifted = (fidx >= 64u) ? 0ull : (value >> fidx);
    if (flen >= 64u) {
        return shifted;
    }
    return shifted & ((1ull << flen) - 1ull);
}

uint64_t EvalInsertq(uint64_t dst, uint64_t src, uint8_t len, uint8_t idx) {
    const uint32_t flen = FieldLen(len);
    const uint32_t fidx = static_cast<uint32_t>(idx & 63u);
    const uint64_t ones = (flen >= 64u) ? ~0ull : ((1ull << flen) - 1ull);
    const uint64_t mask = (fidx >= 64u) ? 0ull : (ones << fidx);
    const uint64_t bits = (fidx >= 64u) ? 0ull : ((src & ones) << fidx);
    return (dst & ~mask) | (bits & mask);
}

bool HostHasClwb() {
#if defined(_M_X64) || defined(__x86_64__)
    static const bool has = []() {
#if defined(_MSC_VER)
        int regs[4] = {};
        __cpuid(regs, 0);
        if (regs[0] < 7) {
            return false;
        }
        __cpuidex(regs, 7, 0);
        return (regs[1] & (1u << 24)) != 0;
#else
        unsigned int regs[4] = {};
        if (__get_cpuid_count(7, 0, &regs[0], &regs[1], &regs[2], &regs[3]) == 0) {
            return false;
        }
        return (regs[1] & (1u << 24)) != 0;
#endif
    }();
    return has;
#else
    return false;
#endif
}

std::optional<std::array<uint8_t, 16>> ClwbToClflushPatch(const uint8_t* code, size_t size) {
    const auto decoded = Decode(code, size);
    if (!decoded.has_value() || decoded->kind != Kind::Clwb || decoded->length == 0 ||
        decoded->length > 15 || decoded->modrm_offset >= decoded->length ||
        decoded->prefix_offset >= decoded->length) {
        return std::nullopt;
    }
    std::array<uint8_t, 16> patch{};
    std::memcpy(patch.data(), code, decoded->length);
    // 66 (the CLWB prefix) becomes 3E, an ignored legacy prefix, and the
    // ModRM register field moves from /6 (CLWB) to /7 (CLFLUSH). Same
    // length, same memory operand: the mask keeps the mod and rm fields and
    // replaces only the reg field.
    patch[decoded->prefix_offset] = 0x3Eu;
    patch[decoded->modrm_offset] =
        static_cast<uint8_t>((patch[decoded->modrm_offset] & 0xC7u) | (7u << 3));
    return patch;
}

std::optional<Decoded> Decode(const uint8_t* code, size_t size) {
    if (!code || size < 2) return std::nullopt;
    size_t i = 0;
    bool p66 = false;
    bool pf3 = false;
    bool p67 = false;
    uint8_t rep = 0;
    uint8_t rex = 0;
    size_t prefix66_pos = 0;

    while (i < size) {
        const uint8_t b = code[i];
        if (b == 0x66u) {
            p66 = true;
            rex = 0;
            prefix66_pos = i;
            ++i;
        } else if (b == 0xF2u) {
            rep = 0xF2u;
            rex = 0;
            ++i;
        } else if (b == 0xF3u) {
            pf3 = true;
            rep = 0xF3u;
            rex = 0;
            ++i;
        } else if (b == 0x67u) {
            p67 = true;
            rex = 0;
            ++i;
        } else if (b == 0x2Eu || b == 0x3Eu || b == 0x26u || b == 0x36u || b == 0x64u || b == 0x65u) {
            rex = 0;
            ++i;
        } else if (b >= 0x40u && b <= 0x4Fu) {
            rex = b;
            ++i;
        } else {
            break;
        }
    }

    if (i + 2 > size || code[i] != 0x0Fu) {
        return std::nullopt;
    }

    const uint8_t op2 = code[i + 1];
    const bool has_op3 = (i + 2 < size);
    const uint8_t op3 = has_op3 ? code[i + 2] : 0u;

    if (op2 == 0x01u && has_op3) {
        if (op3 == 0xFCu) {
            // The tight four-instruction CLZERO loop the console compilers
            // emit - `clzero; add rax, 0x40; cmp <counter>, <end>; jb <clzero>`
            // - with the compare in either direction (`39` counter in r/m,
            // `3B` counter in reg), REX.B and REX.R honoured, and the short
            // backward `jb` whose target is this very CLZERO. The back-edge
            // target pins the detected span to the loop's own four
            // instructions, so the emulated zeroing covers exactly what the
            // loop would have covered.
            if (!p67 && size >= i + 12 &&
                code[i + 3] == 0x48u && code[i + 4] == 0x83u && code[i + 5] == 0xC0u && code[i + 6] == 0x40u) {
                uint8_t end_reg = 0;
                // The back-edge may land on the faulting instruction's start
                // (prefix included, the byte the VEH reports as rip on the
                // fall-through pass) or on the CLZERO opcode itself, which is
                // where a loop whose back-edge targets the unprefixed opcode
                // re-enters; from the jump that opcode target is always -12,
                // whatever the prefix count. Both targets pin the same four
                // instructions; anything else is not this loop.
                const uint8_t rel8_insn = static_cast<uint8_t>(0u - static_cast<unsigned>(i + 12));
                if (LoopCompare(code + i + 7, &end_reg) && code[i + 10] == 0x72u &&
                    (code[i + 11] == rel8_insn || code[i + 11] == 0xF4u)) {
                    Decoded d{};
                    d.kind = Kind::ClzeroLoop;
                    d.length = i + 12;
                    d.reg = end_reg;
                    return d;
                }
            }
            Decoded d{};
            d.kind = Kind::Clzero;
            d.length = i + 3;
            d.addr_size_32 = p67;
            return d;
        }
        if (op3 == 0xFDu) {
            Decoded d{};
            d.kind = Kind::Rdpru;
            d.length = i + 3;
            return d;
        }
        if (op3 == 0xFAu) {
            Decoded d{};
            d.kind = Kind::Monitorx;
            d.length = i + 3;
            return d;
        }
        if (op3 == 0xFBu) {
            Decoded d{};
            d.kind = Kind::Mwaitx;
            d.length = i + 3;
            return d;
        }
    }

    if (op2 == 0x0Bu) {
        Decoded d{};
        d.kind = Kind::Ud2;
        d.length = i + 2;
        return d;
    }

    // SSE4a EXTRQ / INSERTQ (register operands only, ModRM mod == 3)
    if ((op2 == 0x78u || op2 == 0x79u) && has_op3 && (rep == 0xF2u || (rep == 0u && p66)) && ((op3 >> 6) == 3u)) {
        const uint8_t reg = static_cast<uint8_t>(((op3 >> 3) & 7u) | ((rex & 4u) << 1));
        const uint8_t rm = static_cast<uint8_t>((op3 & 7u) | ((rex & 1u) << 3));
        const bool is_insert = (rep == 0xF2u);
        if (op2 == 0x78u && !is_insert) {
            if (((op3 >> 3) & 7u) != 0u || i + 5 > size) return std::nullopt;
            Decoded d{};
            d.kind = Kind::Extrq;
            d.length = i + 5;
            d.dst = rm;
            d.has_src = false;
            d.len = code[i + 3];
            d.idx = code[i + 4];
            return d;
        }
        if (op2 == 0x79u && !is_insert) {
            Decoded d{};
            d.kind = Kind::Extrq;
            d.length = i + 3;
            d.dst = reg;
            d.src = rm;
            d.has_src = true;
            return d;
        }
        if (op2 == 0x78u && is_insert) {
            if (i + 5 > size) return std::nullopt;
            Decoded d{};
            d.kind = Kind::Insertq;
            d.length = i + 5;
            d.dst = reg;
            d.src = rm;
            d.has_src = false;
            d.len = code[i + 3];
            d.idx = code[i + 4];
            return d;
        }
        if (op2 == 0x79u && is_insert) {
            Decoded d{};
            d.kind = Kind::Insertq;
            d.length = i + 3;
            d.dst = reg;
            d.src = rm;
            d.has_src = true;
            return d;
        }
    }

    // CLWB: 66 0F AE /6 with memory operand
    if (op2 == 0xAEu && has_op3 && p66 && (((op3 >> 3) & 7u) == 6u) && ((op3 >> 6) != 3u)) {
        const auto mlen = ModRmLength(code + i + 2, size - (i + 2));
        if (!mlen.has_value()) return std::nullopt;
        Decoded d{};
        d.kind = Kind::Clwb;
        d.length = i + 2 + *mlen;
        d.prefix_offset = static_cast<uint8_t>(prefix66_pos);
        d.modrm_offset = static_cast<uint8_t>(i + 2);
        return d;
    }

    // CLFLUSH (0F AE /7) and CLFLUSHOPT (66 0F AE /7), memory operand only.
    // The register form (/7 with mod == 3) is SFENCE and belongs to nobody
    // here. A CLWB patched to CLFLUSH carries a 3E prefix instead of the 66,
    // which the prefix loop above already skips.
    if (op2 == 0xAEu && has_op3 && (((op3 >> 3) & 7u) == 7u) && ((op3 >> 6) != 3u)) {
        const auto mlen = ModRmLength(code + i + 2, size - (i + 2));
        if (!mlen.has_value()) return std::nullopt;
        Decoded d{};
        d.kind = Kind::Clflush;
        d.length = i + 2 + *mlen;
        if (p66) {
            d.prefix_offset = static_cast<uint8_t>(prefix66_pos);
        }
        d.modrm_offset = static_cast<uint8_t>(i + 2);
        return d;
    }

    // RDPID: F3 0F C7 /7 with register operand
    if (op2 == 0xC7u && has_op3 && pf3 && (((op3 >> 3) & 7u) == 7u) && ((op3 >> 6) == 3u)) {
        Decoded d{};
        d.kind = Kind::Rdpid;
        d.length = i + 3;
        d.reg = static_cast<uint8_t>((op3 & 7u) | ((rex & 1u) << 3));
        return d;
    }

    return std::nullopt;
}

bool InstallVectoredHandler() {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(g_veh_mutex);
    if (!g_veh_handle) {
        g_veh_handle = AddVectoredExceptionHandler(1u, &ConsoleInsnVeh);
    }
    return g_veh_handle != nullptr;
#else
    return false;
#endif
}

void RemoveVectoredHandler() {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(g_veh_mutex);
    if (g_veh_handle) {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
    {
        std::lock_guard<std::mutex> patch_lock(g_patch_mutex);
        if (g_stub_pool != 0) {
            auto* table =
                reinterpret_cast<PRUNTIME_FUNCTION>(g_stub_pool + kStubTableOffset);
            if (g_stub_table_registered) {
                RtlDeleteFunctionTable(table);
                g_stub_table_registered = false;
            }
            VirtualFree(reinterpret_cast<void*>(g_stub_pool), 0, MEM_RELEASE);
            g_stub_pool = 0;
            g_stub_used = 0;
            g_stub_count = 0;
        }
    }
#endif
}

uint64_t EmulatedInstructionCount() {
    return g_emulated_count.load(std::memory_order_relaxed);
}

uint64_t PatchedSiteCount() {
    return g_patched_count.load(std::memory_order_relaxed);
}

uint64_t FlushSkipCount() {
    return g_flush_skip_count.load(std::memory_order_relaxed);
}

void SetClzeroBatchLimit(size_t bytes) {
    size_t v = bytes;
    if (v < 64u) v = 64u;
    if (v > kClzeroBatchCeiling) v = kClzeroBatchCeiling;
    g_clzero_batch_limit.store(v, std::memory_order_release);
}

size_t ClzeroBatchLimit() {
    return g_clzero_batch_limit.load(std::memory_order_acquire);
}

void InvalidatePermissionCache() {
    // The epoch is process-wide, so one bump is seen by the VEH cache of every
    // thread and by the guest memory query cache in every shim module. On a
    // host with no VirtualQuery to answer it nothing holds a slot, and the
    // bump costs one atomic increment.
    BumpGuestPermissionEpoch();
}

uint64_t PermissionCacheHits() {
    return g_permission_cache_hits.load(std::memory_order_relaxed);
}

uint64_t PermissionCacheMisses() {
    return g_permission_cache_misses.load(std::memory_order_relaxed);
}

}  // namespace blackwall::console_insn
