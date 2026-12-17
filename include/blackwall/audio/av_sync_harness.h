// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #586: the audio and video sync harness.
//
// A presented frame and the audio sample the output has played are expected to
// line up at the nominal ratio of the two rates (at 60 Hz and 48 kHz, frame k
// belongs with sample 800 * k). The real frame clock and the real audio clock
// are independent oscillators, so that alignment drifts, and a late audio
// callback starves the device while a fast one overruns the queue. This harness
// makes both clocks injectable, drives a synthetic frame schedule and a
// synthetic audio callback against them, and judges the run against explicit
// drift, underrun and overrun budgets.
//
// Determinism is the point: the harness reads no host clock, starts no thread,
// opens no audio device and touches no title. Every event timestamp comes from
// the injected clocks, and every timestamp comes from the same arithmetic on
// every run, so a failure names the offending clock, frame and sample exactly.
// The frame clock is the reference timeline; the audio clock consumes samples
// at `sample_rate` shifted by `audio_clock_skew_ppm` against that timeline.
//
// The result can be emitted as one `blackwall.av-sync.evidence/1` JSON document
// (AvSyncEvidenceJson). Its `present` member is the boolean the Stage 4
// playability record's `audio.present` field reads, so the document can stand
// in for that member of a `blackwall.playability.evidence/1` record as is.

#ifndef BLACKWALL_AUDIO_AV_SYNC_HARNESS_H
#define BLACKWALL_AUDIO_AV_SYNC_HARNESS_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace blackwall::audio {

// The schema tag of the evidence document this harness emits.
inline constexpr const char* kAvSyncEvidenceSchema = "blackwall.av-sync.evidence/1";

// The clock a failure is attributed to: the video frame clock or the audio
// sample clock. Every failure and evidence entry names one.
enum class SyncClock : uint8_t {
    kFrame = 0,
    kAudio = 1,
};

// `frame` or `audio`.
const char* SyncClockName(SyncClock clock) noexcept;

// The budget a failure broke.
enum class SyncFailureKind : uint8_t {
    kDrift = 0,
    kUnderrun = 1,
    kOverrun = 2,
};

// `drift`, `underrun` or `overrun`.
const char* SyncFailureKindName(SyncFailureKind kind) noexcept;

// The explicit budgets a run is judged against. A run is within budget when no
// budget is exceeded.
struct SyncBudgets {
    // Largest absolute sample-to-frame drift allowed, in samples. The default
    // is 1 ms at 48 kHz.
    uint32_t max_drift_samples = 48;
    // Largest number of underrun events allowed (one contiguous stretch where
    // the device wanted samples and the queue was empty).
    uint32_t max_underruns = 0;
    // Largest number of overrun events allowed (a callback offered more than
    // the queue ceiling could hold).
    uint32_t max_overruns = 0;
    // Queue ceiling in samples; a production past it drops the excess and is
    // an overrun. The default is one second at 48 kHz.
    uint32_t max_queue_samples = 48000;
};

// One synthetic run: the rates both clocks run at, the number of video frames
// to present, the audio clock skew against the frame clock and the budgets.
struct AudioVideoSyncConfig {
    uint32_t sample_rate = 48000;
    // Samples the synthetic audio callback is asked for at each callback.
    uint32_t frames_per_audio_block = 480;
    // Video frame rate on the frame clock.
    uint32_t video_hz = 60;
    // How many frames the run presents. Frame 0 anchors the timeline.
    uint64_t video_frames = 120;
    // The audio clock's rate against the frame clock, in parts per million.
    // Positive means the audio clock runs fast: it consumes and produces
    // samples faster than the nominal ratio, so the audio position runs ahead
    // of the frame expectation.
    int32_t audio_clock_skew_ppm = 0;
    SyncBudgets budgets{};
};

