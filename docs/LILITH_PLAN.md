# Lilith - Cross-Platform Dear ImGui Launcher Plan

Status: proposed (Class A planning specification, Refs #1045, ADR 0006).

Lilith is the planned cross-platform (Windows x64 and Linux x86_64) Dear ImGui desktop launcher for **Blackwall**, a native x64 title runner (not an emulator). It provides a minimal, single-screen user experience backed by the runner-published contracts in [`docs/LAUNCHER_REQUIREMENTS.md`](LAUNCHER_REQUIREMENTS.md) and styled with the Blackwall Design System v1.3.0 from `Blackwall-xs/Blackwall-xs.github.io`.

---

## 1. Aesthetic and Design System v1.3.0 Mapping

Lilith maps the Blackwall Design System v1.3.0 tokens directly into Dear ImGui style variables, custom draw-list primitives, and window/icon assets:

| Token Category | Value / Specification | Lilith ImGui Mapping |
| :--- | :--- | :--- |
| Background | `#080808` | Main viewport clear colour and `ImGuiCol_WindowBg` |
| Panels / Surfaces | `#121212`, `#171717` | Drawer, modal, and secondary panel backgrounds (`ImGuiCol_ChildBg`, `ImGuiCol_PopupBg`) |
| Card Gradient | `#161618` -> `#121213` | Custom `ImDrawList::AddRectFilledMultiColor` on the main launcher card |
| Progress Track | `#26262A` | Pill progress bar background track |
| Borders | `#1E1E1E`, `#2B2B2F`, `#47474D` | Subtle hairline dividers, card border, and hover/focus outlines |
| Text Hierarchy | `#F2F2F7` (primary), `#C3C3C9` (secondary), `#8E8E93` (muted) | `ImGuiCol_Text`, secondary labels, and disabled/metadata text |
| Primary Accent | `#E50914` | Primary action button (`Play`), active progress fill, and `3px` left accent bar |
| Warm Hover | `#FF1F29` | `ImGuiCol_ButtonHovered` for primary CTA and active interactive highlights |
| Signal Colours | `#22D3EE` (info), `#FBBF24` (warn), `#E879F9` (stage), `#4ADE80` (pass), `#F87171` (fail) | Status badges, log severity tags, and preflight/doctor indicators |
| Corner Radii | `4px` (controls), `10px` (panels), `16px` (main card), `999px` (pill bar) | `FrameRounding`, `ChildRounding`, `WindowRounding`, and pill progress bar |
| Signature Motifs | Corner brackets, `3px` left accent bar, tiled `blackwall-icon.ico` / `.png` | Custom `ImDrawList` corner brackets on the main card, `3px` `#E50914` left bar on active status/card, and tiled subtle `blackwall-icon` background pattern plus native `.ico`/`.png` window icon |

---

## 2. Minimal 4-Control Single-Screen UI and Contracts

The primary window is intentionally limited to **4 core controls** plus a **collapsible log drawer**, keeping the workflow linear and uncluttered:

1. **Browse Game Folder**: Opens a native OS folder picker, validates the selected title package folder (manifest presence, absolute path), and updates the typed launcher configuration (`LC-1` through `LC-7`).
2. **Recompile**: Triggers shader/pipeline preparation (`STG-*` warm-up / pre-lift) using the exact same environment-builder function as Play (`ENV-1` through `ENV-4`) so driver cache keys match.
3. **Pill Loading / Progress Bar**: `999px`-radius `#26262A` track with `#E50914` fill showing real-time stage progress, percentage, and current step label.
4. **Play**: Spawns the `blackwall` runner via the unified environment builder (`ENV-4`, `ENV-5`, `ENV-6`), respecting safe-mode (`SAFE-*`) and runner-published facts (`FAC-*`, `blackwall --doctor --json` / `blackwall.doctor/1`).
5. **Collapsible Log Drawer**: Streams piped `stdout`/`stderr` (`ENV-5`, `LOG-*`) with colour-coded signal tags (`#22D3EE`, `#FBBF24`, `#4ADE80`, `#F87171`) and a one-click diagnostics/evidence bundle export (`PKG-*`).

---

## 3. High-DPI and Multi-Resolution Engine

Lilith must render crisply across `100%` to `250%` display scaling and `720p` to `4K` resolutions on both platforms:

- **Windows x64**: Declare `PerMonitorV2` DPI awareness in the application manifest and handle `WM_DPICHANGED` to resize the window and update the active scale factor.
- **Linux x86_64**: Support Wayland `wp_fractional_scale_v1` (via SDL3/GLFW or native Wayland backend) and X11 DPI queries (`Xft.dpi` / `XRandR`).
- **Dynamic ImGui Scaling**: On any scale factor change, rebuild the ImGui font atlas at the new pixel size and call `ImGuiStyle::ScaleAllSizes` from a clean base style so `4px`/`10px`/`16px`/`999px` radii, `3px` accent bars, and padding remain proportional.

---

## 4. Single-Source SemVer and GitHub Releases Workflow

- **Single-Source SemVer**: A root `VERSION` file (read by CMake `project(lilith VERSION ...)`) drives:
  - C++ compile-time version macros (`LILITH_VERSION_STRING`, `LILITH_VERSION_MAJOR/MINOR/PATCH`),
  - Windows `VERSIONINFO` `.rc` resource metadata,
  - CLI `--version` output,
  - Linux `.desktop` file metadata.
- **Tag-Triggered GitHub Releases**: Pushing a `vX.Y.Z` git tag triggers a release workflow that builds:
  - **Windows x64 (MSVC)**: `lilith-vX.Y.Z-windows-x64.zip`
  - **Linux x86_64**: `lilith-vX.Y.Z-linux-x86_64.tar.gz` (and/or AppImage)
  - **Checksums**: `SHA256SUMS.txt` covering all uploaded release artifacts.

---

## 5. Implementation Breakdown (L1 - L6)

| Stage | Scope | Key Deliverables |
| :--- | :--- | :--- |
| **L1** | Project skeleton and single-source SemVer | CMake build (Windows x64 + Linux x86_64), `VERSION` file, `.rc` `VERSIONINFO`, `--version`, `.desktop`, `blackwall-icon.ico`/`.png` integration |
| **L2** | High-DPI and Design System v1.3.0 renderer | `PerMonitorV2` + `WM_DPICHANGED`, Wayland `wp_fractional_scale_v1` / X11 DPI, dynamic font atlas rebuild, `ScaleAllSizes`, Design System v1.3.0 tokens and corner brackets |
| **L3** | Typed config and environment builder | `LC-1`..`LC-7` typed config + atomic save, `ENV-1`..`ENV-6` unified environment builder, `blackwall --doctor --json` (`blackwall.doctor/1`) consumer |
| **L4** | Minimal 4-control UI and log drawer | Browse Game Folder, Recompile, Pill Progress Bar, Play, and collapsible `LOG-*` drawer |
| **L5** | Diagnostics and packaging (`PKG-*` / `SAFE-*`) | Safe-mode toggles, headless `--dry-run` / `--print-plan` verification, diagnostics bundle export |
| **L6** | Tag-triggered GitHub Releases CI | Release workflow for `v*` tags producing Windows x64 zip, Linux x86_64 archive/AppImage, and `SHA256SUMS.txt` |

---

## 6. Open Maintainer Questions (Issue #1045)

Before implementation begins, `@hexcess` approval is needed on three questions:

1. **Repository placement**: Should Lilith live in a dedicated `Blackwall-xs/lilith` repository or under `apps/lilith/` in `Blackwall-xs/blackwall-core`?
2. **Release bundling scope**: Should Lilith GitHub Releases ship the standalone launcher only initially (requiring a local runner build per ADR 0003), or bundle the runner binary once a title reaches Stage 4 playability?
3. **Offline package pre-lift and Linux scope**: Should `blackwall` expose a dedicated offline package shader pre-lift CLI verb for the Recompile button, and what is the target Linux Vulkan / precompile scope for the initial Lilith release?
