// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M1: the machine-readable per-title report, the schema
// `blackwall.bench.title/1` of docs/BENCHMARKS.md.

#include <string>
#include <utility>
#include <vector>

#include "blackwall/bench/benchmark.h"
#include "report_internal.h"

namespace blackwall::bench {
namespace {

constexpr const char* kSchema = "blackwall.bench.title/1";

std::string JsonEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 2);
    for (const char ch : text) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: {
                const auto byte = static_cast<unsigned char>(ch);
                if (byte < 0x20) {
                    char escape[8] = {};
                    std::snprintf(escape, sizeof(escape), "\\u%04x", static_cast<unsigned>(byte));
                    out += escape;
                } else {
                    out += ch;
                }
            }
        }
    }
    return out;
}

// A JSON document writer, small enough to read in one screen: it indents by
// two spaces, puts one member or item per line, and keeps the comma rules in
// `BeginItem` alone.
class JsonWriter {
public:
    void OpenObject() { OpenContainer('{'); }
    void OpenArray() { OpenContainer('['); }
    void CloseObject() { CloseContainer('}'); }
    void CloseArray() { CloseContainer(']'); }

    void Name(const char* name) {
        BeginItem();
        out_ += '"';
        out_ += JsonEscape(name != nullptr ? name : "");
        out_ += "\": ";
        pending_name_ = true;
    }

    void String(const std::string& text) { WriteValue('"' + JsonEscape(text) + '"'); }
    void Count(uint64_t value) { WriteValue(std::to_string(value)); }
    void Number(double value) { WriteValue(detail::FormatFixed(value)); }
    void Bool(bool value) { WriteValue(value ? "true" : "false"); }

    void Field(const char* name, const char* text) {
        Name(name);
        String(text != nullptr ? std::string(text) : std::string());
    }
    void Field(const char* name, const std::string& text) { Name(name); String(text); }
    void Field(const char* name, uint64_t value) { Name(name); Count(value); }
    void Field(const char* name, double value) { Name(name); Number(value); }
    void Field(const char* name, bool value) { Name(name); Bool(value); }

    std::string Take() { return std::move(out_); }

private:
    void BeginItem() {
        if (need_comma_) {
            out_ += ',';
        }
        if (depth_ > 0) {
            out_ += '\n';
            out_.append(static_cast<size_t>(depth_) * 2, ' ');
        }
        need_comma_ = false;
    }

    void WriteValue(const std::string& json) {
        if (pending_name_) {
            pending_name_ = false;
        } else {
            BeginItem();
        }
        out_ += json;
        need_comma_ = true;
        if (!had_items_.empty()) {
            had_items_.back() = true;
        }
    }

    void OpenContainer(char open) {
        if (pending_name_) {
            pending_name_ = false;
        } else {
            BeginItem();
        }
        out_ += open;
        ++depth_;
        had_items_.push_back(false);
        need_comma_ = false;
    }

    void CloseContainer(char close) {
        const bool had_items = !had_items_.empty() && had_items_.back();
        if (!had_items_.empty()) {
            had_items_.pop_back();
        }
        --depth_;
        if (had_items) {
            out_ += '\n';
            out_.append(static_cast<size_t>(depth_) * 2, ' ');
        }
        out_ += close;
        need_comma_ = true;
        if (!had_items_.empty()) {
            had_items_.back() = true;
        }
    }

    std::string out_;
    std::vector<bool> had_items_;
    int depth_ = 0;
    bool need_comma_ = false;
    bool pending_name_ = false;
};

void WriteFrameTime(JsonWriter& writer, const FrameTimeReport& report) {
    writer.Name("frame_time");
    writer.OpenObject();
    writer.Field("frames", report.frames);
    writer.Field("mean_ms", report.mean_ms);
    writer.Field("min_ms", report.min_ms);
    writer.Field("max_ms", report.max_ms);
    writer.Field("p50_ms", report.p50_ms);
    writer.Field("p95_ms", report.p95_ms);
    writer.Field("p99_ms", report.p99_ms);
    writer.Field("stddev_ms", report.stddev_ms);
    writer.Field("fps", report.fps);
    writer.CloseObject();
}

