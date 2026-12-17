// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The one statistical rule the harness's reports share.
//
// A percentile is nearest-rank: the sample at ceil(p * n) in an ascending set,
// 1-based, so p95 of 20 samples is the 19th smallest and p95 of 100 samples the
// 95th. The rule is written once because a report is compared with an older
// one, and two definitions of the same percentile would make a delta that is
// not a change. The frame-log summary (src/runtime/frame_log.cpp) uses the same
// helper, so the two reports cannot disagree.

#include <cmath>
#include <cstddef>
#include <vector>

namespace blackwall::bench {

template <typename Sample>
Sample NearestRank(const std::vector<Sample>& ascending, double p) {
    if (ascending.empty()) {
        return Sample{};
    }
    const double rank = std::ceil(p * static_cast<double>(ascending.size()));
    if (rank < 1.0) {
        return ascending.front();
    }
    size_t index = static_cast<size_t>(rank) - 1;
    if (index >= ascending.size()) {
        index = ascending.size() - 1;
    }
    return ascending[index];
}

}  // namespace blackwall::bench
