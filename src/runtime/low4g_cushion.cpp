// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/low4g_cushion.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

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

void ReleaseCushion(void* base) {
    if (base != nullptr) {
        VirtualFree(base, 0, MEM_RELEASE);
    }
}
#else
void* ReserveCushionBelow4GiB(uint64_t) { return nullptr; }
void ReleaseCushion(void*) {}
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

std::mutex& CushionMutex() {
    static std::mutex m;
    return m;
}

Low4gCushion& ProcessCushion() {
    static Low4gCushion cushion(kLow4gCushionDefaultBytes, ReserveCushionBelow4GiB,
                                ReleaseCushion, LogToStderr);
    return cushion;
}

}  // namespace

bool Low4gCushionSwitchIsOn(const char* value) {
    if (value == nullptr || value[0] == '\0') return true;
    return std::strcmp(value, "0") != 0 && std::strcmp(value, "off") != 0 &&
           std::strcmp(value, "false") != 0 && std::strcmp(value, "OFF") != 0 &&
           std::strcmp(value, "FALSE") != 0;
}

bool Low4gCushionEnabled() {
    static const bool enabled = []() {
        const std::string value = EnvironmentValue("BLACKWALL_LOW4G_CUSHION");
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
        if (release_) release_(base_);
        base_ = nullptr;
        released = true;
    }
    if (log_) {
        log_(NoRoomLine(request_bytes, released));
        ++no_room_log_lines_;
    }
    return released;
}

bool EnsureLow4gCushionBeforeDevice() {
    if (!Low4gCushionEnabled()) return false;
    std::lock_guard<std::mutex> lock(CushionMutex());
    return ProcessCushion().Reserve();
}

bool ReleaseLow4gCushionOnNoRoom(uint64_t request_bytes) {
    std::lock_guard<std::mutex> lock(CushionMutex());
    return ProcessCushion().ReleaseForNoRoom(request_bytes);
}

void* ProcessLow4gCushionBase() {
    std::lock_guard<std::mutex> lock(CushionMutex());
    return ProcessCushion().base();
}

}  // namespace blackwall::runtime
