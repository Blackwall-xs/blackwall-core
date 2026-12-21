// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// Issue #586: the deterministic audio and video sync harness.
//
// The checks here prove the harness measures what it claims without a title,
// an audio device, a thread or a host clock: nominal playback keeps the audio
// sample aligned with the presented frame, a frame schedule driven by the real
// PresentPacer stays aligned, clock skew and a video frame burst break the
// drift budget and name the clock that wandered, a stalled audio thread breaks
// the underrun budget and names the first missing sample, an oversized audio
// block breaks the overrun budget and names the first dropped sample, and the
// evidence document is valid JSON the playability verifier accepts as its
// `audio` member.

#include "blackwall/audio/av_sync_harness.h"
#include "blackwall/audio/av_sync_live.h"

#include "blackwall/bench/playability.h"
#include "blackwall/gpu/present_pacing.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/run_evidence.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#endif

namespace {

using blackwall::audio::AudioVideoSyncConfig;
using blackwall::audio::AudioVideoSyncHarness;
using blackwall::audio::AvSyncEvidenceJson;
using blackwall::audio::AvSyncLiveRecorder;
using blackwall::audio::kAvSyncEvidenceSchema;
using blackwall::audio::NullOutputStep;
using blackwall::audio::SyncBudgets;
using blackwall::audio::SyncClock;
using blackwall::audio::SyncFailure;
using blackwall::audio::SyncFailureKind;
using blackwall::audio::SyncRunResult;

std::string g_self_exe;

bool DetailNames(const SyncFailure& failure, const char* clock_name, uint64_t sample) {
    if (failure.detail.find(clock_name) == std::string::npos) return false;
    if (failure.detail.find(std::to_string(sample)) == std::string::npos) return false;
    return true;
}

int64_t NominalFrameUs(uint64_t frame_index, uint32_t video_hz) {
    const int64_t numerator = static_cast<int64_t>(frame_index) * 1000000;
    return (numerator + static_cast<int64_t>(video_hz) / 2) / static_cast<int64_t>(video_hz);
}

int64_t RoundDivForTest(int64_t numerator, int64_t denominator) {
    if (denominator <= 0) return 0;
    if (numerator >= 0) return (numerator + denominator / 2) / denominator;
    return -((-numerator + denominator / 2) / denominator);
}

// The nominal audio callback time on the shared timeline, shifted by the
// configured clock skew exactly as the harness's default audio clock does.
int64_t AudioCallbackTimeUs(uint64_t callback_index, uint32_t sample_rate, uint32_t block,
                           int32_t skew_ppm) {
    const int64_t nominal_axis_us =
        RoundDivForTest(static_cast<int64_t>(callback_index) * static_cast<int64_t>(block) * 1000000,
                        static_cast<int64_t>(sample_rate));
    const int64_t rate_num = 1000000 + static_cast<int64_t>(skew_ppm);
    return RoundDivForTest(nominal_axis_us * 1000000, rate_num);
}

std::string TempPath(const char* name) {
    return (std::filesystem::path(BLACKWALL_BINARY_DIR) / name).string();
}

bool SetEnvText(const char* name, const char* value) {
#if defined(_WIN32)
    return _putenv_s(name, value) == 0;
#else
    return value && value[0] ? setenv(name, value, 1) == 0 : unsetenv(name) == 0;
#endif
}

std::string ReadTextFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

int RunTool(const std::string& exe, const std::vector<std::string>& args) {
#if defined(_WIN32)
    std::vector<const char*> argv;
    argv.push_back(exe.c_str());
    for (const std::string& arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    return static_cast<int>(_spawnv(_P_WAIT, exe.c_str(), argv.data()));
#else
    std::string command = "\"" + exe + "\"";
    for (const std::string& arg : args) command += " \"" + arg + "\"";
    const int result = std::system(command.c_str());
    return WIFEXITED(result) ? WEXITSTATUS(result) : -1;
#endif
}

struct LiveRunScript {
    uint32_t video_frames = 300;
    uint32_t sample_rate = 48000;
    uint32_t frames_per_audio_block = 480;
    uint32_t video_hz = 60;
    int32_t audio_clock_skew_ppm = 0;
};

// Drives the live feed through the real PresentPacer (injected clock and
// waits) and the null-output step function, with the audio callbacks
// interleaved on the same timeline the harness processes them.
void DriveLiveRun(AvSyncLiveRecorder& recorder, const LiveRunScript& script,
                  const std::function<uint32_t(uint64_t, uint32_t)>& callback) {
    using blackwall::gpu::PacingConfig;
    using blackwall::gpu::PacingMode;
    using blackwall::gpu::PresentPacer;

    int64_t now_us = 0;
    PresentPacer pacer;
    pacer.SetClock([&now_us] { return now_us; });
    pacer.SetTimerWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    pacer.SetSpinWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    pacer.SetLiveAvSyncRecorder(&recorder);
    PacingConfig pacing{};
    pacing.interval_us = 16667;
    pacing.refresh_hz = script.video_hz;
    pacing.mode = PacingMode::Even;
    pacing.stall_rebase_us = 2000;
    pacer.Configure(pacing);

    uint64_t next_callback = 0;
    for (uint64_t frame = 0; frame < script.video_frames; ++frame) {
        pacer.BeginFrame();
        const int64_t frame_time_us = now_us;
        for (;;) {
            const int64_t callback_time_us =
                AudioCallbackTimeUs(next_callback, script.sample_rate, script.frames_per_audio_block,
                                    script.audio_clock_skew_ppm);
            if (callback_time_us > frame_time_us) break;
            const uint32_t requested = script.frames_per_audio_block;
            const uint32_t produced = callback ? callback(next_callback, requested) : requested;
            NullOutputStep(recorder, callback_time_us, requested, produced);
            ++next_callback;
        }
        pacer.EndFrame(true);
    }
}

std::string PlayabilityRecordWithAudio(const std::string& audio_json) {
    std::string record =
        "{\"schema\":\"blackwall.playability.evidence/1\",\"title_id\":\"synthetic-av-sync\","
        "\"tier\":\"60fps\",\"boot_report\":{\"schema\":\"blackwall.boot-report/1\","
        "\"exit_class\":\"clean\",\"frames_presented\":300,\"device_lost\":false,\"fault\":null},"
        "\"sustained\":{\"presented_fps\":60.0,\"seconds\":60.0},"
        "\"pacing\":{\"p95_us\":16500,\"p99_us\":18000,\"hitches\":0,\"frames\":3600,"
        "\"seconds\":60.0},\"input\":{\"present\":true},"
        "\"audio\":";
    record += audio_json;
    record +=
        ",\"save\":{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\","
        "\"present\":true,\"write_count\":1,\"readback_count\":1,\"bytes_written\":64,"
        "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true},"
        "\"memory\":{\"measured\":true,\"peak_commit_bytes\":1000,\"budget_bytes\":2000,"
        "\"budget_status\":\"pass\"}}";
    return record;
}

// ---------------------------------------------------------------------------
// Nominal playback: both clocks at their configured rates stay in budget and
// the audio sample stays aligned with the presented frame.
// ---------------------------------------------------------------------------
void TestNominalPlayback() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 300;
    config.budgets.max_drift_samples = 4;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 4800;

    AudioVideoSyncHarness harness(config);
    const SyncRunResult result = harness.Run();

    SX_REQUIRE(result.within_budget);
    SX_REQUIRE(result.failures.empty());
    SX_REQUIRE(result.frames_presented == 300);
    SX_REQUIRE(result.samples_produced >= 239000);
    SX_REQUIRE(result.samples_played >= 239000);
    SX_REQUIRE(result.underrun_events == 0);
    SX_REQUIRE(result.overrun_events == 0);
    SX_REQUIRE(result.samples_dropped == 0);
    SX_REQUIRE(result.samples_missing == 0);
    SX_REQUIRE(result.max_queue_depth_samples <= 960);
    // At 48 kHz and 60 Hz a frame is 800 samples and the integer-microsecond
    // frame grid lands within one sample of it for the whole run.
    SX_REQUIRE(result.max_abs_drift_samples <= 1);
    SX_REQUIRE(result.worst_drift_sample > 0);

    // The same configuration run twice produces the same evidence text.
    AudioVideoSyncHarness second(config);
    const SyncRunResult again = second.Run();
    SX_REQUIRE(AvSyncEvidenceJson(result) == AvSyncEvidenceJson(again));
    std::printf("[test_audio_video_sync] nominal: 300 frames, max drift %lld sample(s)\n",
                static_cast<long long>(result.max_abs_drift_samples));
}

// ---------------------------------------------------------------------------
// The frames presented by the real PresentPacer schedule (an injected clock
// and injected waits) stay aligned with the audio sample.
// ---------------------------------------------------------------------------
void TestPresentPacerAlignment() {
    using blackwall::gpu::PacingConfig;
    using blackwall::gpu::PacingMode;
    using blackwall::gpu::PresentPacer;

    int64_t now_us = 0;
    PresentPacer pacer;
    pacer.SetClock([&now_us] { return now_us; });
    pacer.SetTimerWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    pacer.SetSpinWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    PacingConfig pacing{};
    pacing.interval_us = 16667;
    pacing.refresh_hz = 60;
    pacing.mode = PacingMode::Even;
    pacing.stall_rebase_us = 2000;
    pacer.Configure(pacing);

    std::vector<int64_t> frame_times;
    frame_times.reserve(300);
    for (int i = 0; i < 300; ++i) {
        pacer.BeginFrame();
        frame_times.push_back(now_us);
        pacer.EndFrame(true);
    }
    SX_REQUIRE(pacer.Snapshot().frames_presented == 300);
    SX_REQUIRE(frame_times.front() == 0);
    SX_REQUIRE(frame_times.back() > 4900000);

    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 300;
    config.budgets.max_drift_samples = 16;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 4800;

    AudioVideoSyncHarness harness(config);
    harness.SetFrameClock([&frame_times](uint64_t frame_index) {
        return frame_times[static_cast<size_t>(frame_index)];
    });
    const SyncRunResult result = harness.Run();
    SX_REQUIRE(result.within_budget);
    SX_REQUIRE(result.failures.empty());
    SX_REQUIRE(result.frames_presented == 300);
    SX_REQUIRE(result.max_abs_drift_samples <= 8);
    // The last presented frame is one pacer slot past the previous one, within
    // a few samples of the 800 samples a 60 Hz frame holds.
    SX_REQUIRE(result.samples_played >= 239000);
    std::printf("[test_audio_video_sync] pacer alignment: max drift %lld sample(s)\n",
                static_cast<long long>(result.max_abs_drift_samples));
}

// ---------------------------------------------------------------------------
// Clock skew: a fast or slow audio clock drifts against the frame clock and
// the failure names the audio clock and the sample where it was measured.
// ---------------------------------------------------------------------------
void TestClockSkew() {
    for (const int32_t skew : {2000, -2000}) {
        AudioVideoSyncConfig config{};
        config.sample_rate = 48000;
        config.frames_per_audio_block = 480;
        config.video_hz = 60;
        config.video_frames = 300;
        config.audio_clock_skew_ppm = skew;
        config.budgets.max_drift_samples = 48;
        config.budgets.max_underruns = 0;
        config.budgets.max_overruns = 0;
        config.budgets.max_queue_samples = 48000;

        AudioVideoSyncHarness harness(config);
        const SyncRunResult result = harness.Run();
        SX_REQUIRE(!result.within_budget);
        SX_REQUIRE(!result.failures.empty());
        const SyncFailure& first = result.failures.front();
        SX_REQUIRE(first.kind == SyncFailureKind::kDrift);
        SX_REQUIRE(first.clock == SyncClock::kAudio);
        SX_REQUIRE(first.measured > 48 || first.measured < -48);
        SX_REQUIRE(first.budget == 48);
        SX_REQUIRE(first.frame >= 1);
        SX_REQUIRE(first.sample > 0);
        SX_REQUIRE(DetailNames(first, "audio", first.sample));
        SX_REQUIRE(result.max_abs_drift_samples > 48);
        SX_REQUIRE(result.underrun_events == 0);
        SX_REQUIRE(result.overrun_events == 0);
        for (const SyncFailure& failure : result.failures) {
            SX_REQUIRE(failure.kind == SyncFailureKind::kDrift);
            SX_REQUIRE(failure.clock == SyncClock::kAudio);
        }
        std::printf("[test_audio_video_sync] skew %+d ppm: first drift %lld sample(s) at frame %llu "
                    "sample %llu\n",
                    skew, static_cast<long long>(first.measured),
                    static_cast<unsigned long long>(first.frame),
                    static_cast<unsigned long long>(first.sample));
    }
}

// ---------------------------------------------------------------------------
// A stalled audio thread: callbacks that produce nothing empty the queue and
// record underruns against the budget, naming the first missing sample.
// ---------------------------------------------------------------------------
void TestStalledAudioThread() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 120;
    config.budgets.max_drift_samples = 48;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 48000;

