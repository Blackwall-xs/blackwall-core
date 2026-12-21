// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #619: the live audio and video sync evidence feed. The arithmetic
// mirrors AudioVideoSyncHarness so the live document keeps the exact failure
// shapes the deterministic harness tests assert.

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/audio/av_sync_live.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

#include "blackwall/core/atomic_write.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall::audio {
namespace {

constexpr int64_t kUsPerSecond = 1000000;
constexpr int64_t kConsumeDenominator = 1000000000000LL;
constexpr int64_t kMaxConsumeStepUs = 1000000;
constexpr int32_t kMaxAbsSkewPpm = 500000;
constexpr size_t kDetailCapacity = 256;

int64_t ClipSkew(int32_t ppm) {
    if (ppm > kMaxAbsSkewPpm) return kMaxAbsSkewPpm;
    if (ppm < -kMaxAbsSkewPpm) return -kMaxAbsSkewPpm;
    return ppm;
}

int64_t RoundDiv(int64_t numerator, int64_t denominator) {
    if (denominator <= 0) return 0;
    if (numerator >= 0) return (numerator + denominator / 2) / denominator;
    return -((-numerator + denominator / 2) / denominator);
}

int64_t Abs64(int64_t value) { return value < 0 ? -value : value; }

uint64_t ExpectedSamplesForFrame(uint64_t frame_index, uint32_t sample_rate, uint32_t video_hz) {
    const uint64_t numerator = frame_index * static_cast<uint64_t>(sample_rate) +
                               static_cast<uint64_t>(video_hz) / 2;
    return numerator / static_cast<uint64_t>(video_hz);
}

// One recorded failure in the bounded live state.
struct LiveFailureSlot {
    uint32_t kind;
    uint32_t clock;
    uint64_t frame;
    uint64_t sample;
    int64_t measured;
    int64_t budget;
    char detail[kDetailCapacity];
};

// The bounded live accumulator, plain data so it can live in the process-wide
// shared page every shim module maps. Accessed only under the owning lock.
struct LiveAvSyncState {
    uint32_t initialized;
    uint32_t sample_rate;
    uint32_t frames_per_audio_block;
    uint32_t video_hz;
    int32_t audio_clock_skew_ppm;
    SyncBudgets budgets;
    uint32_t within_budget;
    uint32_t device_started;
    uint32_t have_frame;
    uint32_t have_audio;
    uint32_t in_underrun;
    int64_t frame_origin_us;
    int64_t audio_origin_us;
    int64_t device_time_us;
    int64_t consume_remainder;
    int64_t queue_samples;
    int64_t last_audio_time_us;
    uint64_t last_audio_index;
    uint64_t frames_presented;
    uint64_t audio_callbacks;
    uint64_t samples_produced;
    uint64_t samples_played;
    uint64_t samples_dropped;
    uint64_t samples_missing;
    uint64_t underrun_events;
    uint64_t overrun_events;
    uint64_t max_queue_depth_samples;
    int64_t max_abs_drift_samples;
    int64_t worst_drift_samples;
    uint64_t worst_drift_frame;
    uint64_t worst_drift_sample;
    uint64_t produced_samples;
    uint64_t next_frame_index;
    uint64_t failure_count;
    // Issue #933: the output path that owns the feed (AvSyncFeedOwner); 0 until
    // one reports a pass.
    uint32_t feed_owner;
    LiveFailureSlot failures[kMaxRecordedFailures];
};

static_assert(std::is_trivially_copyable<LiveAvSyncState>::value,
              "the shared live sync state must be trivially copyable");

struct SharedPage {
    std::atomic<uint32_t> lock;
    LiveAvSyncState state;
};

void InitState(LiveAvSyncState& state, const AudioVideoSyncConfig& config) {
    state = LiveAvSyncState{};
    state.initialized = 1;
    state.sample_rate = config.sample_rate != 0 ? config.sample_rate : 48000;
    state.frames_per_audio_block =
        config.frames_per_audio_block != 0 ? config.frames_per_audio_block : 480;
    state.video_hz = config.video_hz != 0 ? config.video_hz : 60;
    state.audio_clock_skew_ppm = config.audio_clock_skew_ppm;
    state.budgets = config.budgets;
    state.within_budget = 1;
}

void InitDefaults(LiveAvSyncState& state) {
    AudioVideoSyncConfig config{};
    InitState(state, config);
}

void EnsureInitialized(LiveAvSyncState& state) {
    if (state.initialized == 0) InitDefaults(state);
}

AudioVideoSyncConfig ConfigOf(const LiveAvSyncState& state) {
    AudioVideoSyncConfig config{};
    config.sample_rate = state.sample_rate;
    config.frames_per_audio_block = state.frames_per_audio_block;
    config.video_hz = state.video_hz;
    config.audio_clock_skew_ppm = state.audio_clock_skew_ppm;
    config.budgets = state.budgets;
    return config;
}

void RecordFailureLocked(LiveAvSyncState& state, SyncFailureKind kind, SyncClock clock,
                         uint64_t frame, uint64_t sample, int64_t measured, int64_t budget,
                         const char* detail) {
    state.within_budget = 0;
    if (state.failure_count >= kMaxRecordedFailures) return;
    LiveFailureSlot& slot = state.failures[state.failure_count];
    slot.kind = static_cast<uint32_t>(kind);
    slot.clock = static_cast<uint32_t>(clock);
    slot.frame = frame;
    slot.sample = sample;
    slot.measured = measured;
    slot.budget = budget;
    std::snprintf(slot.detail, sizeof(slot.detail), "%s", detail);
    ++state.failure_count;
}

void ConsumeTo(LiveAvSyncState& state, int64_t target_us) {
    if (!state.device_started || target_us <= state.device_time_us) return;
    int64_t delta = target_us - state.device_time_us;
    state.device_time_us = target_us;
    const int64_t sample_rate = state.sample_rate;
    const int64_t rate_num = kUsPerSecond + ClipSkew(state.audio_clock_skew_ppm);
    while (delta > 0) {
        const int64_t step = std::min(delta, kMaxConsumeStepUs);
        delta -= step;
        const int64_t total = step * sample_rate * rate_num + state.consume_remainder;
        const int64_t due = total / kConsumeDenominator;
        state.consume_remainder = total % kConsumeDenominator;
        if (due <= 0) continue;
        const int64_t consumed = std::min<int64_t>(due, state.queue_samples);
        state.queue_samples -= consumed;
        state.samples_played += static_cast<uint64_t>(consumed);
        const int64_t missing = due - consumed;
        if (missing > 0) {
            if (state.in_underrun == 0) {
                state.in_underrun = 1;
                ++state.underrun_events;
                if (state.underrun_events > state.budgets.max_underruns) {
                    char detail[kDetailCapacity];
                    std::snprintf(
                        detail, sizeof(detail),
                        "underrun on audio clock at sample %llu: %lld sample(s) missing, "
                        "%llu event(s) over budget %u",
                        static_cast<unsigned long long>(state.samples_played),
                        static_cast<long long>(missing),
                        static_cast<unsigned long long>(state.underrun_events),
                        state.budgets.max_underruns);
                    RecordFailureLocked(state, SyncFailureKind::kUnderrun, SyncClock::kAudio,
                                        state.next_frame_index, state.samples_played,
                                        static_cast<int64_t>(state.underrun_events),
                                        static_cast<int64_t>(state.budgets.max_underruns),
                                        detail);
                }
            }
            state.samples_missing += static_cast<uint64_t>(missing);
        } else if (consumed > 0) {
            state.in_underrun = 0;
        }
    }
}

void FeedFrameLocked(LiveAvSyncState& state, int64_t timestamp_us, uint64_t frame_index,
                     bool presented) {
    EnsureInitialized(state);
    if (state.have_frame == 0) {
        state.have_frame = 1;
        state.frame_origin_us = timestamp_us;
    }
    ConsumeTo(state, timestamp_us);
    if (!presented) {
        state.next_frame_index = frame_index + 1;
        return;
    }
    // Drift is measured against the audio device's played position, which only
    // exists once an audio pass has started the device (ConsumeTo advances
    // nothing before that). A frame-only run has no audio timeline to be out of
    // budget against, so it records no drift failure; a run with any audio pass
    // is judged exactly as before.
    if (state.device_started == 0) {
        ++state.frames_presented;
        state.next_frame_index = frame_index + 1;
        return;
    }
    const uint64_t expected =
        ExpectedSamplesForFrame(frame_index, state.sample_rate, state.video_hz);
    const int64_t drift = static_cast<int64_t>(state.samples_played) - static_cast<int64_t>(expected);
    const int64_t abs_drift = Abs64(drift);
    if (abs_drift > state.max_abs_drift_samples) {
        state.max_abs_drift_samples = abs_drift;
        state.worst_drift_samples = drift;
        state.worst_drift_frame = frame_index;
        state.worst_drift_sample = state.samples_played;
    }
    if (abs_drift > static_cast<int64_t>(state.budgets.max_drift_samples)) {
        const int64_t frame_offset = timestamp_us - state.frame_origin_us;
        const int64_t nominal_frame_offset =
            RoundDiv(static_cast<int64_t>(frame_index) * kUsPerSecond,
                     static_cast<int64_t>(state.video_hz));
        const int64_t frame_deviation = Abs64(frame_offset - nominal_frame_offset);
        int64_t audio_deviation = 0;
        if (state.have_audio != 0) {
            const int64_t audio_offset = state.last_audio_time_us - state.audio_origin_us;
            const int64_t nominal_audio_offset = RoundDiv(
                static_cast<int64_t>(state.last_audio_index) *
                    static_cast<int64_t>(state.frames_per_audio_block) * kUsPerSecond,
                static_cast<int64_t>(state.sample_rate));
            audio_deviation = Abs64(audio_offset - nominal_audio_offset);
        }
        const SyncClock clock =
            frame_deviation > audio_deviation ? SyncClock::kFrame : SyncClock::kAudio;
        char detail[kDetailCapacity];
        std::snprintf(detail, sizeof(detail),
                      "drift on %s clock at frame %llu sample %llu: played %llu sample(s), "
                      "%lld from the %llu expected for the frame (budget %u)",
                      SyncClockName(clock), static_cast<unsigned long long>(frame_index),
                      static_cast<unsigned long long>(state.samples_played),
                      static_cast<unsigned long long>(state.samples_played),
                      static_cast<long long>(drift),
                      static_cast<unsigned long long>(expected),
                      state.budgets.max_drift_samples);
        RecordFailureLocked(state, SyncFailureKind::kDrift, clock, frame_index,
                            state.samples_played, drift,
                            static_cast<int64_t>(state.budgets.max_drift_samples), detail);
    }
    ++state.frames_presented;
    state.next_frame_index = frame_index + 1;
}

void FeedAudioPassLocked(LiveAvSyncState& state, int64_t timestamp_us, uint32_t requested_samples,
                         uint32_t produced_samples) {
    (void)requested_samples;
    EnsureInitialized(state);
    if (state.have_audio == 0) {
        state.have_audio = 1;
        state.audio_origin_us = timestamp_us;
        if (state.device_started == 0) {
            state.device_started = 1;
            state.device_time_us = timestamp_us;
        }
    }
    ConsumeTo(state, timestamp_us);
    const int64_t capacity = std::max<int64_t>(
        0, static_cast<int64_t>(state.budgets.max_queue_samples) - state.queue_samples);
    const int64_t produced = static_cast<int64_t>(produced_samples);
    const int64_t accepted = std::min<int64_t>(produced, capacity);
    const int64_t dropped = produced - accepted;
    const uint64_t production_index = state.produced_samples;
    state.queue_samples += accepted;
    state.samples_produced += produced_samples;
    state.produced_samples += produced_samples;
    state.max_queue_depth_samples = std::max<uint64_t>(
        state.max_queue_depth_samples, static_cast<uint64_t>(state.queue_samples));
    if (dropped > 0) {
        const uint64_t first_dropped = production_index + static_cast<uint64_t>(accepted);
        ++state.overrun_events;
        state.samples_dropped += static_cast<uint64_t>(dropped);
        if (state.overrun_events > state.budgets.max_overruns) {
            char detail[kDetailCapacity];
            std::snprintf(
                detail, sizeof(detail),
                "overrun on audio clock at sample %llu: %lld sample(s) dropped, "
                "%llu event(s) over budget %u",
                static_cast<unsigned long long>(first_dropped),
                static_cast<long long>(dropped),
                static_cast<unsigned long long>(state.overrun_events),
                state.budgets.max_overruns);
            RecordFailureLocked(state, SyncFailureKind::kOverrun, SyncClock::kAudio,
                                state.next_frame_index, first_dropped,
                                static_cast<int64_t>(state.overrun_events),
                                static_cast<int64_t>(state.budgets.max_overruns), detail);
        }
    }
    state.last_audio_time_us = timestamp_us;
    state.last_audio_index = state.audio_callbacks;
    ++state.audio_callbacks;
}

// Issue #933: one pass of the named output path. The first path to report a
// pass adopts the feed and the other path's passes are refused from then on, so
// the null output engine and the guest output path never record the same pass
// twice. Caller holds the lock.
bool FeedOutputPassLocked(LiveAvSyncState& state, AvSyncFeedOwner owner, int64_t timestamp_us,
                          uint32_t requested_samples, uint32_t produced_samples) {
    EnsureInitialized(state);
    const uint32_t claimed = static_cast<uint32_t>(owner);
    if (state.feed_owner == 0) state.feed_owner = claimed;
    if (state.feed_owner != claimed) return false;
    FeedAudioPassLocked(state, timestamp_us, requested_samples, produced_samples);
    return true;
}

void NoteAudioFormatLocked(LiveAvSyncState& state, uint32_t sample_rate,
                           uint32_t frames_per_audio_block) {
    EnsureInitialized(state);
    if (sample_rate == 0 || frames_per_audio_block == 0) return;
    const bool empty = state.have_frame == 0 && state.have_audio == 0 &&
                       state.samples_produced == 0 && state.failure_count == 0;
    if (!empty) return;
    state.sample_rate = sample_rate;
    state.frames_per_audio_block = frames_per_audio_block;
}

SyncRunResult StateToResult(const LiveAvSyncState& state) {
    SyncRunResult result;
    result.config = ConfigOf(state);
    result.within_budget = state.within_budget != 0;
    result.frames_presented = state.frames_presented;
    result.audio_callbacks = state.audio_callbacks;
    result.samples_produced = state.samples_produced;
    result.samples_played = state.samples_played;
    result.samples_dropped = state.samples_dropped;
    result.samples_missing = state.samples_missing;
    result.underrun_events = state.underrun_events;
    result.overrun_events = state.overrun_events;
    result.max_queue_depth_samples = state.max_queue_depth_samples;
    result.max_abs_drift_samples = state.max_abs_drift_samples;
    result.worst_drift_samples = state.worst_drift_samples;
    result.worst_drift_frame = state.worst_drift_frame;
    result.worst_drift_sample = state.worst_drift_sample;
    const uint64_t kept =
        state.failure_count < kMaxRecordedFailures ? state.failure_count : kMaxRecordedFailures;
    result.failures.reserve(static_cast<size_t>(kept));
    for (uint64_t i = 0; i < kept; ++i) {
        const LiveFailureSlot& slot = state.failures[i];
        SyncFailure failure;
        failure.kind = static_cast<SyncFailureKind>(slot.kind);
        failure.clock = static_cast<SyncClock>(slot.clock);
        failure.frame = slot.frame;
        failure.sample = slot.sample;
        failure.measured = slot.measured;
        failure.budget = slot.budget;
        failure.detail = slot.detail;
        result.failures.push_back(std::move(failure));
    }
    return result;
}

void YieldSpin() {
#if defined(_WIN32)
    YieldProcessor();
#else
    std::this_thread::yield();
#endif
}

SharedPage* SharedPageInstance() {
#if defined(_WIN32)
    static SharedPage* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallAvSyncEvidence-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedPage), name.c_str());
        void* view = nullptr;
        if (mapping != nullptr && mapping != INVALID_HANDLE_VALUE) {
            view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedPage));
        }
        if (view != nullptr) {
            page = static_cast<SharedPage*>(view);
        }
    });
    static SharedPage local{};
    return page != nullptr ? page : &local;
