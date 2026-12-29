// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/tls_slot0.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <utility>
#include <vector>

#include "guest_modules.h"

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace blackwall {

namespace {

// `mov r64, gs:[0x58]`: the GS segment override, a REX.W prefix (with or without
// the R bit), the 0x8B opcode, the SIB form with no base (modrm 0x04 | reg << 3)
// and the absolute displacement 0x58.
constexpr uint8_t kGsPrefix = 0x65;
constexpr uint8_t kOpcodeMovR64 = 0x8B;
constexpr uint8_t kSibNoBase = 0x25;
constexpr size_t kLoadBytes = 9;

#if defined(_WIN32)
[[maybe_unused]] uint8_t ModRmFor(int reg) {
    return static_cast<uint8_t>(0x04 | ((reg & 7) << 3));
}
#endif

bool IsTlsArrayLoadAt(const uint8_t* code, size_t size, size_t at, uint8_t* target_register) {
    if (at + kLoadBytes > size) {
        return false;
    }
    const uint8_t* p = code + at;
    if (p[0] != kGsPrefix || (p[1] != 0x48 && p[1] != 0x4C) || p[2] != kOpcodeMovR64 ||
        p[4] != kSibNoBase || p[5] != 0x58 || p[6] != 0 || p[7] != 0 || p[8] != 0) {
        return false;
    }
    if ((p[3] & 0xC7) != 0x04) {
        return false;
    }
    const int low = (p[3] >> 3) & 7;
    const bool wide = (p[1] & 0x04) != 0;
    *target_register = static_cast<uint8_t>((wide ? 8 : 0) | low);
    return true;
}

#if defined(_WIN32)
// The thunk page is generated, not assembled: each thunk keeps every register
// and the flags the patched `mov` would have left intact, calls the provider
// once, and writes the pointer it returned into the register the original
// instruction targeted.
constexpr size_t kBytesPerThunk = 160;
constexpr size_t kThunkRegisters = 16;
constexpr int kXmmRegisters = 6;
constexpr uint8_t kXmmSaveOffset = 0x20;  // past the 32-byte shadow space

struct Emit {
    uint8_t* code = nullptr;
    size_t size = 0;

    void Byte(uint8_t value) { code[size++] = value; }
    void Bytes(std::initializer_list<uint8_t> values) {
        for (uint8_t value : values) {
            Byte(value);
        }
    }
    void Imm64(uint64_t value) {
        std::memcpy(code + size, &value, sizeof(value));
        size += sizeof(value);
    }
    void Imm32(uint32_t value) {
        std::memcpy(code + size, &value, sizeof(value));
        size += sizeof(value);
    }
    // `pop r64` (0x58..0x5F, with the REX.B prefix past rdi).
    void PopRegister(int reg) {
        if (reg >= 8) {
            Bytes({0x41, static_cast<uint8_t>(0x58 + (reg - 8))});
        } else {
            Byte(static_cast<uint8_t>(0x58 + reg));
        }
    }
    // `mov dst, rax`.
    void MovFromRax(int dst) {
        Bytes({static_cast<uint8_t>(0x48 | (dst >= 8 ? 1 : 0)), 0x89,
               static_cast<uint8_t>(0xC0 | (dst & 7))});
    }
    // `movdqu [rsp + disp], xmm` and `movdqu xmm, [rsp + disp]`.
    void StoreXmm(int xmm, uint8_t disp) {
        Bytes({0xF3, 0x0F, 0x7F, static_cast<uint8_t>(0x44 | ((xmm & 7) << 3)), 0x24,
               disp});
    }
    void LoadXmm(int xmm, uint8_t disp) {
        Bytes({0xF3, 0x0F, 0x6F, static_cast<uint8_t>(0x44 | ((xmm & 7) << 3)), 0x24,
               disp});
    }
};

void EmitThunk(Emit* emit, int target, void* provider) {
    // Every push below is popped again, and the stack has to be 16-byte aligned
    // at the provider call: the thunk is entered by a `call` from inside a guest
    // function, so rsp % 16 is 8 here. rax carries the result back, so it is not
    // saved when it is also the target - and then the frame is one slot shorter,
    // which is why the shadow space differs between the two shapes. XMM0-XMM5 are
    // volatile in the Windows x64 ABI and the provider may clobber them, so they
    // get a 16-byte-aligned save area above the shadow space. The frame exceeds
    // 127 bytes, hence the imm32 form of sub/add rsp.
    const uint32_t frame = target == 0 ? 0x80u : 0x88u;
    emit->Byte(0x9C);  // pushfq: the patched mov never changed the flags
    if (target != 0) {
        emit->Byte(0x50);  // push rax
    }
    emit->Byte(0x51);  // push rcx
    emit->Byte(0x52);  // push rdx
    emit->Bytes({0x41, 0x50});  // push r8
    emit->Bytes({0x41, 0x51});  // push r9
    emit->Bytes({0x41, 0x52});  // push r10
    emit->Bytes({0x41, 0x53});  // push r11
    emit->Bytes({0x48, 0x81, 0xEC});  // sub rsp, imm32 (shadow space + XMM area)
    emit->Imm32(frame);
    for (int xmm = 0; xmm < kXmmRegisters; ++xmm) {
        emit->StoreXmm(xmm, static_cast<uint8_t>(kXmmSaveOffset + xmm * 16));
    }
    // The patched call left the guest return address on the stack; pass it as
    // the first argument so the provider can tell which guest module the load
    // belongs to. The saved guest rcx is restored below the same way.
    const uint32_t return_offset = frame + (target == 0 ? 56u : 64u);
    emit->Bytes({0x48, 0x8B, 0x8C, 0x24});  // mov rcx, [rsp + disp32]
    emit->Imm32(return_offset);
    emit->Bytes({0x48, 0xB8});  // mov rax, imm64
    emit->Imm64(reinterpret_cast<uint64_t>(provider));
    emit->Bytes({0xFF, 0xD0});  // call rax
    for (int xmm = kXmmRegisters - 1; xmm >= 0; --xmm) {
        emit->LoadXmm(xmm, static_cast<uint8_t>(kXmmSaveOffset + xmm * 16));
    }
    emit->Bytes({0x48, 0x81, 0xC4});  // add rsp, imm32
    emit->Imm32(frame);
    emit->Bytes({0x41, 0x5B});  // pop r11
    emit->Bytes({0x41, 0x5A});  // pop r10
    emit->Bytes({0x41, 0x59});  // pop r9
    emit->Bytes({0x41, 0x58});  // pop r8
    emit->PopRegister(2);       // pop rdx
    emit->PopRegister(1);       // pop rcx
    if (target != 0) {
        emit->MovFromRax(target);
        emit->Byte(0x58);  // pop rax: restore the caller's value
    }
    emit->Byte(0x9D);  // popfq
    emit->Byte(0xC3);  // ret
}

// Makes [first, first + size) writable and reports the protection that was in
// place, so the caller can put it back once the bytes are written.
bool MakeWritable(void* first, size_t size, DWORD* saved) {
    return VirtualProtect(first, size, PAGE_EXECUTE_READWRITE, saved) != FALSE;
}

void RestoreProtection(void* first, size_t size, DWORD saved) {
    DWORD ignored = 0;
    VirtualProtect(first, size, saved, &ignored);
}

// A page of thunks placed so that every patched instruction can reach it with a
// 32-bit relative call.
void* AllocateThunkPage(const uint8_t* image_base, size_t image_size,
                        const std::vector<uint8_t*>& sites, size_t page_bytes) {
    const uintptr_t lo = reinterpret_cast<uintptr_t>(image_base);
    const uintptr_t hi = lo + std::max<size_t>(image_size, 1);
    constexpr uintptr_t kMaxRelative = 0x40000000u;  // half the int32 reach, to be safe
    const auto reachable = [&](uintptr_t candidate) {
        for (const uint8_t* site : sites) {
            const uintptr_t s = reinterpret_cast<uintptr_t>(site);
            const uintptr_t distance = s > candidate ? s - candidate : candidate - s;
            if (distance > kMaxRelative) {
                return false;
            }
        }
        return true;
    };
    for (uintptr_t step = 0; step < 2048; ++step) {
        const uintptr_t up = ((hi + 0xFFFFu) & ~static_cast<uintptr_t>(0xFFFFu)) + step * 0x10000u;
        const uintptr_t down = (lo & ~static_cast<uintptr_t>(0xFFFFu)) - (step + 1) * 0x10000u;
        const uintptr_t candidates[2] = {up, down};
        for (uintptr_t candidate : candidates) {
            if (candidate < 0x10000 || !reachable(candidate)) {
                continue;
            }
            void* page = VirtualAlloc(reinterpret_cast<void*>(candidate), page_bytes,
                                      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (page != nullptr) {
                return page;
            }
        }
    }
    return nullptr;
}
#endif

// Compact x86-64 instruction-length decoder for the instruction-boundary scan.
// It covers the legacy prefixes, REX, VEX/EVEX, the one-byte map, the two- and
// three-byte 0F maps, ModRM/SIB/displacements and the common immediate forms.
// Anything it does not recognise reports zero and the scanner then advances by
// one byte rather than losing the rest of the range.
size_t ImmZBytes(bool operand16, bool rex_w) {
    if (rex_w) {
        return 4;
    }
    return operand16 ? 2u : 4u;
}

bool TakeModRm(const uint8_t* p, size_t available, size_t* index, uint8_t* modrm_out) {
    if (*index >= available) {
        return false;
    }
    const uint8_t modrm = p[(*index)++];
    *modrm_out = modrm;
    const uint8_t mod = modrm >> 6;
    const uint8_t rm = modrm & 7;
    if (mod == 3) {
        return true;
    }
    size_t disp = 0;
    if (mod == 1) {
        disp = 1;
    } else if (mod == 2) {
        disp = 4;
    }
    if (rm == 4) {
        if (*index >= available) {
            return false;
        }
        const uint8_t sib = p[(*index)++];
        if (mod == 0 && (sib & 7) == 5) {
            disp = 4;
        }
    } else if (mod == 0 && rm == 5) {
        disp = 4;
    }
    if (disp > available - *index) {
        return false;
    }
    *index += disp;
    return true;
}

size_t X64InstructionLength(const uint8_t* p, size_t available) {
    size_t index = 0;
    bool operand16 = false;
    bool addr32 = false;
    bool rex_w = false;
    while (index < available) {
        const uint8_t b = p[index];
        if (b == 0x66) {
            operand16 = true;
            ++index;
            continue;
        }
        if (b == 0x67) {
            addr32 = true;
            ++index;
            continue;
        }
        if (b >= 0x40 && b <= 0x4F) {
            rex_w = (b & 0x08) != 0;
            ++index;
            continue;
        }
        if (b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 || b == 0x65 ||
            b == 0xF0 || b == 0xF2 || b == 0xF3) {
            ++index;
            continue;
        }
        break;
    }
    if (index >= available) {
        return 0;
    }

    uint8_t op = 0;
    int map = 0;
    const uint8_t lead = p[index];
    if (lead == 0xC5) {
        ++index;
        if (available - index < 2) {
            return 0;
        }
        index += 1;  // VEX byte
        op = p[index++];
        map = 1;
    } else if (lead == 0xC4) {
        ++index;
        if (available - index < 3) {
            return 0;
        }
        const uint8_t mm = p[index] & 0x1F;
        index += 2;  // two VEX bytes
        op = p[index++];
        map = mm == 1 ? 1 : (mm == 2 ? 2 : (mm == 3 ? 3 : 0));
        if (map == 0) {
            return 0;
        }
    } else if (lead == 0x62) {
        ++index;
        if (available - index < 4) {
            return 0;
        }
        const uint8_t mm = p[index] & 0x03;
        index += 3;  // three EVEX prefix bytes
        op = p[index++];
        map = mm == 1 ? 1 : (mm == 2 ? 2 : (mm == 3 ? 3 : 0));
        if (map == 0) {
            return 0;
        }
    } else if (lead == 0x0F) {
        ++index;
        if (index >= available) {
            return 0;
        }
        const uint8_t op2 = p[index++];
        if (op2 == 0x38 || op2 == 0x3A) {
            map = op2 == 0x38 ? 2 : 3;
            if (index >= available) {
                return 0;
            }
            op = p[index++];
        } else {
            map = 1;
            op = op2;
        }
    } else {
        op = p[index++];
        map = 0;
    }

    const auto take_imm = [&](size_t bytes) -> bool {
        if (bytes > available - index) {
            return false;
        }
        index += bytes;
        return true;
    };
    const auto take_modrm = [&](uint8_t* modrm) -> bool {
        return TakeModRm(p, available, &index, modrm);
    };
    const auto finish = [&](bool has_modrm, size_t imm) -> size_t {
        if (has_modrm) {
            uint8_t modrm = 0;
            if (!take_modrm(&modrm)) {
                return 0;
            }
        }
        if (!take_imm(imm)) {
            return 0;
        }
        return index;
    };
    const size_t imm_z = ImmZBytes(operand16, rex_w);

    if (map == 0) {
        if (op <= 0x3F) {
            const uint8_t low = op & 7;
            if (low <= 3) {
                return finish(true, 0);
            }
            if (low == 4) {
                return finish(false, 1);
            }
            if (low == 5) {
                return finish(false, imm_z);
            }
            return 0;
        }
        if (op >= 0x50 && op <= 0x5F) {
            return finish(false, 0);
        }
        if (op == 0x60 || op == 0x61) {
            return 0;
        }
        if (op == 0x63) {
            return finish(true, 0);
        }
        if (op == 0x68) {
            return finish(false, operand16 ? 2u : 4u);
        }
        if (op == 0x69) {
            return finish(true, imm_z);
        }
        if (op == 0x6A) {
            return finish(false, 1);
        }
        if (op == 0x6B) {
            return finish(true, 1);
        }
        if (op >= 0x6C && op <= 0x6F) {
            return finish(false, 0);
        }
        if (op >= 0x70 && op <= 0x7F) {
            return finish(false, 1);
        }
        if (op == 0x80) {
            return finish(true, 1);
        }
        if (op == 0x81) {
            return finish(true, imm_z);
        }
        if (op == 0x82) {
            return 0;
        }
        if (op == 0x83) {
            return finish(true, 1);
        }
        if (op >= 0x84 && op <= 0x8F) {
            return finish(true, 0);
        }
        if (op >= 0x90 && op <= 0x99) {
            return finish(false, 0);
        }
        if (op == 0x9A) {
            return 0;
        }
        if (op >= 0x9B && op <= 0x9F) {
            return finish(false, 0);
        }
        if (op >= 0xA0 && op <= 0xA3) {
            return finish(false, addr32 ? 4u : 8u);
        }
        if (op >= 0xA4 && op <= 0xA7) {
            return finish(false, 0);
        }
        if (op == 0xA8) {
            return finish(false, 1);
        }
        if (op == 0xA9) {
            return finish(false, imm_z);
        }
        if (op >= 0xAA && op <= 0xAF) {
            return finish(false, 0);
        }
        if (op >= 0xB0 && op <= 0xB7) {
            return finish(false, 1);
        }
        if (op >= 0xB8 && op <= 0xBF) {
            return finish(false, rex_w ? 8u : (operand16 ? 2u : 4u));
        }
        if (op == 0xC0 || op == 0xC1) {
            return finish(true, 1);
        }
        if (op == 0xC2 || op == 0xCA) {
            return finish(false, 2);
        }
        if (op == 0xC3 || op == 0xCB) {
            return finish(false, 0);
        }
        if (op == 0xC6) {
            return finish(true, 1);
        }
        if (op == 0xC7) {
            return finish(true, imm_z);
        }
        if (op == 0xC8) {
            return finish(false, 3);
        }
        if (op == 0xC9) {
            return finish(false, 0);
        }
        if (op == 0xCC) {
            return finish(false, 0);
        }
        if (op == 0xCD) {
            return finish(false, 1);
        }
        if (op == 0xCE) {
            return 0;
        }
        if (op == 0xCF) {
            return finish(false, 0);
        }
        if (op >= 0xD0 && op <= 0xD3) {
            return finish(true, 0);
        }
        if (op >= 0xD4 && op <= 0xD6) {
            return 0;
        }
        if (op == 0xD7) {
            return finish(false, 0);
        }
        if (op >= 0xD8 && op <= 0xDF) {
            return finish(true, 0);
        }
        if (op >= 0xE0 && op <= 0xE7) {
            return finish(false, 1);
        }
        if (op == 0xE8 || op == 0xE9) {
            return finish(false, 4);
        }
        if (op == 0xEA) {
            return 0;
        }
        if (op == 0xEB) {
            return finish(false, 1);
        }
        if (op >= 0xEC && op <= 0xEF) {
            return finish(false, 0);
        }
        if (op == 0xF1 || op == 0xF4 || op == 0xF5) {
            return finish(false, 0);
        }
        if (op == 0xF6 || op == 0xF7) {
            uint8_t modrm = 0;
            if (!take_modrm(&modrm)) {
                return 0;
            }
            const uint8_t reg = (modrm >> 3) & 7;
            size_t imm = 0;
            if (reg == 0 || reg == 1) {
                imm = op == 0xF6 ? 1u : imm_z;
            }
            if (!take_imm(imm)) {
                return 0;
            }
            return index;
        }
        if (op >= 0xF8 && op <= 0xFD) {
            return finish(false, 0);
        }
        if (op == 0xFE || op == 0xFF) {
            return finish(true, 0);
        }
        return 0;
    }

    if (map == 1) {
        if (op == 0x05 || op == 0x06 || op == 0x07 || op == 0x08 || op == 0x09 ||
            op == 0x0B || op == 0x0E) {
            return finish(false, 0);
        }
        if (op == 0x0F) {
            return finish(true, 1);
        }
        if (op == 0x30 || op == 0x31 || op == 0x32 || op == 0x33 || op == 0x34 ||
            op == 0x35 || op == 0x37) {
            return finish(false, 0);
        }
        if (op == 0x70 || op == 0x71 || op == 0x72 || op == 0x73) {
            return finish(true, 1);
        }
        if (op == 0x77) {
            return finish(false, 0);
        }
        if (op == 0x78) {
            // SSE4a EXTRQ/INSERTQ immediate form: 0F 78 /r ib ib. Both
            // immediates belong to the instruction; a scan that stopped after
            // the ModRM would read them as opcodes and could mistake their
            // bytes for a gs:[0x58] load.
            return finish(true, 2);
        }
        if (op >= 0x80 && op <= 0x8F) {
            return finish(false, 4);
        }
        if (op == 0xA0 || op == 0xA1 || op == 0xA2 || op == 0xA4 || op == 0xA8 ||
            op == 0xA9 || op == 0xAA || op == 0xAC) {
            const bool immediate = op == 0xA4 || op == 0xAC;
            return finish(!immediate, immediate ? 1u : 0u);
        }
        if (op == 0xBA || op == 0xC2 || op == 0xC4 || op == 0xC5 || op == 0xC6) {
            return finish(true, 1);
        }
        if (op >= 0xC8 && op <= 0xCF) {
            return finish(false, 0);
        }
        return finish(true, 0);
    }
    if (map == 2) {
        return finish(true, 0);
    }
    if (map == 3) {
        return finish(true, 1);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// .pdata decoding, function-bounded scanning and register liveness
// ---------------------------------------------------------------------------

uint16_t RegBit(int reg) { return static_cast<uint16_t>(1u << (reg & 15)); }
constexpr uint16_t kAllGprs = 0xFFFFu;
constexpr uint16_t kVolatileGprs =
    static_cast<uint16_t>((1u << 0) | (1u << 1) | (1u << 2) | (1u << 8) | (1u << 9) |
                          (1u << 10) | (1u << 11));

uint16_t ReadU16(const uint8_t* p) {
    uint16_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

uint32_t ReadU32(const uint8_t* p) {
    uint32_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

struct ClobberInfo {
    uint16_t mask = kAllGprs;
    bool clear_live = false;
    bool is_call = false;
    bool has_target = false;
    uint32_t target_offset = 0;
};

// Says which general-purpose registers an instruction definitely writes and
// whether control leaves the straight-line path. Anything it cannot classify
// is treated as clobbering every register, so liveness only survives across
// instructions whose read-only or single-destination shape is known.
void AnalyzeInstruction(const uint8_t* p, size_t len, uint32_t offset, ClobberInfo* out) {
    *out = ClobberInfo{};
    if (p == nullptr || len == 0) {
        return;
    }
    size_t i = 0;
    uint8_t rex = 0;
    bool operand16 = false;
    while (i < len) {
        const uint8_t b = p[i];
        if (b == 0x66) {
            operand16 = true;
            ++i;
            continue;
        }
        if (b == 0x67 || b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 ||
            b == 0x65 || b == 0xF0 || b == 0xF2 || b == 0xF3) {
            ++i;
            continue;
        }
        if (b >= 0x40 && b <= 0x4F) {
            rex = b;
            ++i;
            continue;
        }
        break;
    }
    if (i >= len) {
        return;
    }
    const bool rex_r = (rex & 0x04u) != 0;
    const bool rex_b = (rex & 0x01u) != 0;
    const uint8_t op = p[i++];
    const auto take_modrm = [&](uint8_t* modrm_out, int* reg_out, int* rm_out,
                                bool* is_mem_out) -> bool {
        if (i >= len) {
            return false;
        }
        const uint8_t modrm = p[i];
        if (modrm_out != nullptr) {
            *modrm_out = modrm;
        }
        const uint8_t mod = modrm >> 6;
        const int reg = static_cast<int>(((modrm >> 3) & 7u) | (rex_r ? 8u : 0u));
        const int rm = static_cast<int>((modrm & 7u) | (rex_b ? 8u : 0u));
        if (reg_out != nullptr) {
            *reg_out = reg;
        }
        if (rm_out != nullptr) {
            *rm_out = rm;
        }
        if (is_mem_out != nullptr) {
            *is_mem_out = mod != 3u;
        }
        return true;
    };
    const auto read_rel8 = [&]() -> int32_t {
        return i < len ? static_cast<int32_t>(static_cast<int8_t>(p[i])) : 0;
    };
    const auto read_rel32 = [&]() -> int32_t {
        return i + 4 <= len ? static_cast<int32_t>(ReadU32(p + i)) : 0;
    };
    const auto set_target = [&](int64_t delta) {
        const int64_t target = static_cast<int64_t>(offset) + static_cast<int64_t>(len) + delta;
        if (target >= 0 && target <= 0x7FFFFFFFll) {
            out->has_target = true;
            out->target_offset = static_cast<uint32_t>(target);
        }
    };

    if (op == 0xC5 || op == 0xC4 || op == 0x62) {
        return;  // VEX/EVEX: leave the conservative clobber mask
    }
    if (op == 0x0F) {
        if (i >= len) {
            return;
        }
        const uint8_t op2 = p[i++];
        if (op2 >= 0x80u && op2 <= 0x8Fu) {
            out->mask = 0;
            set_target(read_rel32());
            return;
        }
        if (op2 == 0x1Fu) {
            out->mask = 0;  // multi-byte NOP
            return;
        }
        if (op2 >= 0x40u && op2 <= 0x4Fu) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            out->mask = RegBit(reg);  // cmovcc
            return;
        }
        if (op2 >= 0x90u && op2 <= 0x9Fu) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            out->mask = mem ? 0 : RegBit(rm);  // setcc r/m8
            return;
        }
        if (op2 == 0xA3u) {
            out->mask = 0;  // bt
            return;
        }
        if (op2 == 0xABu || op2 == 0xB3u || op2 == 0xBBu) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            out->mask = mem ? 0 : RegBit(rm);
            return;
        }
        if (op2 == 0xAFu) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            out->mask = RegBit(reg);  // imul r, r/m
            return;
        }
        if (op2 == 0xB0u || op2 == 0xB1u) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            out->mask = static_cast<uint16_t>(RegBit(0) | (mem ? 0 : RegBit(rm)));
            return;
        }
        if (op2 == 0xB6u || op2 == 0xB7u || op2 == 0xBEu || op2 == 0xBFu) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            out->mask = RegBit(reg);  // movzx / movsx
            return;
        }
        if (op2 == 0xC0u || op2 == 0xC1u) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            out->mask = static_cast<uint16_t>(RegBit(reg) | (mem ? 0 : RegBit(rm)));
            return;
        }
        if (op2 == 0xC7u) {
            out->mask = static_cast<uint16_t>(RegBit(0) | RegBit(1) | RegBit(2) | RegBit(3));
            return;
        }
        return;
    }

    if (op <= 0x3Bu) {
        const uint8_t low = op & 7u;
        if (low <= 3u) {
            int reg = 0;
            int rm = 0;
            bool mem = false;
            if (!take_modrm(nullptr, &reg, &rm, &mem)) {
                return;
            }
            const uint8_t group = static_cast<uint8_t>(op >> 3);
            if (group == 7u) {
                out->mask = 0;  // cmp
            } else if ((op & 2u) == 0u) {
                out->mask = mem ? 0 : RegBit(rm);
            } else {
                out->mask = RegBit(reg);
            }
            return;
        }
        if (low == 4u || low == 5u) {
            out->mask = RegBit(0);  // AL/RAX immediate form
            return;
        }
        return;
    }
    if (op >= 0x50u && op <= 0x57u) {
        out->mask = RegBit(4);  // push
        return;
    }
    if (op >= 0x58u && op <= 0x5Fu) {
        const int reg = (op & 7u) | (rex_b ? 8 : 0);
        out->mask = static_cast<uint16_t>(RegBit(4) | RegBit(reg));  // pop
        return;
    }
    if (op == 0x63u || op == 0x8Du) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = RegBit(reg);  // movsxd / lea
        return;
    }
    if (op == 0x68u || op == 0x6Au) {
        out->mask = RegBit(4);  // push imm
        return;
    }
    if (op == 0x69u || op == 0x6Bu) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = RegBit(reg);  // imul r, r/m, imm
        return;
    }
    if (op >= 0x70u && op <= 0x7Fu) {
        out->mask = 0;
        set_target(read_rel8());
        return;
    }
    if (op == 0x80u || op == 0x81u || op == 0x83u) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        const uint8_t field = static_cast<uint8_t>((p[i] >> 3) & 7u);
        if (field == 7u) {
            out->mask = 0;  // cmp imm
        } else {
            out->mask = mem ? 0 : RegBit(rm);
        }
        return;
    }
    if (op == 0x84u || op == 0x85u || op == 0xA8u || op == 0xA9u) {
        out->mask = 0;  // test
        return;
    }
    if (op == 0x86u || op == 0x87u) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = mem ? RegBit(reg) : static_cast<uint16_t>(RegBit(reg) | RegBit(rm));
        return;
    }
    if (op == 0x88u || op == 0x89u) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = mem ? 0 : RegBit(rm);
        return;
    }
    if (op == 0x8Au || op == 0x8Bu) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = RegBit(reg);
        return;
    }
    if (op == 0x8Fu) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = static_cast<uint16_t>(RegBit(4) | (mem ? 0 : RegBit(rm)));
        return;
    }
    if (op == 0x90u) {
        out->mask = rex_b ? static_cast<uint16_t>(RegBit(0) | RegBit(8)) : 0;
        return;
    }
    if (op >= 0x91u && op <= 0x97u) {
        const int reg = (op & 7u) | (rex_b ? 8 : 0);
        out->mask = static_cast<uint16_t>(RegBit(0) | RegBit(reg));
        return;
    }
    if (op == 0x98u || op == 0x99u) {
        out->mask = static_cast<uint16_t>(RegBit(0) | RegBit(2));
        return;
    }
    if (op == 0x9Cu || op == 0x9Du) {
        out->mask = RegBit(4);  // pushfq / popfq
        return;
    }
    if (op == 0x9Eu || op == 0x9Fu) {
        out->mask = RegBit(0);
        return;
    }
    if (op >= 0xA0u && op <= 0xA3u) {
        out->mask = (op == 0xA0u || op == 0xA1u) ? RegBit(0) : 0;
        return;
    }
    if ((op >= 0xA4u && op <= 0xA7u) || (op >= 0xAAu && op <= 0xAFu)) {
        return;  // string / stos / lods / scas: conservative
    }
    if (op >= 0xB0u && op <= 0xBFu) {
        const int reg = (op & 7u) | (rex_b ? 8 : 0);
        out->mask = RegBit(reg);
        return;
    }
    if (op == 0xC0u || op == 0xC1u || op == 0xD0u || op == 0xD1u || op == 0xD2u ||
        op == 0xD3u) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = mem ? 0 : RegBit(rm);
        return;
    }
    if (op == 0xC2u || op == 0xC3u) {
        out->mask = 0;
        out->clear_live = true;  // ret
        return;
    }
    if (op == 0xC6u || op == 0xC7u) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        out->mask = mem ? 0 : RegBit(rm);
        return;
    }
    if (op == 0xC8u || op == 0xC9u) {
        out->mask = static_cast<uint16_t>(RegBit(4) | RegBit(5));
        return;
    }
    if (op == 0xCCu || op == 0xCDu) {
        out->clear_live = true;
        return;
    }
    if (op >= 0xE0u && op <= 0xE3u) {
        out->mask = RegBit(1);
        set_target(read_rel8());
        return;
    }
    if (op == 0xE8u) {
        out->mask = kVolatileGprs;
        out->is_call = true;
        return;
    }
    if (op == 0xE9u || op == 0xEBu) {
        out->mask = 0;
        out->clear_live = true;
        set_target(op == 0xE9u ? read_rel32() : read_rel8());
        return;
    }
    if (op >= 0xECu && op <= 0xEFu) {
        out->mask = (op == 0xECu || op == 0xEDu) ? RegBit(0) : 0;
        return;
    }
    if (op == 0xF1u || op == 0xF4u) {
        out->clear_live = true;
        return;
    }
    if (op == 0xF5u) {
        out->mask = 0;
        return;
    }
    if (op == 0xF6u || op == 0xF7u) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        const uint8_t field = static_cast<uint8_t>(reg & 7);
        if (field <= 1u) {
            out->mask = 0;  // test
        } else if (field <= 3u) {
            out->mask = mem ? 0 : RegBit(rm);  // not / neg
        } else {
            out->mask = static_cast<uint16_t>(RegBit(0) | RegBit(2));  // mul/div
        }
        return;
    }
    if (op >= 0xF8u && op <= 0xFDu) {
        out->mask = 0;
        return;
    }
    if (op == 0xFEu || op == 0xFFu) {
        int reg = 0;
        int rm = 0;
        bool mem = false;
        if (!take_modrm(nullptr, &reg, &rm, &mem)) {
            return;
        }
        const uint8_t field = static_cast<uint8_t>(reg & 7);
        if (op == 0xFEu) {
            out->mask = field <= 1u ? (mem ? 0 : RegBit(rm)) : kAllGprs;
        } else if (field <= 1u) {
            out->mask = mem ? 0 : RegBit(rm);
        } else if (field == 2u) {
            out->mask = kVolatileGprs;
            out->is_call = true;
        } else if (field == 4u) {
            out->mask = 0;
            out->clear_live = true;
        } else if (field == 6u) {
            out->mask = RegBit(4);  // push r/m
        }
        return;
    }
    if (op >= 0xD8u && op <= 0xDFu) {
        return;  // x87: conservative
    }
    (void)operand16;
}

