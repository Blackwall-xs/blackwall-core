// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M1: the readable per-title report. It carries the same numbers as
// `WriteTitleJson` and adds nothing of its own, so a terminal reading and a
// stored measurement cannot disagree.

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/bench/benchmark.h"
#include "report_internal.h"

namespace blackwall::bench {
namespace {

constexpr size_t kColumnGap = 2;
constexpr double kBytesPerMebibyte = 1024.0 * 1024.0;

bool RightAligned(const std::vector<bool>& right_aligned, size_t column) {
    return column < right_aligned.size() && right_aligned[column];
}

std::string Pad(const std::string& cell, size_t width, bool to_right) {
    if (cell.size() >= width) {
        return cell;
    }
    const std::string padding(width - cell.size(), ' ');
    return to_right ? padding + cell : cell + padding;
}

// Rows of cells rendered as aligned columns: the header is the first row and
// gets a dashed rule under it.
class Table {
public:
    explicit Table(std::vector<bool> right_aligned = {}) : right_aligned_(std::move(right_aligned)) {}

    void AddRow(std::vector<std::string> cells) { rows_.push_back(std::move(cells)); }

    std::string Render() const {
        if (rows_.empty()) {
            return {};
        }
        size_t columns = 0;
        for (const std::vector<std::string>& row : rows_) {
            columns = std::max(columns, row.size());
        }
        std::vector<size_t> widths(columns, 0);
        for (const std::vector<std::string>& row : rows_) {
            for (size_t column = 0; column < row.size(); ++column) {
                widths[column] = std::max(widths[column], row[column].size());
            }
        }

        std::string out;
        for (size_t index = 0; index < rows_.size(); ++index) {
            out += RenderRow(rows_[index], widths, index == 0);
            out += '\n';
            if (index == 0) {
                out += std::string(LineWidth(widths), '-');
                out += '\n';
            }
        }
        return out;
    }

private:
    static size_t LineWidth(const std::vector<size_t>& widths) {
        size_t total = 0;
        for (const size_t width : widths) {
            total += width + kColumnGap;
        }
        return total >= kColumnGap ? total - kColumnGap : 0;
    }

    std::string RenderRow(const std::vector<std::string>& row, const std::vector<size_t>& widths,
                          bool header) const {
        std::string line;
        for (size_t column = 0; column < widths.size(); ++column) {
            const std::string cell = column < row.size() ? row[column] : std::string();
            line += Pad(cell, widths[column], !header && RightAligned(right_aligned_, column));
            if (column + 1 < widths.size()) {
                line.append(kColumnGap, ' ');
            }
        }
        return line;
    }

    std::vector<bool> right_aligned_;
    std::vector<std::vector<std::string>> rows_;
};

std::string Mebibytes(uint64_t bytes) {
    return detail::FormatFixed(static_cast<double>(bytes) / kBytesPerMebibyte, 0);
}

std::string Section(const char* title, const std::string& body) {
    if (body.empty()) {
        return {};
    }
    return std::string(title) + "\n" + body + "\n";
}

std::string RenderAdapters(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, false, false, false, true, true, false});
    table.AddRow({"adapter", "class", "heap_plan", "staging", "dedicated_mib", "shared_mib",
                  "source"});
    for (const AdapterMeasurement& adapter : adapters) {
        table.AddRow({adapter.description, XMemAdapterClassName(adapter.adapter_class),
                      adapter.heap_plan, adapter.needs_staging_copy ? "yes" : "no",
                      Mebibytes(adapter.dedicated_video_memory),
                      Mebibytes(adapter.shared_system_memory), adapter.source});
    }
    return table.Render();
}

// Issue #1158: the additive host runtime identity the adapter row carries.
std::string RenderHostRuntimeIdentity(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, false, false, false});
    table.AddRow({"adapter", "driver_version", "d3d12_core_version", "agility_sdk_version"});
    for (const AdapterMeasurement& adapter : adapters) {
        table.AddRow({adapter.description, adapter.driver_version, adapter.d3d12_core_version,
                      adapter.agility_sdk_version});
    }
    return table.Render();
}

