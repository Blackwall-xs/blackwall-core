# 0006 - Lilith Dear ImGui launcher and cross-platform releases

Date: 2026-12-22
Status: accepted (2026-12-23)

## Context

ADR 0003 establishes that Blackwall is a native x64 title runner and forbids published builds, releases, or installers for the runner until a title runs end to end and a new ADR defines distribution scope. Meanwhile, `Blackwall-xs/Blackwall-xs.github.io` defines the Blackwall Design System v1.3.0 (tokens, surfaces, typography, corner brackets, and brand icon assets) for official project surfaces and launchers, and [`docs/LAUNCHER_REQUIREMENTS.md`](../../LAUNCHER_REQUIREMENTS.md) defines the runner-published contracts and launcher obligations (`LC-*`, `ENV-*`, `FAC-*`, `STG-*`, `SAFE-*`, `LOG-*`, `PKG-*`).

## Decision

Introduce **Lilith**, a cross-platform (Windows x64 and Linux x86_64) Dear ImGui desktop launcher application built with the Blackwall Design System v1.3.0, single-source SemVer versioning, High-DPI and fractional display scaling, and tag-triggered GitHub Releases with Windows x64 and Linux x86_64 artifact uploads plus `SHA256SUMS.txt`. Lilith provides a minimal single-screen workflow (Browse Game Folder, Recompile, Pill Progress Bar, Play, and a collapsible log drawer) backed by the contracts in `docs/LAUNCHER_REQUIREMENTS.md`.

Maintainer decisions recorded on 2026-12-23 (Refs #1045):

1. **Repository placement**: Lilith lives under `apps/lilith/` in `Blackwall-xs/blackwall-core`.
2. **Release scope (superseding ADR 0003 distribution restriction)**: Lilith ships as the release of `Blackwall-xs/blackwall-core`, superseding the distribution restriction ("no published build, no release, no installer, no download") in [ADR 0003](0003-native-runner-no-published-build.md). Tag-triggered `vX.Y.Z` GitHub Releases publish Windows x64 and Linux x86_64 artifacts plus `SHA256SUMS.txt`.
3. **Offline package pre-lift and Linux scope**: Deferred to Milestone L3/L4 implementation (whether `blackwall` exposes a dedicated offline package shader pre-lift CLI verb and the target Linux Vulkan / precompile scope for the first full release).

## Consequences

- Supersedes ADR 0003's distribution restriction so `Blackwall-xs/blackwall-core` can publish Lilith release artifacts, while preserving ADR 0003's positioning (native x64 title runner) and public repository access.
- Establishes `apps/lilith/` as the in-tree home for the launcher, sharing the root `VERSION` SemVer source of truth with `blackwall`.
- Gives launcher contributors a concrete, contract-aligned UX (`Browse Game Folder -> Recompile -> Progress Bar -> Play`) and visual specification ([`docs/LILITH_PLAN.md`](../../LILITH_PLAN.md)) alongside reproducible High-DPI/fractional scaling and release packaging requirements from day one.
