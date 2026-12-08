// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

// The in-process start-up trace.
//
// A title that traps inside its own code before it calls anything the host can
// see leaves a crash report that names the faulting address and nothing else.
// This records the three observations that tell the blocker classes apart:
//
//   * the last file the run opened (and whether the open succeeded),
//   * the last import the loader resolved (and the route it took),
//   * the last call routed into a replacement (a shim DLL export, an HLE
//     override or a logged stub thunk).
//
// The third one is not a logger bolted onto 20 shims. Every IAT slot the loader
// patches while the trace is armed is bound to a generated tracing thunk: two
// instructions that store the import's id in this trace's one cell and jump to
// the real target, touching no register, no flag and not the stack, so the guest
// cannot tell the thunk from the function it asked for. One memory write per
// call is the whole cost.
//
// The trace is a switch and it is off by default (`--boot-trace`, or
// `BLACKWALL_BOOT_TRACE=1` with the same meaning). With it off nothing is
// recorded, no slot is patched to a thunk, and `TraceImportResolution` answers
// the target it was handed, so a run is the run it was before.

namespace blackwall {

// What the trace has recorded so far. The string fields are empty when the
// field was never recorded; `*_ms` is milliseconds after the trace was armed, or
// -1 for a field that has no timestamp (a routed call is recorded by its thunk
// and carries none).
struct BootTraceSnapshot {
    uint64_t files_opened = 0;
    uint64_t imports_resolved = 0;
    uint64_t calls = 0;
    std::string last_file;
    std::string last_file_status;  // "opened", or "failed (host error N)"
    double last_file_ms = -1.0;
    std::string last_import;  // `module!symbol`
    std::string last_import_route;  // "hle", "host", "title-dll", "stub"
    double last_import_ms = -1.0;
    std::string last_call;  // `module!symbol`
    // False when the state could not be read: the recorder's lock was held by
    // the thread that faulted, so only the counts (written without it) are
    // trustworthy.
    bool readable = true;
};

// The switch. `false` is the default and the state every caller relies on
// without asking; arming it (`true`) resets what the previous arm recorded.
bool BootTraceEnabled();
void SetBootTraceEnabled(bool enabled);

// Called once per IAT slot the loader resolves while it maps an image. Answers
// the address the slot must hold: `target` itself when the trace is off, or a
// tracing thunk that records this import and then jumps to `target`. `route`
// names the resolution route the loader took ("hle", "host", "title-dll",
// "stub") and is copied into the trace.
void* TraceImportResolution(const std::string& module,
                            const std::string& symbol,
                            const char* route,
                            void* target);

// Records one file open the run made on the guest's behalf. `path` is the path
// the title asked for, not a host path this module made up; `opened` is false
// when the open failed and `error` then carries the host's error code.
void RecordBootFileOpened(const std::string& path, bool opened, uint32_t error);
void RecordBootFileOpened(const std::wstring& path, bool opened, uint32_t error);

BootTraceSnapshot ReadBootTrace();

// The trace as one block of text, for the crash report and for a run that
// returns. Empty when the trace is off or has recorded nothing.
std::string FormatBootTrace();

}  // namespace blackwall
