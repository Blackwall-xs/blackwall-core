// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Zen 2 VEH contracts (issue #1012):
//
//   * FlushTarget's SIB index check is REX.X aware and full-width: index field
//     0 is RAX (a live index) and index field 4 with REX.X clear names no index
//     at all rather than RSP; with REX.X set the same field is R12;
//   * a PAGE_WRITECOPY or PAGE_EXECUTE_WRITECOPY view is writable, so a CLZERO
//     over a copy-on-write view is emulated instead of raising;
//   * a CLZERO loop whose start is not 64-byte aligned zeroes whole lines from
//     the aligned floor and leaves RAX at the loop's own in-line phase past the
//     lines it zeroed, matching what the console's loop would leave behind.

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "blackwall/loader/console_insn.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "sx_check.h"

namespace {

namespace ci = blackwall::console_insn;

// ---------------------------------------------------------------------------
// FlushTarget
// ---------------------------------------------------------------------------

void TestFlushTargetSibIndex() {
    uint64_t regs[16] = {};
    regs[0] = 0x1000;        // rax
    regs[4] = 0xDEAD0000;    // rsp: must never be read as a SIB index
    regs[12] = 0x3000;       // r12
    uint64_t* gprs[16] = {};
    for (int i = 0; i < 16; ++i) {
        gprs[i] = &regs[i];
    }

    // clflush [rax + rax*1]: 0F AE 3C 00. SIB index field 0 is RAX, so the
    // target is RAX + RAX.
    const uint8_t sib_rax[] = {0x0F, 0xAE, 0x3C, 0x00};
    auto target = ci::FlushTarget(sib_rax, sizeof(sib_rax), gprs, 0);
    SX_REQUIRE(target.has_value() && *target == 0x2000);

    // clflush [rax + <index 4>*1]: 0F AE 3C 20. Index field 4 with REX.X clear
    // is no index at all, so the target is just RAX and RSP is never read.
    const uint8_t sib_none[] = {0x0F, 0xAE, 0x3C, 0x20};
    target = ci::FlushTarget(sib_none, sizeof(sib_none), gprs, 0);
    SX_REQUIRE(target.has_value() && *target == 0x1000);

    // With REX.X the same index field 4 is R12: 42 0F AE 3C 20.
    const uint8_t sib_r12[] = {0x42, 0x0F, 0xAE, 0x3C, 0x20};
    target = ci::FlushTarget(sib_r12, sizeof(sib_r12), gprs, 0);
    SX_REQUIRE(target.has_value() && *target == 0x1000 + 0x3000);

    // Scaled index: clflush [rax + rax*8] (scale 3, index 0, base 0).
    const uint8_t sib_scaled[] = {0x0F, 0xAE, 0x3C, 0xC0};
    target = ci::FlushTarget(sib_scaled, sizeof(sib_scaled), gprs, 0);
    SX_REQUIRE(target.has_value() && *target == 0x1000 + 8u * 0x1000u);

    // Base-only and RIP-relative forms are unchanged.
    const uint8_t plain[] = {0x0F, 0xAE, 0x38};  // clflush [rax]
    target = ci::FlushTarget(plain, sizeof(plain), gprs, 0);
    SX_REQUIRE(target.has_value() && *target == 0x1000);
    const uint8_t rip_rel[] = {0x0F, 0xAE, 0x3D, 0x20, 0x00, 0x00, 0x00};  // [rip+0x20]
    target = ci::FlushTarget(rip_rel, sizeof(rip_rel), gprs, 0x5000);
    SX_REQUIRE(target.has_value() && *target == 0x5020);

    // The register form (SFENCE) is not a flush.
    const uint8_t fence[] = {0x0F, 0xAE, 0xF8};
    SX_REQUIRE(!ci::FlushTarget(fence, sizeof(fence), gprs, 0).has_value());
}

// ---------------------------------------------------------------------------
// CLZERO over a copy-on-write view
// ---------------------------------------------------------------------------

// `movabs rax, address ; clzero ; ret`
std::vector<uint8_t> MakeClzeroAt(uintptr_t address) {
    std::vector<uint8_t> code = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0x0F, 0x01, 0xFC, 0xC3};
    std::memcpy(code.data() + 2, &address, sizeof(address));
    return code;
}

