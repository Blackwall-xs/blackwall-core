// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_XAPU)
#    define BLACKWALL_XAPU_API __declspec(dllexport)
#  else
#    define BLACKWALL_XAPU_API __declspec(dllimport)
#  endif
#  define BLACKWALL_XAPU_CALL __stdcall
#else
#  define BLACKWALL_XAPU_API
#  define BLACKWALL_XAPU_CALL
#endif

extern "C" {

typedef struct XAPU_CONNECT_INPUT {
    uint32_t Size;
    uint32_t Flags;
    uint32_t MaxPendingCommands;
    uint32_t Reserved;
} XAPU_CONNECT_INPUT;

typedef struct XAPU_CONNECT_OUTPUT {
    uint32_t Size;
    uint32_t MaxCommands;
    uint32_t Capabilities;
    uint32_t Reserved;
} XAPU_CONNECT_OUTPUT;

typedef struct XAPU_COMMAND_ID {
    uint32_t CommandType;
    uint32_t StreamId;
    uint64_t UserContext;
    const void* InputBuffer;
    uint32_t InputSize;
    void* OutputBuffer;
    uint32_t OutputSize;
    // Command specific: XAPU_COMMAND_DECODE_XMA2 reads the channel count from
    // the low 16 bits (0 means stereo).
    uint32_t Flags;
} XAPU_COMMAND_ID;

// What a queued command asks the hardware decoder to do.
typedef enum XAPU_COMMAND_TYPE : uint32_t {
    // No payload: the output buffer, when there is one, is zero filled.
    XAPU_COMMAND_NOP = 0,
    // Copies InputBuffer to OutputBuffer (PCM the title already decodes itself).
    XAPU_COMMAND_PCM_COPY = 1,
    // Decodes one Opus packet (RFC 6716) into interleaved float PCM at 48 kHz.
    XAPU_COMMAND_DECODE_OPUS = 2,
    // Decodes one 2048-byte XMA2 packet into interleaved float PCM at 48 kHz.
    // Flags carries the channel count in its low 16 bits (2 when zero).
    XAPU_COMMAND_DECODE_XMA2 = 3,
} XAPU_COMMAND_TYPE;

// Status of a decoded command. HRESULT shaped so a title can test the sign bit.
typedef enum XAPU_STATUS : int32_t {
    XAPU_STATUS_OK = 0,
    XAPU_STATUS_NO_RESULT = 1,
    XAPU_STATUS_INVALID_PACKET = (int32_t)0x8A100001,
    XAPU_STATUS_UNSUPPORTED_FRAME = (int32_t)0x8A100002,
    XAPU_STATUS_BUFFER_TOO_SMALL = (int32_t)0x8007007A,
} XAPU_STATUS;

// What one Opus packet turned out to hold. The frame arrays are indexed by frame
// number and are filled for every parsed packet.
typedef struct XAPU_OPUS_INFO {
    uint32_t Config;            // 0..31, the TOC byte's config field
    uint32_t Frames;
    uint32_t SamplesPerFrame;   // at 48 kHz
    uint32_t Samples;           // per channel, at 48 kHz
    uint32_t Channels;          // 1 or 2, from the TOC stereo flag
    uint32_t Padding;           // padding bytes the packet carried
    uint32_t Stereo;
    uint32_t Vbr;
    uint32_t DecodedFrames;     // frames that produced PCM
    uint32_t UnsupportedFrames;  // frames whose spectral decode is not implemented
    int32_t Status;             // as XAPU_STATUS
    uint32_t FrameSamples[48];  // samples per frame, at 48 kHz
    uint32_t FrameSizes[48];    // payload bytes per frame
} XAPU_OPUS_INFO;

typedef struct XAPU_RESULT {
    uint32_t StreamId;
    int32_t Status;
    uint64_t UserContext;
    uint32_t BytesWritten;
    uint32_t Reserved;
} XAPU_RESULT;

typedef struct XAPU_CONNECTION* XAPU_CONNECTION_HANDLE;

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuConnect(
    const XAPU_CONNECT_INPUT* input,
    XAPU_CONNECT_OUTPUT* output,
    XAPU_CONNECTION_HANDLE* out_handle);

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuDisconnect(
    XAPU_CONNECTION_HANDLE handle);

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuEnqueueCommand(
    XAPU_CONNECTION_HANDLE handle,
    const XAPU_COMMAND_ID* command,
    uint32_t* out_total);

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuDequeueResult(
    XAPU_CONNECTION_HANDLE handle,
    XAPU_RESULT* out_result);

BLACKWALL_XAPU_API uint32_t BLACKWALL_XAPU_CALL XApuGetResultCount(
    XAPU_CONNECTION_HANDLE handle,
    uint32_t* out_total);

// Decodes one Opus packet straight into interleaved float PCM at 48 kHz, without
// going through the queue. `pcmCapacityFrames` is the space per channel.
//
// DTX frames (a zero-length frame) decode to silence. A frame that does carry
// audio is parsed, sized and reported, but its spectral bands are not
// reconstructed yet: it is counted in UnsupportedFrames and rendered as silence
// with XAPU_STATUS_UNSUPPORTED_FRAME, so a title sees a complete packet contract
// instead of garbage.
BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuDecodeOpusPacket(
    const void* packet,
    uint32_t packetSize,
    float* pcm,
    uint32_t pcmCapacityFrames,
    XAPU_OPUS_INFO* info);

}  // extern "C"
