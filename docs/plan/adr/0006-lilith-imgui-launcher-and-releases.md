# 0006 - Lilith Dear ImGui launcher and cross-platform releases

Date: 2026-12-22
Status: proposed

## Context

ADR 0003 establishes that Blackwall is a native x64 title runner (not an emulator) and forbids published builds, releases, or installers for the runner until a title runs end to end and a new ADR defines distribution scope. Meanwhile, `Blackwall-xs/Blackwall-xs.github.io` defines the Blackwall Design System v1.3.0 (tokens, surfaces, typography, corner brackets, and brand icon assets) for official project surfaces and launchers, and [`docs/LAUNCHER_REQUIREMENTS.md`](../../LAUNCHER_REQUIREMENTS.md) defines the runner-published contracts and launcher obligations (`LC-*`, `ENV-*`, `FAC-*`, `STG-*`, `SAFE-*`, `LOG-*`, `PKG-*`).

## Decision

Introduce **Lilith**, a cross-platform (Windows x64 and Linux x86_64) Dear ImGui desktop launcher application built with the Blackwall Design System v1.3.0, single-source SemVer versioning, High-DPI and fractional display scaling, and tag-triggered GitHub Releases with Windows x64 and Linux x86_64 artifact uploads plus `SHA256SUMS.txt`. Lilith provides a minimal single-screen workflow (Browse Game Folder, Recompile, Pill Progress Bar, Play, and a collapsible log drawer) backed by the contracts in `docs/LAUNCHER_REQUIREMENTS.md`.

Because this introduces a dedicated desktop application and release artifacts, the following open maintainer questions are recorded for `@hexcess` before implementation begins:

1. **Repository placement**: Should Lilith live in a dedicated `Blackwall-xs/lilith` repository or under `apps/lilith/` in `Blackwall-xs/blackwall-core`?
2. **Release bundling scope**: Should Lilith GitHub Releases ship the standalone launcher only initially (requiring a local runner build per ADR 0003), or bundle the runner binary once a title reaches Stage 4 playability?
3. **Offline package pre-lift and Linux scope**: Should `blackwall` expose a dedicated offline package shader pre-lift CLI verb for the Recompile button, and what is the target Linux Vulkan / precompile scope for the initial Lilith release?

## Consequences

- Keeps ADR 0003 intact for the `blackwall` runner itself until `@hexcess` approves distribution scope.
- Gives launcher contributors a concrete, contract-aligned UX (`Browse Game Folder -> Recompile -> Progress Bar -> Play`) and visual specification (`docs/LILITH_PLAN.md`) without blocking runner bring-up.
- Establishes single-source SemVer, High-DPI/fractional scaling, and reproducible release packaging as first-class requirements from day one.
