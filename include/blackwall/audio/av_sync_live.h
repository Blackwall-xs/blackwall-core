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
// a fake callback to replay the null-output timeline deterministically.
void NullOutputStep(AvSyncLiveRecorder& recorder, int64_t timestamp_us,
                    uint32_t requested_samples, uint32_t produced_samples);

// Writes the process-wide document to the path BLACKWALL_AV_SYNC_EVIDENCE
// names at run end, when at least one frame or audio pass was observed.
// Answers whether a document reached the file. With the switch off or unset
// opens no file and returns false.
bool FinishAvSyncEvidenceFromEnvironment();

}  // namespace blackwall::audio

#endif  // BLACKWALL_AUDIO_AV_SYNC_LIVE_H
