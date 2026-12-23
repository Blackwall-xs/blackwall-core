// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What a title asks VirtualAlloc for, and what the host may be asked for.
//
// A console title passes allocation types a PC does not have: MEM_GRAPHICS marks
// memory the GPU reads, 0x00400000 selects 64 KB pages and 0x20400000 selects
// them together with the 2 MB page bit. None of those bits mean anything to
// Win32's VirtualAlloc, and a request that carries them is refused outright, so
// they are translated instead of forwarded. The translation is a separate pure
// function because it is the part worth testing on its own.
//
// The second console habit is address space: a title compiled to keep its
// structures below 4 GiB reserves there and treats a reservation that lands high
// as a failure. Such a request is marked `low_4gib` here, and the hook places it
// below 4 GiB when the host will not honour the exact address.
//
// Issue #1074: the console's 2 MB page bit is backed by host MEM_LARGE_PAGES
// only when the class B switch BLACKWALL_LARGE_PAGES is armed and the process
// can acquire SeLockMemoryPrivilege. With the switch unset the host type never
// carries MEM_LARGE_PAGES, and a refused privilege or a refused large-page
// allocation falls back to an ordinary 64 KiB commit while a telemetry counter
// records the fallback.

#include <cstddef>
#include <cstdint>

namespace blackwall::hle {

// The console's memory-type bits.
inline constexpr uint32_t kConsoleMemGraphics = 0x10000000u;  // GPU-visible memory
inline constexpr uint32_t kConsolePage64K = 0x00400000u;      // 64 KB pages
inline constexpr uint32_t kConsolePage2M = 0x20000000u;       // 2 MB pages (host: MEM_LARGE_PAGES)

// The end of the address space a 32-bit-address-aware title wants its memory in.
inline constexpr uint64_t kLowAddressLimit = 0x100000000ull;

// Issue #1074: the class B switch that opts into 2 MiB MEM_LARGE_PAGES backing.
inline constexpr char kLargePagesSwitchName[] = "BLACKWALL_LARGE_PAGES";

// The fallback commit granularity when 2 MiB large pages are unavailable or
// refused: the console's 64 KiB frame, not the host's 4 KiB base page.
inline constexpr uint64_t kConsoleFallbackPageBytes = 64ull * 1024ull;

// A translated allocation request.
struct ConsoleAllocation {
    uint32_t host_alloc_type = 0;  // what the host's VirtualAlloc is called with
    uint32_t host_protect = 0;
    bool graphics = false;        // the caller asked for GPU-visible memory
    bool low_4gib = false;        // the result has to live below 4 GiB
    bool large_pages = false;     // the console asked for the 2 MB page bit
    bool host_large_pages = false;  // the translated host type carries MEM_LARGE_PAGES
};

// Translates one VirtualAlloc request. `address` is the requested address (0 for
// none), `size` the byte count, `alloc_type` and `protect` the console's values.
// `enable_large_pages` is false by default, so an ordinary call never asks the
// host for MEM_LARGE_PAGES; the runner passes the opt-in switch decision here.
ConsoleAllocation TranslateConsoleAllocation(uint64_t address, uint64_t size, uint32_t alloc_type,
                                             uint32_t protect, bool enable_large_pages = false);

// True only for 1, on or true (case-insensitive); unset, empty or any other
// value leaves the class B large-page switch off.
bool LargePagesEnabledFromEnvironment();

// Issue #1074: the capability probe and privilege acquisition are injectable so
// tests can exercise the unprivileged and switched-off paths without elevation.
struct LargePageProbeOps {
    void* context = nullptr;
    // Enables SeLockMemoryPrivilege on the process token. Answers true only
    // when the privilege was assigned and enabled; answers false with the
    // host error (ERROR_NOT_ALL_ASSIGNED when the token does not hold it).
    bool (*acquire_lock_memory_privilege)(void* context, uint32_t* out_error) = nullptr;
    // Answers the host's large-page minimum, or zero when the host has none.
    uint64_t (*large_page_minimum)(void* context) = nullptr;
};

struct LargePageSupport {
    bool armed = false;             // the opt-in switch requested large pages
    bool privilege_available = false;
    bool available = false;         // privilege acquired and minimum is non-zero
    uint32_t privilege_error = 0;   // ERROR_NOT_ALL_ASSIGNED when not held
    uint64_t large_page_minimum = 0;
};

// Probes once, only when armed. With armed false no callback is invoked.
LargePageSupport ProbeLargePageSupport(bool armed, const LargePageProbeOps& ops);
LargePageProbeOps HostLargePageProbeOps();

// The cached host answer for this process. The environment switch is read once
// on first use, so an unarmed process never probes the token or calls
// GetLargePageMinimum.
const LargePageSupport& HostLargePageSupport();
bool LargePagesAvailable();
uint64_t LargePageMinimumBytes();

// Issue #1074: the allocation seam and telemetry. `allocate` maps to VirtualAlloc
// on the host and to a fake in tests. A request that asked for the console's
// 2 MB page bit but cannot use large pages (switch off, privilege missing, or
// the large-page call refused) is retried with MEM_LARGE_PAGES removed and the
// fallback page size, and the fallback counter records it.
struct ConsoleLargePageOps {
    void* context = nullptr;
    void* (*allocate)(void* context, void* address, size_t size, uint32_t alloc_type,
                      uint32_t protect, uint32_t* out_error) = nullptr;
};

struct ConsoleLargePageAllocation {
    void* address = nullptr;
    bool requested_large_pages = false;
    bool used_large_pages = false;
    bool fell_back = false;
    bool large_attempted = false;
    uint32_t first_error = 0;
    uint32_t fallback_error = 0;
    size_t size = 0;
};

ConsoleLargePageAllocation AllocateConsoleLargePage(void* address, size_t size,
                                                    uint32_t host_alloc_type, uint32_t protect,
                                                    bool requested_large_pages,
                                                    const LargePageSupport& support,
                                                    const ConsoleLargePageOps& ops);
ConsoleLargePageOps HostConsoleLargePageOps();
ConsoleLargePageAllocation AllocateHostConsoleLargePage(void* address, size_t size,
                                                        uint32_t host_alloc_type, uint32_t protect,
                                                        bool requested_large_pages,
                                                        const LargePageSupport& support);

struct LargePageTelemetry {
    uint64_t attempts = 0;
    uint64_t large_allocations = 0;
    uint64_t fallbacks = 0;
    uint64_t fallback_failures = 0;
};

LargePageTelemetry LargePageTelemetrySnapshot();
void ResetLargePageTelemetryForTest();

}  // namespace blackwall::hle
