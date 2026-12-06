# Provenance and licensing of this tree

This page answers one question a contributor to `blackwall-core` will ask: where
did this code come from, and what may we do with it. It is the core-repo summary
of plan-repo ADR 0001 and ADR 0002.

## The base

The repository began on 2026-12-03 with commit `0be0dcd`, *"Initial C++ core base
from ScarlettX"*. That commit adds 121 tracked files. Of those, 120 are
byte-identical to the public repository `Freminet/ScarlettX` at its
default-branch head `01c642c` (2026-11-22), comparing git blob hashes path by
path; the two differences are that the import adds a `LICENSE` file and drops
the upstream CI workflow. Everything else in the tree today was written for
Blackwall after that commit.

At 2026-12-05 the core holds 55,068 lines of C++, of which 29,449 (53.5%) descend
from that import: 25,746 in files that kept their import path, and 3,703 in the
headers renamed from `include/scarlettx/` to `include/blackwall/`.

## The licence question

`Freminet/ScarlettX` publishes no licence: no LICENSE, LICENCE, COPYING or
equivalent file at its head, none added or modified in its history, nothing in
its README, and no licence reported for it or its forks. Where no licence is
granted, the default of copyright applies and code may not be copied or made
into a derivative work without permission.

That permission exists. The maintainers hold authorisation from the ScarlettX
copyright holders covering the use of that code as the base of this repository.
The grant was confirmed on 2026-12-05 and is held by the maintainers; it is not
part of this repository.

The licence of this repository is **GPL-3.0-or-later** (see [`LICENSE`](../LICENSE)).
It governs what is published here; it is not a statement about the upstream
project, whose terms remain as published.

## What the authorisation covers, and what it does not

- **Covered:** the ScarlettX code imported at `0be0dcd`, and derivative work of
  that code inside this repository.
- **Not covered:** every other third-party project, including the Rust
  translator earlier notes call `mandy-main`. No part of it may be copied,
  adapted, vendored or described as licensed by the ScarlettX grant. It may only
  be read as reference, under the rule in
  [`CONTRIBUTING.md`](../CONTRIBUTING.md) section 4.
- **New material:** third-party code added later needs its own recorded
  permission, or an inbound licence compatible with GPL-3.0-or-later, before it
  is committed. "It was already in the base" answers nothing outside the import
  at `0be0dcd`.

## If the authorisation is withdrawn

The 29,449 inherited lines would then have to be replaced by an independent
implementation. The dependency is recorded here and in plan-repo ADR 0001 so it
stays visible, and no new code should assume the base can grow: write against
the behaviour we need, not against what the base happens to contain.

## For contributors

- Do not add a third-party source file, header or archive to this tree.
- Do not transcribe third-party code into a comment "for reference", or
  translate it line by line with the identifiers swapped.
- If you are unsure whether a piece of code is covered, ask a maintainer before
  you commit it.
