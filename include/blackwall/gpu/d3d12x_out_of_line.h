// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The header a console device and command list keep ahead of their state, and
// the switch that decides whether a recorded command becomes an inline packet
// or a COM call.
//
// D3D12.X lets the runtime write a graphics or compute command straight into the
// list's own packet buffer. That write only happens while the buffer has room:
// the fast path compares the list's cursor (its put pointer) against its end
// (its limit pointer) and, when the cursor has reached the end, falls through to
// the interface method's vtable slot. A runner that implements only the COM
// methods therefore has to hand a title a list whose buffer is empty and a
// device that says commands are recorded out of line. Otherwise a command is
// written into bytes the proxy does not own and the method that should have run
// never does.
//
// Two consequences, and both are structural rather than decided per call:
//
//  * the device proxy's header carries the out-of-line flag set;
//  * the list proxy's header holds its put and limit pointers at the same value,
//    which is how "no room" is spelled, and the bytes between them stay zero.
//
// Nothing here is taken from a title binary. The offsets describe the layout of
// the proxies this tree builds, and the values are the ones it installs; a proxy
// whose layout drifted from this contract fails its own build, and
// `tests/test_d3d12_xs_abi.cpp` checks the live objects a title is handed
// against it.

#include <cstddef>
#include <cstdint>

namespace blackwall::gpu::d3d12x {

// ---------------------------------------------------------------------------
// 1. Proxy header layout
// ---------------------------------------------------------------------------
// Both proxies begin with their vtable pointer, because that is what a caller
// dereferences first. The console's own header fields follow it, and the packet
// buffer a list may write into sits inside that region.
inline constexpr std::uint32_t kProxyVtableOffset = 0x00;
inline constexpr std::uint32_t kDeviceRefCountOffset = 0x08;
inline constexpr std::uint32_t kDeviceSdkVersionOffset = 0x0C;
// The byte the out-of-line flag occupies on the device proxy.
inline constexpr std::uint32_t kDeviceOutOfLineOffset = 0x10;
// The list's cursor and its end, and the packet buffer they bound.
inline constexpr std::uint32_t kCmdListPutOffset = 0x18;
inline constexpr std::uint32_t kCmdListLimitOffset = 0x30;
inline constexpr std::uint32_t kCmdListInlineFirst = 0x08;
inline constexpr std::uint32_t kCmdListInlineEnd = 0x1008;

// The device header as the shim lays it out. `ref_count` is an atomic in the
// proxy and a plain word here; only the offsets matter to this contract.
struct DeviceProxyHeader {
    const void* lpVtbl;
    std::uint32_t ref_count;
    std::uint32_t sdk_version;
    std::uint8_t out_of_line;
};

// The list header's prefix: the buffer's start, both pointers, and the room
// between them.
struct CommandListProxyHeader {
    const void* lpVtbl;
    std::uint8_t inline_prefix[kCmdListPutOffset - kCmdListInlineFirst];
    const std::uint8_t* put;
    std::uint8_t inline_middle[kCmdListLimitOffset - kCmdListPutOffset - sizeof(void*)];
    const std::uint8_t* limit;
};

static_assert(offsetof(DeviceProxyHeader, lpVtbl) == kProxyVtableOffset);
static_assert(offsetof(DeviceProxyHeader, ref_count) == kDeviceRefCountOffset);
static_assert(offsetof(DeviceProxyHeader, sdk_version) == kDeviceSdkVersionOffset);
static_assert(offsetof(DeviceProxyHeader, out_of_line) == kDeviceOutOfLineOffset);
static_assert(offsetof(CommandListProxyHeader, lpVtbl) == kProxyVtableOffset);
static_assert(offsetof(CommandListProxyHeader, put) == kCmdListPutOffset);
static_assert(offsetof(CommandListProxyHeader, limit) == kCmdListLimitOffset);

// ---------------------------------------------------------------------------
// 2. The out-of-line decision
// ---------------------------------------------------------------------------
// Answers whether a command recorded on a list may be written into the list's
// packet buffer instead of being dispatched through its vtable slot.
//
// Two independent conditions close the fast path, and both are checked rather
// than one being trusted: the device's flag, and the room the two pointers
// describe. A proxy that lost either half is then caught, not half trusted.
// Implemented in `src/gpu/d3d12x_translate.cpp`, so the rule is testable with no
// device.
bool InlinePacketAllowed(bool out_of_line, const std::uint8_t* put,
                         const std::uint8_t* limit);

// The header state an out-of-line proxy installs: the flag on, the cursor at the
// end pointer, and neither pointer naming a buffer.
struct OutOfLineHeaderState {
    bool out_of_line = true;
    const std::uint8_t* put = nullptr;
    const std::uint8_t* limit = nullptr;
};

inline constexpr OutOfLineHeaderState kOutOfLineHeaderState{};

// The predicate applied to the state every proxy of this tree installs. It is
// false by construction, which is what makes the vtable the only path a
// recorded command can take.
inline bool OutOfLineHeaderForcesVtable(bool out_of_line, const std::uint8_t* put,
                                        const std::uint8_t* limit) {
    return !InlinePacketAllowed(out_of_line, put, limit);
}

}  // namespace blackwall::gpu::d3d12x
