// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #424: the `blackwall matrix <package>` command.
//
// One bounded headless boot per safe subsystem isolation toggle, all with the
// same package, frame budget and timeout, then the comparison from
// `matrix_report.cpp`. The child machinery is shared with `blackwall diagnose`
// through `bounded_boot.cpp`, so the two commands run the same boot the same
// way and a change to one cannot drift from the other.

#include "blackwall/runtime/matrix_report.h"

#include "blackwall/runtime/bounded_boot.h"
#include "blackwall/runtime/virtual_drive.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace blackwall::matrix {
namespace {

using blackwall::runtime::ArmForensicsEnvironment;
using blackwall::runtime::BoundedBootOutcome;
using blackwall::runtime::BoundedBootRequest;
using blackwall::runtime::BuildCommandLine;
using blackwall::runtime::CurrentExecutablePath;
using blackwall::runtime::EnsureDirectory;
using blackwall::runtime::LocalTimestampName;
using blackwall::runtime::ReadWholeFile;
using blackwall::runtime::RunBoundedBoot;
using blackwall::runtime::WriteWholeFile;
using blackwall::vfs::ParsePackageDriveLetter;

void PrintUsage() {
    std::cout
        << "Usage: blackwall matrix <package_dir> [options]\n"
        << "  Runs one bounded headless boot per safe subsystem isolation toggle\n"
        << "  (baseline, --warp, --vulkan, BLACKWALL_SKIP_BINK=1,\n"
        << "  BLACKWALL_XAUDIO2_SILENT=1, BLACKWALL_GPU_SKIP_DISPATCH=1) and writes a\n"
        << "  comparison of exit code, wall time, fault/trap RVA and frames rendered,\n"
        << "  JSON and text, naming which toggle changes the failure mode.\n"
        << "  --timeout S     bounded boot length per configuration in seconds (default 120)\n"
        << "  --out DIR       artifact directory (default: a new directory under the temp dir)\n"
        << "  --sample-ms N   thread sample interval (default 1000)\n"
        << "  --frames N      frames each boot may run (default 1)\n"
        << "  --safe-mode     pass --safe-mode to every configuration's boot\n"
        << "  --profile PATH  pass --profile PATH to every configuration's boot (a title profile)\n"
        << "  --package-drive L  pass --package-drive with one letter A-Z to every boot\n"
        << "  --only a,b      run only the named configurations\n"
        << "  --list          print the planned configurations and exit without booting\n";
}

bool ParsePositive(unsigned* out, const char* text, unsigned maximum) {
    if (text == nullptr) return false;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value == 0 || value > maximum) return false;
    *out = static_cast<unsigned>(value);
    return true;
}

std::vector<std::string> SplitList(const std::string& text) {
    std::vector<std::string> items;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t comma = text.find(',', start);
        const size_t end = comma == std::string::npos ? text.size() : comma;
        std::string item = text.substr(start, end - start);
        size_t begin = 0;
        while (begin < item.size() && item[begin] == ' ') ++begin;
        size_t finish = item.size();
        while (finish > begin && item[finish - 1] == ' ') --finish;
        item = item.substr(begin, finish - begin);
        if (!item.empty()) items.push_back(std::move(item));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return items;
}

void PrintPlan(const std::vector<MatrixConfig>& configs, const MatrixOptions& options) {
    const std::string executable = CurrentExecutablePath();
    std::cout << "Planned matrix configurations (" << configs.size() << "):\n";
    for (const MatrixConfig& config : configs) {
        std::cout << "  " << config.id << " (" << config.toggle << ")\n"
                  << "    " << BuildCommandLine(executable, BuildMatrixBootArgs(options, config))
                  << "\n";
    }
}

std::string JoinIds(const std::vector<MatrixDiff>& diffs, const std::string& baseline,
                    bool failure_mode) {
    std::string out;
    for (const MatrixDiff& diff : diffs) {
        if (diff.id == baseline) continue;
        if (diff.changes_failure_mode != failure_mode) continue;
        if (!failure_mode && !diff.changes_progress) continue;
        if (!out.empty()) out += ", ";
        out += diff.id;
    }
    return out;
}

}  // namespace

