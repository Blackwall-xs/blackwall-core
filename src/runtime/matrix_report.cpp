// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/matrix_report.h"

#include "blackwall/runtime/diagnose_report.h"
#include "blackwall/runtime/diag_mcp.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace blackwall::matrix {
namespace {

std::string Trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) --end;
    return text.substr(begin, end - begin);
}

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t newline = text.find('\n', start);
        const size_t end = newline == std::string::npos ? text.size() : newline;
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    return lines;
}

// A `0x...` value folded to one spelling: lowercase, no leading zeros, `0x`
// prefix. Empty when the token holds no hex digits.
std::string CanonicalHex(const std::string& raw) {
    std::string text = Trim(raw);
    if (text.empty()) return std::string();
    size_t digits = 0;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) digits = 2;
    if (digits >= text.size()) return std::string();
    for (size_t i = digits; i < text.size(); ++i) {
        if (std::isxdigit(static_cast<unsigned char>(text[i])) == 0) return std::string();
    }
    const uint64_t value = std::strtoull(text.c_str(), nullptr, 16);
    char buffer[24] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%llx",
                  static_cast<unsigned long long>(value));
    return buffer;
}

// The guest RVA of the last skipped assertion trap the crash report printed.
std::string ExtractTrapRva(const std::vector<std::string>& lines) {
    std::string trap;
    const char* const kMarker = "guest rva=";
    for (const std::string& line : lines) {
        if (!Contains(line, "[Blackwall][guest-int3]")) continue;
        const size_t at = line.find(kMarker);
        if (at == std::string::npos) continue;
        const size_t start = at + std::char_traits<char>::length(kMarker);
        size_t end = start;
        while (end < line.size() &&
               std::isspace(static_cast<unsigned char>(line[end])) == 0) {
            ++end;
        }
        const std::string rva = CanonicalHex(line.substr(start, end - start));
        if (!rva.empty()) trap = rva;
    }
    return trap;
}

// The highest present index the shim's trace printed. The trace prints every
// present up to ten and every sixtieth after that, so for a bounded boot of ten
// frames or fewer this is the exact count of frames the runner took.
uint64_t ExtractFramesRendered(const std::vector<std::string>& lines) {
    uint64_t frames = 0;
    const char* const kMarker = "Queue::PresentX(#";
    const size_t marker_length = std::char_traits<char>::length(kMarker);
    for (const std::string& line : lines) {
        const size_t at = line.find(kMarker);
        if (at == std::string::npos) continue;
        size_t cursor = at + marker_length;
        uint64_t value = 0;
        bool any = false;
        while (cursor < line.size() &&
               std::isdigit(static_cast<unsigned char>(line[cursor])) != 0) {
            value = value * 10 + static_cast<uint64_t>(line[cursor] - '0');
            ++cursor;
            any = true;
        }
        if (any && value > frames) frames = value;
    }
    return frames;
}

std::string ExitCodeText(int exit_code) {
    if (exit_code == 0) return "0";
    if (exit_code < 0) {
        char buffer[24] = {};
        std::snprintf(buffer, sizeof(buffer), "0x%08x", static_cast<unsigned>(exit_code));
        return buffer;
    }
    return std::to_string(exit_code);
}

std::string yes_no(bool value) {
    return value ? "yes" : "no";
}

std::string DisplayOrDash(const std::string& text) {
    return text.empty() ? std::string("-") : text;
}

std::string Cell(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '|') out += "\\|";
        else if (c == '\n' || c == '\r') out += ' ';
        else out += c;
    }
    return out;
}

std::string Join(const std::vector<std::string>& items, const char* separator) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) out += separator;
        out += items[i];
    }
    return out;
}

