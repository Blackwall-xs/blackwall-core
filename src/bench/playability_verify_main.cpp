// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// `blackwall_playability_verify` - the Stage 4 playability run evidence verifier
// (issue #562, docs/TITLE_BRINGUP.md).
//
// It reads one `blackwall.playability.evidence/1` record, judges it against the
// Stage 4 playability acceptance criteria and prints PASS or FAIL for each
// criterion, with the evidence fields it needed and did not find. Device-free
// and offline: no title, no package, no host API. The CLI logic lives in
// RunPlayabilityVerifyCli so the test drives the same path.

#include <cstdio>
#include <string>

#include "blackwall/bench/playability.h"

int main(int argc, char** argv) {
    std::string out;
    std::string err;
    const int code = blackwall::bench::RunPlayabilityVerifyCli(argc, argv, &out, &err);
    if (!out.empty()) {
        std::fwrite(out.data(), 1, out.size(), stdout);
    }
    if (!err.empty()) {
        std::fwrite(err.data(), 1, err.size(), stderr);
    }
    return code;
}
