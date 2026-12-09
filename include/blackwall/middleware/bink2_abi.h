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
    BINKLOOP = 0x00000010,
    // The title sets this bit for a movie that must wrap rather than stop;
    // BinkSetWillLoop toggles it at run time. It is honoured exactly like
    // BINKLOOP.
    BINKWILLLOOP = 0x00000080
};

// ---------------------------------------------------------------------------
// Caller hooks and the frame buffer geometry (the Scarlett bring-up exports)
// ---------------------------------------------------------------------------
//
// A title reaches the async decode chain through the entry points declared at
// the bottom of this header. Two structures cross the ABI with it:
//
//  * BINKFRAMEBUFFERS - the planes the title decodes into and then draws with
//    its own YUV shader. Its header words and its five-plane, three-set layout
//    follow the shipped Xbox Bink 2 library: six 32-bit words, then three sets
//    of five 16-byte planes, and the decoder reads a plane's pointer at +0 and
//    its pitch at +12.
//  * BINKPLATFORMINFO - geometry and placement this shim reports back. Its
//    layout is this runner's own contract: no title has been run against it
//    yet, so a field added here is a change to that contract.

// Caller allocator. A recorded allocator is used for every plane this shim
// allocates itself; the matching free is the one recorded beside it.
typedef void* (*BINKMALLOC)(uint64_t size);
typedef void (*BINKFREE)(void* ptr);

// Caller file callbacks. The decode path opens a movie through `open` and
// reads a frame range through `read` when all three of open, read and close are
// recorded, and falls back to the runner's own file I/O otherwise. `open`
// returns an opaque handle (null for failure), `read` fills `dest` from byte
// `offset` and returns the bytes it wrote, and `close` releases the handle.
typedef void* (*BINKOSFILEOPEN)(const char* name, uint32_t flags);
typedef uint32_t (*BINKOSFILEREAD)(void* handle, int64_t offset, void* dest, uint32_t size);
typedef void (*BINKOSFILECLOSE)(void* handle);

// Plane indices of one BINKFRAMEPLANESET, in the order the container carries.
enum {
    BINKPLANE_Y = 0,
    BINKPLANE_CR = 1,
    BINKPLANE_CB = 2,
    BINKPLANE_A = 3,
    BINKPLANE_H = 4,
    BINKPLANE_COUNT = 5
};

// One plane of one frame. `buffer` is the title's pointer (or the one this shim
// allocated when `allocate` was set and the title left it null), `allocate` says
// who owns the storage, and `buffer_pitch` is that plane's row stride in bytes.
typedef struct BINKPLANE {
    void* buffer;
    int32_t allocate;
    uint32_t buffer_pitch;
} BINKPLANE;

typedef struct BINKFRAMEPLANESET {
    BINKPLANE planes[BINKPLANE_COUNT];
} BINKFRAMEPLANESET;

// A ring of decoded frames: BinkGetFrameBuffersInfo describes it, the title (or
// this shim, for planes left null) provides the storage, and
// BinkRegisterFrameBuffers hands it back to the decoder. Frame `n` decodes into
// set `n % total_frames`.
//
// `reserved` is the sixth header word of the shipped structure. Its role is not
// established here, so this shim neither reads nor writes it: a caller word with
// an unknown meaning is left exactly as the caller set it.
enum { BINKFRAMEBUFFER_SETS = 3 };
typedef struct BINKFRAMEBUFFERS {
    int32_t total_frames;
    uint32_t ya_width;
    uint32_t ya_height;
    uint32_t crcb_width;
    uint32_t crcb_height;
    uint32_t reserved;
    BINKFRAMEPLANESET frames[BINKFRAMEBUFFER_SETS];
} BINKFRAMEBUFFERS;

// What BinkGetPlatformInfo reports about a stream: the geometry the decoder
// produces, the planes the title registered, and the async thread pool state.
typedef struct BINKPLATFORMINFO {
    uint32_t width;
    uint32_t height;
    uint32_t ya_pitch;
    uint32_t crcb_pitch;
    uint32_t frame_buffer_sets;
    uint32_t plane_count;
    uint32_t async_threads;
    uint32_t open_flags;
    uint64_t frame_buffer_address;
} BINKPLATFORMINFO;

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

// What one audio track of a stream carries. `block_samples` is how many sample
// frames one coded block decodes to, per channel.
//
// A stream's audio lives in a section of its own after the last video packet,
// reached through the final entry of the frame offset table: a `BAUD` signature,
// the section version, the track count, one 16-byte descriptor per track (rate,
// channels, bits, block count) and then that track's coded blocks, each one a
// 32-bit byte length followed by its payload. Block `n` of a track belongs to
// frame `n + 1`, which is what makes BinkDecodeAudioFrame a per-frame call.
// A stream with no such section answers BinkGetAudioInfo with 0, which is how a
// video-only movie reads.
typedef struct BINKAUDIOINFO {
    uint32_t track_count;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits_per_sample;
    uint32_t block_samples;
    uint32_t blocks;
} BINKAUDIOINFO;

// Presentation timing of one frame, derived from the container's frame rate
// and its divisor. Integer microseconds, so a caller can pace playback.
BLACKWALL_BINK2_API int64_t BinkGetFrameDurationMicros(BINK* bnk);
// Non-zero when the stream was opened with BINKLOOP or BINKWILLLOOP, or had
// looping switched on with BinkSetWillLoop, and so wraps to frame 1 instead of
// stopping after the last frame.
BLACKWALL_BINK2_API int32_t BinkIsLooping(BINK* bnk);

