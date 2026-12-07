// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_CHAD)
#    define BLACKWALL_CHAD_API __declspec(dllexport)
#  else
#    define BLACKWALL_CHAD_API __declspec(dllimport)
#  endif
#  define BLACKWALL_CHAD_CALL __stdcall
#else
#  define BLACKWALL_CHAD_API
#  define BLACKWALL_CHAD_CALL
#endif

extern "C" {

typedef struct XDSP_INSTANCE* XDSP_HANDLE;
typedef struct XDSP_STREAM* XDSP_STREAM_HANDLE;

typedef struct XDSP_STREAM_DESC {
    uint32_t ChannelCount;
    uint32_t SampleRate;
    uint32_t BlockSamples;
    uint32_t Flags;
} XDSP_STREAM_DESC;

typedef struct XDSP_STREAM_STATUS {
    uint32_t CompletedTicket;
    uint32_t Active;
    uint32_t SubmittedCommands;
    uint32_t Reserved;
} XDSP_STREAM_STATUS;

typedef struct XDSP_COMMAND {
    uint32_t CommandType;
    uint32_t Flags;
    const float* InputBuffer;
    float* OutputBuffer;
    uint32_t SampleCount;
    uint32_t Reserved;
} XDSP_COMMAND;

// Command types the DSP accepts. Anything else is treated as XDSP_COMMAND_COPY.
// XDSP_COMMAND_CONVOLVE runs the stream's input through the instance's impulse
// response; with no response loaded it degrades to a copy, which is what a title
// that only plays dry audio sees.
typedef enum XDSP_COMMAND_TYPE : uint32_t {
    XDSP_COMMAND_COPY = 0,
    XDSP_COMMAND_CONVOLVE = 1,
} XDSP_COMMAND_TYPE;

BLACKWALL_CHAD_API int32_t BLACKWALL_CHAD_CALL XDspConnectWithMaximumStreamLimit(
    void* base,
    uint32_t base_length,
    uint32_t ir_seconds,
    uint32_t max_streams,
    uint32_t max_channels,
    XDSP_HANDLE* out_dsp);

BLACKWALL_CHAD_API int32_t BLACKWALL_CHAD_CALL XDspDisconnect(XDSP_HANDLE dsp);

BLACKWALL_CHAD_API int32_t BLACKWALL_CHAD_CALL XDspActivate(
    XDSP_HANDLE dsp,
    const XDSP_STREAM_DESC* desc,
    const XDSP_STREAM_STATUS** out_status,
    XDSP_STREAM_HANDLE* out_stream);

BLACKWALL_CHAD_API int32_t BLACKWALL_CHAD_CALL XDspDeactivate(XDSP_STREAM_HANDLE stream);

BLACKWALL_CHAD_API int32_t BLACKWALL_CHAD_CALL XDspSubmitCommand(
    XDSP_STREAM_HANDLE stream,
    const XDSP_COMMAND* command,
    uint32_t* out_ticket);

// Replaces the instance's impulse response. `ir` holds `irFrames * irChannels`
// interleaved samples; a mono response applies to every stream channel. Passing
// a null response (or IrFrames == 0) drops back to pass-through. Streams pick the
// new response up on their next command.
BLACKWALL_CHAD_API int32_t BLACKWALL_CHAD_CALL XDspSetImpulseResponse(
    XDSP_HANDLE dsp,
    const float* ir,
    uint32_t irFrames,
    uint32_t irChannels);

// One block-convolve step outside the command queue: exactly `frameCount`
// interleaved frames are written. A frame count that does not end on a block
// boundary leaves that many frames silent until the next call completes the
// block, which is how the queued path behaves too.
BLACKWALL_CHAD_API int32_t BLACKWALL_CHAD_CALL XDspConvolve(
    XDSP_STREAM_HANDLE stream,
    const float* input,
    float* output,
    uint32_t frameCount);

}  // extern "C"