    AudioVideoSyncHarness harness(config);
    harness.SetAudioCallback([](uint64_t callback_index, uint32_t requested_samples) -> uint32_t {
        if (callback_index >= 10 && callback_index <= 14) return 0u;
        return requested_samples;
    });
    const SyncRunResult strict = harness.Run();
    SX_REQUIRE(!strict.within_budget);
    SX_REQUIRE(!strict.failures.empty());
    const SyncFailure& first = strict.failures.front();
    SX_REQUIRE(first.kind == SyncFailureKind::kUnderrun);
    SX_REQUIRE(first.clock == SyncClock::kAudio);
    SX_REQUIRE(first.sample == 4800);
    SX_REQUIRE(first.measured == 1);
    SX_REQUIRE(first.budget == 0);
    SX_REQUIRE(DetailNames(first, "audio", 4800));
    // The queue empties when callback 10 produces nothing; the next five
    // 480-sample blocks go missing in one contiguous underrun stretch, after
    // which the gap stays as a drift.
    SX_REQUIRE(strict.underrun_events == 1);
    SX_REQUIRE(strict.samples_missing == 2400);

    // The same stall inside a budget that allows it passes: the underrun is
    // counted and bounded, and the resulting drift is inside its own budget.
    AudioVideoSyncConfig slack = config;
    slack.budgets.max_underruns = 1;
    slack.budgets.max_drift_samples = 3000;
    AudioVideoSyncHarness bounded(slack);
    bounded.SetAudioCallback([](uint64_t callback_index, uint32_t requested_samples) -> uint32_t {
        if (callback_index >= 10 && callback_index <= 14) return 0u;
        return requested_samples;
    });
    const SyncRunResult allowed = bounded.Run();
    SX_REQUIRE(allowed.within_budget);
    SX_REQUIRE(allowed.failures.empty());
    SX_REQUIRE(allowed.underrun_events == 1);
    SX_REQUIRE(allowed.samples_missing == 2400);

