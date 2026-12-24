// M1: the integrated-against-discrete comparison and the two per-title report
// writers.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "sx_check.h"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "blackwall/gpu/warm_manifest.h"

namespace {

using blackwall::StatusCode;
using blackwall::XMemAdapterClass;
using blackwall::bench::AdapterComparison;
using blackwall::bench::AdapterComparisonValue;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::CompareAdapters;
using blackwall::bench::EvaluateStage4;
using blackwall::bench::Stage4BudgetTier;
using blackwall::bench::Stage4BudgetTierTargets;
using blackwall::bench::Stage4MemoryBandForDevice;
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

void TestHostIdentityFieldsAndBuildObject() {
    // Issue #1158: the report carries the adapter driver and runtime versions
    // and the configure-time build identity object when present.
    TitleMeasurement measurement = SampleTitle();
    measurement.adapters[0].driver_version = "32.0.31013.0";
    measurement.adapters[0].d3d12_core_version = "10.0.22621.1";
    measurement.adapters[0].agility_sdk_version = "620";
    measurement.build_identity.present = true;
    measurement.build_identity.commit = "ec46cd86";
    measurement.build_identity.dirty = false;
    measurement.build_identity.build_type = "Release";
    measurement.build_identity.compiler = "MSVC 19.44.35230";
    measurement.build_identity.date = "2026-12-24T00:00:00Z";

    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"driver_version\": \"32.0.31013.0\""));
    SX_REQUIRE(Contains(json, "\"d3d12_core_version\": \"10.0.22621.1\""));
    SX_REQUIRE(Contains(json, "\"agility_sdk_version\": \"620\""));
    SX_REQUIRE(Contains(json, "\"build_identity\": {"));
    SX_REQUIRE(Contains(json, "\"commit\": \"ec46cd86\""));
    SX_REQUIRE(Contains(json, "\"dirty\": false"));
    SX_REQUIRE(Contains(json, "\"build_type\": \"Release\""));
    SX_REQUIRE(Contains(json, "\"compiler\": \"MSVC 19.44.35230\""));
    SX_REQUIRE(Contains(json, "\"date\": \"2026-12-24T00:00:00Z\""));

    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "host runtime identity"));
    SX_REQUIRE(Contains(text, "driver_version"));
    SX_REQUIRE(Contains(text, "32.0.31013.0"));
    SX_REQUIRE(Contains(text, "d3d12_core_version"));
    SX_REQUIRE(Contains(text, "agility_sdk_version"));
    SX_REQUIRE(Contains(text, "build_identity: commit=ec46cd86"));

    // An older report without the additive build identity keeps its shape:
    // the object is omitted, while the adapter version fields are additive.
    TitleMeasurement older = SampleTitle();
    std::string older_json;
    SX_REQUIRE(WriteTitleJson(older, older_json).ok());
    SX_REQUIRE(!Contains(older_json, "\"build_identity\":"));
    SX_REQUIRE(Contains(older_json, "\"driver_version\": \"\""));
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

// An adapter row with a reading of every Stage 4 metric, published dedicated
// VRAM and a fixed tracked GPU peak, for the band-ceiling report checks.
AdapterMeasurement BandAdapter(uint64_t dedicated_vram_bytes, uint64_t peak_tracked_gpu_bytes) {
    AdapterMeasurement adapter = MakeAdapter(XMemAdapterClass::Discrete, "dGPU");
    adapter.dedicated_video_memory = dedicated_vram_bytes;
    adapter.rendered.frames = 100;
    adapter.rendered.fps = 60.0;
    adapter.presented.frames = 100;
    adapter.presented.fps = 60.0;
    adapter.frame_time.mean_ms = 10.0;
    adapter.frame_time.p95_ms = 12.0;
    adapter.frame_time.p99_ms = 14.0;
    // Issue #952: the two GPU time rows need a reading to pass the
    // measured-per-title gate on this hand-built adapter row.
    adapter.gpu_time.measured = true;
    adapter.gpu_time.frames = 100;
    adapter.gpu_time.mean_ms = 4.0;
    adapter.gpu_time.p95_ms = 6.0;
    adapter.memory.measured = true;
    adapter.memory.samples = 100;
    adapter.memory.rss_bytes = 100ull * 1024ull * 1024ull;
    adapter.memory.peak_rss_bytes = 100ull * 1024ull * 1024ull;
    adapter.memory.commit_bytes = 120ull * 1024ull * 1024ull;
    adapter.memory.peak_commit_bytes = 120ull * 1024ull * 1024ull;
    adapter.memory.peak_tracked_gpu_bytes = peak_tracked_gpu_bytes;
    adapter.copies.frames = 100;
    adapter.copies.bytes_per_frame_mean = 1024ull * 1024ull;
    blackwall::bench::ResolutionRungMeasurement rung{};
    rung.internal = blackwall::bench::Resolution{1280, 720};
    rung.output = blackwall::bench::Resolution{1920, 1080};
    rung.cache_mode = "warm";
    rung.frame_time.frames = 100;
    rung.frame_time.mean_ms = 10.0;
    rung.frame_time.p95_ms = 12.0;
    rung.frame_time.p99_ms = 14.0;
    rung.rendered.frames = 100;
    rung.rendered.fps = 60.0;
    rung.presented.frames = 100;
    rung.presented.fps = 60.0;
    adapter.rungs.push_back(rung);
    return adapter;
}

