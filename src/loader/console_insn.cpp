#include "blackwall/loader/console_insn.h"

#include <atomic>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#  include <windows.h>
#  include <immintrin.h>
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

#if defined(_WIN32)
std::mutex g_veh_mutex;
void* g_veh_handle = nullptr;

bool IsReadable(uintptr_t va, size_t bytes) {
    if (va + bytes < va) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(va), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return region_end >= va + bytes;
}

bool WritableEnd(uintptr_t va, uintptr_t max_end, uintptr_t* out_end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(va), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0) return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    *out_end = region_end < max_end ? region_end : max_end;
    return *out_end > va;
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
    if (info->ExceptionRecord->ExceptionCode != STATUS_ILLEGAL_INSTRUCTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    CONTEXT* ctx = info->ContextRecord;
#if defined(_M_X64) || defined(__x86_64__)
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

    switch (decoded->kind) {
        case Kind::Clwb:
            // Host memory is cache-coherent; skip CLWB.
            break;
        case Kind::Monitorx:
        case Kind::Mwaitx:
            _mm_pause();
            break;
        case Kind::Clzero: {
            const uintptr_t raw = decoded->addr_size_32
                                      ? static_cast<uintptr_t>(ctx->Rax & 0xFFFFFFFFull)
                                      : static_cast<uintptr_t>(ctx->Rax);
            const uintptr_t line = raw & ~static_cast<uintptr_t>(63u);
            uintptr_t w_end = 0;
            if (!WritableEnd(line, line + 64u, &w_end) || w_end < line + 64u) {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            std::memset(reinterpret_cast<void*>(line), 0, 64u);
            break;
        }
        case Kind::ClzeroLoop: {
            const uintptr_t start = static_cast<uintptr_t>(ctx->Rax);
            const uintptr_t end = static_cast<uintptr_t>(*gprs[decoded->reg & 15u]);
            const size_t wanted = (end > start) ? ((end - start + 63u) / 64u) : 1u;
            const size_t max_passes = (2ull * 1024ull * 1024ull * 1024ull) / 64u;
            const size_t passes = wanted < max_passes ? wanted : max_passes;
            const uintptr_t first = start & ~static_cast<uintptr_t>(63u);
            const uintptr_t stop = first + passes * 64u;
            if (stop < first) return EXCEPTION_CONTINUE_SEARCH;

            uintptr_t at = first;
            while (at < stop) {
                uintptr_t to = 0;
                if (!WritableEnd(at, stop, &to)) break;
                std::memset(reinterpret_cast<void*>(at), 0, to - at);
                at = to;
            }
            const size_t done = (at - first) / 64u;
            if (done == 0) return EXCEPTION_CONTINUE_SEARCH;
            ctx->Rax += static_cast<uint64_t>(done * 64u);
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

std::optional<Decoded> Decode(const uint8_t* code, size_t size) {
    if (!code || size < 2) return std::nullopt;
    size_t i = 0;
    bool p66 = false;
    bool pf3 = false;
    bool p67 = false;
    uint8_t rep = 0;
    uint8_t rex = 0;

    while (i < size) {
        const uint8_t b = code[i];
        if (b == 0x66u) {
            p66 = true;
            rex = 0;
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
            if (!p67 && size >= i + 12 &&
                code[i + 3] == 0x48u && code[i + 4] == 0x83u && code[i + 5] == 0xC0u && code[i + 6] == 0x40u &&
                (code[i + 7] == 0x48u || code[i + 7] == 0x4Cu) &&
                code[i + 8] == 0x39u &&
                code[i + 10] == 0x72u && code[i + 11] == 0xF4u) {
                const uint8_t modrm = code[i + 9];
                const uint8_t end_reg = static_cast<uint8_t>(((modrm >> 3) & 7u) | (code[i + 7] == 0x4Cu ? 8u : 0u));
                Decoded d{};
                d.kind = Kind::ClzeroLoop;
                d.length = i + 12;
                d.reg = end_reg;
                return d;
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
#endif
}

uint64_t EmulatedInstructionCount() {
    return g_emulated_count.load(std::memory_order_relaxed);
}

}  // namespace blackwall::console_insn