struct ScannedLoad {
    uint32_t offset = 0;
    uint8_t reg = 0;
    bool redundant = false;
};

size_t ScanFunctionLoads(const uint8_t* code, size_t size, bool elide,
                         std::vector<ScannedLoad>* out) {
    if (code == nullptr || size < kLoadBytes) {
        return 0;
    }
    struct Instruction {
        uint32_t offset;
        uint32_t length;
    };
    std::vector<Instruction> instructions;
    std::vector<uint32_t> targets;
    size_t at = 0;
    while (at < size) {
        uint8_t target = 0;
        size_t length = 0;
        if (IsTlsArrayLoadAt(code, size, at, &target)) {
            length = kLoadBytes;
        } else {
            length = X64InstructionLength(code + at, size - at);
            if (length == 0 || length > size - at) {
                length = 1;
            }
        }
        instructions.push_back(Instruction{static_cast<uint32_t>(at),
                                            static_cast<uint32_t>(length)});
        ClobberInfo info;
        AnalyzeInstruction(code + at, length, static_cast<uint32_t>(at), &info);
        if (info.has_target && info.target_offset < size) {
            targets.push_back(info.target_offset);
        }
        at += length;
    }
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());

    uint16_t live = 0;
    size_t count = 0;
    for (const Instruction& insn : instructions) {
        if (std::binary_search(targets.begin(), targets.end(), insn.offset)) {
            live = 0;
        }
        uint8_t target = 0;
        if (insn.length == kLoadBytes && IsTlsArrayLoadAt(code, size, insn.offset, &target)) {
            const bool redundant = elide && (live & RegBit(target)) != 0;
            if (out != nullptr) {
                out->push_back(ScannedLoad{insn.offset, target, redundant});
            }
            if (!redundant) {
                live = static_cast<uint16_t>(live | RegBit(target));
            }
            ++count;
            continue;
        }
        ClobberInfo info;
        AnalyzeInstruction(code + insn.offset, insn.length, insn.offset, &info);
        if (info.clear_live) {
            live = 0;
        }
        live = static_cast<uint16_t>(live & ~info.mask);
    }
    return count;
}

}  // namespace