// ---------------------------------------------------------------------------
// The Scarlett bring-up exports
// ---------------------------------------------------------------------------

// Open a movie and ignore `options`, which is a caller structure this shim does
// not read. Every movie the title plays enters through here, so it never
// answers null for a name BinkOpen accepts.
BLACKWALL_BINK2_API BINK* BinkOpenWithOptions(
    const char* name,
    uint32_t flags,
    const void* options);

// Record the allocator this shim uses for the planes it allocates itself. A
// null pair restores the runner's own allocator.
BLACKWALL_BINK2_API void BinkSetMemory(BINKMALLOC malloc_fn, BINKFREE free_fn);

// Record the file callbacks the decode path uses. A null set restores the
// runner's own file I/O.
BLACKWALL_BINK2_API void BinkSetOSFileCallbacks(
    BINKOSFILEOPEN open_fn,
    BINKOSFILEREAD read_fn,
    BINKOSFILECLOSE close_fn,
    void* seek_fn);

// Record the caller's sound system open function and its parameter. This shim
// mixes no audio of its own, so the call is recorded and answered with the sound
// system that was in force until it (0 when there was none).
BLACKWALL_BINK2_API uint64_t BinkSetSoundSystem(void* open_fn, uint64_t param);

// Describe the frame buffers a stream needs. The three plane sets are cleared
// and marked for allocation, exactly as the shipped library does before the
// title allocates (or lets this shim allocate) and registers them.
BLACKWALL_BINK2_API void BinkGetFrameBuffersInfo(BINK* bnk, BINKFRAMEBUFFERS* fbset);

// Hand the described buffers back to the decoder. A plane whose buffer is null
// and whose `allocate` is non-zero is allocated here, through the recorded
// caller allocator. Returns 1 when the set was accepted and 0 when it was not.
BLACKWALL_BINK2_API int32_t BinkRegisterFrameBuffers(BINK* bnk, BINKFRAMEBUFFERS* fbset);

// Report the stream's geometry, its registered planes and the async pool.
// Returns 1 when `info` was filled and 0 when it was not.
BLACKWALL_BINK2_API int32_t BinkGetPlatformInfo(BINK* bnk, BINKPLATFORMINFO* info);

// Describe audio track `track` of the stream. Returns 1 when the stream has a
// decodable audio section and `track` names one of its tracks, and 0 when it
// does not.
BLACKWALL_BINK2_API int32_t BinkGetAudioInfo(BINK* bnk, uint32_t track, BINKAUDIOINFO* info);

// Decode the coded audio block that belongs to `frame` of `track` into
// interleaved signed 16-bit PCM at the track's own rate and channel count. A
// `frame` of 0 means the frame the stream is on.
// interleaved signed 16-bit PCM at the track's own rate and channel count. A
// Returns the sample frames written, 0 when that frame carries no audio (or
// movies are being skipped), and -1 when the block is malformed or `dest_bytes`
// cannot hold it.
BLACKWALL_BINK2_API int32_t BinkDecodeAudioFrame(
    BINK* bnk,
    uint32_t track,
    uint32_t frame,
    void* dest,
    uint32_t dest_bytes);

// The number of the keyframe at or before `frame`, read from the container's
// own offset table (its low bit marks a keyframe). Falls back to frame 1, which
// is always a keyframe.
BLACKWALL_BINK2_API uint32_t BinkGetKeyFrame(BINK* bnk, uint32_t frame, int32_t flags);

// Toggle looping at run time, and report the setting that is in force.
BLACKWALL_BINK2_API int32_t BinkSetWillLoop(BINK* bnk, int32_t will_loop);

// Non-zero when the caller should present the picture it already has instead of
// waiting for this frame: the last async wait went unanswered, or the frame on
// screen could not be decoded.
BLACKWALL_BINK2_API int32_t BinkShouldSkip(BINK* bnk);

// Decode `num_frames` of the stream's frames. The decoder in this tree holds
// one picture at a time, so the frames are decoded in the order given and the
// last one is the picture the planes and BinkCopyToBuffer then carry. Returns 0
// when every frame decoded and -1 otherwise.
BLACKWALL_BINK2_API int32_t BinkDoFrameAsyncMulti(
    BINK* bnk,
    const uint32_t* frames,
    uint32_t num_frames);

// Wait for the frames BinkDoFrameAsyncMulti asked for. It completes inside that
// call, so nothing is left in flight and the wait answers 1 (ready) at once,
// whatever budget it was given.
BLACKWALL_BINK2_API int32_t BinkDoFrameAsyncWait(BINK* bnk, int32_t max_wait_micros);

// The async thread pool. Threads are process-wide (none of the three entry
// points takes a stream), so this shim books the mask the title starts and stops
// and creates no OS thread: the decode the pool would drive already completes
// inside the call that asks for it.
BLACKWALL_BINK2_API void BinkStartAsyncThread(uint32_t thread_num, void* param);
BLACKWALL_BINK2_API void BinkRequestStopAsyncThreadsMulti(
    uint32_t thread_num,
    uint32_t thread_count);
BLACKWALL_BINK2_API void BinkWaitStopAsyncThreadsMulti(uint32_t thread_num, uint32_t thread_count);

// Release every stream and every recorded hook this shim holds. A BINK handle
// obtained before the call is no longer valid afterwards.
BLACKWALL_BINK2_API void BinkFreeGlobals(void);

#ifdef __cplusplus
}
#endif