uint8_t* PlaceCode(const std::vector<uint8_t>& bytes) {
    void* page = VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    SX_REQUIRE(page != nullptr);
    std::memcpy(page, bytes.data(), bytes.size());
    FlushInstructionCache(GetCurrentProcess(), page, bytes.size());
    return static_cast<uint8_t*>(page);
}

void TestWriteCopyViewsAreWritable() {
    const struct {
        DWORD protect;
        const char* name;
    } views[] = {{PAGE_WRITECOPY, "PAGE_WRITECOPY"},
                 {PAGE_EXECUTE_WRITECOPY, "PAGE_EXECUTE_WRITECOPY"}};
    for (const auto& entry : views) {
        HANDLE mapping =
            CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, entry.protect, 0, 4096, nullptr);
        if (mapping == nullptr) {
            std::fprintf(stderr, "[test_console_insn_contracts] CreateFileMappingW(%s) failed: %lu\n",
                         entry.name, GetLastError());
        }
        SX_REQUIRE(mapping != nullptr);
        const DWORD access = FILE_MAP_COPY | (entry.protect == PAGE_EXECUTE_WRITECOPY
                                                  ? FILE_MAP_EXECUTE
                                                  : 0u);
        uint8_t* view = static_cast<uint8_t*>(MapViewOfFile(mapping, access, 0, 0, 4096));
        SX_REQUIRE(view != nullptr);
        MEMORY_BASIC_INFORMATION mbi{};
        SX_REQUIRE(VirtualQuery(view, &mbi, sizeof(mbi)) == sizeof(mbi));
        if (mbi.Protect != entry.protect) {
            std::fprintf(stderr, "[test_console_insn_contracts] %s view protect 0x%lx\n",
                         entry.name, static_cast<unsigned long>(mbi.Protect));
        }
        SX_REQUIRE(mbi.Protect == entry.protect);
        std::memset(view, 0xA7, 4096);
        view[0x40] = 0xA7u;

        uint8_t* code = PlaceCode(MakeClzeroAt(reinterpret_cast<uintptr_t>(view + 0x100)));
        using Fn = void (*)();
        reinterpret_cast<Fn>(code)();
        for (size_t i = 0; i < 64; ++i) {
            if (view[0x100 + i] != 0u) {
                std::fprintf(stderr, "[test_console_insn_contracts] %s: byte %zu not zeroed\n",
                             entry.name, i);
                SX_REQUIRE(false);
            }
        }
        // Nothing outside the line was touched.
        SX_REQUIRE(view[0x100 - 1] == 0xA7u);
        SX_REQUIRE(view[0x100 + 64] == 0xA7u);

        VirtualFree(code, 0, MEM_RELEASE);
        UnmapViewOfFile(view);
        CloseHandle(mapping);
    }
}

// ---------------------------------------------------------------------------
// CLZERO over a watched (read-only) page
// ---------------------------------------------------------------------------

