// M1: the integrated-against-discrete comparison and the two per-title report
// writers.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "sx_check.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using blackwall::StatusCode;
using blackwall::XMemAdapterClass;
using blackwall::bench::AdapterComparison;
using blackwall::bench::AdapterComparisonValue;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::CompareAdapters;
using blackwall::bench::TitleMeasurement;
using blackwall::bench::WriteTitleJson;
using blackwall::bench::WriteTitleText;

bool Near(double actual, double expected, double tolerance) {
    return std::fabs(actual - expected) <= tolerance;
}

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

const AdapterComparisonValue* FindValue(const AdapterComparison& comparison, const char* metric) {
    for (const AdapterComparisonValue& value : comparison.values) {
        if (value.metric == metric) {
            return &value;
        }
    }
    return nullptr;
}

AdapterMeasurement MakeAdapter(XMemAdapterClass adapter_class, const std::string& description) {
    AdapterMeasurement adapter{};
    adapter.description = description;
    adapter.adapter_class = adapter_class;
    adapter.heap_plan = adapter_class == XMemAdapterClass::Integrated ? "uma-identity" : "discrete-staged";
    adapter.needs_staging_copy = adapter_class != XMemAdapterClass::Integrated;
    adapter.dedicated_video_memory = adapter_class == XMemAdapterClass::Integrated ? 0 : 8ull * 1024ull * 1024ull * 1024ull;
    adapter.shared_system_memory = 16ull * 1024ull * 1024ull * 1024ull;
    adapter.r2_rung = "rung3-opened-heap";
    adapter.frame_time.frames = 100;
    adapter.frame_time.mean_ms = 10.0;
    adapter.frame_time.p95_ms = 12.0;
    adapter.frame_time.fps = 100.0;
    adapter.page_ops.average_us = 4.0;
    adapter.copies.frames = 100;
    adapter.copies.bytes_per_frame_mean = 1048576;
    adapter.copies.bytes_per_frame_peak = 2097152;
    return adapter;
}

void TestCompareBothClasses() {
    AdapterMeasurement integrated = MakeAdapter(XMemAdapterClass::Integrated, "iGPU");
    AdapterMeasurement discrete = MakeAdapter(XMemAdapterClass::Discrete, "dGPU");
    discrete.frame_time.mean_ms = 12.0;
    discrete.frame_time.p95_ms = 15.0;
    discrete.frame_time.fps = 80.0;
    discrete.page_ops.average_us = 5.0;
    discrete.copies.bytes_per_frame_mean = 2097152;
    discrete.copies.bytes_per_frame_peak = 4194304;

    const AdapterComparison comparison = CompareAdapters({integrated, discrete});
    SX_REQUIRE(comparison.integrated == "iGPU");
    SX_REQUIRE(comparison.discrete == "dGPU");
    SX_REQUIRE(comparison.note.empty());
    SX_REQUIRE(comparison.values.size() == 6);

    const AdapterComparisonValue* frame = FindValue(comparison, "frame_mean_ms");
    SX_REQUIRE(frame != nullptr);
    SX_REQUIRE(Near(frame->integrated, 10.0, 1e-9));
    SX_REQUIRE(Near(frame->discrete, 12.0, 1e-9));
    SX_REQUIRE(Near(frame->delta, 2.0, 1e-9));
    SX_REQUIRE(Near(frame->ratio, 1.2, 1e-9));

    const AdapterComparisonValue* copies = FindValue(comparison, "bytes_copied_mean");
    SX_REQUIRE(copies != nullptr);
    SX_REQUIRE(Near(copies->delta, 1048576.0, 1e-9));
    SX_REQUIRE(Near(copies->ratio, 2.0, 1e-9));

    // The comparison names the metrics a reader can act on, and nothing else.
    SX_REQUIRE(FindValue(comparison, "fps") != nullptr);
    SX_REQUIRE(FindValue(comparison, "page_op_average_us") != nullptr);
    SX_REQUIRE(FindValue(comparison, "frame_p95_ms") != nullptr);
    SX_REQUIRE(FindValue(comparison, "bytes_copied_peak") != nullptr);
}

