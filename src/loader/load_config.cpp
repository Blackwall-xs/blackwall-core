// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/load_config.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <string>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace blackwall {

namespace {

#if defined(_WIN32)

bool RangeInImage(uint64_t va, uint64_t length, uint64_t image_base, uint32_t image_size) {
    if (va < image_base) {
        return false;
    }
    const uint64_t offset = va - image_base;
    return offset < image_size && length <= static_cast<uint64_t>(image_size) - offset;
}

uint8_t* AddressInImage(uint8_t* image_base, uint64_t image_base_va, uint64_t va) {
    return image_base + (va - image_base_va);
}

uint64_t ReadPointer(const uint8_t* at) {
    uint64_t value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
}

void WritePointer(uint8_t* at, uint64_t value) {
    DWORD saved = 0;
    if (VirtualProtect(at, sizeof(value), PAGE_READWRITE, &saved)) {
        std::memcpy(at, &value, sizeof(value));
        DWORD ignored = 0;
        VirtualProtect(at, sizeof(value), saved, &ignored);
    }
}

// Control Flow Guard calls the check function before an indirect call; the
// guest image is not in the host's CFG bitmap, so the check accepts every
// address it is handed instead of failing the call.
void __fastcall GuestGuardCheck(void* /*target*/) {}

// The dispatch function is different: the MSVC contract hands it the call
// target in RAX and it must transfer control to RAX (the in-image
// implementation is a literal `jmp rax`). A C++ function cannot express a tail
// jump to a value that arrived in a register, so the replacement is the two
// emitted bytes FF E0 on a runner-owned executable page, not a compiled
// function. A function that returned the target instead would silently turn
// every indirect call in the image into a no-op that answers with whatever
// RCX held, which is how a title reaches a null-pointer read with a bogus
// success HRESULT.
constexpr uint8_t kGuardDispatchThunk[] = {0xFF, 0xE0};  // jmp rax

Status MakeGuardDispatchThunk(void** out_thunk) {
    void* page = VirtualAlloc(nullptr, sizeof(kGuardDispatchThunk), MEM_COMMIT | MEM_RESERVE,
                              PAGE_READWRITE);
    if (page == nullptr) {
        return Status::Error(StatusCode::OutOfMemory,
                             "Cannot allocate the CFG dispatch thunk page");
    }
    std::memcpy(page, kGuardDispatchThunk, sizeof(kGuardDispatchThunk));
    FlushInstructionCache(GetCurrentProcess(), page, sizeof(kGuardDispatchThunk));
    DWORD old_protect = 0;
    if (!VirtualProtect(page, sizeof(kGuardDispatchThunk), PAGE_EXECUTE_READ, &old_protect)) {
        const DWORD error = GetLastError();
        VirtualFree(page, 0, MEM_RELEASE);
        return Status::Error(StatusCode::DeviceError,
                             "Cannot make the CFG dispatch thunk executable (error " +
                             std::to_string(error) + ")");
    }
    *out_thunk = page;
    return Status::Ok();
}

// A per-image cookie value. It only has to be a value the image can read back
// unchanged; the console run makes no claim about host-side mitigation.
uint64_t MakeCookie(uint64_t image_base) {
    // Images can be mapped from more than one thread, so the counter is atomic:
    // two images must never be handed the same cookie value.
    static std::atomic<uint64_t> counter{0};
    const uint64_t count = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    return 0x5AFE000000000000ull ^ (image_base << 16) ^ (GetTickCount64() << 20) ^ (count * 0x9E3779B97F4A7C15ull);
}

#endif

}  // namespace

Status PrepareLoadConfig(uint8_t* image_base, uint32_t image_size, const void* directory,
                         uint32_t directory_size, LoadConfigState* out) {
    if (out == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "LOAD_CONFIG needs somewhere to record its changes");
    }
    *out = LoadConfigState{};
#if !defined(_WIN32)
    (void)image_base;
    (void)image_size;
    (void)directory;
    (void)directory_size;
    return Status::Error(StatusCode::NotImplemented, "LOAD_CONFIG handling requires Windows x64");
