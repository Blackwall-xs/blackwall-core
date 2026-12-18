// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The statistical rules the harness's reports share.
//
// A percentile is nearest-rank: the sample at ceil(p * n) in an ascending set,
// 1-based, so p95 of 20 samples is the 19th smallest and p95 of 100 samples the
// 95th. The rule is written once because a report is compared with an older
// one, and two definitions of the same percentile would make a delta that is
// not a change. The frame-log summary (src/runtime/frame_log.cpp) uses the same
// helper, so the two reports cannot disagree.
//
// A deviation is the population standard deviation about a given mean, the
// rule the frame-time report writes as `stddev_ms`. It is shared for the same
// reason: a frame-log report and a harness report state the same number for
// the same intervals, and an empty series answers zero.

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

inline double PopulationStddev(const std::vector<double>& samples, double mean) {
    if (samples.empty()) {
        return 0.0;
    }
    double sum = 0.0;
    for (const double sample : samples) {
        const double delta = sample - mean;
        sum += delta * delta;
    }
    return std::sqrt(sum / static_cast<double>(samples.size()));
}

}  // namespace blackwall::bench
