// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// The last-chance report for a run.
//
// A guest image is mapped by hand, so when it faults the host prints nothing
// but an exit code: no module, no offset, no line. The symbolizer
// (`crash_symbolizer.h`) can already turn that address into
// `xtitleside.dll+0x1234 XTitleSideValue+0x14 (guest)`; this is the piece that
// hands it the exception. It is installed around the call into a guest entry
// point and reports one block to stderr when that call does not come back.
//
// Nothing is reported for a run that returns normally, and a fault outside the
// window installed here keeps the filter that was already there.

namespace blackwall {

// The guest image is mapped by hand at one base for the whole run, so every
// component that names a guest address shares this window: the base the image
// sits at, and the first address past it. An address is a guest address when
// it lies in [kGuestBase, kGuestLimit), and its guest RVA is the address
// minus the base. Keep code and tests on these names; a literal that drifts
// from them reads, or reports, the wrong image.
inline constexpr uintptr_t kGuestBase = 0x140000000ull;
inline constexpr uintptr_t kGuestLimit = 0x148000000ull;

// The runner's own main module sits at its load base and extends at most this
// far past it. An address inside that span belongs to the host executable, not
// to the guest window above. A caller there (`impact_counter.cpp`) is reported
// as an offset from the host base; a trace return there (`d3d12_xs_shim.cpp`)
// is folded into the guest window as kGuestBase plus that same offset.
inline constexpr uintptr_t kMainModuleSpan = 0x20000000ull;

// Installs the reporter. `context` names the run the crash belongs to and is
// printed on the report's first line (for example "in-process guest
// game_scarlett_master.exe"); it must not be a path. Installing twice replaces
// the context and leaves one filter chain on the process, as `Remove` does.
//
// Issue #774: install also opens the append handle for the crash report log,
// `blackwall-crash-report.log` in the crash artifact folder
// (`BLACKWALL_MINIDUMP_DIR`, or %LOCALAPPDATA%\Blackwall\minidumps), so the
// fault path never opens a file. A filter that fires writes the report to that
// handle (when it could be opened) and to stderr through raw WriteFile calls.
void InstallCrashReporter(const std::string& context);

// Takes the reporter out again and restores the filter that was installed
// before it, so a crash after this point is not reported as the guest's.
void RemoveCrashReporter();

// True when the reporter catches an exception right now.
bool CrashReporterInstalled();

// Issue #569: the fault facts a last-chance observer receives, carried in plain
// values so the observer needs no host exception structures. `fault_address`
// is the faulting instruction's address; the observer compares it and never
// stores it.
struct CrashFaultInfo {
    uint32_t code = 0;
    uint64_t fault_address = 0;
};

// Called by the unhandled filter once per fatal fault, while the process is
// still alive. A caller that must record the fault in its own document (the
// boot report) installs one; null, the default, calls nothing.
using CrashFaultObserver = void (*)(const CrashFaultInfo& info);
void SetCrashFaultObserver(CrashFaultObserver observer);

// The one report, formatted from an `EXCEPTION_POINTERS*` the way the filter
// prints it: the context line, then the symbolized exception text indented by
// two spaces per line. Exposed so a test can hold the format against a real
// exception without killing the process that checks it. On a host without
// Windows structures this answers the context line alone.
std::string FormatCrashReport(const std::string& context, const void* exception_pointers);

// Capacity of the fixed crash report buffer (issue #774).
inline constexpr size_t kCrashReportCapacity = 16384;

// Issue #774: the allocation-free form of FormatCrashReport. Writes the same
// fields into `out` (NUL-terminated, at most `capacity` bytes) with no heap use,
// for the last-chance filter. Returns the bytes written, never more than
// `capacity - 1`. `context` may be null or empty.
size_t FormatCrashReportFixed(const char* context, const void* exception_pointers,
                              char* out, size_t capacity);

// Issue #624: the crash evidence record and bounded minidump retention.
//
// Every crash the fault path dumps also leaves one structured record beside
// the dump, under the same `<pid>-<tick>-<phase>` stamp:
//
//   blackwall-minidump-<pid>-<tick>-<phase>.dmp
//   blackwall-crash-evidence-<pid>-<tick>-<phase>.json
//
// The record is one `blackwall.crash-evidence/1` JSON document: phase (`guest`
// or `unhandled`), exception code and name, the faulting address with its
// class (`guest`, `host-module` or `unknown`), module base name and
// module-relative offset, the raw stack frames, the boot-trace snapshot
// fields, the AV trace ring tail (`av_trace`, issue #766: at most the last 16
// entries with the call token, result and short detail, and whether the ring
// was armed and readable), the DRED capture state (`dred`, armed and whether a
// device creation requested the capture) and the names
// of the BLACKWALL_* switches present at crash time. It carries no title name
// and no host path: modules are base names and the guest image is
// `guest-image`. It is written from fixed buffers, so the first-chance path
// allocates nothing, replaced into place through a temporary name, and is
// best-effort: a failure to write it never masks the text report.
//
// The stamp is wall-clock time (a FILETIME tick, 100 ns units since 1601),
// not uptime, so a newer crash sorts after every earlier session's files even
// across a reboot; the group this call just wrote is also exempt from the
// sweep that follows it.
//
// After the write, the dump folder is swept to keep the newest
// `BLACKWALL_MINIDUMP_KEEP` groups (default 8, clamped to 1..64) and delete
// the older ones. Only files carrying the runner's exact own names above (and
// the `<name>.json.tmp` temporary a crashed write can leave) are ever
// deleted; any other file in the folder is foreign and is left alone.
inline constexpr const char* kCrashEvidenceSchema = "blackwall.crash-evidence/1";
inline constexpr unsigned kDefaultMinidumpKeep = 8;
inline constexpr unsigned kMaxMinidumpKeep = 64;
inline constexpr unsigned kCrashEvidenceMaxFrames = 16;

// The outcome of one retention sweep, so the caller can log it and a test can
// hold it against a folder of synthetic files.
struct CrashRetentionResult {
    unsigned keep = 0;              // the cap applied
    unsigned kept_groups = 0;        // distinct dump/evidence stamps kept
    unsigned removed_dumps = 0;
    unsigned removed_evidence = 0;
};

// The retention cap from `BLACKWALL_MINIDUMP_KEEP`: a plain decimal in
// [1, 64]; absent, empty, non-decimal or zero keeps the default 8, and a
// larger value is capped at 64. Reads the environment only and allocates
// nothing, so the fault path can call it.
unsigned MinidumpKeepFromEnvironment();

// Sweeps `directory`: groups the runner's own dump and evidence files by the
// `<pid>-<tick>-<phase>` stamp in their names and deletes every group older
// than the newest `keep`, both files of a group together. `keep` is clamped to
// [1, 64] and 0 means the default 8. A file whose name is not exactly one of
// the runner's own (a foreign file, a directory, a name with another shape) is
// never touched. Windows only; a host without Windows answers the applied cap
// and removes nothing.
CrashRetentionResult PruneCrashArtifacts(const char* directory, unsigned keep);

}  // namespace blackwall