size_t DecodeRuntimeFunctionRanges(const uint8_t* image, size_t image_size,
                                   std::vector<TlsCodeRange>* out) {
    if (image == nullptr || image_size < 0x100) {
        return 0;
    }
    const uint32_t pe_offset = ReadU32(image + 0x3C);
    if (pe_offset > image_size || image_size - pe_offset < 24 + 112) {
        return 0;
    }
    const uint8_t* nt = image + pe_offset;
    if (ReadU32(nt) != 0x00004550u) {
        return 0;
    }
    const uint8_t* optional = nt + 24;
    if (ReadU16(optional) != 0x20Bu) {
        return 0;
    }
    const uint32_t rva_count = ReadU32(optional + 108);
    if (rva_count <= 3u) {
        return 0;
    }
    const uint32_t table_rva = ReadU32(optional + 112 + 3 * 8);
    const uint32_t table_size = ReadU32(optional + 112 + 3 * 8 + 4);
    if (table_rva == 0 || table_size < 12u ||
        static_cast<uint64_t>(table_rva) + table_size > image_size) {
        return 0;
    }
    const uint32_t count = table_size / 12u;
    size_t decoded = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = image + table_rva + static_cast<size_t>(i) * 12u;
        const uint32_t begin = ReadU32(entry);
        const uint32_t end = ReadU32(entry + 4);
        if (begin >= end || end > image_size) {
            continue;
        }
        if (out != nullptr) {
            out->push_back(TlsCodeRange{image + begin, static_cast<size_t>(end - begin)});
        }
        ++decoded;
    }
    return decoded;
}

