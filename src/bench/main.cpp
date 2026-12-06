// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// `blackwall_bench` - the M1 harness as a command.
//
// It runs the synthetic workload once per adapter the host offers and prints
// the per-title report of docs/BENCHMARKS.md, optionally storing the same
// numbers as JSON. No title, no package and no game data take part: what is
// measured is the runner's own frame loop and memory machinery on this host.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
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

#include "blackwall/bench/benchmark.h"

namespace {

// The store the synthetic frames allocate from. It is a ceiling and not an
// allocation: backing is created per cluster as the frames touch it.
constexpr uint64_t kStoreCapacityBytes = 256ull * 1024ull * 1024ull;

struct CliOptions {
    blackwall::bench::BenchOptions bench{};
    std::string title_id = "blackwall-synthetic";
    std::string json_path;
};

void PrintUsage() {
    std::printf(
        "usage: blackwall_bench [--frames N] [--warmup N] [--pages N]\n"
        "                       [--title ID] [--json PATH]\n"
        "\n"
        "  --frames N   recorded frames per adapter (default 120)\n"
        "  --warmup N   frames run and discarded first (default 4)\n"
        "  --pages N    64 KiB pages a frame's sample range covers (1-32, default 32)\n"
        "  --title ID   the title id the report is filed under\n"
        "  --json PATH  also write the machine-readable report\n");
}

bool ParseCount(const char* text, uint64_t& out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == nullptr || *end != '\0') {
        return false;
    }
    out = static_cast<uint64_t>(value);
    return true;
}

// Returns false when the arguments do not parse; *ok_to_run says whether the
// caller should carry on (a usage request is not a failure).
bool ParseArguments(int argc, char** argv, CliOptions& options, bool& ok_to_run) {
    ok_to_run = true;
    for (int index = 1; index < argc; ++index) {
        const std::string flag = argv[index] != nullptr ? argv[index] : "";
        if (flag == "--help" || flag == "-h") {
            PrintUsage();
            ok_to_run = false;
            return true;
        }
        const bool has_value = index + 1 < argc;
        if (flag == "--frames" && has_value) {
            if (!ParseCount(argv[++index], options.bench.frames)) return false;
        } else if (flag == "--warmup" && has_value) {
            if (!ParseCount(argv[++index], options.bench.warmup_frames)) return false;
        } else if (flag == "--pages" && has_value) {
            if (!ParseCount(argv[++index], options.bench.pages_per_frame)) return false;
        } else if (flag == "--title" && has_value) {
            options.title_id = argv[++index];
        } else if (flag == "--json" && has_value) {
            options.json_path = argv[++index];
        } else {
            std::fprintf(stderr, "blackwall_bench: unknown or incomplete argument: %s\n", flag.c_str());
            return false;
        }
    }
    return true;
}

std::string HostDescription() {
    std::string host = "unknown host";
#if defined(_WIN32)
    std::string cpus;
    std::string memory_mib;
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    cpus = std::to_string(system.dwNumberOfProcessors);
    if (GlobalMemoryStatusEx(&memory)) {
        memory_mib = std::to_string(memory.ullTotalPhys / (1024ull * 1024ull));
    }
    host = "windows / " + (cpus.empty() ? std::string("?") : cpus) + " logical cpus";
    if (!memory_mib.empty()) {
        host += " / " + memory_mib + " MiB ram";
    }
#else
    host = "posix / " + std::to_string(std::thread::hardware_concurrency()) + " logical cpus";
#endif
    return host;
}

std::string BuildDescription() {
    std::string build = std::string("blackwall ") + BLACKWALL_VERSION_STRING;
#if defined(NDEBUG)
    build += " (release)";
#else
    build += " (debug)";
#endif
    return build;
}

// What a reader of the report has to know about it, in the report itself.
std::vector<std::string> DefaultNotes(const std::vector<blackwall::XMemAdapterMemoryInfo>& adapters) {
    std::vector<std::string> notes;
    notes.push_back(
        "Synthetic workload: the frame loop and the N4 page store were measured; no title ran and "
        "no GPU frame was submitted.");
    notes.push_back(
        "A staging copy is paid only where ADR 0004's rung names one, so copied bytes differ "
        "between a host that reads the identity pages in place and one that copies.");
    notes.push_back(
        "A frame takes reserve, commit, unmap and release; page map and scatter costs are "
        "exercised by the N4 mapping tests, not by this workload.");
    if (adapters.empty()) {
        notes.push_back("No adapter was observable through DXGI on this host.");
    }
    return notes;
}

}  // namespace

int main(int argc, char** argv) {
    CliOptions options;
    bool ok_to_run = true;
    if (!ParseArguments(argc, argv, options, ok_to_run)) {
        PrintUsage();
        return 1;
    }
    if (!ok_to_run) {
        return 0;
    }

    const std::vector<blackwall::XMemAdapterMemoryInfo> adapters = blackwall::bench::EnumerateAdapters();
    blackwall::bench::TitleMeasurement measurement{};
    measurement.title_id = options.title_id;
    measurement.build = BuildDescription();
    measurement.host = HostDescription();
    measurement.arms = {blackwall::bench::ArmName(blackwall::bench::Arm::FrameLoop)};
    measurement.notes = DefaultNotes(adapters);

    for (const blackwall::XMemAdapterMemoryInfo& adapter : adapters) {
        blackwall::XMemRuntime runtime(kStoreCapacityBytes);
        const blackwall::Status initialized = runtime.Initialize(adapter);
        if (!initialized.ok()) {
            std::fprintf(stderr, "blackwall_bench: adapter '%s' was not initialized: %s\n",
                         adapter.description.c_str(), initialized.message.c_str());
            return 1;
        }
        blackwall::bench::AdapterMeasurement measured{};
        const blackwall::Status ran = blackwall::bench::RunSyntheticBenchmark(runtime, options.bench, measured);
        if (!ran.ok()) {
            std::fprintf(stderr, "blackwall_bench: the run on '%s' failed: %s\n",
                         adapter.description.c_str(), ran.message.c_str());
            return 1;
        }
        measurement.adapters.push_back(std::move(measured));
    }

    std::string text;
    blackwall::Status written = blackwall::bench::WriteTitleText(measurement, text);
    if (!written.ok()) {
        std::fprintf(stderr, "blackwall_bench: the report was refused: %s\n", written.message.c_str());
        return 1;
    }
    std::fputs(text.c_str(), stdout);

    if (!options.json_path.empty()) {
        std::string json;
        written = blackwall::bench::WriteTitleJson(measurement, json);
        if (!written.ok()) {
            std::fprintf(stderr, "blackwall_bench: the JSON report was refused: %s\n",
                         written.message.c_str());
            return 1;
        }
        std::ofstream file(options.json_path, std::ios::binary | std::ios::trunc);
        if (!file) {
            std::fprintf(stderr, "blackwall_bench: cannot write %s\n", options.json_path.c_str());
            return 1;
        }
        file << json;
        if (!file) {
            std::fprintf(stderr, "blackwall_bench: %s was not written completely\n",
                         options.json_path.c_str());
            return 1;
        }
    }
    return 0;
}