int RunMatrixCommand(int argc, char** argv) {
    if (argc < 3) {
        PrintUsage();
        return 2;
    }

    // The package comes first; an option in that position is a mistake, not a
    // path to boot. `matrix --list` and `matrix --help` answer without booting.
    const std::string first = argv[2];
    if (first == "--help" || first == "-h") {
        PrintUsage();
        return 0;
    }
    if (first == "--list") {
        MatrixOptions options;
        options.package = "<package>";
        std::vector<MatrixConfig> configs;
        (void)SelectMatrixConfigs({}, &configs);
        PrintPlan(configs, options);
        return 0;
    }
    if (!first.empty() && first[0] == '-') {
        std::cerr << "[matrix] expected a package path before the options, got '" << first
                  << "'\n";
        PrintUsage();
        return 2;
    }

    MatrixOptions options;
    options.package = first;
    std::vector<std::string> only;
    bool list_only = false;
    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--timeout" && i + 1 < argc) {
            if (!ParsePositive(&options.timeout_seconds, argv[++i], 3600)) {
                std::cerr << "[matrix] --timeout needs a positive number of seconds\n";
                return 2;
            }
        } else if (arg == "--out" && i + 1 < argc) {
            options.output_dir = argv[++i];
        } else if (arg == "--sample-ms" && i + 1 < argc) {
            if (!ParsePositive(&options.sample_interval_ms, argv[++i], 60000)) {
                std::cerr << "[matrix] --sample-ms needs a positive number\n";
                return 2;
            }
        } else if (arg == "--frames" && i + 1 < argc) {
            if (!ParsePositive(&options.frames, argv[++i], 100000)) {
                std::cerr << "[matrix] --frames needs a positive number\n";
                return 2;
            }
        } else if (arg == "--safe-mode") {
            options.safe_mode = true;
        } else if (arg == "--profile") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "[matrix] --profile needs a file path\n";
                return 2;
            }
            options.profile_path = argv[++i];
        } else if (arg == "--package-drive") {
            if (i + 1 >= argc) {
                std::cerr << "[matrix] --package-drive needs one letter A-Z\n";
                return 2;
            }
            const char letter = ParsePackageDriveLetter(argv[++i]);
            if (letter == 0) {
                std::cerr << "[matrix] --package-drive needs one letter A-Z, got '"
                          << argv[i] << "'\n";
                return 2;
            }
            options.package_drive.assign(1, letter);
        } else if (arg == "--only" && i + 1 < argc) {
            only = SplitList(argv[++i]);
        } else if (arg == "--list") {
            list_only = true;
        } else if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        } else {
            std::cerr << "[matrix] unknown option: " << arg << "\n";
            PrintUsage();
            return 2;
        }
    }

    std::vector<MatrixConfig> configs;
    if (!SelectMatrixConfigs(only, &configs)) {
        std::cerr << "[matrix] unknown configuration in --only; planned ids are:";
        for (const MatrixConfig& config : PlanMatrixConfigs()) {
            std::cerr << " " << config.id;
        }
        std::cerr << "\n";
        return 2;
    }
    if (list_only) {
        PrintPlan(configs, options);
        return 0;
    }

    if (options.output_dir.empty()) {
        std::error_code error;
        const std::filesystem::path temp = std::filesystem::temp_directory_path(error);
        options.output_dir = (error ? std::filesystem::path(".")
                                    : temp / ("blackwall-matrix-" + LocalTimestampName()))
                                 .generic_string();
    }
    const std::filesystem::path out(options.output_dir);
    if (!EnsureDirectory(out.generic_string())) {
        std::cerr << "[matrix] cannot create the artifact directory " << out.generic_string()
                  << "\n";
        return 1;
    }

    std::vector<MatrixRunResult> results;
    results.reserve(configs.size());
    for (const MatrixConfig& config : configs) {
        const std::filesystem::path config_dir = out / config.id;
        const std::string dxil_dir = (config_dir / "dxil").generic_string();
        const std::string pso_dir = (config_dir / "pso").generic_string();
        const std::string dump_dir = (config_dir / "dumps").generic_string();
        const std::string log_path = (config_dir / "boot.log").generic_string();
        if (!EnsureDirectory(config_dir.generic_string()) || !EnsureDirectory(dxil_dir) ||
            !EnsureDirectory(pso_dir) || !EnsureDirectory(dump_dir)) {
            std::cerr << "[matrix] cannot create the artifact directory "
                      << config_dir.generic_string() << "\n";
            return 1;
        }

        runtime::BoundedBootRequest request;
        request.executable = CurrentExecutablePath();
        request.args = BuildMatrixBootArgs(options, config);
        request.timeout_seconds = options.timeout_seconds;
        request.log_path = log_path;
        request.label = "matrix";
        request.env = config.env;
#if defined(_WIN32)
        ArmForensicsEnvironment(dxil_dir, pso_dir, dump_dir, options.sample_interval_ms);
#else
        (void)dxil_dir;
        (void)pso_dir;
        (void)dump_dir;
#endif
        const BoundedBootOutcome boot = RunBoundedBoot(request);
        const std::string log = ReadWholeFile(log_path);
        const MatrixRunResult result = BuildMatrixRunResult(config, options, boot, log);
        std::cout << "[matrix] " << config.id << ": " << result.failure_kind << ", exit code "
                  << boot.exit_code << ", " << boot.wall_ms << " ms, " << result.frames_rendered
                  << " frame(s)\n";
        results.push_back(result);
    }

    const std::vector<MatrixDiff> diffs = DiffMatrixResults(results);
    const std::string json_path = (out / "matrix.json").generic_string();
    const std::string text_path = (out / "matrix.txt").generic_string();
    if (!WriteWholeFile(json_path, FormatMatrixJson(options, results, diffs)) ||
        !WriteWholeFile(text_path, FormatMatrixText(options, results, diffs))) {
        std::cerr << "[matrix] cannot write the comparison under " << out.generic_string()
                  << "\n";
        return 1;
    }

    const std::string baseline = BaselineId(results);
    const std::string changing = JoinIds(diffs, baseline, true);
    std::cout << "[matrix] artifacts: " << out.generic_string() << "\n"
              << "[matrix] json: " << json_path << "\n"
              << "[matrix] text: " << text_path << "\n"
              << "[matrix] toggles that change the failure mode: "
              << (changing.empty() ? std::string("none") : changing) << "\n";

    int not_started = 0;
    for (const MatrixRunResult& result : results) {
        if (!result.boot.ran) ++not_started;
    }
    if (not_started != 0) {
        std::cerr << "[matrix] " << not_started << " configuration(s) never started\n";
        return 1;
    }
    return 0;
}

}  // namespace blackwall::matrix
