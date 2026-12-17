// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #586: the deterministic audio and video sync harness. No host clock,
// no thread, no audio device and no title: both clocks and the audio callback
// are injected, and the whole run is arithmetic over their timestamps.

#include "blackwall/audio/av_sync_harness.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <utility>

namespace blackwall::audio {
namespace {

// Microseconds per second.
constexpr int64_t kUsPerSecond = 1000000;
// The consumption rate is sample_rate * (1e6 + skew_ppm) / 1e6 samples per
// second, so one microsecond of elapsed time advances the accumulator by
// `us * sample_rate * (1e6 + skew_ppm)` in units of 1e-12 sample.
constexpr int64_t kConsumeDenominator = 1000000000000LL;
// One second per accumulation step keeps every product inside int64.
constexpr int64_t kMaxConsumeStepUs = 1000000;
// The skew is clamped so the audio clock cannot reverse or stall.
constexpr int32_t kMaxAbsSkewPpm = 500000;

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

std::string EscapeJson(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const char ch : text) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    char escape[8];
                    std::snprintf(escape, sizeof(escape), "\\u%04x", static_cast<unsigned char>(ch));
                    out += escape;
                } else {
                    out += ch;
                }
                break;
        }
    }
    return out;
}

void AppendNumber(std::string& out, const char* key, unsigned long long value, bool comma = true) {
    char field[96];
    std::snprintf(field, sizeof(field), "  \"%s\": %llu%s\n", key, value, comma ? "," : "");
    out += field;
}

void AppendSigned(std::string& out, const char* key, long long value, bool comma = true) {
    char field[96];
    std::snprintf(field, sizeof(field), "  \"%s\": %lld%s\n", key, value, comma ? "," : "");
    out += field;
}

void AppendBool(std::string& out, const char* key, bool value, bool comma = true) {
    char field[96];
    std::snprintf(field, sizeof(field), "  \"%s\": %s%s\n", key, value ? "true" : "false", comma ? "," : "");
    out += field;
}

}  // namespace

const char* SyncClockName(SyncClock clock) noexcept {
    switch (clock) {
        case SyncClock::kFrame: return "frame";
        case SyncClock::kAudio: return "audio";
    }
    return "audio";
}

const char* SyncFailureKindName(SyncFailureKind kind) noexcept {
    switch (kind) {
        case SyncFailureKind::kDrift: return "drift";
        case SyncFailureKind::kUnderrun: return "underrun";
        case SyncFailureKind::kOverrun: return "overrun";
    }
    return "drift";
}

AudioVideoSyncHarness::AudioVideoSyncHarness(AudioVideoSyncConfig config)
    : config_(config),
      frame_clock_([this](uint64_t frame_index) { return DefaultFrameTimeUs(frame_index); }),
      audio_clock_([this](uint64_t callback_index) { return DefaultAudioTimeUs(callback_index); }),
      audio_callback_([](uint64_t, uint32_t requested_samples) { return requested_samples; }) {}

void AudioVideoSyncHarness::SetFrameClock(FrameClockFn clock) {
    if (!clock) {
        frame_clock_ = [this](uint64_t frame_index) { return DefaultFrameTimeUs(frame_index); };
        return;
    }
    frame_clock_ = std::move(clock);
}

void AudioVideoSyncHarness::SetAudioClock(AudioClockFn clock) {
    if (!clock) {
        audio_clock_ = [this](uint64_t callback_index) { return DefaultAudioTimeUs(callback_index); };
        return;
    }
    audio_clock_ = std::move(clock);
}

void AudioVideoSyncHarness::SetAudioCallback(AudioCallbackFn callback) {
    if (!callback) {
        audio_callback_ = [](uint64_t, uint32_t requested_samples) { return requested_samples; };
        return;
    }
    audio_callback_ = std::move(callback);
}

int64_t AudioVideoSyncHarness::DefaultFrameTimeUs(uint64_t frame_index) const {
    const int64_t video_hz = config_.video_hz > 0 ? static_cast<int64_t>(config_.video_hz) : 60;
    const int64_t index = static_cast<int64_t>(std::min<uint64_t>(frame_index, 1000000000ull));
    return RoundDiv(index * kUsPerSecond, video_hz);
}

