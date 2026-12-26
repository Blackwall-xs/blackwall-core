// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_XAUDIO2)
#    define BLACKWALL_XAUDIO2_API __declspec(dllexport)
#  else
#    define BLACKWALL_XAUDIO2_API __declspec(dllimport)
#  endif
#else
#  define BLACKWALL_XAUDIO2_API __attribute__((visibility("default")))
#endif

extern "C" {

static constexpr uint16_t BLACKWALL_WAVE_FORMAT_PCM = 0x0001;
static constexpr uint16_t BLACKWALL_WAVE_FORMAT_IEEE_FLOAT = 0x0003;
static constexpr uint16_t BLACKWALL_WAVE_FORMAT_XMA2 = 0x0166;
static constexpr uint16_t BLACKWALL_WAVE_FORMAT_EXTENSIBLE = 0xFFFE;

// Sub-format GUIDs of a WAVEFORMATEXTENSIBLE descriptor in memory order: the
// wave-format tag sits in the low word of data1, the high word and data2 are
// zero, data3 is 0x0010 and the tail is the fixed KSDATAFORMAT_SUBTYPE base.
static constexpr uint8_t BLACKWALL_SUBFORMAT_PCM[16] = {
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
static constexpr uint8_t BLACKWALL_SUBFORMAT_IEEE_FLOAT[16] = {
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
static constexpr uint8_t BLACKWALL_SUBFORMAT_XMA2[16] = {
    0x66, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

struct XAUDIO2_WAVE_FORMAT {
    uint16_t FormatTag;
    uint16_t Channels;
    uint32_t SampleRate;
    uint16_t BitsPerSample;
    uint16_t BlockAlign;
};

// 40-byte WAVEFORMATEXTENSIBLE layout of the flat exports (the layout the
// guest-facing path's decoder-fed voice builder already writes). When the
// FormatTag of the descriptor XAudio2CreateSourceVoice receives is
// BLACKWALL_WAVE_FORMAT_EXTENSIBLE, the caller passes a pointer to this
// structure through the format parameter and the shim reads the whole 40
// bytes. CbSize must be at least 22; ValidBitsPerSample is 0 (the container
// width) or at most BitsPerSample; ChannelMask is 0 (unassigned positions) or
// names exactly Channels bits among speaker positions 0..17.
struct XAUDIO2_WAVE_FORMAT_EXTENSIBLE {
    uint16_t FormatTag;
    uint16_t Channels;
    uint32_t SampleRate;
    uint32_t AvgBytesPerSec;
    uint16_t BlockAlign;
    uint16_t BitsPerSample;
    uint16_t CbSize;
    uint16_t ValidBitsPerSample;
    uint32_t ChannelMask;
    uint8_t SubFormat[16];
};

struct XAUDIO2_BUFFER {
    uint32_t Flags;
    uint32_t AudioBytes;
    const uint8_t* AudioData;
    uint32_t PlayBegin;
    uint32_t PlayLength;
    uint32_t LoopBegin;
    uint32_t LoopLength;
    uint32_t LoopCount;
    void* Context;
};

struct XAUDIO2_VOICE_STATE {
    void* CurrentBufferContext;
    uint32_t BuffersQueued;
    uint64_t SamplesPlayed;
};

struct XAUDIO2_PERFORMANCE_DATA {
    uint64_t AudioCyclesSinceLastQuery;
    uint64_t TotalCyclesSinceLastQuery;
    uint32_t ActiveSourceVoiceCount;
    uint32_t TotalSourceVoiceCount;
    uint32_t ActiveSubmixVoiceCount;
    uint32_t GlitchesSinceEngineStarted;
    uint64_t TotalFramesMixed;
};

// Send list: where a voice's output goes. A zero OutputVoice means the
// engine's mastering voice, which is XAudio2's "send to the only output"
// default.
struct XAUDIO2_SEND_DESCRIPTOR {
    uint32_t Flags;
    uint64_t OutputVoice;
};

struct XAUDIO2_VOICE_SENDS {
    uint32_t SendCount;
    const XAUDIO2_SEND_DESCRIPTOR* pSends;
};

// Voice filter state (IXAudio2Voice::SetFilterParameters).
static constexpr uint32_t BLACKWALL_FILTER_LOWPASS = 0;
static constexpr uint32_t BLACKWALL_FILTER_BANDPASS = 1;
static constexpr uint32_t BLACKWALL_FILTER_HIGHPASS = 2;
static constexpr uint32_t BLACKWALL_FILTER_NOTCH = 3;

struct XAUDIO2_FILTER_PARAMETERS {
    uint32_t Type;
    float Frequency;  // Hz, clamped to the open interval (0, sample_rate / 2)
    float OneOverQ;   // clamped to a stable range
};

// Effect chain descriptors. The built-in effect types below are the DSP the
// shim can run itself; a descriptor naming any other type is refused rather
// than silently dropped, so a title never believes an effect is processing.
static constexpr uint32_t BLACKWALL_FX_VOLUME_METER = 1;
static constexpr uint32_t BLACKWALL_FX_REVERB = 2;
static constexpr uint32_t BLACKWALL_FX_EQUALIZER = 3;

static constexpr uint32_t BLACKWALL_MAX_EFFECTS_PER_CHAIN = 8;
static constexpr uint32_t BLACKWALL_FX_EQ_BANDS = 3;

struct XAUDIO2_EFFECT_DESCRIPTOR {
    uint32_t EffectType;
    uint32_t InitialState;   // non-zero means the effect starts enabled
    uint32_t OutputChannels; // 0 keeps the voice's own channel count
};

struct XAUDIO2_EFFECT_CHAIN {
    uint32_t EffectCount;
    const XAUDIO2_EFFECT_DESCRIPTOR* pEffectDescriptors;
};

// Post-processing volume meter. Written by the mixer, read back with
// XAudio2VoiceGetEffectParameters.
struct BLACKWALL_FX_VOLUME_METER_PARAMETERS {
    float Peak;
    float Rms;
};

// Damped feedback-comb reverb. WetDryMix is a percentage.
struct BLACKWALL_FX_REVERB_PARAMETERS {
    float WetDryMix;
    float RoomSize;
    float Damping;
    float DecayTime;
};

// Low / mid / high split equalizer, gains in dB.
struct BLACKWALL_FX_EQUALIZER_PARAMETERS {
    uint32_t BandCount;
    float BandGainDb[BLACKWALL_FX_EQ_BANDS];
};

// What the silent output's XAPO chain execution did so far (issue #626):
// every Process call that returned, every slot refused at process time (a
// LockForProcess failure, or an output channel count above the console's 8
// channels), and every call that faulted or threw and was caught. A chain
// wider than the console's 8 slots is refused at SetEffectChain with
// E_INVALIDARG and moves none of these counters. The fallback on any failure
// is passthrough. Issue #1114 adds the guest-side counters for a chain the
// host engine refused: GuestPasses counts the 10 ms passes run over a
// guest-side chain (one per pass and voice) and GuestFailures counts the
// effect calls that failed during them (a refused lock, a fault, a throw or
// an output channel count above 8). Both stay zero until a host refuses a
// chain, and no host effect call is made on that fallback path. Issue #1203
// adds trailing RealBlockPasses (chain passes over the real samples the voice
// played) and SilenceBlockPasses (chain passes over a block of silence), the
// quiet output engine and the guest-side fallback combined, so a pass over
// real samples cannot be confused with a silence fallback pass.
struct XAUDIO2_EFFECT_STATS {
    uint64_t EffectsRun;
    uint64_t EffectsRefused;
    uint64_t EffectsCrashed;
    uint64_t GuestPasses;
    uint64_t GuestFailures;
    uint64_t RealBlockPasses;
    uint64_t SilenceBlockPasses;
};

// Silent XAudio2 output fallback record (issue #768): a run whose host audio
// output is unavailable falls back to the silent null output engine, which
// discards every sample. SilentFallback is the shared flag (1 once any silent
// engine was created in this process); SilentFallbacks counts the silent
// engines created. Both start at zero, so a run that never fell back reads a
// zeroed record.
struct XAUDIO2_SILENT_OUTPUT_STATS {
    uint64_t SilentFallbacks;
    uint32_t SilentFallback;
    uint32_t Reserved;
};

// Process-wide XMA2 decode counters (issue #627): blocks decoded and handed to
// a host voice (a block the host later refuses is still counted as decoded),
// blocks rejected (bad input, overlap, the block or byte ceiling, a worker
// decode failure or a host refusal at completion), decoded frames, jobs
// currently accepted and not yet completed to a host voice, the highest that
// queue depth reached, and an FNV-1a 64 digest of the decoded PCM bytes in
// submission order.
struct XAUDIO2_XMA2_DECODE_STATS {
    uint32_t DecodedBlocks;
    uint32_t RejectedBlocks;
    uint64_t DecodedFrames;
    uint32_t QueuedJobs;
    uint32_t PeakQueueDepth;
    uint64_t PcmDigest;
};

// Synthetic XMA2 packet header used by Blackwall's XMA2->PCM bridge.
struct XMA2_PACKET_HEADER {
    uint32_t Magic;         // 'XMA2' (0x32414D58)
    uint16_t Channels;
    uint16_t SampleRateDiv100;  // e.g. 480 for 48000 Hz
    uint32_t SampleCount;   // PCM frames per channel
    int16_t InitialSample;
    int16_t StepSize;
};

// Verified retail XAudio2_9.dll ordinal #1 export (COM IXAudio2 creation).
BLACKWALL_XAUDIO2_API int32_t XAudio2Create(
    void** ppXAudio2,
    uint32_t flags,
    uint32_t xaudio2_processor);

BLACKWALL_XAUDIO2_API int32_t XAudio2CreateEngine(uint32_t flags, uint64_t* out_engine);
BLACKWALL_XAUDIO2_API int32_t XAudio2DestroyEngine(uint64_t engine);
BLACKWALL_XAUDIO2_API int32_t XAudio2StartEngine(uint64_t engine);
BLACKWALL_XAUDIO2_API int32_t XAudio2StopEngine(uint64_t engine);
BLACKWALL_XAUDIO2_API int32_t XAudio2GetPerformanceData(
    uint64_t engine,
    XAUDIO2_PERFORMANCE_DATA* out_data);

BLACKWALL_XAUDIO2_API int32_t XAudio2CreateMasteringVoice(
    uint64_t engine,
    uint32_t input_channels,
    uint32_t input_sample_rate,
    uint64_t* out_voice);
BLACKWALL_XAUDIO2_API int32_t XAudio2CreateSubmixVoice(
    uint64_t engine,
    uint32_t input_channels,
    uint32_t input_sample_rate,
    uint32_t processing_stage,
    uint64_t* out_voice);
BLACKWALL_XAUDIO2_API int32_t XAudio2CreateSourceVoice(
    uint64_t engine,
    const XAUDIO2_WAVE_FORMAT* format,
    uint32_t flags,
    float max_frequency_ratio,
    uint64_t* out_voice);
BLACKWALL_XAUDIO2_API int32_t XAudio2SourceVoiceSetSampleRate(
    uint64_t voice,
    uint32_t sample_rate);
BLACKWALL_XAUDIO2_API int32_t XAudio2DestroyVoice(uint64_t voice);

BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceStart(uint64_t voice, uint32_t flags);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceStop(uint64_t voice, uint32_t flags);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSubmitSourceBuffer(
    uint64_t voice,
    const XAUDIO2_BUFFER* buffer);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceFlushSourceBuffers(uint64_t voice);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetState(
    uint64_t voice,
    XAUDIO2_VOICE_STATE* out_state);

BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSetVolume(uint64_t voice, float volume);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetVolume(uint64_t voice, float* out_volume);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSetFrequencyRatio(uint64_t voice, float ratio);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetFrequencyRatio(uint64_t voice, float* out_ratio);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSetOutputMatrix(
    uint64_t voice,
    uint32_t src_channels,
    uint32_t dst_channels,
    const float* level_matrix);

// Submix routing: the send list decides which voices a voice feeds into.
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSetOutputVoices(
    uint64_t voice,
    const XAUDIO2_VOICE_SENDS* sends);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetOutputVoices(
    uint64_t voice,
    XAUDIO2_SEND_DESCRIPTOR* out_sends,
    uint32_t capacity,
    uint32_t* out_count);

// Effect chain state and its per-effect parameters.
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSetEffectChain(
    uint64_t voice,
    const XAUDIO2_EFFECT_CHAIN* chain);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetEffectChain(
    uint64_t voice,
    XAUDIO2_EFFECT_DESCRIPTOR* out_effects,
    uint32_t capacity,
    uint32_t* out_count);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceEnableEffect(
    uint64_t voice,
    uint32_t effect_index,
    uint32_t operation_set);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceDisableEffect(
    uint64_t voice,
    uint32_t effect_index,
    uint32_t operation_set);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetEffectState(
    uint64_t voice,
    uint32_t effect_index,
    int32_t* out_enabled);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSetEffectParameters(
    uint64_t voice,
    uint32_t effect_index,
    const void* params,
    uint32_t params_bytes,
    uint32_t operation_set);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetEffectParameters(
    uint64_t voice,
    uint32_t effect_index,
    void* params,
    uint32_t params_bytes);

// Voice filter state (the pre-effect input filter of IXAudio2Voice).
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceSetFilterParameters(
    uint64_t voice,
    const XAUDIO2_FILTER_PARAMETERS* params,
    uint32_t operation_set);
BLACKWALL_XAUDIO2_API int32_t XAudio2VoiceGetFilterParameters(
    uint64_t voice,
    XAUDIO2_FILTER_PARAMETERS* params);

// Headless deterministic software mixer & WAV export
BLACKWALL_XAUDIO2_API int32_t XAudio2RenderAudioFrames(
    uint64_t engine,
    uint32_t frame_count,
    float* out_interleaved_pcm,
    uint32_t out_sample_capacity);
BLACKWALL_XAUDIO2_API int32_t XAudio2WriteWavFile(
    const char* path,
    uint32_t sample_rate,
    uint16_t channels,
    const float* interleaved_pcm,
    uint32_t frame_count);

// Silent output effect-chain counters (issue #626): the title's own IXAPO
// objects run on the quiet output path, and a run reads back what the chain
// did. Fills the counters from a process-wide tally.
BLACKWALL_XAUDIO2_API int32_t BlackwallXAudio2EffectStats(
    XAUDIO2_EFFECT_STATS* out_stats);

// Guest-side effect-chain block readback (issue #1203): copies the block a
// guest voice's effect chain last produced (the mix block the output path
// would consume), at most capacity bytes, into out_block and reports the byte
// count. `voice` is the guest-facing voice object, the same pointer the title
// created (and the one the test hook drives). Returns 0 on success.
BLACKWALL_XAUDIO2_API int32_t BlackwallXAudio2GuestEffectBlock(
    void* voice,
    void* out_block,
    uint32_t capacity,
    uint32_t* out_bytes);

// Silent output fallback record (issue #768): whether the silent null output
// engine was created and how many times, so a boot report or a diagnose run
// can name a run that discarded every sample. Fills the record from a
// process-wide flag and counter.
BLACKWALL_XAUDIO2_API int32_t BlackwallXAudio2SilentOutputStats(
    XAUDIO2_SILENT_OUTPUT_STATS* out_stats);

// XMA2 decode worker counters (issue #627): the FIFO queue depth and its peak,
// the decoded and rejected block totals, the dense frame count and the PCM
// digest in submission order. Fills the counters from a process-wide tally.
BLACKWALL_XAUDIO2_API int32_t BlackwallXAudio2Xma2Stats(
    XAUDIO2_XMA2_DECODE_STATS* out_stats);

// XMA2 packet encode/decode bridge
BLACKWALL_XAUDIO2_API int32_t Xma2DecodePacket(
    const uint8_t* packet_data,
    uint32_t packet_bytes,
    float* out_interleaved_pcm,
    uint32_t out_sample_capacity,
    uint32_t* out_frames_decoded,
    uint16_t* out_channels);

}  // extern "C"
