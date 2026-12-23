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

uint8_t ModRmFor(int reg) {
    return static_cast<uint8_t>(0x04 | ((reg & 7) << 3));
}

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

// The thunk page is generated, not assembled: each thunk keeps every register
// and the flags the patched `mov` would have left intact, calls the provider
// once, and writes the pointer it returned into the register the original
// instruction targeted.
constexpr size_t kBytesPerThunk = 128;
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

#if defined(_WIN32)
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

}  // namespace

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

Status TlsSlot0Redirect::Install(uint8_t* image_base, uint32_t image_size,
                                 const std::vector<TlsCodeRange>& ranges) {
    Remove();
    stats_ = TlsSlot0Stats{};
    if (image_base == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "TLS slot-0 redirect needs an image base");
    }

    std::vector<std::pair<uint8_t*, uint8_t>> sites;  // instruction address, target register
    for (const TlsCodeRange& range : ranges) {
        if (range.start == nullptr || range.size < kLoadBytes) {
            continue;
        }
        std::vector<TlsArrayLoadSite> found;
        FindTlsArrayLoads(range.start, range.size, &found);
        stats_.sites_found += found.size();
        for (const TlsArrayLoadSite& site : found) {
            sites.emplace_back(const_cast<uint8_t*>(range.start) + site.offset,
                               site.target_register);
        }
    }
    if (sites.empty()) {
        return Status::Ok();
    }

#if defined(_WIN32)
    std::vector<uint8_t*> addresses;
    addresses.reserve(sites.size());
    for (const auto& site : sites) {
        addresses.push_back(site.first);
    }
    const size_t page_bytes = kBytesPerThunk * kThunkRegisters;
    void* thunks = AllocateThunkPage(image_base, image_size, addresses, page_bytes);
    if (thunks == nullptr) {
        return Status::Error(StatusCode::UnsupportedFormat,
                             "No executable page within call distance of the guest image");
    }
    thunks_ = thunks;
    stats_.thunks_allocated = true;

    auto* code = static_cast<uint8_t*>(thunks);
    std::memset(code, 0xCC, page_bytes);
    uint8_t* thunk_of[kThunkRegisters] = {};
    {
        Emit emit{code, 0};
        for (int reg = 0; reg < static_cast<int>(kThunkRegisters); ++reg) {
            thunk_of[reg] = code + emit.size;
            EmitThunk(&emit, reg, reinterpret_cast<void*>(&guest::GuestTlsArrayForCurrentThread));
        }
    }
    FlushInstructionCache(GetCurrentProcess(), code, page_bytes);

    for (const auto& site : sites) {
        uint8_t* at = site.first;
        const int64_t relative = static_cast<int64_t>(
            reinterpret_cast<uintptr_t>(thunk_of[site.second]) -
            (reinterpret_cast<uintptr_t>(at) + 5));
        if (relative > 0x7FFFFFFFll || relative < -0x7FFFFFFFll) {
            continue;
        }
        PatchedSite patched;
        patched.address = at;
        std::memcpy(patched.original, at, kLoadBytes);
        DWORD saved = 0;
        if (!MakeWritable(at, kLoadBytes, &saved)) {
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
    stats_ = TlsSlot0Stats{};
}

}  // namespace blackwall