void WritePageOps(JsonWriter& writer, const PageOpCostReport& report) {
    writer.Name("page_ops");
    writer.OpenObject();
    writer.Field("page_ops", report.page_ops);
    writer.Field("total_ms", report.total_ms);
    writer.Field("average_us", report.average_us);
    writer.Field("max_us", report.max_us);
    writer.Name("rows");
    writer.OpenArray();
    for (const PageOpCostRow& row : report.rows) {
        writer.OpenObject();
        writer.Field("op", row.op);
        writer.Field("count", row.count);
        writer.Field("total_ms", row.total_ms);
        writer.Field("average_us", row.average_us);
        writer.Field("max_us", row.max_us);
        writer.CloseObject();
    }
    writer.CloseArray();
    writer.CloseObject();
}

void WriteCopies(JsonWriter& writer, const CopyTrafficReport& report) {
    writer.Name("copies");
    writer.OpenObject();
    writer.Field("frames", report.frames);
    writer.Field("bytes_total", report.bytes_total);
    writer.Field("bytes_per_frame_mean", report.bytes_per_frame_mean);
    writer.Field("bytes_per_frame_p95", report.bytes_per_frame_p95);
    writer.Field("bytes_per_frame_peak", report.bytes_per_frame_peak);
    writer.Field("mebibytes_per_frame", report.mebibytes_per_frame);
    writer.CloseObject();
}

void WriteResolution(JsonWriter& writer, const char* name, const Resolution& resolution) {
    writer.Name(name);
    writer.OpenObject();
    writer.Field("width", static_cast<uint64_t>(resolution.width));
    writer.Field("height", static_cast<uint64_t>(resolution.height));
    writer.CloseObject();
}

// The rendered and presented counters are written under flat keys with a
// prefix, because a reader comparing two reports looks up `rendered_fps` and
// `presented_fps` as two quantities and never as one object read twice.
void WriteFramerate(JsonWriter& writer, const char* prefix, const FramerateReport& report) {
    const std::string head = std::string(prefix) + "_";
    writer.Field((head + "frames").c_str(), report.frames);
    writer.Field((head + "fps").c_str(), report.fps);
    writer.Field((head + "frame_ms_mean").c_str(), report.frame_ms_mean);
    writer.Field((head + "frame_ms_p99").c_str(), report.frame_ms_p99);
    writer.Field((head + "one_percent_low_fps").c_str(), report.one_percent_low_fps);
    writer.Field((head + "dropped_presents").c_str(), report.dropped_presents);
    writer.Field((head + "coalesced_presents").c_str(), report.coalesced_presents);
    writer.Field((head + "paced_presents").c_str(), report.paced_presents);
}

void WriteProcessMemory(JsonWriter& writer, const ProcessMemoryReport& report,
                        uint64_t dedicated_video_memory) {
    writer.Name("memory");
    writer.OpenObject();
    writer.Field("measured", report.measured);
    writer.Field("samples", report.samples);
    writer.Field("rss_bytes", report.rss_bytes);
    writer.Field("peak_rss_bytes", report.peak_rss_bytes);
    writer.Field("commit_bytes", report.commit_bytes);
    writer.Field("peak_commit_bytes", report.peak_commit_bytes);
    writer.Field("observed_peak_rss_bytes", report.observed_peak_rss_bytes);
    writer.Field("observed_peak_commit_bytes", report.observed_peak_commit_bytes);
    writer.Field("page_faults", report.page_faults);
    writer.Field("tracked_gpu_bytes", report.tracked_gpu_bytes);
    writer.Field("peak_tracked_gpu_bytes", report.peak_tracked_gpu_bytes);
    // Issue #582: the generic VRAM-band budget the adapter's memory is judged
    // against. The band comes from the adapter's dedicated VRAM (zero, an
    // unknown or UMA adapter, selects the lowest band).
    const gpu::MemoryBudgetPolicy policy =
        gpu::MemoryBudgetPolicyForDevice(dedicated_video_memory);
    writer.Field("band", gpu::VramBandName(policy.band));
    writer.Field("rss_limit_bytes", policy.limits.rss_bytes);
    writer.Field("commit_limit_bytes", policy.limits.commit_bytes);
    writer.Field("gpu_limit_bytes", policy.limits.gpu_bytes);
    if (report.measured) {
        gpu::MemoryBudgetUsage usage;
        usage.rss_bytes = report.rss_bytes;
        usage.peak_rss_bytes = report.peak_rss_bytes;
        usage.commit_bytes = report.commit_bytes;
        usage.peak_commit_bytes = report.peak_commit_bytes;
        usage.tracked_gpu_bytes = report.tracked_gpu_bytes;
        usage.peak_tracked_gpu_bytes = report.peak_tracked_gpu_bytes;
        const gpu::MemoryBudgetMeasurement measured = gpu::EvaluateMemoryBudget(usage, policy);
        writer.Field("rss_status", gpu::MemoryBudgetStatusName(measured.rss));
        writer.Field("commit_status", gpu::MemoryBudgetStatusName(measured.commit));
        writer.Field("gpu_status", gpu::MemoryBudgetStatusName(measured.gpu));
        writer.Field("budget_status", gpu::MemoryBudgetStatusName(measured.overall));
    }
    writer.CloseObject();
}

