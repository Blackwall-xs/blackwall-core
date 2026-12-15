# 0001 - C++ as core language (ScarlettX base)

Date: 2026-12-03
Status: accepted

## Context

The original language decision (docs/plan/language-choice-rust-vs-cpp.md, 2026-12-02)
set Rust as the default for Blackwall's core, citing XSEmu Core and VictoryNative
as Rust reference implementations. Shard (issue #4) proposes reversing this
decision to adopt C++, starting from an existing working C++ codebase
(ScarlettX) rather than building from scratch in Rust.

Arguments for C++:

- ScarlettX is already a working C++ (CMake) Xbox Series X|S HLE runner:
  26/26 synthetic tests passing, 281/422 tracked functions (269 exports) across
  PE64 loading, xgameruntime, d3d12_xs, xg_xs, AcpHal, dstorage_xs,
  GameInput, XAudio2_9, Bink2/FSR, libHttpClient/XCurl; verified hardware-GPU
  in-game runs on real titles (~110-140 fps). Rebuilding in Rust would cost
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
- **Adapt ScarlettX as the starting base** for the dedicated core repository
  under Blackwall-xs (GPL-3.0-or-later), rather than building a new core from
  scratch.
- **Keep Blackwall-private** for specs, tasks, gates (G1-G3) and PR classes
  A/B/C, as before.
- **Map ScarlettX's existing findings into Stage 1 studies (E01-E06)**.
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

## Addendum 2026-12-05 - the base, and its licence

The decision "adapt ScarlettX as the starting base" was carried out once, on
2026-12-03, by importing the public repository `Freminet/ScarlettX` in a single
commit (`0be0dcd`, "Initial C++ core base from ScarlettX"). The import is
checkable: of the 121 files that commit adds, 120 are byte-identical to
`Freminet/ScarlettX` at its default-branch head of 2026-11-22, comparing git
blob hashes path by path. The differences are that the import adds a LICENSE
file and drops the upstream CI workflow.

The upstream repository publishes no licence. It has no LICENSE, LICENCE,
COPYING or equivalent file at its head; no commit in its history ever adds or
modifies one; its README says nothing about licence or copyright; and the forge
reports no licence for it, nor for any of its forks. Where no licence is
granted, the default of copyright applies, and code may not be copied or made
into a derivative work without permission.

That permission exists. The maintainers have confirmed, on 2026-12-05, that
authorisation from the ScarlettX copyright holders covers the use of that code
as the base of this repository. The grant is held by the maintainers and is not
part of this repository.

The licence of this repository, GPL-3.0-or-later, governs what is published
here. It is not a statement about the upstream project, whose terms remain as
published.

How much of the core is that base: at 2026-12-05 the core holds 55,068 lines of
C++, of which 29,449 (53.5%) descend from the import - 25,746 in files that
kept their import path, and 3,703 in the headers renamed from
`include/scarlettx/` to `include/blackwall/`. The other 25,619 lines (46.5%)
were written for Blackwall after the import.

Changing the base was evaluated the same day and rejected: no candidate
implements more of the project's fronts than the current tree, and a switch
would discard the 25,619 lines written here for no capability gained.

If the authorisation is ever withdrawn this decision has to be revisited: the
29,449 inherited lines would then have to be replaced by an independent
implementation. It is written down here so that dependency stays visible.

## Addendum 2026-12-05 - what the authorisation covers, and what it does not

The authorisation is a grant for one project's code, not a general permission
to use third-party material.

**Covered.** The ScarlettX code imported at `0be0dcd`, and derivative work of
that code inside `blackwall-core`. That is the scope the copyright holders
granted, and it is why the base may stay in the tree.

**Not covered.** Every other third-party project, whether or not a copy of it
sits on the same machine. In particular, the Rust translator referred to in
earlier working notes as `mandy-main` is **not** covered by this authorisation:
no part of it may be copied, adapted, vendored or described as licensed by this
grant. It may be read only under ADR 0002, and only by someone who already
holds it. The same holds for every other project read as reference: a licence
on paper, or a grant for ScarlettX, is never a grant for a different project.
The list of reference repositories this ADR was written against stays in the
archived plan repository, named there and nowhere in this tree, per the rule in
[`CONTRIBUTING.md`](../../../CONTRIBUTING.md) section 4.

**New material.** Third-party code that is added to the base later needs its
own recorded permission, or an inbound licence compatible with
GPL-3.0-or-later, before it is committed. "It was already in the base" is not
an answer for anything outside the import at `0be0dcd`.

**Names moved since this ADR was accepted.** The plan repository was renamed
from `Blackwall-private` to `Blackwall-xs/blackwall-plan-tasks`, and the core
repository is `Blackwall-xs/blackwall-core` (created 2026-12-03; the sentences
above that say it "will be created" are historical). The names in the decision
text are not rewritten, per the ADR rule; read them as the repositories they
are today.
