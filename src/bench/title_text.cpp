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
    Table table({false, false, false, false, true, true});
    table.AddRow({"adapter", "class", "heap_plan", "staging", "dedicated_mib", "shared_mib"});
    for (const AdapterMeasurement& adapter : adapters) {
        table.AddRow({adapter.description, XMemAdapterClassName(adapter.adapter_class),
                      adapter.heap_plan, adapter.needs_staging_copy ? "yes" : "no",
                      Mebibytes(adapter.dedicated_video_memory), Mebibytes(adapter.shared_system_memory)});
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
    if (!measurement.arms.empty()) {
        report += "arms:";
        for (const std::string& arm : measurement.arms) {
            report += " " + arm;
        }
        report += "\n";
    }
    report += "\n";
    report += Section("adapters", RenderAdapters(measurement.adapters));
    report += Section("frame time (ms)", RenderFrameTime(measurement.adapters));
    report += Section("page ops (us)", RenderPageOps(measurement.adapters));
    report += Section("page ops by kind (us)", RenderPageOpsByKind(measurement.adapters));
    report += Section("bytes copied per frame", RenderCopies(measurement.adapters));
    report += Section("integrated vs discrete", RenderComparison(comparison));
    report += Section("notes", RenderNotes(measurement.notes));

    out = std::move(report);
    return Status::Ok();
}

}  // namespace blackwall::bench
