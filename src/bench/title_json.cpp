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

void WriteAdapter(JsonWriter& writer, const AdapterMeasurement& adapter) {
    writer.OpenObject();
    writer.Field("description", adapter.description);
    writer.Field("class", XMemAdapterClassName(adapter.adapter_class));
    writer.Field("heap_plan", adapter.heap_plan);
    writer.Field("needs_staging_copy", adapter.needs_staging_copy);
    writer.Field("dedicated_video_memory", adapter.dedicated_video_memory);
    writer.Field("shared_system_memory", adapter.shared_system_memory);
    writer.Field("r2_rung", adapter.r2_rung);
    WriteFrameTime(writer, adapter.frame_time);
    WritePageOps(writer, adapter.page_ops);
    WriteCopies(writer, adapter.copies);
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
    WriteComparison(writer, measurement.Compare());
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
