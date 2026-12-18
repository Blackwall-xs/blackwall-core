// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/low4g_cushion.h"

#include "blackwall/kernel/guest_virtual_query.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall::runtime {
namespace {

#if defined(_WIN32)
// VirtualAlloc2 address requirement, in the shape the API documents, so the
// cushion does not depend on the 1803 SDK definitions.
struct AddressRequirements {
    void* lowest_starting_address;
    void* highest_ending_address;
    size_t alignment;
};

struct ExtendedParameter {
    uint64_t type;
    union {
        uint64_t value;
        void* pointer;
        size_t size;
    };
};

constexpr uint64_t kMemExtendedParameterAddressRequirements = 1;

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                       ExtendedParameter*, ULONG);

VirtualAlloc2Fn HostVirtualAlloc2() {
    static VirtualAlloc2Fn fn = []() -> VirtualAlloc2Fn {
        HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        return kernelbase ? reinterpret_cast<VirtualAlloc2Fn>(
                                GetProcAddress(kernelbase, "VirtualAlloc2"))
                          : nullptr;
    }();
    return fn;
}

void* ReserveCushionBelow4GiB(uint64_t bytes) {
    VirtualAlloc2Fn va2 = HostVirtualAlloc2();
    if (va2 == nullptr) return nullptr;
    AddressRequirements requirements{};
    requirements.lowest_starting_address = reinterpret_cast<void*>(0x10000ull);
    requirements.highest_ending_address =
        reinterpret_cast<void*>(kLow4gCushionLimitBytes - 1);
    ExtendedParameter parameter{};
    parameter.type = kMemExtendedParameterAddressRequirements;
    parameter.pointer = &requirements;
    // MEM_RESERVE alone: no commit charge and no page touched.
    return va2(GetCurrentProcess(), nullptr, static_cast<SIZE_T>(bytes), MEM_RESERVE,
               PAGE_NOACCESS, &parameter, 1);
}

bool ReleaseCushion(void* base) {
    if (base == nullptr) return false;
    return VirtualFree(base, 0, MEM_RELEASE) != 0;
}
#else
void* ReserveCushionBelow4GiB(uint64_t) { return nullptr; }
bool ReleaseCushion(void*) { return false; }
#endif

bool CushionFitsBelowLimit(const void* base, uint64_t bytes) {
    const auto address = reinterpret_cast<uintptr_t>(base);
    if (address == 0 || bytes == 0) return false;
    if (address >= kLow4gCushionLimitBytes) return false;
    return bytes <= kLow4gCushionLimitBytes - address;
}

std::string ReserveLine(void* base, uint64_t bytes) {
    char line[160];
    if (base != nullptr) {
        std::snprintf(line, sizeof(line),
                      "[Blackwall][low4g] cushion reserved base=0x%016llx bytes=%llu",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(base)),
                      static_cast<unsigned long long>(bytes));
    } else {
        std::snprintf(line, sizeof(line),
                      "[Blackwall][low4g] cushion reserve failed bytes=%llu",
                      static_cast<unsigned long long>(bytes));
    }
    return line;
}

std::string NoRoomLine(uint64_t request_bytes, bool released) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "[Blackwall][low4g] no free run below 4 GiB for request bytes=%llu "
                  "cushion_released=%s",
                  static_cast<unsigned long long>(request_bytes),
                  released ? "yes" : "no");
    return line;
}

std::string EnvironmentValue(const char* name) {
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) return {};
    std::string text(value);
    std::free(value);
    return text;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

void LogToStderr(const std::string& line) {
    std::fprintf(stderr, "%s\n", line.c_str());
    std::fflush(stderr);
}

// --- The process-wide cushion state ----------------------------------------
//
// blackwall_core is a static library linked into the runner executable and
// every shim DLL, so an in-module static would give each module its own
// cushion: the shim's reserve would never be visible to the runner's release.
// The state therefore lives in one page every module of the process maps (a
// named mapping keyed by the process id), with a spin lock in that page as the
// only lock across them. The pattern follows boot_trace.cpp and av_trace.cpp,
// which share their shim-side state the same way.
struct SharedCushionState {
    volatile long lock;
    volatile long attempted;
    volatile long enabled;  // 0 undecided, 1 on, -1 off
    volatile long no_room_logged;
    uint64_t base;
    uint64_t reserve_log_lines;
    uint64_t no_room_log_lines;
};

#if defined(_WIN32)

SharedCushionState* SharedCushionPage() {
    static SharedCushionState* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallLow4gCushion-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedCushionState), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedCushionState));
            if (view != nullptr) {
                page = static_cast<SharedCushionState*>(view);
            }
        }
    });
    // A host that refused the mapping still keeps a module-local copy, so the
    // cushion stays isolated inside that module only.
    static SharedCushionState local{};
    return page != nullptr ? page : &local;
}