    // One underrun past the allowed count fails again.
    AudioVideoSyncConfig tight = slack;
    tight.budgets.max_underruns = 0;
    AudioVideoSyncHarness past(tight);
    past.SetAudioCallback([](uint64_t callback_index, uint32_t requested_samples) -> uint32_t {
        if (callback_index >= 10 && callback_index <= 14) return 0u;
        return requested_samples;
    });
    const SyncRunResult over = past.Run();
    SX_REQUIRE(!over.within_budget);
    SX_REQUIRE(!over.failures.empty());
    SX_REQUIRE(over.failures.front().kind == SyncFailureKind::kUnderrun);
    SX_REQUIRE(over.failures.front().measured == 1);
    SX_REQUIRE(over.failures.front().budget == 0);

    std::printf("[test_audio_video_sync] stalled audio: %llu underruns, %llu samples missing\n",
                static_cast<unsigned long long>(strict.underrun_events),
                static_cast<unsigned long long>(strict.samples_missing));
}

// ---------------------------------------------------------------------------
// A burst of video frames: frames delivered far faster than the configured
// rate drift against the audio sample and the failure names the frame clock.
// ---------------------------------------------------------------------------
void TestVideoFrameBurst() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 90;
    config.budgets.max_drift_samples = 48;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 48000;

    AudioVideoSyncHarness harness(config);
    harness.SetFrameClock([](uint64_t frame_index) -> int64_t {
        if (frame_index < 60) return NominalFrameUs(frame_index, 60);
        // After frame 59 the clock jumps to one frame per 500 us for a burst.
        return NominalFrameUs(59, 60) + 16667 + static_cast<int64_t>(frame_index - 60) * 500;
    });
    const SyncRunResult result = harness.Run();
    SX_REQUIRE(!result.within_budget);
    SX_REQUIRE(!result.failures.empty());
    const SyncFailure& first = result.failures.front();
    SX_REQUIRE(first.kind == SyncFailureKind::kDrift);
    SX_REQUIRE(first.clock == SyncClock::kFrame);
    SX_REQUIRE(first.frame == 61);
    // Frame 61 lands at 1,000,500 us, where the audio device has played 48,024
    // samples while the nominal ratio expects 48,800 for the frame index.
    SX_REQUIRE(first.sample == 48024);
    SX_REQUIRE(first.measured == -776);
    SX_REQUIRE(first.budget == 48);
    SX_REQUIRE(DetailNames(first, "frame", 48024));
    SX_REQUIRE(result.frames_presented == 90);

    std::printf("[test_audio_video_sync] frame burst: first drift %lld sample(s) at frame %llu "
                "sample %llu\n",
                static_cast<long long>(first.measured),
                static_cast<unsigned long long>(first.frame),
                static_cast<unsigned long long>(first.sample));
}

// ---------------------------------------------------------------------------
// Overrun: a callback that offers more than the queue can hold drops the
// excess, records the overrun and names the first dropped sample.
// ---------------------------------------------------------------------------
void TestAudioOverrun() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 60;
    config.budgets.max_drift_samples = 48;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 960;

    AudioVideoSyncHarness harness(config);
    harness.SetAudioCallback([](uint64_t callback_index, uint32_t requested_samples) -> uint32_t {
        if (callback_index == 5) return 1441u;
        return requested_samples;
    });
    const SyncRunResult result = harness.Run();
    SX_REQUIRE(!result.within_budget);
    SX_REQUIRE(!result.failures.empty());
    const SyncFailure& first = result.failures.front();
    SX_REQUIRE(first.kind == SyncFailureKind::kOverrun);
    SX_REQUIRE(first.clock == SyncClock::kAudio);
    // Callbacks 0 to 4 offered 2,400 samples; callback 5 offered 1,441 of which
    // the 960-sample queue took 960 and dropped 481 starting at sample 3,360.
    SX_REQUIRE(first.sample == 3360);
    SX_REQUIRE(first.measured == 1);
    SX_REQUIRE(first.budget == 0);
    SX_REQUIRE(DetailNames(first, "audio", 3360));
    SX_REQUIRE(result.overrun_events == 1);
    SX_REQUIRE(result.samples_dropped == 481);
    SX_REQUIRE(result.max_queue_depth_samples == 960);
    SX_REQUIRE(result.underrun_events == 0);

    std::printf("[test_audio_video_sync] overrun: %llu sample(s) dropped at sample %llu\n",
                static_cast<unsigned long long>(result.samples_dropped),
                static_cast<unsigned long long>(first.sample));
}

// ---------------------------------------------------------------------------
// Evidence: the result serializes as one valid JSON document whose audio
// member the playability verifier accepts, for a passing and a failing run.
// ---------------------------------------------------------------------------
void TestEvidenceDocument() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 300;
    config.audio_clock_skew_ppm = 2000;
    config.budgets.max_drift_samples = 48;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 48000;

    AudioVideoSyncHarness failing_harness(config);
    const SyncRunResult failing = failing_harness.Run();
    SX_REQUIRE(!failing.within_budget);
    const std::string failing_evidence = AvSyncEvidenceJson(failing);

    blackwall::diag::Json doc;
    std::string parse_error;
    SX_REQUIRE(blackwall::diag::Json::Parse(failing_evidence, &doc, &parse_error));
    SX_REQUIRE(doc.Find("schema") != nullptr);
    SX_REQUIRE(doc.Find("schema")->text == kAvSyncEvidenceSchema);
    SX_REQUIRE(doc.Find("present") != nullptr && doc.Find("present")->boolean);
    SX_REQUIRE(doc.Find("within_budget") != nullptr && !doc.Find("within_budget")->boolean);
    const blackwall::diag::Json* failures = doc.Find("failures");
    SX_REQUIRE(failures != nullptr && !failures->array.empty());
    const blackwall::diag::Json* first_failure = &failures->array.front();
    SX_REQUIRE(first_failure->Find("clock") != nullptr);
    SX_REQUIRE(first_failure->Find("clock")->text == "audio");
    SX_REQUIRE(first_failure->Find("kind") != nullptr);
    SX_REQUIRE(first_failure->Find("kind")->text == "drift");
    SX_REQUIRE(first_failure->Find("sample") != nullptr);

    // A nominal run passes, and its evidence object works as the `audio`
    // member of a playability run evidence record.
    AudioVideoSyncConfig nominal = config;
    nominal.audio_clock_skew_ppm = 0;
    AudioVideoSyncHarness nominal_harness(nominal);
    const SyncRunResult passing = nominal_harness.Run();
    SX_REQUIRE(passing.within_budget);
    const std::string passing_evidence = AvSyncEvidenceJson(passing);

    const std::string record = PlayabilityRecordWithAudio(passing_evidence);
    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(record);
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    const blackwall::bench::PlayabilityCriterionResult* audio =
        verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(audio != nullptr);
    SX_REQUIRE(audio->passed);
    SX_REQUIRE(verdict.missing_fields.empty());

    // The failing run's evidence still records audio present, with its verdict
    // false so a consumer can tell the run did not meet its budgets.
    SX_REQUIRE(failing_evidence.find("\"present\": true") != std::string::npos);
    SX_REQUIRE(failing_evidence.find("\"within_budget\": false") != std::string::npos);
    SX_REQUIRE(passing_evidence.find("\"within_budget\": true") != std::string::npos);
    std::printf("[test_audio_video_sync] evidence: %zu byte passing document, playability audio "
                "criterion passes\n",
                passing_evidence.size());
}

