// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/emulator.h"

#include "blackwall/core/thread_placement.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/loader/pe_mapper.h"
#include "blackwall/runtime/av_trace.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/boot_status.h"
#include "blackwall/runtime/bringup_watchdog.h"
#include "blackwall/runtime/thread_sampler.h"
#include "blackwall/runtime/guest_breakpoints.h"
#include "blackwall/runtime/guest_reg_probe.h"
#include "blackwall/runtime/console_reservation.h"
#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/frame_log_session.h"
#include "blackwall/gpu/warm_manifest.h"
#include "blackwall/runtime/seh_call.h"
#include "blackwall/runtime/device_lost_trap.h"
#include "blackwall/runtime/driver_cache_trim.h"
#include "blackwall/runtime/spare_heap_trim.h"
#include "blackwall/runtime/child_run_state.h"
#include "blackwall/runtime/frame_log.h"
#include "blackwall/runtime/frame_stall_watchdog.h"
#include "blackwall/runtime/timer_resolution.h"
#include "blackwall/runtime/virtual_drive.h"
#include "blackwall/runtime/xmem_alloc_hooks.h"
#include "blackwall/runtime/safe_mode.h"
#include "blackwall/runtime/title_profile.h"
#include "blackwall/runtime/unclean_end_marker.h"
#include "blackwall/runtime/ecoqos.h"
#include "blackwall/audio/av_sync_live.h"
#include "blackwall/input/input_evidence.h"
#include "blackwall/runtime/save_evidence.h"
#include "blackwall/runtime/run_evidence.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall {

namespace {

std::string FindGameConfigInDir(const std::string& package_dir) {
    const std::filesystem::path dir(package_dir);
    for (const char* candidate : {"MicrosoftGame.Config", "MicrosoftGame.config"}) {
        const auto p = dir / candidate;
        if (std::filesystem::exists(p)) {
            return p.string();
        }
    }
    return {};
}

// Issue #569: set when the device-lost trap hears a removal message during a
// boot. Cleared at the start of every BootPackage call.
std::atomic<bool> g_device_lost_observed{false};

#if defined(_WIN32)
// Issue #569: the frame counts the present schedule holds. The shim is a DLL
// with its own copy of the core library, so its counters are reachable only
// through the query it exports; the runner asks the module already loaded
// into this process. No module (the child path, or a guest that made no
// device) leaves the counts zero.
runtime::BootFrameCounts QueryShimFrameCounts() {
    runtime::BootFrameCounts counts;
    HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (shim == nullptr) return counts;
    using QueryPacingStatsFn = int32_t (*)(D3D12XBOX_PRESENT_PACING_STATS*);
    const QueryPacingStatsFn query = reinterpret_cast<QueryPacingStatsFn>(
        GetProcAddress(shim, "D3D12XboxGetPresentPacingStats"));
    if (query == nullptr) return counts;
    D3D12XBOX_PRESENT_PACING_STATS stats{};
    if (query(&stats) != 0) return counts;
    counts.presented = stats.FramesPresented;
    counts.refused = stats.FramesRefused;
    counts.missed = stats.MissedFrames;
    counts.late = stats.LateFrames;
    return counts;
}

// Issue #834: the maximum-frames cap counters the shim present path holds.
// The shim is a DLL with its own copy of the counters, so the runner asks the
// loaded module through its exported query. No module (the child path, or a
// guest that never loaded the shim) leaves the counters zero.
uint64_t QueryShimFrameCapStops() {
    HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (shim == nullptr) return 0;
    using QueryFrameCapFn = int32_t (*)(D3D12XBOX_FRAME_CAP_STATS*);
    const QueryFrameCapFn query = reinterpret_cast<QueryFrameCapFn>(
        GetProcAddress(shim, "D3D12XboxGetFrameCapStats"));
    if (query == nullptr) return 0;
    D3D12XBOX_FRAME_CAP_STATS stats{};
    if (query(&stats) != 0) return 0;
    return stats.MaxFramesStops;
}

// Issue #834 review: the whole cap counter block, for the in-process stop
// monitor. The query only reads atomics once the present path has cached the
// limit, so it is safe to call from the monitor while the guest runs.
bool QueryShimFrameCapStats(D3D12XBOX_FRAME_CAP_STATS* out_stats) {
    if (out_stats == nullptr) return false;
    HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (shim == nullptr) return false;
    using QueryFrameCapFn = int32_t (*)(D3D12XBOX_FRAME_CAP_STATS*);
    const QueryFrameCapFn query = reinterpret_cast<QueryFrameCapFn>(
        GetProcAddress(shim, "D3D12XboxGetFrameCapStats"));
    if (query == nullptr) return false;
    D3D12XBOX_FRAME_CAP_STATS stats{};
    if (query(&stats) != 0) return false;
    *out_stats = stats;
    return true;
}

// Mirrors the shim's blackwall switch parse: a plain decimal above zero arms
// the cap. Used only to decide whether the in-process stop monitor starts.
bool FrameCapArmedInEnvironment() {
    const char* value = std::getenv("BLACKWALL_MAX_FRAMES");
    if (value == nullptr || value[0] == '\0') return false;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(value, &end, 10);
    return end != value && *end == '\0' && parsed > 0 && parsed <= 0xFFFFFFFFull;
}

// Issue #1110: the class B device-removal stop switch. Exact 1 only, the same
// spelling the shim reads. It shares the frame-cap guest-thread handshake and
// the in-process stop monitor, so a removal stop on a title-created presenting
// thread is observed through D3D12XboxGetFrameCapStats the same way.
bool DeviceRemovalStopArmedInEnvironment() {
    const char* value = std::getenv("BLACKWALL_STOP_ON_DEVICE_REMOVAL");
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

// True when a stop the shim raises at the present boundary needs the in-process
// monitor: the frame cap or the first device removal.
bool CleanStopMonitorArmedInEnvironment() {
    return FrameCapArmedInEnvironment() || DeviceRemovalStopArmedInEnvironment();
}

// Issue #1070: release every device the run left open (and the COM-held shim
// state that hangs off it) while d3d10warp.dll and the rest of the host
// graphics stack are still loaded and the Windows loader lock is not held.
// The shim's DLL_PROCESS_DETACH leaks anything still left rather than releasing
// D3D12 COM objects under the loader lock, where the host WARP driver's own
// teardown can fault. No module loaded leaves this a no-op.
void ShutdownD3D12Shim() {
    HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (shim == nullptr) return;
    using ShutdownD3D12ShimFn = void(BLACKWALL_GDK_CALLBACK*)();
    const ShutdownD3D12ShimFn shutdown = reinterpret_cast<ShutdownD3D12ShimFn>(
        GetProcAddress(shim, "BlackwallShutdownD3D12Shim"));
    if (shutdown != nullptr) shutdown();
}
#endif

#if defined(_WIN32)
// F73: the device-lost trap's consumer. Runs on the thread that printed the
// debug message, inside the exception dispatch, so the only safe output is
// the raw WriteFile path: no CRT stdio lock, no allocation, no further debug
// output (the callback must not call OutputDebugString back).
void OnDeviceLostDebugMessage(const char* message, uint32_t thread_id,
                              const blackwall::runtime::StackFrameRecord* frames,
                              unsigned frame_count, bool truncated,
                              void* /*user*/) {
    namespace rt = blackwall::runtime;
    g_device_lost_observed.store(true, std::memory_order_release);
    // Issue #744: record the first device loss and its fault line process-wide,
    // so the run evidence session in whichever module finishes writes it. Inert
    // while the evidence writer is unset.
    char fault_line[160];
    std::snprintf(fault_line, sizeof(fault_line), "device lost trap: %s",
                  message ? message : "");
    NoteRunEvidenceDeviceLost(fault_line);
    char header[256];
    const int header_len =
        std::snprintf(header, sizeof(header),
                      "[Blackwall][device-lost] thread %u: %s\n",
                      static_cast<unsigned>(thread_id), message ? message : "");
    if (header_len > 0) {
        rt::WriteRawHandle(rt::RawStderrHandle(), header,
                           static_cast<size_t>(header_len));
    }
    char stack_text[2048];
    const size_t stack_bytes =
        rt::FormatThreadStackText(thread_id, frames, frame_count, truncated,
                                  stack_text, sizeof(stack_text));
    if (stack_bytes > 0) {
        rt::WriteRawHandle(rt::RawStderrHandle(), stack_text, stack_bytes);
    }
}
#endif  // _WIN32

// One line for the readiness counter: where the gate ended up, how long the
// wait was, and how much input was held or lost on the way. Printed only when
// the N6 switch is on.
void ReportReadiness(const ReadinessGate* gate) {
    if (gate == nullptr) {
        return;
    }
    const ReadinessSnapshot snapshot = gate->Snapshot();
    std::cout << "[Blackwall][readiness] summary state=" << ReadinessStateName(snapshot.state)
              << " ready_reached=" << (snapshot.ready_reached ? "yes" : "no")
              << " frames_to_ready=" << snapshot.counters.frames_to_ready
              << " ms_to_ready=";
    {
        char ms[32] = {};
        std::snprintf(ms, sizeof(ms), "%.3f", snapshot.counters.ms_to_ready);
        std::cout << ms;
    }
    std::cout << " peak_held=" << snapshot.counters.peak_held
              << " held_offers=" << snapshot.counters.held_offers
              << " refused_offers=" << snapshot.counters.refused_offers
              << " dropped_offers=" << snapshot.counters.dropped_offers
              << " released_events=" << snapshot.counters.released_events;
    if (!snapshot.faulted_subsystem.empty()) {
        std::cout << " subsystem=" << snapshot.faulted_subsystem;
    }
    std::cout << std::endl;
}

}  // namespace

Emulator::Emulator(EmulatorConfig config) : config_(std::move(config)) {}

Status Emulator::InspectPackage(const std::string& package_dir,
                                PackageInspectionReport& out_report) const {
    out_report = PackageInspectionReport{};
    const std::string cfg_path = FindGameConfigInDir(package_dir);
    if (cfg_path.empty()) {
        return Status::Error(StatusCode::NotFound,
                             "MicrosoftGame.Config not found in package directory: " + package_dir);
    }

    Status st = LoadGameConfigFile(cfg_path, out_report.config);
    if (!st.ok()) {
        return st;
    }

    const GameExecutableEntry* exe = out_report.config.PrimaryExecutable();
    if (!exe) {
        return Status::Error(StatusCode::ParseError, "No primary executable in MicrosoftGame.Config");
    }

    const std::filesystem::path exe_path = std::filesystem::path(package_dir) / exe->name;
    if (!std::filesystem::exists(exe_path)) {
        return Status::Error(StatusCode::NotFound, "Package executable missing: " + exe_path.string());
    }
    out_report.executable_path = exe_path.string();

    return InspectPeFile(out_report.executable_path, redirects_, out_report.main_pe);
}

Status Emulator::BootPackage(const std::string& package_dir) {
    last_boot_tls_slot0_sites_ = 0;
    last_boot_routing_ = ImportRoutingSummary{};
    last_boot_package_drive_ = PackageDriveBootRecord{};
    last_boot_safe_mode_ = false;
    // Issue #569 (review B2): resolve the four boot-mode switches before the
    // early boot-error returns below, so a boot that fails inspection, on a
    // non-native package or in XMem init still reports the mode the caller
    // asked for. The title profile is not loaded yet at this point, so this
    // pass resolves the explicit overrides, the process environment and the
    // default, the sources available before a package has been inspected; the
    // full resolution runs again once the profile is loaded.
    const BootModeSettings requested_mode =
        ResolveBootModeSettings(config_, blackwall::TitleProfile{});
    last_boot_mode_ = requested_mode;
    // Issue #569: the boot-wide report. It starts as BootError so an early
    // return leaves that class, and the guard below writes it once on every
    // path that returns; a guest fault never returns and is written by the
    // armed crash observer instead.
    last_boot_report_ = runtime::MakeBootReport(config_, requested_mode);
    last_boot_report_status_ = Status::Ok();
    g_device_lost_observed.store(false, std::memory_order_release);
    // Issue #837: clear the first-removal record for a new boot so a removal
    // left by an earlier BootPackage call in this process cannot leak in.
    gpu::ResetDeviceRemovalState();
    // Issue #1207: clear the swapchain outcome record for the same reason.
    gpu::ResetSwapchainOutcome();

    // Issue #1015: drop any live run-evidence session an earlier in-process
    // boot armed so this boot's switches re-arm a fresh session instead of
    // keeping the first boot's for the life of the process. A session that
    // observed frames and was never finished writes its fallback record here.
    ResetRunEvidenceSession();

    // Issue #1237: a fresh boot starts in the boot phase; each stage timer
    // moves the phase the pre-first-frame window status shows.
    runtime::SetBootStatusPhase(runtime::BootStatusPhase::Boot);
    // Issue #1208: a fresh boot starts with no stage mark so an earlier
    // in-process boot's last stage never leaks into this report.
    SetBootTraceStage("");

    // Issue #1015: one atomic latch coordinates the two terminating paths (the
    // frame-stall watchdog hook and the off-thread frame-cap monitor) and the
    // normal teardown: only the thread that flips it from false to true writes
    // the boot report, flushes the evidence and ends the process.
    std::atomic<bool> process_exit_claim{false};
    const auto claim_process_exit = [&process_exit_claim]() {
        bool expected = false;
        return process_exit_claim.compare_exchange_strong(expected, true,
                                                          std::memory_order_acq_rel);
    };
    (void)claim_process_exit;
    // Issue #1207: folds the swapchain outcome the shim published into the
    // report; a run that never attempted a swapchain leaves the member absent.
    const auto collect_swapchain_outcome = [&]() {
        gpu::SwapchainOutcomeFixed chain;
        gpu::ReadSwapchainOutcomeFixed(&chain);
        if (!chain.readable || !chain.attempted) return;
        runtime::BootSwapchainOutcome outcome;
        outcome.present = true;
        outcome.created = chain.created;
        outcome.result = gpu::SwapchainCreateOutcomeToken(chain.result);
        outcome.width = chain.width;
        outcome.height = chain.height;
        outcome.format = chain.format;
        outcome.present_attempted = chain.present_attempted;
        runtime::ApplyBootSwapchainOutcome(&last_boot_report_, outcome);
    };

#if defined(_WIN32)
    // Issue #1015: the native entry path changes the working directory to the
    // package root for the guest. Put the caller's directory back on every
    // return and error path so a later in-process step starts where it was.
    struct CurrentDirectoryGuard {
        std::string saved;
        bool captured = false;
        CurrentDirectoryGuard() {
            const DWORD needed = GetCurrentDirectoryA(0, nullptr);
            if (needed > 0) {
                std::string buffer(needed, '\0');
                const DWORD copied = GetCurrentDirectoryA(needed, buffer.data());
                if (copied > 0 && copied < needed) {
                    buffer.resize(copied);
                    saved = std::move(buffer);
                    captured = true;
                }
            }
        }
        ~CurrentDirectoryGuard() {
            if (captured) SetCurrentDirectoryA(saved.c_str());
        }
    } current_directory_guard;
#endif

    // Issue #836: the opt-in run evidence directory (`--run-dir DIR`). With the
    // switch unset nothing is created and the boot is the one it was before.
    // With it set, the directory is created before the boot report guard so the
    // boot report lands under its builder name and the run's other artifacts are
    // armed into that directory for the duration of the boot.
    std::string run_dir_error;
    std::string run_dir_explicit_report;
    bool run_dir_ready = false;
    // Issue #1015: resolve the boot report path in a local and never mutate the
    // caller's config_.report_path, so a second BootPackage with the same config
    // resolves its own path and the caller keeps what it passed in.
    std::string boot_report_path = config_.report_path;
    if (!config_.run_dir.empty()) {
        if (!PrepareRunEvidenceDirectory(config_.run_dir, &run_dir_error)) {
            std::cerr << "[Blackwall][run-evidence-dir] directory not created: "
                      << run_dir_error << "\n";
        } else {
            run_dir_ready = true;
            const std::string run_boot_report =
                RunEvidenceDirectoryPath(config_.run_dir, kRunEvidenceBootReportFile);
            if (boot_report_path.empty() || boot_report_path == "-") {
                boot_report_path = run_boot_report;
            } else if (boot_report_path != run_boot_report) {
                run_dir_explicit_report = boot_report_path;
            }
        }
    }

    // Issue #759: read the unclean-end marker a previous run may have left in
    // the documented marker directory. It is reported once in this boot's
    // report and, when it came from a run that was not already a safe-mode run,
    // arms this boot's one-time safe-mode retry. With the directory switch
    // unset nothing is read and the boot is the one it was before.
    const std::string unclean_end_dir = runtime::UncleanEndDirFromEnvironment();
    bool arm_safe_mode_retry = false;
    if (!unclean_end_dir.empty()) {
        const runtime::UncleanEndMarkerRead stale =
            runtime::ReadUncleanEndMarker(unclean_end_dir);
        if (stale.found) {
            last_boot_report_.unclean_end.marker_found = true;
            last_boot_report_.unclean_end.boot_id = stale.boot_id;
            last_boot_report_.unclean_end.started_unix_ms = stale.started_unix_ms;
            if (stale.valid && !stale.safe_mode) {
                arm_safe_mode_retry = true;
                last_boot_report_.unclean_end.safe_mode_retry_armed = true;
            }
            std::cout << "[Blackwall][unclean-end] previous run ended abnormally boot_id="
                      << (stale.valid ? stale.boot_id : std::string("unknown"))
                      << " started_unix_ms=" << stale.started_unix_ms
                      << " safe_mode_retry=" << (arm_safe_mode_retry ? "armed" : "skipped");
            if (!stale.valid) {
                std::cout << " reason=" << stale.error;
            }
            std::cout << std::endl;
        }
    }

    using BootClock = std::chrono::steady_clock;
    struct StageTimer {
        runtime::BootReport* report = nullptr;
        const char* stage = nullptr;
        BootClock::time_point started = BootClock::now();
        bool stopped = false;
        StageTimer(runtime::BootReport* r, const char* s)
            : report(r), stage(s), started(BootClock::now()) {
            runtime::SetBootStatusPhase(runtime::BootStatusPhaseFromName(s));
            // Issue #1208: the stage reached is the mark the report carries if
            // the boot leaves before the next stage starts.
            if (report != nullptr && stage != nullptr) report->last_stage = stage;
            SetBootTraceStage(s);
        }
        void Stop() {
            if (stopped) return;
            stopped = true;
            if (report == nullptr || stage == nullptr) return;
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     BootClock::now() - started)
                                     .count();
            report->stages.push_back({stage, static_cast<uint64_t>(elapsed < 0 ? 0 : elapsed)});
        }
        ~StageTimer() { Stop(); }
    };
    struct BootReportGuard {
        bool wanted = false;
        bool written = false;
        std::string path;
        runtime::BootReport* report = nullptr;
        Status* status = nullptr;
        void Finish() {
            if (!wanted || written || report == nullptr || status == nullptr) return;
            written = true;
            // Issue #1208: the live mark is the most recent stage the run
            // reached, including the shim's first state and first present.
            const std::string live_stage = CurrentBootTraceStage();
            if (!live_stage.empty()) report->last_stage = live_stage;
            runtime::DisarmBootReportForFault();
            *status = runtime::WriteBootReportJson(path, *report);
            if (!status->ok()) {
                std::cerr << "[Blackwall][boot-report] Boot report not written: "
                          << status->message << "\n";
            }
        }
        ~BootReportGuard() { Finish(); }
    };
    // Issue #836: writes run.json and memory.json at every boot return path
    // (after the input and save evidence guards have written their documents),
    // writes the boot report into the run directory when an explicit --report
    // path took the boot report guard, and logs the named audio skip reason.
    // Issue #923: constructed before the AV-sync guard below, so the AV-sync
    // guard's destructor writes the audio document before this guard runs and
    // counts the artifacts.
    // Issue #935: while the boot runs, a bounded timer samples process memory
    // at the live accumulator's cadence (kRunEvidenceMemorySampleIntervalUs)
    // into the constant-memory growth tracker, so the memory document states a
    // growth object with drift, verdict and window duration when at least two
    // samples exist. The timer is stopped and joined before the document is
    // written; a boot with fewer than two samples keeps the single-sample
    // document shape.
    struct RunEvidenceDirectoryGuard {
        bool armed = false;
        bool finished = false;
        std::string directory;
        std::string explicit_report_path;
        std::string title_id;
        uint64_t budget_bytes = 0;
        uint64_t dedicated_video_memory_bytes = 0;
        bool first_memory_sampled = false;
        MemoryTelemetry first_memory;
        runtime::BootReport* report = nullptr;
        bool memory_sampler_started = false;
        std::thread memory_sampler_thread;
        std::mutex memory_sampler_mutex;
        std::condition_variable memory_sampler_cv;
        bool memory_sampler_stop = false;
        MemoryGrowthTracker memory_growth;
        bool growth_sample_seen = false;
        std::chrono::steady_clock::time_point first_growth_sample_time;
        std::chrono::steady_clock::time_point last_growth_sample_time;
        uint64_t observed_peak_rss_bytes = 0;
        uint64_t observed_peak_commit_bytes = 0;
        uint64_t observed_peak_tracked_gpu_bytes = 0;

