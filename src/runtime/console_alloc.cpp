// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "blackwall/runtime/console_alloc.h"

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <limits>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall::hle {

namespace {

// The host's own VirtualAlloc bits this translation names. They are spelled out
// rather than taken from windows.h so the translation stays a pure function.
constexpr uint32_t kMemCommit = 0x00001000u;
constexpr uint32_t kMemReserve = 0x00002000u;
constexpr uint32_t kMemLargePages = 0x20000000u;
constexpr uint32_t kErrorInvalidParameter = 87u;
constexpr uint32_t kErrorNotSupported = 50u;

bool TrimmedSwitchIsOn(const char* value) {
    if (value == nullptr) return false;
    while (*value != '\0' && std::isspace(static_cast<unsigned char>(*value)) != 0) ++value;
    size_t length = 0;
    while (value[length] != '\0') ++length;
    while (length > 0 && std::isspace(static_cast<unsigned char>(value[length - 1])) != 0) --length;
    char word[8] = {};
    if (length == 0 || length >= sizeof(word)) return false;
    for (size_t i = 0; i < length; ++i) {
        word[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
    }
    if (length == 1) return word[0] == '1';
    if (length == 2) return word[0] == 'o' && word[1] == 'n';
    if (length == 4) return word[0] == 't' && word[1] == 'r' && word[2] == 'u' && word[3] == 'e';
    return false;
}

bool AlignSizeUp(size_t value, uint64_t alignment, size_t* out) {
    if (out == nullptr || alignment == 0 || (alignment & (alignment - 1)) != 0) return false;
    const uint64_t add = alignment - 1;
    if (static_cast<uint64_t>(value) > std::numeric_limits<uint64_t>::max() - add) return false;
    const uint64_t aligned = (static_cast<uint64_t>(value) + add) & ~add;
    if (aligned > std::numeric_limits<size_t>::max()) return false;
    *out = static_cast<size_t>(aligned);
    return true;
}

std::atomic<uint64_t> g_large_page_attempts{0};
std::atomic<uint64_t> g_large_page_allocations{0};
std::atomic<uint64_t> g_large_page_fallbacks{0};
std::atomic<uint64_t> g_large_page_fallback_failures{0};

#if defined(_WIN32)

bool HostAcquireLockMemoryPrivilege(void* /*context*/, uint32_t* out_error) {
    if (out_error != nullptr) *out_error = 0;
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) ==
        FALSE) {
        if (out_error != nullptr) *out_error = static_cast<uint32_t>(GetLastError());
        return false;
    }
    LUID luid{};
    // SE_LOCK_MEMORY_NAME as a wide literal for LookupPrivilegeValueW.
    constexpr wchar_t kSeLockMemoryPrivilegeName[] = L"SeLockMemoryPrivilege";
    if (LookupPrivilegeValueW(nullptr, kSeLockMemoryPrivilegeName, &luid) == FALSE) {
        if (out_error != nullptr) *out_error = static_cast<uint32_t>(GetLastError());
        CloseHandle(token);
        return false;
    }
    TOKEN_PRIVILEGES privileges{};
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Luid = luid;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    SetLastError(ERROR_SUCCESS);
    const BOOL adjusted = AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
    const DWORD adjust_error = GetLastError();
    CloseHandle(token);
    if (adjusted == FALSE) {
        if (out_error != nullptr) {
            *out_error = static_cast<uint32_t>(
                adjust_error != ERROR_SUCCESS ? adjust_error : ERROR_GEN_FAILURE);
        }
        return false;
    }
    // AdjustTokenPrivileges answers TRUE even when the token does not hold the
    // privilege; the documented signal is ERROR_NOT_ALL_ASSIGNED.
    if (adjust_error == ERROR_NOT_ALL_ASSIGNED) {
        if (out_error != nullptr) *out_error = static_cast<uint32_t>(ERROR_NOT_ALL_ASSIGNED);
        return false;
    }
    return true;
}

uint64_t HostLargePageMinimum(void* /*context*/) {
    return static_cast<uint64_t>(GetLargePageMinimum());
}

void* HostConsoleAllocate(void* /*context*/, void* address, size_t size, uint32_t alloc_type,
                          uint32_t protect, uint32_t* out_error) {
    SetLastError(ERROR_SUCCESS);
    void* result =
        VirtualAlloc(address, size, static_cast<DWORD>(alloc_type), static_cast<DWORD>(protect));
    if (out_error != nullptr) {
        *out_error = result != nullptr ? 0u : static_cast<uint32_t>(GetLastError());
    }
    return result;
}

#endif

}  // namespace