std::string RenderFrameTime(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, true, true, true, true, true, true, true, true});
    table.AddRow({"adapter", "frames", "mean_ms", "min_ms", "max_ms", "p50_ms", "p95_ms", "p99_ms", "fps"});
    for (const AdapterMeasurement& adapter : adapters) {
        const FrameTimeReport& report = adapter.frame_time;
        table.AddRow({adapter.description, std::to_string(report.frames),
                      detail::FormatFixed(report.mean_ms), detail::FormatFixed(report.min_ms),
                      detail::FormatFixed(report.max_ms), detail::FormatFixed(report.p50_ms),
                      detail::FormatFixed(report.p95_ms), detail::FormatFixed(report.p99_ms),
                      detail::FormatFixed(report.fps, 1)});
    }
    return table.Render();
}

// Issue #757: the optional frame-log GPU execution time, shown only when the
// log's records carried gpu_us.
std::string RenderGpuTime(const Stage4GpuTime& gpu) {
    if (!gpu.measured) {
        return {};
    }
    Table table({false, true, true, true, true});
    table.AddRow({"source", "frames", "mean_ms", "p95_ms", "max_ms"});
    table.AddRow({"frame_log", std::to_string(gpu.frames), detail::FormatFixed(gpu.mean_ms),
                  detail::FormatFixed(gpu.p95_ms), detail::FormatFixed(gpu.max_ms)});
    return table.Render();
}

std::string RenderPageOps(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, true, true, true, true});
    table.AddRow({"adapter", "page_ops", "total_ms", "average_us", "max_us"});
    for (const AdapterMeasurement& adapter : adapters) {
        const PageOpCostReport& report = adapter.page_ops;
        table.AddRow({adapter.description, std::to_string(report.page_ops),
                      detail::FormatFixed(report.total_ms), detail::FormatFixed(report.average_us),
                      detail::FormatFixed(report.max_us)});
    }
    return table.Render();
}

std::string RenderPageOpsByKind(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, false, true, true, true, true});
    table.AddRow({"adapter", "op", "count", "total_ms", "average_us", "max_us"});
    bool any = false;
    for (const AdapterMeasurement& adapter : adapters) {
        for (const PageOpCostRow& row : adapter.page_ops.rows) {
            table.AddRow({adapter.description, row.op, std::to_string(row.count),
                          detail::FormatFixed(row.total_ms), detail::FormatFixed(row.average_us),
                          detail::FormatFixed(row.max_us)});
            any = true;
        }
    }
    return any ? table.Render() : std::string();
}

std::string RenderCopies(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, true, true, true, true, true, true});
    table.AddRow({"adapter", "frames", "total_bytes", "mean_bytes", "p95_bytes", "peak_bytes", "mib_per_frame"});
    for (const AdapterMeasurement& adapter : adapters) {
        const CopyTrafficReport& report = adapter.copies;
        table.AddRow({adapter.description, std::to_string(report.frames),
                      std::to_string(report.bytes_total), std::to_string(report.bytes_per_frame_mean),
                      std::to_string(report.bytes_per_frame_p95),
                      std::to_string(report.bytes_per_frame_peak),
                      detail::FormatFixed(report.mebibytes_per_frame)});
    }
    return table.Render();
}