#else
    static SharedPage local{};
    return &local;
#endif
}

bool WriteEvidenceFile(const std::string& path, const std::string& text, bool summary,
                       const SyncRunResult& result) {
    const AtomicWriteOutcome outcome =
        WriteFileAtomicWithRetry(path, text.data(), text.size());
    if (!outcome.ok) {
        std::fprintf(stderr, "[Blackwall][av-sync] evidence document not written\n");
        std::fflush(stderr);
        return false;
    }
    if (summary) {
        std::fprintf(stderr,
                     "[Blackwall][av-sync] wrote evidence frames_presented=%llu audio_callbacks=%llu "
                     "within_budget=%s\n",
                     static_cast<unsigned long long>(result.frames_presented),
                     static_cast<unsigned long long>(result.audio_callbacks),
                     result.within_budget ? "true" : "false");
        std::fflush(stderr);
    }
    return true;
}

}  // namespace

struct LiveAvSyncFeed::Impl {
    LiveAvSyncState* state = nullptr;
    SharedPage* page = nullptr;
    LiveAvSyncState local_state{};
    std::mutex local_mutex;

    void Lock() {
        if (page != nullptr) {
            while (page->lock.exchange(1, std::memory_order_acquire) != 0) YieldSpin();
        } else {
            local_mutex.lock();
        }
    }
    void Unlock() {
        if (page != nullptr) {
            page->lock.store(0, std::memory_order_release);
        } else {
            local_mutex.unlock();
        }
    }
};

