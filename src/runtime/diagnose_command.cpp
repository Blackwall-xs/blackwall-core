// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #422: the `blackwall diagnose <package>` command.
//
// One bounded headless boot, with the forensics this tree already carries armed
// from the environment, then the aggregation in `diagnose_report.cpp`. The
// process boundary is deliberate: the boot is allowed to fault, fast-fail or
// hang, and none of that may take the report down with it.

#include "blackwall/runtime/diagnose_report.h"

#include "blackwall/runtime/unclean_end_marker.h"
#include "blackwall/runtime/virtual_drive.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace blackwall::diagnose {
namespace {

using blackwall::runtime::ArmForensicsEnvironment;
using blackwall::runtime::BoundedBootOutcome;
using blackwall::runtime::BoundedBootRequest;
using blackwall::runtime::CurrentExecutablePath;
using blackwall::runtime::EnsureDirectory;
using blackwall::runtime::LocalTimestampName;
using blackwall::runtime::ReadWholeFile;
using blackwall::runtime::RunBoundedBoot;
using blackwall::runtime::WriteWholeFile;
using blackwall::vfs::ParsePackageDriveLetter;

// Issue #624: the newest `blackwall-crash-evidence-<pid>-<tick>-<phase>.json`
// the fault path left in the dump folder, by the tick in its own name. Empty
// when the run left none.
std::string ReadNewestCrashEvidence(const std::string& directory) {
    const std::string prefix = "blackwall-crash-evidence-";
    const std::string suffix = ".json";
    std::error_code error;
    std::string best_name;
    unsigned long long best_tick = 0;
    bool found = false;
    for (std::filesystem::directory_iterator it(std::filesystem::path(directory), error), end;
         !error && it != end; it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        const std::string name = it->path().filename().string();
        if (name.size() <= prefix.size() + suffix.size()) continue;
        if (name.compare(0, prefix.size(), prefix) != 0) continue;
        if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        const std::string stamp =
            name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
        const size_t first = stamp.find('-');
        if (first == std::string::npos) continue;
        const size_t second = stamp.find('-', first + 1);
        if (second == std::string::npos || second + 1 >= stamp.size()) continue;
        const std::string tick_text = stamp.substr(first + 1, second - first - 1);
        if (tick_text.empty()) continue;
        bool digits = true;
        for (char c : tick_text) {
            if (c < '0' || c > '9') {
                digits = false;
                break;
            }
        }
        if (!digits) continue;
        const unsigned long long tick = std::strtoull(tick_text.c_str(), nullptr, 10);
        if (!found || tick > best_tick || (tick == best_tick && name > best_name)) {
            found = true;
            best_tick = tick;
            best_name = name;
        }
    }
    if (!found) return std::string();
    return ReadWholeFile((std::filesystem::path(directory) / best_name).string());
}

uint64_t CountFiles(const std::string& directory, const char* extension) {
    std::error_code error;
    uint64_t count = 0;
    for (std::filesystem::directory_iterator it(std::filesystem::path(directory), error), end;
         !error && it != end; it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        if (extension != nullptr && it->path().extension() != extension) continue;
        ++count;
    }
    return count;
}

void PrintUsage() {
    std::cout
        << "Usage: blackwall diagnose <package_dir> [options]\n"
        << "  Runs one bounded headless boot with the bring-up forensics armed\n"
        << "  (--boot-trace, BLACKWALL_AV_TRACE, BLACKWALL_SYNC_TRACE,\n"
        << "  BLACKWALL_THREAD_SAMPLE_MS, BLACKWALL_DXIL_DUMP_DIR, BLACKWALL_DRED),\n"
        << "  then writes one JSON document and one Markdown report derived from it.\n"
        << "  --timeout S     bounded boot length in seconds (default 120)\n"
        << "  --out DIR       artifact directory (default: a new directory under the temp dir)\n"
        << "  --warp          run the boot on WARP instead of the host adapter\n"
        << "  --sample-ms N   thread sample interval (default 1000)\n"
        << "  --frames N      frames the boot may run (default 1)\n"
        << "  --safe-mode     pass --safe-mode to the boot\n"
        << "  --profile PATH  pass --profile PATH to the boot (a title profile file)\n"
        << "  --package-drive L  pass --package-drive with one letter A-Z to the boot\n"
        << "  The bounded boot also writes boot-report.json beside the other artifacts;\n"
        << "  the report reads it as the crash classifier's preferred input.\n"
        << "Usage: blackwall diagnose --from-run DIR [--out DIR]\n"
        << "  Classifies a saved run directory offline instead of booting.\n";
}

bool ParsePositive(unsigned* out, const char* text, unsigned maximum) {
    if (text == nullptr) return false;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value == 0 || value > maximum) return false;
    *out = static_cast<unsigned>(value);
    return true;
}