        void RecordGrowthSample(const MemoryTelemetry& telemetry) {
            MemoryGrowthSample sample;
            sample.rss_bytes = telemetry.rss_bytes;
            sample.commit_bytes = telemetry.commit_bytes;
            sample.tracked_gpu_bytes = telemetry.tracked_gpu_bytes;
            memory_growth.Record(sample);
            const auto now = std::chrono::steady_clock::now();
            if (!growth_sample_seen) {
                growth_sample_seen = true;
                first_growth_sample_time = now;
            }
            last_growth_sample_time = now;
            const auto max_u64 = [](uint64_t a, uint64_t b) { return a > b ? a : b; };
            observed_peak_rss_bytes =
                max_u64(observed_peak_rss_bytes, max_u64(telemetry.rss_bytes,
                                                         telemetry.peak_rss_bytes));
            observed_peak_commit_bytes =
                max_u64(observed_peak_commit_bytes,
                        max_u64(telemetry.commit_bytes, telemetry.peak_commit_bytes));
            observed_peak_tracked_gpu_bytes =
                max_u64(observed_peak_tracked_gpu_bytes, telemetry.tracked_gpu_bytes);
        }

        void MemorySamplerLoop() {
            for (;;) {
                {
                    std::unique_lock<std::mutex> lock(memory_sampler_mutex);
                    if (memory_sampler_cv.wait_for(
                            lock, std::chrono::microseconds(kRunEvidenceMemorySampleIntervalUs),
                            [this]() { return memory_sampler_stop; })) {
                        return;
                    }
                }
                RecordGrowthSample(SampleMemoryTelemetry());
            }
        }

        void StartMemorySampler() {
            if (!armed || memory_sampler_started) return;
            memory_sampler_started = true;
            RecordGrowthSample(first_memory_sampled ? first_memory
                                                    : SampleMemoryTelemetry());
            memory_sampler_thread = std::thread([this]() { MemorySamplerLoop(); });
        }

        void StopMemorySampler() {
            if (!memory_sampler_started) return;
            {
                std::lock_guard<std::mutex> lock(memory_sampler_mutex);
                memory_sampler_stop = true;
            }
            memory_sampler_cv.notify_all();
            if (memory_sampler_thread.joinable()) memory_sampler_thread.join();
        }

        void Finish() {
            if (!armed || finished) return;
            finished = true;
            StopMemorySampler();
            if (!title_id.empty()) {
                std::string error;
                if (!WriteRunEvidenceRunManifest(directory, title_id, &error)) {
                    std::cerr << "[Blackwall][run-evidence-dir] run.json not written: "
                              << error << "\n";
                }
            } else {
                std::cout << "[Blackwall][run-evidence-dir] skipped run.json "
                             "reason=no-title-id"
                          << std::endl;
            }
            if (!explicit_report_path.empty() && report != nullptr) {
                const Status boot_status = runtime::WriteBootReportJson(
                    RunEvidenceDirectoryPath(directory, kRunEvidenceBootReportFile), *report);
                if (!boot_status.ok()) {
                    std::cerr << "[Blackwall][run-evidence-dir] boot-report.json not written: "
                              << boot_status.message << "\n";
                }
            }
            MemoryTelemetry telemetry = SampleMemoryTelemetry();
            RecordGrowthSample(telemetry);
            const auto max_u64 = [](uint64_t a, uint64_t b) { return a > b ? a : b; };
            if (first_memory_sampled) {
                telemetry.peak_rss_bytes =
                    max_u64(max_u64(telemetry.peak_rss_bytes, first_memory.rss_bytes),
                            telemetry.rss_bytes);
                telemetry.peak_commit_bytes =
                    max_u64(max_u64(telemetry.peak_commit_bytes, first_memory.commit_bytes),
                            telemetry.commit_bytes);
                telemetry.peak_tracked_gpu_bytes =
                    max_u64(telemetry.peak_tracked_gpu_bytes, first_memory.tracked_gpu_bytes);
            }
            telemetry.peak_rss_bytes =
                max_u64(telemetry.peak_rss_bytes, observed_peak_rss_bytes);
            telemetry.peak_commit_bytes =
                max_u64(telemetry.peak_commit_bytes, observed_peak_commit_bytes);
            // Issue #1015: report the true peak tracked GPU bytes in the peak
            // member instead of overwriting the instantaneous reading with it.
            telemetry.peak_tracked_gpu_bytes =
                max_u64(max_u64(telemetry.peak_tracked_gpu_bytes, telemetry.tracked_gpu_bytes),
                        observed_peak_tracked_gpu_bytes);
            const MemoryGrowthReport growth = memory_growth.Report();
            RunEvidenceMemoryGrowth growth_document;
            const bool has_growth = growth.samples >= 2;
            if (has_growth) {
                growth_document.samples = growth.samples;
                growth_document.growth_detected = growth.growth_detected;
                growth_document.rss_drift_bytes = growth.rss.drift_bytes;
                growth_document.commit_drift_bytes = growth.commit.drift_bytes;
                growth_document.gpu_drift_bytes = growth.tracked_gpu.drift_bytes;
                if (growth_sample_seen && last_growth_sample_time > first_growth_sample_time) {
                    growth_document.window_seconds =
                        std::chrono::duration<double>(last_growth_sample_time -
                                                      first_growth_sample_time)
                            .count();
                }
            }
            std::string error;
            if (!WriteRunEvidenceMemoryJson(directory, telemetry, budget_bytes,
                                            dedicated_video_memory_bytes,
                                            has_growth ? &growth_document : nullptr, &error)) {
                std::cerr << "[Blackwall][run-evidence-dir] memory.json not written: "
                          << error << "\n";
            }
            const bool audio_document = std::filesystem::exists(
                RunEvidenceDirectoryPath(directory, kRunEvidenceAvSyncFile));
            if (!audio_document) {
                std::cout << "[Blackwall][run-evidence-dir] skipped av-sync.json reason="
                          << kRunEvidenceAudioAbsentReason
                          << " (criterion: audio_present)" << std::endl;
            } else {
                std::cout << "[Blackwall][run-evidence-dir] av-sync.json present" << std::endl;
            }
            const char* files[] = {kRunEvidenceRunFile,       kRunEvidenceBootReportFile,
                                   kRunEvidenceFrameLogFile,  kRunEvidenceInputFile,
                                   kRunEvidenceSaveFile,      kRunEvidenceMemoryFile,
                                   kRunEvidenceAvSyncFile};
            int present = 0;
            for (const char* file : files) {
                std::error_code ec;
                if (std::filesystem::exists(RunEvidenceDirectoryPath(directory, file), ec) &&
                    !ec) {
                    ++present;
                }
            }
            std::cout << "[Blackwall][run-evidence-dir] artifacts=" << present << "/7"
                      << std::endl;
        }
        ~RunEvidenceDirectoryGuard() { Finish(); }
    };
    RunEvidenceDirectoryGuard run_evidence_dir_guard;
    run_evidence_dir_guard.armed = run_dir_ready;
    run_evidence_dir_guard.directory = config_.run_dir;
    run_evidence_dir_guard.explicit_report_path = run_dir_explicit_report;
    run_evidence_dir_guard.report = &last_boot_report_;

