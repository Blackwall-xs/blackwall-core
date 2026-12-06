// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What both per-title report writers share: the check that there is something
// to report, and the one number format that keeps a JSON file and its readable
// twin showing the same digits.

#include <cmath>
#include <cstdio>
#include <string>

#include "blackwall/bench/benchmark.h"

namespace blackwall::bench::detail {

// A title measurement with no title id has no report to be about, and one with
// no adapter measured nothing. Both are refused instead of written as an empty
// document a reader could mistake for a clean run.
inline Status ValidateForReport(const TitleMeasurement& measurement) {
    if (measurement.title_id.empty()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A title measurement needs a title id to be reported under");
    }
    if (measurement.adapters.empty()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A title measurement needs at least one measured adapter");
    }
    return Status::Ok();
}

// Three decimals, or `null` for a number that is not finite: a report that
// writes "nan" is not JSON and not a reading either.
inline std::string FormatFixed(double value, int precision = 3) {
    if (!std::isfinite(value)) {
        return "null";
    }
    char buffer[64] = {};
    std::snprintf(buffer, sizeof(buffer), "%.*f", precision, value);
    return std::string(buffer);
}

}  // namespace blackwall::bench::detail