LiveAvSyncFeed::LiveAvSyncFeed(AudioVideoSyncConfig config) {
    impl_ = std::make_unique<Impl>();
    impl_->state = &impl_->local_state;
    InitState(*impl_->state, config);
}

LiveAvSyncFeed::LiveAvSyncFeed(Impl* shared_impl) : impl_(shared_impl) {}

LiveAvSyncFeed::~LiveAvSyncFeed() = default;

AudioVideoSyncConfig LiveAvSyncFeed::Config() const {
    impl_->Lock();
    EnsureInitialized(*impl_->state);
    const AudioVideoSyncConfig config = ConfigOf(*impl_->state);
    impl_->Unlock();
    return config;
}

void LiveAvSyncFeed::NoteAudioFormat(uint32_t sample_rate, uint32_t frames_per_audio_block) {
    impl_->Lock();
    NoteAudioFormatLocked(*impl_->state, sample_rate, frames_per_audio_block);
    impl_->Unlock();
}

void LiveAvSyncFeed::RecordFrame(int64_t timestamp_us, uint64_t frame_index, bool presented) {
    impl_->Lock();
    FeedFrameLocked(*impl_->state, timestamp_us, frame_index, presented);
    impl_->Unlock();
}

void LiveAvSyncFeed::RecordAudioPass(int64_t timestamp_us, uint32_t requested_samples,
                                     uint32_t produced_samples) {
    impl_->Lock();
    FeedAudioPassLocked(*impl_->state, timestamp_us, requested_samples, produced_samples);
    impl_->Unlock();
}