std::string RenderFramerate(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, true, true, true, true, true, true, true, true, true, true});
    table.AddRow({"adapter", "rendered_fps", "rendered_mean_ms", "rendered_p99_ms",
                  "rendered_1pct_low", "presented_fps", "presented_mean_ms", "presented_p99_ms",
                  "presented_1pct_low", "dropped", "paced"});
    for (const AdapterMeasurement& adapter : adapters) {
        const FramerateReport& rendered = adapter.rendered;
        const FramerateReport& presented = adapter.presented;
        table.AddRow({adapter.description, detail::FormatFixed(rendered.fps, 1),
                      detail::FormatFixed(rendered.frame_ms_mean),
                      detail::FormatFixed(rendered.frame_ms_p99),
                      detail::FormatFixed(rendered.one_percent_low_fps, 1),
                      detail::FormatFixed(presented.fps, 1),
                      detail::FormatFixed(presented.frame_ms_mean),
                      detail::FormatFixed(presented.frame_ms_p99),
                      detail::FormatFixed(presented.one_percent_low_fps, 1),
                      std::to_string(rendered.dropped_presents),
                      std::to_string(rendered.paced_presents)});
    }
    return table.Render();
}

std::string RenderMemory(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, true, true, true, true, true, true, true, true, false, false, false});
    table.AddRow({"adapter", "rss_mib", "peak_rss_mib", "commit_mib", "peak_commit_mib",
                  "tracked_gpu_mib", "peak_gpu_mib", "commit_minus_rss_mib", "page_faults",
                  "band", "budget_status", "measured"});
    for (const AdapterMeasurement& adapter : adapters) {
        const ProcessMemoryReport& memory = adapter.memory;
        const uint64_t backing = memory.peak_commit_bytes > memory.peak_rss_bytes
                                     ? memory.peak_commit_bytes - memory.peak_rss_bytes
                                     : 0;
        const gpu::MemoryBudgetPolicy policy =
            gpu::MemoryBudgetPolicyForDevice(adapter.dedicated_video_memory);
        gpu::MemoryBudgetUsage usage;
        usage.rss_bytes = memory.rss_bytes;
        usage.peak_rss_bytes = memory.peak_rss_bytes;
        usage.commit_bytes = memory.commit_bytes;
        usage.peak_commit_bytes = memory.peak_commit_bytes;
        usage.tracked_gpu_bytes = memory.tracked_gpu_bytes;
        usage.peak_tracked_gpu_bytes = memory.peak_tracked_gpu_bytes;
        const gpu::MemoryBudgetMeasurement measured = gpu::EvaluateMemoryBudget(usage, policy);
        table.AddRow({adapter.description, Mebibytes(memory.rss_bytes),
                      Mebibytes(memory.peak_rss_bytes), Mebibytes(memory.commit_bytes),
                      Mebibytes(memory.peak_commit_bytes), Mebibytes(memory.tracked_gpu_bytes),
                      Mebibytes(memory.peak_tracked_gpu_bytes), Mebibytes(backing),
                      std::to_string(memory.page_faults), gpu::VramBandName(policy.band),
                      memory.measured ? gpu::MemoryBudgetStatusName(measured.overall) : "unknown",
                      memory.measured ? "yes" : "no"});
    }
    return table.Render();
}

// Issue #841: the adapter-row cache counters, including the additive shader
// and PSO warm-cache sub-objects.
std::string RenderCache(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, false, true, true, true, true, true, true, true, true, true});
    table.AddRow({"adapter", "cache_mode", "hits", "misses", "entries",
                  "shader_hits", "shader_misses", "shader_entries",
                  "pso_hits", "pso_misses", "pso_entries"});
    for (const AdapterMeasurement& adapter : adapters) {
        table.AddRow({adapter.description, adapter.cache_mode,
                      std::to_string(adapter.cache.hits),
                      std::to_string(adapter.cache.misses),
                      std::to_string(adapter.cache.entries),
                      std::to_string(adapter.cache.shader_cache.hits),
                      std::to_string(adapter.cache.shader_cache.misses),
                      std::to_string(adapter.cache.shader_cache.entries),
                      std::to_string(adapter.cache.pso_cache.hits),
                      std::to_string(adapter.cache.pso_cache.misses),
                      std::to_string(adapter.cache.pso_cache.entries)});
    }
    return table.Render();
}