#if defined(_WIN32)
BoundedBootOutcome RunDiagnoseBoot(const DiagnoseOptions& options,
                                   const std::string& log_path) {
    BoundedBootRequest request;
    request.executable = CurrentExecutablePath();
    request.args = BuildDiagnoseBootArgs(options);
    request.timeout_seconds = options.timeout_seconds;
    request.log_path = log_path;
    request.label = "diagnose";
    return RunBoundedBoot(request);
}
#endif

}  // namespace

int RunDiagnoseCommand(int argc, char** argv) {
    if (argc < 3) {
        PrintUsage();
        return 2;
    }

    // Issue #1200: the offline entry reads a saved run directory instead of
    // booting; the live path below is unchanged.
    if (std::string(argv[2]) == "--from-run") {
        return RunDiagnoseFromRunCommand(argc, argv);
    }

    // The package comes first; an option in that position is a mistake, not a
    // path to boot. `diagnose --help` prints usage and returns without booting.
    const std::string first = argv[2];
    if (first == "--help" || first == "-h") {
        PrintUsage();
        return 0;
    }
    if (!first.empty() && first[0] == '-') {
        std::cerr << "[diagnose] expected a package path before the options, got '" << first
                  << "'\n";
        PrintUsage();
        return 2;
    }

    DiagnoseOptions options;
    options.package = first;
    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--timeout" && i + 1 < argc) {
            if (!ParsePositive(&options.timeout_seconds, argv[++i], 3600)) {
                std::cerr << "[diagnose] --timeout needs a positive number of seconds\n";
                return 2;
            }
        } else if (arg == "--out" && i + 1 < argc) {
            options.output_dir = argv[++i];
        } else if (arg == "--sample-ms" && i + 1 < argc) {
            if (!ParsePositive(&options.sample_interval_ms, argv[++i], 60000)) {
                std::cerr << "[diagnose] --sample-ms needs a positive number\n";
                return 2;
            }
        } else if (arg == "--frames" && i + 1 < argc) {
            if (!ParsePositive(&options.frames, argv[++i], 100000)) {
                std::cerr << "[diagnose] --frames needs a positive number\n";
                return 2;
            }
        } else if (arg == "--safe-mode") {
            options.safe_mode = true;
        } else if (arg == "--profile") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "[diagnose] --profile needs a file path\n";
                return 2;
            }
            options.profile_path = argv[++i];
        } else if (arg == "--package-drive") {
            if (i + 1 >= argc) {
                std::cerr << "[diagnose] --package-drive needs one letter A-Z\n";
                return 2;
            }
            const char letter = ParsePackageDriveLetter(argv[++i]);
            if (letter == 0) {
                std::cerr << "[diagnose] --package-drive needs one letter A-Z, got '"
                          << argv[i] << "'\n";
                return 2;
            }
            options.package_drive.assign(1, letter);
        } else if (arg == "--warp") {
            options.prefer_warp = true;
        } else if (arg == "--gpu") {
            options.prefer_warp = false;
        } else if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        } else {
            std::cerr << "[diagnose] unknown option: " << arg << "\n";
            PrintUsage();
            return 2;
        }
    }

    if (options.output_dir.empty()) {
        std::error_code error;
        const std::filesystem::path temp = std::filesystem::temp_directory_path(error);
        options.output_dir = (error ? std::filesystem::path(".")
                                    : temp / ("blackwall-diagnose-" + LocalTimestampName()))
                                 .generic_string();
    }
    const std::filesystem::path out(options.output_dir);
    const std::string dxil_dir = (out / "dxil").generic_string();
    const std::string pso_dir = (out / "pso").generic_string();
    const std::string dump_dir = (out / "dumps").generic_string();
    const std::string log_path = (out / "boot.log").generic_string();
    const std::string json_path = (out / "diagnose.json").generic_string();
    const std::string markdown_path = (out / "diagnose.md").generic_string();
    // Issue #848: the bounded boot writes its own report beside the artifacts,
    // the input the classifier prefers over the log scrape.
    options.report_path = (out / "boot-report.json").generic_string();
    if (!EnsureDirectory(out.generic_string()) || !EnsureDirectory(dxil_dir) ||
        !EnsureDirectory(pso_dir) || !EnsureDirectory(dump_dir)) {
        std::cerr << "[diagnose] cannot create the artifact directory " << out.generic_string()
                  << "\n";
        return 1;
    }

    BootOutcome outcome;
    outcome.log_path = log_path;
