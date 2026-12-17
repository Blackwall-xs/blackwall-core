// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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

}  // namespace blackwall
