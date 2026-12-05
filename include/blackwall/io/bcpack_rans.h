// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The multi-lane MDU rANS decoder (the entropy layer of BCPack).
//
// Each lane is a cycle-level port of the `decoder` module in Microsoft's
// MIT-licensed `silicon-rans` reference Verilog (`mdu_minirans.v`): two
// phases per clock, a one-byte input buffer, a one-symbol output buffer,
// the HDR0/HDR1/HDR2/PROCESSING/DRAINING control states, the flush bit, the
// 2-bit alphabet narrowing, 8/16-bit fragment lengths (+1 / +257) and the
// legal end states `L`, `L >> 8`, `L >> 16`.
//
// Two parts are not in the published Verilog and were established on retail
// data:
//
//  * feeder: in phase 0 of each clock, lanes that request a byte are served
//    from the single stream in lane order, at most `kFeedWindow` bytes per
//    clock; a lane that is not served stalls for that clock;
//  * symbol vector: one slot per lane; a lane may hand over a symbol only
//    while its slot is empty, and all slots are released together once every
//    lane that is still active holds a symbol (lockstep).
//
// Ported from `mandy-main`'s `third_party/bcpack-rs/src/rans.rs`.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::io {

// The rANS lower bound (`MDU_RANS_LOWER_LIMIT`).
inline constexpr uint32_t kRansLowerLimit = 1u << 24;
// The bytes the feeder hands to the lanes per clock (`MDU_RANS_FEED_WINDOW`).
inline constexpr size_t kFeedWindow = 8;
// The lanes a stream may have.
inline constexpr size_t kMaxRansLanes = 16;

// One static model (the alphabet index `eab` = bits - 1, the model `q`).
class RansModel {
public:
    // Builds the model of the alphabet `eab` and the model `q`.
    void Build(uint8_t eab, uint8_t q);

    // The symbol of the low 16 state bits, exactly as the Verilog computes
    // it: a comparator chain over the enabled segments, then the
    // reciprocal multiply.
    uint16_t InverseExact(uint16_t cf) const;

    // The branch-free inverse: the enabled segments' bases are
    // non-decreasing, so the priority encoder equals the count of the
    // thresholds `cf` reaches.
    uint16_t InverseFast(uint16_t cf) const;

    // The inverse through the table; the same answer as `InverseExact`.
    uint16_t Inverse(uint16_t cf) const;

    // The frequency and the cumulative frequency of the symbol.
    uint32_t Forward(uint16_t sym, uint32_t* out_cumulative) const;

    // The state after the symbol is decoded from the state.
    uint32_t Advance(uint32_t x, uint16_t sym) const;

    uint8_t eab() const { return eab_; }
    uint8_t q() const { return q_; }

private:
    uint8_t eab_ = 0;
    uint8_t q_ = 0;
    uint16_t base_[10] = {};
    uint16_t freq_[10] = {};
    uint32_t rf_[10] = {};
    uint8_t rs_[10] = {};
    uint16_t rn_[10] = {};
    uint8_t nseg_ = 0;
    // The segment thresholds of the branch-free inverse: `base[k]` for the
    // enabled segments 1..nseg, `0x10000` (never reached) for the others.
    uint32_t thr_[10] = {};
};

// The model of the alphabet `eab` and the model `q`; the 9 x 16 models are
// built once.
const RansModel& RansModelFor(uint8_t eab, uint8_t q);

// What a lane did.
struct RansLaneStats {
    uint32_t bytes = 0;
    uint32_t fragments = 0;
    uint32_t final_state = 0;
};

// The symbols of a decode: `symbols[lane * target + i]` (lane major).
struct RansLaneOutput {
    size_t lanes = 0;
    size_t target = 0;
    std::vector<uint16_t> symbols;
    size_t consumed = 0;
    uint64_t cycles = 0;
    std::vector<RansLaneStats> stats;
};

// Why a stream failed to decode.
enum class RansError : uint32_t {
    kNone = 0,
    // A fragment header selects an alphabet index above 8 (undefined in the
    // Verilog).
    kBadHeader = 1,
    // No lane made progress for 64 clocks: the stream ran out or is not
    // this format.
    kNoProgress = 2,
    // The cycle budget ran out.
    kCycleLimit = 3,
    // Every lane finished but these lanes ended outside the legal end
    // states.
    kIllegalEndState = 4,
    // Bytes after the last consumed byte are not all zero padding.
    kTrailingData = 5,
    // The arguments are not valid.
    kInvalid = 6,
};

// The text of an error.
const char* RansErrorText(RansError error);

// Decodes `lane_count` lanes of `target` symbols each from the stream.
//
// `alphabet_bits[i]` is the symbol width of the lane minus one (the
// Verilog's input).  The stream is the one the lanes share.
Status DecodeRansLanes(
    const uint8_t* data,
    size_t size,
    const uint8_t* alphabet_bits,
    size_t lane_count,
    size_t target,
    RansLaneOutput& out,
    RansError* out_error);

}  // namespace blackwall::io
