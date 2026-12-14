// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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
// the fault path prints through the raw-handle writer instead.
std::string AvTraceSnapshot();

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