void TestCompareWithOneClass() {
    const AdapterMeasurement integrated = MakeAdapter(XMemAdapterClass::Integrated, "iGPU");
    const AdapterComparison comparison = CompareAdapters({integrated});
    SX_REQUIRE(comparison.integrated == "iGPU");
    SX_REQUIRE(comparison.discrete.empty());
    SX_REQUIRE(comparison.values.empty());
    // An empty comparison says why it is empty, so it cannot read as a tie.
    SX_REQUIRE(Contains(comparison.note, "no discrete adapter"));

    const AdapterMeasurement discrete = MakeAdapter(XMemAdapterClass::Discrete, "dGPU");
    const AdapterComparison mirrored = CompareAdapters({discrete});
    SX_REQUIRE(mirrored.integrated.empty());
    SX_REQUIRE(mirrored.discrete == "dGPU");
    SX_REQUIRE(Contains(mirrored.note, "no integrated adapter"));
}

void TestCompareWithNoAdapter() {
    const AdapterComparison comparison = CompareAdapters({});
    SX_REQUIRE(comparison.values.empty());
    SX_REQUIRE(Contains(comparison.note, "No adapter was measured"));
}

void TestCompareNamesTheRungDifference() {
    AdapterMeasurement integrated = MakeAdapter(XMemAdapterClass::Integrated, "iGPU");
    AdapterMeasurement discrete = MakeAdapter(XMemAdapterClass::Discrete, "dGPU");
    integrated.r2_rung = "rung1-custom-uma";
    discrete.r2_rung = "rung2-staging-copy";
    const AdapterComparison comparison = CompareAdapters({integrated, discrete});
    SX_REQUIRE(Contains(comparison.note, "rung1-custom-uma"));
    SX_REQUIRE(Contains(comparison.note, "rung2-staging-copy"));
}

void TestCompareGuardsTheRatio() {
    AdapterMeasurement integrated = MakeAdapter(XMemAdapterClass::Integrated, "iGPU");
    AdapterMeasurement discrete = MakeAdapter(XMemAdapterClass::Discrete, "dGPU");
    integrated.copies.bytes_per_frame_mean = 0;
    discrete.copies.bytes_per_frame_mean = 512;
    const AdapterComparison comparison = CompareAdapters({integrated, discrete});
    const AdapterComparisonValue* copies = FindValue(comparison, "bytes_copied_mean");
    SX_REQUIRE(copies != nullptr);
    // Zero against zero is not a ratio; the delta still carries the difference.
    SX_REQUIRE(Near(copies->ratio, 0.0, 1e-9));
    SX_REQUIRE(Near(copies->delta, 512.0, 1e-9));
}

TitleMeasurement SampleTitle() {
    TitleMeasurement measurement{};
    measurement.title_id = "concept-destruction";
    measurement.build = "blackwall 0.1.0 (release)";
    measurement.host = "windows / 16 logical cpus / 32768 MiB ram";
    measurement.arms = {"frame-loop"};
    measurement.adapters = {MakeAdapter(XMemAdapterClass::Integrated, "iGPU"),
                            MakeAdapter(XMemAdapterClass::Discrete, "dGPU")};
    measurement.notes = {"Synthetic workload: no title ran."};
    return measurement;
}

void TestJsonReport() {
    const TitleMeasurement measurement = SampleTitle();
    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"schema\": \"blackwall.bench.title/1\""));
    SX_REQUIRE(Contains(json, "\"title_id\": \"concept-destruction\""));
    SX_REQUIRE(Contains(json, "\"arms\": ["));
    SX_REQUIRE(Contains(json, "\"frame-loop\""));
    SX_REQUIRE(Contains(json, "\"class\": \"integrated\""));
    SX_REQUIRE(Contains(json, "\"class\": \"discrete\""));
    SX_REQUIRE(Contains(json, "\"r2_rung\": \"rung3-opened-heap\""));
    SX_REQUIRE(Contains(json, "\"frame_time\": {"));
    SX_REQUIRE(Contains(json, "\"page_ops\": {"));
    SX_REQUIRE(Contains(json, "\"copies\": {"));
    SX_REQUIRE(Contains(json, "\"comparison\": {"));
    SX_REQUIRE(Contains(json, "\"metric\": \"frame_mean_ms\""));
    SX_REQUIRE(!json.empty());
    SX_REQUIRE(json.front() == '{');
    SX_REQUIRE(json.back() == '\n');
}

