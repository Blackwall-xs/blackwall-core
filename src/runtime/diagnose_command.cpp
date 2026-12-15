// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #422: the `blackwall diagnose <package>` command.
//
// One bounded headless boot, with the forensics this tree already carries armed
// from the environment, then the aggregation in `diagnose_report.cpp`. The
// process boundary is deliberate: the boot is allowed to fault, fast-fail or
// hang, and none of that may take the report down with it.

#include "blackwall/runtime/diagnose_report.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall::diagnose {
namespace {

bool EnsureDirectory(const std::string& path) {
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path), error);
    return !error;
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

std::string ReadWholeFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::string();
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

bool WriteWholeFile(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << text;
    out.put('\n');
    return out.good();
}

std::string TimestampName() {
#if defined(_WIN32)
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%04u%02u%02u-%02u%02u%02u",
                  static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
                  static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
                  static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond));
    return buffer;
#else
    return "now";
#endif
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
        << "  --frames N      frames the boot may run (default 1)\n";
}

bool ParsePositive(unsigned* out, const char* text, unsigned maximum) {
    if (text == nullptr) return false;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value == 0 || value > maximum) return false;
    *out = static_cast<unsigned>(value);
    return true;
}

void ArmEnvironment(const std::string& dxil_dir, const std::string& pso_dir,
                    const std::string& dump_dir, unsigned sample_interval_ms) {
#if defined(_WIN32)
    // The shims are separate DLLs with their own copy of the forensics code, so
    // the switches have to be in the child's environment before it starts.
    (void)_putenv_s("BLACKWALL_AV_TRACE", "1");
    (void)_putenv_s("BLACKWALL_SYNC_TRACE", "1");
    (void)_putenv_s("BLACKWALL_DRED", "1");
    const std::string sample = std::to_string(sample_interval_ms);
    (void)_putenv_s("BLACKWALL_THREAD_SAMPLE_MS", sample.c_str());
    (void)_putenv_s("BLACKWALL_DXIL_DUMP_DIR", dxil_dir.c_str());
    (void)_putenv_s("BLACKWALL_PSO_DUMP_DIR", pso_dir.c_str());
    (void)_putenv_s("BLACKWALL_MINIDUMP_DIR", dump_dir.c_str());
#else
    (void)dxil_dir;
    (void)pso_dir;
    (void)dump_dir;
    (void)sample_interval_ms;
#endif
}

#if defined(_WIN32)
std::string ExecutablePath() {
    char buffer[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= static_cast<DWORD>(MAX_PATH)) return "blackwall.exe";
    return buffer;
}

BootOutcome RunBoundedBoot(const DiagnoseOptions& options, const std::string& log_path) {
    BootOutcome outcome;
    outcome.log_path = log_path;

    const std::string command = "\"" + ExecutablePath() + "\" boot \"" + options.package +
                                "\" --headless --in-process " +
                                (options.prefer_warp ? "--warp" : "--gpu") +
                                " --boot-trace --import-routing --tls-slot0-redirect --trace"
                                " --frames " +
                                std::to_string(options.frames);

    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    const HANDLE log = CreateFileA(log_path.c_str(), GENERIC_WRITE | GENERIC_READ,
                                   FILE_SHARE_READ, &attributes, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) {
        std::cerr << "[diagnose] cannot create " << log_path << "\n";
        return outcome;
    }
    const HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nul;
    startup.hStdOutput = log;
    startup.hStdError = log;

    PROCESS_INFORMATION process{};
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');
    const BOOL started = CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    CloseHandle(nul);
    if (!started) {
        std::cerr << "[diagnose] could not start the boot (" << GetLastError() << ")\n";
        CloseHandle(log);
        return outcome;
    }
    outcome.ran = true;

    LARGE_INTEGER start{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&start);
    QueryPerformanceFrequency(&frequency);
    const DWORD timeout_ms = options.timeout_seconds * 1000u;
    const DWORD waited = WaitForSingleObject(process.hProcess, timeout_ms);
    if (waited == WAIT_TIMEOUT) {
        outcome.timed_out = true;
        TerminateProcess(process.hProcess, 0xDEADu);
        WaitForSingleObject(process.hProcess, 5000);
    } else if (waited == WAIT_FAILED) {
        outcome.timed_out = true;
        TerminateProcess(process.hProcess, 0xDEADu);
        WaitForSingleObject(process.hProcess, 5000);
    }
    LARGE_INTEGER finish{};
    QueryPerformanceCounter(&finish);
    if (frequency.QuadPart != 0) {
        outcome.wall_ms = static_cast<uint64_t>(
            (finish.QuadPart - start.QuadPart) * 1000LL / frequency.QuadPart);
    }
    DWORD exit_code = 0;
    if (GetExitCodeProcess(process.hProcess, &exit_code)) {
        outcome.exit_code = static_cast<int>(exit_code);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(log);
    return outcome;
}
#endif

}  // namespace

int RunDiagnoseCommand(int argc, char** argv) {
    if (argc < 3) {
        PrintUsage();
        return 2;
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
                                    : temp / ("blackwall-diagnose-" + TimestampName()))
                                 .generic_string();
    }
    const std::filesystem::path out(options.output_dir);
    const std::string dxil_dir = (out / "dxil").generic_string();
    const std::string pso_dir = (out / "pso").generic_string();
    const std::string dump_dir = (out / "dumps").generic_string();
    const std::string log_path = (out / "boot.log").generic_string();
    const std::string json_path = (out / "diagnose.json").generic_string();
    const std::string markdown_path = (out / "diagnose.md").generic_string();
    if (!EnsureDirectory(out.generic_string()) || !EnsureDirectory(dxil_dir) ||
        !EnsureDirectory(pso_dir) || !EnsureDirectory(dump_dir)) {
        std::cerr << "[diagnose] cannot create the artifact directory " << out.generic_string()
                  << "\n";
        return 1;
    }

    BootOutcome outcome;
    outcome.log_path = log_path;
#if defined(_WIN32)
    ArmEnvironment(dxil_dir, pso_dir, dump_dir, options.sample_interval_ms);
    outcome = RunBoundedBoot(options, log_path);
#else
    std::cerr << "[diagnose] the bounded boot needs Windows; the report module is portable\n";
#endif

    ArtifactSummary artifacts;
    artifacts.dxil_modules = CountFiles(dxil_dir, nullptr);
    artifacts.pso_states = CountFiles(pso_dir, nullptr);
    artifacts.minidumps = CountFiles(dump_dir, ".dmp");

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
