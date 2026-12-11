// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// The all-thread stack dumper for bring-up forensics.
//
// When a run hangs or a device is dropped, the interesting evidence is every
// thread's call stack, and the usual ways to get it all deadlock with the very
// thing being diagnosed: the toolhelp snapshot takes the loader lock, the CRT
// printf takes the stdio lock, and an allocation can take the heap lock a
// crashed thread already holds. The dump path here avoids all three. Threads
// are enumerated with ntdll!NtGetNextThread (no snapshot, no lock), stacks are
// walked with RtlVirtualUnwind straight out of the module metadata, and the
// text is written with one raw WriteFile per buffer - no heap allocation and
// no CRT lock on the way out.

namespace blackwall::runtime {

/// Frames one walk can record; deep guest recursion stops here and says so.
constexpr unsigned kMaxStackFrames = 96;

/// One walked frame: the instruction pointer and the return address the frame
/// above it will come back to.
struct StackFrameRecord {
    uint64_t rip;
    uint64_t return_address;
    uint64_t frame_pointer;
};

/// Walks an already-captured CONTEXT with RtlVirtualUnwind and fills `frames`.
/// No locks and no allocation; reads only unwind metadata that is already
/// mapped. Returns the frame count, and `truncated` says whether the walk hit
/// the limit. A frame whose module metadata is gone stops the walk, so a
/// corrupted stack yields the frames below it rather than a crash.
unsigned CaptureContextStack(const void* context, StackFrameRecord* frames,
                             unsigned max_frames, bool* truncated);

/// Captures one thread's stack by id. Another thread of this process is
/// suspended for the walk and resumed; the calling thread's own id captures
/// its own stack with RtlCaptureContext instead, because a thread that
/// suspends itself has no one left to resume it. False when the id does not
/// name a capturable thread of this process or the access is denied (a thread
/// that exited between enumeration and capture).
bool CaptureThreadStack(uint32_t thread_id, StackFrameRecord* frames,
                        unsigned max_frames, unsigned* count, bool* truncated);

/// Captures the calling thread's own stack (RtlCaptureContext, no suspension).
unsigned CaptureOwnStack(StackFrameRecord* frames, unsigned max_frames);

/// The ids of every thread of this process, enumerated with NtGetNextThread.
/// Returns the count found (which may exceed `max_ids`; only `max_ids` are
/// written), or 0 when enumeration is unavailable.
unsigned ListThreadIds(uint32_t* ids, unsigned max_ids);

/// Formats frames into `out` as indented `rip 0x...` lines under one header
/// line naming the thread. Returns the bytes written; never more than `cap`.
size_t FormatStackText(uint32_t thread_id, const StackFrameRecord* frames,
                       unsigned count, bool truncated, char* out, size_t cap);

/// Formats one captured stack for another tool's report (the device-lost trap
/// and the watchdog reuse the format). Same output as FormatStackText.
size_t FormatThreadStackText(uint32_t thread_id, const StackFrameRecord* frames,
                             unsigned count, bool truncated, char* out, size_t cap);

/// Dumps every thread of this process as text into `out`. Returns the bytes
/// written, and `thread_count` the threads walked. Skips the calling thread's
/// own id unless `include_self`.
size_t DumpAllThreadsText(bool include_self, char* out, size_t cap,
                          unsigned* thread_count);

/// One raw WriteFile to `handle`: no CRT, no stdio lock, no allocation.
/// Failures are ignored on purpose - a dump is best effort by definition.
void WriteRawHandle(void* handle, const char* text, size_t len);

/// The stderr handle for WriteRawHandle, read once per call (no CRT FILE*).
void* RawStderrHandle();

/// Dumps every thread of this process to stderr through the raw path. The
/// bring-up forensics entry point: the watchdog, the device-lost trap and the
/// crash report can all call it from a context where the CRT is not safe.
void DumpAllThreadsToStderr();

}  // namespace blackwall::runtime