void TestJsonEscapesText() {
    TitleMeasurement measurement = SampleTitle();
    measurement.adapters[0].description = "card \"quoted\"\\named";
    measurement.notes = {"line one\nline two\ttabbed"};
    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "card \\\"quoted\\\"\\\\named"));
    SX_REQUIRE(Contains(json, "line one\\nline two\\ttabbed"));
}

void TestJsonWritesNullForNonFinite() {
    TitleMeasurement measurement = SampleTitle();
    measurement.adapters[0].frame_time.mean_ms = std::nan("");
    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"mean_ms\": null"));
}

void TestReportRefusals() {
    TitleMeasurement measurement = SampleTitle();
    measurement.title_id.clear();
    std::string out = "stale";
    const blackwall::Status no_title = WriteTitleJson(measurement, out);
    SX_REQUIRE(!no_title.ok());
    SX_REQUIRE(no_title.code == StatusCode::InvalidArgument);
    SX_REQUIRE(out.empty());

    out = "stale";
    SX_REQUIRE(!WriteTitleText(measurement, out).ok());
    SX_REQUIRE(out.empty());

    TitleMeasurement empty = SampleTitle();
    empty.adapters.clear();
    SX_REQUIRE(!WriteTitleJson(empty, out).ok());
    SX_REQUIRE(!WriteTitleText(empty, out).ok());
    SX_REQUIRE(out.empty());
}

void TestTextReport() {
    const TitleMeasurement measurement = SampleTitle();
    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "blackwall bench: concept-destruction"));
    SX_REQUIRE(Contains(text, "build: blackwall 0.1.0 (release)"));
    SX_REQUIRE(Contains(text, "arms: frame-loop"));
    SX_REQUIRE(Contains(text, "adapters\n"));
    SX_REQUIRE(Contains(text, "frame time (ms)"));
    SX_REQUIRE(Contains(text, "page ops (us)"));
    SX_REQUIRE(Contains(text, "bytes copied per frame"));
    SX_REQUIRE(Contains(text, "integrated vs discrete"));
    SX_REQUIRE(Contains(text, "frame_mean_ms"));
    SX_REQUIRE(Contains(text, "integrated: iGPU"));
    SX_REQUIRE(Contains(text, "discrete:   dGPU"));
    SX_REQUIRE(Contains(text, "- Synthetic workload: no title ran."));
    // The readable report carries the adapters' memory sizes, so a reader can
    // tell which card the numbers belong to.
    SX_REQUIRE(Contains(text, "8192"));
}

void TestTextReportOmitsEmptySections() {
    TitleMeasurement measurement = SampleTitle();
    measurement.adapters.resize(1);
    measurement.adapters[0].page_ops.rows.clear();
    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    // No page operation ran, so there is no table to print - and the comparison
    // is empty of values but says why.
    SX_REQUIRE(!Contains(text, "page ops by kind"));
    SX_REQUIRE(Contains(text, "no discrete adapter"));
}

}  // namespace

int main() {
    TestCompareBothClasses();
    TestCompareWithOneClass();
    TestCompareWithNoAdapter();
    TestCompareNamesTheRungDifference();
    TestCompareGuardsTheRatio();
    TestJsonReport();
    TestJsonEscapesText();
    TestJsonWritesNullForNonFinite();
    TestReportRefusals();
    TestTextReport();
    TestTextReportOmitsEmptySections();
    std::printf("test_bench_report: all checks passed\n");
    return 0;
}