// Names the field transitions between the baseline and one configuration, for
// the table's `vs baseline` column and the JSON summaries.
std::string DescribeTransition(const MatrixRunResult& reference, const MatrixRunResult& result,
                               const std::string& field) {
    if (field == "failure_kind") {
        return "failure_mode " + reference.failure_kind + " -> " + result.failure_kind;
    }
    if (field == "timed_out") {
        return "timed_out " + yes_no(reference.boot.timed_out) + " -> " +
               yes_no(result.boot.timed_out);
    }
    if (field == "exit_code") {
        return "exit_code " + ExitCodeText(reference.boot.exit_code) + " -> " +
               ExitCodeText(result.boot.exit_code);
    }
    if (field == "fault_code") {
        return "fault_code " + DisplayOrDash(reference.fault_code) + " -> " +
               DisplayOrDash(result.fault_code);
    }
    if (field == "fault_rva") {
        return "fault_rva " + DisplayOrDash(reference.fault_rva) + " -> " +
               DisplayOrDash(result.fault_rva);
    }
    if (field == "trap_rva") {
        return "trap_rva " + DisplayOrDash(reference.trap_rva) + " -> " +
               DisplayOrDash(result.trap_rva);
    }
    return field;
}

const MatrixRunResult* FindBaseline(const std::vector<MatrixRunResult>& results) {
    if (results.empty()) return nullptr;
    for (const MatrixRunResult& result : results) {
        if (result.config.id == "baseline") return &result;
    }
    return &results.front();
}

}  // namespace

std::vector<MatrixConfig> PlanMatrixConfigs() {
    std::vector<MatrixConfig> configs;
    configs.push_back({"baseline", "(none)", false, false, {}});
    configs.push_back({"warp", "--warp", true, false, {}});
    configs.push_back({"vulkan", "--vulkan", false, true, {}});
    configs.push_back(
        {"skip-bink", "BLACKWALL_SKIP_BINK=1", false, false, {{"BLACKWALL_SKIP_BINK", "1"}}});
    configs.push_back({"xaudio2-silent", "BLACKWALL_XAUDIO2_SILENT=1", false, false,
                       {{"BLACKWALL_XAUDIO2_SILENT", "1"}}});
    configs.push_back({"gpu-skip-dispatch", "BLACKWALL_GPU_SKIP_DISPATCH=1", false, false,
                       {{"BLACKWALL_GPU_SKIP_DISPATCH", "1"}}});
    return configs;
}

bool SelectMatrixConfigs(const std::vector<std::string>& ids, std::vector<MatrixConfig>* out) {
    out->clear();
    const std::vector<MatrixConfig> plan = PlanMatrixConfigs();
    if (ids.empty()) {
        *out = plan;
        return true;
    }
    for (const std::string& id : ids) {
        bool known = false;
        for (const MatrixConfig& config : plan) {
            if (config.id == id) {
                known = true;
                break;
            }
        }
        if (!known) return false;
    }
    std::vector<MatrixConfig> selected;
    for (const MatrixConfig& config : plan) {
        if (std::find(ids.begin(), ids.end(), config.id) != ids.end()) {
            selected.push_back(config);
        }
    }
    *out = std::move(selected);
    return true;
}

std::string MatrixBootReportPath(const MatrixOptions& options,
                                 const MatrixConfig& config) {
    if (options.output_dir.empty()) return std::string();
    const std::filesystem::path directory(options.output_dir);
    return (directory / config.id / "boot-report.json").generic_string();
}

std::vector<std::string> BuildMatrixBootArgs(const MatrixOptions& options,
                                             const MatrixConfig& config) {
    const char* backend = "--gpu";
    if (config.vulkan) backend = "--vulkan";
    else if (config.prefer_warp) backend = "--warp";
    // The same bounded headless boot the diagnose command runs, with the one
    // configuration's backend selected. Environment toggles travel through the
    // child's environment, never through the command line.
    std::vector<std::string> args = {"boot",
                                     options.package,
                                     "--headless",
                                     "--in-process",
                                     backend,
                                     "--boot-trace",
                                     "--import-routing",
                                     "--tls-slot0-redirect",
                                     "--trace",
                                     "--frames",
                                     std::to_string(options.frames)};
    // Issue #769: the launch flags the caller chose reach every configuration's
    // boot. Absent flags append nothing, so the list is unchanged.
    diagnose::AppendBootLaunchFlags(options.safe_mode, options.profile_path,
                                    options.package_drive, &args);
    // Issue #848: each configuration writes its own boot report beside its
    // artifacts, the input the diagnose aggregation prefers over the log
    // scrape. No artifact directory named, so the list stays unchanged.
    const std::string report_path = MatrixBootReportPath(options, config);
    if (!report_path.empty()) {
        args.push_back("--report");
        args.push_back(report_path);
    }
    return args;
}