std::string RenderLadder(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, false, false, true, true, true, true, true, true, true, false, true, true});
    table.AddRow({"adapter", "internal", "output", "pages", "rendered_fps", "presented_fps",
                  "mean_ms", "p99_ms", "peak_rss_mib", "peak_commit_mib", "cache_mode", "hits",
                  "misses"});
    bool any = false;
    for (const AdapterMeasurement& adapter : adapters) {
        for (const ResolutionRungMeasurement& rung : adapter.rungs) {
            const std::string internal = std::to_string(rung.internal.width) + "x" +
                                         std::to_string(rung.internal.height);
            const std::string output = std::to_string(rung.output.width) + "x" +
                                       std::to_string(rung.output.height);
            table.AddRow({adapter.description, internal, output,
                          std::to_string(rung.pages_per_frame),
                          detail::FormatFixed(rung.rendered.fps, 1),
                          detail::FormatFixed(rung.presented.fps, 1),
                          detail::FormatFixed(rung.frame_time.mean_ms),
                          detail::FormatFixed(rung.frame_time.p99_ms),
                          Mebibytes(rung.memory.peak_rss_bytes),
                          Mebibytes(rung.memory.peak_commit_bytes), rung.cache_mode,
                          std::to_string(rung.cache.hits), std::to_string(rung.cache.misses)});
            any = true;
        }
    }
    return any ? table.Render() : std::string();
}

// What the GPU executed for each rung: the path, the bytes the readback carried
// and the fence value it retired at, so a rung whose internal target was never
// created is visible as one with no GPU frames.
std::string RenderLadderGpu(const std::vector<AdapterMeasurement>& adapters) {
    Table table({false, false, true, true, true, true, true, true, false, false});
    table.AddRow({"internal", "gpu_path", "gpu_frames", "draws", "px_rendered", "px_upscaled",
                  "fence", "checksum", "present", "adapter"});
    bool any = false;
    for (const AdapterMeasurement& adapter : adapters) {
        for (const ResolutionRungMeasurement& rung : adapter.rungs) {
            const std::string internal = std::to_string(rung.internal.width) + "x" +
                                         std::to_string(rung.internal.height);
            const std::string fence = std::to_string(rung.gpu.fence_high_water);
            const std::string checksum = std::to_string(rung.gpu.checksum);
            table.AddRow({internal,
                          rung.gpu.executed ? rung.gpu.path : std::string("not-executed"),
                          std::to_string(rung.gpu.frames), std::to_string(rung.gpu.draws),
                          std::to_string(rung.gpu.pixels_rendered),
                          std::to_string(rung.gpu.pixels_upscaled), fence, checksum,
                          rung.gpu.present_path, rung.gpu.warp ? "warp" : "hardware"});
            any = true;
        }
    }
    return any ? table.Render() : std::string();
}

std::string RenderArms(const std::vector<ArmMeasurement>& arms) {
    std::string body;
    for (size_t index = 0; index < arms.size(); ++index) {
        const ArmMeasurement& arm = arms[index];
        if (index > 0) {
            body += "\n";
        }
        body += "arm: " + arm.name + "\n";
        body += "duration_s: " + detail::FormatFixed(arm.duration_seconds) + "\n";
        if (!arm.hypothesis.empty()) {
            body += "hypothesis: " + arm.hypothesis + "\n";
        }
        Table table({false, false, false, true, true, true, true, true, true, true, true, true,
                     true, false, true, true});
        table.AddRow({"rung", "range_class", "shape", "range_mib", "seconds", "draws",
                      "mean_ms", "p99_ms", "rendered_fps", "presented_fps", "copies_mib",
                      "page_faults", "peak_commit_mib", "gpu_path", "checksum", "dirty_pages"});
        for (const ArmRungMeasurement& rung : arm.rungs) {
            const std::string range_mib = detail::FormatFixed(
                static_cast<double>(rung.range_bytes) / kBytesPerMebibyte, 0);
            const std::string copies_mib =
                detail::FormatFixed(static_cast<double>(rung.copies.bytes_per_frame_mean) /
                                        kBytesPerMebibyte,
                                    0);
            table.AddRow({rung.rung, rung.range_class, rung.shape, range_mib,
                          detail::FormatFixed(rung.duration_seconds, 2),
                          std::to_string(rung.draw_count),
                          detail::FormatFixed(rung.frame_time.mean_ms),
                          detail::FormatFixed(rung.frame_time.p99_ms),
                          detail::FormatFixed(rung.rendered.fps, 1),
                          detail::FormatFixed(rung.presented.fps, 1), copies_mib,
                          std::to_string(rung.memory.page_faults),
                          Mebibytes(rung.memory.peak_commit_bytes),
                          rung.gpu.executed ? rung.gpu.path : std::string("not-executed"),
                          std::to_string(rung.gpu.checksum),
                          std::to_string(rung.gpu.dirty_pages)});
        }
        body += table.Render();
        if (!arm.note.empty()) {
            body += "note: " + arm.note + "\n";
        }
    }
    return body;
}