ConsoleAllocation TranslateConsoleAllocation(uint64_t address, uint64_t size, uint32_t alloc_type,
                                             uint32_t protect, bool enable_large_pages) {
    ConsoleAllocation out;
    out.graphics = (alloc_type & kConsoleMemGraphics) != 0;
    out.large_pages = (alloc_type & kConsolePage2M) != 0;
    out.host_protect = protect;

    // The console-only type bits mean nothing to the host; the 2 MB page bit
    // maps to host MEM_LARGE_PAGES only when the opt-in switch is armed.
    out.host_alloc_type = alloc_type & ~(kConsoleMemGraphics | kConsolePage64K);
    out.host_alloc_type &= ~kMemLargePages;
    if (out.large_pages && enable_large_pages) {
        out.host_alloc_type |= kMemLargePages;
    }
    out.host_large_pages = (out.host_alloc_type & kMemLargePages) != 0;

    // A title keeps its 32-bit-address-aware structures below 4 GiB and treats a
    // reservation that lands high as a failure. A request that names such an
    // address, or that reserves (without committing) a region that fits there, is
    // marked so the hook can place it low when the exact address is taken.
    const bool named_low = address != 0 && address < kLowAddressLimit &&
                           size <= kLowAddressLimit - address;
    const bool reserve_only = (alloc_type & kMemReserve) != 0 && (alloc_type & kMemCommit) == 0;
    out.low_4gib = named_low || (reserve_only && size != 0 && size < kLowAddressLimit);
    return out;
}

bool LargePagesEnabledFromEnvironment() {
    return TrimmedSwitchIsOn(std::getenv(kLargePagesSwitchName));
}

LargePageSupport ProbeLargePageSupport(bool armed, const LargePageProbeOps& ops) {
    LargePageSupport support;
    support.armed = armed;
    if (!armed) return support;
    if (ops.acquire_lock_memory_privilege == nullptr || ops.large_page_minimum == nullptr) {
        support.privilege_error = kErrorNotSupported;
        return support;
    }
    uint32_t error = 0;
    if (!ops.acquire_lock_memory_privilege(ops.context, &error)) {
        support.privilege_error = error != 0 ? error : kErrorNotSupported;
        return support;
    }
    support.privilege_available = true;
    support.large_page_minimum = ops.large_page_minimum(ops.context);
    support.available = support.large_page_minimum != 0;
    if (!support.available) support.privilege_error = kErrorNotSupported;
    return support;
}

LargePageProbeOps HostLargePageProbeOps() {
    LargePageProbeOps ops;
#if defined(_WIN32)
    ops.context = nullptr;
    ops.acquire_lock_memory_privilege = &HostAcquireLockMemoryPrivilege;
    ops.large_page_minimum = &HostLargePageMinimum;
#endif
    return ops;
}

const LargePageSupport& HostLargePageSupport() {
    static const LargePageSupport support = []() {
        if (!LargePagesEnabledFromEnvironment()) return LargePageSupport{};
        return ProbeLargePageSupport(true, HostLargePageProbeOps());
    }();
    return support;
}

bool LargePagesAvailable() { return HostLargePageSupport().available; }

uint64_t LargePageMinimumBytes() { return HostLargePageSupport().large_page_minimum; }

