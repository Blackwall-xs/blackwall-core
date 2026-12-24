// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// `blackwall_bench` - the M1 + M2 + M3 harness as a command.
//
// It runs the synthetic workload on the adapters the host offers: the
// resolution ladder by default, or one of the ADR 0004 experiment arms when
// `--arm` names one. It prints the per-title report of docs/BENCHMARKS.md and
// optionally stores the same numbers as JSON. M3 judges the run against the
// title's Stage 4 targets and puts that verdict in the same report.
//
// No title, no package and no game data take part: what is measured is the
// runner's own frame loop and memory machinery on this host.
//
// Issue #650: `--from-frame-log PATH` skips the workload and builds the same
// report, verdict and exit codes from a run's frame log instead (a device-free
// read of docs/FRAME_LOG.md's records).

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
#include "blackwall/runtime/frame_log.h"

namespace {

// The store the synthetic frames allocate from. It is a ceiling and not an
// allocation: backing is created per cluster as the frames touch it. It is
// larger than M1's because an ADR 0004 arm puts a 64 MiB range and its staging
// copy in the store at the same time.
constexpr uint64_t kStoreCapacityBytes = 1024ull * 1024ull * 1024ull;

struct CliOptions {
    blackwall::bench::BenchOptions bench{};
    std::string title_id = "blackwall-synthetic";
    // Whether --title named one: a frame-log report with no --title is filed
    // under the generic frame-log id, not the synthetic profile id.
    bool has_title = false;
    std::string json_path;
    // A frame log to judge instead of the synthetic workload (issue #650).
    // `has_frame_log` is the flag's presence, not the path: an empty path from
    // `--from-frame-log ""` is a usage error and must not fall through to the
    // synthetic workload.
    std::string frame_log_path;
    bool has_frame_log = false;
    // M3: whether the run is judged by the Stage 4 gate, and whether the title's
    // thresholds count. The measured-per-title gate is always enforced; only the
    // thresholds are the caller's decision. Issue #1024: an --arm run is
    // arm-scoped by default and skips Stage 4 unless --require-targets opts in.
    bool evaluate_stage4 = true;
    bool require_targets = false;
    // A generic 30 fps or 60 fps budget tier selected with --budget-tier; it
    // wins over any title-id profile, including the synthetic one.
    bool has_budget_tier = false;
    blackwall::bench::Stage4BudgetTier budget_tier = blackwall::bench::Stage4BudgetTier::Fps30;
    // Issue #755: the VRAM band a budget tier's three memory and copy ceilings
    // come from when the host publishes no dedicated VRAM. With no band the
    // three rows stay measured and carry no ceiling.
    blackwall::bench::Stage4MemoryBand memory_band{};
};

void PrintUsage() {
    std::printf(
        "usage: blackwall_bench [options]\n"
        "\n"
        "  --frames N                 recorded frames per rung (default 120)\n"
        "  --warmup N                 frames run and discarded first (default 4)\n"
        "  --pages N                  64 KiB pages a frame's sample range covers (1-512,\n"
        "                             default 32; the ladder derives its own from the rung)\n"
        "  --title ID                 the title id the report is filed under\n"
        "  --from-frame-log PATH      judge a run's frame log instead of running the\n"
        "                             synthetic workload: the log's frame periods give\n"
        "                             the frame times and the rates, the metrics the log\n"
        "                             cannot carry are reported unmeasured and fail the\n"
        "                             measured-per-title gate (no adapter is opened)\n"
        "  --json PATH                also write the machine-readable report\n"
        "  --output-resolution WxH    the one output resolution (default 1920x1080)\n"
        "  --internal-resolutions LIST comma-separated WxH rungs, e.g. 1280x720,1920x1080,\n"
        "                             2560x1440 (default: the three-rung ladder)\n"
        "  --cache-mode MODE          cold or warm (default warm)\n"
        "  --arm NAME                 frame-loop (default) or one of the ADR 0004 arms:\n"
        "                             r1-rung2-vs-rung3, r2-rung3-faults, r3-rowmajor-sample.\n"
        "                             An arm run skips Stage 4 by default (arm-scoped);\n"
        "                             pass --require-targets to evaluate the full gate\n"
        "  --duration-s SEC           run each rung for this many seconds instead of --frames\n"
        "  --present-divisor N        one present per N rendered frames (default 1)\n"
        "  --present-delay-ms MS      delay added before each present (default 0)\n"
        "  --present-swapchain        present through a DXGI swap chain on a hidden window\n"
        "                             (default off: a present is the frame's own queue submit\n"
        "                             and fence wait, and present_path says queue-submit)\n"
        "  --no-stage4                skip the Stage 4 verdict and its gates\n"
        "  --require-targets          count the title's thresholds as a gate: the run fails\n"
        "                             when a measured metric is outside its target (default:\n"
        "                             the thresholds are reported and only the measured-per-\n"
        "                             title gate fails the run). On an --arm run this also\n"
        "                             opts into the full Stage 4 evaluation\n"
        "  --budget-tier ID           judge the run against a generic performance budget\n"
        "                             tier, 30fps or 60fps, instead of the title-id profile;\n"
        "                             an unknown or malformed id is refused (default: none)\n"
        "  --memory-band BAND         the VRAM band a budget tier's three memory and copy\n"
        "                             ceilings come from: under-4gib, 4to6gib, 6to10gib,\n"
        "                             10to16gib or 16gib-plus. Used only when no adapter\n"
        "                             publishes dedicated VRAM (default: none, the three\n"
        "                             rows stay measured and carry no ceiling)\n"
        "\n"
        "exit status: 0 the run and its gates passed, 1 the run failed, 2 the Stage 4 gate\n"
        "failed\n");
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

bool ParseSeconds(const char* text, double& out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    char* end = nullptr;
    const double value = std::strtod(text, &end);
    if (end == nullptr || *end != '\0' || value < 0.0) {
        return false;
    }
    out = value;
    return true;
}

bool ParseResolution(const std::string& text, blackwall::bench::Resolution& out) {
    const size_t cross = text.find('x');
    if (cross == std::string::npos || cross == 0 || cross + 1 >= text.size()) {
        return false;
    }
    const std::string width_text = text.substr(0, cross);
    const std::string height_text = text.substr(cross + 1);
    char* width_end = nullptr;
    char* height_end = nullptr;
    const unsigned long width = std::strtoul(width_text.c_str(), &width_end, 10);
    const unsigned long height = std::strtoul(height_text.c_str(), &height_end, 10);
    if (width_end == nullptr || *width_end != '\0' || height_end == nullptr ||
        *height_end != '\0') {
        return false;
    }
    if (width == 0 || height == 0) {
        return false;
    }
    out.width = static_cast<uint32_t>(width);
    out.height = static_cast<uint32_t>(height);
    return true;
}

bool ParseResolutionList(const char* text, std::vector<blackwall::bench::Resolution>& out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    std::vector<blackwall::bench::Resolution> rungs;
    const std::string all = text;
    size_t start = 0;
    while (start <= all.size()) {
        const size_t comma = all.find(',', start);
        const std::string item =
            comma == std::string::npos ? all.substr(start) : all.substr(start, comma - start);
        blackwall::bench::Resolution rung{};
        if (!ParseResolution(item, rung)) {
            return false;
        }
        rungs.push_back(rung);
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    if (rungs.empty()) {
        return false;
    }
    out = std::move(rungs);
    return true;
}

bool ParseCacheMode(const char* text, blackwall::bench::CacheMode& out) {
    const std::string mode = text != nullptr ? text : "";
    if (mode == "cold") {
        out = blackwall::bench::CacheMode::Cold;
        return true;
    }
    if (mode == "warm") {
        out = blackwall::bench::CacheMode::Warm;
        return true;
    }
    return false;
}

bool ParseArm(const char* text, blackwall::bench::Arm& out) {
    const std::string name = text != nullptr ? text : "";
    const blackwall::bench::Arm arms[] = {
        blackwall::bench::Arm::FrameLoop,
        blackwall::bench::Arm::R1Rung2VsRung3,
        blackwall::bench::Arm::R2Rung3Faults,
        blackwall::bench::Arm::R3RowmajorSample,
    };
    for (const blackwall::bench::Arm arm : arms) {
        if (name == blackwall::bench::ArmName(arm)) {
            out = arm;
            return true;
        }
    }
    return false;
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
            options.has_title = true;
        } else if (flag == "--json" && has_value) {
            options.json_path = argv[++index];
        } else if (flag == "--from-frame-log" && has_value) {
            options.frame_log_path = argv[++index];
            options.has_frame_log = true;
        } else if (flag == "--output-resolution" && has_value) {
            if (!ParseResolution(argv[++index], options.bench.output_resolution)) return false;
        } else if (flag == "--internal-resolutions" && has_value) {
            if (!ParseResolutionList(argv[++index], options.bench.internal_resolutions)) return false;
        } else if (flag == "--cache-mode" && has_value) {
            if (!ParseCacheMode(argv[++index], options.bench.cache_mode)) return false;
        } else if (flag == "--arm" && has_value) {
            if (!ParseArm(argv[++index], options.bench.arm)) return false;
        } else if (flag == "--duration-s" && has_value) {
            if (!ParseSeconds(argv[++index], options.bench.duration_seconds)) return false;
        } else if (flag == "--present-divisor" && has_value) {
            if (!ParseCount(argv[++index], options.bench.present_divisor)) return false;
        } else if (flag == "--present-delay-ms" && has_value) {
            if (!ParseSeconds(argv[++index], options.bench.present_delay_ms)) return false;
        } else if (flag == "--present-swapchain") {
            options.bench.present_swapchain = true;
        } else if (flag == "--no-stage4") {
            options.evaluate_stage4 = false;
        } else if (flag == "--require-targets") {
            options.require_targets = true;
        } else if (flag == "--budget-tier" && has_value) {
            const blackwall::Status parsed =
                blackwall::bench::ParseStage4BudgetTier(argv[++index], options.budget_tier);
            if (!parsed.ok()) {
                std::fprintf(stderr, "blackwall_bench: %s\n", parsed.message.c_str());
                return false;
            }
            options.has_budget_tier = true;
        } else if (flag == "--memory-band" && has_value) {
            const blackwall::Status parsed =
                blackwall::bench::ParseStage4MemoryBand(argv[++index], options.memory_band);
            if (!parsed.ok()) {
                std::fprintf(stderr, "blackwall_bench: %s\n", parsed.message.c_str());
                return false;
            }
        } else {
            std::fprintf(stderr, "blackwall_bench: unknown or incomplete argument: %s\n",
                         flag.c_str());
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
std::vector<std::string> DefaultNotes(const std::vector<blackwall::XMemAdapterMemoryInfo>& adapters,
                                      const blackwall::bench::BenchOptions& options) {
    std::vector<std::string> notes;
    notes.push_back(
        "Synthetic workload: the frame loop, the N4 page store and the D3D12 command lists the "
        "run recorded were measured; no title ran and no title data is in the report.");
    notes.push_back(
        "A staging copy is paid only where ADR 0004's rung names one, so copied bytes differ "
        "between a host that reads the identity pages in place and one that copies.");
    notes.push_back(
        "Rendered and presented fps are two recorders over two different timestamps; a skipped "
        "present is counted as a dropped present and a delayed one as a paced present.");
    notes.push_back(
        "Peak RSS and peak commit come from GetProcessMemoryInfo. The OS peaks are process "
        "lifetime; the observed peaks are the maxima this run itself sampled.");
    notes.push_back(
        "A ladder rung's range is one 64-bit RGBA target of its internal resolution, rounded up "
        "to whole 64 KiB pages and clamped to the harness's ceiling; the output resolution is "
        "one for every rung, and each rung renders into an ID3D12Resource of its own size before "
        "it is upscaled onto that one output target.");
    notes.push_back(
        std::string("Cache mode: ") + blackwall::bench::CacheModeName(options.cache_mode) +
        " - a cold run clears the translation cache before its recorded frames, a warm one "
        "keeps what its warm-up produced.");
    notes.push_back(
        "The ADR 0004 arms run the same range on rung 2 and rung 3 and compare the two, each "
        "side as its own D3D12 path. A rung the adapter cannot open falls back to rung 2, so two "
        "matching rung names mean the arm measured the same path twice; a path the adapter "
        "refused is named in that rung's gpu.fallback.");
    notes.push_back(
        std::string("Presents: ") +
        (options.present_swapchain
             ? std::string("the ladder presents through a DXGI swap chain on a hidden window.")
             : std::string("no swap chain was requested, so a present is the frame's own queue "
                           "submit and fence wait and present_path says queue-submit.")));
    if (adapters.empty()) {
        notes.push_back("No adapter was observable through DXGI on this host.");
    }
    return notes;
}

// Writes the readable report and, when the run asked for one, the JSON report,
// and answers the exit status the Stage 4 gate gives. Shared by the workload
// path and the frame-log path (issue #650): same forms, same gate, same codes.
int WriteReportsAndGateStatus(const blackwall::bench::TitleMeasurement& measurement,
                              const CliOptions& options) {
    std::string text;
    blackwall::Status written = blackwall::bench::WriteTitleText(measurement, text);
    if (!written.ok()) {
        std::fprintf(stderr, "blackwall_bench: the report was refused: %s\n",
                     written.message.c_str());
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

    // M3: the measured-per-title gate always counts, and the thresholds only when
    // the run asked for them. The report is written first, so a failed gate still
    // leaves the numbers it failed on.
    if (!measurement.stage4.Empty() && !blackwall::bench::Stage4Passed(measurement.stage4)) {
        std::fputs(blackwall::bench::Stage4FailureText(measurement.stage4).c_str(), stderr);
        return 2;
    }
    return 0;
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

    // Issue #650: a frame log is the whole measurement, so no adapter is
    // enumerated and no workload runs. The title id is an argument, or the
    // generic frame-log id judged against the generic profile or a tier.
    if (options.has_frame_log) {
        std::vector<blackwall::FrameLogSample> samples;
        std::string read_error;
        if (!blackwall::ReadFrameLogFile(options.frame_log_path, &samples, &read_error)) {
            std::fprintf(stderr, "blackwall_bench: frame log '%s' was not read: %s\n",
                         options.frame_log_path.c_str(), read_error.c_str());
            return 1;
        }
        const std::string title_id =
            options.has_title ? options.title_id
                              : std::string(blackwall::bench::kFrameLogReportTitleId);
        // A frame log opens no adapter, so the band option is the only band a
        // budget tier can take its three cost ceilings from.
        const blackwall::bench::Stage4Targets targets =
            options.has_budget_tier
                ? blackwall::bench::Stage4BudgetTierTargets(title_id, options.budget_tier,
                                                            options.memory_band)
                : blackwall::bench::DefaultStage4Targets(title_id);
        blackwall::bench::TitleMeasurement measurement =
            blackwall::bench::Stage4ReportFromFrameLog(samples, title_id, targets,
                                                       options.require_targets);
        measurement.build = BuildDescription();
        measurement.build_identity = blackwall::CurrentBuildIdentity();
        // --no-stage4 skips the verdict (and so its gate) on a frame log too.
        if (!options.evaluate_stage4) {
            measurement.stage4 = blackwall::bench::Stage4Verdict{};
        }
        return WriteReportsAndGateStatus(measurement, options);
    }

    const std::vector<blackwall::XMemAdapterMemoryInfo> adapters =
        blackwall::bench::EnumerateAdapters();
    blackwall::bench::TitleMeasurement measurement{};
    measurement.title_id = options.title_id;
    measurement.build = BuildDescription();
    measurement.build_identity = blackwall::CurrentBuildIdentity();
    measurement.host = HostDescription();
    measurement.arms = {blackwall::bench::ArmName(options.bench.arm)};
    measurement.notes = DefaultNotes(adapters, options.bench);
    const bool arm_mode = options.bench.arm != blackwall::bench::Arm::FrameLoop;
    // Issue #1024: RunArm leaves the ladder rungs and GPU-time row unpopulated,
    // so a default arm run would fail the full measured-per-title gate with
    // exit 2. Keep arm runs arm-scoped unless the caller explicitly asks for
    // the title thresholds (which opts into the full Stage 4 evaluation).
    const bool evaluate_stage4 =
        options.evaluate_stage4 && (!arm_mode || options.require_targets);
    if (evaluate_stage4) {
        measurement.notes.push_back(
            "Stage 4 is measured per title: the stage 4 block says which metrics were measured and "
            "where each stands against this title's targets. A metric with no reading is reported "
            "as such and fails the measured-per-title gate; thresholds are only a gate when the "
            "run asks for one with --require-targets.");
    } else if (arm_mode && options.evaluate_stage4 && !options.require_targets) {
        measurement.notes.push_back(
            "Arm runs are arm-scoped by default: Stage 4 is skipped unless --require-targets "
            "is passed.");
    }

    if (!arm_mode) {
        for (const blackwall::XMemAdapterMemoryInfo& adapter : adapters) {
            blackwall::XMemRuntime runtime(kStoreCapacityBytes);
            const blackwall::Status initialized = runtime.Initialize(adapter);
            if (!initialized.ok()) {
                std::fprintf(stderr, "blackwall_bench: adapter '%s' was not initialized: %s\n",
                             adapter.description.c_str(), initialized.message.c_str());
                return 1;
            }
            blackwall::bench::AdapterMeasurement measured{};
            const blackwall::Status ran =
                blackwall::bench::RunResolutionLadder(runtime, options.bench, measured);
            if (!ran.ok()) {
                std::fprintf(stderr, "blackwall_bench: the ladder on '%s' failed: %s\n",
                             adapter.description.c_str(), ran.message.c_str());
                return 1;
            }
            measurement.adapters.push_back(std::move(measured));
        }
    } else {
        // An arm is a comparison on one host, so it runs on one adapter: the
        // first discrete one when the host offers one, else the first observed.
        const blackwall::XMemAdapterMemoryInfo* chosen = nullptr;
        for (const blackwall::XMemAdapterMemoryInfo& adapter : adapters) {
            if (chosen == nullptr) {
                chosen = &adapter;
            }
            if (blackwall::ClassifyXMemAdapter(adapter) == blackwall::XMemAdapterClass::Discrete) {
                chosen = &adapter;
                break;
            }
        }
        if (chosen == nullptr) {
            std::fprintf(stderr, "blackwall_bench: no adapter was observable for the arm\n");
            return 1;
        }
        blackwall::XMemRuntime runtime(kStoreCapacityBytes);
        const blackwall::Status initialized = runtime.Initialize(*chosen);
        if (!initialized.ok()) {
            std::fprintf(stderr, "blackwall_bench: adapter '%s' was not initialized: %s\n",
                         chosen->description.c_str(), initialized.message.c_str());
            return 1;
        }
        blackwall::bench::ArmMeasurement arm{};
        const blackwall::Status ran = blackwall::bench::RunArm(runtime, options.bench, arm);
        if (!ran.ok()) {
            std::fprintf(stderr, "blackwall_bench: arm '%s' failed: %s\n",
                         blackwall::bench::ArmName(options.bench.arm), ran.message.c_str());
            return 1;
        }

        // The adapter row carries the arm's candidate rung, so the report still
        // has one adapter measurement to be about.
        blackwall::bench::AdapterMeasurement measured{};
        measured.description = runtime.Adapter().description;
        measured.adapter_class = runtime.HeapPlan().adapter_class;
        measured.heap_plan = runtime.HeapPlan().name != nullptr ? runtime.HeapPlan().name : "";
        measured.needs_staging_copy = runtime.HeapPlan().needs_staging_copy;
        measured.dedicated_video_memory = runtime.Adapter().dedicated_video_memory;
        measured.shared_system_memory = runtime.Adapter().shared_system_memory;
        measured.output_resolution = options.bench.output_resolution;
        measured.cache_mode = blackwall::bench::CacheModeName(options.bench.cache_mode);
        measured.source = blackwall::bench::kReportSourceWorkload;
        blackwall::bench::FillAdapterHostIdentity(measured);
        if (!arm.rungs.empty()) {
            const blackwall::bench::ArmRungMeasurement& candidate = arm.rungs.back();
            measured.r2_rung = candidate.rung;
            measured.frame_time = candidate.frame_time;
            measured.page_ops = candidate.page_ops;
            measured.copies = candidate.copies;
            measured.rendered = candidate.rendered;
            measured.presented = candidate.presented;
            measured.memory = candidate.memory;
            measured.cache = candidate.cache;
        }
        measurement.adapters.push_back(std::move(measured));
        measurement.arm_results.push_back(std::move(arm));
    }

    // M3: Stage 4 is measured per title, so the verdict is taken before either
    // writer runs and travels in the report itself. The profile is the title's
    // own; the thresholds count only when the caller asked for them.
    if (evaluate_stage4) {
        // An explicit budget tier is the acceptance bar even for the synthetic
        // title id: selecting a tier never needs the synthetic ladder profile.
        // Issue #755: a tier's three cost ceilings come from the narrowest band
        // among the adapters that publish dedicated VRAM, else from the band
        // option when none publishes one, else no band.
        const blackwall::bench::Stage4MemoryBand band =
            blackwall::bench::Stage4MemoryBandForMeasurement(measurement, options.memory_band);
        const blackwall::bench::Stage4Targets targets =
            options.has_budget_tier
                ? blackwall::bench::Stage4BudgetTierTargets(options.title_id,
                                                            options.budget_tier, band)
                : blackwall::bench::DefaultStage4Targets(options.title_id);
        measurement.stage4 =
            blackwall::bench::EvaluateStage4(measurement, targets, options.require_targets);
    }

    return WriteReportsAndGateStatus(measurement, options);
}