void WriteCacheKind(JsonWriter& writer, const char* name, const CacheKindStats& stats) {
    writer.Name(name);
    writer.OpenObject();
    writer.Field("hits", stats.hits);
    writer.Field("misses", stats.misses);
    writer.Field("entries", stats.entries);
    writer.CloseObject();
}

void WriteCache(JsonWriter& writer, const CacheStats& stats) {
    writer.Name("cache");
    writer.OpenObject();
    writer.Field("hits", stats.hits);
    writer.Field("misses", stats.misses);
    writer.Field("entries", stats.entries);
    // Issue #841: additive shader and PSO warm-cache sub-objects. An older
    // report without them still passes the performance gate.
    WriteCacheKind(writer, "shader_cache", stats.shader_cache);
    WriteCacheKind(writer, "pso_cache", stats.pso_cache);
    writer.CloseObject();
}

void WriteGpuWorkload(JsonWriter& writer, const GpuWorkloadReport& report) {
    writer.Name("gpu");
    writer.OpenObject();
    writer.Field("path", report.path);
    writer.Field("adapter", report.adapter);
    writer.Field("warp", report.warp);
    writer.Field("executed", report.executed);
    writer.Field("frames", report.frames);
    writer.Field("verified_frames", report.verified_frames);
    writer.Field("draws", report.draws);
    writer.Field("pixels_rendered", report.pixels_rendered);
    writer.Field("pixels_upscaled", report.pixels_upscaled);
    writer.Field("bytes_copied", report.bytes_copied);
    writer.Field("readback_bytes", report.readback_bytes);
    writer.Field("fence_high_water", report.fence_high_water);
    writer.Field("checksum", report.checksum);
    writer.Field("dirty_pages", report.dirty_pages);
    writer.Field("watched_pages", report.watched_pages);
    writer.Field("watch_verified", report.watch_verified);
    writer.Field("gpu_ms", report.gpu_ms);
    writer.Field("present_path", report.present_path);
    writer.Field("fallback", report.fallback);
    writer.Field("verification", report.verification);
    writer.CloseObject();
}

void WriteLadderRung(JsonWriter& writer, const ResolutionRungMeasurement& rung,
                     uint64_t dedicated_video_memory) {
    writer.OpenObject();
    WriteResolution(writer, "internal", rung.internal);
    WriteResolution(writer, "output", rung.output);
    writer.Field("pages_per_frame", rung.pages_per_frame);
    writer.Field("cache_mode", rung.cache_mode);
    WriteFrameTime(writer, rung.frame_time);
    WritePageOps(writer, rung.page_ops);
    WriteCopies(writer, rung.copies);
    WriteFramerate(writer, "rendered", rung.rendered);
    WriteFramerate(writer, "presented", rung.presented);
    WriteProcessMemory(writer, rung.memory, dedicated_video_memory);
    WriteCache(writer, rung.cache);
    WriteGpuWorkload(writer, rung.gpu);
    writer.CloseObject();
}

void WriteArmRung(JsonWriter& writer, const ArmRungMeasurement& rung,
                  uint64_t dedicated_video_memory) {
    writer.OpenObject();
    writer.Field("rung", rung.rung);
    writer.Field("range_class", rung.range_class);
    writer.Field("shape", rung.shape);
    writer.Field("texture_row_major", rung.texture_row_major);
    writer.Field("range_bytes", rung.range_bytes);
    writer.Field("duration_seconds", rung.duration_seconds);
    writer.Field("draw_count", rung.draw_count);
    WriteFrameTime(writer, rung.frame_time);
    WritePageOps(writer, rung.page_ops);
    WriteCopies(writer, rung.copies);
    WriteFramerate(writer, "rendered", rung.rendered);
    WriteFramerate(writer, "presented", rung.presented);
    WriteProcessMemory(writer, rung.memory, dedicated_video_memory);
    WriteCache(writer, rung.cache);
    WriteGpuWorkload(writer, rung.gpu);
    writer.CloseObject();
}