// A watched XMem page is protected PAGE_READONLY and the dirty-page watch
// answers the write fault. A CLZERO that lands on it must reach that handler
// (the write fault is what the watch waits for), not die as an illegal
// instruction, and the zeroed line must be reported dirty.
void TestWatchedReadOnlyPage() {
    using blackwall::XMemDirtyPageWatch;
    constexpr uint64_t kToken = 0x101200001012ull;
    constexpr uint32_t kIndex = 7u;

    uint8_t* page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    SX_REQUIRE(page != nullptr);
    std::memset(page, 0xA7, 0x1000);
    SX_REQUIRE(XMemDirtyPageWatch::Instance().Watch(page, 0x1000, kToken, kIndex).ok());
    MEMORY_BASIC_INFORMATION mbi{};
    SX_REQUIRE(VirtualQuery(page, &mbi, sizeof(mbi)) == sizeof(mbi));
    SX_REQUIRE(mbi.Protect == PAGE_READONLY);

    // Single CLZERO on the watched page.
    uint8_t* single = PlaceCode(MakeClzeroAt(reinterpret_cast<uintptr_t>(page + 0x80)));
    using Fn = void (*)();
    reinterpret_cast<Fn>(single)();
    for (size_t i = 0; i < 64; ++i) {
        if (page[0x80 + i] != 0u) {
            std::fprintf(stderr, "[test_console_insn_contracts] watched single CLZERO: byte %zu not zeroed\n",
                         i);
            SX_REQUIRE(false);
        }
    }
    SX_REQUIRE(page[0x80 - 1] == 0xA7u);
    SX_REQUIRE(page[0x80 + 64] == 0xA7u);
    std::vector<uint32_t> dirty;
    SX_REQUIRE(XMemDirtyPageWatch::Instance().TakeDirty(kToken, dirty).ok());
    SX_REQUIRE(dirty.size() == 1u && dirty[0] == kIndex);
    VirtualFree(single, 0, MEM_RELEASE);

    // The watch re-armed the page read-only; the same for a CLZERO loop span
    // that starts part-way into the page.
    SX_REQUIRE(VirtualQuery(page, &mbi, sizeof(mbi)) == sizeof(mbi));
    SX_REQUIRE(mbi.Protect == PAGE_READONLY);
    const uintptr_t start = reinterpret_cast<uintptr_t>(page + 0x400);
    const uintptr_t end = start + 0x100;
    std::vector<uint8_t> bytes;
    bytes.push_back(0x52);
    auto movabs = [&](uint8_t reg, uintptr_t value) {
        bytes.push_back(0x48);
        bytes.push_back(static_cast<uint8_t>(0xB8u + reg));
        for (int i = 0; i < 8; ++i) {
            bytes.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFFu));
        }
    };
    movabs(0, start);
    movabs(2, end);
    const size_t clzero_offset = bytes.size();
    const uint8_t clzero[] = {0x0Fu, 0x01u, 0xFCu};
    bytes.insert(bytes.end(), clzero, clzero + 3);
    const uint8_t add[] = {0x48u, 0x83u, 0xC0u, 0x40u};
    bytes.insert(bytes.end(), add, add + 4);
    const uint8_t cmp[] = {0x48u, 0x39u, 0xD0u};
    bytes.insert(bytes.end(), cmp, cmp + 3);
    const size_t after_jump = bytes.size() + 2;
    const int8_t rel8 =
        static_cast<int8_t>(static_cast<int>(clzero_offset) - static_cast<int>(after_jump));
    bytes.push_back(0x72u);
    bytes.push_back(static_cast<uint8_t>(rel8));
    bytes.push_back(0x5A);
    bytes.push_back(0xC3);
    uint8_t* loop_page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    SX_REQUIRE(loop_page != nullptr);
    size_t offset = 0;
    while (((reinterpret_cast<uintptr_t>(loop_page + offset) + clzero_offset) & 15u) != 12u) {
        ++offset;
    }
    std::memcpy(loop_page + offset, bytes.data(), bytes.size());
    FlushInstructionCache(GetCurrentProcess(), loop_page + offset, bytes.size());
    const uint64_t final_rax = reinterpret_cast<uint64_t (*)()>(loop_page + offset)();
    SX_REQUIRE(final_rax == start + 0x100);
    for (size_t i = 0; i < 0x100; ++i) {
        if (page[0x400 + i] != 0u) {
            std::fprintf(stderr, "[test_console_insn_contracts] watched loop: byte %zu not zeroed\n",
                         i);
            SX_REQUIRE(false);
        }
    }
    SX_REQUIRE(page[0x400 - 1] == 0xA7u);
    SX_REQUIRE(page[0x400 + 0x100] == 0xA7u);
    dirty.clear();
    SX_REQUIRE(XMemDirtyPageWatch::Instance().TakeDirty(kToken, dirty).ok());
    SX_REQUIRE(dirty.size() == 1u && dirty[0] == kIndex);
    VirtualFree(loop_page, 0, MEM_RELEASE);

    XMemDirtyPageWatch::Instance().Forget(kToken);
    VirtualFree(page, 0, MEM_RELEASE);
}

// ---------------------------------------------------------------------------
// CLZERO over a read-only page nobody watches
// ---------------------------------------------------------------------------

struct FaultInfo {
    DWORD code = 0;
    uintptr_t address = 0;
};

