// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/console_alloc.h"

namespace blackwall::hle {

namespace {

// The host's own VirtualAlloc bits this translation names. They are spelled out
// rather than taken from windows.h so the translation stays a pure function.
constexpr uint32_t kMemCommit = 0x00001000u;
constexpr uint32_t kMemReserve = 0x00002000u;
constexpr uint32_t kMemLargePages = 0x20000000u;

}  // namespace

ConsoleAllocation TranslateConsoleAllocation(uint64_t address, uint64_t size, uint32_t alloc_type,
                                             uint32_t protect) {
    ConsoleAllocation out;
    out.graphics = (alloc_type & kConsoleMemGraphics) != 0;
    out.host_protect = protect;

    // The console-only type bits mean nothing to the host; the 2 MB page bit is
    // the host's MEM_LARGE_PAGES and is kept.
    out.host_alloc_type = alloc_type & ~(kConsoleMemGraphics | kConsolePage64K);
    out.host_alloc_type &= ~kConsolePage64K;
    if ((alloc_type & kConsolePage2M) != 0) {
        out.host_alloc_type |= kMemLargePages;
    }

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

}  // namespace blackwall::hle