std::string RenderComparison(const AdapterComparison& comparison) {
    std::string body;
    // Each line only when it has a value: an empty "integrated:" reads as an
    // adapter with no name rather than as one that was not measured.
    if (!comparison.integrated.empty()) {
        body += "integrated: " + comparison.integrated + "\n";
    }
    if (!comparison.discrete.empty()) {
        body += "discrete:   " + comparison.discrete + "\n";
    }
    Table table({false, true, true, true, true});
    table.AddRow({"metric", "integrated", "discrete", "delta", "ratio"});
    for (const AdapterComparisonValue& value : comparison.values) {
        table.AddRow({value.metric, detail::FormatFixed(value.integrated),
                      detail::FormatFixed(value.discrete), detail::FormatFixed(value.delta),
                      detail::FormatFixed(value.ratio)});
    }
    if (!comparison.values.empty()) {
        body += table.Render();
    }
    if (!comparison.note.empty()) {
        body += "note: " + comparison.note + "\n";
    }
    return body;
}

// A Stage 4 value or threshold in its own unit, so a row never shows a number
// whose unit the reader has to guess from the metric name.
std::string Stage4Amount(Stage4Metric metric, double value) {
    switch (metric) {
        case Stage4Metric::BytesCopiedPerFrame:
        case Stage4Metric::PeakRssBytes:
        case Stage4Metric::PeakCommitBytes:
            return Mebibytes(static_cast<uint64_t>(value)) + " MiB";
        case Stage4Metric::RenderedFps:
        case Stage4Metric::PresentedFps:
            return detail::FormatFixed(value, 1) + " fps";
        case Stage4Metric::FrameTimeMeanMs:
        case Stage4Metric::FrameTimeP95Ms:
        case Stage4Metric::FrameTimeP99Ms:
        case Stage4Metric::GpuTimeMeanMs:
        case Stage4Metric::GpuTimeP95Ms:
            return detail::FormatFixed(value) + " ms";
        case Stage4Metric::LadderRungs:
        case Stage4Metric::LadderScaledRungs:
            return std::to_string(static_cast<uint64_t>(value));
    }
    return detail::FormatFixed(value);
}

