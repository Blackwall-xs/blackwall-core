// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// The last-N shim result ring the first-chance fault tracer prints.
//
// The AV tracer in `crash_report.cpp` names the faulting instruction, the
// registers and the guest return addresses on the stack. What it cannot name
// yet is which host call handed the guest the value it went on to use: the
// shim APIs the title calls are direct function pointers, so nothing collects
// their results in one place. This is that one place, for the producers a
// -1-as-a-pointer bug can hide in:
//
//   * the logged stub thunks (loader side, `StubThunkTable::Dispatch`),
//   * the console allocation-info-2 query and its desktop shape (d3d12_xs),
//   * XMemAlloc / XMemAllocatePhysical / XMemMapVirtual (xgameruntime).
//
// A shim is a DLL with its own copy of this module, so the ring lives in one
// page every module of the process maps (a named mapping keyed by the process
// id, the same shape `boot_trace.cpp` uses). A record a shim makes in its own
// statics would never reach the block the runner's fault tracer prints; one it
// makes in the shared page does.
//
// The trace is armed from the environment: `BLACKWALL_AV_TRACE=1` (the switch
// the fault tracer already reads) or `BLACKWALL_TRACE_AV=1`, which is the same
// switch under its issue-spelled name. Unset, nothing is recorded, no page is
// mapped and every call is one relaxed atomic load.

#if defined(_WIN32)
// The Windows headers declare the record as `typedef struct _EXCEPTION_POINTERS
// {...} EXCEPTION_POINTERS`, so the forward declaration names the tag: one
// that spelled the typedef name would make a different type and break the
// build the first time windows.h joins the translation unit.
struct _EXCEPTION_POINTERS;
#else
struct EXCEPTION_POINTERS;
#endif

namespace blackwall {

// True when either environment switch names the trace armed. The answer is
// taken once and cached; `SetArmedForTest` overrides it for a test process.
bool AvTraceArmed();

// Forces the trace on or off, whatever the environment said. A test uses this
// to cover both the armed and the inert paths in one process.
void AvTraceSetArmedForTest(bool armed);
// Publishes the armed state to the shared page so every module that maps it
// (the runner and each shim DLL) answers the same way. This is the single
// source of truth for `AvTraceArmed`; `AvTraceSetArmedForTest` is implemented
// in terms of it.
void AvTraceSetArmed(bool armed);
// Appends one shim result. `api` and `detail` are copied (truncated) into the
// entry, so caller-owned buffers may go away before the ring is printed. A
// call on an unarmed trace touches nothing.
void AvTraceRecord(const char* api, const char* detail, uint64_t result);

// How many results the ring has taken since it was armed (wrapping its slot
// counter, so it is a count, not an index).
uint64_t AvTraceRecordedCount();

// The ring as text, oldest first. Only a test or a live caller formats this:
// the fault path reads a fixed try-lock snapshot instead (issue #823), so a
// held page lock cannot spin the fault block. This function still waits on the
// ring lock and allocates a std::string, so it is not for use inside a fault.
std::string AvTraceSnapshot();

// Issue #766: the ring as a fixed value for the crash evidence record, the
// same shape `BootTraceFixedSnapshot` gives the start-up trace. The crash
// writer runs inside the fault, so the read allocates nothing and never waits:
// a lock the faulting thread holds itself (it may have faulted inside
// `AvTraceRecord`) leaves `readable` false and no entries rather than spinning.
// The snapshot is the tail of the ring bounded to the last
// `kAvTraceCrashEntries` records, oldest first; `api` is the call token the
// producer passed in and `detail` its short text, both truncated to the ring's
// own field widths.
inline constexpr size_t kAvTraceCrashEntries = 16;
inline constexpr size_t kAvTraceApiCapacity = 32;
inline constexpr size_t kAvTraceDetailCapacity = 56;

struct AvTraceFixedEntry {
    uint64_t seq = 0;
    uint64_t result = 0;
    uint32_t thread = 0;
    char api[kAvTraceApiCapacity] = {};
    char detail[kAvTraceDetailCapacity] = {};
};

struct AvTraceFixedSnapshot {
    // The trace was armed; false means no shim recorded anything.
    bool enabled = false;
    // False when the ring lock was held and the entries could not be read.
    bool readable = true;
    // The ring's total record count at the read, not the bounded entry count.
    uint64_t recorded = 0;
    uint32_t count = 0;
    AvTraceFixedEntry entries[kAvTraceCrashEntries] = {};
};

// Copies the tail of the ring into `out`, allocation-free, through a try-lock
// on the shared page. `out` is zeroed first; a null pointer is a no-op.
void ReadAvTraceFixed(AvTraceFixedSnapshot* out);

// The one fault block the ring adds to a report: a phase line and the ring's
// tail. Guarded per exception, so a first-chance vectored handler and an SEH
// filter that both see the same exception print it once, while a later fault
// prints its own block. Prints for access violations, breakpoint traps and
// fast fails only; every other first-chance code leaves nothing, because a
// C++ throw or a guard page is not the fault being chased.
#if defined(_WIN32)
void AvTraceNoteFault(const _EXCEPTION_POINTERS* info, const char* phase);
#else
void AvTraceNoteFault(const EXCEPTION_POINTERS* info, const char* phase);
#endif

}  // namespace blackwall