MatrixRunResult BuildMatrixRunResult(const MatrixConfig& config,
                                     const MatrixOptions& options,
                                     const runtime::BoundedBootOutcome& boot,
                                     const std::string& log_text) {
    MatrixRunResult result;
    result.config = config;
    result.boot = boot;

    diagnose::DiagnoseOptions diagnose_options;
    diagnose_options.package = options.package;
    diagnose_options.timeout_seconds = options.timeout_seconds;
    diagnose_options.sample_interval_ms = options.sample_interval_ms;
    diagnose_options.frames = options.frames;
    diagnose_options.prefer_warp = config.prefer_warp;
    diagnose_options.safe_mode = options.safe_mode;
    diagnose_options.profile_path = options.profile_path;
    diagnose_options.package_drive = options.package_drive;
    const diagnose::DiagnoseReport report =
        diagnose::BuildDiagnoseReport(log_text, diagnose_options, boot,
                                      diagnose::ArtifactSummary{});

    const std::vector<std::string> lines = SplitLines(log_text);
    result.trap_rva = ExtractTrapRva(lines);
    result.frames_rendered = ExtractFramesRendered(lines);
    if (report.fault.present) {
        result.fault_name = report.fault.code_name;
        char code[16] = {};
        std::snprintf(code, sizeof(code), "0x%08x", report.fault.code);
        result.fault_code = code;
        result.fault_rva = report.fault.guest_rva;
    }

    if (!boot.ran) {
        result.failure_kind = "not-started";
    } else if (report.fault.present) {
        result.failure_kind = "fault";
    } else if (boot.timed_out) {
        result.failure_kind = "timeout";
    } else if (boot.exit_code != 0) {
        result.failure_kind = "exit-nonzero";
    } else {
        result.failure_kind = "clean";
    }
    result.verdict = report.verdict;
    return result;
}

std::string BaselineId(const std::vector<MatrixRunResult>& results) {
    const MatrixRunResult* baseline = FindBaseline(results);
    return baseline == nullptr ? std::string() : baseline->config.id;
}

std::vector<MatrixDiff> DiffMatrixResults(const std::vector<MatrixRunResult>& results) {
    std::vector<MatrixDiff> diffs;
    const MatrixRunResult* baseline = FindBaseline(results);
    if (baseline == nullptr) return diffs;

    for (const MatrixRunResult& result : results) {
        MatrixDiff diff;
        diff.id = result.config.id;
        diff.toggle = result.config.toggle;
        if (&result == baseline) {
            diff.summary = baseline->config.id == "baseline" ? "baseline" : "baseline (first result)";
            diffs.push_back(std::move(diff));
            continue;
        }
        const auto note = [&](const char* field, bool differs) {
            if (differs) diff.changed_fields.push_back(field);
        };
        note("failure_kind", result.failure_kind != baseline->failure_kind);
        note("timed_out", result.boot.timed_out != baseline->boot.timed_out);
        note("exit_code", result.boot.exit_code != baseline->boot.exit_code);
        note("fault_code", result.fault_code != baseline->fault_code);
        note("fault_rva", result.fault_rva != baseline->fault_rva);
        note("trap_rva", result.trap_rva != baseline->trap_rva);
        diff.changes_failure_mode = !diff.changed_fields.empty();
        diff.frames_delta = static_cast<int64_t>(result.frames_rendered) -
                            static_cast<int64_t>(baseline->frames_rendered);
        diff.changes_progress = diff.frames_delta != 0;

        std::vector<std::string> parts;
        for (const std::string& field : diff.changed_fields) {
            parts.push_back(DescribeTransition(*baseline, result, field));
        }
        if (diff.changes_progress) {
            parts.push_back("frames_rendered " + std::to_string(baseline->frames_rendered) +
                            " -> " + std::to_string(result.frames_rendered));
        }
        diff.summary = parts.empty() ? "same failure mode and progress" : Join(parts, "; ");
        diffs.push_back(std::move(diff));
    }
    return diffs;
}

