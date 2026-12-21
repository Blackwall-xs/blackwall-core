// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M3: the Stage 4 measurement targets and the "measured per title" gate. The
// quantities are the harness's own (docs/BENCHMARKS.md); this file only decides
// whether a report carries a reading of each one and whether that reading is
// inside the title's target.

#include "blackwall/bench/targets.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <vector>

#include "blackwall/bench/benchmark.h"
#include "blackwall/bench/statistics.h"
#include "report_internal.h"

namespace blackwall::bench {
namespace {

constexpr double kMebibyte = 1024.0 * 1024.0;

// The synthetic title id a run uses when it measures the harness itself rather
// than a game. It is the one id with a built-in profile.
constexpr const char* kSyntheticTitleId = "blackwall-synthetic";

// How a generic tier's percentile ceilings grow from its frame budget: the same
// factors the synthetic 60 fps profile uses (25 ms p95 and 33.333 ms p99 on a
// 16.667 ms budget).
constexpr double kP95BudgetFactor = 1.5;
constexpr double kP99BudgetFactor = 2.0;

// The rung floors of a generic tier: one rung so a ladder ran, no scaled rung,
// so selecting a tier does not require the synthetic three-rung ladder.
constexpr double kGenericTierLadderRungs = 1.0;
constexpr double kGenericTierLadderScaledRungs = 0.0;

// One metric's reading from one adapter row.
struct AdapterReading {
    bool measured = false;
    double value = 0.0;
    // Why there is no reading. Never empty when `measured` is false.
    std::string note;
};

uint64_t Pixels(const Resolution& resolution) noexcept {
    return static_cast<uint64_t>(resolution.width) * static_cast<uint64_t>(resolution.height);
}

bool Positive(double value) noexcept {
    return std::isfinite(value) && value > 0.0;
}

// A row a frame log produced carries its own missing-reading reasons: the host
// could have measured copies, memory or a ladder, but the log does not carry
// them, and a note that says "this host does not report" would name the wrong
// cause.
bool FromFrameLog(const AdapterMeasurement& adapter) noexcept {
    return adapter.source == kReportSourceFrameLog;
}

// The output resolution a rung was upscaled onto: the rung's own copy of it, or
// the adapter row's when the rung does not carry one.
Resolution RungOutput(const ResolutionRungMeasurement& rung, const AdapterMeasurement& adapter) {
    return Pixels(rung.output) > 0 ? rung.output : adapter.output_resolution;
}

AdapterReading ReadFrameTime(const AdapterMeasurement& adapter, Stage4Metric metric) {
    AdapterReading reading;
    const FrameTimeReport& report = adapter.frame_time;
    if (report.frames == 0) {
        reading.note = FromFrameLog(adapter) ? "the frame log carries no frame record"
                                             : "the frame loop recorded no frame interval";
        return reading;
    }
    const double value = metric == Stage4Metric::FrameTimeMeanMs     ? report.mean_ms
                         : metric == Stage4Metric::FrameTimeP95Ms    ? report.p95_ms
                                                                     : report.p99_ms;
    if (!Positive(value)) {
        reading.note = FromFrameLog(adapter)
                           ? "the frame log carries no positive frame period"
                           : "the frame-time report carries no positive interval";
        return reading;
    }
    reading.measured = true;
    reading.value = value;
    return reading;
}

AdapterReading ReadFramerate(const AdapterMeasurement& adapter, Stage4Metric metric) {
    AdapterReading reading;
    const FramerateReport& report =
        metric == Stage4Metric::RenderedFps ? adapter.rendered : adapter.presented;
    if (report.frames == 0) {
        if (FromFrameLog(adapter)) {
            reading.note = metric == Stage4Metric::RenderedFps
                               ? "the frame log carries no frame record"
                               : "the frame log carries no presented frame";
        } else {
            reading.note = metric == Stage4Metric::RenderedFps
                               ? "no rendered frame was recorded"
                               : "no present was recorded";
        }
        return reading;
    }
    if (!Positive(report.fps)) {
        reading.note = FromFrameLog(adapter) ? "the frame log carries no positive time span"
                                             : "the framerate report carries no positive rate";
        return reading;
    }
    reading.measured = true;
    reading.value = report.fps;
    return reading;
}

AdapterReading ReadCopies(const AdapterMeasurement& adapter) {
    AdapterReading reading;
    if (FromFrameLog(adapter)) {
        reading.note = "the frame log records no copy traffic";
        return reading;
    }
    if (adapter.copies.frames == 0) {
        reading.note = "no copy sample was taken";
        return reading;
    }
    // A zero is a reading here: a frame that copied nothing is the result the
    // staging-copy decision was measured for, and the counters around it say it
    // was taken.
    reading.measured = true;
    reading.value = static_cast<double>(adapter.copies.bytes_per_frame_mean);
    return reading;
}

AdapterReading ReadMemory(const AdapterMeasurement& adapter, Stage4Metric metric) {
    AdapterReading reading;
    const ProcessMemoryReport& memory = adapter.memory;
    if (FromFrameLog(adapter)) {
        reading.note = "the frame log carries no process memory reading";
        return reading;
    }
    if (!memory.measured) {
        reading.note = "this host does not report its own process memory";
        return reading;
    }
    const uint64_t bytes = metric == Stage4Metric::PeakRssBytes ? memory.peak_rss_bytes
                                                                : memory.peak_commit_bytes;
    if (bytes == 0) {
        reading.note = "the process-memory reading carries a zero peak";
        return reading;
    }
    reading.measured = true;
    reading.value = static_cast<double>(bytes);
    return reading;
}

AdapterReading ReadLadder(const AdapterMeasurement& adapter, Stage4Metric metric) {
    AdapterReading reading;
    if (FromFrameLog(adapter)) {
        reading.note = "the frame log carries no resolution ladder";
        return reading;
    }
    if (adapter.rungs.empty()) {
        reading.note = "no resolution ladder ran";
        return reading;
    }
    if (metric == Stage4Metric::LadderRungs) {
        reading.measured = true;
        reading.value = static_cast<double>(adapter.rungs.size());
        return reading;
    }
    uint64_t scaled = 0;
    for (const ResolutionRungMeasurement& rung : adapter.rungs) {
        if (Pixels(rung.internal) != Pixels(RungOutput(rung, adapter))) {
            ++scaled;
        }
    }
    reading.measured = true;
    reading.value = static_cast<double>(scaled);
    return reading;
}

// Issue #952: the per-frame GPU execution time rows come from the adapter row's
// `Stage4GpuTime` reading. A log without `gpu_us` and a workload frame with no
// GPU work leave the reading unmeasured, and the note names that cause instead
// of reporting a zero GPU time.
AdapterReading ReadGpuTime(const AdapterMeasurement& adapter, Stage4Metric metric) {
    AdapterReading reading;
    const Stage4GpuTime& gpu = adapter.gpu_time;
    if (!gpu.measured || gpu.frames == 0) {
        reading.note = FromFrameLog(adapter)
                           ? "the frame log carries no gpu_us record"
                           : "the workload records no per-frame GPU execution time";
        return reading;
    }
    const double value =
        metric == Stage4Metric::GpuTimeMeanMs ? gpu.mean_ms : gpu.p95_ms;
    if (!Positive(value)) {
        reading.note = FromFrameLog(adapter)
                           ? "the frame log's gpu_us records carry no positive GPU time"
                           : "the GPU time reading carries no positive interval";
        return reading;
    }
    reading.measured = true;
    reading.value = value;
    return reading;
}

AdapterReading ReadMetric(const AdapterMeasurement& adapter, Stage4Metric metric) {
    switch (metric) {
        case Stage4Metric::FrameTimeMeanMs:
        case Stage4Metric::FrameTimeP95Ms:
        case Stage4Metric::FrameTimeP99Ms:
            return ReadFrameTime(adapter, metric);
        case Stage4Metric::RenderedFps:
        case Stage4Metric::PresentedFps:
            return ReadFramerate(adapter, metric);
        case Stage4Metric::BytesCopiedPerFrame:
            return ReadCopies(adapter);
        case Stage4Metric::PeakRssBytes:
        case Stage4Metric::PeakCommitBytes:
            return ReadMemory(adapter, metric);
        case Stage4Metric::LadderRungs:
        case Stage4Metric::LadderScaledRungs:
            return ReadLadder(adapter, metric);
        case Stage4Metric::GpuTimeMeanMs:
        case Stage4Metric::GpuTimeP95Ms:
            return ReadGpuTime(adapter, metric);
    }
    AdapterReading reading;
    reading.note = "the metric is not one this gate reads";
    return reading;
}

const Stage4Target* FindTarget(const Stage4Targets& targets, Stage4Metric metric) {
    for (const Stage4Target& target : targets.targets) {
        if (target.metric == metric) {
            return &target;
        }
    }
    return nullptr;
}

const Stage4Metric kAllMetrics[] = {
    Stage4Metric::FrameTimeMeanMs,     Stage4Metric::FrameTimeP95Ms,
    Stage4Metric::FrameTimeP99Ms,      Stage4Metric::RenderedFps,
    Stage4Metric::PresentedFps,        Stage4Metric::BytesCopiedPerFrame,
    Stage4Metric::PeakRssBytes,        Stage4Metric::PeakCommitBytes,
    Stage4Metric::LadderRungs,         Stage4Metric::LadderScaledRungs,
    Stage4Metric::GpuTimeMeanMs,       Stage4Metric::GpuTimeP95Ms,
};

constexpr size_t kMetricCount = sizeof(kAllMetrics) / sizeof(kAllMetrics[0]);

std::string MetricList(const std::vector<const Stage4MetricResult*>& rows) {
    std::string list;
    for (const Stage4MetricResult* row : rows) {
        if (!list.empty()) {
            list += ", ";
        }
        list += row->name;
    }
    return list;
}

// Issue #755: the band metrics whose status is fail, in one comma list, so a
// failed memory band says which of its three readings it failed on.
std::string MemoryBandFailureDetail(const gpu::MemoryBudgetMeasurement& measured) {
    const struct {
        gpu::MemoryBudgetStatus status;
        const char* name;
    } parts[] = {{measured.rss, "rss"}, {measured.commit, "commit"}, {measured.gpu, "gpu"}};
    std::string detail;
    for (const auto& part : parts) {
        if (part.status != gpu::MemoryBudgetStatus::kFail) {
            continue;
        }
        if (!detail.empty()) {
            detail += ", ";
        }
        detail += part.name;
    }
    return detail;
}

Stage4Targets SyntheticProfile() {
    Stage4Targets targets;
    targets.title_id = kSyntheticTitleId;
    targets.source =
        "The harness's own frame loop against the M2 recorded ladder "
        "(docs/BENCHMARKS.md): the slowest recorded rung is 107.6 rendered fps and 9.292 ms "
        "mean / 11.233 ms p99 at 2560x1440 on WARP, with 84.1 MiB observed peak commit. The "
        "floor here is 60 fps (16.667 ms mean, 25 ms p95, 33.333 ms p99), the ladder keeps its "
        "three default rungs with two of them at an internal resolution other than the output (the "
        "1280x720 upscale and the 2560x1440 downscale), the two GPU time rows carry the same "
        "16.667 ms mean and 25 ms p95 frame-budget ceilings, and the memory and copy ceilings "
        "are the recorded peaks with headroom, not the peaks.";
    targets.targets = {
        {Stage4Metric::FrameTimeMeanMs, 16.667},
        {Stage4Metric::FrameTimeP95Ms, 25.0},
        {Stage4Metric::FrameTimeP99Ms, 33.333},
        {Stage4Metric::RenderedFps, 60.0},
        {Stage4Metric::PresentedFps, 60.0},
        {Stage4Metric::BytesCopiedPerFrame, 64.0 * kMebibyte},
        {Stage4Metric::PeakRssBytes, 1024.0 * kMebibyte},
        {Stage4Metric::PeakCommitBytes, 1024.0 * kMebibyte},
        {Stage4Metric::LadderRungs, 3.0},
        {Stage4Metric::LadderScaledRungs, 2.0},
        {Stage4Metric::GpuTimeMeanMs, 16.667},
        {Stage4Metric::GpuTimeP95Ms, 25.0},
    };
    return targets;
}

}  // namespace

const char* Stage4MetricName(Stage4Metric metric) noexcept {
    switch (metric) {
        case Stage4Metric::FrameTimeMeanMs: return "frame_time_mean_ms";
        case Stage4Metric::FrameTimeP95Ms: return "frame_time_p95_ms";
        case Stage4Metric::FrameTimeP99Ms: return "frame_time_p99_ms";
        case Stage4Metric::RenderedFps: return "rendered_fps";
        case Stage4Metric::PresentedFps: return "presented_fps";
        case Stage4Metric::BytesCopiedPerFrame: return "bytes_copied_per_frame";
        case Stage4Metric::PeakRssBytes: return "peak_rss_bytes";
        case Stage4Metric::PeakCommitBytes: return "peak_commit_bytes";
        case Stage4Metric::LadderRungs: return "ladder_rungs";
        case Stage4Metric::LadderScaledRungs: return "ladder_scaled_rungs";
        case Stage4Metric::GpuTimeMeanMs: return "gpu_time_mean_ms";
        case Stage4Metric::GpuTimeP95Ms: return "gpu_time_p95_ms";
    }
    return "unknown";
}

bool Stage4MetricAtLeast(Stage4Metric metric) noexcept {
    switch (metric) {
        case Stage4Metric::RenderedFps:
        case Stage4Metric::PresentedFps:
        case Stage4Metric::LadderRungs:
        case Stage4Metric::LadderScaledRungs:
            return true;
        case Stage4Metric::FrameTimeMeanMs:
        case Stage4Metric::FrameTimeP95Ms:
        case Stage4Metric::FrameTimeP99Ms:
        case Stage4Metric::BytesCopiedPerFrame:
        case Stage4Metric::PeakRssBytes:
        case Stage4Metric::PeakCommitBytes:
        case Stage4Metric::GpuTimeMeanMs:
        case Stage4Metric::GpuTimeP95Ms:
            return false;
    }
    return false;
}

const char* Stage4MetricUnit(Stage4Metric metric) noexcept {
    switch (metric) {
        case Stage4Metric::FrameTimeMeanMs:
        case Stage4Metric::FrameTimeP95Ms:
        case Stage4Metric::FrameTimeP99Ms:
        case Stage4Metric::GpuTimeMeanMs:
        case Stage4Metric::GpuTimeP95Ms:
            return "ms";
        case Stage4Metric::RenderedFps:
        case Stage4Metric::PresentedFps:
            return "fps";
        case Stage4Metric::BytesCopiedPerFrame:
        case Stage4Metric::PeakRssBytes:
        case Stage4Metric::PeakCommitBytes:
            return "bytes";
        case Stage4Metric::LadderRungs:
        case Stage4Metric::LadderScaledRungs:
            return "count";
    }
    return "count";
}

const char* Stage4BudgetTierName(Stage4BudgetTier tier) noexcept {
    switch (tier) {
        case Stage4BudgetTier::Fps30: return "30fps";
        case Stage4BudgetTier::Fps60: return "60fps";
    }
    return "unknown";
}

Status ParseStage4BudgetTier(const std::string& text, Stage4BudgetTier& out) {
    const std::string known = "30fps and 60fps";
    const std::string suffix = "fps";
    // Well formed means one or more digits followed by `fps`; anything else is a
    // malformed id rather than a tier this build does not know.
    bool well_formed = text.size() > suffix.size() &&
                       text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
    for (size_t index = 0; well_formed && index < text.size() - suffix.size(); ++index) {
        well_formed = std::isdigit(static_cast<unsigned char>(text[index])) != 0;
    }
    if (!well_formed) {
        return Status::Error(StatusCode::InvalidArgument,
                             "malformed budget tier id '" + text +
                                 "': expected a frame rate followed by 'fps', one of " + known);
    }
    if (text == Stage4BudgetTierName(Stage4BudgetTier::Fps30)) {
        out = Stage4BudgetTier::Fps30;
        return Status::Ok();
    }
    if (text == Stage4BudgetTierName(Stage4BudgetTier::Fps60)) {
        out = Stage4BudgetTier::Fps60;
        return Status::Ok();
    }
    return Status::Error(StatusCode::InvalidArgument,
                         "unknown budget tier id '" + text + "': known tiers are " + known);
}

Stage4MemoryBand Stage4MemoryBandForDevice(uint64_t dedicated_video_memory) noexcept {
    Stage4MemoryBand selection;
    if (dedicated_video_memory > 0) {
        selection.has_band = true;
        selection.band = gpu::ClassifyVramBand(dedicated_video_memory);
    }
    return selection;
}

Status ParseStage4MemoryBand(const std::string& text, Stage4MemoryBand& out) {
    const gpu::VramBand bands[] = {gpu::VramBand::kUnder4GiB, gpu::VramBand::k4To6GiB,
                                   gpu::VramBand::k6To10GiB, gpu::VramBand::k10To16GiB,
                                   gpu::VramBand::k16GiBPlus};
    for (const gpu::VramBand band : bands) {
        if (text == gpu::VramBandName(band)) {
            out.has_band = true;
            out.band = band;
            return Status::Ok();
        }
    }
    return Status::Error(
        StatusCode::InvalidArgument,
        "unknown memory band '" + text +
            "': known bands are under-4gib, 4to6gib, 6to10gib, 10to16gib and 16gib-plus");
}

Stage4MemoryBand Stage4MemoryBandForMeasurement(const TitleMeasurement& measurement,
                                                const Stage4MemoryBand& option) noexcept {
    uint64_t narrowest = 0;
    for (const AdapterMeasurement& adapter : measurement.adapters) {
        if (adapter.dedicated_video_memory == 0) {
            continue;
        }
        if (narrowest == 0 || adapter.dedicated_video_memory < narrowest) {
            narrowest = adapter.dedicated_video_memory;
        }
    }
    if (narrowest > 0) {
        return Stage4MemoryBandForDevice(narrowest);
    }
    return option;
}

Stage4TierBudget Stage4TierBudgetFor(Stage4BudgetTier tier) noexcept {
    return Stage4TierBudgetFor(tier, Stage4MemoryBand{});
}

Stage4TierBudget Stage4TierBudgetFor(Stage4BudgetTier tier, const Stage4MemoryBand& band) noexcept {
    Stage4TierBudget budget;
    budget.tier = tier;
    budget.id = Stage4BudgetTierName(tier);
    budget.target_fps = tier == Stage4BudgetTier::Fps30    ? 30.0
                        : tier == Stage4BudgetTier::Fps60  ? 60.0
                                                           : 0.0;
    const double frame_budget_ms = budget.target_fps > 0.0 ? 1000.0 / budget.target_fps : 0.0;
    budget.frame_time_mean_ms = frame_budget_ms;
    budget.frame_time_p95_ms = kP95BudgetFactor * frame_budget_ms;
    budget.frame_time_p99_ms = kP99BudgetFactor * frame_budget_ms;
    // Issue #952: GPU work alone must fit the frame, so its mean ceiling is the
    // frame budget and its p95 ceiling is 1.5x the budget like the frame time.
    budget.gpu_time_mean_ms = frame_budget_ms;
    budget.gpu_time_p95_ms = kP95BudgetFactor * frame_budget_ms;
    budget.ladder_rungs = kGenericTierLadderRungs;
    budget.ladder_scaled_rungs = kGenericTierLadderScaledRungs;
    if (band.has_band) {
        // Issue #755: the three cost ceilings of the band's memory policy: the
        // copy row takes the tracked GPU ceiling, the two process-memory rows
        // their own ceilings.
        const gpu::MemoryBudgetPolicy policy = gpu::MemoryBudgetPolicyForBand(band.band);
        budget.has_memory_band = true;
        budget.memory_band = band.band;
        budget.bytes_copied_per_frame = static_cast<double>(policy.limits.gpu_bytes);
        budget.peak_rss_bytes = static_cast<double>(policy.limits.rss_bytes);
        budget.peak_commit_bytes = static_cast<double>(policy.limits.commit_bytes);
    }
    return budget;
}

Stage4Targets Stage4BudgetTierTargets(const std::string& title_id, Stage4BudgetTier tier) {
    return Stage4BudgetTierTargets(title_id, tier, Stage4MemoryBand{});
}

Stage4Targets Stage4BudgetTierTargets(const std::string& title_id, Stage4BudgetTier tier,
                                      const Stage4MemoryBand& band) {
    const Stage4TierBudget budget = Stage4TierBudgetFor(tier, band);
    Stage4Targets targets;
    targets.title_id = title_id;
    targets.budget_tier = budget.id;
    targets.has_memory_band = budget.has_memory_band;
    targets.memory_band = budget.memory_band;
    targets.source =
        std::string("The generic ") + budget.id + " performance budget tier: a " +
        detail::FormatFixed(budget.frame_time_mean_ms) + " ms mean frame-time ceiling (the " +
        detail::FormatFixed(budget.target_fps, 1) + " fps frame budget), " +
        detail::FormatFixed(budget.frame_time_p95_ms) + " ms p95 and " +
        detail::FormatFixed(budget.frame_time_p99_ms) + " ms p99 ceilings (1.5x and 2x the budget), " +
        detail::FormatFixed(budget.gpu_time_mean_ms) + " ms GPU-time mean and " +
        detail::FormatFixed(budget.gpu_time_p95_ms) + " ms GPU-time p95 ceilings (the budget " +
        "and 1.5x the budget), rendered and presented fps floors at " +
        detail::FormatFixed(budget.target_fps, 1) +
        ", at least " + std::to_string(static_cast<uint32_t>(budget.ladder_rungs)) +
        " ladder rung with " +
        std::to_string(static_cast<uint32_t>(budget.ladder_scaled_rungs)) +
        " scaled rungs required. ";
    if (budget.has_memory_band) {
        targets.source += std::string("The memory and copy rows take the ") +
                          gpu::VramBandName(budget.memory_band) +
                          " VRAM band's memory policy ceilings: " +
                          std::to_string(static_cast<uint64_t>(budget.bytes_copied_per_frame)) +
                          " bytes copied per frame (the tracked GPU ceiling), " +
                          std::to_string(static_cast<uint64_t>(budget.peak_rss_bytes)) +
                          " bytes peak RSS and " +
                          std::to_string(static_cast<uint64_t>(budget.peak_commit_bytes)) +
                          " bytes peak commit.";
    } else {
        targets.source += "The memory and copy rows are measured and carry no tier threshold.";
    }
    targets.targets = {
        {Stage4Metric::FrameTimeMeanMs, budget.frame_time_mean_ms},
        {Stage4Metric::FrameTimeP95Ms, budget.frame_time_p95_ms},
        {Stage4Metric::FrameTimeP99Ms, budget.frame_time_p99_ms},
        {Stage4Metric::RenderedFps, budget.target_fps},
        {Stage4Metric::PresentedFps, budget.target_fps},
        {Stage4Metric::LadderRungs, budget.ladder_rungs},
        {Stage4Metric::LadderScaledRungs, budget.ladder_scaled_rungs},
        {Stage4Metric::GpuTimeMeanMs, budget.gpu_time_mean_ms},
        {Stage4Metric::GpuTimeP95Ms, budget.gpu_time_p95_ms},
    };
    if (budget.has_memory_band) {
        targets.targets.push_back(
            {Stage4Metric::BytesCopiedPerFrame, budget.bytes_copied_per_frame});
        targets.targets.push_back({Stage4Metric::PeakRssBytes, budget.peak_rss_bytes});
        targets.targets.push_back({Stage4Metric::PeakCommitBytes, budget.peak_commit_bytes});
    }
    return targets;
}

Stage4Targets DefaultStage4Targets(const std::string& title_id) {
    if (title_id == kSyntheticTitleId) {
        return SyntheticProfile();
    }
    Stage4Targets targets;
    targets.title_id = title_id;
    targets.source =
        "No profile is defined for this title, so no threshold is set: the report is collected "
        "under a Stage 4 metric set and is judged only by the measured-per-title gate.";
    return targets;
}

Stage4Verdict EvaluateStage4(const TitleMeasurement& measurement, const Stage4Targets& targets,
                             bool enforce_targets) {
    Stage4Verdict verdict;
    verdict.title_id = measurement.title_id;
    verdict.targets_enforced = enforce_targets;
    verdict.profile = targets.title_id;
    verdict.budget_tier = targets.budget_tier;
    verdict.memory_band =
        targets.has_memory_band ? gpu::VramBandName(targets.memory_band) : std::string();
    verdict.source = targets.source;

    for (const Stage4Metric metric : kAllMetrics) {
        Stage4MetricResult result;
        result.metric = metric;
        result.name = Stage4MetricName(metric);
        result.at_least = Stage4MetricAtLeast(metric);
        const Stage4Target* target = FindTarget(targets, metric);
        if (target != nullptr) {
            result.has_target = true;
            result.target = target->value;
        }

        if (measurement.adapters.empty()) {
            result.note = "the report covers no adapter, so nothing was measured";
        } else {
            // The worst adapter decides both questions: a metric one adapter
            // never measured has no reading, and a metric one adapter missed is
            // outside the target whatever the other adapters reported.
            bool first = true;
            for (const AdapterMeasurement& adapter : measurement.adapters) {
                const AdapterReading reading = ReadMetric(adapter, metric);
                if (!reading.measured) {
                    result.measured = false;
                    result.note = "adapter '" + adapter.description + "': " + reading.note;
                    break;
                }
                if (first) {
                    result.value = reading.value;
                    first = false;
                } else if (result.at_least ? reading.value < result.value
                                           : reading.value > result.value) {
                    result.value = reading.value;
                }
                result.measured = true;
            }
        }

        if (result.measured && result.has_target) {
            result.target_met = result.at_least ? result.value >= result.target
                                                : result.value <= result.target;
        }
        verdict.metrics.push_back(result);
    }

    // The two failure lists are taken from the finished rows, so a row's address
    // is stable while they are built.
    std::vector<const Stage4MetricResult*> unmeasured;
    std::vector<const Stage4MetricResult*> outside;
    for (const Stage4MetricResult& row : verdict.metrics) {
        if (!row.measured) {
            unmeasured.push_back(&row);
        } else if (row.has_target && !row.target_met) {
            outside.push_back(&row);
        }
    }

    verdict.measured_per_title = unmeasured.empty() && !measurement.adapters.empty();

    // Issue #582: evaluate every measured adapter against the generic
    // VRAM-band policy of its own dedicated VRAM and keep the worst reading.
    // Issue #755: an adapter that publishes no dedicated VRAM is judged at the
    // band a tier selected, when one was selected, rather than at the lowest
    // band.
    for (const AdapterMeasurement& adapter : measurement.adapters) {
        if (!adapter.memory.measured) {
            continue;
        }
        gpu::MemoryBudgetUsage usage;
        usage.rss_bytes = adapter.memory.rss_bytes;
        usage.peak_rss_bytes = adapter.memory.peak_rss_bytes;
        usage.commit_bytes = adapter.memory.commit_bytes;
        usage.peak_commit_bytes = adapter.memory.peak_commit_bytes;
        usage.tracked_gpu_bytes = adapter.memory.tracked_gpu_bytes;
        usage.peak_tracked_gpu_bytes = adapter.memory.peak_tracked_gpu_bytes;
        const gpu::MemoryBudgetPolicy policy =
            adapter.dedicated_video_memory == 0 && targets.has_memory_band
                ? gpu::MemoryBudgetPolicyForBand(targets.memory_band)
                : gpu::MemoryBudgetPolicyForDevice(adapter.dedicated_video_memory);
        const gpu::MemoryBudgetMeasurement measured = gpu::EvaluateMemoryBudget(usage, policy);
        if (!verdict.has_memory_budget ||
            static_cast<uint32_t>(measured.overall) >
                static_cast<uint32_t>(verdict.memory_budget.overall)) {
            const gpu::MemoryBudgetStatus rss =
                verdict.has_memory_budget ? std::max(verdict.memory_budget.rss, measured.rss)
                                          : measured.rss;
            const gpu::MemoryBudgetStatus commit =
                verdict.has_memory_budget ? std::max(verdict.memory_budget.commit, measured.commit)
                                          : measured.commit;
            const gpu::MemoryBudgetStatus gpu_status =
                verdict.has_memory_budget ? std::max(verdict.memory_budget.gpu, measured.gpu)
                                          : measured.gpu;
            verdict.memory_budget = measured;
            verdict.memory_budget.rss = rss;
            verdict.memory_budget.commit = commit;
            verdict.memory_budget.gpu = gpu_status;
            verdict.has_memory_budget = true;
        } else {
            verdict.memory_budget.rss = std::max(verdict.memory_budget.rss, measured.rss);
            verdict.memory_budget.commit =
                std::max(verdict.memory_budget.commit, measured.commit);
            verdict.memory_budget.gpu = std::max(verdict.memory_budget.gpu, measured.gpu);
            verdict.memory_budget.overall =
                std::max(verdict.memory_budget.overall, measured.overall);
        }
    }

    // Issue #755: the memory band status is a gate input. A band marked fail is
    // a run outside its memory budget whatever the metric rows say, so the
    // targets gate cannot be met.
    const bool memory_band_failed =
        verdict.has_memory_budget &&
        verdict.memory_budget.overall == gpu::MemoryBudgetStatus::kFail;
    verdict.targets_met = !targets.targets.empty() && outside.empty() &&
                          verdict.measured_per_title && !memory_band_failed;

    std::string summary;
    if (!verdict.measured_per_title) {
        summary = "measured per title: FAIL - ";
        if (measurement.adapters.empty()) {
            summary += "no adapter was measured";
        } else {
            summary += std::to_string(unmeasured.size()) + " of " + std::to_string(kMetricCount) +
                       " Stage 4 metrics have no reading (" + MetricList(unmeasured) + ")";
        }
    } else if (targets.targets.empty()) {
        summary = "measured per title: PASS - all " + std::to_string(kMetricCount) +
                  " Stage 4 metrics were measured; ";
        if (enforce_targets) {
            // Asking for thresholds on a title that has none is not a pass: a
            // run that cannot name its targets has not met them.
            summary +=
                "targets: FAIL - this title has no threshold profile, so --require-targets cannot "
                "be satisfied";
        } else {
            summary +=
                "no threshold is defined for this title, so the targets gate does not apply";
        }
    } else if (verdict.targets_met) {
        summary = "measured per title: PASS - all " + std::to_string(kMetricCount) +
                  " Stage 4 metrics were measured; targets: PASS - every metric is inside its "
                  "target";
    } else {
        summary = "measured per title: PASS; targets: FAIL - ";
        if (memory_band_failed) {
            summary += "memory band " +
                       std::string(gpu::VramBandName(verdict.memory_budget.band)) +
                       " status is fail (" + MemoryBandFailureDetail(verdict.memory_budget) + ")";
            if (!outside.empty()) {
                summary += "; " + std::to_string(outside.size()) +
                           " metric(s) outside target (" + MetricList(outside) + ")";
            }
        } else {
            summary += std::to_string(outside.size()) + " metric(s) outside target (" +
                       MetricList(outside) + ")";
        }
        if (!verdict.targets_enforced) {
            summary += ", not enforced on this run";
        }
    }
    if (!verdict.title_id.empty()) {
        summary += " (profile: " + verdict.profile;
        if (!verdict.budget_tier.empty()) {
            summary += ", budget tier: " + verdict.budget_tier;
        }
        if (!verdict.memory_band.empty()) {
            summary += ", memory band: " + verdict.memory_band;
        }
        summary += ")";
    }
    verdict.summary = summary;
    return verdict;
}

TitleMeasurement Stage4ReportFromFrameLog(const std::vector<blackwall::FrameLogSample>& samples,
                                          const std::string& title_id,
                                          const Stage4Targets& targets, bool enforce_targets) {
    // The one frame-period rule the frame log's own session summary uses, so
    // the report and the log cannot disagree about the same records.
    const FramePeriodStatistics period = SummarizeFramePeriods(samples);
    uint64_t span_us = 0;
    size_t presented_records = 0;
    std::vector<double> periods_ms;
    periods_ms.reserve(samples.size());
    for (const blackwall::FrameLogSample& sample : samples) {
        const uint64_t period_us = sample.cpu_us + sample.gpu_wait_us;
        span_us += period_us;
        periods_ms.push_back(static_cast<double>(period_us) / 1000.0);
        if (!sample.dropped) {
            ++presented_records;
        }
    }
    const double mean_ms = static_cast<double>(period.mean_us) / 1000.0;
    const double p99_ms = static_cast<double>(period.p99_us) / 1000.0;
    // The frame-time row carries the whole series, not only the summary's
    // percentiles: the smallest period, the nearest-rank median and the
    // population deviation about the reported mean are the same rules
    // ComputeFrameTimeReport applies to a harness row, so a frame-log report
    // leaves no frame-time field at zero for a log that has records.
    double min_ms = 0.0;
    double p50_ms = 0.0;
    double stddev_ms = 0.0;
    if (!periods_ms.empty()) {
        std::sort(periods_ms.begin(), periods_ms.end());
        min_ms = periods_ms.front();
        p50_ms = NearestRank(periods_ms, 0.50);
        stddev_ms = PopulationStddev(periods_ms, mean_ms);
    }
    const double span_seconds = static_cast<double>(span_us) / 1000000.0;
    const double rendered_fps =
        span_us > 0 && period.frames > 0
            ? static_cast<double>(period.frames) / span_seconds
            : 0.0;
    const double presented_fps =
        span_us > 0 && presented_records > 0
            ? static_cast<double>(presented_records) / span_seconds
            : 0.0;
    const double one_percent_low_fps = p99_ms > 0.0 ? 1000.0 / p99_ms : 0.0;

    AdapterMeasurement adapter{};
    adapter.description = "frame log";
    // Nothing was staged and no heap was opened: the row describes a log.
    adapter.needs_staging_copy = false;
    adapter.source = kReportSourceFrameLog;
    adapter.frame_time.frames = period.frames;
    adapter.frame_time.total_ms = static_cast<double>(span_us) / 1000.0;
    adapter.frame_time.mean_ms = mean_ms;
    adapter.frame_time.min_ms = min_ms;
    // The largest period the summary measured, which is the last of the sorted
    // series the minimum came from.
    adapter.frame_time.max_ms = static_cast<double>(period.max_us) / 1000.0;
    adapter.frame_time.p50_ms = p50_ms;
    adapter.frame_time.p95_ms = static_cast<double>(period.p95_us) / 1000.0;
    adapter.frame_time.p99_ms = p99_ms;
    adapter.frame_time.stddev_ms = stddev_ms;
    adapter.frame_time.fps = rendered_fps;
    // The two throughput counters share the period statistics: the log has one
    // frame period per record, and what separates the counters is whether the
    // present was refused (the record's `dropped` flag).
    adapter.rendered.frames = period.frames;
    adapter.rendered.fps = rendered_fps;
    adapter.rendered.frame_ms_mean = mean_ms;
    adapter.rendered.frame_ms_p99 = p99_ms;
    adapter.rendered.one_percent_low_fps = one_percent_low_fps;
    adapter.rendered.dropped_presents = period.frames - presented_records;
    adapter.presented.frames = presented_records;
    adapter.presented.fps = presented_fps;
    adapter.presented.frame_ms_mean = mean_ms;
    adapter.presented.frame_ms_p99 = p99_ms;
    adapter.presented.one_percent_low_fps = one_percent_low_fps;

    TitleMeasurement measurement{};
    measurement.title_id = title_id.empty() ? kFrameLogReportTitleId : title_id;
    measurement.host = "frame log (offline)";
    measurement.arms = {"frame-log"};
    measurement.adapters.push_back(adapter);
    measurement.notes.push_back(
        "This report was derived from a frame log offline: the frame times are the frame periods "
        "(cpu_us + gpu_wait_us) of its records, the two rates are the record count and the "
        "non-dropped record count over the total period span, and no workload ran and no adapter "
        "was opened.");
    measurement.notes.push_back(
        "A frame log carries no copy traffic, no process memory and no resolution ladder, so "
        "those Stage 4 metrics are reported unmeasured and fail the measured-per-title gate.");
    // Issue #757 / issue #952: the optional GPU execution time is reported on
    // its own field when the records carry gpu_us and fills the two GPU time
    // metric rows, separately from the frame period.
    if (period.gpu_frames > 0) {
        measurement.gpu_time.measured = true;
        measurement.gpu_time.frames = period.gpu_frames;
        measurement.gpu_time.mean_ms = static_cast<double>(period.gpu_mean_us) / 1000.0;
        measurement.gpu_time.p95_ms = static_cast<double>(period.gpu_p95_us) / 1000.0;
        measurement.gpu_time.max_ms = static_cast<double>(period.gpu_max_us) / 1000.0;
        // Issue #952: the adapter row carries the same reading so the two GPU
        // time metric rows are filled from the log's gpu_us records.
        measurement.adapters.front().gpu_time = measurement.gpu_time;
    }
    measurement.stage4 = EvaluateStage4(measurement, targets, enforce_targets);
    return measurement;
}

bool Stage4Passed(const Stage4Verdict& verdict) noexcept {
    if (verdict.Empty()) {
        return false;
    }
    if (!verdict.measured_per_title) {
        return false;
    }
    return !verdict.targets_enforced || verdict.targets_met;
}

std::string Stage4FailureText(const Stage4Verdict& verdict) {
    std::string text = "stage4: ";
    text += Stage4Passed(verdict) ? "PASS" : "FAIL";
    text += " - " + verdict.summary + "\n";
    if (verdict.has_memory_budget &&
        verdict.memory_budget.overall == gpu::MemoryBudgetStatus::kFail) {
        text += "  memory_budget: band " +
                std::string(gpu::VramBandName(verdict.memory_budget.band)) + " status fail (" +
                MemoryBandFailureDetail(verdict.memory_budget) + ")\n";
    }
    for (const Stage4MetricResult& row : verdict.metrics) {
        if (row.measured && (!row.has_target || row.target_met)) {
            continue;
        }
        text += "  " + row.name + ": ";
        if (!row.note.empty()) {
            text += row.note;
        } else {
            text += detail::FormatFixed(row.value) + " against a target of " +
                    detail::FormatFixed(row.target) + " " + Stage4MetricUnit(row.metric);
        }
        text += "\n";
    }
    return text;
}

}  // namespace blackwall::bench