    // Constructed after the run-directory guard, so the boot report lands before
    // the run-directory guard finishes and counts the artifacts.
    BootReportGuard boot_report_guard;
    boot_report_guard.wanted = !boot_report_path.empty() && boot_report_path != "-";
    boot_report_guard.path = boot_report_path;
    boot_report_guard.report = &last_boot_report_;
    boot_report_guard.status = &last_boot_report_status_;

    PackageInspectionReport report;
    Status st = Status::Ok();
    {
        StageTimer inspect_stage(&last_boot_report_, "inspect");
        st = InspectPackage(package_dir, report);
        if (!st.ok()) {
            return st;
        }
    }
    run_evidence_dir_guard.title_id = report.config.title_id;

    StageTimer prepare_stage(&last_boot_report_, "prepare");
    if (!report.config.IsNativeScarlett()) {
        return Status::Error(StatusCode::UnsupportedFormat,
                             "Package is not a native XboxGen9/Scarlett Game Core target");
    }

    // N6: the readiness gate is a switch that is off (--readiness-gate). With
    // the switch off no gate exists, so input is never held, never refused and
    // nothing is logged; the run is byte-identical to one before this task.
    // With it on the gate starts `cold` and the code that builds the pipeline
    // (N3/V1) moves it along the edges of ReadinessTransitionAllowed(), which
    // is what makes boot-to-ready measurable instead of guessed.
    if (config_.enable_readiness_gate) {
        readiness_ = std::make_unique<ReadinessGate>(config_, ReadinessClock{},
                                                     [](const std::string& line) {
                                                         std::cout << line << std::endl;
                                                     });
        std::cout << "[Blackwall][readiness] gate=armed state="
                  << ReadinessStateName(readiness_->state())
                  << " queue_capacity=" << ReadinessGate::kDefaultCapacity << std::endl;
    }

    // Whatever path the run leaves by, the readiness counter is reported once.
    struct ReadinessReportGuard {
        const ReadinessGate* gate;
        ~ReadinessReportGuard() { ReportReadiness(gate); }
    } readiness_report_guard{readiness_.get()};
    (void)readiness_report_guard;

    // Issue #407: execution-speed throttling is off by default so the power
    // policy cannot starve the render or audio threads, and timer resolution
    // is respected independently so mixer timers are not silently throttled.
    // The BLACKWALL_DISABLE_ECOQOS=0 opt-out restores the host's throttling.
    std::cout << runtime::ConfigurePowerThrottlingFromEnvironment() << std::endl;

#if defined(_WIN32)
    auto set_env = [](const char* key, const char* value) {
        SetEnvironmentVariableA(key, value);
        _putenv_s(key, value);
    };
    // Issue #847: publish the mapping engine switch to the shims, so the guest
    // XMem allocator routes every guest allocation through the range policy on
    // rungs 1 and 2 whenever the engine is on. A "0" when the switch is off
    // leaves the shim path unchanged.
    set_env("BLACKWALL_XMEM_MAPPING", config_.enable_xmem_mapping ? "1" : "0");
#endif

    // N4: the mapping engine is a switch that is off (--xmem-mapping). When it
    // is off the runtime is never built: no store, no adapter query, no log.
    if (config_.enable_xmem_mapping) {
        // Issue #1014: point at the process-wide runtime the shims use, so the
        // runner does not build a second, isolated mapping engine beside them.
        xmem_ = &SharedXMemRuntime();
        const XMemAdapterMemoryInfo adapter_info = QueryXMemAdapterMemoryInfo();
        const Status xmem_status = xmem_->Initialize(adapter_info);
        if (!xmem_status.ok()) {
            xmem_ = nullptr;
            return xmem_status;
        }
        std::cout << "[Blackwall][xmem] mode=" << XMemVirtualAllocator::MappingModeName()
                  << " adapter=" << (adapter_info.description.empty() ? "unknown" : adapter_info.description)
                  << " class=" << XMemAdapterClassName(xmem_->HeapPlan().adapter_class)
                  << " heap=" << xmem_->HeapPlan().name
                  << " staging=" << (xmem_->HeapPlan().needs_staging_copy ? "yes" : "no")
                  // ADR 0004: the heap plan is one per adapter, the rung is one
                  // per range, so the plan alone no longer describes the cost.
                  << " rungs=per-range-adr0004" << std::endl;
    }

#if defined(_WIN32)
    // Inject HLE shim directory at the front of PATH so guest imports of
    // d3d12_xs.dll, xg_xs.dll, AcpHal.dll, xgameruntime.dll, etc. resolve to Blackwall shims.
    std::string shim_dir = config_.shim_directory;
    if (shim_dir.empty()) {
        char exe_buf[MAX_PATH] = {};
        if (GetModuleFileNameA(nullptr, exe_buf, MAX_PATH) > 0) {
            shim_dir = std::filesystem::path(exe_buf).parent_path().string();
        }
    }

    // Issue #618: the exit class the run evidence writer states. The present
    // pacer runs in the shim module, which links its own copy of the writer and
    // finalizes when that module unloads, so the runner states the real class
    // in the process environment before the shim unloads. An empty value means
    // the runner has not stated one (the writer then records `unknown`, never
    // `clean` on its own). With --evidence-out unset nothing is published.
    auto publish_evidence_exit_class = [&](const char* exit_class) {
        if (!config_.evidence_out_path.empty()) {
            set_env(kRunEvidenceExitClassSwitchName, exit_class);
        }
    };
    // Issue #925: a terminating path flushes the live evidence session with
    // the exit class it states, the frame count it observed and one memory
    // sample taken here, because the process ends before the runner entry
    // point can finish the session. With --evidence-out unset it does nothing.
    auto flush_evidence_exit = [&](const char* exit_class, uint64_t frames_presented,
                                   const char* fault = nullptr, bool device_lost = false) {
        if (config_.evidence_out_path.empty()) {
            return;
        }
        RunEvidenceExitFlush observation;
        observation.exit_class = exit_class;
        observation.observed_frames_presented = frames_presented;
        observation.has_memory_sample = true;
        observation.memory_sample = SampleMemoryTelemetry();
        observation.device_lost =
            device_lost || g_device_lost_observed.load(std::memory_order_acquire);
        if (fault != nullptr) {
            observation.fault = fault;
        }
        (void)FlushRunEvidenceOnExit(observation);
    };

    if (!shim_dir.empty()) {
        std::string new_path = shim_dir;
        const char* cur_path = std::getenv("PATH");
        if (cur_path && *cur_path) {
            new_path += ";";
            new_path += cur_path;
        }
        set_env("PATH", new_path.c_str());
    }

    set_env("BLACKWALL_PREFER_WARP", config_.prefer_warp ? "1" : "0");
    set_env("BLACKWALL_TRACE", config_.trace ? "1" : "0");
    set_env("BLACKWALL_BOOT_TRACE", config_.boot_trace ? "1" : "0");
    set_env("BLACKWALL_STATS", config_.stats ? "1" : "0");
    set_env("BLACKWALL_FCAP", std::to_string(config_.fps_cap).c_str());
    if (!report.config.title_id.empty()) {
        set_env("BLACKWALL_TITLE_ID", report.config.title_id.c_str());
    }
    // Issue #618: the run evidence writer switches, published only when the
    // run asked for a record. With no path set none of them is touched and the
    // run writes no record.
    if (!config_.evidence_out_path.empty()) {
        set_env("BLACKWALL_EVIDENCE_OUT", config_.evidence_out_path.c_str());
        if (!config_.evidence_tier.empty()) {
            set_env("BLACKWALL_EVIDENCE_TIER", config_.evidence_tier.c_str());
        }
        if (!config_.evidence_memory_budget_bytes.empty()) {
            set_env("BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES",
                    config_.evidence_memory_budget_bytes.c_str());
        }
        // Issue #582: the live record's memory budget band follows the
        // selected adapter's dedicated VRAM. A run that asks for WARP has no
        // dedicated VRAM and states 0, which selects the lowest band. The
        // shim refines this from the adapter it creates the device on before
        // the first present, so a hardware fallback is still measured.
        const XMemAdapterMemoryInfo evidence_adapter =
            config_.prefer_warp ? XMemAdapterMemoryInfo{} : QueryXMemAdapterMemoryInfo();
        set_env(kRunEvidenceDedicatedVramSwitchName,
                std::to_string(evidence_adapter.dedicated_video_memory).c_str());
        // No exit class yet: a stale value inherited from the caller's
        // environment must not leak into this run's record, and a child guest
        // process inherits the empty value.
        set_env(kRunEvidenceExitClassSwitchName, "");
        // Issue #744: clear the process-wide device-lost flag and fault line
        // for this boot before the trap is installed or the guest starts. With
        // the writer unset the page is never mapped.
        ResetRunEvidenceDeviceLost();
    }
    // Issue #836: the memory document's band follows the selected adapter's
    // dedicated VRAM, and the first memory sample anchors the run's peak. A
    // run that asked for WARP has no dedicated VRAM and states 0.
    if (run_dir_ready) {
        const XMemAdapterMemoryInfo run_dir_adapter =
            config_.prefer_warp ? XMemAdapterMemoryInfo{} : QueryXMemAdapterMemoryInfo();
        run_evidence_dir_guard.dedicated_video_memory_bytes =
            run_dir_adapter.dedicated_video_memory;
        uint64_t explicit_budget = 0;
        if (!config_.evidence_memory_budget_bytes.empty()) {
            explicit_budget =
                std::strtoull(config_.evidence_memory_budget_bytes.c_str(), nullptr, 10);
        }
        run_evidence_dir_guard.budget_bytes = explicit_budget;
        run_evidence_dir_guard.first_memory = SampleMemoryTelemetry();
        run_evidence_dir_guard.first_memory_sampled = true;
        run_evidence_dir_guard.StartMemorySampler();
    }