std::string FormatMatrixJson(const MatrixOptions& options,
                             const std::vector<MatrixRunResult>& results,
                             const std::vector<MatrixDiff>& diffs) {
    using blackwall::diag::Json;
    Json root = Json::MakeObject();
    root.Set("schema", Json::MakeString("blackwall.matrix/1"));
    root.Set("package", Json::MakeString(options.package));
    root.Set("timeout_seconds", Json::MakeNumber(static_cast<double>(options.timeout_seconds)));
    root.Set("sample_interval_ms",
             Json::MakeNumber(static_cast<double>(options.sample_interval_ms)));
    root.Set("frames", Json::MakeNumber(static_cast<double>(options.frames)));
    // Issue #769: the launch flags every configuration's boot ran with, always
    // present with their defaults when no flag was given.
    Json boot_flags = Json::MakeObject();
    boot_flags.Set("safe_mode", Json::MakeBool(options.safe_mode));
    boot_flags.Set("profile", Json::MakeString(options.profile_path));
    boot_flags.Set("package_drive", Json::MakeString(options.package_drive));
    boot_flags.Set("frames", Json::MakeNumber(static_cast<double>(options.frames)));
    root.Set("boot_flags", std::move(boot_flags));
    const std::string baseline = BaselineId(results);
    root.Set("baseline", Json::MakeString(baseline));

    Json configs = Json::MakeArray();
    for (const MatrixRunResult& result : results) {
        Json row = Json::MakeObject();
        row.Set("id", Json::MakeString(result.config.id));
        row.Set("toggle", Json::MakeString(result.config.toggle));
        Json env = Json::MakeObject();
        for (const auto& entry : result.config.env) {
            env.Set(entry.first, Json::MakeString(entry.second));
        }
        row.Set("env", std::move(env));
        Json boot = Json::MakeObject();
        boot.Set("ran", Json::MakeBool(result.boot.ran));
        boot.Set("timed_out", Json::MakeBool(result.boot.timed_out));
        boot.Set("exit_code", Json::MakeNumber(static_cast<double>(result.boot.exit_code)));
        boot.Set("exit_code_text", Json::MakeString(ExitCodeText(result.boot.exit_code)));
        boot.Set("wall_ms", Json::MakeNumber(static_cast<double>(result.boot.wall_ms)));
        boot.Set("log_path", Json::MakeString(result.boot.log_path));
        row.Set("boot", std::move(boot));
        row.Set("failure_mode", Json::MakeString(result.failure_kind));
        Json fault = Json::MakeObject();
        fault.Set("name", Json::MakeString(result.fault_name));
        fault.Set("code", Json::MakeString(result.fault_code));
        fault.Set("rva", Json::MakeString(result.fault_rva));
        row.Set("fault", std::move(fault));
        row.Set("trap_rva", Json::MakeString(result.trap_rva));
        row.Set("frames_rendered", Json::MakeNumber(static_cast<double>(result.frames_rendered)));
        row.Set("verdict", Json::MakeString(result.verdict));
        configs.Push(std::move(row));
    }
    root.Set("configs", std::move(configs));

    Json diff_rows = Json::MakeArray();
    Json failure_toggles = Json::MakeArray();
    Json progress_toggles = Json::MakeArray();
    for (const MatrixDiff& diff : diffs) {
        Json row = Json::MakeObject();
        row.Set("id", Json::MakeString(diff.id));
        row.Set("toggle", Json::MakeString(diff.toggle));
        row.Set("changes_failure_mode", Json::MakeBool(diff.changes_failure_mode));
        Json fields = Json::MakeArray();
        for (const std::string& field : diff.changed_fields) {
            fields.Push(Json::MakeString(field));
        }
        row.Set("changed_fields", std::move(fields));
        row.Set("changes_progress", Json::MakeBool(diff.changes_progress));
        row.Set("frames_delta", Json::MakeNumber(static_cast<double>(diff.frames_delta)));
        row.Set("summary", Json::MakeString(diff.summary));
        diff_rows.Push(std::move(row));
        if (diff.id == baseline) continue;
        if (diff.changes_failure_mode) failure_toggles.Push(Json::MakeString(diff.id));
        else if (diff.changes_progress) progress_toggles.Push(Json::MakeString(diff.id));
    }
    root.Set("diff", std::move(diff_rows));
    root.Set("failure_mode_changing_toggles", std::move(failure_toggles));
    root.Set("progress_changing_toggles", std::move(progress_toggles));
    return root.Dump();
}