ConsoleLargePageAllocation AllocateConsoleLargePage(void* address, size_t size,
                                                    uint32_t host_alloc_type, uint32_t protect,
                                                    bool requested_large_pages,
                                                    const LargePageSupport& support,
                                                    const ConsoleLargePageOps& ops) {
    ConsoleLargePageAllocation result;
    result.requested_large_pages = requested_large_pages;
    if (ops.allocate == nullptr) {
        result.first_error = kErrorInvalidParameter;
        result.fallback_error = kErrorInvalidParameter;
        return result;
    }
    if (requested_large_pages) {
        g_large_page_attempts.fetch_add(1, std::memory_order_relaxed);
    }

    const bool can_try_large = requested_large_pages && support.armed && support.available &&
                               support.large_page_minimum != 0;
    if (can_try_large) {
        size_t large_size = 0;
        result.large_attempted = true;
        if (!AlignSizeUp(size, support.large_page_minimum, &large_size) || large_size == 0) {
            result.first_error = kErrorInvalidParameter;
        } else {
            const uint32_t large_type =
                (host_alloc_type & ~kMemLargePages) | kMemLargePages | kMemReserve | kMemCommit;
            uint32_t error = 0;
            void* large =
                ops.allocate(ops.context, address, large_size, large_type, protect, &error);
            result.first_error = error;
            if (large != nullptr) {
                result.address = large;
                result.used_large_pages = true;
                result.size = large_size;
                g_large_page_allocations.fetch_add(1, std::memory_order_relaxed);
                return result;
            }
        }
    } else if (requested_large_pages) {
        result.first_error = support.armed ? support.privilege_error : 0u;
    }

    if (requested_large_pages) {
        g_large_page_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }

    size_t standard_size = size;
    if (requested_large_pages && !AlignSizeUp(size, kConsoleFallbackPageBytes, &standard_size)) {
        result.fallback_error = kErrorInvalidParameter;
        g_large_page_fallback_failures.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    const uint32_t standard_type = host_alloc_type & ~kMemLargePages;
    uint32_t error = 0;
    void* allocation =
        ops.allocate(ops.context, address, standard_size, standard_type, protect, &error);
    result.address = allocation;
    result.size = standard_size;
    result.fell_back = requested_large_pages;
    result.fallback_error = error;
    if (allocation == nullptr && requested_large_pages) {
        g_large_page_fallback_failures.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

ConsoleLargePageOps HostConsoleLargePageOps() {
    ConsoleLargePageOps ops;
#if defined(_WIN32)
    ops.context = nullptr;
    ops.allocate = &HostConsoleAllocate;
#endif
    return ops;
}

ConsoleLargePageAllocation AllocateHostConsoleLargePage(void* address, size_t size,
                                                        uint32_t host_alloc_type, uint32_t protect,
                                                        bool requested_large_pages,
                                                        const LargePageSupport& support) {
    return AllocateConsoleLargePage(address, size, host_alloc_type, protect, requested_large_pages,
                                    support, HostConsoleLargePageOps());
}

LargePageTelemetry LargePageTelemetrySnapshot() {
    LargePageTelemetry telemetry;
    telemetry.attempts = g_large_page_attempts.load(std::memory_order_relaxed);
    telemetry.large_allocations = g_large_page_allocations.load(std::memory_order_relaxed);
    telemetry.fallbacks = g_large_page_fallbacks.load(std::memory_order_relaxed);
    telemetry.fallback_failures = g_large_page_fallback_failures.load(std::memory_order_relaxed);
    return telemetry;
}

void ResetLargePageTelemetryForTest() {
    g_large_page_attempts.store(0, std::memory_order_relaxed);
    g_large_page_allocations.store(0, std::memory_order_relaxed);
    g_large_page_fallbacks.store(0, std::memory_order_relaxed);
    g_large_page_fallback_failures.store(0, std::memory_order_relaxed);
}

}  // namespace blackwall::hle