// One budget violation. `clock` is the offending clock and `sample` the audio
// sample index where the violation was measured or first seen; `detail` states
// both in one sentence.
struct SyncFailure {
    SyncFailureKind kind = SyncFailureKind::kDrift;
    SyncClock clock = SyncClock::kAudio;
    // The presented frame the violation was measured at. For an underrun or
    // overrun between frames this is the next frame the run had not presented.
    uint64_t frame = 0;
    // For a drift: the audio sample position played when the frame was
    // presented. For an underrun: the first sample the device did not get.
    // For an overrun: the first sample the queue had to drop.
    uint64_t sample = 0;
    // The measurement against its budget: the signed drift in samples for a
    // drift, or the event count against its limit for an underrun or overrun.
    int64_t measured = 0;
    int64_t budget = 0;
    std::string detail;
};

// Everything one run measured.
struct SyncRunResult {
    bool within_budget = true;
    AudioVideoSyncConfig config{};
    uint64_t frames_presented = 0;
    uint64_t audio_callbacks = 0;
    // Samples offered by the callback, played by the device, dropped by an
    // overrun and missing to an underrun.
    uint64_t samples_produced = 0;
    uint64_t samples_played = 0;
    uint64_t samples_dropped = 0;
    uint64_t samples_missing = 0;
    uint64_t underrun_events = 0;
    uint64_t overrun_events = 0;
    uint64_t max_queue_depth_samples = 0;
    // The worst absolute drift and where it was measured.
    int64_t max_abs_drift_samples = 0;
    int64_t worst_drift_samples = 0;
    uint64_t worst_drift_frame = 0;
    uint64_t worst_drift_sample = 0;
    // The budget violations in event order, capped at kMaxRecordedFailures
    // entries. `within_budget` still reflects every violation past the cap.
    std::vector<SyncFailure> failures;
};

// At most this many failures are kept in a result; the counters and the
// budget verdict are not capped.
inline constexpr size_t kMaxRecordedFailures = 64;

class AudioVideoSyncHarness {
public:
    // Frame clock: the timestamp in microseconds on the shared timeline at
    // which frame `frame_index` is presented. The default is the nominal
    // video_hz grid starting at 0.
    using FrameClockFn = std::function<int64_t(uint64_t frame_index)>;
    // Audio clock: the timestamp in microseconds on the shared timeline at
    // which audio callback `callback_index` runs. The default is the nominal
    // sample-rate grid shifted by audio_clock_skew_ppm.
    using AudioClockFn = std::function<int64_t(uint64_t callback_index)>;
    // The synthetic audio callback: answers how many samples the title
    // produced at callback `callback_index` when the device asked for
    // `requested_samples`. Zero models a stalled audio thread; a value above
    // the queue ceiling models an overrun. The default fills the request.
    using AudioCallbackFn = std::function<uint32_t(uint64_t callback_index, uint32_t requested_samples)>;

    explicit AudioVideoSyncHarness(AudioVideoSyncConfig config = {});

    const AudioVideoSyncConfig& Config() const noexcept { return config_; }

    // Replaces the default clock or callback. An empty function restores the
    // default.
    void SetFrameClock(FrameClockFn clock);
    void SetAudioClock(AudioClockFn clock);
    void SetAudioCallback(AudioCallbackFn callback);

    // Drives the whole run deterministically and returns what it measured. The
    // harness can be run again: each Run starts from an empty queue and frame 0.
    SyncRunResult Run();

private:
    int64_t DefaultFrameTimeUs(uint64_t frame_index) const;
    int64_t DefaultAudioTimeUs(uint64_t callback_index) const;

    AudioVideoSyncConfig config_;
    FrameClockFn frame_clock_;
    AudioClockFn audio_clock_;
    AudioCallbackFn audio_callback_;
};

// The result as one `blackwall.av-sync.evidence/1` JSON document. `present` is
// true (the run recorded audio evidence) and `within_budget` is the verdict;
// `failures` carries each recorded failure with its clock name and sample. The
// document has no user path, no timing dependence and no title data.
std::string AvSyncEvidenceJson(const SyncRunResult& result);

}  // namespace blackwall::audio

#endif  // BLACKWALL_AUDIO_AV_SYNC_HARNESS_H
