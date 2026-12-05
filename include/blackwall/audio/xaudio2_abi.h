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

struct XAUDIO2_WAVE_FORMAT {
    uint16_t FormatTag;
    uint16_t Channels;
    uint32_t SampleRate;
    uint16_t BitsPerSample;
    uint16_t BlockAlign;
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

// XMA2 packet encode/decode bridge
BLACKWALL_XAUDIO2_API int32_t Xma2DecodePacket(
    const uint8_t* packet_data,
    uint32_t packet_bytes,
    float* out_interleaved_pcm,
    uint32_t out_sample_capacity,
    uint32_t* out_frames_decoded,
    uint16_t* out_channels);

}  // extern "C"
