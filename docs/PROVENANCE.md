# Provenance and licensing of this tree

This page answers one question a contributor to `blackwall-core` will ask: where
did this code come from, and what may we do with it.

## The base

The repository began with its own C++20 core, written for Blackwall by the
maintainers. Everything in the tree today was written for Blackwall: the PE
loader, the GDK shim DLLs, the `d3d12_xs` proxies, the XAudio2/GameInput
layers, the RDNA2-to-DXIL shader lifter, the Vulkan backend and the test
suite. No third-party source file, header or archive was imported into this
tree, and none is compiled or linked.

## The licence question

The licence of this repository is **GPL-3.0-or-later** (see [`LICENSE`](../LICENSE)).
Most source files in the tree (`src/`, `include/`, `tests/`, `tools/`) carry
an `SPDX-License-Identifier: GPL-3.0-or-later` line, the remaining ones are
being brought into line, and new files carry it from their first commit.

## What the licence covers, and what it does not

- **Covered:** everything written for Blackwall inside this repository, and
  derivative work of that code.
- **Not covered:** every third-party project. No part of any third-party
  project may be copied, adapted, vendored or described as licensed under this
  repository's licence. Third-party material may only be read as reference,
  under the rule in [`CONTRIBUTING.md`](../CONTRIBUTING.md) section 4.
- **New material:** third-party code added later needs its own recorded
  permission, or an inbound licence compatible with GPL-3.0-or-later, before it
  is committed.

## For contributors

- Do not add a third-party source file, header or archive to this tree.
- Do not transcribe third-party code into a comment "for reference", or
  translate it line by line with the identifiers swapped.
- If you are unsure whether a piece of code is covered, ask a maintainer before
  you commit it.