bool LiveAvSyncFeed::RecordOutputPass(AvSyncFeedOwner owner, int64_t timestamp_us,
                                      uint32_t requested_samples, uint32_t produced_samples) {
    impl_->Lock();
    const bool recorded = FeedOutputPassLocked(*impl_->state, owner, timestamp_us, requested_samples,
                                               produced_samples);
    impl_->Unlock();
    return recorded;
}

SyncRunResult LiveAvSyncFeed::Result() const {
    impl_->Lock();
    EnsureInitialized(*impl_->state);
    SyncRunResult result = StateToResult(*impl_->state);
    impl_->Unlock();
    return result;
}

std::string LiveAvSyncFeed::EvidenceJson() const {
    const SyncRunResult result = Result();
    return AvSyncEvidenceJson(result);
}

AvSyncLiveRecorder::AvSyncLiveRecorder(AudioVideoSyncConfig config, std::string output_path) {
    feed_ = std::make_unique<LiveAvSyncFeed>(config);
    output_path_ = std::move(output_path);
}

AvSyncLiveRecorder::AvSyncLiveRecorder(SharedTag, LiveAvSyncFeed::Impl* shared_impl,
                                       std::string output_path)
    : output_path_(std::move(output_path)) {
    feed_ = std::unique_ptr<LiveAvSyncFeed>(new LiveAvSyncFeed(shared_impl));
    SharedPage* page = shared_impl->page;
    while (page->lock.exchange(1, std::memory_order_acquire) != 0) YieldSpin();
    EnsureInitialized(page->state);
    page->lock.store(0, std::memory_order_release);
}