namespace {

bool IsLeafTerminator(const uint8_t* p, size_t len) {
    size_t i = 0;
    while (i < len) {
        const uint8_t b = p[i];
        if (b == 0x66 || b == 0x67 || b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E ||
            b == 0x64 || b == 0x65 || b == 0xF0 || b == 0xF2 || b == 0xF3 ||
            (b >= 0x40 && b <= 0x4F)) {
            ++i;
            continue;
        }
        break;
    }
    if (i >= len) {
        return false;
    }
    const uint8_t op = p[i];
    if (op == 0xC2 || op == 0xC3 || op == 0xE9 || op == 0xEB) {
        return true;
    }
    if (op == 0xFF && i + 1 < len) {
        return (((p[i + 1] >> 3) & 7u) == 4u);
    }
    return false;
}

// x64 compilers omit leaf functions (no stack allocation, no nonvolatile
// register saves) from .pdata, so their bytes live in the gaps between the
// decoded RUNTIME_FUNCTION ranges. This walks each gap looking only for
// 16-byte-aligned, cleanly decodable instruction runs that end in a return or
// tail jump and are followed only by padding up to the next 16-byte boundary.
// Inline data, switch jump tables and constant pools fail that shape and are
// never handed to the scanner.
void FindLeafGapRanges(const uint8_t* image, size_t image_size,
                       const std::vector<TlsCodeRange>& allowed,
                       const std::vector<TlsCodeRange>& functions,
                       std::vector<TlsCodeRange>* out) {
    const uintptr_t image_start = reinterpret_cast<uintptr_t>(image);
    const uintptr_t image_end = image_start + image_size;
    for (const TlsCodeRange& range : allowed) {
        if (range.start == nullptr || range.size == 0) {
            continue;
        }
        uintptr_t start = reinterpret_cast<uintptr_t>(range.start);
        uintptr_t end = start + range.size;
        if (start < image_start) {
            start = image_start;
        }
        if (end > image_end) {
            end = image_end;
        }
        if (start >= end) {
            continue;
        }
        // Functions inside this allowed range, clipped and sorted by address.
        std::vector<std::pair<uintptr_t, uintptr_t>> covered;
        for (const TlsCodeRange& function : functions) {
            if (function.start == nullptr || function.size == 0) {
                continue;
            }
            const uintptr_t f_start = reinterpret_cast<uintptr_t>(function.start);
            const uintptr_t f_end = f_start + function.size;
            if (f_end <= start || f_start >= end) {
                continue;
            }
            covered.emplace_back(f_start < start ? start : f_start,
                                 f_end > end ? end : f_end);
        }
        std::sort(covered.begin(), covered.end());
        std::vector<std::pair<uintptr_t, uintptr_t>> gaps;
        uintptr_t cursor = start;
        for (const auto& entry : covered) {
            if (entry.first > cursor) {
                gaps.emplace_back(cursor, entry.first);
            }
            if (entry.second > cursor) {
                cursor = entry.second;
            }
        }
        if (cursor < end) {
            gaps.emplace_back(cursor, end);
        }
        for (const auto& gap : gaps) {
            uintptr_t candidate = (gap.first + 15u) & ~uintptr_t{15u};
            while (candidate < gap.second) {
                const size_t function_start = static_cast<size_t>(candidate - start);
                size_t at = function_start;
                const size_t gap_end = static_cast<size_t>(gap.second - start);
                bool accepted = false;
                size_t function_end = 0;
                size_t guard = 0;
                while (at < gap_end && guard++ < 2048) {
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(start) + at;
                    const size_t remaining = gap_end - at;
                    if (p[0] == 0xCC || p[0] == 0x90) {
                        break;
                    }
                    uint8_t ignored = 0;
                    size_t length = 0;
                    if (IsTlsArrayLoadAt(p, remaining, 0, &ignored)) {
                        length = kLoadBytes;
                    } else {
                        length = X64InstructionLength(p, remaining);
                    }
                    if (length == 0 || length > remaining) {
                        break;
                    }
                    const bool terminator = IsLeafTerminator(p, length);
                    const size_t next = at + length;
                    if (terminator) {
                        // A leaf function often has internal branches that end
                        // in their own return or tail jump (for example a
                        // lazy-init check). Only a terminator followed by
                        // padding up to the next 16-byte boundary ends the
                        // function; otherwise keep decoding the code that
                        // follows the branch exit.
                        const size_t aligned_next = (next + 15u) & ~size_t{15u};
                        const size_t pad_end = aligned_next < gap_end ? aligned_next : gap_end;
                        bool padded = true;
                        for (size_t pad = next; pad < pad_end; ++pad) {
                            const uint8_t byte = *(reinterpret_cast<const uint8_t*>(start) + pad);
                            if (byte != 0xCC && byte != 0x90) {
                                padded = false;
                                break;
                            }
                        }
                        if (padded) {
                            function_end = next;
                            accepted = true;
                            break;
                        }
                    }
                    at = next;
                }
                if (accepted) {
                    out->push_back(TlsCodeRange{reinterpret_cast<const uint8_t*>(start) +
                                                    function_start,
                                                function_end - function_start});
                    const size_t advance = (function_end + 15u) & ~size_t{15u};
                    candidate = start + (advance > function_end ? advance : function_end + 1u);
                } else {
                    candidate += 16u;
                }
            }
        }
    }
}

}  // namespace