    // M141: load the optional per-title profile (CLI --profile path, else the
    // default profiles/<title_id>.json) and publish any field the process
    // environment does not already set. CLI set_env calls below still win.
    blackwall::TitleProfile profile;
    blackwall::Status profile_status;
    if (!config_.profile_path.has_value()) {
        profile_status = blackwall::LoadTitleProfileForTitleId(report.config.title_id, profile);
    } else {
        profile_status = blackwall::LoadTitleProfile(*config_.profile_path, profile);
    }
    // Issue #588: a profile the schema refuses (an unknown version, an unknown
    // key, a duplicate key or a bad value) refuses the boot with the parser's
    // own message instead of being silently dropped.
    if (!profile_status.ok()) {
        return Status::Error(profile_status.code,
                             "title profile rejected: " + profile_status.message);
    }
    // Issue #563 (review N1): the profile publication and the mode publication
    // below write the four mode variables for the shims and the child path.
    // Snapshot the caller's values first and put them back when the boot
    // returns, so a second BootPackage in the same process resolves from its
    // own config, environment and profile instead of the previous boot's.
    struct BootModeEnvironmentGuard {
        struct Saved {
            const char* name;
            bool present;
            std::string value;
        };
        // Issue #621 adds the package drive letter the boot resolved, so a
        // second BootPackage in the same process resolves from its own config,
        // environment and profile again.
        std::vector<Saved> saved;
        BootModeEnvironmentGuard() {
            // Issue #588: the safe-mode state variable and every switch a
            // safe-mode run turns off join the guarded set, so a second boot in
            // the same process resolves from its own config and environment.
            saved.push_back({"BLACKWALL_HEADLESS", false, {}});
            saved.push_back({"BLACKWALL_IN_PROCESS", false, {}});
            saved.push_back({"BLACKWALL_IMPORT_ROUTING", false, {}});
            saved.push_back({"BLACKWALL_TLS_SLOT0_REDIRECT", false, {}});
            saved.push_back({"BLACKWALL_PACKAGE_DRIVE", false, {}});
            // Issue #1155: the resolved warm cache directory is published for
            // one boot and the caller's value is restored when the boot returns.
            saved.push_back({"BLACKWALL_PIPELINE_BOOK", false, {}});
            // Issue #836: the run evidence directory arms the frame log, input
            // and save evidence producers for one boot and restores them here.
            saved.push_back({blackwall::kFrameLogSwitchName, false, {}});
            saved.push_back({blackwall::kFrameLogPathName, false, {}});
            // Issue #649: the internal session metadata transport variable is
            // published for one boot and restored here, so a later boot in the
            // same process never inherits an earlier run's session line.
            saved.push_back({blackwall::kFrameLogSessionEnvName, false, {}});
            saved.push_back({blackwall::input::kInputEvidenceSwitchName, false, {}});
            saved.push_back({blackwall::save_evidence::kSaveEvidenceSwitchName, false, {}});
            // Issue #923: the run directory arms the live AV-sync producer
            // into av-sync.json for one boot and restores the caller's value.
            // Issue #924: the audio evidence fold switch is armed beside it
            // for a live --evidence-out record and restored here too.
            saved.push_back({blackwall::audio::kAvSyncEvidenceSwitchName, false, {}});
            saved.push_back({blackwall::kRunEvidenceAudioEvidenceSwitchName, false, {}});
            saved.push_back({blackwall::kSafeModeEnvSwitchName, false, {}});
            saved.push_back({blackwall::kSafeModeRetryEnvSwitchName, false, {}});
            saved.push_back({blackwall::kSoftCpuSetSwitchName.data(), false, {}});
            saved.push_back({blackwall::kTaskGraphJoinWakeSwitchName.data(), false, {}});
            for (const char* name : blackwall::SafeModeDisabledSwitches()) {
                saved.push_back({name, false, {}});
            }
            // Issue #750: the console-parity class B profile keys publish to
            // their switches, so those switches are restored after the boot too
            // and a second boot resolves from its own profile.
            for (const blackwall::ClassBProfileKey& key : blackwall::ClassBProfileKeys()) {
                saved.push_back({key.env_switch, false, {}});
            }
            for (Saved& entry : saved) {
                const char* value = std::getenv(entry.name);
                entry.present = value != nullptr;
                entry.value = value != nullptr ? value : "";
            }
        }
        ~BootModeEnvironmentGuard() {
            for (const Saved& entry : saved) {
                if (entry.present) {
                    SetEnvironmentVariableA(entry.name, entry.value.c_str());
                    _putenv_s(entry.name, entry.value.c_str());
                } else {
                    SetEnvironmentVariableA(entry.name, nullptr);
                    _putenv_s(entry.name, "");
                }
            }
        }
    } boot_mode_environment_guard;
    (void)boot_mode_environment_guard;

    // Issue #836: arm the run evidence directory's existing producers into the
    // directory under the builder's exact artifact names. The boot-mode guard
    // above snapshotted the caller's values before this point and puts them
    // back when the boot returns. With no run directory the variables are
    // untouched.
    if (run_dir_ready) {
        const std::string input_path =
            RunEvidenceDirectoryPath(config_.run_dir, kRunEvidenceInputFile);
        const std::string save_path =
            RunEvidenceDirectoryPath(config_.run_dir, kRunEvidenceSaveFile);
        const std::string frame_log_path =
            RunEvidenceDirectoryPath(config_.run_dir, kRunEvidenceFrameLogFile);
        set_env(blackwall::input::kInputEvidenceSwitchName, input_path.c_str());
        set_env(blackwall::save_evidence::kSaveEvidenceSwitchName, save_path.c_str());
        set_env(blackwall::kFrameLogSwitchName, "1");
        set_env(blackwall::kFrameLogPathName, frame_log_path.c_str());
        // Issue #923: arm the live AV-sync producer into the directory unless
        // the caller named its own path, which wins and is left untouched.
        (void)blackwall::PublishRunEvidenceAvSyncPath(config_.run_dir);
    }

    // Issue #924: a live evidence record armed by --evidence-out derives the
    // sibling artifact paths beside the record (name.av-sync.json,
    // name.input.json, name.save.json) when the caller named none, and arms the
    // AV-sync producer, audio fold, input and save evidence switches to them
    // for this boot. The boot-mode guard above snapshotted those switches
    // before this point and restores them when the boot returns, so a second
    // boot in the same process never inherits the derived paths. An explicit
    // caller value wins and is written instead of the derived sibling.
    if (!config_.evidence_out_path.empty()) {
        (void)blackwall::PublishRunEvidenceSiblingPaths(config_.evidence_out_path);
    }

    // Issue #759: arm the one-time safe-mode retry before the safe-mode state
    // resolves. The environment guard above restores the flag when the boot
    // returns, so an arm never leaks into the caller's environment.
    if (arm_safe_mode_retry) blackwall::PublishSafeModeRetryArm(true);

    blackwall::PublishProfileEnvironment(profile);
    // Issue #1155: resolve the warm cache and pipeline book directory from the
    // caller's environment, the profile cache_dir key or the run directory,
    // publishing BLACKWALL_PIPELINE_BOOK only when the caller set no value.
    (void)blackwall::PublishWarmCacheDirectory(profile, config_.run_dir);

    // Issue #588: resolve the safe-mode switch with the documented precedence
    // (explicit CLI override > environment > profile key > off) and publish
    // the state plus the disabled mechanism switches before the shim or the
    // guest can read them.
    const bool safe_mode = blackwall::ResolveSafeMode(config_, profile);
    last_boot_safe_mode_ = safe_mode;
    blackwall::PublishSafeModeEnvironment(safe_mode);
    if (safe_mode) {
        std::fprintf(stdout, "[Blackwall][safe-mode] on disabled=%zu\n",
                     blackwall::SafeModeDisabledSwitches().size());
    }

    // Issue #759: the retry flag is consumed once the boot has resolved, so one
    // boot is one retry. The marker written here records the state this run
    // resolved: a stale marker whose run already ran in safe mode arms no
    // further retry, and a clean exit deletes it.
    if (arm_safe_mode_retry) blackwall::PublishSafeModeRetryArm(false);
    struct UncleanEndGuard {
        std::string dir;
        mutable bool cleared = false;
        void Clear(const char* why) const {
            if (dir.empty() || cleared) return;
            cleared = true;
            const Status clear_status = runtime::ClearUncleanEndMarker(dir);
            if (!clear_status.ok()) {
                std::cerr << "[Blackwall][unclean-end] marker not deleted on " << why << ": "
                          << clear_status.message << "\n";
            }
        }
    } unclean_end_guard;
    unclean_end_guard.dir = unclean_end_dir;
    if (!unclean_end_dir.empty()) {
        const runtime::UncleanEndMarker marker = runtime::MakeUncleanEndMarker(safe_mode);
        const Status marker_status = runtime::WriteUncleanEndMarker(unclean_end_dir, marker);
        if (!marker_status.ok()) {
            std::cerr << "[Blackwall][unclean-end] marker not written: " << marker_status.message
                      << "\n";
        }
    }

    // Issue #563: resolve the named interactive boot mode. Explicit overrides
    // win over environment, environment over profile, profile over the default.
    const BootModeSettings boot_mode = ResolveBootModeSettings(config_, profile);
    last_boot_mode_ = boot_mode;
    const bool in_process = boot_mode.in_process;
    const bool import_routing = boot_mode.import_routing;
    const bool tls_slot0_redirect = boot_mode.tls_slot0_redirect;
    set_env("BLACKWALL_HEADLESS", boot_mode.headless ? "1" : "0");
    set_env("BLACKWALL_IN_PROCESS", in_process ? "1" : "0");
    set_env("BLACKWALL_IMPORT_ROUTING", import_routing ? "1" : "0");
    set_env("BLACKWALL_TLS_SLOT0_REDIRECT", tls_slot0_redirect ? "1" : "0");

    // Issue #649: hand the frame-log session metadata to the writer once, at
    // boot, after every switch the profile, safe mode and boot mode publish
    // and before the guest can close frame 0 (FrameLogWriter::FromEnvironment
    // consumes the metadata on the first present). The publish below encodes
    // the line into the internal BLACKWALL_FRAME_LOG_SESSION environment
    // variable, which the d3d12_xs shim module and a child process both read,
    // as well as the in-module store; the writer is reached before the
    // CreateProcessA child spawn further down, so the child inherits the
    // variable with the rest of the runner environment. The line is written
    // right after the version header, before frame 0.
    //   * build_id: the configure-time commit, with -dirty when dirty.
    //   * adapter: the device probe description, or "unknown" when the probe
    //     names none. The description is the adapter, not a title or a path.
    //   * resolution: the runner holds no render target size at boot; the guest
    //     creates its swap chain later and config_.render_width/render_height
    //     are set by no flag or profile key. Unset is recorded as "unknown"
    //     rather than guessing a size the run does not use.
    //   * target_fps: the effective BLACKWALL_FCAP value this boot published,
    //     the same value the present pacer reads; 0 when no fixed rate.
    //   * switches: BLACKWALL_FRAME_LOG with its effective value (1 when the
    //     run is armed, directly or through --run-dir) followed by every
    //     cache-affecting warm-manifest switch in effect, joined with ','.
    //   * session_start_utc: the system clock as ISO-8601 UTC.
    // The gate is off by default. With the switch off no probe and no scan run
    // and nothing is handed in, so the boot is byte-identical to one without
    // the session line.
    blackwall::FrameLogSessionBootInput session_input;
    if (config_.enable_frame_log_session) {
        const XMemAdapterMemoryInfo adapter_info = QueryXMemAdapterMemoryInfo();
        const char* frame_cap = std::getenv("BLACKWALL_FCAP");
        const char* frame_log_switch = std::getenv(blackwall::kFrameLogSwitchName);
        session_input.build_id = blackwall::SessionBuildId();
        session_input.adapter = adapter_info.description;
        session_input.frame_cap = frame_cap != nullptr ? frame_cap : "";
        session_input.frame_log_switch = frame_log_switch != nullptr ? frame_log_switch : "";
        for (const blackwall::gpu::WarmEnvSwitchClass& entry :
             blackwall::gpu::WarmEnvSwitchClassifications()) {
            if (entry.cache_class != blackwall::gpu::WarmEnvCacheClass::kCacheAffecting) continue;
            const char* value = std::getenv(entry.name);
            if (value == nullptr || value[0] == '\0') continue;
            session_input.cache_affecting_switches.push_back(std::string(entry.name) + "=" + value);
        }
        session_input.session_start_utc = blackwall::SessionStartUtc();
    }
    blackwall::PublishBootSessionMetadata(config_.enable_frame_log_session, session_input);

    // Issue #646: a child-process run reserves nothing in the parent. When the
    // entry step could not see the resolved mode (for example a title profile
    // key turned in-process off), whatever it reserved is given back before the
    // child process is created. With no reservation armed this is a no-op.
    // Issue #588: the entry step also cannot see a profile-only safe_mode, so a
    // reservation made before the profile was loaded is released here once safe
    // mode resolves on.
    if (!in_process || safe_mode) {
        blackwall::runtime::ReleaseAllConsoleRanges();
    }

    const std::string abs_pkg_dir = std::filesystem::absolute(package_dir).string();
    set_env("BLACKWALL_PACKAGE_ROOT", abs_pkg_dir.c_str());

    // Issue #621: the package drive letter is configurable (--package-drive,
    // BLACKWALL_PACKAGE_DRIVE, profile key `package_drive`), default 'G' because
    // real Xbox Series X|S titles reference G:/. Precedence: explicit CLI value
    // > existing environment value > profile key > 'G'. When the preferred
    // letter cannot be mapped the runner prints one named line for the reason
    // and either picks the first free letter above it or, with --require-drive,
    // refuses to boot.
    char requested_drive = config_.package_drive;
    if (requested_drive == 0) {
        const char* env_text = std::getenv("BLACKWALL_PACKAGE_DRIVE");
        requested_drive = vfs::ParsePackageDriveLetter(env_text != nullptr ? env_text : "");
    }
    if (requested_drive == 0 && profile.package_drive.has_value()) {
        requested_drive = *profile.package_drive;
    }
    if (requested_drive == 0) {
        requested_drive = vfs::kDefaultPackageDriveLetter;
    }
    const bool require_drive =
        config_.require_package_drive || profile.require_drive.value_or(false);

