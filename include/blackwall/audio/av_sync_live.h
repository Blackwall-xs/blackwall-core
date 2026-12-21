// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #619: the live audio and video sync evidence feed.
//
// The deterministic harness of issue #586 measures drift, underruns and
// overruns from injected clocks, but nothing live fed it: the present pacer
// and the null XAudio2 output had no shared recorder. This module adds the
// live feed behind the class B switch `BLACKWALL_AV_SYNC_EVIDENCE` (a non-empty
// path, off by default). The pacer reports each closed frame from
// `PresentPacer::EndFrame` on its own monotonic clock and the null output
// reports each 10 ms pass on the same steady clock; the feed accumulates the
// same counters and failures as `AudioVideoSyncHarness` with bounded memory
// (fixed counters and a fixed failure cap) and emits the same
// `blackwall.av-sync.evidence/1` document through `AvSyncEvidenceJson`, so it
// drops into a playability record as the `audio` member unchanged.
//
// A shim is a DLL with its own copy of this module (blackwall_core is a static
// library), so the live state lives in one page every module of the process
// maps, keyed by the process id, the same shape input_evidence.cpp uses.
// With the switch unset the recorder is a cached null pointer: the pacer and
// the output engine do one pointer check per frame or pass, open no file and
// read no extra clock.

#ifndef BLACKWALL_AUDIO_AV_SYNC_LIVE_H
#define BLACKWALL_AUDIO_AV_SYNC_LIVE_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "blackwall/audio/av_sync_harness.h"

namespace blackwall::audio {

// The environment switch: a non-empty path arms the live feed and names the
// file the evidence document is written to on each periodic checkpoint and at
// run end. Unset or empty leaves the feed off.
inline constexpr char kAvSyncEvidenceSwitchName[] = "BLACKWALL_AV_SYNC_EVIDENCE";

// How far apart periodic checkpoints are on the shared clock, in microseconds.
inline constexpr int64_t kAvSyncEvidenceCheckpointIntervalUs = 1000000;

// Issue #933: which output path feeds the live accumulator. The null XAudio2
// output engine reports its own 10 ms passes and the guest XAudio2 output path
// reports the guest source voices' queued frames; one run is fed by one path,
// whichever reports a pass first, so the same pass is never recorded twice.
enum class AvSyncFeedOwner : uint8_t {
    kNone = 0,
    kNullOutput = 1,
    kGuestOutput = 2,
};

// The live accumulator: the same drift, underrun and overrun bookkeeping as
// AudioVideoSyncHarness, driven by live frame and audio-pass events on one
// shared clock instead of a synthetic schedule. Memory is bounded: counters
// only plus the fixed kMaxRecordedFailures array.
class LiveAvSyncFeed {
public:
    explicit LiveAvSyncFeed(AudioVideoSyncConfig config = {});
    ~LiveAvSyncFeed();
    LiveAvSyncFeed(const LiveAvSyncFeed&) = delete;
    LiveAvSyncFeed& operator=(const LiveAvSyncFeed&) = delete;

    AudioVideoSyncConfig Config() const;
    // Takes the nominal rate pair from the active audio device format before
    // any event is recorded; a format reported after the first event is
    // ignored, so the timeline keeps one rate pair.
    void NoteAudioFormat(uint32_t sample_rate, uint32_t frames_per_audio_block);
    // One frame the present pacer closed: its index and timestamp on the
    // shared clock. A refused present consumes time but is not counted as a
    // presented frame and checks no drift. Drift is judged only after an audio
    // pass has started the audio device; a frame-only run records no drift.
    void RecordFrame(int64_t timestamp_us, uint64_t frame_index, bool presented);
    // One null-output pass: the device consumes up to timestamp_us, the
    // callback was asked for requested_samples and produced produced_samples.
    void RecordAudioPass(int64_t timestamp_us, uint32_t requested_samples,
                         uint32_t produced_samples);
    // Issue #933: one pass of the named output path. The first path that
    // reports a pass owns the shared feed for the rest of the run, so a process
    // that runs both the null output engine and the guest output path never
    // records the same pass twice. Answers false when the other path owns it.
    bool RecordOutputPass(AvSyncFeedOwner owner, int64_t timestamp_us,
                          uint32_t requested_samples, uint32_t produced_samples);
    SyncRunResult Result() const;
    std::string EvidenceJson() const;

private:
    friend class AvSyncLiveRecorder;
    struct Impl;
    explicit LiveAvSyncFeed(Impl* shared_impl);
    std::unique_ptr<Impl> impl_;
};

// The recorder owns one live feed that mirrors the harness arithmetic with
// the nominal rate pair from the active audio device format. A direct
// instance is used by tests; FromEnvironment answers the process-wide recorder
// attached to the shared page, or nullptr with the switch off.
class AvSyncLiveRecorder {
public:
    explicit AvSyncLiveRecorder(AudioVideoSyncConfig config = {},
                                std::string output_path = {});
    ~AvSyncLiveRecorder();
    AvSyncLiveRecorder(const AvSyncLiveRecorder&) = delete;
    AvSyncLiveRecorder& operator=(const AvSyncLiveRecorder&) = delete;

    // The process-wide recorder, or nullptr when BLACKWALL_AV_SYNC_EVIDENCE is
    // unset or empty. The answer is cached once per module.
    static AvSyncLiveRecorder* FromEnvironment();