void WriteArm(JsonWriter& writer, const ArmMeasurement& arm, uint64_t dedicated_video_memory) {
    writer.OpenObject();
    writer.Field("arm", arm.name);
    writer.Field("hypothesis", arm.hypothesis);
    writer.Field("duration_seconds", arm.duration_seconds);
    writer.Field("note", arm.note);
    writer.Name("rungs");
    writer.OpenArray();
    for (const ArmRungMeasurement& rung : arm.rungs) {
        WriteArmRung(writer, rung, dedicated_video_memory);
    }
    writer.CloseArray();
    writer.CloseObject();
}

void WriteAdapter(JsonWriter& writer, const AdapterMeasurement& adapter) {
    writer.OpenObject();
    writer.Field("description", adapter.description);
    // Issue #1158: additive host runtime identity, empty when not probed.
    writer.Field("driver_version", adapter.driver_version);
    writer.Field("d3d12_core_version", adapter.d3d12_core_version);
    writer.Field("agility_sdk_version", adapter.agility_sdk_version);
    writer.Field("class", XMemAdapterClassName(adapter.adapter_class));
    writer.Field("heap_plan", adapter.heap_plan);
    writer.Field("needs_staging_copy", adapter.needs_staging_copy);
    writer.Field("dedicated_video_memory", adapter.dedicated_video_memory);
    writer.Field("shared_system_memory", adapter.shared_system_memory);
    writer.Field("r2_rung", adapter.r2_rung);
    WriteResolution(writer, "output_resolution", adapter.output_resolution);
    writer.Field("cache_mode", adapter.cache_mode);
    // Where the row's numbers came from, beside the cache mode: `workload` for
    // a harness run and `frame_log` for a report built from a frame log.
    writer.Field("source", adapter.source);
    WriteCache(writer, adapter.cache);
    WriteFrameTime(writer, adapter.frame_time);
    WriteFramerate(writer, "rendered", adapter.rendered);
    WriteFramerate(writer, "presented", adapter.presented);
    WritePageOps(writer, adapter.page_ops);
    WriteCopies(writer, adapter.copies);
    WriteProcessMemory(writer, adapter.memory, adapter.dedicated_video_memory);
    writer.Name("rungs");
    writer.OpenArray();
    for (const ResolutionRungMeasurement& rung : adapter.rungs) {
        WriteLadderRung(writer, rung, adapter.dedicated_video_memory);
    }
    writer.CloseArray();
    writer.CloseObject();
}

void WriteMemoryBudget(JsonWriter& writer, const gpu::MemoryBudgetMeasurement& measured) {
    writer.Name("memory_budget");
    writer.OpenObject();
    writer.Field("band", gpu::VramBandName(measured.band));
    writer.Field("rss_bytes", measured.rss_bytes);
    writer.Field("commit_bytes", measured.commit_bytes);
    writer.Field("tracked_gpu_bytes", measured.tracked_gpu_bytes);
    writer.Field("rss_limit_bytes", measured.limits.rss_bytes);
    writer.Field("commit_limit_bytes", measured.limits.commit_bytes);
    writer.Field("gpu_limit_bytes", measured.limits.gpu_bytes);
    writer.Field("rss_status", gpu::MemoryBudgetStatusName(measured.rss));
    writer.Field("commit_status", gpu::MemoryBudgetStatusName(measured.commit));
    writer.Field("gpu_status", gpu::MemoryBudgetStatusName(measured.gpu));
    writer.Field("status", gpu::MemoryBudgetStatusName(measured.overall));
    writer.CloseObject();
}

