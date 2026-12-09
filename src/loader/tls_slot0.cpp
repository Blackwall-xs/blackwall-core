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
constexpr size_t kBytesPerThunk = 96;
constexpr size_t kThunkRegisters = 16;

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
};

void EmitThunk(Emit* emit, int target, void* provider) {
    // Every push below is popped again, and the stack has to be 16-byte aligned
    // at the provider call: the thunk is entered by a `call` from inside a guest
    // function, so rsp % 16 is 8 here. rax carries the result back, so it is not
    // saved when it is also the target - and then the frame is one slot shorter,
    // which is why the shadow space differs between the two shapes.
    const uint8_t frame = target == 0 ? 0x20 : 0x28;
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
    emit->Bytes({0x48, 0x83, 0xEC, frame});  // sub rsp, frame (shadow space + alignment)
    emit->Bytes({0x48, 0xB8});               // mov rax, imm64
    emit->Imm64(reinterpret_cast<uint64_t>(provider));
    emit->Bytes({0xFF, 0xD0});               // call rax
    emit->Bytes({0x48, 0x83, 0xC4, frame});  // add rsp, frame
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
        ++at;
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
