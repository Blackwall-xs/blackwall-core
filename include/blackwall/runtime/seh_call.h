// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

// The SEH wrapper around a call into the guest.
//
// The first-chance tracer in `crash_report.cpp` prints from the vectored
// chain, which runs before any frame-based handler. That covers the record
// itself; what it cannot cover is a fault the guest's own SEH swallows: the
// title's handler eats the AV, execution carries on with the value the fault
// was chasing, and the run dies later somewhere that names nothing. The
// wrapper below sits directly around the call into the guest entry, so its
// filter runs during the second pass for every exception that survives the
// guest's handlers and prints the shim-result ring before the search goes on
// to the unhandled filter the crash report owns.
//
// The wrapper must not own a frame the C++ unwinder describes, so it lives in
// its own translation unit with no local objects and returns through plain
// out-params. On a host without SEH it is the direct call, unchanged.

namespace blackwall {

// Issue #834: the application-defined exception the d3d12_xs shim raises when
// the published maximum-frames cap stops a title on its Nth presented frame.
// SehCallGuest handles it as the clean wind-down a synthetic title's return 0
// takes (exit code 0), and the crash tracer ignores it, so the runner still
// writes the boot report as a Clean exit with the presented frame count. The
// value is in the application-defined range (bit 29 set) and names no NTSTATUS,
// DXGI or C++ exception code.
inline constexpr uint32_t kGuestCleanStopExceptionCode = 0xE0B4A001u;

// Calls `fn(ctx)` under an SEH guard. On a clean return, `*out_exit_code`
// carries the call's own int result and the answer is 0. On a fault the
// wrapper does not return at all: its filter notes the ring once and answers
// EXCEPTION_CONTINUE_SEARCH, so the search goes on to the crash report's
// unhandled filter and any handler further out. The one exception it handles
// is kGuestCleanStopExceptionCode (issue #834): the call returns 0 and
// `*out_exit_code` is set to 0. A caller that must survive a fault wraps this
// call in its own handler; the unit test shows the shape.
uint32_t SehCallGuest(uint64_t (*fn)(void*), void* ctx, int* out_exit_code);

}  // namespace blackwall