size_t FindTlsArrayLoadsInFunctions(const uint8_t* image, size_t image_size,
                                    const std::vector<TlsCodeRange>& functions,
                                    std::vector<TlsArrayLoadSite>* out) {
    if (image == nullptr) {
        return 0;
    }
    const uintptr_t image_start = reinterpret_cast<uintptr_t>(image);
    const uintptr_t image_end = image_start + image_size;
    size_t count = 0;
    for (const TlsCodeRange& function : functions) {
        if (function.start == nullptr || function.size < kLoadBytes) {
            continue;
        }
        const uintptr_t start = reinterpret_cast<uintptr_t>(function.start);
        if (start < image_start || start > image_end ||
            function.size > image_end - start) {
            continue;
        }
        std::vector<ScannedLoad> scanned;
        const size_t found = ScanFunctionLoads(function.start, function.size, false, &scanned);
        count += found;
        if (out != nullptr) {
            for (const ScannedLoad& site : scanned) {
                out->push_back(TlsArrayLoadSite{
                    static_cast<uint32_t>(start - image_start + site.offset), site.reg});
            }
        }
    }
    return count;
}

size_t FindTlsArrayLoads(const uint8_t* code, size_t size, std::vector<TlsArrayLoadSite>* out) {
    if (code == nullptr || size < kLoadBytes) {
        return 0;
    }
    size_t count = 0;
    size_t at = 0;
    while (at + kLoadBytes <= size) {
        uint8_t target = 0;
        if (IsTlsArrayLoadAt(code, size, at, &target)) {
            if (out != nullptr) {
                out->push_back(TlsArrayLoadSite{static_cast<uint32_t>(at), target});
            }
            ++count;
            at += kLoadBytes;
            continue;
        }
        const size_t length = X64InstructionLength(code + at, size - at);
        at += length == 0 ? 1 : length;
    }
    return count;
}