void LockShared(SharedCushionState& shared) {
    while (InterlockedCompareExchange(&shared.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

void UnlockShared(SharedCushionState& shared) { InterlockedExchange(&shared.lock, 0); }

#else

SharedCushionState* SharedCushionPage() {
    static SharedCushionState local{};
    return &local;
}

std::mutex& LocalCushionMutex() {
    static std::mutex m;
    return m;
}

void LockShared(SharedCushionState&) { LocalCushionMutex().lock(); }
void UnlockShared(SharedCushionState&) { LocalCushionMutex().unlock(); }

#endif

}  // namespace

bool Low4gCushionSwitchIsOn(const char* value) {
    if (value == nullptr || value[0] == '\0') return true;
    return std::strcmp(value, "0") != 0 && std::strcmp(value, "off") != 0 &&
           std::strcmp(value, "false") != 0 && std::strcmp(value, "OFF") != 0 &&
           std::strcmp(value, "FALSE") != 0;
}

bool Low4gCushionEnabled() {
    static const bool enabled = []() {
        const std::string name(kLow4gCushionEnvVar);
        const std::string value = EnvironmentValue(name.c_str());
        return Low4gCushionSwitchIsOn(value.c_str());
    }();
    return enabled;
}

Low4gCushion::Low4gCushion(uint64_t bytes, ReserveFn reserve, ReleaseFn release, LogFn log)
    : bytes_(bytes),
      reserve_(std::move(reserve)),
      release_(std::move(release)),
      log_(std::move(log)) {}

bool Low4gCushion::Reserve() {
    if (attempted_) return held();
    attempted_ = true;
    void* base = reserve_ ? reserve_(bytes_) : nullptr;
    if (base != nullptr && !CushionFitsBelowLimit(base, bytes_)) {
        if (release_) release_(base);
        base = nullptr;
    }
    base_ = base;
    if (log_) {
        log_(ReserveLine(base_, bytes_));
        ++reserve_log_lines_;
    }
    return held();
}

bool Low4gCushion::ReleaseForNoRoom(uint64_t request_bytes) {
    bool released = false;
    if (base_ != nullptr) {
        if (release_ && release_(base_)) {
            base_ = nullptr;
            released = true;
        }
    }
    if (!no_room_logged_) {
        no_room_logged_ = true;
        if (log_) {
            log_(NoRoomLine(request_bytes, released));
            ++no_room_log_lines_;
        }
    }
    return released;
}

bool EnsureLow4gCushionBeforeDevice() {
    SharedCushionState& state = *SharedCushionPage();
    bool result = false;
    bool log_now = false;
    std::string line;

    LockShared(state);
    if (state.enabled == 0) {
        const std::string name(kLow4gCushionEnvVar);
        const std::string value = EnvironmentValue(name.c_str());
        state.enabled = Low4gCushionSwitchIsOn(value.c_str()) ? 1 : -1;
    }
    if (state.enabled > 0) {
        if (state.attempted == 0) {
            state.attempted = 1;
            void* base = ReserveCushionBelow4GiB(kLow4gCushionDefaultBytes);
            if (base != nullptr &&
                !CushionFitsBelowLimit(base, kLow4gCushionDefaultBytes)) {
                ReleaseCushion(base);
                base = nullptr;
            }
            state.base = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(base));
            line = ReserveLine(base, kLow4gCushionDefaultBytes);
            ++state.reserve_log_lines;
            log_now = true;
            result = base != nullptr;
        } else {
            result = state.base != 0;
        }
    }
    UnlockShared(state);

    if (log_now) LogToStderr(line);
    return result;
}

bool ReleaseLow4gCushionOnNoRoom(uint64_t request_bytes) {
    SharedCushionState& state = *SharedCushionPage();
    bool released = false;
    bool log_now = false;
    std::string line;

    LockShared(state);
    if (state.base != 0) {
        void* base = reinterpret_cast<void*>(static_cast<uintptr_t>(state.base));
        if (ReleaseCushion(base)) {
            state.base = 0;
            released = true;
            // Issue #697: the host reservation is already free, so the
            // permission epoch moves now, whether or not the caller's retry
            // placement lands.
            blackwall::BumpGuestPermissionEpoch();
        }
    }
    if (state.no_room_logged == 0) {
        state.no_room_logged = 1;
        ++state.no_room_log_lines;
        line = NoRoomLine(request_bytes, released);
        log_now = true;
    }
    UnlockShared(state);

    if (log_now) LogToStderr(line);
    return released;
}

bool ReleaseProcessLow4gCushion() {
    SharedCushionState& state = *SharedCushionPage();
    bool released = false;
    LockShared(state);
    if (state.base != 0) {
        void* base = reinterpret_cast<void*>(static_cast<uintptr_t>(state.base));
        if (ReleaseCushion(base)) {
            state.base = 0;
            released = true;
            // Issue #697: same host release as the no-room path, same bump.
            blackwall::BumpGuestPermissionEpoch();
        }
    }
    UnlockShared(state);
    return released;
}

void* ProcessLow4gCushionBase() {
    SharedCushionState& state = *SharedCushionPage();
    LockShared(state);
    void* base = reinterpret_cast<void*>(static_cast<uintptr_t>(state.base));
    UnlockShared(state);
    return base;
}

}  // namespace blackwall::runtime