#else
    if (image_base == nullptr || directory == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "LOAD_CONFIG needs the image and the directory");
    }
    const uint64_t image_base_va = reinterpret_cast<uint64_t>(image_base);
    const uint64_t directory_va = reinterpret_cast<uint64_t>(directory);
    if (!RangeInImage(directory_va, sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64), image_base_va,
                      image_size)) {
        return Status::Error(StatusCode::ParseError, "LOAD_CONFIG directory exceeds PE image size");
    }
    const auto* config = static_cast<const IMAGE_LOAD_CONFIG_DIRECTORY64*>(directory);
    // Both sizes bound what may be read: the directory entry's Size and the
    // struct's own Size, which older images set to a shorter prefix.
    size_t available = sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64);
    if (directory_size != 0) {
        available = std::min<size_t>(available, directory_size);
    }
    if (config->Size != 0) {
        available = std::min<size_t>(available, config->Size);
    }
    if (available < sizeof(uint32_t)) {
        return Status::Error(StatusCode::ParseError, "LOAD_CONFIG directory is truncated");
    }
    out->directory_address = directory_va;
    out->directory_size = static_cast<uint32_t>(available);

    auto field = [&](size_t offset) -> uint8_t* {
        return AddressInImage(image_base, image_base_va, directory_va) + offset;
    };
    uint8_t* config_writable = AddressInImage(image_base, image_base_va, directory_va);

    // 1. The stack cookie.
    if (sizeof(uint64_t) + offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, SecurityCookie) <= available) {
        const uint64_t cookie_va = config->SecurityCookie;
        if (!RangeInImage(cookie_va, sizeof(uint64_t), image_base_va, image_size)) {
            void* memory = VirtualAlloc(nullptr, sizeof(uint64_t), MEM_COMMIT | MEM_RESERVE,
                                        PAGE_READWRITE);
            if (memory == nullptr) {
                return Status::Error(StatusCode::OutOfMemory,
                                     "Cannot allocate the guest image's security cookie");
            }
            const uint64_t cookie = MakeCookie(image_base_va);
            std::memcpy(memory, &cookie, sizeof(cookie));
            out->cookie_field_address = reinterpret_cast<uint64_t>(field(offsetof(
                IMAGE_LOAD_CONFIG_DIRECTORY64, SecurityCookie)));
            out->cookie_original = cookie_va;
            out->cookie_memory = memory;
            out->cookie_replaced = true;
            WritePointer(reinterpret_cast<uint8_t*>(out->cookie_field_address),
                         reinterpret_cast<uint64_t>(memory));
        }
    }

    // 2. The Control Flow Guard check and dispatch function pointers. Both
    //    directory fields name a variable that holds the function address; the
    //    variable has to be inside the image for the rewrite to be safe. Each
    //    field is inspected before anything is allocated for it, so a pointer
    //    that names memory outside the image is refused without leaving a
    //    runner page behind to clean up.
    struct GuardVariable {
        uint8_t* variable = nullptr;
        uint64_t current = 0;
        bool present = false;
    };
    const auto inspect_guard = [&](size_t field_offset, const char** why) -> GuardVariable {
        GuardVariable found;
        if (sizeof(uint64_t) + field_offset > available) {
            return found;
        }
        uint64_t original = 0;
        std::memcpy(&original, config_writable + field_offset, sizeof(uint64_t));
        if (original == 0) {
            return found;
        }
        if (!RangeInImage(original, sizeof(uint64_t), image_base_va, image_size)) {
            *why = "LOAD_CONFIG guard pointer exceeds PE image size";
            return found;
        }
        found.variable = AddressInImage(image_base, image_base_va, original);
        found.current = ReadPointer(found.variable);
        found.present = found.current != 0;
        return found;
    };

    const char* guard_why = nullptr;
    const GuardVariable check = inspect_guard(
        offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, GuardCFCheckFunctionPointer), &guard_why);
    if (guard_why != nullptr) {
        RestoreLoadConfig(out);
        return Status::Error(StatusCode::ParseError, guard_why);
    }
    if (check.present) {
        WritePointer(check.variable, reinterpret_cast<uint64_t>(&GuestGuardCheck));
        out->guard_check_slot = reinterpret_cast<uint64_t>(check.variable);
        out->guard_check_original = check.current;
        out->guard_replaced = true;
    }
    guard_why = nullptr;
    const GuardVariable dispatch = inspect_guard(
        offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, GuardCFDispatchFunctionPointer), &guard_why);
    if (guard_why != nullptr) {
        RestoreLoadConfig(out);
        return Status::Error(StatusCode::ParseError, guard_why);
    }
    if (dispatch.present) {
        void* dispatch_thunk = nullptr;
        const Status thunk_st = MakeGuardDispatchThunk(&dispatch_thunk);
        if (!thunk_st.ok()) {
            RestoreLoadConfig(out);
            return thunk_st;
        }
        out->guard_dispatch_thunk = dispatch_thunk;
        WritePointer(dispatch.variable, reinterpret_cast<uint64_t>(dispatch_thunk));
        out->guard_dispatch_slot = reinterpret_cast<uint64_t>(dispatch.variable);
        out->guard_dispatch_original = dispatch.current;
        out->guard_replaced = true;
    }

    out->applied = true;
    return Status::Ok();
#endif
}

void RestoreLoadConfig(LoadConfigState* state) {
    if (state == nullptr) {
        return;
    }
#if defined(_WIN32)
    if (state->guard_check_slot != 0) {
        WritePointer(reinterpret_cast<uint8_t*>(state->guard_check_slot),
                     state->guard_check_original);
    }
    if (state->guard_dispatch_slot != 0) {
        WritePointer(reinterpret_cast<uint8_t*>(state->guard_dispatch_slot),
                     state->guard_dispatch_original);
    }
    if (state->cookie_replaced && state->cookie_field_address != 0) {
        WritePointer(reinterpret_cast<uint8_t*>(state->cookie_field_address),
                     state->cookie_original);
    }
    if (state->cookie_memory != nullptr) {
        VirtualFree(state->cookie_memory, 0, MEM_RELEASE);
    }
    if (state->guard_dispatch_thunk != nullptr) {
        VirtualFree(state->guard_dispatch_thunk, 0, MEM_RELEASE);
    }
#endif
    *state = LoadConfigState{};
}

}  // namespace blackwall