    struct VirtualDriveGuard {
        ~VirtualDriveGuard() { vfs::UnmapPackageDrive(); }
    } g_drive_guard;
    const vfs::PackageDriveSelection drive_selection =
        vfs::MapPackageDriveWithFallback(requested_drive, abs_pkg_dir, require_drive);
    const bool drive_mapped = drive_selection.mapped;
    last_boot_package_drive_.requested = drive_selection.requested;
    last_boot_package_drive_.chosen = drive_selection.chosen;
    last_boot_package_drive_.collision = drive_selection.collision;
    last_boot_package_drive_.mapped = drive_selection.mapped;
    last_boot_package_drive_.requested_status = drive_selection.requested_status;
    last_boot_package_drive_.chosen_status = drive_selection.chosen_status;
    const vfs::PackageDriveMapResult requested_result{drive_selection.requested_status,
                                                      drive_selection.requested};
    std::cout << vfs::FormatPackageDriveOutcomeLine(requested_result, abs_pkg_dir) << std::endl;
    if (drive_selection.collision) {
        if (require_drive) {
            std::cout << vfs::FormatPackageDriveRefusalLine(drive_selection.requested,
                                                            drive_selection.requested_status)
                      << std::endl;
            return Status::Error(
                StatusCode::DeviceError,
                "package drive " + std::string(1, drive_selection.requested) +
                    ": unavailable (" +
                    vfs::PackageDriveStatusName(drive_selection.requested_status) +
                    "); --require-drive refuses to boot");
        }
        std::cout << vfs::FormatPackageDriveCollisionLine(drive_selection.requested,
                                                          drive_selection.requested_status,
                                                          drive_selection.chosen)
                  << std::endl;
    }
    if (drive_selection.mapped && drive_selection.collision) {
        const vfs::PackageDriveMapResult chosen_result{vfs::PackageDriveStatus::Mapped,
                                                       drive_selection.chosen};
        std::cout << vfs::FormatPackageDriveOutcomeLine(chosen_result, abs_pkg_dir) << std::endl;
    }
    // Issue #621 review: the published letter is the one the run actually
    // mapped, so after a fallback a title or a child process reading
    // BLACKWALL_PACKAGE_DRIVE sees the chosen letter and not the occupied
    // preference. Nothing reads the variable between the resolution above and
    // this point. A refused or unmapped run publishes nothing here; the
    // boot-mode guard puts the caller's value back when the boot returns.
    if (drive_mapped) {
        const char chosen_drive[2] = {drive_selection.chosen, 0};
        set_env("BLACKWALL_PACKAGE_DRIVE", chosen_drive);
        const char* published = std::getenv("BLACKWALL_PACKAGE_DRIVE");
        last_boot_package_drive_.published =
            published != nullptr && published[0] != 0 ? published[0] : 0;
    }

    if (config_.max_frames > 0) {
        set_env("BLACKWALL_MAX_FRAMES", std::to_string(config_.max_frames).c_str());
    }
    if (!config_.rt_dump_path.empty()) {
        set_env("BLACKWALL_RT_DUMP",
                std::filesystem::absolute(config_.rt_dump_path).string().c_str());
    }
    if (!config_.raster_dump_path.empty()) {
        set_env("BLACKWALL_RASTER_DUMP",
                std::filesystem::absolute(config_.raster_dump_path).string().c_str());
    }

    // F52: the thread-placement switch and the BLACKWALL_CORES selection are
    // published before the package boots, so the HLE affinity remap and the
    // runner's own thread placement read one answer. Issue #750: the switch
    // keeps the documented precedence explicit --thread-placement flag >
    // existing environment value > thread_placement profile key > off.
    const bool thread_placement = blackwall::ResolveClassBSwitch(
        config_.enable_thread_placement ? std::optional<bool>(true) : std::nullopt,
        profile.thread_placement, "BLACKWALL_THREAD_PLACEMENT", false);
    set_env("BLACKWALL_THREAD_PLACEMENT", thread_placement ? "on" : "off");
    // Issue #1001: the soft CPU-set partition and task-graph join-wake nudge
    // are class B switches, off by default. They are published before the
    // shims or the guest start so every module reads the same answer.
    const bool soft_cpuset = blackwall::ResolveClassBSwitch(
        std::nullopt, std::nullopt, blackwall::kSoftCpuSetSwitchName.data(), false);
    set_env(blackwall::kSoftCpuSetSwitchName.data(), soft_cpuset ? "1" : "0");
    const bool join_wake = blackwall::ResolveClassBSwitch(
        std::nullopt, std::nullopt, blackwall::kTaskGraphJoinWakeSwitchName.data(), false);
    set_env(blackwall::kTaskGraphJoinWakeSwitchName.data(), join_wake ? "1" : "0");
    if (!config_.core_selection.empty()) {
        set_env("BLACKWALL_CORES", config_.core_selection.c_str());
    }
    if (!config_.reserved_cores.empty()) {
        set_env("BLACKWALL_RESERVED_CORES", config_.reserved_cores.c_str());
    }
    if (!config_.guest_cpu_topology.empty()) {
        set_env("BLACKWALL_GUEST_CPU_TOPOLOGY", config_.guest_cpu_topology.c_str());
    }

    // F73: the two bring-up forensics hooks are opt-in by environment and
    // stay passive unless the run asks for them, so a run without the env
    // vars behaves exactly as before.
    struct BringupForensicsGuard {
        ~BringupForensicsGuard() {
            blackwall::runtime::StopBringupWatchdog();
            blackwall::runtime::StopThreadSampler();
            blackwall::runtime::RemoveDeviceLostTrap();
        }
    } bringup_forensics_guard;
    (void)bringup_forensics_guard;
    if (blackwall::runtime::WatchdogWantedByEnvironment()) {
        if (blackwall::runtime::StartBringupWatchdog()) {
            std::cout << "[Blackwall][watchdog] armed threshold_ms="
                      << blackwall::runtime::WatchdogThresholdMs()
                      << " poll_ms=" << blackwall::runtime::WatchdogPollMs()
                      << std::endl;
        }
    }
    if (blackwall::runtime::ThreadSampleIntervalMs() != 0) {
        if (blackwall::runtime::StartThreadSampler()) {
            std::cout << "[Blackwall][tsample] armed interval_ms="
                      << blackwall::runtime::ThreadSampleIntervalMs()
                      << std::endl;
        }
    }
    if (blackwall::runtime::DeviceLostTrapWantedByEnvironment()) {
        if (blackwall::runtime::InstallDeviceLostTrap(&OnDeviceLostDebugMessage,
                                                      nullptr)) {
            std::cout << "[Blackwall][device-lost] trap installed" << std::endl;
        }
    }
    // F81: the idle driver-cache working-set trimmer, opt-in by environment
    // and passive unless the run asks for it, so a run without the env var
    // behaves exactly as before.
    struct DriverCacheTrimGuard {
        ~DriverCacheTrimGuard() { blackwall::runtime::StopDriverCacheTrimmer(); }
    } driver_cache_trim_guard;
    (void)driver_cache_trim_guard;
    if (blackwall::runtime::DriverCacheTrimEnabled()) {
        if (blackwall::runtime::StartDriverCacheTrimmer()) {
            std::cout << "[Blackwall][cache-trim] worker armed period_ms="
                      << blackwall::runtime::kDriverCacheTrimPeriodMs << std::endl;
        }
    }
    // Issue #752: the periodic spare-heap trimmer, opt-in by environment. The
    // card target is the warn threshold of the tracked GPU ceiling of the
    // selected adapter's VRAM band, and a run with the switch unset arms
    // nothing and trims nothing.
    struct SpareHeapTrimGuard {
        ~SpareHeapTrimGuard() { blackwall::runtime::StopSpareHeapTrimmer(); }
    } spare_heap_trim_guard;
    (void)spare_heap_trim_guard;
    if (blackwall::runtime::SpareHeapTrimEnabled()) {
        const XMemAdapterMemoryInfo trim_adapter =
            config_.prefer_warp ? XMemAdapterMemoryInfo{} : QueryXMemAdapterMemoryInfo();
        if (blackwall::runtime::StartSpareHeapTrimmer(
                blackwall::gpu::SpareHeapTrimCardTargetBytes(
                    trim_adapter.dedicated_video_memory))) {
            std::cout << "[Blackwall][spare-trim] worker armed period_ms="
                      << blackwall::gpu::kSpareHeapTrimTickMs << std::endl;
        }
    }
    prepare_stage.Stop();
    // Issue #569: the effective switches and the warm-cache statistics of the
    // boot, recorded once the mode is resolved and the profile is published.
    // The warm-cache measurement reads and hashes the book, so it runs only
    // when a report was asked for (review N2).
    last_boot_report_.switches = runtime::EffectiveBootSwitches(config_, boot_mode);
    last_boot_report_.switches.warm_cache_dir =
        blackwall::ResolveWarmCacheDirectory(profile, config_.run_dir);
    if (boot_report_guard.wanted) {
        const char* pipeline_book = std::getenv("BLACKWALL_PIPELINE_BOOK");
        last_boot_report_.warm_cache =
            runtime::MeasureBootWarmCache(pipeline_book != nullptr ? pipeline_book : "");
    }

    // Issue #620: input evidence is opt-in by environment. With
    // BLACKWALL_INPUT_EVIDENCE set to a path, the run starts from cleared
    // counters and writes one `blackwall.input-evidence/1` document there when
    // it returns, with one stats line; unset, the shims record nothing and no
    // file is written. The child-process boot runs the guest in its own
    // process, so the counters this process holds stay empty and the document
    // reports no input there.
    // Issue #926: the child-process boot's run-state snapshot, filled once the
    // parent reaps the child, so the input and save evidence guards below
    // write the guest's counters instead of this process's empty pages. An
    // in-process boot leaves it absent and the guards read the local pages as
    // before.
    runtime::ChildRunStateSnapshot child_evidence_snapshot;
    blackwall::input::InputEvidenceBeginRun();
    struct InputEvidenceGuard {
        const runtime::ChildRunStateSnapshot* child = nullptr;
        bool child_present = false;
        bool finished = false;
        void Finish() {
            if (finished) return;
            finished = true;
            const char* path = std::getenv(blackwall::input::kInputEvidenceSwitchName);
            if (path == nullptr || path[0] == '\0') return;
            const blackwall::input::InputEvidenceSnapshot snapshot =
                (child != nullptr && child_present)
                    ? blackwall::input::SnapshotInputEvidenceForChild(*child)
                    : blackwall::input::SnapshotInputEvidence();
            std::string error;
            if (!blackwall::input::WriteInputEvidenceDocument(path, snapshot, &error)) {
                std::cerr << "[Blackwall][input-evidence] document not written: " << error << "\n";
            }
            std::cout << blackwall::input::FormatInputEvidenceStatsLine(snapshot, path) << std::endl;
        }
        ~InputEvidenceGuard() { Finish(); }
    } input_evidence_guard;
    input_evidence_guard.child = &child_evidence_snapshot;
    (void)input_evidence_guard;

    // Issue #619: live audio and video sync evidence is opt-in by environment.
    // With BLACKWALL_AV_SYNC_EVIDENCE set to a path, the present pacer and the
    // null XAudio2 output feed one shared live accumulator and the runner
    // writes the blackwall.av-sync.evidence/1 document there at run end; unset
    // opens no file and changes nothing. The feed records only when at least
    // one frame or audio pass was observed, so a child-process boot whose
    // shims ran in the guest process writes no document here. Issue #923: this
    // guard is constructed after the run-directory guard and the boot-mode
    // environment guard, so its destructor finishes the audio document while
    // the armed switch is still set and before the directory guard counts the
    // artifacts.
    struct AvSyncEvidenceGuard {
        bool finished = false;
        void Finish() {
            if (finished) return;
            finished = true;
            (void)blackwall::audio::FinishAvSyncEvidenceFromEnvironment();
        }
        ~AvSyncEvidenceGuard() { Finish(); }
    } av_sync_evidence_guard;
    (void)av_sync_evidence_guard;

