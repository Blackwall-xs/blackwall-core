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

#include <cstddef>
#include <cstdint>

namespace blackwall::hle {

// The console's memory-type bits.
inline constexpr uint32_t kConsoleMemGraphics = 0x10000000u;  // GPU-visible memory
inline constexpr uint32_t kConsolePage64K = 0x00400000u;      // 64 KB pages
inline constexpr uint32_t kConsolePage2M = 0x20000000u;       // 2 MB pages (host: MEM_LARGE_PAGES)

// The end of the address space a 32-bit-address-aware title wants its memory in.
inline constexpr uint64_t kLowAddressLimit = 0x100000000ull;

// A translated allocation request.
struct ConsoleAllocation {
    uint32_t host_alloc_type = 0;  // what the host's VirtualAlloc is called with
    uint32_t host_protect = 0;
    bool graphics = false;   // the caller asked for GPU-visible memory
    bool low_4gib = false;   // the result has to live below 4 GiB
};

// Translates one VirtualAlloc request. `address` is the requested address (0 for
// none), `size` the byte count, `alloc_type` and `protect` the console's values.
ConsoleAllocation TranslateConsoleAllocation(uint64_t address, uint64_t size, uint32_t alloc_type,
                                             uint32_t protect);

}  // namespace blackwall::hle
