// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/io/bcpack_rans.h"

#include <algorithm>
#include <cstring>
#include <mutex>

#include "bcpack_rans_tables.h"

namespace blackwall::io {
namespace {

// The control states of a lane.
enum : uint8_t {
    kIdle = 0,
    kHdr0 = 1,
    kHdr1 = 2,
    kHdr2 = 3,
    kProc = 4,
    kDrain = 5,
};

// One lane of the decoder.
struct Lane {
    uint8_t ab = 0;
    uint32_t target = 0;
    uint8_t state = kIdle;
    uint8_t ib = 0;
    bool ib_full = false;
    uint16_t sym = 0;
    bool sym_full = false;
    uint32_t in_rem = 0;
    uint32_t out_rem = 0;
    uint32_t p0 = 0;
    uint32_t p1 = 0;
    bool hdr3 = false;
    bool flush = false;
    uint8_t q = 0;
    uint8_t eab = 0;
    const RansModel* model = nullptr;
    bool done = false;
    bool go = true;
    bool stall = false;
    uint32_t nsyms = 0;
    uint32_t nbytes = 0;
    uint32_t nfrags = 0;
    uint32_t final_state = 0;

    // Whether the lane wants a byte.
    bool NeedsByte() const {
        if (ib_full) {
            return false;
        }
        switch (state) {
            case kHdr0:
            case kHdr1:
            case kHdr2:
                return true;
            case kProc:
                return in_rem > 0;
            default:
                return false;
        }
    }
};

// The three legal end states of a lane.
bool IsLegalEndState(uint32_t x) {
    return x == kRansLowerLimit || x == (kRansLowerLimit >> 8) ||
           (x == (kRansLowerLimit >> 16));
}

// The phase 1 of one lane: the header state machine, the renormalisation
// and the symbol decode.
void Phase1(Lane& ln, RansError* error) {
    switch (ln.state) {
        case kIdle: {
            if (ln.go) {
                ln.go = false;
                ln.state = kHdr0;
                ln.out_rem = ln.target;
                ln.p0 = 0;
                ln.p1 = 0;
            }
            break;
        }
        case kHdr0: {
            if (ln.ib_full) {
                const uint8_t b = ln.ib;
                ln.ib_full = false;
                ln.in_rem = 0;
                ln.state = kHdr1;
                ln.q = static_cast<uint8_t>(b & 15u);
                ln.hdr3 = (b & 0x20u) != 0u;
                ln.flush = (b & 0x10u) != 0u;
                const int32_t e = (static_cast<int32_t>(ln.ab) -
                                   static_cast<int32_t>(b >> 6)) & 15;
                ln.eab = (e < 10) ? static_cast<uint8_t>(e) : 9u;
                ++ln.nfrags;
                if (ln.eab > 8u) {
                    *error = RansError::kBadHeader;
                }
            }
            break;
        }
        case kHdr1: {
            if (ln.ib_full) {
                ln.ib_full = false;
                ln.model = &RansModelFor(ln.eab, ln.q);
                if (ln.hdr3) {
                    ln.in_rem = ln.ib;
                    ln.state = kHdr2;
                } else {
                    ln.in_rem = static_cast<uint32_t>(ln.ib) + 1u;
                    ln.state = kProc;
                }
            }
            break;
        }
        case kHdr2: {
            if (ln.ib_full) {
                ln.ib_full = false;
                ln.in_rem = ((static_cast<uint32_t>(ln.ib) << 8) | (ln.in_rem & 0xFFu)) + 257u;
                ln.state = kProc;
            }
            break;
        }
        default: {
            // The processing or the draining state.
            const bool will = ln.state == kProc && ln.p0 < kRansLowerLimit && ln.in_rem > 0 &&
                              ln.ib_full;
            const uint32_t x =
                will ? ((ln.p0 & 0x00FFFFFFu) << 8) | static_cast<uint32_t>(ln.ib) : ln.p0;
            const bool nsf = x > kRansLowerLimit && ln.out_rem > 0;
            if (nsf) {
                --ln.out_rem;
                ln.sym = ln.model->Inverse(static_cast<uint16_t>(x & 0xFFFFu));
            }
            const uint32_t new_out = ln.out_rem;
            ln.p1 = x;
            ln.sym_full = nsf;
            if (ln.state == kProc) {
                if (will) {
                    --ln.in_rem;
                    ln.ib_full = false;
                }
                if (ln.in_rem == 0) {
                    if (new_out > 0) {
                        if (x == kRansLowerLimit) {
                            ln.state = kHdr0;
                            if (ln.flush) {
                                ln.p1 = 0;
                            }
                        } else {
                            ln.state = kDrain;
                        }
                    } else {
                        ln.done = true;
                        ln.state = kIdle;
                        ln.final_state = nsf ? ln.model->Advance(x, ln.sym) : x;
                    }
                }
            } else if (x <= kRansLowerLimit) {
                if (new_out > 0) {
                    ln.state = kHdr0;
                    if (ln.flush) {
                        ln.p0 = 0;
                        ln.p1 = 0;
                    }
                } else {
                    ln.state = kIdle;
                    ln.done = true;
                    ln.final_state = nsf ? ln.model->Advance(x, ln.sym) : x;
                }
            }
            break;
        }
    }
}

// The models, built once.
const RansModel* Models() {
    static std::vector<RansModel> models;
    static std::once_flag once;
    std::call_once(once, []() {
        models.reserve(9 * 16);
        for (uint8_t e = 0; e < 9; ++e) {
            for (uint8_t q = 0; q < 16; ++q) {
                models.emplace_back();
                models.back().Build(e, q);
            }
        }
    });
    return models.data();
}

}  // namespace

// ---------------------------------------------------------------------------
// The model
// ---------------------------------------------------------------------------

void RansModel::Build(uint8_t eab, uint8_t q) {
    eab_ = eab;
    q_ = q;
    for (size_t k = 0; k < 10; ++k) {
        base_[k] = kBaseTable[eab][q][k];
        freq_[k] = kFreqTable[eab][q][k];
        rf_[k] = kRfTable[eab][q][k];
        rs_[k] = kRsTable[eab][q][k];
        rn_[k] = kRnTable[eab][q][k];
        thr_[k] = 0x10000u;
    }
    for (uint32_t k = 1; k < static_cast<uint32_t>(eab) + 2u; ++k) {
        thr_[k] = base_[k];
    }
    nseg_ = static_cast<uint8_t>(eab + 2u);
}

uint16_t RansModel::InverseExact(uint16_t cf) const {
    const uint32_t c = cf;
    uint32_t seg = 0;
    uint32_t k = nseg_;
    while (k > 0) {
        --k;
        if (c >= base_[k]) {
            seg = k;
            break;
        }
    }
    const uint32_t base_x = (seg == 0) ? 0u : (1u << (seg - 1u));
    const uint32_t dist = (c - base_[seg] + rn_[seg]) & 0xFFFFu;
    const uint32_t add_mul = dist * rf_[seg];
    const uint32_t steps = ((add_mul >> 15) >> rs_[seg]) & 0x1FFu;
    return static_cast<uint16_t>((base_x + steps) & 0x1FFu);
}

uint16_t RansModel::InverseFast(uint16_t cf) const {
    const uint32_t c = cf;
    uint32_t seg = 0;
    for (uint32_t k = 1; k < 10u; ++k) {
        seg += (c >= thr_[k]) ? 1u : 0u;
    }
    const uint32_t base_x = (1u << seg) >> 1;
    const uint32_t dist = (c - base_[seg] + rn_[seg]) & 0xFFFFu;
    const uint32_t steps = ((dist * rf_[seg]) >> 15) >> rs_[seg] & 0x1FFu;
    return static_cast<uint16_t>((base_x + steps) & 0x1FFu);
}

uint16_t RansModel::Inverse(uint16_t cf) const {
    // The branch-free inverse is the same answer as the table's, and needs
    // no table: the enabled segments' bases are non-decreasing, so the
    // priority encoder equals the count of the thresholds `cf` reaches.
    return InverseFast(cf);
}

uint32_t RansModel::Forward(uint16_t sym, uint32_t* out_cumulative) const {
    const uint32_t s = sym;
    // The segment of the symbol: the number of its bits.
    uint32_t seg = 0;
    uint32_t bits = s;
    while (bits != 0) {
        ++seg;
        bits >>= 1;
    }
    const uint32_t st = (seg == 0) ? 0u : (1u << (seg - 1u));
    const uint32_t fa = freq_[seg];
    const uint32_t cfa = (base_[seg] + fa * (s - st)) & 0xFFFFu;
    if (cfa == 0) {
        *out_cumulative = 1;
        return (fa - 1u) & 0xFFFFu;
    }
    *out_cumulative = cfa;
    return fa;
}

uint32_t RansModel::Advance(uint32_t x, uint16_t sym) const {
    uint32_t cumulative = 0;
    const uint32_t f = Forward(sym, &cumulative);
    return f * (x >> 16) + (x & 0xFFFFu) - cumulative;
}

const RansModel& RansModelFor(uint8_t eab, uint8_t q) {
    const RansModel* models = Models();
    return models[static_cast<size_t>(eab) * 16u + static_cast<size_t>(q)];
}

// ---------------------------------------------------------------------------
// The decode
// ---------------------------------------------------------------------------

const char* RansErrorText(RansError error) {
    switch (error) {
        case RansError::kNone: return "no error";
        case RansError::kBadHeader:
            return "a fragment header selects an alphabet index above 8";
        case RansError::kNoProgress:
            return "no progress for 64 clocks (the stream is truncated or not this format)";
        case RansError::kCycleLimit: return "the cycle budget ran out";
        case RansError::kIllegalEndState: return "a lane ended in an illegal rANS state";
        case RansError::kTrailingData:
            return "the stream ended early and the rest is not zero padding";
        case RansError::kInvalid: return "the arguments are not valid";
    }
    return "an unknown error";
}

Status DecodeRansLanes(
    const uint8_t* data,
    size_t size,
    const uint8_t* alphabet_bits,
    size_t lane_count,
    size_t target,
    RansLaneOutput& out,
    RansError* out_error) {
    RansError error = RansError::kNone;
    auto fail = [&](RansError code) {
        if (out_error) {
            *out_error = code;
        }
        return Status::Error(StatusCode::InvalidArgument, RansErrorText(code));
    };
    if (lane_count == 0 || lane_count > kMaxRansLanes || !alphabet_bits) {
        return fail(RansError::kInvalid);
    }
    if (target == 0 || target > 0xFFFFFFFFull / 2ull) {
        return fail(RansError::kInvalid);
    }
    if (!data || size == 0) {
        return fail(RansError::kNoProgress);
    }

    const RansModel* model0 = &RansModelFor(0, 0);
    std::vector<Lane> lanes(lane_count);
    for (size_t i = 0; i < lane_count; ++i) {
        Lane& ln = lanes[i];
        ln.ab = alphabet_bits[i];
        ln.target = static_cast<uint32_t>(target);
        ln.model = model0;
    }
    out.lanes = lane_count;
    out.target = target;
    out.symbols.assign(lane_count * target, 0);
    out.consumed = 0;
    out.cycles = 0;
    out.stats.assign(lane_count, RansLaneStats{});

    uint32_t slots = 0;
    size_t pos = 0;
    bool exhausted = false;
    uint64_t cycle = 0;
    const uint64_t max_cycles =
        64ull * (static_cast<uint64_t>(lane_count) * static_cast<uint64_t>(target) + size) + 1000ull;
    uint64_t total_syms = 0;
    size_t last_pos = static_cast<size_t>(-1);
    uint64_t last_syms = 0;
    uint32_t last_states = 0;
    uint64_t last_change = 0;
    bool have_last = false;

    while (cycle < max_cycles) {
        // --- phase 0: the forward update, the feed and the hand-over ---
        size_t served = 0;
        for (size_t i = 0; i < lane_count; ++i) {
            Lane& ln = lanes[i];
            const uint32_t bit = 1u << i;
            const bool blocked_out = ln.sym_full && (slots & bit) != 0u;
            const bool need = ln.NeedsByte();
            bool valid = false;
            uint8_t byte = 0;
            if (need && !blocked_out && served < kFeedWindow && !exhausted) {
                if (pos < size) {
                    byte = data[pos];
                    valid = true;
                } else {
                    exhausted = true;
                }
            }
            ln.stall = (need && !valid) || blocked_out;
            if (ln.stall) {
                continue;
            }
            if (ln.state == kProc || ln.state == kDrain) {
                ln.p0 = ln.sym_full ? ln.model->Advance(ln.p1, ln.sym) : ln.p1;
            }
            if (valid) {
                ln.ib = byte;
                ln.ib_full = true;
                ++pos;
                ++served;
                ++ln.nbytes;
            }
            if (ln.sym_full) {
                slots |= bit;
                if (ln.nsyms < target) {
                    out.symbols[i * target + ln.nsyms] = ln.sym;
                }
                ++ln.nsyms;
                ++total_syms;
                ln.sym_full = false;
            }
        }

        // --- phase 1: the header state machine, the renormalisation and
        // the symbol decode ---
        uint32_t active = 0;
        bool finished = true;
        uint32_t state_sum = 0;
        for (size_t i = 0; i < lane_count; ++i) {
            Lane& ln = lanes[i];
            if (!ln.stall) {
                Phase1(ln, &error);
                if (error != RansError::kNone) {
                    return fail(error);
                }
            }
            const uint32_t bit = 1u << i;
            if (!(ln.done && !ln.sym_full && (slots & bit) == 0u)) {
                active |= bit;
            }
            finished = finished && ln.done && !ln.sym_full;
            state_sum += ln.state;
        }
        // The symbol vector: the slots are released together once every lane
        // that is still active holds a symbol.
        if (slots != 0 && (slots & active) == active) {
            slots = 0;
        }
        ++cycle;
        if (finished) {
            bool legal = true;
            for (const Lane& ln : lanes) {
                if (!IsLegalEndState(ln.final_state)) {
                    legal = false;
                }
            }
            if (!legal) {
                return fail(RansError::kIllegalEndState);
            }
            out.consumed = pos;
            out.cycles = cycle;
            for (size_t i = 0; i < lane_count; ++i) {
                out.stats[i].bytes = lanes[i].nbytes;
                out.stats[i].fragments = lanes[i].nfrags;
                out.stats[i].final_state = lanes[i].final_state;
            }
            // The bytes after the last one are zero padding.
            for (size_t i = pos; i < size; ++i) {
                if (data[i] != 0) {
                    return fail(RansError::kTrailingData);
                }
            }
            if (out_error) {
                *out_error = RansError::kNone;
            }
            return Status::Ok();
        }
        const bool progressed = (pos != last_pos) || (total_syms != last_syms) ||
                                (state_sum != last_states);
        if (!have_last || progressed) {
            last_pos = pos;
            last_syms = total_syms;
            last_states = state_sum;
            last_change = cycle;
            have_last = true;
        } else if (cycle - last_change > 64) {
            return fail(RansError::kNoProgress);
        }
    }
    return fail(RansError::kCycleLimit);
}

}  // namespace blackwall::io
