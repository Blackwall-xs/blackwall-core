// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The offline frame replayer.
//
// A capture is replayed here without a device: the bridge turns it into the
// Vulkan command list it would become, and a reference interpreter on the CPU
// runs that list over the capture's resource snapshots. What comes out is the
// frame's framebuffer, a hash of it, the storage buffers a dispatch wrote, and
// a per-draw timing entry.
//
// Why a reference interpreter instead of the host GPU: a capture has to give
// the same answer on a machine with no Vulkan device, on a Linux runner and in
// CI, or it cannot be the fixed point a regression is measured against. The
// interpreter is therefore deliberately small and documented: clip space
// triangles from the captured vertex and index buffers, a tint per pipeline
// taken from the pixel shader's digest, and the `3 * x + 7` kernel for a
// dispatch. It is a divergence detector for the command stream, not a
// rasteriser that pretends to be the console; a pixel it writes means "the
// stream reached this draw with this state", which is what a pixel-history
// comparison and a shader hot-swap A/B need.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/vulkan_bridge.h"

namespace blackwall::gpu::replay {

// FNV-1a over a byte range: the hash a capture, a framebuffer and a storage
// buffer are compared by.
std::uint64_t HashBytes(const void* data, std::size_t size);

// One command's cost inside the replay, measured around its interpretation.
// The measurement is wall time on this host, so it is a comparison between the
// frame's own draws and not a figure for the console.
struct DrawTiming {
    std::uint32_t sequence = 0;
    std::string label;
    double microseconds = 0.0;
    std::uint32_t pixels_written = 0;
};

// What a replay produced.
struct FrameResult {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // The frame's colour target, RGBA8, one entry per texel.
    std::vector<std::uint32_t> framebuffer;
    std::uint64_t framebuffer_hash = 0;
    // The hash of every buffer the frame carries, so a compute-only frame is
    // compared by what it computed and a copy by what it moved.
    std::uint64_t storage_hash = 0;
    std::vector<DrawTiming> timings;
    // The console calls this replay could not run, with the reason.
    std::vector<std::string> unsupported;
    std::uint32_t draws = 0;
    std::uint32_t dispatches = 0;
    bool complete = true;
};

// Replays a captured frame at `features`. `features` is what the target device
// has; a call needing a feature it lacks is reported in `unsupported` and not
// run, so a replay against a Linux host and one against a Windows host are
// compared on the calls both can take.
FrameResult Replay(const capture::Frame& frame, const bridge::Features& features = {});

// Which stage a hot-swapped shader replaces.
enum class ShaderStage : std::uint32_t {
    kVertex = 0,
    kPixel = 1,
    kCompute = 2,
};

// The comparison of one shader variant against the frame as captured.
struct ShaderSwapDiff {
    std::uint64_t reference_hash = 0;
    std::uint64_t swapped_hash = 0;
    // How many texels of the framebuffer the fragment stage changed.
    std::uint32_t differing_pixels = 0;
    // The first texel that differs, row major; `first_differing_texel` is 0
    // when nothing differs.
    std::uint32_t first_differing_texel = 0;
    bool identical = false;
};

// Swaps one stage's bytecode digest on every pipeline that has one and replays
// the frame with the swapped variant, so the two variants are compared on the
// same commands and the same resources. A vertex swap moves the clip space
// positions the reference vertex stage emits; a pixel swap changes the tint; a
// compute swap changes the kernel's multiplier.
ShaderSwapDiff CompareShaderSwap(const capture::Frame& frame, ShaderStage stage,
                                 std::uint64_t swapped_digest,
                                 const bridge::Features& features = {});

// Both fills are also the replay's own: a caller can assert a hash without
// capturing anything.
void FillWithClear(FrameResult* result, const capture::Frame& frame);

// --- Pixel history ----------------------------------------------------------
//
// One texel of the frame, draw by draw: what reached it and what it became.
// This is the view a rendering regression is read through, because it says
// which draw wrote a pixel rather than only that the frame changed.
struct PixelEvent {
    // The recorded call that touched the texel, and its marker label.
    std::uint32_t sequence = 0;
    std::string label;
    // The pipeline the call ran under.
    std::uint32_t pipeline = 0;
    // Whether the texel was inside the primitive and passed the depth test.
    bool covered = false;
    bool depth_passed = false;
    // The texel before and after the call, packed as 0xAABBGGRR like the
    // framebuffer's own entries.
    std::uint32_t color_before = 0;
    std::uint32_t color_after = 0;
};

// The history of one texel. A texel outside the frame, or a frame that was
// never replayed, answers an empty history instead of a guess.
std::vector<PixelEvent> PixelHistory(const capture::Frame& frame, std::uint32_t x,
                                     std::uint32_t y, const bridge::Features& features = {});

}  // namespace blackwall::gpu::replay