AvSyncLiveRecorder::~AvSyncLiveRecorder() = default;

AvSyncLiveRecorder* AvSyncLiveRecorder::FromEnvironment() {
    // The answer is read once per process. The armed recorder is deliberately
    // never destroyed: a shim thread can still sample the shared page while the
    // host process tears its statics down.
    static AvSyncLiveRecorder* recorder = []() -> AvSyncLiveRecorder* {
        const char* path = std::getenv(kAvSyncEvidenceSwitchName);
        if (path == nullptr || path[0] == '\0') return nullptr;
        SharedPage* page = SharedPageInstance();
        auto* impl = new LiveAvSyncFeed::Impl();
        impl->page = page;
        impl->state = &page->state;
        return new AvSyncLiveRecorder(SharedTag{}, impl, path);
    }();
    return recorder;
}

AudioVideoSyncConfig AvSyncLiveRecorder::Config() const { return feed_->Config(); }

void AvSyncLiveRecorder::NoteAudioFormat(uint32_t sample_rate, uint32_t frames_per_audio_block) {
    feed_->NoteAudioFormat(sample_rate, frames_per_audio_block);
}

void AvSyncLiveRecorder::RecordFrame(int64_t timestamp_us, uint64_t frame_index, bool presented) {
    feed_->RecordFrame(timestamp_us, frame_index, presented);
    CheckpointIfDue(timestamp_us);
}

