// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#if defined(BLACKWALL_BUILDING_BINK2)
#define BLACKWALL_BINK2_API __declspec(dllexport)
#else
#define BLACKWALL_BINK2_API __declspec(dllimport)
#endif
#else
#define BLACKWALL_BINK2_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BINK {
    uint32_t Width;
    uint32_t Height;
    uint32_t Frames;
    uint32_t FrameNum;       // 1-based current frame
    uint32_t LastFrameNum;
    uint32_t FrameRate;
    uint32_t FrameRateDiv;
    uint32_t ReadError;
    uint32_t OpenFlags;
    uint32_t Paused;
    uint32_t SoundOn;
    int32_t Volume;
    uint64_t InternalId;
} BINK;

typedef struct BINKSUMMARY {
    uint32_t Width;
    uint32_t Height;
    uint32_t TotalTime;
    uint32_t FileFrameRate;
    uint32_t FileFrameRateDiv;
    uint32_t FrameRate;
    uint32_t FrameRateDiv;
    uint32_t TotalOpenTime;
    uint32_t TotalFrames;
    uint32_t TotalPlayedFrames;
    uint32_t SkippedFrames;
} BINKSUMMARY;

// Surface pixel format flags matching Bink2 conventions
enum {
    BINKSURFACE32RGBA = 6,
    BINKSURFACE32BGRA = 3,
    BINKSURFACE24 = 1,
    BINKCOPYALL = 0x80000000u
};

// BinkOpen open flags this shim honours.
enum {
    BINKPRELOADALL = 0x00000001,
    BINKLOOP = 0x00000010
};

BLACKWALL_BINK2_API BINK* BinkOpen(const char* name, uint32_t flags);
BLACKWALL_BINK2_API void BinkClose(BINK* bnk);
BLACKWALL_BINK2_API int32_t BinkDoFrame(BINK* bnk);
BLACKWALL_BINK2_API void BinkNextFrame(BINK* bnk);
BLACKWALL_BINK2_API int32_t BinkWait(BINK* bnk);
BLACKWALL_BINK2_API int32_t BinkCopyToBuffer(
    BINK* bnk,
    void* dest,
    int32_t dest_pitch,
    uint32_t dest_height,
    uint32_t dest_x,
    uint32_t dest_y,
    uint32_t flags);
BLACKWALL_BINK2_API int32_t BinkPause(BINK* bnk, int32_t pause);
BLACKWALL_BINK2_API void BinkGoto(BINK* bnk, uint32_t frame, int32_t flags);
BLACKWALL_BINK2_API void BinkSetSoundOnOff(BINK* bnk, int32_t onoff);
BLACKWALL_BINK2_API void BinkSetVolume(BINK* bnk, uint32_t track_id, int32_t volume);
BLACKWALL_BINK2_API void BinkGetSummary(BINK* bnk, BINKSUMMARY* sum);
BLACKWALL_BINK2_API const char* BinkGetError(void);

// Presentation timing of one frame, derived from the container's frame rate
// and its divisor. Integer microseconds, so a caller can pace playback.
BLACKWALL_BINK2_API int64_t BinkGetFrameDurationMicros(BINK* bnk);
// Non-zero when the stream was opened with BINKLOOP and wraps to frame 1
// instead of stopping after the last frame.
BLACKWALL_BINK2_API int32_t BinkIsLooping(BINK* bnk);

#ifdef __cplusplus
}
#endif
