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
// The core language decision is ADR 0001 (docs/plan/adr/0001-cplusplus-core-language.md):
// C++20, Blackwall's own core, GPL-3.0-or-later.
#pragma once

#include <string>

#include "blackwall/build_identity.hpp"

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

// Issue #1105: the build identity generated at configure time by CMake. The
// header carries only the short commit ("unknown" when git is absent), the
// dirty flag, the build type, the compiler id and version and the UTC build
// date. The runner-version members above stay byte-identical for older readers.
struct BuildIdentity {
    std::string commit;
    bool dirty = false;
    std::string build_type;
    std::string compiler;
    std::string date;
    bool present = false;
};

// The build identity this binary was configured with.
inline BuildIdentity CurrentBuildIdentity() {
    BuildIdentity identity;
    identity.commit = kBuildCommit;
    identity.dirty = kBuildDirty;
    identity.build_type = kBuildType;
    identity.compiler = kBuildCompiler;
    identity.date = kBuildDate;
    identity.present = true;
    return identity;
}

// The dirty marker printed beside the commit in the version output.
inline constexpr const char* kBuildDirtyMarker = kBuildDirty ? "dirty" : "clean";

}  // namespace blackwall