TlsSlot0Redirect::~TlsSlot0Redirect() { Remove(); }

#if defined(_WIN32)
namespace {

constexpr size_t kThunkTableOffset = (kBytesPerThunk * kThunkRegisters + 15u) & ~size_t{15u};
constexpr size_t kThunkTableBytes = kThunkRegisters * 12u;
constexpr size_t kThunkUnwindOffset = kThunkTableOffset + kThunkTableBytes;
constexpr size_t kThunkUnwindBytes = 48u;
constexpr size_t kThunkAllocBytes = kThunkUnwindOffset + kThunkUnwindBytes;

// Emits one UNWIND_INFO for the prologue EmitThunk writes: pushfq, the saved
// register pushes, then sub rsp, frame. The unwind slots are reversed prologue
// order as x64 unwind metadata requires, and the physical pad slot after an
// odd slot count is not part of CountOfCodes.
void BuildThunkUnwindInfo(uint8_t* dest, bool save_rax) {
    struct PrologueOp {
        uint8_t end_offset = 0;
        uint8_t unwind_op = 0;
        uint8_t op_info = 0;
        uint16_t large_size = 0;
    };
    PrologueOp ops[16];
    int count_ops = 0;
    uint8_t offset = 0;
    offset = static_cast<uint8_t>(offset + 1);  // pushfq
    ops[count_ops++] = PrologueOp{offset, 2u /*ALLOC_SMALL*/, 0, 0};
    const auto push_reg = [&](int reg) {
        offset = static_cast<uint8_t>(offset + (reg >= 8 ? 2 : 1));
        ops[count_ops++] = PrologueOp{offset, 0u /*PUSH_NONVOL*/, static_cast<uint8_t>(reg),
                                      0};
    };
    if (save_rax) {
        push_reg(0);
    }
    push_reg(1);
    push_reg(2);
    push_reg(8);
    push_reg(9);
    push_reg(10);
    push_reg(11);
    const uint32_t frame = save_rax ? 0x88u : 0x80u;
    offset = static_cast<uint8_t>(offset + 7);  // sub rsp, imm32
    ops[count_ops++] = PrologueOp{offset, 1u /*ALLOC_LARGE*/, 0,
                                  static_cast<uint16_t>(frame / 8u)};
    uint8_t slots[64] = {};
    size_t slot_bytes = 0;
    const auto add_slot = [&](uint8_t low, uint8_t high) {
        slots[slot_bytes++] = low;
        slots[slot_bytes++] = high;
    };
    for (int k = count_ops - 1; k >= 0; --k) {
        const auto& op = ops[k];
        add_slot(op.end_offset,
                 static_cast<uint8_t>((op.unwind_op & 0x0Fu) | ((op.op_info & 0x0Fu) << 4)));
        if (op.unwind_op == 1u) {
            add_slot(static_cast<uint8_t>(op.large_size & 0xFFu),
                     static_cast<uint8_t>((op.large_size >> 8) & 0xFFu));
        }
    }
    const size_t slot_count = slot_bytes / 2u;
    dest[0] = 0x01;  // Version 1, no flags
    dest[1] = offset;  // SizeOfProlog
    dest[2] = static_cast<uint8_t>(slot_count);
    dest[3] = 0x00;  // no frame register
    std::memcpy(dest + 4, slots, slot_bytes);
    size_t total = 4 + slot_bytes;
    if ((slot_count & 1u) != 0) {
        dest[total++] = 0;
        dest[total++] = 0;
    }
    (void)total;
}

}  // namespace
#endif