    AudioVideoSyncConfig Config() const;
    void NoteAudioFormat(uint32_t sample_rate, uint32_t frames_per_audio_block);
    void RecordFrame(int64_t timestamp_us, uint64_t frame_index, bool presented);
    void RecordAudioPass(int64_t timestamp_us, uint32_t requested_samples,
                         uint32_t produced_samples);
    // Issue #933: one pass of the named output path, refused (false) once the
    // other path owns the feed.
    bool RecordOutputPass(AvSyncFeedOwner owner, int64_t timestamp_us,
                          uint32_t requested_samples, uint32_t produced_samples);
    // Writes the final evidence document to the output path. Idempotent.
    bool Finish();
    SyncRunResult Result() const;
    std::string EvidenceJson() const;

private:
    struct SharedTag {};
    AvSyncLiveRecorder(SharedTag, LiveAvSyncFeed::Impl* shared_impl, std::string output_path);
    void CheckpointIfDue(int64_t timestamp_us);
    bool WriteDocument(bool summary);

    std::unique_ptr<LiveAvSyncFeed> feed_;
    std::string output_path_;
    bool finished_ = false;
    bool wrote_ = false;
    bool have_checkpoint_ = false;
    int64_t last_checkpoint_us_ = 0;
};

// Issue #625: the audio buffer health the diagnostic HUD shows, 0-100 percent,
// read from the shared live sync page: the share of the queue budget the null
// output's queue holds at this moment. Zero when no audio pass has been
// recorded yet, so a HUD line is never printed for a value nobody measured.
float LiveAudioBufferHealthPercent();

// One 10 ms pass of the null output engine expressed for the live feed. The
// output engine calls it once per pass; a test drives the same function with
// a fake callback to replay the null-output timeline deterministically. The
// first null-output pass claims the shared feed for the null path.
void NullOutputStep(AvSyncLiveRecorder& recorder, int64_t timestamp_us,
                    uint32_t requested_samples, uint32_t produced_samples);

// The steady clock every live pass timestamp is read from, the same
// std::chrono::steady_clock the present pacer reads by default. The guest
// output path reads it once per host processing pass and never per sample.
int64_t AvSyncSteadyNowUs();

// Issue #933: one guest XAudio2 engine's production into the live feed, the
// guest output path's counterpart of the null output's 10 ms pass. The guest
// shim owns one per engine while BLACKWALL_AV_SYNC_EVIDENCE names a path: the
// source voices report their format once, each source buffer the host voice
// accepts adds its frames at the guest submission boundary, and each host
// processing pass reports the frames queued since the previous pass as one
// live audio pass on the shared steady clock. Frames queued past the live queue
// ceiling are dropped and counted as an overrun on the pass that reports them,
// the same accounting the null output engine's queue has. Device consumption is
// modelled by the live accumulator from the pass timestamps, so the guest path
// reads no extra clock per sample. With the switch off the recorder is null and
// every call is one null check that reads no clock; a test drives the same
// object with a scripted submission sequence, so the guest accounting is unit
// tested with no audio device.
class GuestAvSyncFeed {
public:
    GuestAvSyncFeed() = default;
    explicit GuestAvSyncFeed(AvSyncLiveRecorder* recorder) noexcept;
    GuestAvSyncFeed(const GuestAvSyncFeed&) = delete;
    GuestAvSyncFeed& operator=(const GuestAvSyncFeed&) = delete;

    // True when a recorder is behind the feed (the evidence switch is on).
    bool Armed() const noexcept { return recorder_ != nullptr; }
    // The active source voice format, reported once: the live feed keeps the
    // first rate pair it is given and ignores a later change. The pass block is
    // the voice's 10 ms quantum at that rate (480 samples at 48 kHz).
    void NoteVoiceFormat(uint32_t sample_rate) noexcept;
    // Submission boundary: the frames of one buffer the host voice accepted.
    void NoteFramesQueued(uint32_t frames) noexcept;
    // One host processing pass at timestamp_us: reports the frames queued since
    // the previous pass against the voice's 10 ms block. Answers whether a pass
    // reached the recorder: false with the switch off, before a voice format is
    // noted, or when the null output engine owns the shared feed.
    bool Step(int64_t timestamp_us) noexcept;

    uint32_t sample_rate() const noexcept { return sample_rate_.load(std::memory_order_relaxed); }
    uint32_t frames_per_block() const noexcept {
        return frames_per_block_.load(std::memory_order_relaxed);
    }
    uint64_t queued_frames() const noexcept { return queued_frames_.load(std::memory_order_relaxed); }

private:
    AvSyncLiveRecorder* recorder_ = nullptr;
    std::atomic<uint32_t> sample_rate_{0};
    std::atomic<uint32_t> frames_per_block_{0};
    std::atomic<uint64_t> queued_frames_{0};
};

// Writes the process-wide document to the path BLACKWALL_AV_SYNC_EVIDENCE
// names at run end, when at least one frame or audio pass was observed.
// Answers whether a document reached the file. With the switch off or unset
// opens no file and returns false.
bool FinishAvSyncEvidenceFromEnvironment();

}  // namespace blackwall::audio

#endif  // BLACKWALL_AUDIO_AV_SYNC_LIVE_H