void TestReportCarriesTheMemoryBandCeilings() {
    // Issue #755: an 8 GiB adapter selects the 6to10gib band, and the report's
    // metrics rows carry that band's three cost ceilings.
    TitleMeasurement measurement{};
    measurement.title_id = "some-package";
    measurement.build = "blackwall test (release)";
    measurement.host = "test host";
    measurement.arms = {"frame-loop"};
    measurement.adapters.push_back(
        BandAdapter(8ull * 1024ull * 1024ull * 1024ull, 1ull * 1024ull * 1024ull * 1024ull));

    const auto band = Stage4MemoryBandForDevice(measurement.adapters[0].dedicated_video_memory);
    const auto targets = Stage4BudgetTierTargets("some-package", Stage4BudgetTier::Fps60, band);
    measurement.stage4 = EvaluateStage4(measurement, targets, true);
    SX_REQUIRE(measurement.stage4.memory_band == "6to10gib");
    SX_REQUIRE(measurement.stage4.targets_met);

    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"memory_band\": \"6to10gib\""));
    SX_REQUIRE(Contains(json, "\"metric\": \"peak_rss_bytes\""));
    // 6to10gib: copies (tracked GPU ceiling) 4 GiB, peak RSS 4 GiB, peak
    // commit 6 GiB, written into the metrics rows as their targets.
    SX_REQUIRE(Contains(json, "\"target\": 4294967296.000"));
    SX_REQUIRE(Contains(json, "\"target\": 6442450944.000"));
    SX_REQUIRE(Contains(json, "\"targets_met\": true"));

    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "memory_band: 6to10gib"));
    SX_REQUIRE(Contains(text, "4096 MiB"));
    SX_REQUIRE(Contains(text, "verdict: PASS"));

    // A tracked GPU peak above the band's GPU ceiling fails the band: the
    // report says targets_met false while every metric row is still met.
    measurement.adapters[0].memory.peak_tracked_gpu_bytes = 5ull * 1024ull * 1024ull * 1024ull;
    measurement.stage4 = EvaluateStage4(measurement, targets, true);
    SX_REQUIRE(!measurement.stage4.targets_met);
    SX_REQUIRE(Contains(measurement.stage4.summary, "memory band 6to10gib status is fail"));
    std::string failed_json;
    SX_REQUIRE(WriteTitleJson(measurement, failed_json).ok());
    SX_REQUIRE(Contains(failed_json, "\"targets_met\": false"));
    SX_REQUIRE(Contains(failed_json, "\"status\": \"fail\""));
    std::string failed_text;
    SX_REQUIRE(WriteTitleText(measurement, failed_text).ok());
    SX_REQUIRE(Contains(failed_text, "verdict: FAIL"));
    SX_REQUIRE(Contains(failed_text, "memory band 6to10gib status is fail"));

    // A tier with no band writes an empty memory_band and no memory ceiling.
    // The same run judged against the two-argument tier keeps the three rows
    // measured and unthresholded.
    TitleMeasurement plain{};
    plain.title_id = "some-package";
    plain.build = "blackwall test (release)";
    plain.host = "test host";
    plain.arms = {"frame-loop"};
    plain.adapters.push_back(
        BandAdapter(8ull * 1024ull * 1024ull * 1024ull, 1ull * 1024ull * 1024ull * 1024ull));
    plain.stage4 = EvaluateStage4(
        plain, Stage4BudgetTierTargets("some-package", Stage4BudgetTier::Fps60), true);
    SX_REQUIRE(plain.stage4.memory_band.empty());
    std::string plain_json;
    SX_REQUIRE(WriteTitleJson(plain, plain_json).ok());
    SX_REQUIRE(Contains(plain_json, "\"memory_band\": \"\""));
    SX_REQUIRE(!Contains(plain_json, "\"target\": 4294967296.000"));
    std::string plain_text;
    SX_REQUIRE(WriteTitleText(plain, plain_text).ok());
    SX_REQUIRE(!Contains(plain_text, "memory_band:"));
}