    // Issue #742: save evidence is opt-in by environment. With
    // BLACKWALL_SAVE_EVIDENCE_OUT set to a path, the run starts from cleared
    // counters, the save shim counts committed writes and read-backs and the
    // runner writes one `blackwall.save-evidence/1` document there when it
    // returns, with one stats line; unset, the shim records nothing and no
    // file is written.
    blackwall::save_evidence::SaveEvidenceBeginRun();
    struct SaveEvidenceGuard {
        const runtime::ChildRunStateSnapshot* child = nullptr;
        bool child_present = false;
        bool finished = false;
        void Finish() {
            if (finished) return;
            finished = true;
            const char* path = std::getenv(blackwall::save_evidence::kSaveEvidenceSwitchName);
            if (path == nullptr || path[0] == '\0') return;
            const blackwall::save_evidence::SaveEvidenceSnapshot snapshot =
                (child != nullptr && child_present)
                    ? blackwall::save_evidence::SnapshotSaveEvidenceForChild(*child)
                    : blackwall::save_evidence::SnapshotSaveEvidence();
            std::string error;
            if (!blackwall::save_evidence::WriteSaveEvidenceDocument(path, snapshot, &error)) {
                std::cerr << "[Blackwall][save-evidence] document not written: " << error << "\n";
            }
            std::cout << blackwall::save_evidence::FormatSaveEvidenceStatsLine(snapshot, path)
                      << std::endl;
        }
        ~SaveEvidenceGuard() { Finish(); }
    } save_evidence_guard;
    save_evidence_guard.child = &child_evidence_snapshot;
    (void)save_evidence_guard;

#if defined(_WIN32)
    // Issue #1015: the one terminating-exit flush. The frame-stall watchdog
    // hook and the frame-cap monitor end the process through TerminateProcess,
    // which runs no scope guard, so the path that claimed process_exit_claim
    // writes the evidence documents the scope guards would have written, folds
    // the live evidence session, writes the boot report, clears the unclean-end
    // marker and flushes stdio before it terminates. A path that loses the
    // claim never calls this and never touches the report.
    const auto finalize_terminated_exit = [&](const char* exit_class,
                                              uint64_t frames_presented,
                                              const char* unclean_reason,
                                              bool device_lost = false) {
        save_evidence_guard.Finish();
        av_sync_evidence_guard.Finish();
        input_evidence_guard.Finish();
        publish_evidence_exit_class(exit_class);
        flush_evidence_exit(exit_class, frames_presented, nullptr, device_lost);
        boot_report_guard.Finish();
        // A null reason leaves the unclean-end marker in place: the end was not
        // a clean one (issue #1110: a device-removal stop).
        if (unclean_reason != nullptr) unclean_end_guard.Clear(unclean_reason);
        run_evidence_dir_guard.Finish();
        std::cout.flush();
        std::cerr.flush();
    };
    (void)finalize_terminated_exit;
#endif

