// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// The guest-code register-capture probe.
//
// The hit-count watcher answers execution counts only. This probe patches one
// guest call site named by environment, and from a chosen hit on captures the
// call's registers and reads an env-supplied offset list, so a boot names the
// values the watched call reads without the probe carrying any title layout of
// its own. The fixed-layout structure dumps the first revision carried were
// retired in #497: the offset list is the only structure read path.
//
// Opt-in by environment, passive otherwise. One site, one env var of its own:
// the hit-count watcher keeps
// its BLACKWALL_GUEST_BP list untouched, the probe refuses to arm on a byte
// the watcher already holds (GuestBreakpointSiteAt), and so the two never
// patch the same byte. The handler is added after the watcher's install, so
// it sits at the head of the vectored chain, answers only its own address,
// and passes every other exception through, which keeps the watcher ahead of
// the tracer's int3-skip filter exactly as when the watcher ran alone. The
// handler answers EXCEPTION_CONTINUE_SEARCH on every exception it does not
// own.
//
// The spec, every field optional after the first:
//
//   BLACKWALL_GUEST_REGPROBE=<rva-hex>[:<from-hit>[:<dump>[:<offset-list>]]]
//
//   rva        guest RVA of the patched byte, hex.
//   from-hit   decimal threshold; hits from this one on are captured. Default
//              1, and anything below 1 is clamped to 1 (so 0 means every hit).
//   dump       0 or 1. Default 1. Any other value refuses the install; it used
//              to disable dumps in silence. The fixed-layout dumps this field
//              gated were retired in #497, so it changes no output; it stays
//              in the grammar so the historical forms and the offset-list
//              field position are unchanged.
//   offset-list a bounded list of <reg>+<off> pairs, each read as one guarded
//              qword at every hit and printed after the register line. Pairs
//              are separated by `,` or `;`, the offset is hex with `0x`
//              optional, and an entry written as a bare `<off>` (or `+<off>`)
//              continues the previous entry's register. Registers are the
//              sixteen 64-bit GPRs (rax..r15, lowercase or not), at most 16
//              entries, and no offset past 0x100000. An empty field keeps its
//              default, so the three historical forms - <rva>,
//              <rva>:<from-hit> and <rva>:<from-hit>:<dump> - are unchanged.
//
// A failed read prints `?` before a 0 value and keeps the pointer raw on the
// line, the same guard policy as the register line. Every field is validated
// before the byte is patched, and a refused spec writes one
// `[Blackwall][grp] refused: ...` line naming the field, so a boot never runs
// on a silently wrong configuration.

namespace blackwall::runtime {

/// Installs the probe when the environment asks for it: patches the named
/// guest RVA and registers the vectored handler. Returns false when the env
/// var is absent or malformed, the image is absent, or the byte could not be
/// patched. A malformed spec prints the reason as one `refused:` line.
bool InstallGuestRegProbe(uintptr_t guest_base);

/// Restores the patched byte, removes the handler, and prints the capture
/// summary (one line: site, hits, captured). Drains a hit still in flight
/// first, the same way the watcher's remove does. Safe to call when the
/// probe was never installed.
void RemoveGuestRegProbe();

/// Restores the probe's byte without removing the handler, the site or the
/// counts, so a minidump the crash reporter writes while the probe is armed
/// holds the byte the title shipped instead of the probe's 0xCC. The same
/// contract the watcher's QuiesceGuestBreakpointBytes carries. Safe to call
/// when the probe was never installed.
void QuiesceGuestRegProbeBytes();

/// Puts the probe byte back after QuiesceGuestRegProbeBytes. No-op when the
/// probe is not armed.
void RearmGuestRegProbeBytes();

/// Copies one line into `out`: "site guest+0xRVA hits=N captured=M" (an empty
/// string when the probe was never installed). Returns the bytes written.
size_t FormatGuestRegProbeReport(char* out, size_t cap);

}  // namespace blackwall::runtime