void TestJsonAndTextCarryCacheSubobjects() {
    TitleMeasurement measurement = SampleTitle();
    measurement.adapters[0].cache = blackwall::bench::CacheStats{};
    measurement.adapters[0].cache.hits = 60;
    measurement.adapters[0].cache.entries = 1;
    measurement.adapters[0].cache.shader_cache = {240, 0, 4};
    measurement.adapters[0].cache.pso_cache = {236, 4, 4};
    measurement.adapters[0].cache_mode = "warm";

    std::string json;
    SX_REQUIRE(WriteTitleJson(measurement, json).ok());
    SX_REQUIRE(Contains(json, "\"shader_cache\": {"));
    SX_REQUIRE(Contains(json, "\"pso_cache\": {"));
    const size_t shader_at = json.find("\"shader_cache\": {");
    const size_t pso_at = json.find("\"pso_cache\": {");
    SX_REQUIRE(shader_at != std::string::npos);
    SX_REQUIRE(pso_at != std::string::npos && pso_at > shader_at);
    const std::string shader_block = json.substr(shader_at, pso_at - shader_at);
    SX_REQUIRE(Contains(shader_block, "\"hits\": 240"));
    SX_REQUIRE(Contains(shader_block, "\"misses\": 0"));
    SX_REQUIRE(Contains(shader_block, "\"entries\": 4"));
    const std::string pso_block = json.substr(pso_at, 200);
    SX_REQUIRE(Contains(pso_block, "\"hits\": 236"));
    SX_REQUIRE(Contains(pso_block, "\"misses\": 4"));
    SX_REQUIRE(Contains(pso_block, "\"entries\": 4"));

    std::string text;
    SX_REQUIRE(WriteTitleText(measurement, text).ok());
    SX_REQUIRE(Contains(text, "warm cache counters"));
    SX_REQUIRE(Contains(text, "shader_hits"));
    SX_REQUIRE(Contains(text, "pso_misses"));
}

void TestSyntheticShaderBlobSetMatchesTheFixture() {
    const std::vector<blackwall::gpu::SyntheticShaderBlob>& blobs =
        blackwall::gpu::SyntheticShaderBlobSet();
    SX_REQUIRE(blobs.size() == 4u);
    const std::string fixture_path =
        std::string(BLACKWALL_SOURCE_DIR) + "/tests/fixtures/warm-cache/blobs.txt";
    std::ifstream fixture(fixture_path, std::ios::binary);
    SX_REQUIRE(static_cast<bool>(fixture));
    const std::string table((std::istreambuf_iterator<char>(fixture)),
                            std::istreambuf_iterator<char>());
    SX_REQUIRE(!table.empty());
    for (const blackwall::gpu::SyntheticShaderBlob& blob : blobs) {
        SX_REQUIRE(!blob.name.empty());
        SX_REQUIRE(!blob.bytes.empty());
        SX_REQUIRE(Contains(table, blob.name + " " + blob.bytes));
    }
    SX_REQUIRE(blobs[0].key == 0x000000000000a001ull);
    SX_REQUIRE(blobs[3].key == 0x000000000000a004ull);
}

}  // namespace

int main() {
    TestCompareBothClasses();
    TestCompareWithOneClass();
    TestCompareWithNoAdapter();
    TestCompareNamesTheRungDifference();
    TestCompareGuardsTheRatio();
    TestJsonReport();
    TestHostIdentityFieldsAndBuildObject();
    TestJsonEscapesText();
    TestJsonWritesNullForNonFinite();
    TestReportRefusals();
    TestTextReport();
    TestTextReportOmitsEmptySections();
    TestReportCarriesTheMemoryBandCeilings();
    TestJsonAndTextCarryCacheSubobjects();
    TestSyntheticShaderBlobSetMatchesTheFixture();
    std::printf("test_bench_report: all checks passed\n");
    return 0;
}
