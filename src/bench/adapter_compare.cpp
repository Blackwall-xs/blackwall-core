// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M1: the integrated-against-discrete comparison.
//
// The two adapters are compared on the same numbers a report carries, one row
// per metric. A comparison is only as full as the measurements behind it: a
// host that offers one adapter gets a note saying which class was missing, and
// no value rows at all, so an empty comparison cannot be read as a tie.

#include "blackwall/bench/benchmark.h"

namespace blackwall::bench {
namespace {

const AdapterMeasurement* FindClass(const std::vector<AdapterMeasurement>& adapters,
                                    XMemAdapterClass wanted) {
    for (const AdapterMeasurement& adapter : adapters) {
        if (adapter.adapter_class == wanted) {
            return &adapter;
        }
    }
    return nullptr;
}

AdapterComparisonValue MakeValue(const char* metric, double integrated, double discrete) {
    AdapterComparisonValue value{};
    value.metric = metric ? metric : "";
    value.integrated = integrated;
    value.discrete = discrete;
    value.delta = discrete - integrated;
    // A ratio against zero is not a quantity: an adapter that copied nothing
    // has no "times more" to report, so the ratio stays 0 and the delta carries
    // the difference.
    value.ratio = integrated > 0.0 ? discrete / integrated : 0.0;
    return value;
}

// Why the comparison has no value rows, in terms of what ran.
std::string MissingNote(const std::vector<AdapterMeasurement>& adapters, bool have_integrated,
                        bool have_discrete) {
    if (adapters.empty()) {
        return "No adapter was measured, so there is nothing to compare.";
    }
    if (have_integrated) {
        return "Only an integrated adapter was measured on this host; no discrete adapter was "
               "observed, so the comparison is empty rather than equal.";
    }
    if (have_discrete) {
        return "Only a discrete adapter was measured on this host; no integrated adapter was "
               "observed, so the comparison is empty rather than equal.";
    }
    return "No integrated and no discrete adapter was measured on this host; the comparison is "
           "empty rather than equal.";
}

// The sentence a reader needs when the two adapters paid different copies for
// the same workload.
std::string RungNote(const AdapterMeasurement& integrated, const AdapterMeasurement& discrete) {
    if (integrated.r2_rung == discrete.r2_rung) {
        return std::string();
    }
    return "The sample range took rung " + integrated.r2_rung + " on the integrated adapter and " +
           "rung " + discrete.r2_rung +
           " on the discrete one, so the copied bytes differ because the rung differs, not "
           "because the adapter is faster.";
}

}  // namespace

AdapterComparison CompareAdapters(const std::vector<AdapterMeasurement>& adapters) {
    AdapterComparison comparison{};
    const AdapterMeasurement* integrated = FindClass(adapters, XMemAdapterClass::Integrated);
    const AdapterMeasurement* discrete = FindClass(adapters, XMemAdapterClass::Discrete);
    if (integrated != nullptr) {
        comparison.integrated = integrated->description;
    }
    if (discrete != nullptr) {
        comparison.discrete = discrete->description;
    }
    if (integrated == nullptr || discrete == nullptr) {
        comparison.note = MissingNote(adapters, integrated != nullptr, discrete != nullptr);
        return comparison;
    }

    comparison.values.push_back(
        MakeValue("frame_mean_ms", integrated->frame_time.mean_ms, discrete->frame_time.mean_ms));
    comparison.values.push_back(
        MakeValue("frame_p95_ms", integrated->frame_time.p95_ms, discrete->frame_time.p95_ms));
    comparison.values.push_back(MakeValue("fps", integrated->frame_time.fps, discrete->frame_time.fps));
    comparison.values.push_back(MakeValue("page_op_average_us", integrated->page_ops.average_us,
                                          discrete->page_ops.average_us));
    comparison.values.push_back(
        MakeValue("bytes_copied_mean", static_cast<double>(integrated->copies.bytes_per_frame_mean),
                  static_cast<double>(discrete->copies.bytes_per_frame_mean)));
    comparison.values.push_back(
        MakeValue("bytes_copied_peak", static_cast<double>(integrated->copies.bytes_per_frame_peak),
                  static_cast<double>(discrete->copies.bytes_per_frame_peak)));
    comparison.note = RungNote(*integrated, *discrete);
    return comparison;
}

}  // namespace blackwall::bench