LONG CaptureFault(EXCEPTION_POINTERS* info, FaultInfo* out) {
    out->code = info->ExceptionRecord->ExceptionCode;
    out->address = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Kept free of C++ objects so MSVC allows the __try block (C2712).
bool CallCatchingFault(void (*fn)(), FaultInfo* out) {
    __try {
        fn();
        return false;
    } __except (CaptureFault(GetExceptionInformation(), out)) {
        return true;
    }
}

// Issue #1066: CLZERO on a genuinely read-only page nobody watches must not be
// turned into a RaiseException(EXCEPTION_ACCESS_VIOLATION) from inside the
// VEH, which reports kernelbase!RaiseException as the fault origin. The fault
// continues search so the exception the guest handler sees originates at the
// CLZERO instruction itself.
void TestClzeroReadOnlyUnwatchedFaultOrigin() {
    using blackwall::XMemDirtyPageWatch;
    uint8_t* page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    SX_REQUIRE(page != nullptr);
    std::memset(page, 0xA7, 0x1000);
    DWORD old = 0;
    SX_REQUIRE(VirtualProtect(page, 0x1000, PAGE_READONLY, &old) != FALSE);
    SX_REQUIRE(!XMemDirtyPageWatch::Instance().IsWatched(page));

    const std::vector<uint8_t> bytes = MakeClzeroAt(reinterpret_cast<uintptr_t>(page + 0x80));
    uint8_t* code = PlaceCode(bytes);
    const uintptr_t clzero_rip = reinterpret_cast<uintptr_t>(code) + 10u;
    using Fn = void (*)();

    FaultInfo info{};
    SX_REQUIRE(CallCatchingFault(reinterpret_cast<Fn>(code), &info));
    if (info.address != clzero_rip) {
        std::fprintf(stderr,
                     "[test_console_insn_contracts] read-only CLZERO faulted at 0x%llx (code 0x%lx), expected CLZERO RIP 0x%llx\n",
                     static_cast<unsigned long long>(info.address),
                     static_cast<unsigned long>(info.code),
                     static_cast<unsigned long long>(clzero_rip));
    }
    SX_REQUIRE(info.address == clzero_rip);
    SX_REQUIRE(info.code == STATUS_ILLEGAL_INSTRUCTION ||
               info.code == STATUS_ACCESS_VIOLATION);
    // The read-only page was not written.
    for (size_t i = 0; i < 64; ++i) {
        if (page[0x80 + i] != 0xA7u) {
            SX_REQUIRE(false);
        }
    }
    VirtualFree(code, 0, MEM_RELEASE);
    VirtualFree(page, 0, MEM_RELEASE);
}

// ---------------------------------------------------------------------------
// CLZERO loop alignment
// ---------------------------------------------------------------------------

// Builds `push rdx; movabs rax, start; movabs rdx, end; clzero; add rax, 0x40;
// cmp rax, rdx; jb <clzero>; pop rdx; ret` at 12 modulo 16 so the 5-byte self
// patch cannot take the site and the emulated batch path answers on a host
// without native CLZERO. The loop's final RAX is returned to the caller.
void TestClzeroLoopUnalignedStart() {
    // One RWX arena holds both the generated loop and the span it zeroes.
    uint8_t* arena = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    SX_REQUIRE(arena != nullptr);
    // The loop code lives at the top of the page; the zeroed span sits in the
    // second 4 KiB page so the code bytes can never be inside the span.
    uint8_t* span_page = arena + 0x1000;
    SX_REQUIRE((reinterpret_cast<uintptr_t>(span_page) & 0x3F) == 0);

    // Start 0x20 bytes into a 64-byte line, end 0x100 bytes past the aligned
    // floor of that line: the console loop zeroes four whole lines starting at
    // the floor and ends with RAX at start + 4 * 0x40.
    const uintptr_t start = reinterpret_cast<uintptr_t>(span_page + 0x120);
    const uintptr_t floor = start & ~static_cast<uintptr_t>(63u);
    SX_REQUIRE(start - floor == 0x20);
    const uintptr_t end = floor + 0x100;

    std::vector<uint8_t> bytes;
    bytes.push_back(0x52);  // push rdx
    auto movabs = [&](uint8_t reg, uintptr_t value) {
        bytes.push_back(0x48);
        bytes.push_back(static_cast<uint8_t>(0xB8u + reg));
        for (int i = 0; i < 8; ++i) {
            bytes.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFFu));
        }
    };
    movabs(0, start);
    movabs(2, end);
    const size_t clzero_offset = bytes.size();
    const uint8_t clzero[] = {0x0Fu, 0x01u, 0xFCu};
    bytes.insert(bytes.end(), clzero, clzero + 3);
    const uint8_t add[] = {0x48u, 0x83u, 0xC0u, 0x40u};
    bytes.insert(bytes.end(), add, add + 4);
    const uint8_t cmp[] = {0x48u, 0x39u, 0xD0u};
    bytes.insert(bytes.end(), cmp, cmp + 3);
    const size_t after_jump = bytes.size() + 2;
    const int8_t rel8 =
        static_cast<int8_t>(static_cast<int>(clzero_offset) - static_cast<int>(after_jump));
    bytes.push_back(0x72u);
    bytes.push_back(static_cast<uint8_t>(rel8));
    bytes.push_back(0x5A);  // pop rdx
    bytes.push_back(0xC3);  // ret

    size_t code_offset = 0;
    while (((reinterpret_cast<uintptr_t>(arena + code_offset) + clzero_offset) & 15u) != 12u) {
        ++code_offset;
    }
    std::memcpy(arena + code_offset, bytes.data(), bytes.size());
    FlushInstructionCache(GetCurrentProcess(), arena + code_offset, bytes.size());

    // Fill the lines around the span and run.
    std::memset(span_page, 0xA7, 0x800);
    using Fn = uint64_t (*)();
    const uint64_t final_rax = reinterpret_cast<Fn>(arena + code_offset)();

    // Exactly the four lines from the aligned floor to the end are zero.
    for (uintptr_t at = floor; at < end; ++at) {
        if (*reinterpret_cast<const uint8_t*>(at) != 0u) {
            std::fprintf(stderr, "[test_console_insn_contracts] span byte 0x%llx not zeroed\n",
                         static_cast<unsigned long long>(at));
            SX_REQUIRE(false);
        }
    }
    SX_REQUIRE(*reinterpret_cast<const uint8_t*>(floor - 1) == 0xA7u);
    SX_REQUIRE(*reinterpret_cast<const uint8_t*>(end) == 0xA7u);
    SX_REQUIRE(*reinterpret_cast<const uint8_t*>(end + 0x100) == 0xA7u);

    // RAX keeps the loop's own phase: start + four 64-byte steps, which is the
    // aligned end plus the start's 0x20 in-line offset.
    SX_REQUIRE(final_rax == start + 0x100);
    SX_REQUIRE(final_rax == end + 0x20);

    VirtualFree(arena, 0, MEM_RELEASE);
}