    if (in_process) {
        StageTimer map_stage(&last_boot_report_, "map");
        // N12: the start-up trace is armed before the image is mapped, so the
        // import resolutions and the package's own opens are part of what it
        // records. With the switch off it is never armed and the mapping binds
        // every IAT slot straight to the function it resolved.
        SetBootTraceEnabled(config_.boot_trace);
        MappedPeImage image;
        HleSymbolRegistry hle_registry;
        PeMapOptions map_opts;
        map_opts.force_relocate = config_.force_relocate;
        map_opts.auto_stub_missing = true;
        map_opts.shim_directory = shim_dir;
        map_opts.title_module_directory = abs_pkg_dir;
        map_opts.import_routing = import_routing;
        // F33: only a run that asks for it rewrites the title's `gs:[0x58]`
        // loads; with the switch off the image is mapped exactly as before.
        map_opts.redirect_tls_slot0 = tls_slot0_redirect;

        Status map_st = image.MapFile(report.executable_path, redirects_, hle_registry, map_opts);
        if (!map_st.ok()) {
            return map_st;
        }
        RecordBootFileOpened(report.executable_path, true, 0);
        std::cout << "[Blackwall][loader] Mapped " << report.executable_path << " at 0x"
                  << std::hex << image.MappedBase() << std::dec
                  << " (relocated=" << (image.WasRelocated() ? "yes" : "no")
                  << ", relocs=" << image.RelocationsApplied()
                  << ", imports=" << image.Resolutions().size()
                  << ", stubs=" << image.Stubs().StubCount() << ")" << std::endl;
        last_boot_tls_slot0_sites_ = image.TlsSlot0SitesPatched();
        last_boot_routing_ = image.RoutingSummary();
        if (tls_slot0_redirect) {
            std::cout << "[Blackwall][loader] TLS slot-0 redirect: " << image.TlsSlot0SitesPatched()
                      << " site(s) patched" << std::endl;
        }
        if (import_routing) {
            const ImportRoutingSummary routing = image.RoutingSummary();
            std::cout << "[Blackwall][loader] Routing: replacement=" << routing.replacement
                      << ", title_dll=" << routing.title_dll
                      << ", windows_dll=" << routing.windows_dll
                      << ", logged_stub=" << routing.logged_stub
                      << ", delay_load=" << image.DelayLoadImportCount() << std::endl;
        }
        if (image.Stubs().StubCount() > 0) {
            for (const auto& res : image.Resolutions()) {
                if (res.kind == ImportResolutionKind::StubThunk) {
                    std::cout << "  [stub #" << res.stub_id << "] " << res.dll_name << "!";
                    if (res.by_ordinal) {
                        std::cout << "#" << res.ordinal;
                    } else {
                        std::cout << res.symbol_name;
                    }
                    std::cout << " (target=" << res.target_dll << ")" << std::endl;
                }
            }
        }

        // A title that installs its own graphics/pool allocators exports the
        // GDK __XMemAllocationHooks__ table. The runner binds the pair it names
        // through xgameruntime.dll before the guest runs, so the title's own
        // allocator sees the allocations the shims make in its name, and hands
        // the runner's own defaults back when the run is over.
        runtime::XmemHooksGuard xmem_hooks(image, shim_dir);
        if (xmem_hooks.bound()) {
            std::cout << "[Blackwall][loader] Bound title __XMemAllocationHooks__"
                      << " allocation hooks" << std::endl;
        }
        map_stage.Stop();

        int exit_code = 0;
        Status call_st = Status::Ok();
        // A guest that faults has no module in the host's list and no exit code
        // worth reading, so the call into it is wrapped in the reporter: the
        // unhandled exception is symbolized against the mapped image (and the
        // modules below it) before the process goes down. A run that returns
        // normally never reaches the filter and prints nothing.
        const std::string guest_name = std::filesystem::path(report.executable_path).filename().string();
        // The context names the call the run actually makes: a title that
        // exports the configured entry is entered there, and one that does not
        // is entered at its own PE entry point, which is a different address a
        // reader of the report would otherwise be told about wrongly.
        const bool call_export = image.GetExportAddress(config_.in_process_entry) != nullptr;
        const std::string crash_context =
            call_export ? "in-process guest entry " + config_.in_process_entry + " of " + guest_name
                        : "in-process native entry point of " + guest_name;
        // F72: guest execution holds the 1 ms timer resolution for as long as
        // it runs, so a guest sleep that budgets a millisecond does not slip
        // to the system's default tick. The scope ends when the call returns.
        runtime::TimerResolutionGuard timer_resolution;
        InstallCrashReporter(crash_context);
        // The guest-breakpoint watcher patches after the reporter's tracer is
        // up, so its vectored handler sits ahead of the tracer's in the chain
        // and the shipped bytes are back in place before any other filter
        // looks at the exception.
        runtime::InstallGuestBreakpoints(static_cast<uintptr_t>(image.MappedBase()));
        // The register-capture probe patches its own site, named by its own
        // env var, and refuses a byte the watcher already holds. Its handler
        // is added last, so it sits at the head of the vectored chain,
        // answers only its own address, and passes every other exception
        // through to the watcher and the tracer in their own order.
        runtime::InstallGuestRegProbe(static_cast<uintptr_t>(image.MappedBase()));
        // Issue #569: a fault that reaches the last-chance filter during the
        // guest call fills the report and writes it here. The armed copy is the
        // report as it stands: the stages so far, the switches, the warm cache.
        SetCrashFaultObserver(&runtime::BootReportCrashObserver);
        if (boot_report_guard.wanted) {
            runtime::ArmBootReportForFault(boot_report_guard.path, last_boot_report_);
        }
        StageTimer guest_stage(&last_boot_report_, "guest");
        // Issue #617: the frame-stall watchdog for the play path. With
        // BLACKWALL_FRAME_STALL_MS unset (the default 0) no thread starts and
        // no shared page is mapped; every hook it installs is one cached false
        // check, so the boot is byte for byte the one it was before.
        const runtime::FrameStallConfig frame_stall_config =
            runtime::FrameStallConfigFromEnvironment();
        runtime::FrameStallWatchdog frame_stall_watchdog(frame_stall_config);
        std::atomic<bool> frame_stall_stop{false};
        // Issue #1015: true only when the watchdog's own hook claimed the one
        // process exit latch, so its exit function terminates for that hook and
        // stands down when another path owns the exit.
        std::atomic<bool> stall_exit_claimed{false};
        std::thread frame_stall_thread;
        struct FrameStallThreadGuard {
            std::atomic<bool>* stop;
            std::thread* thread;
            ~FrameStallThreadGuard() {
                if (stop != nullptr) stop->store(true, std::memory_order_release);
                if (thread != nullptr && thread->joinable()) thread->join();
            }
        } frame_stall_thread_guard{&frame_stall_stop, &frame_stall_thread};
        (void)frame_stall_thread_guard;
        if (frame_stall_config.Enabled()) {
            frame_stall_watchdog.SetExitHook([&]() {
                // Issue #1015: only the path that claims the one process exit
                // latch writes the report, flushes the evidence and terminates;
                // a path that loses the claim stands down instead of racing a
                // second WriteBootReportJson or a second TerminateProcess.
                if (!claim_process_exit()) {
                    stall_exit_claimed.store(false, std::memory_order_release);
                    return;
                }
                stall_exit_claimed.store(true, std::memory_order_release);
                // Issue #617 review: never query D3D12XboxGetPresentPacingStats
                // from the exit hook. It takes the shim's PresentPacingState
                // mutex, which the stalled presenter thread holds across its
                // vblank wait, so the hook would block and the process would
                // never exit with code 86. The lock-free shared page already
                // carries the presented count.
                const runtime::BootFrameCounts stall_frames =
                    runtime::FrameStallExitFrameCounts();
                last_boot_report_.frames = stall_frames;
                last_boot_report_.exit_class = runtime::BootExitClass::Stall;
                collect_swapchain_outcome();
                // Issue #759: the watchdog's controlled exit is a clean exit
                // for the marker, so it deletes it.
                finalize_terminated_exit(kRunEvidenceExitStall, stall_frames.presented,
                                         "stall exit");
            });
            // Issue #1015: the watchdog's own default exit function stamps its
            // code unconditionally. Terminate for the stall only when this
            // hook claimed the exit; when the main teardown or the frame-cap
            // monitor owns the exit, stand down and let it finish.
            frame_stall_watchdog.SetExitFn([&](int code) {
                if (!stall_exit_claimed.load(std::memory_order_acquire)) {
                    return;
                }
                vfs::UnmapPackageDrive();
                ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
                ::ExitProcess(static_cast<UINT>(code));
            });
            frame_stall_watchdog.Start();
            frame_stall_thread = std::thread([&]() {
                const uint32_t poll_ms = frame_stall_config.poll_ms;
                while (!frame_stall_stop.load(std::memory_order_acquire)) {
                    if (frame_stall_watchdog.Poll() ==
                        runtime::FrameStallWatchdog::Step::Exited) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
                }
            });
            std::cout << "[Blackwall][frame-stall] armed threshold_ms="
                      << frame_stall_config.stall_ms
                      << " grace_ms=" << frame_stall_config.grace_ms
                      << " poll_ms=" << frame_stall_config.poll_ms << " report="
                      << (frame_stall_config.report_path.empty() ? "stderr" : "stderr+file")
                      << std::endl;
        }
        // Issue #834 review: a frame-cap stop requested on a title-created
        // presenting thread has no SEH frame to unwind, so the shim holds that
        // thread at the stop point and this monitor observes MaxFramesStops
        // through the shim query. A stop on the guest entry thread unwinds
        // through SehCallGuest first, so the grace below lets that path finish
        // normally and leaves this monitor inert. Only when the guest call is
        // still active after the grace does the monitor write the Clean report
        // and end the process with exit code 0, matching the guest-thread
        // clean exit class and frame count.
#if defined(_WIN32)
        std::atomic<bool> frame_cap_guest_active{false};
        std::atomic<bool> frame_cap_offthread_stop{false};
        std::atomic<bool> frame_cap_monitor_stop{false};
        std::thread frame_cap_monitor_thread;
        struct FrameCapMonitorGuard {
            std::atomic<bool>* stop;
            std::thread* thread;
            ~FrameCapMonitorGuard() {
                if (stop != nullptr) stop->store(true, std::memory_order_release);
                if (thread != nullptr && thread->joinable()) thread->join();
            }
        } frame_cap_monitor_guard{&frame_cap_monitor_stop, &frame_cap_monitor_thread};
        (void)frame_cap_monitor_guard;
        if (CleanStopMonitorArmedInEnvironment()) {
            HMODULE d3d12_shim = GetModuleHandleA("d3d12_xs.dll");
            if (d3d12_shim != nullptr) {
                using SetGuestThreadFn = void (*)(uint32_t);
                const SetGuestThreadFn set_guest_thread = reinterpret_cast<SetGuestThreadFn>(
                    GetProcAddress(d3d12_shim, "BlackwallSetFrameCapGuestThread"));
                if (set_guest_thread != nullptr) {
                    set_guest_thread(static_cast<uint32_t>(GetCurrentThreadId()));
                }
            }
            frame_cap_monitor_thread = std::thread([&]() {
                while (!frame_cap_monitor_stop.load(std::memory_order_acquire)) {
                    D3D12XBOX_FRAME_CAP_STATS stats{};
                    const bool queried = QueryShimFrameCapStats(&stats);
                    // Issue #1110: the removal latch raises one stop request at
                    // the first removal; the counters name it apart from a
                    // frame-cap stop so the finish below can state the loss.
                    const bool removal_stop = queried && stats.DeviceLostStops > 0;
                    if (queried && (stats.MaxFramesStops > 0 || removal_stop)) {
                        bool returned = false;
                        for (int i = 0; i < 100; ++i) {
                            if (frame_cap_monitor_stop.load(std::memory_order_acquire) ||
                                !frame_cap_guest_active.load(std::memory_order_acquire)) {
                                returned = true;
                                break;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                        if (returned) break;
                        bool expected = true;
                        if (!frame_cap_guest_active.compare_exchange_strong(
                                expected, false, std::memory_order_acq_rel)) {
                            break;
                        }
                        // Issue #1015: the monitor must win the one process
                        // exit claim before writing anything; a stall watchdog
                        // or the main teardown that already claimed the exit
                        // owns the report and the termination.
                        if (!claim_process_exit()) {
                            break;
                        }
                        frame_cap_offthread_stop.store(true, std::memory_order_release);
                        if (removal_stop) {
                            // Issue #1110: the removal stop raised on a
                            // title-created presenting thread. The report states
                            // the loss and the mapped reason, the evidence class
                            // is the device-lost one and the unclean-end marker
                            // stays because the end was not a clean one.
                            gpu::DeviceRemovalStateFixed removal;
                            gpu::ReadDeviceRemovalStateFixed(&removal);
                            const int32_t reason =
                                removal.readable && removal.removed
                                    ? removal.hresult
                                    : (stats.DeviceLostHresult != 0
                                           ? stats.DeviceLostHresult
                                           : static_cast<int32_t>(0x887A0005u));
                            runtime::ApplyBootDeviceRemoval(&last_boot_report_, reason);
                            last_boot_report_.exit_class = runtime::BootExitClass::HostFault;
                            const runtime::BootFrameCounts counts = QueryShimFrameCounts();
                            last_boot_report_.frames = counts;
                            collect_swapchain_outcome();
                            finalize_terminated_exit(kRunEvidenceExitDeviceLost, counts.presented,
                                                     nullptr, true);
                            vfs::UnmapPackageDrive();
                            ::TerminateProcess(::GetCurrentProcess(), 1);
                            ::ExitProcess(1);
                            break;
                        }
                        D3D12XBOX_FRAME_CAP_STATS latest{};
                        if (QueryShimFrameCapStats(&latest) && latest.MaxFramesStops > 0) {
                            stats = latest;
                        }
                        last_boot_report_.frames.presented = stats.FramesPresented;
                        last_boot_report_.max_frames_stops = stats.MaxFramesStops;
                        last_boot_report_.exit_class = runtime::BootExitClass::Clean;
                        if (g_device_lost_observed.load(std::memory_order_acquire)) {
                            last_boot_report_.device_lost = true;
                            last_boot_report_.device_lost_reason = "removed";
                        }
                        collect_swapchain_outcome();
                        finalize_terminated_exit(kRunEvidenceExitClean, stats.FramesPresented,
                                                 "clean exit");
                        // Release the package drive mapping before terminating:
                        // TerminateProcess runs no scope guard.
                        vfs::UnmapPackageDrive();
                        ::TerminateProcess(::GetCurrentProcess(), 0);
                        ::ExitProcess(0);
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            });
        }
        (void)frame_cap_offthread_stop;
#endif
        // The call into the guest sits in an SEH wrapper whose filter runs on
        // the second pass, after any handler the title itself owns has had its
        // turn: a fault the guest swallows and then dies from further on still
        // prints the shim-result ring here, with the value the fault was
        // chasing in it. The wrapper never handles the exception, so a fault
        // does not come back and the path after it runs only for a clean call.
        // Issue #1001: with the soft CPU-set switch armed, the in-process guest
        // entry thread (the title's main/render thread) takes the frame CPU-set
        // group through SetThreadSelectedCpuSets and restores its prior explicit
        // selection when the guest returns. With the switch off this is inert.
        blackwall::SoftCpuSetState guest_cpu_set_state;
        bool guest_cpu_set_applied = false;
        if (blackwall::SoftCpuSetPartitionEnabledFromEnvironment()) {
            const blackwall::SoftCpuSetPartition partition =
                blackwall::PlanSoftCpuSetPartition(blackwall::QueryHostTopology());
            if (partition.complete()) {
                const blackwall::SoftCpuSetApplyResult cpu_set_result =
                    blackwall::ApplyHostSoftCpuSetPartition(
                        partition, blackwall::SoftCpuSetGroup::Frame, nullptr,
                        &guest_cpu_set_state);
                if (cpu_set_result.applied) {
                    guest_cpu_set_applied = true;
                    std::cout << "[Blackwall][cpuset] " << cpu_set_result.note << std::endl;
                }
            }
        }
        struct GuestCpuSetRestoreGuard {
            blackwall::SoftCpuSetState* state = nullptr;
            bool* applied = nullptr;
            ~GuestCpuSetRestoreGuard() {
                if (state != nullptr && applied != nullptr && *applied) {
                    (void)blackwall::RestoreHostSoftCpuSetSelection(state);
                }
            }
        } guest_cpu_set_restore_guard{&guest_cpu_set_state, &guest_cpu_set_applied};
        (void)guest_cpu_set_restore_guard;
        const uint32_t guest_call_wait_slot = runtime::FrameStallWaitEnter(
            runtime::StallWaitKind::GuestCall, 0,
            call_export ? "guest export entry" : "guest native entry");
#if defined(_WIN32)
        frame_cap_guest_active.store(true, std::memory_order_release);
#endif
        if (call_export) {
            void* entry = image.GetExportAddress(config_.in_process_entry);
            if (entry) {
                constexpr auto RunEntry = [](void* ctx) -> uint64_t {
                    using GuestEntryFn = int (*)();
                    return static_cast<uint64_t>(reinterpret_cast<GuestEntryFn>(ctx)());
                };
                SehCallGuest(RunEntry, entry, &exit_code);
                call_st = Status::Ok();
            } else {
                call_st = Status::Error(StatusCode::NotFound,
                                        "Exported guest entry not found: " +
                                            config_.in_process_entry);
            }
        } else {
            set_env("BLACKWALL_REAL_TITLE", "1");
            // A title's relative paths start at its package root, as on the console.
            std::string mapped_root;
            if (drive_mapped) {
                mapped_root.push_back(drive_selection.chosen);
                mapped_root += ":\\";
            }
            SetCurrentDirectoryA(drive_mapped ? mapped_root.c_str() : abs_pkg_dir.c_str());
            std::cout << "[Blackwall][loader] Entering native PE entry point at "
                      << image.EntryPointAddress() << std::endl;
            void* entry = image.EntryPointAddress();
            if (entry) {
                constexpr auto RunEntry = [](void* ctx) -> uint64_t {
                    using NativeEntryFn = int (*)();
                    return static_cast<uint64_t>(reinterpret_cast<NativeEntryFn>(ctx)());
                };
                SehCallGuest(RunEntry, entry, &exit_code);
                call_st = Status::Ok();
            } else {
                call_st = Status::Error(StatusCode::NotFound, "PE image has no entry point");
            }
        }
#if defined(_WIN32)
        frame_cap_guest_active.store(false, std::memory_order_release);
        // Issue #1015: the main teardown claims the same process exit latch
        // before it touches the report, so a watchdog or monitor that fires in
        // the teardown window loses the claim and stands down instead of racing
        // WriteBootReportJson or stamping a second exit code. A path that
        // already claimed the exit owns the report and the guards it writes
        // through, so the main thread waits without touching them.
        if (!claim_process_exit()) {
            for (;;) std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        }
        frame_cap_monitor_stop.store(true, std::memory_order_release);
        if (frame_cap_monitor_thread.joinable()) frame_cap_monitor_thread.join();
#endif
        runtime::FrameStallWaitLeave(guest_call_wait_slot);
        // Issue #617 review: the watchdog brackets the guest call only. Stop
        // and join it here, before the guest stage stops and before the main
        // thread writes the boot report, so a window that elapses during the
        // teardown and report writes cannot fire the exit hook concurrently
        // with them or kill a guest that already returned cleanly.
        frame_stall_stop.store(true, std::memory_order_release);
        if (frame_stall_thread.joinable()) frame_stall_thread.join();
        guest_stage.Stop();
        runtime::DisarmBootReportForFault();
        SetCrashFaultObserver(nullptr);
        RemoveCrashReporter();
        runtime::RemoveGuestRegProbe();
        runtime::RemoveGuestBreakpoints();
        // A run that comes back still says what the trace recorded; a run that
        // does not prints it beside the crash report instead.
        std::cout << FormatBootTrace();
        std::cout.flush();
        // Issue #569: the import-routing journal the old --report wrote stays
        // available as a separate switch, --run-report.
        if (import_routing && !config_.run_report_path.empty() &&
            config_.run_report_path != "-") {
            const Status report_st = WriteRunReportJson(config_.run_report_path,
                                                        image.RoutingSummary(),
                                                        image.DelayLoadImportCount(),
                                                        image.Stubs().SnapshotRecords());
            if (!report_st.ok()) {
                std::cerr << "[Blackwall][loader] Run report not written: " << report_st.message
                          << "\n";
            } else {
                std::cout << "[Blackwall][loader] Run report written to "
                          << config_.run_report_path << "\n";
            }
        }
        // Issue #569: the frame counts the shim's present schedule holds and
        // any device removal the trap heard during the run. Issue #837: the
        // removal latch publishes the first removal reason process-wide from
        // every failure report (present, fence, submit, draw, diagnostics), so
        // the report learns of a lost device without the opt-in debug trap.
        last_boot_report_.frames = QueryShimFrameCounts();
        // Issue #834: the maximum-frames cap stop the shim's present path
        // requested; the clean-stop wind-down returns exit code 0 so the boot
        // report classifies the run Clean with the presented frame count.
        last_boot_report_.max_frames_stops = QueryShimFrameCapStops();
        gpu::DeviceRemovalStateFixed removal;
        gpu::ReadDeviceRemovalStateFixed(&removal);
        if (removal.readable && removal.removed) {
            runtime::ApplyBootDeviceRemoval(&last_boot_report_, removal.hresult);
            // Issue #1109: the memory and frame snapshot the latch captured at
            // that same first removal rides along into the report.
            runtime::BootDeviceRemovalSnapshot removal_snapshot;
            removal_snapshot.present = true;
            removal_snapshot.tracked_gpu_bytes = removal.snapshot.tracked_gpu_bytes;
            removal_snapshot.gpu_budget_bytes = removal.snapshot.gpu_budget_bytes;
            removal_snapshot.gpu_usage_bytes = removal.snapshot.gpu_usage_bytes;
            removal_snapshot.peak_commit_bytes = removal.snapshot.peak_commit_bytes;
            removal_snapshot.rss_bytes = removal.snapshot.rss_bytes;
            removal_snapshot.frames_presented = removal.snapshot.frames_presented;
            removal_snapshot.in_flight_compiles = removal.snapshot.in_flight_compiles;
            removal_snapshot.ms_since_boot = removal.snapshot.ms_since_boot;
            removal_snapshot.compiles_created = removal.snapshot.compiles_created;
            removal_snapshot.com_created = removal.snapshot.com_created;
            removal_snapshot.com_reused = removal.snapshot.com_reused;
            removal_snapshot.com_resident = removal.snapshot.com_resident;
            removal_snapshot.com_swept = removal.snapshot.com_swept;
            removal_snapshot.com_ceiling_refused = removal.snapshot.com_ceiling_refused;
            runtime::ApplyBootDeviceRemovalSnapshot(&last_boot_report_, removal_snapshot);
        }
        // Issue #1207: the swapchain outcome and first present attempt the
        // shim published into the shared page ride along into the report.
        collect_swapchain_outcome();
        if (g_device_lost_observed.load(std::memory_order_acquire)) {
            last_boot_report_.device_lost = true;
            if (last_boot_report_.device_lost_reason == "none") {
                last_boot_report_.device_lost_reason = "removed";
            }
        }
        // Issue #1070: the guest call is over and the host graphics stack is
        // still loaded, so tear down any device the run left open before this
        // boot returns to a process exit that would unload d3d12_xs.dll.
        ShutdownD3D12Shim();
        if (!call_st.ok()) {
            last_boot_report_.exit_class = runtime::BootExitClass::BootError;
            publish_evidence_exit_class(kRunEvidenceExitBootError);
            return call_st;
        }
        if (exit_code != 0) {
            last_boot_report_.exit_class = runtime::BootExitClass::GuestNonZero;
            // The runner states the guest's real exit class before the shim
            // module unloads, so the evidence record cannot claim a clean exit.
            publish_evidence_exit_class(kRunEvidenceExitGuestNonZero);
            // The same two forms the child path reports: the decimal code and
            // the hex spelling a host exception leaves behind, so a STATUS_*
            // code is readable at a glance.
            char hex_buf[32] = {};
            std::snprintf(hex_buf, sizeof(hex_buf), "0x%08lX",
                          static_cast<unsigned long>(exit_code));
            return Status::Error(StatusCode::DeviceError,
                                 "In-process guest exited with non-zero code: " +
                                     std::to_string(exit_code) + " (" + hex_buf + ")");
        }
        if (last_boot_report_.device_lost) {
            // Issue #837: a lost device is a host fault even when the guest
            // returned zero; the evidence class states the removal and the
            // unclean-end marker stays so the next run knows the end was not
            // clean.
            last_boot_report_.exit_class = runtime::BootExitClass::HostFault;
            publish_evidence_exit_class(kRunEvidenceExitDeviceLost);
            // Issue #1109: the one device-removal line names the memory and
            // frame figures captured at that removal, so the run that ended
            // here states what it held.
            std::string removal_line =
                "Device lost during the guest run: " + last_boot_report_.device_lost_reason;
            if (last_boot_report_.device_removal.present) {
                const runtime::BootDeviceRemovalSnapshot& snapshot =
                    last_boot_report_.device_removal;
                removal_line += " (tracked_gpu_bytes=" +
                                std::to_string(snapshot.tracked_gpu_bytes) +
                                " gpu_budget_bytes=" +
                                std::to_string(snapshot.gpu_budget_bytes) +
                                " gpu_usage_bytes=" +
                                std::to_string(snapshot.gpu_usage_bytes) +
                                " peak_commit_bytes=" +
                                std::to_string(snapshot.peak_commit_bytes) +
                                " rss_bytes=" + std::to_string(snapshot.rss_bytes) +
                                " frames_presented=" +
                                std::to_string(snapshot.frames_presented) +
                                " in_flight_compiles=" +
                                std::to_string(snapshot.in_flight_compiles) +
                                " ms_since_boot=" +
                                std::to_string(snapshot.ms_since_boot) +
                                " compiles_created=" +
                                std::to_string(snapshot.compiles_created) +
                                " com_created=" +
                                std::to_string(snapshot.com_created) +
                                " com_reused=" +
                                std::to_string(snapshot.com_reused) +
                                " com_resident=" +
                                std::to_string(snapshot.com_resident) +
                                " com_swept=" +
                                std::to_string(snapshot.com_swept) +
                                " com_ceiling_refused=" +
                                std::to_string(snapshot.com_ceiling_refused) + ")";
            }
            return Status::Error(StatusCode::DeviceError, removal_line);
        }
        last_boot_report_.exit_class = runtime::BootExitClass::Clean;
        publish_evidence_exit_class(kRunEvidenceExitClean);
        unclean_end_guard.Clear("clean exit");
        return Status::Ok();
    }

    StageTimer spawn_stage(&last_boot_report_, "spawn");
    // Issue #747: the child-process run-state page. The parent creates one
    // named page per child boot and publishes its name in the child
    // environment for the spawn only. When the page cannot be created the
    // child path is the one it was before: no page, no name, no watcher.
    runtime::ChildRunStatePage child_run_state_page;
    const bool child_run_state_created = child_run_state_page.Create();
    struct ChildRunStateEnvGuard {
        bool armed = false;
        bool had_value = false;
        std::string saved;
        ~ChildRunStateEnvGuard() {
            if (!armed) return;
            if (had_value) {
                SetEnvironmentVariableA(runtime::kChildRunStateSwitchName, saved.c_str());
                _putenv_s(runtime::kChildRunStateSwitchName, saved.c_str());
            } else {
                SetEnvironmentVariableA(runtime::kChildRunStateSwitchName, nullptr);
                _putenv_s(runtime::kChildRunStateSwitchName, "");
            }
        }
    } child_run_state_env_guard;
    if (child_run_state_created) {
        const char* previous = std::getenv(runtime::kChildRunStateSwitchName);
        child_run_state_env_guard.had_value = previous != nullptr;
        child_run_state_env_guard.saved = previous != nullptr ? previous : "";
        set_env(runtime::kChildRunStateSwitchName, child_run_state_page.name().c_str());
        child_run_state_env_guard.armed = true;
    }
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::string cmd = "\"" + report.executable_path + "\"";
    std::string work_dir = std::filesystem::path(report.executable_path).parent_path().string();

    // The guest inherits this: if it cannot load it must end with an exit
    // code instead of waiting on a system error dialog.
    const UINT previous_error_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    // Searched before System32 and inherited by the child; PATH is not.
    if (!shim_dir.empty()) {
        SetDllDirectoryA(shim_dir.c_str());
    }
    const BOOL created = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                        work_dir.c_str(), &si, &pi);
    if (!shim_dir.empty()) {
        SetDllDirectoryA(nullptr);
    }
    SetErrorMode(previous_error_mode);
    spawn_stage.Stop();
    if (!created) {
        publish_evidence_exit_class(kRunEvidenceExitBootError);
        return Status::Error(StatusCode::DeviceError,
                             "CreateProcessA failed for guest executable: " + report.executable_path);
    }

    StageTimer wait_stage(&last_boot_report_, "wait");
    // Issue #747: the frame-stall watchdog covers the child boot too. With
    // BLACKWALL_FRAME_STALL_MS unset (default 0) no thread starts, and with no
    // page created the child path is the one it was before.
    const runtime::FrameStallConfig child_frame_stall_config =
        runtime::FrameStallConfigFromEnvironment();
    runtime::FrameStallWatchdog child_frame_stall_watchdog(child_frame_stall_config);
    std::atomic<bool> child_frame_stall_stop{false};
    std::thread child_frame_stall_thread;
    struct ChildFrameStallThreadGuard {
        std::atomic<bool>* stop;
        std::thread* thread;
        ~ChildFrameStallThreadGuard() {
            if (stop != nullptr) stop->store(true, std::memory_order_release);
            if (thread != nullptr && thread->joinable()) thread->join();
        }
    } child_frame_stall_thread_guard{&child_frame_stall_stop, &child_frame_stall_thread};
    (void)child_frame_stall_thread_guard;
    if (child_frame_stall_config.Enabled() && child_run_state_created) {
        // The watchdog polls the frame count the child publishes on its page.
        // An absent page reads zero; the baseline is taken before the child
        // can have presented.
        child_frame_stall_watchdog.SetPresentCounter(
            [&child_run_state_page]() { return child_run_state_page.Read().frames_presented; });
        child_frame_stall_watchdog.SetExitHook([&]() {
            const runtime::ChildRunStateSnapshot snapshot = child_run_state_page.Read();
            if (snapshot.present) {
                last_boot_report_.frames.presented = snapshot.frames_presented;
                last_boot_report_.frames.refused = snapshot.frames_refused;
            }
            last_boot_report_.exit_class = runtime::BootExitClass::Stall;
            if (boot_report_guard.wanted) {
                runtime::DisarmBootReportForFault();
                last_boot_report_status_ = runtime::WriteBootReportJson(
                    boot_report_guard.path, last_boot_report_);
            }
            publish_evidence_exit_class(kRunEvidenceExitStall);
            flush_evidence_exit(kRunEvidenceExitStall,
                                snapshot.present ? snapshot.frames_presented : 0);
            // Issue #759: the watchdog's controlled exit is a clean exit for
            // the marker, so it deletes it, matching the in-process hook.
            unclean_end_guard.Clear("stall exit");
            std::cout.flush();
            std::cerr.flush();
            // Stop the stalled child with the parent so it does not linger
            // past the stall exit.
            TerminateProcess(pi.hProcess, 1);
        });
        child_frame_stall_watchdog.Start();
        child_frame_stall_thread = std::thread([&]() {
            const uint32_t poll_ms = child_frame_stall_config.poll_ms;
            while (!child_frame_stall_stop.load(std::memory_order_acquire)) {
                if (child_frame_stall_watchdog.Poll() ==
                    runtime::FrameStallWatchdog::Step::Exited) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
            }
        });
        std::cout << "[Blackwall][frame-stall] armed threshold_ms="
                  << child_frame_stall_config.stall_ms
                  << " grace_ms=" << child_frame_stall_config.grace_ms
                  << " poll_ms=" << child_frame_stall_config.poll_ms << " child=yes report="
                  << (child_frame_stall_config.report_path.empty() ? "stderr" : "stderr+file")
                  << std::endl;
    }
    const bool timed_out = WaitForSingleObject(pi.hProcess, 60000) == WAIT_TIMEOUT;
    if (timed_out) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    // Stop the watchdog before the page is read and the report is written, so
    // a stalled window during teardown cannot race the report write.
    child_frame_stall_stop.store(true, std::memory_order_release);
    if (child_frame_stall_thread.joinable()) child_frame_stall_thread.join();
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    wait_stage.Stop();
    // Issue #747: the frame counts the child published on its run-state page.
    // A page the child never marked ready is reported absent and the frames
    // stay zero as before, never read as a measured zero.
    const runtime::ChildRunStateSnapshot child_run_state = child_run_state_page.Read();
    if (child_run_state.present) {
        last_boot_report_.frames.presented = child_run_state.frames_presented;
        last_boot_report_.frames.refused = child_run_state.frames_refused;
        last_boot_report_.max_frames_stops = child_run_state.max_frames_stops;
        std::cout << "[Blackwall][child-run-state] present=yes frames_presented="
                  << child_run_state.frames_presented
                  << " frames_refused=" << child_run_state.frames_refused
                  << " device_lost_stops=" << child_run_state.device_lost_stops << std::endl;
    } else if (child_run_state_created) {
        std::cout << "[Blackwall][child-run-state] present=no" << std::endl;
    }
    // Issue #926: the guards write the guest counters the child path carried.
    child_evidence_snapshot = child_run_state;
    input_evidence_guard.child_present = child_run_state.present;
    save_evidence_guard.child_present = child_run_state.present;
    const auto finalize_child_evidence = [&](const char* exit_class) {
        const char* path = std::getenv(kRunEvidenceOutSwitchName);
        if (path == nullptr || path[0] == '\0') return;
        (void)FinalizeChildRunEvidenceRecord(path, exit_class, child_evidence_snapshot);
    };

    if (timed_out) {
        last_boot_report_.exit_class = runtime::BootExitClass::Timeout;
        publish_evidence_exit_class(kRunEvidenceExitGuestTimeout);
        finalize_child_evidence(kRunEvidenceExitGuestTimeout);
        return Status::Error(StatusCode::DeviceError, "Guest process did not exit within 60 seconds and was stopped");
    }

    // Issue #1110: the removal stop the child shim mirrored into the run-state
    // page. The parent states the loss from the page, so the boot finishes with
    // the device-lost exit class and the mapped reason even when the child's
    // own exit code names nothing.
    if (child_run_state.present && child_run_state.device_lost_stops > 0) {
        const int32_t stop_reason = child_run_state.device_lost_hresult != 0
                                        ? child_run_state.device_lost_hresult
                                        : static_cast<int32_t>(static_cast<uint32_t>(exit_code));
        runtime::ApplyBootDeviceRemoval(&last_boot_report_, stop_reason);
        last_boot_report_.exit_class = runtime::BootExitClass::HostFault;
        publish_evidence_exit_class(kRunEvidenceExitDeviceLost);
        finalize_child_evidence(kRunEvidenceExitDeviceLost);
        return Status::Error(StatusCode::DeviceError,
                             "Device lost during the guest run: " +
                                 last_boot_report_.device_lost_reason);
    }

    if (exit_code != 0) {
        // Issue #569: the child's exit code is the report's evidence on this
        // path. A device-removal code names a lost device, an exception code a
        // guest fault, any other non-zero code a plain non-zero exit.
        // Issue #617 adds the frame-stall code as a stall only while
        // BLACKWALL_FRAME_STALL_MS is armed: this child path is not watched by
        // the watchdog, and with the switch off a guest's own exit 86 keeps the
        // guest-exit-nonzero class it had before.
        const uint32_t code = static_cast<uint32_t>(exit_code);
        const bool frame_stall =
            runtime::BootCodeNamesFrameStall(code) && runtime::FrameStallWantedByEnvironment();
        last_boot_report_.exit_class =
            runtime::BootExitClassForProcessExit(false, exit_code, frame_stall);
        if (last_boot_report_.exit_class == runtime::BootExitClass::HostFault) {
            last_boot_report_.device_lost = true;
            last_boot_report_.device_lost_reason = runtime::BootDeviceLostReasonName(code);
        } else if (runtime::BootCodeNamesFault(code)) {
            runtime::ApplyBootGuestExitFault(&last_boot_report_, code);
        }
        const char* evidence_exit_class =
            RunEvidenceExitClassForChildExit(false, exit_code,
                                             runtime::FrameStallWantedByEnvironment());
        publish_evidence_exit_class(evidence_exit_class);
        finalize_child_evidence(evidence_exit_class);
        char hex_buf[32] = {};
        std::snprintf(hex_buf, sizeof(hex_buf), "0x%08lX", static_cast<unsigned long>(exit_code));
        return Status::Error(StatusCode::DeviceError,
                             "Guest process exited with non-zero code: " +
                                 std::to_string(exit_code) + " (" + hex_buf + ")");
    }
    last_boot_report_.exit_class = runtime::BootExitClass::Clean;
    publish_evidence_exit_class(kRunEvidenceExitClean);
    finalize_child_evidence(kRunEvidenceExitClean);
    unclean_end_guard.Clear("clean exit");
    return Status::Ok();
#else
    return Status::Error(StatusCode::NotImplemented, "Guest PE boot currently requires Windows");
#endif
}

}  // namespace blackwall