// ---------------------------------------------------------------------------
// Issue #619: the live feed. The real PresentPacer schedule and the
// null-output step function drive one shared recorder on injected clocks; a
// nominal run stays in budget, skew and stall produce the harness shapes, two
// runs are byte-identical and switch off opens nothing.
// ---------------------------------------------------------------------------
void TestLiveFeedNominalAndDeterminism() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 300;
    config.budgets.max_drift_samples = 16;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 4800;

    LiveRunScript script{};
    AvSyncLiveRecorder first(config);
    DriveLiveRun(first, script, nullptr);
    const SyncRunResult result = first.Result();
    SX_REQUIRE(result.within_budget);
    SX_REQUIRE(result.failures.empty());
    SX_REQUIRE(result.frames_presented == 300);
    SX_REQUIRE(result.audio_callbacks >= 490);
    SX_REQUIRE(result.samples_produced >= 239000);
    SX_REQUIRE(result.samples_played >= 239000);
    SX_REQUIRE(result.underrun_events == 0);
    SX_REQUIRE(result.overrun_events == 0);
    SX_REQUIRE(result.samples_dropped == 0);
    SX_REQUIRE(result.samples_missing == 0);
    SX_REQUIRE(result.max_queue_depth_samples <= 960);
    SX_REQUIRE(result.max_abs_drift_samples <= 8);
    SX_REQUIRE(result.worst_drift_sample > 0);

    AvSyncLiveRecorder second(config);
    DriveLiveRun(second, script, nullptr);
    SX_REQUIRE(first.EvidenceJson() == second.EvidenceJson());
    std::printf("[test_audio_video_sync] live nominal: 300 frames, %llu callbacks, max drift %lld "
                "sample(s), two runs byte-identical\n",
                static_cast<unsigned long long>(result.audio_callbacks),
                static_cast<long long>(result.max_abs_drift_samples));
}

void TestLiveFeedNoteAudioFormat() {
    AudioVideoSyncConfig config{};
    config.budgets.max_drift_samples = 16;
    config.budgets.max_queue_samples = 4800;
    AvSyncLiveRecorder recorder(config);
    recorder.NoteAudioFormat(44100, 441);
    const AudioVideoSyncConfig updated = recorder.Config();
    SX_REQUIRE(updated.sample_rate == 44100);
    SX_REQUIRE(updated.frames_per_audio_block == 441);

    LiveRunScript script{};
    script.sample_rate = 44100;
    script.frames_per_audio_block = 441;
    script.video_frames = 180;
    DriveLiveRun(recorder, script, nullptr);
    const SyncRunResult result = recorder.Result();
    SX_REQUIRE(result.within_budget);
    SX_REQUIRE(result.failures.empty());
    SX_REQUIRE(result.frames_presented == 180);
    SX_REQUIRE(result.audio_callbacks >= 290);

    // A format change after the first event is ignored: the timeline keeps one
    // rate pair.
    recorder.NoteAudioFormat(48000, 480);
    SX_REQUIRE(recorder.Config().sample_rate == 44100);
    SX_REQUIRE(recorder.Config().frames_per_audio_block == 441);
    std::printf("[test_audio_video_sync] live format note: 44100 Hz / 441 frames, max drift %lld\n",
                static_cast<long long>(result.max_abs_drift_samples));
}

void TestLiveFeedClockSkewShapes() {
    for (const int32_t skew : {2000, -2000}) {
        AudioVideoSyncConfig config{};
        config.sample_rate = 48000;
        config.frames_per_audio_block = 480;
        config.video_hz = 60;
        config.video_frames = 300;
        config.audio_clock_skew_ppm = skew;
        config.budgets.max_drift_samples = 48;
        config.budgets.max_underruns = 0;
        config.budgets.max_overruns = 0;
        config.budgets.max_queue_samples = 48000;

        LiveRunScript script{};
        script.audio_clock_skew_ppm = skew;
        AvSyncLiveRecorder recorder(config);
        DriveLiveRun(recorder, script, nullptr);
        const SyncRunResult result = recorder.Result();
        SX_REQUIRE(!result.within_budget);
        SX_REQUIRE(!result.failures.empty());
        const SyncFailure& first = result.failures.front();
        SX_REQUIRE(first.kind == SyncFailureKind::kDrift);
        SX_REQUIRE(first.clock == SyncClock::kAudio);
        SX_REQUIRE(first.measured > 48 || first.measured < -48);
        SX_REQUIRE(first.budget == 48);
        SX_REQUIRE(first.frame >= 1);
        SX_REQUIRE(first.sample > 0);
        SX_REQUIRE(DetailNames(first, "audio", first.sample));
        SX_REQUIRE(result.max_abs_drift_samples > 48);
        SX_REQUIRE(result.underrun_events == 0);
        SX_REQUIRE(result.overrun_events == 0);
        for (const SyncFailure& failure : result.failures) {
            SX_REQUIRE(failure.kind == SyncFailureKind::kDrift);
            SX_REQUIRE(failure.clock == SyncClock::kAudio);
        }
        std::printf("[test_audio_video_sync] live skew %+d ppm: first drift %lld at frame %llu "
                    "sample %llu\n",
                    skew, static_cast<long long>(first.measured),
                    static_cast<unsigned long long>(first.frame),
                    static_cast<unsigned long long>(first.sample));
    }
}