std::string FormatMatrixText(const MatrixOptions& options,
                             const std::vector<MatrixRunResult>& results,
                             const std::vector<MatrixDiff>& diffs) {
    std::ostringstream out;
    out << "Blackwall subsystem isolation matrix\n";
    out << "package: " << options.package << "\n";
    out << "timeout: " << options.timeout_seconds << " s per configuration, sample interval: "
        << options.sample_interval_ms << " ms, frames budget: " << options.frames << "\n";
    out << "boot flags: safe mode " << yes_no(options.safe_mode) << ", profile "
        << Cell(DisplayOrDash(options.profile_path)) << ", package drive "
        << Cell(DisplayOrDash(options.package_drive)) << ", frames " << options.frames << "\n";
    out << "baseline: " << DisplayOrDash(BaselineId(results)) << "\n\n";
    out << "| config | toggle | exit code | timed out | wall ms | frames | failure mode | fault | "
           "fault rva | trap rva | vs baseline |\n";
    out << "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |\n";
    for (size_t i = 0; i < results.size(); ++i) {
        const MatrixRunResult& result = results[i];
        const MatrixDiff* diff = i < diffs.size() && diffs[i].id == result.config.id ? &diffs[i]
                                                                                     : nullptr;
        std::string fault = "-";
        if (!result.fault_name.empty()) {
            fault = result.fault_name;
            if (!result.fault_code.empty()) fault += " (" + result.fault_code + ")";
        }
        out << "| " << Cell(result.config.id) << " | " << Cell(result.config.toggle) << " | "
            << Cell(ExitCodeText(result.boot.exit_code)) << " | " << yes_no(result.boot.timed_out)
            << " | " << result.boot.wall_ms << " | " << result.frames_rendered << " | "
            << Cell(result.failure_kind) << " | " << Cell(fault) << " | "
            << DisplayOrDash(result.fault_rva) << " | " << DisplayOrDash(result.trap_rva) << " | "
            << Cell(diff == nullptr ? std::string("-") : diff->summary) << " |\n";
    }
    out << "\n";

    const std::string baseline = BaselineId(results);
    std::vector<std::string> failure_names;
    std::vector<std::string> progress_names;
    for (const MatrixDiff& diff : diffs) {
        if (diff.id == baseline) continue;
        if (diff.changes_failure_mode) {
            failure_names.push_back(diff.id);
        } else if (diff.changes_progress) {
            const MatrixRunResult* base = nullptr;
            const MatrixRunResult* row = nullptr;
            for (const MatrixRunResult& result : results) {
                if (result.config.id == baseline) base = &result;
                if (result.config.id == diff.id) row = &result;
            }
            std::string entry = diff.id;
            if (base != nullptr && row != nullptr) {
                entry += " (" + std::to_string(base->frames_rendered) + " -> " +
                         std::to_string(row->frames_rendered) + ")";
            }
            progress_names.push_back(entry);
        }
    }
    out << "Toggles that change the failure mode: "
        << (failure_names.empty() ? std::string("none") : Join(failure_names, ", ")) << "\n";
    out << "Toggles that change frames rendered only: "
        << (progress_names.empty() ? std::string("none") : Join(progress_names, ", "));
    return out.str();
}

}  // namespace blackwall::matrix