int64_t AudioVideoSyncHarness::DefaultAudioTimeUs(uint64_t callback_index) const {
    const int64_t sample_rate = config_.sample_rate > 0 ? static_cast<int64_t>(config_.sample_rate) : 48000;
    const int64_t block = config_.frames_per_audio_block > 0
                              ? static_cast<int64_t>(config_.frames_per_audio_block)
                              : 480;
    const int64_t index = static_cast<int64_t>(std::min<uint64_t>(callback_index, 1000000000ull));
    // The unskewed callback time on the audio clock's own axis, then mapped onto
    // the frame clock's timeline: a fast audio clock (positive skew) reaches
    // each callback sooner.
    const int64_t nominal_axis_us = RoundDiv(index * block * kUsPerSecond, sample_rate);
    const int64_t rate_num = kUsPerSecond + ClipSkew(config_.audio_clock_skew_ppm);
    return RoundDiv(nominal_axis_us * kUsPerSecond, rate_num);
}

SyncRunResult AudioVideoSyncHarness::Run() {
    SyncRunResult result;
    result.config = config_;

    const uint32_t sample_rate = config_.sample_rate > 0 ? config_.sample_rate : 48000;
    const uint32_t block = config_.frames_per_audio_block > 0 ? config_.frames_per_audio_block : 480;
    const uint32_t video_hz = config_.video_hz > 0 ? config_.video_hz : 60;
    const uint64_t frame_count = config_.video_frames;
    const SyncBudgets budgets = config_.budgets;
    if (frame_count == 0) return result;

    // The callback cap bounds a clock injected to repeat one timestamp
    // forever. The nominal run needs one callback per block period; four times
    // that plus a small floor is ample for any real skew and stays deterministic.
    const uint64_t callbacks_per_frame_num = sample_rate;
    const uint64_t callbacks_per_frame_den =
        static_cast<uint64_t>(block) * static_cast<uint64_t>(video_hz);
    const uint64_t nominal_callbacks =
        (frame_count * callbacks_per_frame_num + callbacks_per_frame_den - 1) / callbacks_per_frame_den;
    const uint64_t max_audio_callbacks = nominal_callbacks * 4 + 256;

    const int64_t frame_origin_us = frame_clock_(0);
    const int64_t audio_origin_us = audio_clock_(0);
    const int64_t rate_num = kUsPerSecond + ClipSkew(config_.audio_clock_skew_ppm);

    uint64_t next_frame = 0;
    uint64_t next_audio = 0;
    uint64_t played_samples = 0;
    uint64_t produced_samples = 0;
    int64_t queue_samples = 0;
    int64_t consume_remainder = 0;
    int64_t device_time_us = std::min(frame_origin_us, audio_origin_us);
    int64_t last_audio_time_us = 0;
    uint64_t last_audio_index = 0;
    bool have_audio = false;
    // An underrun is one contiguous stretch of missing samples, however many
    // frame and callback events sample it while the queue is empty.
    bool in_underrun = false;

    auto record_failure = [&](SyncFailureKind kind, SyncClock clock, uint64_t frame, uint64_t sample,
                              int64_t measured, int64_t budget, std::string detail) {
        result.within_budget = false;
        if (result.failures.size() < kMaxRecordedFailures) {
            SyncFailure failure;
            failure.kind = kind;
            failure.clock = clock;
            failure.frame = frame;
            failure.sample = sample;
            failure.measured = measured;
            failure.budget = budget;
            failure.detail = std::move(detail);
            result.failures.push_back(std::move(failure));
        }
    };

    auto consume_to = [&](int64_t target_us) {
        if (target_us <= device_time_us) return;
        int64_t delta = target_us - device_time_us;
        device_time_us = target_us;
        while (delta > 0) {
            const int64_t step = std::min(delta, kMaxConsumeStepUs);
            delta -= step;
            const int64_t total =
                step * static_cast<int64_t>(sample_rate) * rate_num + consume_remainder;
            const int64_t due = total / kConsumeDenominator;
            consume_remainder = total % kConsumeDenominator;
            if (due <= 0) continue;
            const int64_t consumed = std::min<int64_t>(due, queue_samples);
            queue_samples -= consumed;
            played_samples += static_cast<uint64_t>(consumed);
            result.samples_played = played_samples;
            const int64_t missing = due - consumed;
            if (missing > 0) {
                if (!in_underrun) {
                    in_underrun = true;
                    ++result.underrun_events;
                    if (result.underrun_events > budgets.max_underruns) {
                        char detail[224];
                        std::snprintf(detail, sizeof(detail),
                                      "underrun on audio clock at sample %llu: %lld sample(s) missing, "
                                      "%llu event(s) over budget %u",
                                      static_cast<unsigned long long>(played_samples),
                                      static_cast<long long>(missing),
                                      static_cast<unsigned long long>(result.underrun_events),
                                      budgets.max_underruns);
                        record_failure(SyncFailureKind::kUnderrun, SyncClock::kAudio, next_frame,
                                       played_samples, static_cast<int64_t>(result.underrun_events),
                                       static_cast<int64_t>(budgets.max_underruns), detail);
                    }
                }
                result.samples_missing += static_cast<uint64_t>(missing);
            } else if (consumed > 0) {
                in_underrun = false;
            }
        }
    };

    const int64_t kInfinity = std::numeric_limits<int64_t>::max();
    while (next_frame < frame_count) {
        const int64_t frame_us = frame_clock_(next_frame);
        const bool audio_due = next_audio < max_audio_callbacks;
        const int64_t audio_us = audio_due ? audio_clock_(next_audio) : kInfinity;

        if (audio_due && audio_us <= frame_us) {
            consume_to(audio_us);
            const uint32_t requested = block;
            const uint32_t produced = audio_callback_(next_audio, requested);
            const int64_t capacity =
                std::max<int64_t>(0, static_cast<int64_t>(budgets.max_queue_samples) - queue_samples);
            const int64_t accepted = std::min<int64_t>(static_cast<int64_t>(produced), capacity);
            const int64_t dropped = static_cast<int64_t>(produced) - accepted;
            const uint64_t production_index = produced_samples;
            queue_samples += accepted;
            result.samples_produced += produced;
            produced_samples += produced;
            result.max_queue_depth_samples =
                std::max<uint64_t>(result.max_queue_depth_samples, static_cast<uint64_t>(queue_samples));
            if (dropped > 0) {
                const uint64_t first_dropped = production_index + static_cast<uint64_t>(accepted);
                ++result.overrun_events;
                result.samples_dropped += static_cast<uint64_t>(dropped);
                if (result.overrun_events > budgets.max_overruns) {
                    char detail[224];
                    std::snprintf(detail, sizeof(detail),
                                  "overrun on audio clock at sample %llu: %lld sample(s) dropped, "
                                  "%llu event(s) over budget %u",
                                  static_cast<unsigned long long>(first_dropped),
                                  static_cast<long long>(dropped),
                                  static_cast<unsigned long long>(result.overrun_events),
                                  budgets.max_overruns);
                    record_failure(SyncFailureKind::kOverrun, SyncClock::kAudio, next_frame,
                                   first_dropped, static_cast<int64_t>(result.overrun_events),
                                   static_cast<int64_t>(budgets.max_overruns), detail);
                }
            }
            last_audio_time_us = audio_us;
            last_audio_index = next_audio;
            have_audio = true;
            ++next_audio;
            result.audio_callbacks = next_audio;
            continue;
        }

        // A frame event. The sample the frame is expected to line up with is
        // the nominal rate ratio by frame index, so a burst of frames or a
        // skewed audio clock both show up as drift against it.
        consume_to(frame_us);
        const uint64_t expected = ExpectedSamplesForFrame(next_frame, sample_rate, video_hz);
        const int64_t drift = static_cast<int64_t>(played_samples) - static_cast<int64_t>(expected);
        const int64_t abs_drift = Abs64(drift);
        if (abs_drift > result.max_abs_drift_samples) {
            result.max_abs_drift_samples = abs_drift;
            result.worst_drift_samples = drift;
            result.worst_drift_frame = next_frame;
            result.worst_drift_sample = played_samples;
        }
        if (abs_drift > static_cast<int64_t>(budgets.max_drift_samples)) {
            // Name the clock that wandered: whichever of the two timestamps is
            // furthest from its own nominal grid at this point.
            const int64_t frame_offset = frame_us - frame_origin_us;
            const int64_t nominal_frame_offset =
                RoundDiv(static_cast<int64_t>(next_frame) * kUsPerSecond, video_hz);
            const int64_t frame_deviation = Abs64(frame_offset - nominal_frame_offset);
            int64_t audio_deviation = 0;
            if (have_audio) {
                const int64_t audio_offset = last_audio_time_us - audio_origin_us;
                const int64_t nominal_audio_offset = RoundDiv(
                    static_cast<int64_t>(last_audio_index) * static_cast<int64_t>(block) * kUsPerSecond,
                    sample_rate);
                audio_deviation = Abs64(audio_offset - nominal_audio_offset);
            }
            const SyncClock clock = frame_deviation > audio_deviation ? SyncClock::kFrame
                                                                     : SyncClock::kAudio;
            char detail[256];
            std::snprintf(detail, sizeof(detail),
                          "drift on %s clock at frame %llu sample %llu: played %llu sample(s), "
                          "%lld from the %llu expected for the frame (budget %u)",
                          SyncClockName(clock), static_cast<unsigned long long>(next_frame),
                          static_cast<unsigned long long>(played_samples),
                          static_cast<unsigned long long>(played_samples),
                          static_cast<long long>(drift),
                          static_cast<unsigned long long>(expected), budgets.max_drift_samples);
            record_failure(SyncFailureKind::kDrift, clock, next_frame, played_samples, drift,
                           static_cast<int64_t>(budgets.max_drift_samples), detail);
        }
        ++next_frame;
        result.frames_presented = next_frame;
    }

    result.samples_played = played_samples;
    return result;
}

