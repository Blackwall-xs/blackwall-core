// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// The guest-code breakpoint watcher for bring-up forensics.
//
// The i328 boot answers its spawn-site question only with execution counts:
// did the guest reach the worker-loop spawn sites at all. This watcher patches
// a `0xCC` over the first byte of named guest call sites, counts the hits in a
// vectored handler, and puts the original byte back for the re-execution, so
// the guest runs exactly the code it shipped with and the counts name the
// sites that executed.
//
// Opt-in by environment (BLACKWALL_GUEST_BP, a comma-separated RVA list),
// passive otherwise. The handler answers EXCEPTION_CONTINUE_SEARCH on every
// exception it does not own, so the guest's own handlers and the runner's
// tracer keep their order.

namespace blackwall::runtime {

/// Installs the watcher when the environment asks for it: patches the listed
/// guest RVAs and registers the vectored handler. Returns false when the list
/// is empty, the image is absent, or a page could not be patched.
bool InstallGuestBreakpoints(uintptr_t guest_base);

/// Restores every patched byte, removes the handler, and prints the hit
/// counts gathered so far (one line per site with at least one hit).
void RemoveGuestBreakpoints();

/// True between a successful InstallGuestBreakpoints and RemoveGuestBreakpoints.
bool GuestBreakpointsInstalled();

/// True when the armed watcher holds a patched site at this exact address.
/// The i338 register-capture probe consults it before arming, so the two
/// tools never patch the same byte: a second 0xCC over a held byte would read
/// the watcher's patch as the shipped byte and storm on the site.
bool GuestBreakpointSiteAt(uintptr_t address);

/// The hit decision for a handle-filtered site: true when the site carries no
/// handle filter, or when `rcx` (the guest's first argument, the handle being
/// waited on at a poll site) equals `handle_filter`. Exposed as a testing seam
/// so the i333 probe ("guest breakpoint on 0x4DAA220 filtered to the S2
/// handle") can be unit tested without a guest image.
bool SiteHandleMatch(uint64_t handle_filter, bool handle_filtered, uintptr_t rcx);

/// Restores every patched byte without removing the handler, the sites or the
/// hit counts, so a minidump the crash reporter writes while the watcher is
/// armed holds the bytes the title shipped instead of the watcher's 0xCC.
/// Hits that land while the bytes are down go uncounted. Safe to call when
/// the watcher was never installed.
void QuiesceGuestBreakpointBytes();

/// Puts the watcher bytes back after QuiesceGuestBreakpointBytes. No-op when
/// the watcher is not armed.
void RearmGuestBreakpointBytes();

/// Copies one line per site into `out`: "guest+0xRVA hits=N first=T last=T".
/// Returns the bytes written; `hit_sites` the sites with at least one hit.
size_t FormatGuestBreakpointReport(char* out, size_t cap, unsigned* hit_sites);

}  // namespace blackwall::runtime
