// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #563: the smallest retail-shaped synthetic guest. It reads its own TLS
// slot 0 through a static thread-local value, imports a console-only symbol
// from d3d12_xs.dll and presents one frame. Booted through the default
// interactive boot path, every step must succeed with no boot flag set.
// Issue #652: the frame loop is bounded by `BLACKWALL_MAX_FRAMES` (published
// from `blackwall boot --frames N`), defaulting to one frame, so a CI run can
// present enough frames through the default boot path for frame-log period and
// hitch statistics.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdint>
#include <cstdlib>
#include <vector>

#include "blackwall/audio/xaudio2_abi.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/input/gameinput_abi.h"

namespace {

constexpr uint64_t kTlsMagic = 0x5A17C0DE51A7C0DEull;

__declspec(thread) uint64_t g_probe_tls = kTlsMagic;

bool ProbeFlag(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '1';
}

uint32_t RequestedFrames() {
    uint32_t frames = 1;
    if (const char* env_frames = std::getenv("BLACKWALL_MAX_FRAMES")) {
        const unsigned long parsed = std::strtoul(env_frames, nullptr, 10);
        if (parsed > 0) frames = static_cast<uint32_t>(parsed);
    }
    return frames;
}

}  // namespace

extern "C" __declspec(dllexport) int ScarlettGuestMain() {
    if (g_probe_tls != kTlsMagic) {
        return 10;
    }
    g_probe_tls ^= 0xFFFFull;
    if (g_probe_tls != (kTlsMagic ^ 0xFFFFull)) {
        return 11;
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &device) != 0 || device == 0) {
        return 12;
    }
    // 60 Hz in microseconds: the interval the pacer holds each frame to, so a
    // multi-frame run gives frame-log periods around one 60 Hz slot.
    constexpr uint32_t kFrameIntervalUs = 16667u;
    if (D3D12XboxSetFrameIntervalX(device, kFrameIntervalUs, 0) != 0) {
        D3D12XboxDestroyDevice(device);
        return 13;
    }
    // Issue #924: the evidence-out fold probe modes. A refused present opens
    // and closes one frame slot the host never took, so the live record is
    // written while the audio and input evidence stay absent. The events mode
    // creates the game input client with a reading and starts one audio voice
    // that mixes a buffer every frame, so both documents carry present true.
    if (ProbeFlag("BLACKWALL_PROBE_REFUSED_PRESENT")) {
        D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
        plane.Width = 64;
        plane.Height = 64;
        (void)D3D12XboxPresentX(0xDEADBEEFull, &plane);
        D3D12XboxDestroyDevice(device);
        return 0;
    }
    const bool probe_events = ProbeFlag("BLACKWALL_PROBE_EVENTS");
    uint64_t game_input = 0;
    uint64_t audio_engine = 0;
    uint64_t audio_master_voice = 0;
    uint64_t audio_source_voice = 0;
    std::vector<float> audio_pcm;
    std::vector<float> audio_mix;
    if (probe_events) {
        if (GameInputCreate(&game_input) != 0) {
            D3D12XboxDestroyDevice(device);
            return 18;
        }
        uint64_t pad_ids[4] = {};
        uint32_t pad_count = 0;
        if (GameInputEnumerateDevices(game_input, GAMEINPUT_KIND_GAMEPAD, pad_ids, 4,
                                      &pad_count) == 0 &&
            pad_count > 0) {
            GAMEINPUT_GAMEPAD_STATE state{};
            state.Buttons = GAMEINPUT_GAMEPAD_A;
            state.LeftThumbstickX = 0.25f;
            (void)GameInputInjectGamepadState(game_input, pad_ids[0], &state);
            uint64_t reading = 0;
            (void)GameInputGetCurrentReading(game_input, GAMEINPUT_KIND_GAMEPAD, pad_ids[0],
                                             &reading);
        }
        XAUDIO2_WAVE_FORMAT source_format{};
        source_format.FormatTag = BLACKWALL_WAVE_FORMAT_IEEE_FLOAT;
        source_format.Channels = 1;
        source_format.SampleRate = 48000;
        source_format.BitsPerSample = 32;
        source_format.BlockAlign = 4;
        if (XAudio2CreateEngine(0, &audio_engine) != 0 ||
            XAudio2CreateMasteringVoice(audio_engine, 2, 48000, &audio_master_voice) != 0 ||
            XAudio2StartEngine(audio_engine) != 0 ||
            XAudio2CreateSourceVoice(audio_engine, &source_format, 0, 2.0f,
                                     &audio_source_voice) != 0) {
            D3D12XboxDestroyDevice(device);
            return 19;
        }
        const uint32_t frames_total = RequestedFrames();
        audio_pcm.assign(static_cast<size_t>(800u) * frames_total, 0.0f);
        XAUDIO2_BUFFER buffer{};
        buffer.AudioBytes = static_cast<uint32_t>(audio_pcm.size() * sizeof(float));
        buffer.AudioData = reinterpret_cast<const uint8_t*>(audio_pcm.data());
        if (XAudio2VoiceSubmitSourceBuffer(audio_source_voice, &buffer) != 0 ||
            XAudio2VoiceStart(audio_source_voice, 0) != 0) {
            D3D12XboxDestroyDevice(device);
            return 20;
        }
        audio_mix.assign(800u * 2u, 0.0f);
    }
    const uint32_t frames = RequestedFrames();
    for (uint32_t frame = 0; frame < frames; ++frame) {
        uint64_t token = 0;
        if (D3D12XboxWaitFrameEventX(device, &token) != 0) {
            D3D12XboxDestroyDevice(device);
            return 14;
        }
        D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
        plane.Token = token;
        plane.Width = 64;
        plane.Height = 64;
        if (D3D12XboxPresentX(device, &plane) != 0) {
            D3D12XboxDestroyDevice(device);
            return 15;
        }
        if (probe_events) {
            if (XAudio2RenderAudioFrames(audio_engine, 800, audio_mix.data(),
                                         static_cast<uint32_t>(audio_mix.size())) != 0) {
                D3D12XboxDestroyDevice(device);
                return 21;
            }
        }
    }
    if (probe_events) {
        (void)XAudio2DestroyVoice(audio_source_voice);
        (void)XAudio2DestroyVoice(audio_master_voice);
        (void)XAudio2DestroyEngine(audio_engine);
        (void)GameInputDestroy(game_input);
    }
    D3D12XBOX_FRAME_STATISTICS stats{};
    if (D3D12XboxGetFrameStatisticsX(device, &stats) != 0 ||
        stats.PresentedFrameCount < frames) {
        D3D12XboxDestroyDevice(device);
        return 16;
    }
    if (D3D12XboxDestroyDevice(device) != 0) {
        return 17;
    }
    return 0;
}

int main() { return ScarlettGuestMain(); }