Status TlsSlot0Redirect::Install(uint8_t* image_base, uint32_t image_size,
                                 const std::vector<TlsCodeRange>& ranges,
                                 const TlsSlot0Options& options) {
    Remove();
    stats_ = TlsSlot0Stats{};
    if (image_base == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "TLS slot-0 redirect needs an image base");
    }

    struct PendingSite {
        uint8_t* address = nullptr;
        uint8_t reg = 0;
        bool redundant = false;
    };
    std::vector<PendingSite> sites;
    const auto scan_range = [&](const uint8_t* start, size_t size) {
        if (start == nullptr || size < kLoadBytes) {
            return;
        }
        std::vector<ScannedLoad> scanned;
        ScanFunctionLoads(start, size, options.elide_redundant_loads, &scanned);
        stats_.sites_found += scanned.size();
        ++stats_.functions_scanned;
        for (const ScannedLoad& site : scanned) {
            sites.push_back(PendingSite{const_cast<uint8_t*>(start) + site.offset, site.reg,
                                        site.redundant});
        }
    };
    const auto overlaps_allowed = [&](const TlsCodeRange& function) {
        const uintptr_t f_start = reinterpret_cast<uintptr_t>(function.start);
        const uintptr_t f_end = f_start + function.size;
        for (const TlsCodeRange& allowed : ranges) {
            if (allowed.start == nullptr || allowed.size == 0) {
                continue;
            }
            const uintptr_t a_start = reinterpret_cast<uintptr_t>(allowed.start);
            const uintptr_t a_end = a_start + allowed.size;
            if (f_start < a_end && a_start < f_end) {
                return true;
            }
        }
        return false;
    };

    bool scanned_pdata = false;
    if (options.use_pdata) {
        std::vector<TlsCodeRange> functions;
        if (DecodeRuntimeFunctionRanges(image_base, image_size, &functions) != 0) {
            scanned_pdata = true;
            for (const TlsCodeRange& function : functions) {
                if (overlaps_allowed(function)) {
                    scan_range(function.start, function.size);
                }
            }
            std::vector<TlsCodeRange> leaf_functions;
            FindLeafGapRanges(image_base, image_size, ranges, functions, &leaf_functions);
            for (const TlsCodeRange& function : leaf_functions) {
                scan_range(function.start, function.size);
            }
        }
    }
    if (!scanned_pdata) {
        for (const TlsCodeRange& range : ranges) {
            scan_range(range.start, range.size);
        }
    }
    if (sites.empty()) {
        return Status::Ok();
    }

