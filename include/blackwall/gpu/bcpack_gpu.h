// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The GPU-compute BCPack block decoder and Gfx10 untile pass (stage F62).
//
// The DirectStorage decode pipeline keeps its entropy layer on the CPU - the
// rANS lane schedule is a serial one - and moves the two stages that scale
// with the data to compute kernels: the records' blocks back into BC1, BC3,
// BC4, BC5, BC6H and BC7 bytes (`BcPackDecodePlain` and `BcPackDecodeBc67` in
// `bcpack_kernels.h`), and the placement of a decoded subresource into the
// console's swizzled texture memory (`BcPackUntile`). Both are written to
// agree with the CPU reference decoders bit for bit; the parity is pinned by
// `tests/test_bcpack_gpu.cpp`.
//
// A run turns the path on with `BLACKWALL_GPU_BCPACK=1`. The switch is read
// per call, so a host that gains or loses a device changes the answer the
// same way, and every entry point answers false - the caller's signal to take
// the CPU path - whenever the device is gone, the request is one the kernels
// do not cover, or a dispatch failed. Nothing here ever changes the decode's
// result: a GPU answer that cannot be produced is not produced.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/xg_layout.h"

namespace blackwall::gpu {

// True when the run asked for the compute decoders (`BLACKWALL_GPU_BCPACK=1`).
// Read per call, so a test can turn the path on and off in one process.
bool BcPackGpuEnabled();

// True when the switch is on and the device the decoders use is up. A run
// that wants to know before it builds a request asks this; the decode and
// untile entry points below fall back on their own either way.
bool BcPackGpuAvailable();

// True when the device the decoders use is up and its adapter is a software
// one (WARP). A caller that keeps a part of the path hardware-only reads this
// to leave that part to the CPU reference on a software adapter.
bool BcPackGpuDeviceIsSoftware();

// Decodes BCPack records into blocks on the compute path. `bc_format` is the
// BC number (1, 3, 4, 5, 6 or 7), `records` the entropy layer's output laid
// out as `DecodeBcPackSymbols` lays it out (`stride` bytes per block), and
// `out_blocks` the `block_count * block_bytes` decoded blocks. Answers false,
// and touches nothing, when the switch is off, the device is unavailable, the
// request is past the kernels' bounds, or a dispatch failed; the caller then
// decodes on the CPU as it always did.
bool GpuDecodeBcPackBlocks(uint8_t bc_format, const uint8_t* records, size_t records_size,
                           uint32_t block_count, uint32_t stride, uint32_t per,
                           std::vector<uint8_t>& out_blocks);

// What the compute decoders have done since the process started: decode and
// untile call counts, and the work they covered.
struct BcPackGpuStats {
    uint64_t decodes = 0;
    uint64_t blocks_decoded = 0;
    uint64_t untiles = 0;
    uint64_t elements_untiled = 0;
};

BcPackGpuStats BcPackGpuStatsSnapshot();

// Untiles one subresource's linear element rows into the console's swizzled
// layout, the same bytes `xg::CopyIntoSubresource` places, on the compute
// path. Answers false under the same conditions as the decode above.
bool GpuUntileSubresource(const xg::UntileParams& params, const uint8_t* linear,
                          size_t linear_bytes, uint8_t* destination,
                          size_t destination_capacity);

}  // namespace blackwall::gpu
