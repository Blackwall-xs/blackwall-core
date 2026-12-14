// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// The guest-code register-capture probe for the i338 dependency-producer
// forensics.
//
// The i328 breakpoint watcher answers execution counts only, and the i333
// session left the terminal fence wait unnamed: the pump parks INFINITE on a
// stripe semaphore, so a sampler reads the semaphore handle, never the
// dependency tag the fence manager hashes. This probe patches one guest call
// site (the fence-wait entry), and from a chosen hit on captures the call's
// registers and walks the fence manager's own tag table, so the boot names
// the tag and expected value of every wait it parks on, including the last.
//
// Opt-in by environment (BLACKWALL_GUEST_REGPROBE=<rva>:<from-hit>, the RVA
// in hex, the hit threshold in decimal, 0 captures every hit), passive
// otherwise. One site, one env var of its own: the hit-count watcher keeps
// its BLACKWALL_GUEST_BP list and its vectored-handler position untouched,
// and the two never patch the same byte. The handler answers
// EXCEPTION_CONTINUE_SEARCH on every exception it does not own.

namespace blackwall::runtime {

/// Installs the probe when the environment asks for it: patches the named
/// guest RVA and registers the vectored handler. Returns false when the env
/// var is absent or malformed, the image is absent, or the byte could not be
/// patched.
bool InstallGuestRegProbe(uintptr_t guest_base);

/// Restores the patched byte, removes the handler, and prints the capture
/// summary (one line: site, hits, captured). Safe to call when the probe was
/// never installed.
void RemoveGuestRegProbe();

/// Copies one line into `out`: "site guest+0xRVA hits=N captured=M" (an empty
/// string when the probe was never installed). Returns the bytes written.
size_t FormatGuestRegProbeReport(char* out, size_t cap);

}  // namespace blackwall::runtime