#if defined(_WIN32)
    std::vector<uint8_t*> addresses;
    addresses.reserve(sites.size());
    for (const auto& site : sites) {
        if (!site.redundant) {
            addresses.push_back(site.address);
        }
    }
    const bool needs_thunks = !addresses.empty();
    void* thunks = nullptr;
    if (needs_thunks) {
        thunks = AllocateThunkPage(image_base, image_size, addresses, kThunkAllocBytes);
        if (thunks == nullptr) {
            return Status::Error(StatusCode::UnsupportedFormat,
                                 "No executable page within call distance of the guest image");
        }
    }
    uint8_t* thunk_of[kThunkRegisters] = {};
    size_t thunk_len[kThunkRegisters] = {};
    auto* code = static_cast<uint8_t*>(thunks);
    if (needs_thunks) {
        thunks_ = thunks;
        stats_.thunks_allocated = true;
        std::memset(code, 0xCC, kThunkAllocBytes);
        using TlsProvider = void* (*)(uintptr_t);
        void* provider = reinterpret_cast<void*>(
            static_cast<TlsProvider>(&guest::GuestTlsArrayForCurrentThread));
        Emit emit{code, 0};
        for (int reg = 0; reg < static_cast<int>(kThunkRegisters); ++reg) {
            thunk_of[reg] = code + emit.size;
            const size_t begin = emit.size;
            EmitThunk(&emit, reg, provider);
            thunk_len[reg] = emit.size - begin;
        }
        BuildThunkUnwindInfo(code + kThunkUnwindOffset, false);
        BuildThunkUnwindInfo(code + kThunkUnwindOffset + 24u, true);
        auto* table = reinterpret_cast<PRUNTIME_FUNCTION>(code + kThunkTableOffset);
        for (int reg = 0; reg < static_cast<int>(kThunkRegisters); ++reg) {
            const uint32_t begin = static_cast<uint32_t>(thunk_of[reg] - code);
            table[reg].BeginAddress = begin;
            table[reg].EndAddress = begin + static_cast<uint32_t>(thunk_len[reg]);
            table[reg].UnwindData = static_cast<DWORD>(kThunkUnwindOffset) +
                                    (reg == 0 ? 0u : 24u);
        }
        FlushInstructionCache(GetCurrentProcess(), code, kThunkAllocBytes);
        if (RtlAddFunctionTable(table, static_cast<DWORD>(kThunkRegisters),
                                reinterpret_cast<DWORD64>(thunks))) {
            thunk_table_ = table;
        }
    }

    for (const PendingSite& site : sites) {
        uint8_t* at = site.address;
        PatchedSite patched;
        patched.address = at;
        std::memcpy(patched.original, at, kLoadBytes);
        DWORD saved = 0;
        if (!MakeWritable(at, kLoadBytes, &saved)) {
            continue;
        }
        if (site.redundant) {
            uint8_t nops[kLoadBytes] = {0x90, 0x90, 0x90, 0x90, 0x90,
                                        0x90, 0x90, 0x90, 0x90};
            std::memcpy(at, nops, kLoadBytes);
            RestoreProtection(at, kLoadBytes, saved);
            FlushInstructionCache(GetCurrentProcess(), at, kLoadBytes);
            patched_.push_back(patched);
            ++stats_.sites_elided;
            continue;
        }
        const int64_t relative = static_cast<int64_t>(
            reinterpret_cast<uintptr_t>(thunk_of[site.reg]) -
            (reinterpret_cast<uintptr_t>(at) + 5));
        if (relative > 0x7FFFFFFFll || relative < -0x7FFFFFFFll) {
            RestoreProtection(at, kLoadBytes, saved);
            continue;
        }
        uint8_t patched_bytes[kLoadBytes] = {0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
        const int32_t rel32 = static_cast<int32_t>(relative);
        std::memcpy(patched_bytes + 1, &rel32, sizeof(rel32));
        std::memcpy(at, patched_bytes, kLoadBytes);
        RestoreProtection(at, kLoadBytes, saved);
        FlushInstructionCache(GetCurrentProcess(), at, kLoadBytes);
        patched_.push_back(patched);
        ++stats_.sites_patched;
    }
    return Status::Ok();
#else
    (void)sites;
    return Status::Error(StatusCode::NotImplemented,
                         "Guest TLS slot-0 redirection requires Windows x64");
#endif
}

void TlsSlot0Redirect::Remove() {
#if defined(_WIN32)
    if (thunk_table_ != nullptr) {
        RtlDeleteFunctionTable(static_cast<PRUNTIME_FUNCTION>(thunk_table_));
        thunk_table_ = nullptr;
    }
    for (auto it = patched_.rbegin(); it != patched_.rend(); ++it) {
        DWORD saved = 0;
        if (!MakeWritable(it->address, kLoadBytes, &saved)) {
            continue;
        }
        std::memcpy(it->address, it->original, kLoadBytes);
        RestoreProtection(it->address, kLoadBytes, saved);
        FlushInstructionCache(GetCurrentProcess(), it->address, kLoadBytes);
    }
    if (thunks_ != nullptr) {
        VirtualFree(thunks_, 0, MEM_RELEASE);
    }
#endif
    patched_.clear();
    thunks_ = nullptr;
    thunk_table_ = nullptr;
    stats_ = TlsSlot0Stats{};
}

}  // namespace blackwall
