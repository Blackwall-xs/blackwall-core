// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Project version and licence identity, in one place.
//
// The numbers are not edited here: `project(Blackwall VERSION x.y.z ...)` in
// the top-level CMakeLists.txt is the single source of truth, and the build
// passes them down as BLACKWALL_VERSION_* definitions on the `blackwall_core`
// target. The `#ifndef` fallbacks below only exist so a translation unit that
// forgets to link `blackwall_core` still compiles; they are deliberately the
// same values as the CMake project so a mismatch is a build-system bug, not a
// silent version drift.
//
// The core language decision is ADR 0001 (docs/adr/0001-cplusplus-core-language.md
// in the plan repository Blackwall-xs/blackwall-plan-tasks): C++20, adapted from
// ScarlettX.
#pragma once

#ifndef BLACKWALL_VERSION_MAJOR
#define BLACKWALL_VERSION_MAJOR 0
#endif
#ifndef BLACKWALL_VERSION_MINOR
#define BLACKWALL_VERSION_MINOR 1
#endif
#ifndef BLACKWALL_VERSION_PATCH
#define BLACKWALL_VERSION_PATCH 0
#endif
#ifndef BLACKWALL_VERSION_STRING
#define BLACKWALL_VERSION_STRING "0.1.0"
#endif
#ifndef BLACKWALL_LICENSE
#define BLACKWALL_LICENSE "GPL-3.0-or-later"
#endif

namespace blackwall {

inline constexpr int kVersionMajor = BLACKWALL_VERSION_MAJOR;
inline constexpr int kVersionMinor = BLACKWALL_VERSION_MINOR;
inline constexpr int kVersionPatch = BLACKWALL_VERSION_PATCH;

// Exactly the CMake project version, for example "0.1.0".
inline constexpr const char* kVersionString = BLACKWALL_VERSION_STRING;

// SPDX identifier of the licence the whole repository ships under.
inline constexpr const char* kLicenseId = BLACKWALL_LICENSE;

// One line a binary can print: "Blackwall 0.1.0 (GPL-3.0-or-later)".
inline constexpr const char* kVersionBanner =
    "Blackwall " BLACKWALL_VERSION_STRING " (" BLACKWALL_LICENSE ")";

}  // namespace blackwall