void AvSyncLiveRecorder::RecordAudioPass(int64_t timestamp_us, uint32_t requested_samples,
                                         uint32_t produced_samples) {
    feed_->RecordAudioPass(timestamp_us, requested_samples, produced_samples);
}

bool AvSyncLiveRecorder::RecordOutputPass(AvSyncFeedOwner owner, int64_t timestamp_us,
                                          uint32_t requested_samples, uint32_t produced_samples) {
    return feed_->RecordOutputPass(owner, timestamp_us, requested_samples, produced_samples);
}

void AvSyncLiveRecorder::CheckpointIfDue(int64_t timestamp_us) {
    if (output_path_.empty()) return;
    if (!have_checkpoint_) {
        have_checkpoint_ = true;
        last_checkpoint_us_ = timestamp_us;
        return;
    }
    if (timestamp_us - last_checkpoint_us_ < kAvSyncEvidenceCheckpointIntervalUs) return;
    last_checkpoint_us_ = timestamp_us;
    WriteDocument(false);
}

bool AvSyncLiveRecorder::WriteDocument(bool summary) {
    const SyncRunResult result = feed_->Result();
    return WriteEvidenceFile(output_path_, AvSyncEvidenceJson(result), summary, result);
}

bool AvSyncLiveRecorder::Finish() {
    if (finished_) return wrote_;
    finished_ = true;
    if (output_path_.empty()) return false;
    wrote_ = WriteDocument(true);
    return wrote_;
}

