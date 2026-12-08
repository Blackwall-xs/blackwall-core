// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A synthetic title whose import table names the sixteen Bink2Scarlett entry
// points a real title imports. It is mapped by the runner rather than played:
// `test_bink2_bitstream` maps this image in-process with import routing on and
// `blackwall boot --in-process --import-routing --report report.json` records
// the route of every import, so a missing export shows up as a logged stub
// instead of passing quietly.
//
// The frame buffer and async calls live in one exported function that nothing
// runs, which keeps the import table populated without this program ever driving
// the decoder with made-up arguments.

#include <cstdint>

#include "blackwall/middleware/bink2_abi.h"

extern "C" __declspec(dllexport) uint64_t BinkImportsProbe(const char* name) {
    BINK* bink = BinkOpenWithOptions(name, BINKWILLLOOP, nullptr);

    BinkSetMemory(nullptr, nullptr);
    BinkSetOSFileCallbacks(nullptr, nullptr, nullptr, nullptr);
    BinkSetSoundSystem(nullptr, 0);

    BINKFRAMEBUFFERS frame_buffers{};
    BinkGetFrameBuffersInfo(bink, &frame_buffers);
    BinkRegisterFrameBuffers(bink, &frame_buffers);

    BINKPLATFORMINFO platform_info{};
    BinkGetPlatformInfo(bink, &platform_info);

    const uint32_t key_frame = BinkGetKeyFrame(bink, 1, 0);
    BinkSetWillLoop(bink, 1);
    const int32_t should_skip = BinkShouldSkip(bink);

    BinkStartAsyncThread(0, nullptr);
    const uint32_t frames[1] = {1};
    const int32_t async = BinkDoFrameAsyncMulti(bink, frames, 1);
    const int32_t waited = BinkDoFrameAsyncWait(bink, 0);
    BinkRequestStopAsyncThreadsMulti(0, 1);
    BinkWaitStopAsyncThreadsMulti(0, 1);

    const uint64_t evidence = static_cast<uint64_t>(key_frame) | (static_cast<uint64_t>(async) << 8) |
                              (static_cast<uint64_t>(waited) << 16) |
                              (static_cast<uint64_t>(should_skip) << 24) |
                              (static_cast<uint64_t>(platform_info.async_threads) << 32);
    BinkClose(bink);
    BinkFreeGlobals();
    return evidence;
}

// The entry the runner calls in-process. Playing this probe is not the point:
// it opens no movie, so the run ends immediately with the routes recorded.
extern "C" __declspec(dllexport) int32_t ScarlettGuestMain() { return 0; }