void TestLiveFeedStalledAudioShapes() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 120;
    config.budgets.max_drift_samples = 48;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 48000;
    LiveRunScript script{};
    script.video_frames = 120;
    const auto stalled = [](uint64_t callback_index, uint32_t requested) -> uint32_t {
        if (callback_index >= 10 && callback_index <= 14) return 0u;
        return requested;
    };

    AvSyncLiveRecorder strict(config);
    DriveLiveRun(strict, script, stalled);
    const SyncRunResult strict_result = strict.Result();
    SX_REQUIRE(!strict_result.within_budget);
    SX_REQUIRE(!strict_result.failures.empty());
    const SyncFailure& first = strict_result.failures.front();
    SX_REQUIRE(first.kind == SyncFailureKind::kUnderrun);
    SX_REQUIRE(first.clock == SyncClock::kAudio);
    SX_REQUIRE(first.sample == 4800);
    SX_REQUIRE(first.measured == 1);
    SX_REQUIRE(first.budget == 0);
    SX_REQUIRE(DetailNames(first, "audio", 4800));
    SX_REQUIRE(strict_result.underrun_events == 1);
    SX_REQUIRE(strict_result.samples_missing == 2400);

    AudioVideoSyncConfig slack = config;
    slack.budgets.max_underruns = 1;
    slack.budgets.max_drift_samples = 3000;
    AvSyncLiveRecorder allowed(slack);
    DriveLiveRun(allowed, script, stalled);
    const SyncRunResult allowed_result = allowed.Result();
    SX_REQUIRE(allowed_result.within_budget);
    SX_REQUIRE(allowed_result.failures.empty());
    SX_REQUIRE(allowed_result.underrun_events == 1);
    SX_REQUIRE(allowed_result.samples_missing == 2400);
    std::printf("[test_audio_video_sync] live stall: %llu underrun(s), %llu samples missing, first at "
                "sample %llu\n",
                static_cast<unsigned long long>(strict_result.underrun_events),
                static_cast<unsigned long long>(strict_result.samples_missing),
                static_cast<unsigned long long>(first.sample));
}

void TestLiveFeedOverrunShape() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 60;
    config.budgets.max_drift_samples = 48;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 960;
    LiveRunScript script{};
    script.video_frames = 60;
    const auto burst = [](uint64_t callback_index, uint32_t requested) -> uint32_t {
        if (callback_index == 5) return 1441u;
        return requested;
    };
    AvSyncLiveRecorder recorder(config);
    DriveLiveRun(recorder, script, burst);
    const SyncRunResult result = recorder.Result();
    SX_REQUIRE(!result.within_budget);
    SX_REQUIRE(!result.failures.empty());
    const SyncFailure& first = result.failures.front();
    SX_REQUIRE(first.kind == SyncFailureKind::kOverrun);
    SX_REQUIRE(first.clock == SyncClock::kAudio);
    SX_REQUIRE(first.sample == 3360);
    SX_REQUIRE(first.measured == 1);
    SX_REQUIRE(first.budget == 0);
    SX_REQUIRE(DetailNames(first, "audio", 3360));
    SX_REQUIRE(result.overrun_events == 1);
    SX_REQUIRE(result.samples_dropped == 481);
    SX_REQUIRE(result.max_queue_depth_samples == 960);
    SX_REQUIRE(result.underrun_events == 0);
    std::printf("[test_audio_video_sync] live overrun: %llu sample(s) dropped at sample %llu\n",
                static_cast<unsigned long long>(result.samples_dropped),
                static_cast<unsigned long long>(first.sample));
}

void TestLiveFeedEvidenceAndCheckpoints() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 300;
    config.budgets.max_drift_samples = 16;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 4800;
    const std::string path = TempPath("test_audio_video_sync_live_feed.json");
    std::remove(path.c_str());

    LiveRunScript script{};
    AvSyncLiveRecorder recorder(config, path);
    DriveLiveRun(recorder, script, nullptr);
    SX_REQUIRE(std::filesystem::exists(path));
    const std::string checkpoint = ReadTextFile(path);
    SX_REQUIRE(!checkpoint.empty());
    blackwall::diag::Json checkpoint_doc;
    std::string parse_error;
    SX_REQUIRE(blackwall::diag::Json::Parse(checkpoint, &checkpoint_doc, &parse_error));
    SX_REQUIRE(checkpoint_doc.Find("schema") != nullptr &&
               checkpoint_doc.Find("schema")->text == kAvSyncEvidenceSchema);
    SX_REQUIRE(checkpoint_doc.Find("present") != nullptr &&
               checkpoint_doc.Find("present")->boolean);
    SX_REQUIRE(checkpoint_doc.Find("within_budget") != nullptr &&
               checkpoint_doc.Find("within_budget")->boolean);
    const blackwall::diag::Json* checkpoint_frames = checkpoint_doc.Find("frames_presented");
    SX_REQUIRE(checkpoint_frames != nullptr && checkpoint_frames->number > 0 &&
               checkpoint_frames->number < 300);

    SX_REQUIRE(recorder.Finish());
    SX_REQUIRE(recorder.Finish());
    const std::string final_text = ReadTextFile(path);
    SX_REQUIRE(!final_text.empty());
    SX_REQUIRE(recorder.EvidenceJson() == final_text);
    blackwall::diag::Json final_doc;
    SX_REQUIRE(blackwall::diag::Json::Parse(final_text, &final_doc, &parse_error));
    SX_REQUIRE(final_doc.Find("schema") != nullptr &&
               final_doc.Find("schema")->text == kAvSyncEvidenceSchema);
    SX_REQUIRE(final_doc.Find("present") != nullptr && final_doc.Find("present")->boolean);
    SX_REQUIRE(final_doc.Find("within_budget") != nullptr &&
               final_doc.Find("within_budget")->boolean);
    const blackwall::diag::Json* final_frames = final_doc.Find("frames_presented");
    SX_REQUIRE(final_frames != nullptr && final_frames->number == 300);

    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecordWithAudio(final_text));
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    const blackwall::bench::PlayabilityCriterionResult* audio =
        verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(audio != nullptr && audio->passed);
    SX_REQUIRE(verdict.missing_fields.empty());
    std::printf("[test_audio_video_sync] live evidence: checkpoint at frame %lld, final at %lld "
                "frame(s), playability audio criterion passes\n",
                static_cast<long long>(checkpoint_frames->number),
                static_cast<long long>(final_frames->number));
    std::remove(path.c_str());
}

// ---------------------------------------------------------------------------
// Issue #933: the guest XAudio2 output path. The same timeline is driven
// through the guest feed: the real PresentPacer for the frames and one guest
// voice that queues its frames at the submission boundary and reports one pass
// per host processing pass. No audio device is opened.
// ---------------------------------------------------------------------------
void DriveGuestRun(AvSyncLiveRecorder& recorder, const LiveRunScript& script,
                   const std::function<uint32_t(uint64_t, uint32_t)>& callback) {
    using blackwall::gpu::PacingConfig;
    using blackwall::gpu::PacingMode;
    using blackwall::gpu::PresentPacer;

    int64_t now_us = 0;
    PresentPacer pacer;
    pacer.SetClock([&now_us] { return now_us; });
    pacer.SetTimerWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    pacer.SetSpinWait([&now_us](int64_t deadline_us) {
        if (deadline_us > now_us) now_us = deadline_us;
    });
    pacer.SetLiveAvSyncRecorder(&recorder);
    PacingConfig pacing{};
    pacing.interval_us = 16667;
    pacing.refresh_hz = script.video_hz;
    pacing.mode = PacingMode::Even;
    pacing.stall_rebase_us = 2000;
    pacer.Configure(pacing);

    blackwall::audio::GuestAvSyncFeed feed(&recorder);
    feed.NoteVoiceFormat(script.sample_rate);
    uint64_t next_callback = 0;
    for (uint64_t frame = 0; frame < script.video_frames; ++frame) {
        pacer.BeginFrame();
        const int64_t frame_time_us = now_us;
        for (;;) {
            const int64_t callback_time_us =
                AudioCallbackTimeUs(next_callback, script.sample_rate, script.frames_per_audio_block,
                                    script.audio_clock_skew_ppm);
            if (callback_time_us > frame_time_us) break;
            const uint32_t requested = script.frames_per_audio_block;
            const uint32_t produced = callback ? callback(next_callback, requested) : requested;
            feed.NoteFramesQueued(produced);  // the guest submission boundary
            feed.Step(callback_time_us);      // one host processing pass
            ++next_callback;
        }
        pacer.EndFrame(true);
    }
}

