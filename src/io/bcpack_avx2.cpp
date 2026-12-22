// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bcpack_avx2.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "bcpack_bc67_tables.h"
#include "bcpack_tables.h"

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#define BW_BCPACK_X86 1
#include <immintrin.h>
#endif

namespace blackwall::io::avx2 {
namespace {

constexpr uint32_t kLow = 1u << 24;
constexpr uint32_t kBuckets = 9;
constexpr size_t kRoundBytes = 8;
constexpr size_t kHistory = 256;
constexpr size_t kDictionary = 255;
constexpr uint32_t kModels = 128;

inline uint32_t Popcount32(uint32_t v) {
    v = v - ((v >> 1) & 0x55555555u);
    v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
    return (((v + (v >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;
}

#if defined(BW_BCPACK_X86)

// ---------------------------------------------------------------------------
// The 16-lane rANS fast path
// ---------------------------------------------------------------------------

struct FastRansTables {
    alignas(32) int32_t start[kModels][kBuckets + 1] = {};
    alignas(32) int32_t adj_start[kModels * kBuckets] = {};
    alignas(32) int32_t adj_freq[kModels * kBuckets] = {};
    alignas(32) int32_t base_sym[kModels * kBuckets] = {};
    alignas(32) uint32_t recip_lo[kModels * kBuckets] = {};
    alignas(32) uint32_t recip_hi[kModels * kBuckets] = {};
};

struct RankTable {
    uint8_t rank[256][8] = {};
};

constexpr RankTable MakeRankTable() {
    RankTable t;
    for (uint32_t mask = 0; mask < 256; ++mask) {
        for (uint32_t j = 0; j < 8; ++j) {
            uint32_t count = 0;
            for (uint32_t k = 0; k < j; ++k) {
                count += (mask >> k) & 1u;
            }
            t.rank[mask][j] = static_cast<uint8_t>(count);
        }
    }
    return t;
}

inline constexpr RankTable kRank = MakeRankTable();

struct ByteMaskTable {
    uint8_t bytes[256][8] = {};
};

constexpr ByteMaskTable MakeByteMaskTable() {
    ByteMaskTable t;
    for (uint32_t mask = 0; mask < 256; ++mask) {
        for (uint32_t j = 0; j < 8; ++j) {
            t.bytes[mask][j] = static_cast<uint8_t>(((mask >> j) & 1u) != 0u ? 0xFFu : 0x00u);
        }
    }
    return t;
}

inline constexpr ByteMaskTable kByteMask = MakeByteMaskTable();

const FastRansTables& GetFastRansTables() {
    static const FastRansTables tables = [] {
        FastRansTables out;
        for (uint32_t model = 0; model < kModels; ++model) {
            const uint16_t* freq = kBcPackModelFreq[model];
            const uint32_t used = model / 16u + 2u;
            uint32_t start[kBuckets + 2] = {};
            uint32_t at = 0;
            for (uint32_t b = 0; b < used; ++b) {
                start[b] = at;
                at += static_cast<uint32_t>(freq[b]) << (b > 0 ? b - 1 : 0);
            }
            for (uint32_t b = used; b <= kBuckets + 1; ++b) {
                start[b] = 1u << 16;
            }
            for (uint32_t b = 0; b <= kBuckets; ++b) {
                out.start[model][b] = static_cast<int32_t>(start[b]);
            }
            for (uint32_t b = 0; b < kBuckets; ++b) {
                const uint32_t index = model * kBuckets + b;
                if (b == 0) {
                    out.adj_start[index] = 1;
                    out.adj_freq[index] = static_cast<int32_t>(freq[0]) - 1;
                    out.base_sym[index] = 0;
                    out.recip_lo[index] = 0;
                    out.recip_hi[index] = 0;
                } else if (b < used) {
                    const uint64_t recip =
                        ((1ull << 32) + static_cast<uint64_t>(freq[b]) - 1ull) / freq[b];
                    out.adj_start[index] = static_cast<int32_t>(start[b]);
                    out.adj_freq[index] = static_cast<int32_t>(freq[b]);
                    out.base_sym[index] = static_cast<int32_t>(1u << (b - 1u));
                    out.recip_lo[index] = static_cast<uint32_t>(recip & 0xFFFFFFFFull);
                    out.recip_hi[index] = static_cast<uint32_t>(recip >> 32);
                }
            }
        }
        return out;
    }();
    return tables;
}

// The high 32 bits of the 32x32 -> 64 unsigned product of every dword lane.
inline __m256i MulHighU32(__m256i a, __m256i b) {
    const __m256i even = _mm256_mul_epu32(a, b);
    const __m256i odd = _mm256_mul_epu32(_mm256_srli_epi64(a, 32), _mm256_srli_epi64(b, 32));
    const __m256i even_hi = _mm256_srli_epi64(even, 32);
    const __m256i odd_hi = _mm256_slli_epi64(_mm256_srli_epi64(odd, 32), 32);
    return _mm256_or_si256(even_hi, odd_hi);
}

// One branchless rANS symbol decode over 8 lanes: bucket count, reciprocal
// multiply and state advance.
inline void Decode8(__m256i x,
                    __m256i base_index,
                    const __m256i thresholds[8],
                    const FastRansTables& tables,
                    __m256i* out_x,
                    __m256i* out_sym) {
    const __m256i slot = _mm256_and_si256(x, _mm256_set1_epi32(0xFFFF));
    __m256i bucket = _mm256_setzero_si256();
    for (int b = 0; b < 8; ++b) {
        const __m256i ge = _mm256_cmpgt_epi32(
            slot, _mm256_sub_epi32(thresholds[b], _mm256_set1_epi32(1)));
        bucket = _mm256_sub_epi32(bucket, ge);
    }
    const __m256i index = _mm256_add_epi32(base_index, bucket);
    const __m256i adj_start =
        _mm256_i32gather_epi32(reinterpret_cast<const int*>(tables.adj_start), index, 4);
    const __m256i adj_freq =
        _mm256_i32gather_epi32(reinterpret_cast<const int*>(tables.adj_freq), index, 4);
    const __m256i base_sym =
        _mm256_i32gather_epi32(reinterpret_cast<const int*>(tables.base_sym), index, 4);
    const __m256i recip_lo =
        _mm256_i32gather_epi32(reinterpret_cast<const int*>(tables.recip_lo), index, 4);
    const __m256i recip_hi =
        _mm256_i32gather_epi32(reinterpret_cast<const int*>(tables.recip_hi), index, 4);
    const __m256i offset = _mm256_sub_epi32(slot, adj_start);
    const __m256i q = _mm256_add_epi32(MulHighU32(offset, recip_lo),
                                       _mm256_mullo_epi32(offset, recip_hi));
    *out_sym = _mm256_add_epi32(base_sym, q);
    const __m256i rem = _mm256_sub_epi32(offset, _mm256_mullo_epi32(q, adj_freq));
    *out_x = _mm256_add_epi32(
        _mm256_mullo_epi32(_mm256_srli_epi32(x, 16), adj_freq), rem);
}

// Packs the low byte of 16 dwords into 16 contiguous bytes.
inline __m128i LowBytes16(__m256i a, __m256i b) {
    const __m256i mask = _mm256_setr_epi8(
        0, 4, 8, 12, -128, -128, -128, -128, -128, -128, -128, -128, -128, -128, -128, -128,
        0, 4, 8, 12, -128, -128, -128, -128, -128, -128, -128, -128, -128, -128, -128, -128);
    const __m256i sa = _mm256_shuffle_epi8(a, mask);
    const __m256i sb = _mm256_shuffle_epi8(b, mask);
    const __m128i a8 = _mm_unpacklo_epi32(_mm256_castsi256_si128(sa),
                                          _mm256_extracti128_si256(sa, 1));
    const __m128i b8 = _mm_unpacklo_epi32(_mm256_castsi256_si128(sb),
                                          _mm256_extracti128_si256(sb, 1));
    return _mm_unpacklo_epi64(a8, b8);
}

inline __m256i MaskVec8(uint32_t mask8) {
    const __m128i raw = _mm_loadl_epi64(
        reinterpret_cast<const __m128i*>(kByteMask.bytes[mask8 & 0xFFu]));
    return _mm256_cmpgt_epi32(_mm256_cvtepu8_epi32(raw), _mm256_setzero_si256());
}

inline unsigned Ctz32(uint32_t v) {
    unsigned at = 0;
    while ((v & 1u) == 0u) {
        v >>= 1;
        ++at;
    }
    return at;
}

#endif  // BW_BCPACK_X86

}  // namespace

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
                       size_t per) {
#if defined(BW_BCPACK_X86)
    if (!src || !records || !in_at || !pos || !rec_at || !done || per == 0 || per > 2 ||
        stride < 16 * per) {
        return 0;
    }
    const FastRansTables& tables = GetFastRansTables();
    __m256i x[2];
    __m256i left[2];
    __m256i latch[2];
    __m256i outv[2];
    __m256i base_index[2];
    __m256i thresholds[2][8];
    for (int h = 0; h < 2; ++h) {
        x[h] = _mm256_load_si256(reinterpret_cast<const __m256i*>(state.x + h * 8));
        left[h] = _mm256_load_si256(reinterpret_cast<const __m256i*>(state.left + h * 8));
        const __m256i model =
            _mm256_load_si256(reinterpret_cast<const __m256i*>(state.model + h * 8));
        latch[h] = _mm256_load_si256(reinterpret_cast<const __m256i*>(state.latch + h * 8));
        outv[h] = _mm256_load_si256(reinterpret_cast<const __m256i*>(state.out + h * 8));
        base_index[h] = _mm256_mullo_epi32(model, _mm256_set1_epi32(kBuckets));
        const __m256i model10 = _mm256_mullo_epi32(model, _mm256_set1_epi32(kBuckets + 1));
        for (int b = 1; b <= 8; ++b) {
            const __m256i index = _mm256_add_epi32(model10, _mm256_set1_epi32(b));
            thresholds[h][b - 1] = _mm256_i32gather_epi32(
                reinterpret_cast<const int*>(tables.start), index, 4);
        }
    }
    const __m256i zero = _mm256_setzero_si256();
    const __m256i ones = _mm256_set1_epi32(1);
    const __m256i low_limit = _mm256_set1_epi32(static_cast<int>(kLow));
    const size_t records_bytes = static_cast<size_t>(records_end - records);
    uint32_t hl = state.has_latch_mask & 0xFFFFu;
    uint32_t ho = state.has_out_mask & 0xFFFFu;
    uint32_t stalled = state.stalled_mask & 0xFFFFu;
    uint32_t need = state.need_mask & 0xFFFFu;
    const uint32_t full = 0xFFFFu;
    size_t rounds = 0;

    while (*pos < total) {
        bool left_ok = true;
        for (int h = 0; h < 2; ++h) {
            const __m256i gt = _mm256_cmpgt_epi32(left[h], ones);
            const __m256i le = _mm256_xor_si256(gt, _mm256_set1_epi32(-1));
            if (_mm256_movemask_ps(_mm256_castsi256_ps(le)) != 0) {
                left_ok = false;
            }
        }
        if (!left_ok) {
            break;
        }
        const uint32_t step_mask = (~stalled) & full;
        uint32_t lt_mask = 0;
        for (int h = 0; h < 2; ++h) {
            const __m256i lt = _mm256_cmpeq_epi32(_mm256_srli_epi32(x[h], 24), zero);
            lt_mask |= static_cast<uint32_t>(
                           _mm256_movemask_ps(_mm256_castsi256_ps(lt)))
                       << (h * 8);
        }
        const uint32_t renorm = step_mask & hl & lt_mask;
        const uint32_t hl_step = hl & ~renorm;
        const uint32_t need_after = ((need & ~step_mask) | (step_mask & ~hl_step)) & full;
        __m256i candidate[2];
        __m256i renorm_vec[2];
        for (int h = 0; h < 2; ++h) {
            renorm_vec[h] = MaskVec8((renorm >> (h * 8)) & 0xFFu);
            const __m256i shifted = _mm256_or_si256(
                _mm256_slli_epi32(x[h], 8), latch[h]);
            candidate[h] = _mm256_blendv_epi8(x[h], shifted, renorm_vec[h]);
            left[h] = _mm256_sub_epi32(
                left[h], _mm256_and_si256(renorm_vec[h], ones));
        }
        uint32_t bad_mask = 0;
        for (int h = 0; h < 2; ++h) {
            const __m256i too_low = _mm256_cmpeq_epi32(
                _mm256_srli_epi32(candidate[h], 24), zero);
            const __m256i at_low = _mm256_cmpeq_epi32(candidate[h], low_limit);
            const __m256i bad = _mm256_or_si256(too_low, at_low);
            bad_mask |= static_cast<uint32_t>(
                            _mm256_movemask_ps(_mm256_castsi256_ps(bad)))
                        << (h * 8);
        }
        const uint32_t dec_mask = step_mask & (~bad_mask) & full;
        __m256i dec_vec[2];
        for (int h = 0; h < 2; ++h) {
            dec_vec[h] = MaskVec8((dec_mask >> (h * 8)) & 0xFFu);
            __m256i next_x;
            __m256i sym;
            Decode8(candidate[h], base_index[h], thresholds[h], tables, &next_x, &sym);
            x[h] = _mm256_blendv_epi8(candidate[h], next_x, dec_vec[h]);
            outv[h] = _mm256_blendv_epi8(outv[h], sym, dec_vec[h]);
        }
        const uint32_t ho_after = (ho | dec_mask) & full;
        const uint32_t done_start = *done & full;
        const uint32_t waiting = ho_after & done_start;
        const uint32_t feed = need_after & (~waiting) & full;
        uint32_t feed_take = feed;
        if (Popcount32(feed_take) > kRoundBytes) {
            uint32_t rest = feed;
            feed_take = 0;
            unsigned taken_so_far = 0;
            while (rest != 0 && taken_so_far < kRoundBytes) {
                const uint32_t bit = rest & (~rest + 1u);
                feed_take |= bit;
                rest ^= bit;
                ++taken_so_far;
            }
        }
        const unsigned taken = static_cast<unsigned>(Popcount32(feed_take));
        if (taken > 0 && *in_at + kRoundBytes > src_size) {
            break;
        }
        if (taken > 0) {
            const uint32_t low_mask = feed_take & 0xFFu;
            const uint32_t high_mask = (feed_take >> 8) & 0xFFu;
            const __m128i raw = _mm_loadl_epi64(
                reinterpret_cast<const __m128i*>(src + *in_at));
            const __m256i bytes = _mm256_broadcastsi128_si256(raw);
            const __m128i ranks_low = _mm_loadl_epi64(
                reinterpret_cast<const __m128i*>(kRank.rank[low_mask]));
            const __m128i ranks_high_base = _mm_loadl_epi64(
                reinterpret_cast<const __m128i*>(kRank.rank[high_mask]));
            const __m128i ranks_high = _mm_add_epi8(
                ranks_high_base,
                _mm_set1_epi8(static_cast<char>(Popcount32(low_mask))));
            const __m256i idx_low = _mm256_or_si256(
                _mm256_cvtepu8_epi32(ranks_low), _mm256_set1_epi32(0x80808000));
            const __m256i idx_high = _mm256_or_si256(
                _mm256_cvtepu8_epi32(ranks_high), _mm256_set1_epi32(0x80808000));
            const __m256i dist_low = _mm256_shuffle_epi8(bytes, idx_low);
            const __m256i dist_high = _mm256_shuffle_epi8(bytes, idx_high);
            latch[0] = _mm256_blendv_epi8(latch[0], dist_low, MaskVec8(low_mask));
            latch[1] = _mm256_blendv_epi8(latch[1], dist_high, MaskVec8(high_mask));
        }
        const uint32_t hl_next = (hl_step | feed_take) & full;
        const uint32_t stalled_next = (waiting | (feed & ~feed_take)) & full;
        const uint32_t deliver = ho_after & (~stalled_next) & full;
        if (taken == 0 && deliver == 0) {
            break;
        }
        const uint32_t ho_next = ho_after & (~deliver) & full;
        const __m128i bytes16 = LowBytes16(outv[0], outv[1]);
        if (deliver == full) {
            if (per == 1) {
                if (*rec_at + 16 > records_bytes) {
                    break;
                }
                _mm_storeu_si128(reinterpret_cast<__m128i*>(records + *rec_at), bytes16);
            } else {
                const size_t k = *pos % per;
                if (*rec_at < k || (*rec_at - k) + 32 > records_bytes) {
                    break;
                }
                const size_t block_base = *rec_at - k;
                const __m256i expand = (k == 0)
                    ? _mm256_cvtepu8_epi16(bytes16)
                    : _mm256_slli_epi16(_mm256_cvtepu8_epi16(bytes16), 8);
                const __m256i existing = _mm256_loadu_si256(
                    reinterpret_cast<const __m256i*>(records + block_base));
                const __m256i select = (k == 0)
                    ? _mm256_set1_epi32(0x00FF00FF)
                    : _mm256_set1_epi32(static_cast<int>(0xFF00FF00u));
                const __m256i merged = _mm256_blendv_epi8(existing, expand, select);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(records + block_base), merged);
            }
        } else if (deliver != 0) {
            alignas(16) uint8_t tmp[16];
            _mm_storeu_si128(reinterpret_cast<__m128i*>(tmp), bytes16);
            uint32_t rest = deliver;
            while (rest != 0) {
                const unsigned j = Ctz32(rest);
                records[*rec_at + j * per] = tmp[j];
                rest &= rest - 1u;
            }
        }
        if (taken > 0) {
            *in_at += taken;
        }
        uint32_t done_next = (done_start | deliver) & full;
        if (done_next == full) {
            ++(*pos);
            *rec_at += ((*pos % per) == 0) ? (stride - per + 1) : 1;
            done_next = 0;
        }
        *done = done_next;
        hl = hl_next;
        ho = ho_next;
        stalled = stalled_next;
        need = need_after;
        ++rounds;
    }

    for (int h = 0; h < 2; ++h) {
        _mm256_store_si256(reinterpret_cast<__m256i*>(state.x + h * 8), x[h]);
        _mm256_store_si256(reinterpret_cast<__m256i*>(state.left + h * 8), left[h]);
        _mm256_store_si256(reinterpret_cast<__m256i*>(state.latch + h * 8), latch[h]);
        _mm256_store_si256(reinterpret_cast<__m256i*>(state.out + h * 8), outv[h]);
    }
    state.has_latch_mask = hl;
    state.has_out_mask = ho;
    state.stalled_mask = stalled;
    state.need_mask = need;
    return rounds;
#else
    (void)state;
    (void)src;
    (void)src_size;
    (void)in_at;
    (void)records;
    (void)records_end;
    (void)pos;
    (void)rec_at;
    (void)done;
    (void)total;
    (void)stride;
    (void)per;
    return 0;
#endif
}

// ---------------------------------------------------------------------------
// The BMI2 fast BC7 reconstruction path
// ---------------------------------------------------------------------------

#if defined(BW_BCPACK_X86)

namespace {

inline uint16_t ReadU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

constexpr std::array<std::array<int16_t, 2>, 256> MakeNibbles() {
    std::array<std::array<int16_t, 2>, 256> t{};
    for (int b = 0; b < 256; ++b) {
        uint8_t even = 0;
        uint8_t odd = 0;
        for (int k = 0; k < 4; ++k) {
            even |= static_cast<uint8_t>(((b >> (2 * k)) & 1) << k);
            odd |= static_cast<uint8_t>(((b >> (2 * k + 1)) & 1) << k);
        }
        t[b][0] = static_cast<int16_t>(even >> 1) ^ -static_cast<int16_t>(even & 1u);
        t[b][1] = static_cast<int16_t>(odd >> 1) ^ -static_cast<int16_t>(odd & 1u);
    }
    return t;
}

inline constexpr std::array<std::array<int16_t, 2>, 256> kNibbles = MakeNibbles();

// The low `bits` bits of a byte's two zigzag nibbles, per index width.
struct ResidualTable {
    uint8_t value[5][256][2] = {};
};

constexpr ResidualTable MakeResidualTable() {
    ResidualTable t;
    for (int bits = 1; bits <= 4; ++bits) {
        const uint8_t mask = static_cast<uint8_t>((1u << bits) - 1u);
        for (int b = 0; b < 256; ++b) {
            for (int k = 0; k < 2; ++k) {
                t.value[bits][b][k] =
                    static_cast<uint8_t>(static_cast<uint16_t>(kNibbles[b][k]) & mask);
            }
        }
    }
    return t;
}

inline constexpr ResidualTable kResidual = MakeResidualTable();

struct NibbleMasks {
    uint64_t mask[5] = {};
};

constexpr NibbleMasks MakeNibbleMasks() {
    NibbleMasks m;
    for (int bits = 1; bits <= 4; ++bits) {
        uint64_t v = 0;
        const uint64_t nibble = (1ull << bits) - 1ull;
        for (int p = 0; p < 16; ++p) {
            v |= nibble << (4 * p);
        }
        m.mask[bits] = v;
    }
    return m;
}

inline constexpr NibbleMasks kNibbleMasks = MakeNibbleMasks();

struct Bc7Layout {
    uint16_t ctrl = 0;
    bool valid = false;
    uint8_t mode = 0;
    uint8_t subsets = 0;
    uint8_t part = 0;
    uint8_t rot = 0;
    uint8_t precision[4] = {};
    uint16_t scale[8] = {};
    uint16_t keep[8] = {};
    uint8_t ch_count = 0;
    uint8_t ch_ch[4] = {};
    uint8_t ch_n[4] = {};
    uint8_t ch_drop[4] = {};
    uint8_t ch_shift[4] = {};
    uint8_t pbit_kind = 0;
    uint8_t pbit_precision = 0;
    uint8_t pbit_count = 0;
    uint8_t idx_bits[2] = {};
    uint8_t index_writes[2] = {};
    uint8_t index_write_count = 0;
    uint16_t anchors = 0;
    uint16_t header_value = 0;
    uint8_t header_bits = 0;
    uint64_t nibble_mask[2] = {};
    uint64_t anchor_keep[2] = {};
    uint8_t index_total_bits[2] = {};
};

bool PBits(uint32_t mode) {
    return mode == 0 || mode == 1 || mode == 3 || mode == 6 || mode == 7;
}

const Bc7Layout* GetBc7Layouts() {
    static const auto layouts = [] {
        std::array<Bc7Layout, 512> out{};
        for (size_t index = 0; index < out.size(); ++index) {
            const uint16_t ctrl = kBcPackCtrl7[index];
            Bc7Layout& l = out[index];
            l.ctrl = ctrl;
            l.valid = ctrl != 0;
            if (!l.valid) {
                continue;
            }
            const uint32_t mode = ctrl & 7u;
            const size_t subsets = static_cast<size_t>((ctrl & 0xFFu) >> 6);
            const size_t part = static_cast<size_t>((ctrl >> 8) & 63u);
            size_t rot = 0;
            if (mode == 4u || mode == 5u) {
                rot = static_cast<size_t>((ctrl >> 3) & 3u);
            }
            l.mode = static_cast<uint8_t>(mode);
            l.subsets = static_cast<uint8_t>(subsets);
            l.part = static_cast<uint8_t>(part);
            l.rot = static_cast<uint8_t>(rot);
            for (size_t c = 0; c < 4; ++c) {
                l.precision[c] = kBcPackBc7Bits[mode][c];
            }
            if (rot != 0) {
                std::swap(l.precision[3], l.precision[rot - 1]);
            } else if (PBits(mode)) {
                l.precision[0] += 1;
            }
            for (size_t c = 0; c < 8; ++c) {
                const uint8_t p = l.precision[c / 2];
                l.scale[c] = (p == 0) ? 0u : static_cast<uint16_t>(1u << (16 - p));
                l.keep[c] = static_cast<uint16_t>(0u - l.scale[c]);
            }
            l.header_value = static_cast<uint16_t>(1u << mode);
            l.header_bits = static_cast<uint8_t>(mode + 1u);
            auto put_header = [&l](uint64_t value, uint32_t n) {
                const uint64_t mask = (n >= 64) ? ~0ull : ((1ull << n) - 1ull);
                l.header_value = static_cast<uint16_t>(
                    l.header_value | ((value & mask) << l.header_bits));
                l.header_bits = static_cast<uint8_t>(l.header_bits + n);
            };
            switch (mode) {
                case 0:
                    put_header(part, 4);
                    break;
                case 1:
                case 2:
                case 3:
                case 7:
                    put_header(part, 6);
                    break;
                case 4:
                    put_header(rot, 2);
                    put_header((ctrl >> 5) & 1u, 1);
                    break;
                case 5:
                    put_header(rot, 2);
                    break;
                default:
                    break;
            }
            std::array<size_t, 4> order = {0, 1, 2, 3};
            if (rot != 0) {
                std::swap(order[3], order[rot - 1]);
            }
            for (size_t ch : order) {
                const uint8_t p = l.precision[ch];
                if (p == 0) {
                    continue;
                }
                const uint8_t drop = (ch == 0 && PBits(mode)) ? 1u : 0u;
                l.ch_ch[l.ch_count] = static_cast<uint8_t>(ch);
                l.ch_n[l.ch_count] = static_cast<uint8_t>(p - drop);
                l.ch_drop[l.ch_count] = drop;
                l.ch_shift[l.ch_count] = static_cast<uint8_t>(16 - p);
                ++l.ch_count;
            }
            if (mode == 1) {
                l.pbit_kind = 1;
                l.pbit_precision = l.precision[0];
                l.pbit_count = static_cast<uint8_t>(subsets);
            } else if (PBits(mode)) {
                l.pbit_kind = 2;
                l.pbit_precision = l.precision[0];
                l.pbit_count = static_cast<uint8_t>(2 * subsets);
            }
            l.idx_bits[0] = kBcPackBc7Index[mode][0];
            l.idx_bits[1] = kBcPackBc7Index[mode][1];
            l.anchors = 1;
            if (subsets == 2) {
                l.anchors = static_cast<uint16_t>(l.anchors | (1u << kBcPackAnchor2[part]));
            } else if (subsets == 3) {
                l.anchors = static_cast<uint16_t>(l.anchors |
                                                  (1u << kBcPackAnchor3a[part]) |
                                                  (1u << kBcPackAnchor3b[part]));
            }
            if (mode == 4) {
                l.index_writes[0] = 1;
                l.index_writes[1] = 0;
                l.index_write_count = 2;
            } else if (mode == 5) {
                l.index_writes[0] = 0;
                l.index_writes[1] = 1;
                l.index_write_count = 2;
            } else {
                l.index_writes[0] = 0;
                l.index_write_count = 1;
            }
            const unsigned anchor_count =
                static_cast<unsigned>(Popcount32(static_cast<unsigned>(l.anchors)));
            for (size_t set = 0; set < 2; ++set) {
                const uint8_t bits = l.idx_bits[set];
                if (bits == 0) {
                    l.nibble_mask[set] = 0;
                    l.anchor_keep[set] = 0;
                    l.index_total_bits[set] = 0;
                    continue;
                }
                const uint32_t total_bits = 16u * bits;
                const uint64_t full = (total_bits >= 64) ? ~0ull : ((1ull << total_bits) - 1ull);
                uint64_t removed = 0;
                for (size_t p = 0; p < 16; ++p) {
                    if ((l.anchors >> p) & 1u) {
                        removed |= 1ull << (bits * p + bits - 1u);
                    }
                }
                l.nibble_mask[set] = kNibbleMasks.mask[bits];
                l.anchor_keep[set] = full & ~removed;
                l.index_total_bits[set] = static_cast<uint8_t>(total_bits - anchor_count);
            }
        }
        return out;
    }();
    return layouts.data();
}

struct Bc7PackedState {
    uint16_t ctrl = 0;
    uint16_t rows[3][8] = {};
    uint8_t bits[2] = {};
    uint64_t ix[2] = {};
};

// Adds two 4-bit-per-pixel nibble vectors modulo the per-nibble mask.
inline uint64_t AddNibblesMod(uint64_t a, uint64_t b, uint64_t mask) {
    constexpr uint64_t kLow = 0x0F0F0F0F0F0F0F0Full;
    const uint64_t low = ((a & kLow) + (b & kLow)) & kLow;
    const uint64_t high = ((((a >> 4) & kLow) + ((b >> 4) & kLow)) & kLow) << 4;
    return (low | high) & mask;
}

inline uint64_t AlignReference(uint64_t reference, uint8_t ref_bits, uint8_t bits,
                               uint64_t mask) {
    if (ref_bits == 0 || ref_bits > 4 || bits == 0 || bits > 4) {
        return 0;
    }
    if (bits >= ref_bits) {
        return (reference << (bits - ref_bits)) & mask;
    }
    return (reference >> (ref_bits - bits)) & mask;
}

inline uint64_t DecodeResiduals(const uint8_t* s, const size_t (&offsets)[4], uint8_t bits) {
    uint64_t out = 0;
    auto put = [&out](size_t p, uint8_t v) {
        out |= static_cast<uint64_t>(v & 15u) << (4 * p);
    };
    for (size_t k = 0; k < 3; ++k) {
        for (size_t b = 0; b < 2; ++b) {
            const uint8_t byte = s[offsets[k] + b];
            put(4 * k + 2 * b, kResidual.value[bits][byte][1]);
            put(4 * k + 2 * b + 1, kResidual.value[bits][byte][0]);
        }
    }
    for (size_t b = 0; b < 2; ++b) {
        const uint8_t byte = s[offsets[3] + b];
        put(12 + 2 * b, kResidual.value[bits][byte][0]);
        put(13 + 2 * b, kResidual.value[bits][byte][1]);
    }
    return out;
}

class BitWriter {
public:
    void Put(uint64_t value, uint32_t n) {
        if (n > 0 && at_ < 128) {
            const uint64_t mask = (n >= 64) ? ~0ull : ((1ull << n) - 1ull);
            const uint64_t v = value & mask;
            const uint32_t word = at_ / 64;
            const uint32_t shift = at_ % 64;
            if (word == 0) {
                lo_ |= v << shift;
                if (shift + n > 64) {
                    hi_ |= v >> (64 - shift);
                }
            } else {
                hi_ |= v << shift;
            }
        }
        at_ += n;
    }

    void Store(uint8_t* out) const {
        uint64_t lo = lo_;
        uint64_t hi = hi_;
        for (int i = 0; i < 8; ++i) {
            out[i] = static_cast<uint8_t>(lo >> (8 * i));
            out[i + 8] = static_cast<uint8_t>(hi >> (8 * i));
        }
    }

private:
    uint64_t lo_ = 0;
    uint64_t hi_ = 0;
    uint32_t at_ = 0;
};

void PackBc7(const Bc7Layout& l, const Bc7PackedState& state, uint8_t* out) {
    BitWriter w;
    w.Put(l.header_value, l.header_bits);
    const size_t ends = 2u * l.subsets;
    for (size_t i = 0; i < l.ch_count; ++i) {
        const uint8_t ch = l.ch_ch[i];
        const uint32_t n = l.ch_n[i];
        const uint32_t drop = l.ch_drop[i];
        const uint32_t shift = l.ch_shift[i];
        const size_t col_base = 2u * ch;
        uint64_t fields = 0;
        for (size_t e = 0; e < ends; ++e) {
            const uint64_t field = state.rows[e / 2][col_base + (e % 2)] >> shift;
            const uint64_t part = _bzhi_u64(field >> drop, n);
            fields |= part << (static_cast<uint32_t>(e) * n);
        }
        w.Put(fields, n * static_cast<uint32_t>(ends));
    }
    if (l.pbit_kind != 0) {
        uint64_t shared = 0;
        const uint32_t shift = 16u - l.pbit_precision;
        if (l.pbit_kind == 1) {
            for (size_t row = 0; row < l.subsets; ++row) {
                shared |= ((state.rows[row][0] >> shift) & 1ull) << row;
            }
        } else {
            for (size_t e = 0; e < ends; ++e) {
                shared |= ((state.rows[e / 2][e % 2] >> shift) & 1ull) << e;
            }
        }
        w.Put(shared, l.pbit_count);
    }
    for (size_t i = 0; i < l.index_write_count; ++i) {
        const size_t set = l.index_writes[i];
        const uint8_t bits = l.idx_bits[set];
        if (bits == 0) {
            continue;
        }
        const uint64_t packed = _pext_u64(state.ix[set], l.nibble_mask[set]);
        const uint64_t trimmed = _pext_u64(packed, l.anchor_keep[set]);
        w.Put(trimmed, l.index_total_bits[set]);
    }
    w.Store(out);
}

void References(const uint8_t* s, size_t* out_ep, size_t* out_ix) {
    auto spread = [](uint8_t v) -> uint8_t {
        uint8_t out = 0;
        for (int k = 0; k < 4; ++k) {
            out |= static_cast<uint8_t>(((v >> k) & 1) << (2 * k));
        }
        return out;
    };
    auto interleave = [&spread](uint8_t a, uint8_t b) {
        return static_cast<uint8_t>(spread(static_cast<uint8_t>(a & 15u)) |
                                    (spread(static_cast<uint8_t>(b & 15u)) << 1));
    };
    const uint8_t d = interleave(s[0], s[1]);
    const uint8_t ix = interleave(s[2], s[3]);
    const uint8_t delta = static_cast<uint8_t>((d >> 1) ^ ((d & 1u) != 0u ? 0xFFu : 0u));
    *out_ep = static_cast<size_t>(static_cast<uint8_t>(ix + delta));
    *out_ix = ix;
}

template <typename T>
const T& Pick(size_t i, size_t r, const std::vector<T>& history, const std::vector<T>& dictionary,
              const T& zero) {
    if (r == 0) {
        return zero;
    }
    if (r <= i) {
        return history[(i - r) % kHistory];
    }
    return dictionary[r - i - 1];
}

const std::vector<Bc7PackedState>& GetBc7Dictionary() {
    static const std::vector<Bc7PackedState> dictionary = [] {
        std::vector<Bc7PackedState> out(kDictionary);
        for (size_t i = 0; i < kDictionary; ++i) {
            const uint8_t* p = kBcPackDictBc7 + i * kBcPackDictBc7Bytes;
            Bc7PackedState state;
            state.ctrl = ReadU16Le(p);
            for (size_t k = 0; k < 24; ++k) {
                state.rows[k / 8][k % 8] = ReadU16Le(p + 2 + k * 2);
            }
            state.bits[0] = p[50];
            state.bits[1] = p[51];
            for (size_t set = 0; set < 2; ++set) {
                const uint8_t bits = state.bits[set];
                if (bits == 0 || bits > 4) {
                    continue;
                }
                const uint16_t mask = static_cast<uint16_t>((1u << bits) - 1u);
                uint64_t packed = 0;
                for (size_t q = 0; q < 16; ++q) {
                    const uint16_t value =
                        static_cast<uint16_t>(ReadU16Le(p + 52 + (set * 16 + q) * 2) & mask);
                    packed |= static_cast<uint64_t>(value) << (4 * q);
                }
                state.ix[set] = packed;
            }
            out[i] = state;
        }
        return out;
    }();
    return dictionary;
}

}  // namespace

Status DecodeBc7Fast(const uint8_t* records, size_t blocks, size_t stride, uint8_t* out) {
    const Bc7Layout* layouts = GetBc7Layouts();
    const std::vector<Bc7PackedState>& dictionary = GetBc7Dictionary();
    std::vector<Bc7PackedState> history(kHistory);
    const Bc7PackedState zero{};
    const size_t offsets[2][4] = {{22, 24, 26, 28}, {12, 14, 16, 20}};
    for (size_t i = 0; i < blocks; ++i) {
        const uint8_t* s = records + i * stride;
        uint8_t* block = out + i * 16;
        size_t ep_ref = 0;
        size_t ix_ref = 0;
        References(s, &ep_ref, &ix_ref);
        const size_t ctrl_index =
            (static_cast<size_t>(s[31] & 15u) << 5) | static_cast<size_t>(s[30] & 31u);
        const Bc7Layout& layout = layouts[ctrl_index];
        if (!layout.valid) {
            return Status::Error(StatusCode::ParseError, "an unused BC7 control code");
        }
        const size_t subsets = layout.subsets;
        const bool three = subsets == 3;
        auto or0 = [three](uint8_t v) -> uint8_t { return three ? 0u : v; };
        auto if3 = [three](uint8_t v) -> uint8_t { return three ? v : 0u; };
        const uint8_t stored[3][8] = {
            {s[4], s[5], s[6], s[7], s[8], s[9], or0(s[10]), or0(s[11])},
            {s[12], s[13], s[14], s[15], s[16], s[17], or0(s[18]), or0(s[19])},
            {s[20], s[21], if3(s[10]), if3(s[11]), if3(s[18]), if3(s[19]), 0, 0},
        };
        const Bc7PackedState& ep_reference =
            Pick(i, ep_ref, history, dictionary, zero);
        Bc7PackedState current;
        current.ctrl = layout.ctrl;
        const size_t common =
            std::min(subsets, static_cast<size_t>((ep_reference.ctrl & 0xFFu) >> 6));
        for (size_t row = 0; row < subsets; ++row) {
            const uint16_t* base = ep_reference.rows[row < common ? row : 0];
            for (size_t c = 0; c < 8; ++c) {
                const uint8_t v = stored[row][c];
                const uint16_t residual = static_cast<uint16_t>(v >> 1) ^
                                          static_cast<uint16_t>((v & 1u) != 0u ? 0xFFFFu : 0u);
                const uint16_t scaled = static_cast<uint16_t>(
                    static_cast<uint32_t>(residual) * static_cast<uint32_t>(layout.scale[c]));
                current.rows[row][c] = static_cast<uint16_t>(
                    (base[c] & layout.keep[c]) + scaled);
            }
        }
        const Bc7PackedState& ix_reference =
            Pick(i, ix_ref, history, dictionary, zero);
        for (size_t set = 0; set < 2; ++set) {
            const uint8_t bits = layout.idx_bits[set];
            current.bits[set] = bits;
            if (bits == 0) {
                current.ix[set] = 0;
                continue;
            }
            const uint64_t residuals = DecodeResiduals(s, offsets[set], bits);
            const uint64_t mask = layout.nibble_mask[set];
            const uint64_t reference = AlignReference(
                ix_reference.ix[set], ix_reference.bits[set], bits, mask);
            current.ix[set] = AddNibblesMod(residuals, reference, mask);
        }
        history[i % kHistory] = current;
        PackBc7(layout, current, block);
    }
    return Status::Ok();
}

#else

Status DecodeBc7Fast(const uint8_t* records, size_t blocks, size_t stride, uint8_t* out) {
    (void)records;
    (void)blocks;
    (void)stride;
    (void)out;
    return Status::Error(StatusCode::NotImplemented, "AVX2/BMI2 kernels are x86 only");
}

#endif

}  // namespace blackwall::io::avx2