std::string AvSyncEvidenceJson(const SyncRunResult& result) {
    std::string out;
    out.reserve(1024 + result.failures.size() * 160);
    out += "{\n";
    out += "  \"schema\": \"";
    out += kAvSyncEvidenceSchema;
    out += "\",\n";
    // `present` is the boolean the playability record's `audio.present` reads:
    // the run recorded audio evidence. `within_budget` is the verdict.
    AppendBool(out, "present", true);
    AppendBool(out, "within_budget", result.within_budget);
    AppendNumber(out, "video_hz", result.config.video_hz);
    AppendNumber(out, "sample_rate", result.config.sample_rate);
    AppendNumber(out, "frames_per_audio_block", result.config.frames_per_audio_block);
    AppendSigned(out, "audio_clock_skew_ppm", result.config.audio_clock_skew_ppm);
    AppendNumber(out, "frames_presented", result.frames_presented);
    AppendNumber(out, "audio_callbacks", result.audio_callbacks);
    AppendNumber(out, "samples_produced", result.samples_produced);
    AppendNumber(out, "samples_played", result.samples_played);
    AppendNumber(out, "samples_dropped", result.samples_dropped);
    AppendNumber(out, "samples_missing", result.samples_missing);
    AppendNumber(out, "underrun_events", result.underrun_events);
    AppendNumber(out, "overrun_events", result.overrun_events);
    AppendNumber(out, "max_queue_depth_samples", result.max_queue_depth_samples);
    AppendSigned(out, "max_abs_drift_samples", result.max_abs_drift_samples);
    AppendSigned(out, "worst_drift_samples", result.worst_drift_samples);
    AppendNumber(out, "worst_drift_frame", result.worst_drift_frame);
    AppendNumber(out, "worst_drift_sample", result.worst_drift_sample);
    out += "  \"budgets\": {\n";
    {
        char field[128];
        std::snprintf(field, sizeof(field), "    \"max_drift_samples\": %u,\n",
                      result.config.budgets.max_drift_samples);
        out += field;
        std::snprintf(field, sizeof(field), "    \"max_underruns\": %u,\n",
                      result.config.budgets.max_underruns);
        out += field;
        std::snprintf(field, sizeof(field), "    \"max_overruns\": %u,\n",
                      result.config.budgets.max_overruns);
        out += field;
        std::snprintf(field, sizeof(field), "    \"max_queue_samples\": %u\n",
                      result.config.budgets.max_queue_samples);
        out += field;
    }
    out += "  },\n";
    AppendNumber(out, "failure_count", result.failures.size(), true);
    out += "  \"failures\": [";
    for (size_t index = 0; index < result.failures.size(); ++index) {
        const SyncFailure& failure = result.failures[index];
        out += index == 0 ? "\n" : ",\n";
        char field[512];
        std::snprintf(
            field, sizeof(field),
            "    {\"kind\": \"%s\", \"clock\": \"%s\", \"frame\": %llu, \"sample\": %llu, "
            "\"measured\": %lld, \"budget\": %lld, \"detail\": \"%s\"}",
            SyncFailureKindName(failure.kind), SyncClockName(failure.clock),
            static_cast<unsigned long long>(failure.frame),
            static_cast<unsigned long long>(failure.sample), static_cast<long long>(failure.measured),
            static_cast<long long>(failure.budget), EscapeJson(failure.detail).c_str());
        out += field;
    }
    if (!result.failures.empty()) out += "\n  ";
    out += "]\n}\n";
    return out;
}

}  // namespace blackwall::audio
