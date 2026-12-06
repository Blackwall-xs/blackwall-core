// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// N1 scaffolding smoke test: the version header is wired to the CMake project
// version, the licence identity is GPL-3.0-or-later, and the banner a binary
// prints carries both.
#include <cstring>
#include <iostream>
#include <string>

#include "blackwall/version.hpp"
#include "sx_check.h"

int main() {
    const std::string version = blackwall::kVersionString;
    SX_REQUIRE(!version.empty());

    // "major.minor.patch": the CMake project version format, nothing else.
    int dots = 0;
    for (const char c : version) {
        if (c == '.') {
            ++dots;
        } else {
            SX_REQUIRE(c >= '0' && c <= '9');
        }
    }
    SX_REQUIRE(dots == 2);

    // The numeric fields and the string must describe the same version.
    const std::string rebuilt = std::to_string(blackwall::kVersionMajor) + "." +
                                std::to_string(blackwall::kVersionMinor) + "." +
                                std::to_string(blackwall::kVersionPatch);
    SX_REQUIRE(rebuilt == version);

    SX_REQUIRE(std::strcmp(blackwall::kLicenseId, "GPL-3.0-or-later") == 0);

    const std::string banner = blackwall::kVersionBanner;
    SX_REQUIRE(banner.find(version) != std::string::npos);
    SX_REQUIRE(banner.find("GPL-3.0-or-later") != std::string::npos);

    std::cout << "[test_version] PASSED (" << banner << ")\n";
    return 0;
}
