// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#include "blackwall/runtime/thread_dump.h"

// The instant D3D12 device-lost trap.
//
// A device removal is reported by D3D12 through OutputDebugString on the
// thread that made the call, long before the guest notices a failed fence
// wait and by then the calling thread has moved on. The trap hears the
// message the moment it is emitted and stops there: OutputDebugString is
// delivered as a first-chance exception (DBG_PRINTEXCEPTION_C for ANSI,
// DBG_PRINTEXCEPTION_WIDE_C for wide strings) that a vectored handler sees
// before anything else, on the very thread that printed it. When the message
// names the removal ("Removing"), the trap captures that thread's call stack
// in place and hands the message plus the stack to a callback - no hooks, no
// polling, no suspension race.
//
// Opt-in: `BLACKWALL_D3D_LOST_TRAP=1`. The handler is passive for every
// message it does not match and always continues the exception, so the debug
// output still behaves exactly as it would without the trap.

namespace blackwall::runtime {

/// Called on the printing thread, inside the exception dispatch, for a
/// message that matched. `message` is the debug text with device-removal
/// content; the frames are the calling thread's stack at the instant of the
/// message. The callback must not call OutputDebugString (re-entry) and must
/// not unwind past its return.
using DeviceLostTrapCallback = void (*)(const char* message, uint32_t thread_id,
                                        const StackFrameRecord* frames,
                                        unsigned frame_count, bool truncated,
                                        void* user);

/// True when the environment asks for the trap (`BLACKWALL_D3D_LOST_TRAP=1`).
bool DeviceLostTrapWantedByEnvironment();

/// Installs the trap. `callback` is required. Returns false when it is
/// already installed or the vectored-handler registration failed. The trap
/// stays passive until a matching message arrives.
bool InstallDeviceLostTrap(DeviceLostTrapCallback callback, void* user);

/// Removes the trap again.
void RemoveDeviceLostTrap();

/// True between Install and Remove.
bool DeviceLostTrapInstalled();

/// The message match the trap uses, exposed for the test: true when the debug
/// text names a device removal. Matching is case-insensitive and looks for
/// the phrasing D3D12 and DXGI use ("removing device", "device removed",
/// "device-lost").
bool MessageNamesDeviceRemoval(const char* message, size_t len);

}  // namespace blackwall::runtime