void TestLiveFeedGuestOutputPath() {
    AudioVideoSyncConfig config{};
    config.sample_rate = 48000;
    config.frames_per_audio_block = 480;
    config.video_hz = 60;
    config.video_frames = 300;
    config.budgets.max_drift_samples = 16;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 4800;

    // A scripted guest submission sequence on the real pacer timeline produces
    // the same evidence document as the null output path for the same script.
    LiveRunScript script{};
    AvSyncLiveRecorder null_run(config, "");
    DriveLiveRun(null_run, script, nullptr);
    AvSyncLiveRecorder guest_run(config, "");
    DriveGuestRun(guest_run, script, nullptr);
    const SyncRunResult result = guest_run.Result();
    SX_REQUIRE(result.within_budget);
    SX_REQUIRE(result.failures.empty());
    SX_REQUIRE(result.frames_presented == 300);
    SX_REQUIRE(result.audio_callbacks >= 490);
    SX_REQUIRE(result.samples_produced >= 239000);
    SX_REQUIRE(result.samples_played >= 239000);
    SX_REQUIRE(result.underrun_events == 0);
    SX_REQUIRE(result.overrun_events == 0);
    SX_REQUIRE(result.samples_dropped == 0);
    SX_REQUIRE(result.samples_missing == 0);
    SX_REQUIRE(result.max_abs_drift_samples <= 8);
    SX_REQUIRE(guest_run.EvidenceJson() == null_run.EvidenceJson());

    // The guest feed notes the voice format once: a later voice format does not
    // move the timeline's rate pair, and a second run of the same script is
    // byte-identical.
    {
        blackwall::audio::GuestAvSyncFeed feed(&guest_run);
        SX_REQUIRE(feed.Armed());
        SX_REQUIRE(!feed.Step(1000));  // no voice format noted yet: no pass
        feed.NoteVoiceFormat(44100);
        SX_REQUIRE(feed.frames_per_block() == 441);
    }
    SX_REQUIRE(guest_run.Config().sample_rate == 48000);
    SX_REQUIRE(guest_run.Config().frames_per_audio_block == 480);
    AvSyncLiveRecorder guest_again(config, "");
    DriveGuestRun(guest_again, script, nullptr);
    SX_REQUIRE(guest_again.EvidenceJson() == guest_run.EvidenceJson());

    // Starvation: five guest passes that queue nothing empty the queue into one
    // contiguous 2400-sample underrun at sample 4800, named on the audio clock,
    // with the same shape the null output stall records.
    {
        AudioVideoSyncConfig stall_config = config;
        stall_config.video_frames = 120;
        stall_config.budgets.max_queue_samples = 48000;
        LiveRunScript stall_script{};
        stall_script.video_frames = 120;
        const auto stalled = [](uint64_t callback_index, uint32_t requested) -> uint32_t {
            if (callback_index >= 10 && callback_index <= 14) return 0u;
            return requested;
        };
        AvSyncLiveRecorder guest_stall(stall_config, "");
        DriveGuestRun(guest_stall, stall_script, stalled);
        const SyncRunResult stalled_result = guest_stall.Result();
        SX_REQUIRE(!stalled_result.within_budget);
        SX_REQUIRE(!stalled_result.failures.empty());
        const SyncFailure& first = stalled_result.failures.front();
        SX_REQUIRE(first.kind == SyncFailureKind::kUnderrun);
        SX_REQUIRE(first.clock == SyncClock::kAudio);
        SX_REQUIRE(first.sample == 4800);
        SX_REQUIRE(first.measured == 1);
        SX_REQUIRE(stalled_result.underrun_events == 1);
        SX_REQUIRE(stalled_result.samples_missing == 2400);
        AvSyncLiveRecorder null_stall(stall_config, "");
        DriveLiveRun(null_stall, stall_script, stalled);
        SX_REQUIRE(guest_stall.EvidenceJson() == null_stall.EvidenceJson());
        std::printf("[test_audio_video_sync] guest stall: %llu underrun(s), %llu samples missing, "
                    "first at sample %llu\n",
                    static_cast<unsigned long long>(stalled_result.underrun_events),
                    static_cast<unsigned long long>(stalled_result.samples_missing),
                    static_cast<unsigned long long>(first.sample));
    }

    // Submission boundary overrun: a guest buffer burst of 1441 frames against
    // a 960-frame queue ceiling drops 481 samples at sample 3360, named on the
    // audio clock, exactly as the null output overrun records.
    {
        AudioVideoSyncConfig burst_config = config;
        burst_config.video_frames = 60;
        burst_config.budgets.max_drift_samples = 48;
        burst_config.budgets.max_queue_samples = 960;
        LiveRunScript burst_script{};
        burst_script.video_frames = 60;
        const auto burst = [](uint64_t callback_index, uint32_t requested) -> uint32_t {
            if (callback_index == 5) return 1441u;
            return requested;
        };
        AvSyncLiveRecorder guest_burst(burst_config, "");
        DriveGuestRun(guest_burst, burst_script, burst);
        const SyncRunResult burst_result = guest_burst.Result();
        SX_REQUIRE(!burst_result.within_budget);
        SX_REQUIRE(!burst_result.failures.empty());
        const SyncFailure& first = burst_result.failures.front();
        SX_REQUIRE(first.kind == SyncFailureKind::kOverrun);
        SX_REQUIRE(first.clock == SyncClock::kAudio);
        SX_REQUIRE(first.sample == 3360);
        SX_REQUIRE(first.measured == 1);
        SX_REQUIRE(burst_result.overrun_events == 1);
        SX_REQUIRE(burst_result.samples_dropped == 481);
        SX_REQUIRE(burst_result.max_queue_depth_samples == 960);
        std::printf("[test_audio_video_sync] guest overrun: %llu sample(s) dropped at sample %llu\n",
                    static_cast<unsigned long long>(burst_result.samples_dropped),
                    static_cast<unsigned long long>(first.sample));
    }

    // One run, one output path: after the null output engine records a pass the
    // guest feed's pass is refused, and after a guest pass the null output
    // engine records nothing, so the same pass is never counted twice.
    {
        AvSyncLiveRecorder shared(config, "");
        blackwall::audio::GuestAvSyncFeed feed(&shared);
        feed.NoteVoiceFormat(48000);
        NullOutputStep(shared, 0, 480, 480);
        feed.NoteFramesQueued(480);
        SX_REQUIRE(!feed.Step(10000));
        SX_REQUIRE(feed.queued_frames() == 480);  // kept, not lost to a refused pass
        SX_REQUIRE(shared.Result().audio_callbacks == 1);
        SX_REQUIRE(shared.Result().samples_produced == 480);

        AvSyncLiveRecorder reverse(config, "");
        blackwall::audio::GuestAvSyncFeed reverse_feed(&reverse);
        reverse_feed.NoteVoiceFormat(48000);
        reverse_feed.NoteFramesQueued(480);
        SX_REQUIRE(reverse_feed.Step(0));
        NullOutputStep(reverse, 10000, 480, 480);
        SX_REQUIRE(reverse.Result().audio_callbacks == 1);
        SX_REQUIRE(reverse.Result().samples_produced == 480);
    }

    // The switch off path: a feed with no recorder records nothing and takes no
    // pass, and the guest evidence document passes the playability audio
    // criterion as the record's audio member.
    {
        blackwall::audio::GuestAvSyncFeed off(nullptr);
        SX_REQUIRE(!off.Armed());
        off.NoteVoiceFormat(48000);
        off.NoteFramesQueued(480);
        SX_REQUIRE(!off.Step(0));
        SX_REQUIRE(off.queued_frames() == 480);
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecordWithAudio(guest_run.EvidenceJson()));
        SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
        const blackwall::bench::PlayabilityCriterionResult* audio =
            verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
        SX_REQUIRE(audio != nullptr && audio->passed);
        SX_REQUIRE(verdict.missing_fields.empty());
    }
    std::printf("[test_audio_video_sync] guest output path: 300 frames, %llu callbacks, max drift "
                "%lld sample(s), same document as the null output, no double counting\n",
                static_cast<unsigned long long>(result.audio_callbacks),
                static_cast<long long>(result.max_abs_drift_samples));
}