// Issue #1073: the executable CLZERO-loop stub pool is registered as a dynamic
// function table so RtlLookupFunctionEntry finds a function entry for the stub
// the patched site jumps to.
void TestClzeroStubFunctionTable() {
    uint8_t* page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    SX_REQUIRE(page != nullptr);
    const uint8_t loop[12] = {0x0Fu, 0x01u, 0xFCu, 0x48u, 0x83u, 0xC0u,
                              0x40u, 0x48u, 0x39u, 0xD0u, 0x72u, 0xF4u};
    size_t offset = 0;
    while (((reinterpret_cast<uintptr_t>(page + offset) & 15u) + 5u) > 16u) {
        ++offset;
    }
    std::memcpy(page + offset, loop, sizeof(loop));
    FlushInstructionCache(GetCurrentProcess(), page + offset, sizeof(loop));
    const uintptr_t site = reinterpret_cast<uintptr_t>(page + offset);
    SX_REQUIRE(ci::PatchClzeroLoopForTest(site, page + offset));
    SX_REQUIRE(page[offset] == 0xE9u);
    int32_t rel = 0;
    std::memcpy(&rel, page + offset + 1, sizeof(rel));
    const uintptr_t stub = site + 5 + static_cast<intptr_t>(rel);
    DWORD64 base = 0;
    SX_REQUIRE(RtlLookupFunctionEntry(static_cast<DWORD64>(stub), &base, nullptr) != nullptr);
    SX_REQUIRE(base != 0 && base <= stub && stub < base + 0x10000u);
    DWORD64 inner_base = 0;
    SX_REQUIRE(RtlLookupFunctionEntry(static_cast<DWORD64>(stub + 4), &inner_base, nullptr) !=
               nullptr);
    SX_REQUIRE(inner_base == base);
    VirtualFree(page, 0, MEM_RELEASE);
}

}  // namespace

int main() {
    TestFlushTargetSibIndex();

    SX_REQUIRE(ci::InstallVectoredHandler());
    TestClzeroStubFunctionTable();
    TestWriteCopyViewsAreWritable();
    TestWatchedReadOnlyPage();
    TestClzeroReadOnlyUnwatchedFaultOrigin();
    TestClzeroLoopUnalignedStart();
    ci::RemoveVectoredHandler();

    std::printf("[test_console_insn_contracts] all checks passed\n");
    return 0;
}

#else

#include <cstdio>

int main() {
    std::printf("[test_console_insn_contracts] PASSED (Windows-only contract)\n");
    return 0;
}

#endif  // _WIN32
