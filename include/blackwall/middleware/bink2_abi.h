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

// One audio track of a movie, as the container describes it and this decoder
// produces it.
//
// A track is a transform codec: consecutive packets of a lapped transform
// overlap, so the PCM BinkReadAudioFrames hands out is one continuous waveform
// and never a spliced run of blocks, while a block transform's packets stand
// alone. `sample_rate` and `channels` are the format the track decodes to;
// `samples_per_packet` is how many samples each packet adds to it. `Transform`
// is one of the BINKAUDIOTRANSFORM ids below, or
// BINKAUDIOTRANSFORM_UNDECLARED while no packet and no header record has
// stated the format yet. All fields are written by BinkGetAudioTrackInfo.
typedef struct BINKAUDIOTRACK {
    uint32_t SampleRate;
    uint32_t Channels;
    uint32_t BitsPerSample;
    uint32_t SamplesPerPacket;
    uint32_t Transform;
    // Packets decoded so far, and samples decoded but not yet read.
    uint64_t PacketsDecoded;
    uint64_t SamplesQueued;
} BINKAUDIOTRACK;

// The inverse transform a track's packets use, as BINKAUDIOTRACK::Transform
// reports it. The ids are this decoder's own.
enum {
    BINKAUDIOTRANSFORM_MDCT = 0,       // lapped inverse MDCT, sine window, 50% overlap
    BINKAUDIOTRANSFORM_DCT4 = 1,       // block inverse DCT-IV, packets independent
    BINKAUDIOTRANSFORM_RDFT = 2,       // lapped inverse real DFT, 50% overlap
    BINKAUDIOTRANSFORM_UNDECLARED = 0xFFFFFFFF
};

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

// The audio tracks the container declares, and one track's format. The count
// answers 0 for a movie with no audio; the info call answers 0 for a track the
// stream does not have.
BLACKWALL_BINK2_API uint32_t BinkGetAudioTrackCount(BINK* bnk);
BLACKWALL_BINK2_API int32_t BinkGetAudioTrackInfo(
    BINK* bnk,
    uint32_t track,
    BINKAUDIOTRACK* info);

// Read decoded PCM from a track. `dest` receives interleaved signed 16-bit
// samples, and the answer is how many frames (one sample per channel) were
// written, which is short when the queue holds less than was asked for and 0
// when it holds nothing. Decoding happens as frames are fetched; nothing is
// mixed and nothing reaches a host audio device from here, because this shim
// has no device: the caller owns the PCM once it has it.
BLACKWALL_BINK2_API uint32_t BinkReadAudioFrames(
    BINK* bnk,
    uint32_t track,
    void* dest,
    uint32_t frames);

// Select the track the stream decodes. `track` names one track, or
// BINKSOUNDTRACK_ALL (the default) decodes every track the container carries.
// The packets of a track that is not selected are walked over without
// decoding, so a title that plays one track of many pays for one. A track the
// stream does not have is refused with the selection left as it was. The
// answer is the selection that was in force until the call.
#define BINKSOUNDTRACK_ALL 0xFFFFFFFFu
BLACKWALL_BINK2_API uint32_t BinkSetSoundTrack(BINK* bnk, uint32_t track);
BLACKWALL_BINK2_API uint32_t BinkGetSoundTrack(BINK* bnk);

// The media time of the next PCM sample a read from `track` will hand out, in
// microseconds of the track's own sample rate. Reads advance it, decoding
// queues behind it, and a seek (or a loop wrap) resets it to the seeked
// frame's own position, which is what keeps the audio and the picture on the
// same clock. Zero before the track's format is known and for a track the
// stream does not have.
BLACKWALL_BINK2_API int64_t BinkGetAudioTimestampMicros(BINK* bnk, uint32_t track);

// Release every stream and every recorded hook this shim holds. A BINK handle
// obtained before the call is no longer valid afterwards.
BLACKWALL_BINK2_API void BinkFreeGlobals(void);

#ifdef __cplusplus
}
#endif