void TestLiveFeedFrameOnlyRunWithinBudget() {
    // Issue #923 and #948: a live run that presented frames but fed no audio
    // pass writes one AV-sync document. The audio device never started, so no
    // played position exists to measure drift against: the document stays
    // within budget with zero failures rather than recording drift against an
    // audio timeline that never ran, and the audio member passes the
    // playability audio_present criterion on its quality fields.
    AudioVideoSyncConfig config{};
    config.budgets.max_drift_samples = 48;
    config.budgets.max_underruns = 0;
    config.budgets.max_overruns = 0;
    config.budgets.max_queue_samples = 48000;
    const std::string path = TempPath("test_audio_video_sync_frame_only.json");
    std::remove(path.c_str());
    AvSyncLiveRecorder recorder(config, path);
    recorder.RecordFrame(0, 0, true);
    recorder.RecordFrame(16667, 1, true);
    SX_REQUIRE(recorder.Finish());
    const SyncRunResult result = recorder.Result();
    SX_REQUIRE(result.within_budget);
    SX_REQUIRE(result.failures.empty());
    SX_REQUIRE(result.frames_presented == 2);
    SX_REQUIRE(result.audio_callbacks == 0);
    SX_REQUIRE(result.samples_played == 0);
    SX_REQUIRE(result.underrun_events == 0);
    SX_REQUIRE(result.overrun_events == 0);
    SX_REQUIRE(result.max_abs_drift_samples == 0);
    SX_REQUIRE(result.worst_drift_samples == 0);
    const std::string text = ReadTextFile(path);
    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecordWithAudio(text));
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    const blackwall::bench::PlayabilityCriterionResult* audio =
        verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(audio != nullptr && audio->passed);
    SX_REQUIRE(audio->detail.find("within its sync budget") != std::string::npos);

    // One audio pass starts the device, and a starving run is still judged: a
    // second frame at 16667 us with no samples played drifts 800 samples past
    // the 48-sample budget and the criterion fails on the quality fields.
    AvSyncLiveRecorder starving(config, path);
    starving.RecordAudioPass(0, 480, 0);
    starving.RecordFrame(0, 0, true);
    starving.RecordFrame(16667, 1, true);
    SX_REQUIRE(starving.Finish());
    const SyncRunResult starving_result = starving.Result();
    SX_REQUIRE(!starving_result.within_budget);
    SX_REQUIRE(!starving_result.failures.empty());
    SX_REQUIRE(starving_result.audio_callbacks == 1);
    const std::string starving_text = ReadTextFile(path);
    const blackwall::bench::PlayabilityVerdict starving_verdict =
        blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecordWithAudio(starving_text));
    SX_REQUIRE(starving_verdict.status == blackwall::bench::PlayabilityStatus::kCriteriaFailed);
    const blackwall::bench::PlayabilityCriterionResult* starving_audio =
        starving_verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(starving_audio != nullptr && !starving_audio->passed);
    SX_REQUIRE(starving_audio->detail.find("within_budget=false") != std::string::npos);
    std::remove(path.c_str());
    std::printf("[test_audio_video_sync] live frame-only: 2 frames, no audio pass, within budget, "
                "audio_present passes; a started starving device still fails\n");
}

