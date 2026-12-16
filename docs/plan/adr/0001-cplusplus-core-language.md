# 0001 - C++ as core language (Blackwall core)

Date: 2026-12-03
Status: accepted

## Context

The original language decision (docs/plan/language-choice-rust-vs-cpp.md, 2026-12-02)
set Rust as the default for Blackwall's core, citing XSEmu Core and VictoryNative
as Rust reference implementations. Shard (issue #4) proposes reversing this decision to adopt C++, starting from Blackwall's own C++ codebase
rather than building from scratch in Rust.

Arguments for C++:

- Blackwall's own core is a working C++ (CMake) Xbox Series X|S title runner:
  26/26 synthetic tests passing, 281/422 tracked functions (269 exports) across
  PE64 loading, xgameruntime, d3d12_xs, xg_xs, AcpHal, dstorage_xs,
  GameInput, XAudio2_9, Bink2/FSR, libHttpClient/XCurl; verified hardware-GPU
  in-game runs on real titles (~110-140 fps). Rebuilding from scratch in Rust would cost
  months with no runtime gain.
- Native x64 PE32+ titles interact directly with Windows/GDK C++ headers, COM
  vtables (QueryApiImpl, ID3D12Device, IXAudio2), and raw struct/memory
  layouts. C++ consumes d3d12.h, DXC, DirectXMath, and hooking libraries
  directly - no bindgen maintenance, no windows-rs wrapper gaps, no unsafe FFI
  boundary at every vtable slot and hook.
- RE/game-hacking tooling and emulator contributors (xemu, xenia, RPCS3) are
  C++-first; if the people writing the core think in C++, their C++ beats their
  Rust.
- language-choice-rust-vs-cpp.md itself says "never rewrite working code."

Arguments against (noted but outweighed):

- Memory safety in injected code: Rust's safe subset removes use-after-free
  and buffer overrun classes. C++ requires care and auditing.
- Ecosystem: XCL, VictoryNative and community runners are Rust across the
  board; a Rust Blackwall can diff against them.

## Decision

- **Adopt C++ as Blackwall's core language**, reversing the 2026-12-02
  "Rust by default" decision.
- **Blackwall's own core as the starting base** for the dedicated core repository
  under Blackwall-xs (GPL-3.0-or-later), rather than building a new core from
  scratch.
- **Keep Blackwall-private** for specs, tasks, gates (G1-G3) and PR classes
  A/B/C, as before.
- **Map Blackwall's own findings into Stage 1 studies (E01-E06)**.
- Any future per-component language choice (e.g. a component in Rust talking
  to the C++ core over a C ABI) must carry a measurement, per the plan's
  existing gate rule.

## Consequences

- docs/plan/language-choice-rust-vs-cpp.md is superseded: its "Rust is the default"
  decision is reversed; C++ becomes the default, with per-component exceptions
  allowed only with measurement.
- PLAN.md §6 is updated: core repo language is C++, not "decided when created."
- New core repository will be created under Blackwall-xs when development starts
  (after Stage 1 studies close).
- The Rust safety argument no longer applies to the core; injected-code safety
  in C++ must be handled through careful code and auditing instead.

## Addendum 2026-12-05 - the core, and its licence

The core is Blackwall's own C++20/CMake work, written for this repository and
licensed GPL-3.0-or-later. No third-party code was imported into this tree,
and none is compiled or linked. Every source file carries an
`SPDX-License-Identifier: GPL-3.0-or-later` line.

The licence of this repository, GPL-3.0-or-later, governs what is published
here. It is not a statement about any upstream project, whose terms remain as
published.

How much of the core is Blackwall's own: all of it. Every line of C++ in the
tree was written for Blackwall after the repository was created.

If Blackwall's core is ever relicensed, this decision has to be revisited: the
whole tree would then have to be relicensed too. It is written down here so
that dependency stays visible.

## Addendum 2026-12-05 - what the licence covers, and what it does not

The licence is a grant for this repository's code, not a general permission
to use third-party material.

**Covered.** Everything written for Blackwall inside this repository, and
derivative work of that code. That is the scope the licence grants, and it is
why this core may stay in the tree.

**Not covered.** Every other third-party project, whether or not a copy of it
sits on the same machine. In particular, the Rust translator referred to in
earlier working notes as `mandy-main` is **not** covered by this licence: no
part of it may be copied, adapted, vendored or described as licensed by this
grant. It may be read only under ADR 0002, and only by someone who already
holds it. The same holds for every other project read as reference: a licence
on paper, or this repository's licence, is never a grant for a different
project. The list of reference repositories this ADR was written against stays
in the archived plan repository, named there and nowhere in this tree, per the
rule in [`CONTRIBUTING.md`](../../../CONTRIBUTING.md) section 4.

**New material.** Third-party code that is added to the base later needs its
own recorded permission, or an inbound licence compatible with
GPL-3.0-or-later, before it is committed. "It was already in the base" is not
an answer for anything outside Blackwall's own core.

**Names moved since this ADR was accepted.** The plan repository was renamed
from `Blackwall-private` to `Blackwall-xs/blackwall-plan-tasks`, and the core
repository is `Blackwall-xs/blackwall-core` (created 2026-12-03; the sentences
above that say it "will be created" are historical). The names in the decision
text are not rewritten, per the ADR rule; read them as the repositories they
are today.
