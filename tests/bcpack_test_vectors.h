// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A deterministic clean-room BCPack stream builder for the codec tests.  It is
// the same synthetic encoder and feeder mirror as
// tests/test_bcpack_rans_vectors.cpp, extended to vary the BC6H mode and the
// BC7 control word across blocks and to split each lane into several
// fragments.

#include <cstdint>
#include <vector>

#include "bcpack_tables.h"

namespace bcpack_test {

inline constexpr uint32_t kLow = 1u << 24;
inline constexpr uint32_t kBuckets = 9;
inline constexpr size_t kRoundBytes = 8;

inline uint64_t Fnv1a(const std::vector<uint8_t>& bytes) {
    uint64_t hash = 1469598103934665603ull;
    for (uint8_t b : bytes) {
        hash ^= b;
        hash *= 1099511628211ull;
    }
    return hash;
}

class Lcg {
public:
    explicit Lcg(uint32_t seed) : state_(seed) {}

    uint32_t Next() {
        state_ = state_ * 1664525u + 1013904223u;
        return state_ >> 8;
    }

private:
    uint32_t state_ = 0;
};

struct Model {
    uint32_t start[kBuckets + 2] = {};
    uint32_t adj_start[kBuckets] = {};
    uint32_t adj_freq[kBuckets] = {};
    uint32_t base_sym[kBuckets] = {};
    uint32_t used = 0;
};

inline Model ModelOf(uint32_t index) {
    Model md;
    const uint16_t* freq = kBcPackModelFreq[index];
    md.used = index / 16u + 2u;
    uint32_t at = 0;
    for (uint32_t b = 0; b < md.used; ++b) {
        md.start[b] = at;
        at += static_cast<uint32_t>(freq[b]) << (b > 0 ? b - 1 : 0);
    }
    for (uint32_t b = md.used; b <= kBuckets + 1; ++b) {
        md.start[b] = 1u << 16;
    }
    md.adj_start[0] = 1;
    md.adj_freq[0] = static_cast<uint32_t>(freq[0]) - 1u;
    md.base_sym[0] = 0;
    for (uint32_t b = 1; b < md.used; ++b) {
        md.adj_start[b] = md.start[b];
        md.adj_freq[b] = freq[b];
        md.base_sym[b] = 1u << (b - 1u);
    }
    return md;
}

inline uint32_t BucketOf(const Model& md, uint32_t slot) {
    uint32_t b = 0;
    while (md.start[b + 1] <= slot) {
        ++b;
    }
    return b;
}

struct SymbolOf {
    uint32_t bucket = 0;
    uint32_t index = 0;
    uint32_t freq = 0;
    uint32_t adj_start = 0;
};

inline SymbolOf SymbolLookup(const Model& md, uint32_t symbol) {
    uint32_t bucket = 0;
    for (uint32_t b = 1; b < md.used; ++b) {
        if (symbol >= md.base_sym[b]) {
            bucket = b;
        }
    }
    SymbolOf out;
    out.bucket = bucket;
    out.index = symbol - md.base_sym[bucket];
    out.freq = md.adj_freq[bucket];
    out.adj_start = md.adj_start[bucket];
    return out;
}

inline bool EncodeFragment(const Model& md, const std::vector<uint8_t>& symbols,
                           std::vector<uint8_t>& payload) {
    payload.clear();
    const size_t n = symbols.size();
    if (n == 0) {
        return true;
    }
    std::vector<SymbolOf> params(n);
    for (size_t i = 0; i < n; ++i) {
        params[i] = SymbolLookup(md, symbols[i]);
        if (params[i].freq == 0 || params[i].index >= params[i].freq) {
            return false;
        }
    }
    uint32_t state = 0;
    {
        const SymbolOf& last = params[n - 1];
        uint32_t high = 256;
        uint32_t slot = last.adj_start + last.index * last.freq;
        if (slot == 0) {
            high = 257;
            slot = 0;
        }
        if (high * last.freq > kLow) {
            return false;
        }
        state = (high << 16) | slot;
        if (state <= kLow) {
            return false;
        }
    }
    std::vector<std::vector<uint8_t>> between(n);
    for (size_t i = n - 1; i-- > 0;) {
        const SymbolOf& p = params[i];
        std::vector<uint8_t>& bytes = between[i];
        while (static_cast<uint64_t>(state) >= static_cast<uint64_t>(p.freq) * 65536ull) {
            if (bytes.size() == 3) {
                return false;
            }
            bytes.push_back(static_cast<uint8_t>(state & 0xFFu));
            state >>= 8;
        }
        const uint32_t remainder = state % p.freq;
        const uint32_t high = state / p.freq;
        if (high > 0xFFFFu) {
            return false;
        }
        const uint32_t slot = p.adj_start + p.index * p.freq + remainder;
        if (slot > 0xFFFFu) {
            return false;
        }
        state = (high << 16) | slot;
        if (state <= kLow) {
            return false;
        }
    }
    if (state >> 24 == 0) {
        return false;
    }
    payload.push_back(static_cast<uint8_t>(state >> 24));
    payload.push_back(static_cast<uint8_t>(state >> 16));
    payload.push_back(static_cast<uint8_t>(state >> 8));
    payload.push_back(static_cast<uint8_t>(state));
    for (size_t i = 0; i + 1 < n; ++i) {
        for (size_t k = between[i].size(); k-- > 0;) {
            payload.push_back(between[i][k]);
        }
    }
    return true;
}

struct FormatPlan {
    std::vector<uint8_t> widths;
    uint32_t per = 1;
    uint32_t block_bytes = 16;
};

inline FormatPlan PlanOf(uint32_t bc) {
    switch (bc) {
        case 1:
            return FormatPlan{{7, 7, 4, 5, 4, 4, 5, 4, 7, 7, 7, 7}, 1, 8};
        case 3:
            return FormatPlan{{3, 3, 7, 5, 5, 5, 5, 4, 5, 4, 7, 7}, 2, 16};
        case 4:
            return FormatPlan{{7, 7, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5}, 1, 8};
        case 5:
            return FormatPlan{{3, 3, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5}, 2, 16};
        case 6:
            return FormatPlan{{3, 3, 7, 7, 7, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7, 4}, 2, 16};
        case 7:
            return FormatPlan{{3, 3, 7, 7, 7, 7, 7, 6, 6, 4, 5, 7, 7, 7, 7, 4}, 2, 16};
    }
    return FormatPlan{};
}

struct BuilderLane {
    uint8_t width = 0;
    std::vector<uint8_t> wire;
    size_t cursor = 0;
    uint8_t phase = 0;
    bool has_long = false;
    bool has_reset = false;
    uint32_t model = 0;
    bool need = true;
    bool has_latch = false;
    uint8_t latch = 0;
    bool has_out = false;
    uint8_t out = 0;
    bool stalled = false;
    uint32_t x = 0;
    uint32_t left = 0;
};

inline void BuildStep(BuilderLane& ln) {
    if (ln.phase != 3) {
        if (!ln.has_latch) {
            return;
        }
        const uint8_t b = ln.latch;
        ln.has_latch = false;
        ln.need = true;
        switch (ln.phase) {
            case 0: {
                const uint8_t group = static_cast<uint8_t>(ln.width - (b >> 6));
                ln.model = static_cast<uint32_t>(group) * 16u + (b & 15u);
                ln.has_reset = (b & 0x10u) != 0;
                ln.has_long = (b & 0x20u) != 0;
                ln.left = 0;
                ln.phase = 1;
                break;
            }
            case 1:
                if (ln.has_long) {
                    ln.left = b;
                    ln.phase = 2;
                } else {
                    ln.left = static_cast<uint32_t>(b) + 1u;
                    ln.phase = 3;
                }
                break;
            default:
                ln.left = ((static_cast<uint32_t>(b) << 8) | ln.left) + 257u;
                ln.phase = 3;
                break;
        }
        return;
    }
    uint32_t x = ln.x;
    if (x < kLow && ln.has_latch) {
        const uint8_t b = ln.latch;
        ln.has_latch = false;
        --ln.left;
        x = (x << 8) | b;
    }
    ln.need = (ln.left != 0) && !ln.has_latch;
    if (x > kLow) {
        const Model md = ModelOf(ln.model);
        const uint32_t slot = x & 0xFFFFu;
        const uint32_t bucket = BucketOf(md, slot);
        const uint32_t offset = slot - md.adj_start[bucket];
        const uint32_t freq = md.adj_freq[bucket];
        const uint32_t index = offset / freq;
        ln.x = (x >> 16) * freq + (offset - index * freq);
        ln.out = static_cast<uint8_t>(md.base_sym[bucket] + index);
        ln.has_out = true;
    } else if (ln.left != 0) {
        ln.x = x;
    } else {
        ln.phase = 0;
        ln.need = !ln.has_latch;
        if (ln.has_reset) {
            ln.x = 0;
        }
    }
}

inline bool Interleave(std::vector<BuilderLane>& lanes, uint32_t per, uint32_t blocks,
                       std::vector<uint8_t>& stream, std::vector<uint8_t>& records) {
    const size_t width_count = lanes.size();
    const size_t stride = width_count * per;
    const size_t total = static_cast<size_t>(blocks) * per;
    const uint32_t full = static_cast<uint32_t>((1ull << width_count) - 1ull);
    stream.clear();
    records.assign(stride * blocks, 0);
    uint32_t pos = 0;
    uint32_t done = 0;
    size_t idle = 0;
    size_t rec_at = 0;
    while (pos < total) {
        size_t taken = 0;
        bool moved = false;
        for (size_t j = 0; j < width_count; ++j) {
            BuilderLane& ln = lanes[j];
            const uint32_t bit = 1u << j;
            const size_t before = taken;
            if (!ln.stalled) {
                BuildStep(ln);
            }
            const bool waiting = ln.has_out && (done & bit) != 0;
            if (ln.need && !waiting && taken < kRoundBytes) {
                if (ln.cursor >= ln.wire.size()) {
                    return false;
                }
                ln.latch = ln.wire[ln.cursor++];
                ln.has_latch = true;
                stream.push_back(ln.latch);
                ++taken;
            }
            ln.stalled = (ln.need && before >= kRoundBytes) || waiting;
            if (!ln.stalled && ln.has_out) {
                records[rec_at + j * per] = ln.out;
                ln.has_out = false;
                done |= bit;
                moved = true;
            }
        }
        if (done == full) {
            ++pos;
            rec_at += (pos % per == 0) ? (stride - per + 1) : 1;
            done = 0;
            moved = true;
        }
        idle = (taken > 0 || moved) ? 0 : idle + 1;
        if (idle > 3) {
            return false;
        }
    }
    return true;
}

inline std::vector<uint32_t> NonZeroControlIndices() {
    std::vector<uint32_t> out;
    for (uint32_t i = 0; i < 512; ++i) {
        if (kBcPackCtrl7[i] != 0) {
            out.push_back(i);
        }
    }
    return out;
}

inline bool BuildBcPackVector(uint32_t bc,
                              uint32_t blocks,
                              uint32_t fragments,
                              uint32_t seed,
                              std::vector<uint8_t>& stream,
                              std::vector<uint8_t>& records) {
    const FormatPlan plan = PlanOf(bc);
    if (plan.widths.empty() || blocks == 0) {
        return false;
    }
    const size_t width_count = plan.widths.size();
    const size_t stride = width_count * plan.per;
    Lcg rng(seed ^ (bc * 2654435761u) ^ (blocks * 7919u));
    records.assign(stride * blocks, 0);
    const size_t mode_byte = stride - 2;
    const size_t part_byte = stride - 1;
    const std::vector<uint32_t> controls = NonZeroControlIndices();
    for (uint32_t block = 0; block < blocks; ++block) {
        for (size_t lane = 0; lane < width_count; ++lane) {
            const uint32_t mask = (1u << (plan.widths[lane] + 1u)) - 1u;
            for (uint32_t k = 0; k < plan.per; ++k) {
                records[block * stride + lane * plan.per + k] =
                    static_cast<uint8_t>(rng.Next() & mask);
            }
        }
        if (bc == 6) {
            records[block * stride + mode_byte] = static_cast<uint8_t>(block % 14u);
            records[block * stride + part_byte] = static_cast<uint8_t>(block % 32u);
        } else if (bc == 7) {
            const uint32_t control = controls[block % controls.size()];
            records[block * stride + mode_byte] = static_cast<uint8_t>(control & 31u);
            records[block * stride + part_byte] = static_cast<uint8_t>((control >> 5) & 15u);
        }
    }

    std::vector<BuilderLane> lanes(width_count);
    for (size_t lane = 0; lane < width_count; ++lane) {
        BuilderLane& ln = lanes[lane];
        ln.width = plan.widths[lane];
        std::vector<uint8_t> symbols;
        symbols.reserve(static_cast<size_t>(blocks) * plan.per);
        for (uint32_t block = 0; block < blocks; ++block) {
            for (uint32_t k = 0; k < plan.per; ++k) {
                symbols.push_back(records[block * stride + lane * plan.per + k]);
            }
        }
        const Model md = ModelOf(static_cast<uint32_t>(plan.widths[lane]) * 16u);
        const uint32_t splits = fragments == 0 ? 1u : fragments;
        uint32_t used = splits;
        if (used > symbols.size()) {
            used = static_cast<uint32_t>(symbols.size());
        }
        for (uint32_t f = 0; f < used; ++f) {
            const size_t begin = symbols.size() * f / used;
            const size_t end = symbols.size() * (f + 1u) / used;
            std::vector<uint8_t> chunk(symbols.begin() + static_cast<long>(begin),
                                       symbols.begin() + static_cast<long>(end));
            std::vector<uint8_t> payload;
            if (!EncodeFragment(md, chunk, payload) || payload.empty()) {
                return false;
            }
            std::vector<uint8_t>& wire = ln.wire;
            if (payload.size() <= 256) {
                wire.push_back(0x10u);
                wire.push_back(static_cast<uint8_t>(payload.size() - 1u));
            } else {
                const uint32_t length = static_cast<uint32_t>(payload.size()) - 257u;
                wire.push_back(0x30u);
                wire.push_back(static_cast<uint8_t>(length & 0xFFu));
                wire.push_back(static_cast<uint8_t>((length >> 8) & 0xFFu));
            }
            wire.insert(wire.end(), payload.begin(), payload.end());
        }
    }
    if (!Interleave(lanes, plan.per, blocks, stream, records)) {
        return false;
    }
    for (const BuilderLane& ln : lanes) {
        if (ln.cursor != ln.wire.size()) {
            return false;
        }
    }
    return true;
}

inline bool BuildBcPackVectorRetry(uint32_t bc,
                                   uint32_t blocks,
                                   uint32_t fragments,
                                   uint32_t base_seed,
                                   std::vector<uint8_t>& stream,
                                   std::vector<uint8_t>& records) {
    for (uint32_t attempt = 0; attempt < 32; ++attempt) {
        if (BuildBcPackVector(bc, blocks, fragments, base_seed + attempt * 977u, stream,
                              records)) {
            return true;
        }
    }
    return false;
}

}  // namespace bcpack_test