void TestLiveFeedSwitchOff() {
    const std::string path = TempPath("test_audio_video_sync_unarmed.json");
    std::remove(path.c_str());
    SX_REQUIRE(SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", ""));
    const int rc = RunTool(g_self_exe, {"--unarmed-child", path});
    SX_REQUIRE(rc == 0);
    SX_REQUIRE(!std::filesystem::exists(path));
    SX_REQUIRE(AvSyncLiveRecorder::FromEnvironment() == nullptr);
    SX_REQUIRE(!blackwall::audio::FinishAvSyncEvidenceFromEnvironment());
    std::printf("[test_audio_video_sync] live switch off: no recorder, no file, no extra clock call\n");
}

void TestRunEvidenceAvSyncPathArmingAndSkip() {
    const std::string directory = TempPath("test_audio_video_sync_run_dir_arm");
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    SX_REQUIRE(!ec);
    const std::string expected = blackwall::RunEvidenceDirectoryPath(
        directory, blackwall::kRunEvidenceAvSyncFile);
    std::filesystem::remove(expected, ec);

    // Unset or empty switch with a run directory: published to av-sync.json.
    SX_REQUIRE(SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", ""));
    SX_REQUIRE(blackwall::PublishRunEvidenceAvSyncPath(directory) == expected);
    const char* armed = std::getenv("BLACKWALL_AV_SYNC_EVIDENCE");
    SX_REQUIRE(armed != nullptr && expected == armed);

    // An explicit caller value wins and is left untouched.
    const std::string caller_path = TempPath("test_audio_video_sync_caller_av_sync.json");
    std::remove(caller_path.c_str());
    SX_REQUIRE(SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", caller_path.c_str()));
    SX_REQUIRE(blackwall::PublishRunEvidenceAvSyncPath(directory) == caller_path);
    const char* kept = std::getenv("BLACKWALL_AV_SYNC_EVIDENCE");
    SX_REQUIRE(kept != nullptr && caller_path == kept);

    // An empty directory leaves the switch untouched.
    SX_REQUIRE(SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", ""));
    SX_REQUIRE(blackwall::PublishRunEvidenceAvSyncPath("").empty());
    const char* unarmed = std::getenv("BLACKWALL_AV_SYNC_EVIDENCE");
    SX_REQUIRE(unarmed == nullptr || unarmed[0] == '\0');

    // Armed to the directory path but with neither a frame nor an audio pass:
    // the finish answers false and leaves the document absent (skip case).
    SX_REQUIRE(blackwall::PublishRunEvidenceAvSyncPath(directory) == expected);
    const int rc = RunTool(g_self_exe, {"--armed-skip-child", expected});
    SX_REQUIRE(rc == 0);
    SX_REQUIRE(!std::filesystem::exists(expected));
    SX_REQUIRE(SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", ""));
    std::filesystem::remove_all(directory, ec);
    std::printf("[test_audio_video_sync] run-dir arming: directory path, caller wins, empty "
                "directory untouched, no-event finish leaves no document\n");
}

void TestLiveFeedArmedEnvironment() {
    const std::string path = TempPath("test_audio_video_sync_armed.json");
    std::remove(path.c_str());
    SX_REQUIRE(SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", path.c_str()));
    const int rc = RunTool(g_self_exe, {"--armed-child", path});
    SX_REQUIRE(SetEnvText("BLACKWALL_AV_SYNC_EVIDENCE", ""));
    SX_REQUIRE(rc == 0);
    SX_REQUIRE(std::filesystem::exists(path));
    const std::string text = ReadTextFile(path);
    SX_REQUIRE(!text.empty());
    blackwall::diag::Json doc;
    std::string parse_error;
    SX_REQUIRE(blackwall::diag::Json::Parse(text, &doc, &parse_error));
    SX_REQUIRE(doc.Find("schema") != nullptr && doc.Find("schema")->text == kAvSyncEvidenceSchema);
    SX_REQUIRE(doc.Find("present") != nullptr && doc.Find("present")->boolean);
    SX_REQUIRE(doc.Find("within_budget") != nullptr && doc.Find("within_budget")->boolean);
    const blackwall::diag::Json* frames = doc.Find("frames_presented");
    SX_REQUIRE(frames != nullptr && frames->number >= 90);
    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecordWithAudio(text));
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    const blackwall::bench::PlayabilityCriterionResult* audio =
        verdict.Find(blackwall::bench::PlayabilityCriterion::AudioPresent);
    SX_REQUIRE(audio != nullptr && audio->passed);
    SX_REQUIRE(verdict.missing_fields.empty());
    std::printf("[test_audio_video_sync] live armed run: %lld frame(s), document passes the "
                "playability audio criterion\n",
                static_cast<long long>(frames->number));
    std::remove(path.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    // Child modes for the environment switch. Its answer is cached once per
    // process, so the armed and unarmed checks each run in their own child.
    if (argc >= 3 && std::strcmp(argv[1], "--armed-child") == 0) {
        using blackwall::audio::AvSyncLiveRecorder;
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        AvSyncLiveRecorder* recorder = AvSyncLiveRecorder::FromEnvironment();
        if (recorder == nullptr) return 1;
        recorder->NoteAudioFormat(48000, 480);
        int64_t now_us = 0;
        PresentPacer pacer;
        pacer.SetClock([&now_us] { return now_us; });
        pacer.SetTimerWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        pacer.SetSpinWait([&now_us](int64_t deadline_us) {
            if (deadline_us > now_us) now_us = deadline_us;
        });
        PacingConfig pacing{};
        pacing.interval_us = 16667;
        pacing.refresh_hz = 60;
        pacing.mode = PacingMode::Even;
        pacing.stall_rebase_us = 2000;
        pacer.Configure(pacing);
        uint64_t next_callback = 0;
        for (uint64_t frame = 0; frame < 90; ++frame) {
            pacer.BeginFrame();
            const int64_t frame_time_us = now_us;
            for (;;) {
                const int64_t callback_time_us = AudioCallbackTimeUs(next_callback, 48000, 480, 0);
                if (callback_time_us > frame_time_us) break;
                NullOutputStep(*recorder, callback_time_us, 480, 480);
                ++next_callback;
            }
            pacer.EndFrame(true);
        }
        if (!blackwall::audio::FinishAvSyncEvidenceFromEnvironment()) return 2;
        if (!std::filesystem::exists(argv[2])) return 3;
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--armed-skip-child") == 0) {
        using blackwall::audio::AvSyncLiveRecorder;
        AvSyncLiveRecorder* recorder = AvSyncLiveRecorder::FromEnvironment();
        if (recorder == nullptr) return 1;
        if (blackwall::audio::FinishAvSyncEvidenceFromEnvironment()) return 2;
        if (std::filesystem::exists(argv[2])) return 3;
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--unarmed-child") == 0) {
        using blackwall::audio::AvSyncLiveRecorder;
        using blackwall::gpu::PacingConfig;
        using blackwall::gpu::PacingMode;
        using blackwall::gpu::PresentPacer;
        if (AvSyncLiveRecorder::FromEnvironment() != nullptr) return 1;
        const auto run_pacer = [](AvSyncLiveRecorder* recorder, int* clock_calls) {
            int64_t now_us = 0;
            PresentPacer pacer;
            pacer.SetClock([&now_us, clock_calls] {
                ++(*clock_calls);
                return now_us;
            });
            pacer.SetTimerWait([&now_us](int64_t deadline_us) {
                if (deadline_us > now_us) now_us = deadline_us;
            });
            pacer.SetSpinWait([&now_us](int64_t deadline_us) {
                if (deadline_us > now_us) now_us = deadline_us;
            });
            if (recorder != nullptr) pacer.SetLiveAvSyncRecorder(recorder);
            PacingConfig pacing{};
            pacing.interval_us = 16667;
            pacing.refresh_hz = 60;
            pacing.mode = PacingMode::Even;
            pacing.stall_rebase_us = 2000;
            pacer.Configure(pacing);
            for (int frame = 0; frame < 5; ++frame) {
                pacer.BeginFrame();
                pacer.EndFrame(true);
            }
        };
        int unarmed_calls = 0;
        run_pacer(nullptr, &unarmed_calls);
        if (blackwall::audio::FinishAvSyncEvidenceFromEnvironment()) return 2;
        if (std::filesystem::exists(argv[2])) return 3;
        AudioVideoSyncConfig config{};
        AvSyncLiveRecorder recorder(config, "");
        int recorder_calls = 0;
        run_pacer(&recorder, &recorder_calls);
        if (recorder_calls != unarmed_calls) return 4;
        return 0;
    }

    g_self_exe = argv[0];
    TestNominalPlayback();
    TestPresentPacerAlignment();
    TestClockSkew();
    TestStalledAudioThread();
    TestVideoFrameBurst();
    TestAudioOverrun();
    TestEvidenceDocument();
    TestLiveFeedNominalAndDeterminism();
    TestLiveFeedNoteAudioFormat();
    TestLiveFeedClockSkewShapes();
    TestLiveFeedStalledAudioShapes();
    TestLiveFeedOverrunShape();
    TestLiveFeedGuestOutputPath();
    TestLiveFeedEvidenceAndCheckpoints();
    TestLiveFeedFrameOnlyRunWithinBudget();
    TestLiveFeedSwitchOff();
    TestRunEvidenceAvSyncPathArmingAndSkip();
    TestLiveFeedArmedEnvironment();
    std::printf("[test_audio_video_sync] OK\n");
    return 0;
}