SyncRunResult AvSyncLiveRecorder::Result() const { return feed_->Result(); }

std::string AvSyncLiveRecorder::EvidenceJson() const { return feed_->EvidenceJson(); }

void NullOutputStep(AvSyncLiveRecorder& recorder, int64_t timestamp_us,
                    uint32_t requested_samples, uint32_t produced_samples) {
    recorder.RecordOutputPass(AvSyncFeedOwner::kNullOutput, timestamp_us, requested_samples,
                              produced_samples);
}

int64_t AvSyncSteadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

GuestAvSyncFeed::GuestAvSyncFeed(AvSyncLiveRecorder* recorder) noexcept : recorder_(recorder) {}

void GuestAvSyncFeed::NoteVoiceFormat(uint32_t sample_rate) noexcept {
    if (sample_rate == 0) return;
    uint32_t expected = 0;
    if (!sample_rate_.compare_exchange_strong(expected, sample_rate, std::memory_order_relaxed)) {
        return;  // the first voice format reported sets the timeline's rate pair
    }
    uint32_t block = sample_rate / 100u;  // the pass block: the voice's 10 ms quantum
    if (block == 0) block = 1u;
    frames_per_block_.store(block, std::memory_order_relaxed);
    if (recorder_ != nullptr) recorder_->NoteAudioFormat(sample_rate, block);
}

void GuestAvSyncFeed::NoteFramesQueued(uint32_t frames) noexcept {
    if (frames == 0) return;
    queued_frames_.fetch_add(frames, std::memory_order_relaxed);
}

bool GuestAvSyncFeed::Step(int64_t timestamp_us) noexcept {
    if (recorder_ == nullptr) return false;
    const uint32_t block = frames_per_block_.load(std::memory_order_relaxed);
    if (block == 0) return false;
    const uint64_t queued = queued_frames_.exchange(0, std::memory_order_relaxed);
    const uint32_t produced =
        queued > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(queued);
    if (!recorder_->RecordOutputPass(AvSyncFeedOwner::kGuestOutput, timestamp_us, block, produced)) {
        // The null output engine owns the feed: keep the frames for the next
        // pass rather than losing them to a refused report.
        queued_frames_.fetch_add(queued, std::memory_order_relaxed);
        return false;
    }
    return true;
}

float LiveAudioBufferHealthPercent() {
    SharedPage* page = SharedPageInstance();
    while (page->lock.exchange(1, std::memory_order_acquire) != 0) YieldSpin();
    const LiveAvSyncState& state = page->state;
    float percent = 0.0f;
    if (state.initialized != 0 && state.audio_callbacks > 0 && state.budgets.max_queue_samples > 0) {
        const double share = static_cast<double>(state.queue_samples) * 100.0 /
                             static_cast<double>(state.budgets.max_queue_samples);
        percent = static_cast<float>(std::max(0.0, std::min(100.0, share)));
    }
    page->lock.store(0, std::memory_order_release);
    return percent;
}

bool FinishAvSyncEvidenceFromEnvironment() {
    const char* path = std::getenv(kAvSyncEvidenceSwitchName);
    if (path == nullptr || path[0] == '\0') return false;
    SharedPage* page = SharedPageInstance();
    while (page->lock.exchange(1, std::memory_order_acquire) != 0) YieldSpin();
    EnsureInitialized(page->state);
    const bool observed = page->state.frames_presented > 0 || page->state.audio_callbacks > 0 ||
                          page->state.samples_produced > 0;
    SyncRunResult result;
    if (observed) result = StateToResult(page->state);
    page->lock.store(0, std::memory_order_release);
    if (!observed) return false;
    return WriteEvidenceFile(path, AvSyncEvidenceJson(result), true, result);
}

}  // namespace blackwall::audio