// The Stage 4 verdict: every metric, whether it has a reading, and where it
// stands against the title's target. A metric with no reading shows a dash and
// no value, because a zero would read as a measurement of zero.
std::string RenderStage4(const Stage4Verdict& verdict) {
    if (verdict.Empty()) {
        return {};
    }
    std::string body = "profile: " + verdict.profile + "\n";
    if (!verdict.budget_tier.empty()) {
        body += "budget_tier: " + verdict.budget_tier + "\n";
    }
    if (!verdict.memory_band.empty()) {
        body += "memory_band: " + verdict.memory_band + "\n";
    }
    if (!verdict.source.empty()) {
        body += "source: " + verdict.source + "\n";
    }
    Table table({false, false, true, true, false});
    table.AddRow({"metric", "measured", "value", "target", "status"});
    for (const Stage4MetricResult& row : verdict.metrics) {
        const char* status = !row.measured    ? "not measured"
                             : !row.has_target ? "no target"
                             : row.target_met  ? "met"
                                               : "missed";
        table.AddRow({row.name, row.measured ? "yes" : "no",
                      row.measured ? Stage4Amount(row.metric, row.value) : std::string("-"),
                      row.has_target ? Stage4Amount(row.metric, row.target) : std::string("-"),
                      status});
    }
    body += table.Render();
    if (verdict.has_memory_budget) {
        body += "memory_budget: band=" +
                std::string(gpu::VramBandName(verdict.memory_budget.band)) +
                " status=" + gpu::MemoryBudgetStatusName(verdict.memory_budget.overall) +
                " rss=" + gpu::MemoryBudgetStatusName(verdict.memory_budget.rss) +
                " commit=" + gpu::MemoryBudgetStatusName(verdict.memory_budget.commit) +
                " gpu=" + gpu::MemoryBudgetStatusName(verdict.memory_budget.gpu) + "\n";
    }
    for (const Stage4MetricResult& row : verdict.metrics) {
        if (!row.note.empty()) {
            body += "- " + row.name + ": " + row.note + "\n";
        }
    }
    body += std::string("verdict: ") + (Stage4Passed(verdict) ? "PASS" : "FAIL") + " - " +
            verdict.summary + "\n";
    return body;
}

std::string RenderNotes(const std::vector<std::string>& notes) {
    std::string body;
    for (const std::string& note : notes) {
        body += "- " + note + "\n";
    }
    return body;
}

}  // namespace

Status WriteTitleText(const TitleMeasurement& measurement, std::string& out) {
    out.clear();
    const Status valid = detail::ValidateForReport(measurement);
    if (!valid.ok()) {
        return valid;
    }

    const AdapterComparison comparison = measurement.Compare();
    std::string report = "blackwall bench: " + measurement.title_id + "\n";
    if (!measurement.build.empty()) {
        report += "build: " + measurement.build + "\n";
    }
    if (!measurement.host.empty()) {
        report += "host: " + measurement.host + "\n";
    }
    if (measurement.build_identity.present) {
        report += "build_identity: commit=" + measurement.build_identity.commit +
                  " dirty=" + (measurement.build_identity.dirty ? "yes" : "no") +
                  " build_type=" + measurement.build_identity.build_type +
                  " compiler=" + measurement.build_identity.compiler +
                  " date=" + measurement.build_identity.date + "\n";
    }
    if (!measurement.arms.empty()) {
        report += "arms:";
        for (const std::string& arm : measurement.arms) {
            report += " " + arm;
        }
        report += "\n";
    }
    report += "\n";
    report += Section("adapters", RenderAdapters(measurement.adapters));
    report += Section("host runtime identity", RenderHostRuntimeIdentity(measurement.adapters));
    report += Section("frame time (ms)", RenderFrameTime(measurement.adapters));
    report += Section("frame-log gpu time (ms)", RenderGpuTime(measurement.gpu_time));
    report += Section("rendered vs presented fps", RenderFramerate(measurement.adapters));
    report += Section("process memory", RenderMemory(measurement.adapters));
    report += Section("page ops (us)", RenderPageOps(measurement.adapters));
    report += Section("page ops by kind (us)", RenderPageOpsByKind(measurement.adapters));
    report += Section("bytes copied per frame", RenderCopies(measurement.adapters));
    report += Section("warm cache counters", RenderCache(measurement.adapters));
    report += Section("resolution ladder (internal -> output)", RenderLadder(measurement.adapters));
    report += Section("resolution ladder D3D12 work", RenderLadderGpu(measurement.adapters));
    report += Section("ADR 0004 arms", RenderArms(measurement.arm_results));
    report += Section("integrated vs discrete", RenderComparison(comparison));
    report += Section("stage 4 measurement targets", RenderStage4(measurement.stage4));
    report += Section("notes", RenderNotes(measurement.notes));

    out = std::move(report);
    return Status::Ok();
}

}  // namespace blackwall::bench
