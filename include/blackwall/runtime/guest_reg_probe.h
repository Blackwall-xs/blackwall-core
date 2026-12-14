// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// The guest-code register-capture probe for the i338 task-graph dependency
// forensics.
//
// The i328 breakpoint watcher answers execution counts only, and the i333
// session left the terminal fence wait unnamed: the task-graph pump parks
// INFINITE on a stripe semaphore, so a thread sample reads the semaphore
// handle, never the dependency tag the fence manager hashes. This probe
// patches one guest call site and, from a chosen hit on, captures the call's
// registers with guarded dereferences and walks the fence manager's own tag
// table, so a boot names the tag, the registered state and the task kind of
// the wait it parks on.
//
// Opt-in by environment: BLACKWALL_GUEST_REGPROBE=<rva-hex>[:<from-hit>
// [:<dump>]]. The RVA is the patched site, the threshold is the first hit that
// captures (1 captures every hit), and dump=0 keeps the register line while
// skipping the raw manager/task walks. Passive otherwise. The probe owns its
// own vectored handler and its own patched byte, so the hit-count watcher's
// BLACKWALL_GUEST_BP list and handler position are untouched.

namespace blackwall::runtime {

/// The parsed BLACKWALL_GUEST_REGPROBE specification. `rva` 0 or a trailing
/// token that is neither whitespace nor a second/third field leaves `valid`
/// false.
struct GuestRegProbeSpec {
    uint64_t rva = 0;
    long long from_hit = 1;
    bool dump = true;
    bool valid = false;
};

/// Parses one BLACKWALL_GUEST_REGPROBE value. Exposed as a seam so the
/// environment contract can be unit tested without a guest image.
GuestRegProbeSpec ParseGuestRegProbeSpec(const char* spec);

/// Installs the probe when the environment asks for it: patches the named
/// guest RVA and registers the vectored handler. Returns false when the env
/// var is absent or malformed, the image is absent, or the byte could not be
/// patched.
bool InstallGuestRegProbe(uintptr_t guest_base);

/// Restores the patched byte, removes the handler and prints the capture
/// summary. Safe to call when the probe was never installed.
void RemoveGuestRegProbe();

/// True between a successful InstallGuestRegProbe and RemoveGuestRegProbe.
bool GuestRegProbeInstalled();

/// Restores the probe byte without detaching, so a minidump taken while the
/// probe is armed captures the instruction the title shipped instead of the
/// watcher byte. Hits that land while the byte is down go uncounted.
void QuiesceGuestRegProbeBytes();

/// Puts the probe byte back after QuiesceGuestRegProbeBytes. No-op when the
/// probe is not armed.
void RearmGuestRegProbeBytes();

/// Copies one line into `out`: "site guest+0xRVA hits=N captured=M".
/// Returns the bytes written; 0 when the probe was never installed.
size_t FormatGuestRegProbeReport(char* out, size_t cap);

}  // namespace blackwall::runtime
