// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The AVX2/BMI2 acceleration kernels of the BCPack decoder.  Every function
// here is compiled for AVX2 (and BMI2) and may only be called after the caller
// checked the host feature bits in src/io/bcpack.cpp.  The scalar decoders in
// src/io/bcpack.cpp stay the reference: the kernels produce bit-identical
// records and blocks.

#include <cstddef>
#include <cstdint>

#include "blackwall/core/status.h"

namespace blackwall::io::avx2 {

// The 16-lane payload state of one 16-lane BCPack stream (BC6H and BC7).
// Every lane is in the payload phase (phase 3) and keeps the scalar schedule's
// latches, pending outputs, stalls and per-lane needs as bit masks.
struct alignas(32) Rans16State {
    uint32_t x[16] = {};
    uint32_t left[16] = {};
    uint32_t model[16] = {};
    uint32_t latch[16] = {};
    uint32_t out[16] = {};
    uint32_t has_latch_mask = 0;
    uint32_t has_out_mask = 0;
    uint32_t stalled_mask = 0;
    uint32_t need_mask = 0;
};

// Runs a maximal run of 16-lane payload rounds in AVX2, writing the decoded
// symbols into `records` at the same offsets the scalar round writes and
// keeping the scalar schedule's byte budget, stalls and lockstep output bits.
// Returns the number of rounds run; `in_at`, `pos`, `rec_at` and `done` are
// advanced in place only for the rounds that ran.  A round whose fragment
// boundary or end-of-stream does not fit the vector schedule is left for the
// scalar loop.
size_t RunRans16Rounds(Rans16State& state,
                       const uint8_t* src,
                       size_t src_size,
                       size_t* in_at,
                       uint8_t* records,
                       uint8_t* records_end,
                       size_t* pos,
                       size_t* rec_at,
                       uint32_t* done,
                       size_t total,
                       size_t stride,
                       size_t per);

// Decodes the BC7 records into blocks through the precomputed control-word
// layouts and the packed 4-bit-per-pixel index history.  Answers the same
// Status as the scalar DecodeBc7, including the parse error of an unused
// control word.
Status DecodeBc7Fast(const uint8_t* records, size_t blocks, size_t stride, uint8_t* out);

}  // namespace blackwall::io::avx2
