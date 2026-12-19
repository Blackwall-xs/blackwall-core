// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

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

#include "blackwall/bench/playability.h"
#include "blackwall/gpu/present_pacing.h"
#include "blackwall/runtime/diag_mcp.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using blackwall::audio::AudioVideoSyncConfig;
using blackwall::audio::AudioVideoSyncHarness;
using blackwall::audio::AvSyncEvidenceJson;
using blackwall::audio::kAvSyncEvidenceSchema;
using blackwall::audio::SyncBudgets;
using blackwall::audio::SyncClock;
using blackwall::audio::SyncFailure;
using blackwall::audio::SyncFailureKind;
using blackwall::audio::SyncRunResult;

bool DetailNames(const SyncFailure& failure, const char* clock_name, uint64_t sample) {
    if (failure.detail.find(clock_name) == std::string::npos) return false;
    if (failure.detail.find(std::to_string(sample)) == std::string::npos) return false;
    return true;
}

int64_t NominalFrameUs(uint64_t frame_index, uint32_t video_hz) {
    const int64_t numerator = static_cast<int64_t>(frame_index) * 1000000;
    return (numerator + static_cast<int64_t>(video_hz) / 2) / static_cast<int64_t>(video_hz);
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

    std::string record =
        "{\"schema\":\"blackwall.playability.evidence/1\",\"title_id\":\"synthetic-av-sync\","
        "\"tier\":\"60fps\",\"boot_report\":{\"schema\":\"blackwall.boot-report/1\","
        "\"exit_class\":\"clean\",\"frames_presented\":300,\"device_lost\":false,\"fault\":null},"
        "\"sustained\":{\"presented_fps\":60.0,\"seconds\":60.0},"
        "\"pacing\":{\"p95_us\":16500,\"p99_us\":18000,\"hitches\":0,\"frames\":3600,"
        "\"seconds\":60.0},\"input\":{\"present\":true},"
        "\"audio\":";
    record += passing_evidence;
    record +=
        ",\"save\":{\"schema\":\"blackwall.save-evidence/1\",\"key\":\"save-0123456789abcdef\","
        "\"present\":true,\"write_count\":1,\"readback_count\":1,\"bytes_written\":64,"
        "\"sequence\":4,\"readback_ok\":true,\"restart_ok\":true},"
        "\"memory\":{\"measured\":true,\"peak_commit_bytes\":1000,\"budget_bytes\":2000}}";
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

}  // namespace

int main() {
    TestNominalPlayback();
    TestPresentPacerAlignment();
    TestClockSkew();
    TestStalledAudioThread();
    TestVideoFrameBurst();
    TestAudioOverrun();
    TestEvidenceDocument();
    std::printf("[test_audio_video_sync] OK\n");
    return 0;
}