#if defined(_WIN32)
    ArmForensicsEnvironment(dxil_dir, pso_dir, dump_dir, options.sample_interval_ms);
    outcome = RunDiagnoseBoot(options, log_path);
#else
    std::cerr << "[diagnose] the bounded boot needs Windows; the report module is portable\n";
#endif

    ArtifactSummary artifacts;
    artifacts.dxil_modules = CountFiles(dxil_dir, nullptr);
    artifacts.pso_states = CountFiles(pso_dir, nullptr);
    artifacts.minidumps = CountFiles(dump_dir, ".dmp");
    artifacts.crash_evidence = ReadNewestCrashEvidence(dump_dir);
    artifacts.boot_report = ReadWholeFile(options.report_path);
    // Issue #954: read the unclean-end marker the previous boot left, if the
    // switch names a directory; never fail the command for a missing marker.
    const std::string unclean_dir = runtime::UncleanEndDirFromEnvironment();
    if (!unclean_dir.empty()) {
        const std::string marker_path = runtime::UncleanEndMarkerPath(unclean_dir);
        std::error_code error;
        if (std::filesystem::exists(marker_path, error)) {
            artifacts.unclean_end_marker = ReadWholeFile(marker_path);
        }
    }

    const std::string log = ReadWholeFile(log_path);
    const DiagnoseReport report = BuildDiagnoseReport(log, options, outcome, artifacts);
    if (!WriteWholeFile(json_path, FormatDiagnoseJson(report)) ||
        !WriteWholeFile(markdown_path, FormatDiagnoseMarkdown(report))) {
        std::cerr << "[diagnose] cannot write the report under " << out.generic_string() << "\n";
        return 1;
    }

    std::cout << "[diagnose] artifacts: " << out.generic_string() << "\n"
              << "[diagnose] log: " << log_path << "\n"
              << "[diagnose] json: " << json_path << "\n"
              << "[diagnose] markdown: " << markdown_path << "\n"
              << "[diagnose] " << report.verdict << "\n";
    // The reports are written either way, but the command exits non-zero when
    // there was no boot to diagnose or the boot ended in failure: a timed-out
    // bound is the command working as intended, a zero exit is a clean boot.
    if (!outcome.ran) {
        std::cerr << "[diagnose] the boot never started\n";
        return 1;
    }
    if (!outcome.timed_out && outcome.exit_code != 0) {
        std::cerr << "[diagnose] the boot failed (exit code " << outcome.exit_code << ")\n";
        return 1;
    }
    return 0;
}

}  // namespace blackwall::diagnose