void WriteStage4(JsonWriter& writer, const Stage4Verdict& verdict) {
    if (verdict.Empty()) {
        return;
    }
    writer.Name("stage4");
    writer.OpenObject();
    writer.Field("profile", verdict.profile);
    // The generic budget tier the thresholds came from, empty when the profile
    // was selected by title id alone. Written either way so the schema is the
    // same for every report.
    writer.Field("budget_tier", verdict.budget_tier);
    // Issue #755: the VRAM memory band a tier's three cost ceilings came from,
    // empty when no band was selected. Written either way, like budget_tier.
    writer.Field("memory_band", verdict.memory_band);
    writer.Field("source", verdict.source);
    writer.Field("measured_per_title", verdict.measured_per_title);
    writer.Field("targets_met", verdict.targets_met);
    writer.Field("targets_enforced", verdict.targets_enforced);
    writer.Field("summary", verdict.summary);
    writer.Name("metrics");
    writer.OpenArray();
    for (const Stage4MetricResult& row : verdict.metrics) {
        writer.OpenObject();
        writer.Field("metric", row.name);
        writer.Field("unit", Stage4MetricUnit(row.metric));
        writer.Field("measured", row.measured);
        // An unmeasured metric writes no value: a zero there would read as a
        // reading of zero, which is the one thing this gate exists to refuse.
        if (row.measured) {
            writer.Name("value");
            writer.Number(row.value);
        }
        writer.Field("has_target", row.has_target);
        if (row.has_target) {
            writer.Field("target", row.target);
            writer.Field("at_least", row.at_least);
            writer.Field("target_met", row.target_met);
        }
        writer.Field("note", row.note);
        writer.CloseObject();
    }
    writer.CloseArray();
    if (verdict.has_memory_budget) {
        WriteMemoryBudget(writer, verdict.memory_budget);
    }
    writer.CloseObject();
}

void WriteComparison(JsonWriter& writer, const AdapterComparison& comparison) {
    writer.Name("comparison");
    writer.OpenObject();
    writer.Field("integrated", comparison.integrated);
    writer.Field("discrete", comparison.discrete);
    writer.Field("note", comparison.note);
    writer.Name("values");
    writer.OpenArray();
    for (const AdapterComparisonValue& value : comparison.values) {
        writer.OpenObject();
        writer.Field("metric", value.metric);
        writer.Field("integrated", value.integrated);
        writer.Field("discrete", value.discrete);
        writer.Field("delta", value.delta);
        writer.Field("ratio", value.ratio);
        writer.CloseObject();
    }
    writer.CloseArray();
    writer.CloseObject();
}

}  // namespace

Status WriteTitleJson(const TitleMeasurement& measurement, std::string& out) {
    out.clear();
    const Status valid = detail::ValidateForReport(measurement);
    if (!valid.ok()) {
        return valid;
    }

    JsonWriter writer;
    writer.OpenObject();
    writer.Field("schema", kSchema);
    writer.Field("title_id", measurement.title_id);
    writer.Field("build", measurement.build);
    writer.Field("host", measurement.host);
    // Issue #1158: additive build identity object beside the existing build
    // string, written only when present so older report shapes stay untouched.
    if (measurement.build_identity.present) {
        writer.Name("build_identity");
        writer.OpenObject();
        writer.Field("commit", measurement.build_identity.commit);
        writer.Field("dirty", measurement.build_identity.dirty);
        writer.Field("build_type", measurement.build_identity.build_type);
        writer.Field("compiler", measurement.build_identity.compiler);
        writer.Field("date", measurement.build_identity.date);
        writer.CloseObject();
    }
    writer.Name("arms");
    writer.OpenArray();
    for (const std::string& arm : measurement.arms) {
        writer.String(arm);
    }
    writer.CloseArray();
    writer.Name("adapters");
    writer.OpenArray();
    for (const AdapterMeasurement& adapter : measurement.adapters) {
        WriteAdapter(writer, adapter);
    }
    writer.CloseArray();
    writer.Name("arm_results");
    writer.OpenArray();
    const uint64_t adapter_vram = measurement.adapters.empty()
                                      ? 0
                                      : measurement.adapters.front().dedicated_video_memory;
    for (const ArmMeasurement& arm : measurement.arm_results) {
        WriteArm(writer, arm, adapter_vram);
    }
    writer.CloseArray();
    WriteComparison(writer, measurement.Compare());
    WriteStage4(writer, measurement.stage4);
    // Issue #757: the optional frame-log GPU execution time, written only when
    // the log measured it so a report without gpu_us keeps its old shape.
    if (measurement.gpu_time.measured) {
        writer.Name("gpu_time");
        writer.OpenObject();
        writer.Field("frames", static_cast<uint64_t>(measurement.gpu_time.frames));
        writer.Field("mean_ms", measurement.gpu_time.mean_ms);
        writer.Field("p95_ms", measurement.gpu_time.p95_ms);
        writer.Field("max_ms", measurement.gpu_time.max_ms);
        writer.CloseObject();
    }
    writer.Name("notes");
    writer.OpenArray();
    for (const std::string& note : measurement.notes) {
        writer.String(note);
    }
    writer.CloseArray();
    writer.CloseObject();

    out = writer.Take() + "\n";
    return Status::Ok();
}

}  // namespace blackwall::bench
