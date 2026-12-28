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
// Two narrower blind spots are recorded beside them, because a title that
// stalls before its first present is most often in one of the two and neither
// is visible from the loader's side:
//
//   * a file open a *shim* made on the title's behalf (`DStorageOpenXvdFile`,
//     the DirectStorage guest factory's own `CreateFileW`), which never passes
//     through the runner's file hooks and so left no trace at all,
//   * a delay-load import the runner resolved for a descriptor the title only
//     reaches at run time, which a static import walk does not see.
//
// Those last two are kept in one page every module of the process maps, because
// the shim that makes the open is a DLL with its own copy of this recorder: a
// record it made in its own statics would never reach the block the runner
// prints. The loader-side fields stay per-module, which is the runner's own.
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
    // The two narrower observations above: a shim's own open and a delay-load
    // resolution. Both are counted separately from the fields above, so a run
    // can say which of the two it was stuck in.
    uint64_t shim_files_opened = 0;
    uint64_t delay_loads_resolved = 0;
    std::string last_shim_file;  // the path the shim asked the host for
    std::string last_shim_file_origin;  // the shim that asked: "dstorage"
    std::string last_shim_file_status;  // "opened", or "failed, host error N"
    double last_shim_file_ms = -1.0;
    std::string last_delay_load;  // `module!symbol`
    std::string last_delay_load_status;  // "resolved" or "unresolved"
    double last_delay_load_ms = -1.0;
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

// Records one file open a shim made itself, which never reaches
// `RecordBootFileOpened` above because the shim talks to the host directly.
// `origin` names the shim ("dstorage" today) and is what tells a DirectStorage
// open apart from a host open in the formatted block.
void RecordBootShimFileOpened(const std::string& origin,
                              const std::string& path,
                              bool opened,
                              uint32_t error);
void RecordBootShimFileOpened(const std::string& origin,
                              const std::wstring& path,
                              bool opened,
                              uint32_t error);

// Records one delay-load import the runner resolved while the trace was armed.
// `resolved` is false when the import bound nothing, which is the case that
// leaves a title's lazy call with a null pointer.
void RecordBootDelayLoad(const std::string& module,
                         const std::string& symbol,
                         bool resolved);

BootTraceSnapshot ReadBootTrace();

// The same fields copied into fixed buffers, for the crash evidence record the
// fault path writes (issue #624). `ReadBootTraceFixed` allocates nothing and
// never waits: the recorder's mutex and the shared module page lock are both
// try-locks, so a thread that faulted can call it even when it holds either
// one itself; a lock that cannot be taken leaves `readable` false and the
// counts alone trustworthy.
struct BootTraceFixedSnapshot {
    bool enabled = false;
    bool readable = true;
    uint64_t files_opened = 0;
    uint64_t imports_resolved = 0;
    uint64_t calls = 0;
    uint64_t shim_files_opened = 0;
    uint64_t delay_loads_resolved = 0;
    char last_file[160] = {};
    char last_file_status[48] = {};
    char last_import[160] = {};
    char last_import_route[24] = {};
    char last_call[160] = {};
    char last_shim_file[160] = {};
    char last_shim_file_origin[32] = {};
    char last_shim_file_status[48] = {};
    // Issue #774: the millisecond stamps the text block prints, beside the
    // fields (negative when the field has none), so the crash report's fixed
    // formatter renders the same block as FormatBootTrace.
    double last_file_ms = -1.0;
    double last_import_ms = -1.0;
    double last_shim_file_ms = -1.0;
    double last_delay_load_ms = -1.0;
    char last_delay_load[160] = {};
    char last_delay_load_status[16] = {};
};

void ReadBootTraceFixed(BootTraceFixedSnapshot* out);

// The trace as one block of text, for the crash report and for a run that
// returns. Empty when the trace is off or has recorded nothing.
std::string FormatBootTrace();

// Issue #1208: the last boot stage mark. The runner marks each boot stage
// ("inspect", "prepare", "map", "guest", "spawn", "wait") as it starts and
// the shim marks the first guest milestones ("first state", "first present"),
// so a boot report written on any exit path can name the stage that was
// reached. The mark lives in the same process-shared page the shim
// observations use, so a shim DLL and the runner agree on one value even when
// the trace itself is off. The text is bounded and never carries a path.
void SetBootTraceStage(const char* stage);
std::string CurrentBootTraceStage();

}  // namespace blackwall
