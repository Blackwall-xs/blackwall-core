// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/io/bcpack.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#include "bcpack_avx2.h"
#include "bcpack_bc67_tables.h"
#include "bcpack_tables.h"
#include "blackwall/io/bcpack_rans.h"

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#define BW_BCPACK_X86 1
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace blackwall::io {
namespace {

struct BcPackCpuFeatures {
    bool avx2 = false;
    bool bmi2 = false;
};

const BcPackCpuFeatures& CpuFeatures() {
    static const BcPackCpuFeatures features = [] {
        BcPackCpuFeatures out;
#if defined(BW_BCPACK_X86) && defined(_MSC_VER)
        int regs[4] = {0, 0, 0, 0};
        __cpuid(regs, 0);
        if (regs[0] >= 7) {
            __cpuidex(regs, 1, 0);
            const bool osxsave = (regs[2] & (1 << 27)) != 0;
            const bool avx = (regs[2] & (1 << 28)) != 0;
            if (osxsave && avx) {
                const unsigned long long xcr0 = _xgetbv(0);
                if ((xcr0 & 0x6ull) == 0x6ull) {
                    __cpuidex(regs, 7, 0);
                    out.avx2 = (regs[1] & (1 << 5)) != 0;
                    out.bmi2 = (regs[1] & (1 << 8)) != 0;
                }
            }
        }
#elif defined(BW_BCPACK_X86)
        __builtin_cpu_init();
        out.avx2 = __builtin_cpu_supports("avx2") != 0;
        out.bmi2 = __builtin_cpu_supports("bmi2") != 0;
#endif
        return out;
    }();
    return features;
}

std::atomic<int> g_fast_override{-1};
std::atomic<uint64_t> g_rans_vector_rounds{0};
std::atomic<uint64_t> g_rans_scalar_rounds{0};
std::atomic<uint64_t> g_bc7_fast_blocks{0};
std::atomic<uint64_t> g_bc7_scalar_blocks{0};

bool FastSwitchArmed() {
    const char* value = std::getenv(kBcPackAvx2Switch);
    return value != nullptr && std::strcmp(value, "1") == 0;
}

bool FastRequested() {
    const int mode = g_fast_override.load(std::memory_order_relaxed);
    if (mode == 0) {
        return false;
    }
    if (mode == 1) {
        return true;
    }
    return FastSwitchArmed();
}

bool Avx2RansActive() {
    return FastRequested() && CpuFeatures().avx2;
}

bool Bmi2Bc7Active() {
    const BcPackCpuFeatures& features = CpuFeatures();
    return FastRequested() && features.avx2 && features.bmi2;
}

// The number of blocks the references reach back over.
constexpr size_t kHistory = 256;
// The number of dictionary entries that stand in for the blocks -1 to -255.
constexpr size_t kDictionary = 255;
// The models of the format and their buckets.
constexpr uint32_t kModels = 128;
constexpr uint32_t kBuckets = 9;
// The rANS lower bound.
constexpr uint32_t kLow = 1u << 24;
// The bytes the lanes take between them in a round.
constexpr size_t kRoundBytes = 8;

// One model of the format: the buckets' cumulative bases and the
// precomputed parameters of the decode.
//
// The bucket zero is special: the MDU's symbol zero starts at one and is
// one shorter, so its adjusted base is one and its frequency one less.
struct BcPackModel {
    uint32_t start[kBuckets + 2] = {};
    uint32_t adj_start[kBuckets] = {};
    uint32_t adj_freq[kBuckets] = {};
    uint32_t base_sym[kBuckets] = {};
    uint64_t adj_recip[kBuckets] = {};
    uint8_t bucket[256] = {};
};

struct BcPackModels {
    BcPackModel models[kModels];
};

const BcPackModels& GetModels() {
    static const BcPackModels models = [] {
        BcPackModels out;
        for (uint32_t model = 0; model < kModels; ++model) {
            const uint16_t* freq = kBcPackModelFreq[model];
            BcPackModel& md = out.models[model];
            // The model 16 * g + shape has g + 2 buckets; the bucket b > 0
            // holds 2^(b-1) symbols.
            const uint32_t used = model / 16 + 2;
            uint32_t at = 0;
            for (uint32_t b = 0; b < used; ++b) {
                md.start[b] = at;
                at += static_cast<uint32_t>(freq[b]) << (b > 0 ? b - 1 : 0);
            }
            for (uint32_t b = used; b <= kBuckets + 1; ++b) {
                md.start[b] = 1u << 16;
            }
            // The bucket of the first slot of each 256-slot window: the
            // search for a slot's bucket starts there and seldom moves on.
            for (uint32_t window = 0; window < 256; ++window) {
                const uint32_t first = window << 8;
                uint32_t count = 0;
                for (uint32_t b = 1; b <= kBuckets + 1; ++b) {
                    if (md.start[b] <= first) {
                        ++count;
                    }
                }
                md.bucket[window] = static_cast<uint8_t>(count);
            }
            md.adj_start[0] = 1;
            md.adj_freq[0] = freq[0] - 1;
            md.base_sym[0] = 0;
            md.adj_recip[0] = 0;
            for (uint32_t b = 1; b < used; ++b) {
                md.adj_start[b] = md.start[b];
                md.adj_freq[b] = freq[b];
                md.base_sym[b] = 1u << (b - 1);
                md.adj_recip[b] = ((1ull << 32) + freq[b] - 1) / freq[b];
            }
        }
        return out;
    }();
    return models;
}

// The bucket holding `slot` (below 65536): the last whose start is at or
// below it.
uint32_t BucketOf(const BcPackModel& md, uint32_t slot) {
    uint32_t b = md.bucket[slot >> 8];
    while (md.start[b + 1] <= slot) {
        ++b;
    }
    return b;
}

// One lane of the format: a run of fragments, each a header byte, a length
// and a payload of rANS-coded symbols.
struct FormatLane {
    // The symbol bits minus one at the full alphabet.
    uint8_t width = 0;
    // 0 header, 1 length (low byte), 2 length high byte, 3 payload.
    uint8_t phase = 0;
    bool has_long = false;
    bool has_reset = false;
    uint8_t model = 0;
    bool need = false;
    bool has_latch = false;
    uint8_t latch = 0;
    bool has_out = false;
    uint8_t out = 0;
    bool stalled = false;
    uint32_t x = 0;
    uint32_t left = 0;
};

// One step: take the latched byte (header, length or payload) and decode at
// most one symbol.
void Step(FormatLane& ln, const BcPackModels& models) {
    if (ln.phase != 3) {
        if (!ln.has_latch) {
            return;
        }
        const uint8_t b = ln.latch;
        ln.has_latch = false;
        ln.need = true;
        switch (ln.phase) {
            case 0: {
                // The top two bits shrink the alphabet.
                const uint8_t group = static_cast<uint8_t>(ln.width - (b >> 6));
                ln.model = static_cast<uint8_t>(group * 16 + (b & 15));
                ln.has_reset = (b & 0x10) != 0;
                ln.has_long = (b & 0x20) != 0;
                ln.left = 0;
                ln.phase = 1;
                break;
            }
            case 1:
                if (ln.has_long) {
                    ln.left = b;
                    ln.phase = 2;
                } else {
                    ln.left = static_cast<uint32_t>(b) + 1;
                    ln.phase = 3;
                }
                break;
            default: {
                ln.left = (static_cast<uint32_t>(b) << 8 | ln.left) + 257;
                ln.phase = 3;
                break;
            }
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
        const uint32_t slot = x & 0xFFFF;
        const BcPackModel& md = models.models[ln.model];
        const uint32_t bucket = BucketOf(md, slot);
        const uint32_t offset = slot - md.adj_start[bucket];
        const uint32_t q = static_cast<uint32_t>(
            (static_cast<uint64_t>(offset) * md.adj_recip[bucket]) >> 32);
        const uint32_t f = md.adj_freq[bucket];
        const uint32_t sym = md.base_sym[bucket] + q;
        const uint32_t rem = offset - q * f;
        ln.x = (x >> 16) * f + rem;
        ln.out = static_cast<uint8_t>(sym);
        ln.has_out = true;
    } else if (ln.left != 0) {
        // At exactly 2^24 the lane neither reads nor decodes again; only a
        // lane that has delivered its symbols may end up there.
        ln.x = x;
    } else {
        // The fragment ends; a byte read in this step does not reach the
        // carried state.
        ln.phase = 0;
        ln.need = !ln.has_latch;
        if (ln.has_reset) {
            ln.x = 0;
        }
    }
}

// Decodes `per` symbols per block on every lane into `records` (one record
// of `width_count * per` symbols per block), taking the input from the
// stream the lanes share, in the order of the schedule: each round the
// lanes step in order and take at most eight bytes between them.
Status Lanes(const BcPackModels& models, const uint8_t* widths, size_t width_count, size_t per,
             size_t blocks, const uint8_t* src, size_t src_size, uint8_t* records) {
    FormatLane lanes[16];
    for (size_t i = 0; i < width_count; ++i) {
        lanes[i].width = widths[i];
        lanes[i].need = true;
    }
    const size_t stride = width_count * per;
    const uint32_t full = static_cast<uint32_t>((1ull << width_count) - 1ull);
    size_t pos = 0;
    uint32_t done = 0;
    size_t idle = 0;
    // Where the symbol `pos` of lane 0 goes; lane j's is `per * j` further on.
    size_t rec_at = 0;
    size_t in_at = 0;
    const size_t total = blocks * per;
    const bool use_fast = width_count == 16 && Avx2RansActive();
    uint8_t* const records_end = records + stride * blocks;
    uint64_t vector_rounds = 0;
    uint64_t scalar_rounds = 0;
    auto finish = [&](Status status) {
        if (vector_rounds != 0) {
            g_rans_vector_rounds.fetch_add(vector_rounds, std::memory_order_relaxed);
        }
        if (scalar_rounds != 0) {
            g_rans_scalar_rounds.fetch_add(scalar_rounds, std::memory_order_relaxed);
        }
        return status;
    };
    while (pos < total) {
        if (use_fast) {
            bool payload = true;
            for (size_t j = 0; j < 16; ++j) {
                const FormatLane& ln = lanes[j];
                if (ln.phase != 3 || ln.left <= 1) {
                    payload = false;
                    break;
                }
            }
            if (payload) {
                avx2::Rans16State state;
                for (size_t j = 0; j < 16; ++j) {
                    const FormatLane& ln = lanes[j];
                    state.x[j] = ln.x;
                    state.left[j] = ln.left;
                    state.model[j] = ln.model;
                    state.latch[j] = ln.latch;
                    state.out[j] = ln.out;
                    const uint32_t bit = 1u << j;
                    if (ln.has_latch) state.has_latch_mask |= bit;
                    if (ln.has_out) state.has_out_mask |= bit;
                    if (ln.stalled) state.stalled_mask |= bit;
                    if (ln.need) state.need_mask |= bit;
                }
                const size_t rounds = avx2::RunRans16Rounds(
                    state, src, src_size, &in_at, records, records_end, &pos, &rec_at, &done,
                    total, stride, per);
                if (rounds > 0) {
                    for (size_t j = 0; j < 16; ++j) {
                        FormatLane& ln = lanes[j];
                        ln.x = state.x[j];
                        ln.left = state.left[j];
                        ln.latch = static_cast<uint8_t>(state.latch[j]);
                        ln.out = static_cast<uint8_t>(state.out[j]);
                        const uint32_t bit = 1u << j;
                        ln.has_latch = (state.has_latch_mask & bit) != 0;
                        ln.has_out = (state.has_out_mask & bit) != 0;
                        ln.stalled = (state.stalled_mask & bit) != 0;
                        ln.need = (state.need_mask & bit) != 0;
                    }
                    vector_rounds += rounds;
                    idle = 0;
                    continue;
                }
            }
        }
        ++scalar_rounds;
        size_t taken = 0;
        bool moved = false;
        for (size_t j = 0; j < width_count; ++j) {
            FormatLane& ln = lanes[j];
            const uint32_t bit = 1u << j;
            const size_t before = taken;
            if (!ln.stalled) {
                Step(ln, models);
            }
            const bool waiting = ln.has_out && (done & bit) != 0;
            if (ln.need && !waiting && taken < kRoundBytes) {
                // Past the end nothing arrives; in a valid stream only
                // finished lanes ask there.
                if (in_at < src_size) {
                    ln.latch = src[in_at++];
                    ln.has_latch = true;
                    ++taken;
                }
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
        // Nothing read and nothing delivered for a few rounds: no lane can go
        // on.
        idle = (taken > 0 || moved) ? 0 : idle + 1;
        if (idle > 3) {
            return finish(Status::Error(StatusCode::ParseError,
                                        "the BCPack stream ends early or is corrupt"));
        }
    }
    return finish(Status::Ok());
}

// The endpoints and indices of BC1, BC3, BC4 and BC5: small unsigned values,
// summed per element modulo the element's width.
struct Plain {
    uint8_t ep[8] = {};
    uint8_t ix[32] = {};
};

// Endpoint 0 R G B, then the endpoints 1-3, left-aligned and biased.
struct Bc6Ep {
    uint16_t e[4][3] = {};
};

struct Bc6Ix {
    uint8_t mode = 0;
    int16_t ix[16] = {};
};

struct Bc7Ep {
    uint16_t ctrl = 0;
    uint16_t rows[3][8] = {};
};

struct Bc7Ix {
    uint8_t bits[2] = {};
    int16_t ix[2][16] = {};
};

// The lanes of a format: their symbol widths, how many symbols they hold
// per block and the size of a block.
struct FormatInfo {
    uint8_t widths[16] = {};
    uint32_t width_count = 0;
    uint32_t per = 1;
    uint32_t block_bytes = 16;
};

const FormatInfo& GetFormatInfo(BcPackFormat format) {
    static const FormatInfo kFormats[] = {
        {{7, 7, 4, 5, 4, 4, 5, 4, 7, 7, 7, 7}, 12, 1, 8},    // BC1
        {{3, 3, 7, 5, 5, 5, 5, 4, 5, 4, 7, 7}, 12, 2, 16},   // BC3
        {{7, 7, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5}, 12, 1, 8},    // BC4
        {{3, 3, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5}, 12, 2, 16},   // BC5
        {{3, 3, 7, 7, 7, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7, 4}, 16, 2, 16},  // BC6
        {{3, 3, 7, 7, 7, 7, 7, 6, 6, 4, 5, 7, 7, 7, 7, 4}, 16, 2, 16},  // BC7
    };
    const size_t index = static_cast<size_t>(format);
    return kFormats[index < (sizeof(kFormats) / sizeof(kFormats[0])) ? index : 0];
}

// The little-endian helpers.
uint16_t ReadU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

uint64_t LoadU64Le(const void* p) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(b[i]) << (8 * i);
    }
    return v;
}

void StoreU64Le(void* p, uint64_t v) {
    uint8_t* b = static_cast<uint8_t*>(p);
    for (int i = 0; i < 8; ++i) {
        b[i] = static_cast<uint8_t>(v >> (8 * i));
    }
}

void StoreU32Le(void* p, uint32_t v) {
    uint8_t* b = static_cast<uint8_t*>(p);
    for (int i = 0; i < 4; ++i) {
        b[i] = static_cast<uint8_t>(v >> (8 * i));
    }
}

// A nibble's bits on the even bits of a byte.
constexpr std::array<uint8_t, 16> MakeSpread() {
    std::array<uint8_t, 16> t{};
    for (int v = 0; v < 16; ++v) {
        for (int k = 0; k < 4; ++k) {
            t[v] |= static_cast<uint8_t>(((v >> k) & 1) << (2 * k));
        }
    }
    return t;
}

inline constexpr std::array<uint8_t, 16> kSpread = MakeSpread();

// Two 4-bit symbols, the first on the even bits.
uint8_t Interleave(uint8_t a, uint8_t b) {
    return static_cast<uint8_t>(kSpread[a & 15u] | (kSpread[b & 15u] << 1));
}

// A quad's symbol (2 bits for each of the quad's pixels 0, 1, 4 and 5) as
// the four bytes they are.
constexpr std::array<uint32_t, 256> MakeQuadPixels() {
    std::array<uint32_t, 256> t{};
    for (int v = 0; v < 256; ++v) {
        for (int k = 0; k < 4; ++k) {
            t[v] |= static_cast<uint32_t>(((v >> (2 * k)) & 3) << (8 * k));
        }
    }
    return t;
}

inline constexpr std::array<uint32_t, 256> kQuadPixels = MakeQuadPixels();

// A zigzag-coded residual (0, -1, 1, -2, ...) as a signed value.
constexpr int16_t Unzigzag(uint8_t u) {
    return static_cast<int16_t>(u >> 1) ^ -static_cast<int16_t>(u & 1u);
}

// The even and the odd bits of every byte, as two zigzag-coded residuals.
constexpr std::array<std::array<int16_t, 2>, 256> MakeNibbles() {
    std::array<std::array<int16_t, 2>, 256> t{};
    for (int b = 0; b < 256; ++b) {
        uint8_t even = 0;
        uint8_t odd = 0;
        for (int k = 0; k < 4; ++k) {
            even |= static_cast<uint8_t>(((b >> (2 * k)) & 1) << k);
            odd |= static_cast<uint8_t>(((b >> (2 * k + 1)) & 1) << k);
        }
        t[b] = {Unzigzag(even), Unzigzag(odd)};
    }
    return t;
}

inline constexpr std::array<std::array<int16_t, 2>, 256> kNibbles = MakeNibbles();

// The two nibbles of a byte, the odd one first when `odd_first` is set.
void Nibbles(uint8_t b, bool odd_first, int16_t out[2]) {
    const int16_t even = kNibbles[b][0];
    const int16_t odd = kNibbles[b][1];
    out[0] = odd_first ? odd : even;
    out[1] = odd_first ? even : odd;
}

// Zigzag residual (0, -1, 1, -2, ...) modulo 2^bits.
uint8_t Zz(uint8_t v, uint32_t bits) {
    const uint8_t mask = static_cast<uint8_t>((1u << bits) - 1u);
    return static_cast<uint8_t>(((v >> 1) ^ ((v & 1u) != 0u ? mask : 0u)) & mask);
}

// The element widths of the plain formats' endpoints and indices, as the
// masks of their bits: the eight endpoints' in a word, the 32 indices' in
// four (a byte each).
struct Widths {
    uint64_t ep = 0;
    uint64_t ix[4] = {0, 0, 0, 0};
    bool paired = false;
};

constexpr Widths MakeWidths(const uint8_t (&ep)[8], size_t ix3, size_t ix2, bool paired) {
    Widths w{};
    uint64_t mask = 0;
    for (size_t k = 0; k < 8; ++k) {
        mask |= static_cast<uint64_t>(static_cast<uint8_t>((1u << ep[k]) - 1u)) << (8 * k);
    }
    w.ep = mask;
    for (size_t k = 0; k < ix3 + ix2; ++k) {
        w.ix[k / 8] |= (k < ix3 ? 7ull : 3ull) << (8 * (k % 8));
    }
    w.paired = paired;
    return w;
}

inline constexpr uint8_t kBc1Ep[8] = {5, 6, 5, 5, 6, 5, 0, 0};
inline constexpr uint8_t kBc3Ep[8] = {5, 6, 5, 5, 6, 5, 8, 8};
inline constexpr uint8_t kBc4Ep[8] = {8, 8, 0, 0, 0, 0, 0, 0};
inline constexpr uint8_t kBc5Ep[8] = {8, 8, 8, 8, 0, 0, 0, 0};

inline constexpr Widths kBc1Widths = MakeWidths(kBc1Ep, 0, 16, false);
inline constexpr Widths kBc3Widths = MakeWidths(kBc3Ep, 16, 16, true);
inline constexpr Widths kBc4Widths = MakeWidths(kBc4Ep, 16, 0, false);
inline constexpr Widths kBc5Widths = MakeWidths(kBc5Ep, 32, 0, true);

// The record's endpoint and index references.
void References(const uint8_t* s, bool paired, size_t* out_ep, size_t* out_ix) {
    uint8_t d = 0;
    uint8_t ix = 0;
    if (paired) {
        d = Interleave(s[0], s[1]);
        ix = Interleave(s[2], s[3]);
    } else {
        d = s[0];
        ix = s[1];
    }
    const uint8_t delta = static_cast<uint8_t>((d >> 1) ^ ((d & 1u) != 0u ? 0xFFu : 0u));
    *out_ep = static_cast<size_t>(static_cast<uint8_t>(ix + delta));
    *out_ix = ix;
}

// Block `i`'s reference `r`: 0 none, else `r` blocks back, before the first
// block into the dictionary.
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

// The tables of the format: the rank tables, the BC7 control words and the
// dictionaries that stand in for the blocks -1 to -255.
struct Tables {
    std::vector<Plain> bc1;
    std::vector<Plain> bc3;
    std::vector<Plain> bc4;
    std::vector<Plain> bc5;
    std::vector<std::pair<Bc6Ep, Bc6Ix>> bc6;
    std::vector<std::pair<Bc7Ep, Bc7Ix>> bc7;
};

const Tables& GetTables() {
    static const Tables tables = [] {
        Tables t;
        auto plain = [](const uint8_t* data, size_t entry, uint32_t ep, uint32_t ix) {
            std::vector<Plain> v;
            v.reserve(kDictionary);
            for (size_t i = 0; i < kDictionary; ++i) {
                Plain p;
                const uint8_t* e = data + i * entry;
                std::memcpy(p.ep, e, ep);
                std::memcpy(p.ix, e + ep, ix);
                v.push_back(p);
            }
            return v;
        };
        t.bc1 = plain(kBcPackDictBc1, kBcPackDictBc1Ep + kBcPackDictBc1Ix, kBcPackDictBc1Ep,
                      kBcPackDictBc1Ix);
        t.bc3 = plain(kBcPackDictBc3, kBcPackDictBc3Ep + kBcPackDictBc3Ix, kBcPackDictBc3Ep,
                      kBcPackDictBc3Ix);
        t.bc4 = plain(kBcPackDictBc4, kBcPackDictBc4Ep + kBcPackDictBc4Ix, kBcPackDictBc4Ep,
                      kBcPackDictBc4Ix);
        t.bc5 = plain(kBcPackDictBc5, kBcPackDictBc5Ep + kBcPackDictBc5Ix, kBcPackDictBc5Ep,
                      kBcPackDictBc5Ix);

        t.bc6.resize(kDictionary);
        for (size_t i = 0; i < kDictionary; ++i) {
            const uint8_t* p = kBcPackDictBc6 + i * kBcPackDictBc6Bytes;
            Bc6Ep ep;
            for (size_t k = 0; k < 12; ++k) {
                ep.e[k / 3][k % 3] = ReadU16Le(p + 1 + k * 2);
            }
            Bc6Ix ix;
            ix.mode = p[25];
            for (size_t k = 0; k < 16; ++k) {
                ix.ix[k] = static_cast<int16_t>(ReadU16Le(p + 26 + k * 2));
            }
            t.bc6[i] = std::make_pair(ep, ix);
        }

        t.bc7.resize(kDictionary);
        for (size_t i = 0; i < kDictionary; ++i) {
            const uint8_t* p = kBcPackDictBc7 + i * kBcPackDictBc7Bytes;
            Bc7Ep ep;
            ep.ctrl = ReadU16Le(p);
            for (size_t k = 0; k < 24; ++k) {
                ep.rows[k / 8][k % 8] = ReadU16Le(p + 2 + k * 2);
            }
            Bc7Ix ix;
            ix.bits[0] = p[50];
            ix.bits[1] = p[51];
            for (size_t k = 0; k < 32; ++k) {
                ix.ix[k / 16][k % 16] = static_cast<int16_t>(ReadU16Le(p + 52 + k * 2));
            }
            t.bc7[i] = std::make_pair(ep, ix);
        }
        return t;
    }();
    return tables;
}

// 2-bit index residuals: one symbol per 2x2 quad, four of them for the 16
// pixels of a block (`ix` takes all 16, a byte each).
void Quads(const uint8_t (&rank)[256], const uint8_t* s, uint8_t* ix) {
    uint32_t words[4] = {0, 0, 0, 0};
    for (size_t q = 0; q < 4; ++q) {
        const uint32_t pixels = kQuadPixels[rank[s[q]]];
        const size_t row = (q >> 1) * 2;
        const uint32_t shift = static_cast<uint32_t>(16 * (q & 1));
        words[row] |= (pixels & 0xFFFFu) << shift;
        words[row + 1] |= (pixels >> 16) << shift;
    }
    for (size_t row = 0; row < 4; ++row) {
        StoreU32Le(ix + row * 4, words[row]);
    }
}

// 3-bit index residuals: one symbol per two pixels in raster order (`ix`
// takes both, a byte each).
void Pairs(const uint8_t (&rank)[64], const uint8_t* s, uint8_t* ix, size_t symbols) {
    for (size_t chunk = 0; chunk < symbols / 4; ++chunk) {
        uint64_t word = 0;
        for (size_t k = 0; k < 4; ++k) {
            const uint64_t v = rank[s[chunk * 4 + k] & 63u];
            word |= ((v & 7u) | ((v & 0x70u) << 4)) << (16 * k);
        }
        StoreU64Le(ix + chunk * 8, word);
    }
}

// The residuals of a plain record.
Plain Bc1Residual(const uint8_t* s) {
    Plain v;
    static constexpr uint8_t kBits[6] = {5, 6, 5, 5, 6, 5};
    for (size_t k = 0; k < 6; ++k) {
        v.ep[k] = Zz(s[2 + k], kBits[k]);
    }
    Quads(kBcPackRank1, s + 8, v.ix);
    return v;
}

Plain Bc3Residual(const uint8_t* s) {
    Plain v;
    // Colour lanes carry each channel's two endpoints together.
    v.ep[0] = Zz(s[14], 5);
    v.ep[1] = Zz(s[16], 6);
    v.ep[2] = Zz(s[18], 5);
    v.ep[3] = Zz(s[15], 5);
    v.ep[4] = Zz(s[17], 6);
    v.ep[5] = Zz(s[19], 5);
    v.ep[6] = Zz(s[4], 8);
    v.ep[7] = Zz(s[5], 8);
    Pairs(kBcPackRank3a, s + 6, v.ix, 8);
    Quads(kBcPackRank3c, s + 20, v.ix + 16);
    return v;
}

Plain Bc4Residual(const uint8_t* s) {
    Plain v;
    v.ep[0] = Zz(s[2], 8);
    v.ep[1] = Zz(s[3], 8);
    Pairs(kBcPackRank4, s + 4, v.ix, 8);
    return v;
}

Plain Bc5Residual(const uint8_t* s) {
    Plain v;
    for (size_t k = 0; k < 4; ++k) {
        v.ep[k] = Zz(s[4 + k], 8);
    }
    Pairs(kBcPackRank5, s + 8, v.ix, 16);
    return v;
}

// Eight indices (a byte each, the low two bits count) as BC1 codes, which
// are 0, 2, 3, 1 for 0, 1, 2, 3: the high bit of a code is the index's bits
// xored, the low one the index's high bit.
uint64_t Bc1Codes(uint64_t ix) {
    constexpr uint64_t kLow = 0x0101010101010101ull;
    const uint64_t b0 = ix & kLow;
    const uint64_t b1 = (ix >> 1) & kLow;
    return ((b0 ^ b1) << 1) | b1;
}

// Eight indices (a byte each, the low three bits count) as BC4 codes,
// which are 0, 2, 3, 4, 5, 6, 7, 1: the index plus one, but for the two
// ends of the line (whose bits are all alike), which are 0 and 1.
uint64_t Bc4Codes(uint64_t ix) {
    constexpr uint64_t kLow = 0x0101010101010101ull;
    constexpr uint64_t kThree = 3ull * kLow;
    constexpr uint64_t kSeven = 7ull * kLow;
    const uint64_t x = ix & kSeven;
    const uint64_t d = (x ^ (x >> 1)) & kThree;
    const uint64_t ends = ~(d | (d >> 1)) & kLow;
    return ((x + kLow) & kSeven) ^ ends;
}

// Eight bytes of two bits each (the rest must be zero) as 16 bits, the
// first byte lowest.
uint64_t Pack2(uint64_t x) {
    x = (x | (x >> 6)) & 0x000f000f000f000full;
    x = (x | (x >> 12)) & 0x000000ff000000ffull;
    return (x | (x >> 24)) & 0xFFFFull;
}

// Eight bytes of three bits each (the rest must be zero) as 24 bits, the
// first byte lowest.
uint64_t Pack3(uint64_t x) {
    x = (x | (x >> 5)) & 0x003f003f003f003full;
    x = (x | (x >> 10)) & 0x00000fff00000fffull;
    return (x | (x >> 20)) & 0x00ffffffull;
}

// The colour half of a BC1 or BC3 block.
void Bc1Color(const uint8_t* ep, const uint8_t* ix, uint8_t* out) {
    const uint16_t c0 = static_cast<uint16_t>(static_cast<uint16_t>(ep[0]) << 11 |
                                               static_cast<uint16_t>(ep[1]) << 5 | ep[2]);
    const uint16_t c1 = static_cast<uint16_t>(static_cast<uint16_t>(ep[3]) << 11 |
                                               static_cast<uint16_t>(ep[4]) << 5 | ep[5]);
    const uint64_t mask = 0x0303030303030303ull;
    const uint64_t bits = Pack2(Bc1Codes(LoadU64Le(ix) & mask)) |
                          (Pack2(Bc1Codes(LoadU64Le(ix + 8) & mask)) << 16);
    out[0] = static_cast<uint8_t>(c0 & 0xFFu);
    out[1] = static_cast<uint8_t>(c0 >> 8);
    out[2] = static_cast<uint8_t>(c1 & 0xFFu);
    out[3] = static_cast<uint8_t>(c1 >> 8);
    StoreU32Le(out + 4, static_cast<uint32_t>(bits));
}

// The alpha half of a BC3, BC4 or BC5 block: the endpoints are kept 128
// below their stored value.
void Bc4Alpha(uint8_t e0, uint8_t e1, const uint8_t* ix, uint8_t* out) {
    const uint64_t bits = Pack3(Bc4Codes(LoadU64Le(ix))) |
                          (Pack3(Bc4Codes(LoadU64Le(ix + 8))) << 24);
    const uint64_t v = static_cast<uint64_t>(e0 ^ 0x80u) |
                       (static_cast<uint64_t>(e1 ^ 0x80u) << 8) | (bits << 16);
    StoreU64Le(out, v);
}

// The plain formats: the records are put back into their blocks, with the
// dictionary and the last 256 blocks as the references.
void DecodePlain(const uint8_t* records, size_t blocks, size_t stride, uint8_t* out,
                 size_t block_bytes, const std::vector<Plain>& dictionary, const Widths& widths,
                 Plain (*residual)(const uint8_t*), void (*pack)(const Plain&, uint8_t*)) {
    std::vector<Plain> history(kHistory);
    const Plain zero;
    constexpr uint64_t kHigh = 0x8080808080808080ull;
    for (size_t i = 0; i < blocks; ++i) {
        const uint8_t* s = records + i * stride;
        uint8_t* block = out + i * block_bytes;
        size_t ep_ref = 0;
        size_t ix_ref = 0;
        References(s, widths.paired, &ep_ref, &ix_ref);
        const Plain& ep_reference = Pick(i, ep_ref, history, dictionary, zero);
        const Plain& ix_reference = Pick(i, ix_ref, history, dictionary, zero);
        Plain v = residual(s);
        // Each element is summed with its reference modulo its width, eight
        // bytes at a time (no carry leaves a byte: the top bits are added
        // apart).
        const uint64_t a = LoadU64Le(v.ep);
        const uint64_t b = LoadU64Le(ep_reference.ep);
        StoreU64Le(v.ep, ((((a & ~kHigh) + (b & ~kHigh)) ^ ((a ^ b) & kHigh)) & widths.ep));
        // (Indices are at most seven bits wide: the masked sums stay in
        // their bytes.)
        for (size_t k = 0; k < 4; ++k) {
            const uint64_t m = widths.ix[k];
            const uint64_t row = LoadU64Le(v.ix + k * 8) & m;
            const uint64_t ref = LoadU64Le(ix_reference.ix + k * 8) & m;
            StoreU64Le(v.ix + k * 8, (row + ref) & m);
        }
        history[i % kHistory] = v;
        pack(v, block);
    }
}

void Bc1Pack(const Plain& v, uint8_t* out) {
    Bc1Color(v.ep, v.ix, out);
}

void Bc3Pack(const Plain& v, uint8_t* out) {
    Bc4Alpha(v.ep[6], v.ep[7], v.ix, out);
    Bc1Color(v.ep, v.ix + 16, out + 8);
}

void Bc4Pack(const Plain& v, uint8_t* out) {
    Bc4Alpha(v.ep[0], v.ep[1], v.ix, out);
}

void Bc5Pack(const Plain& v, uint8_t* out) {
    Bc4Alpha(v.ep[0], v.ep[1], v.ix, out);
    Bc4Alpha(v.ep[2], v.ep[3], v.ix + 16, out + 8);
}

// A little-endian bit writer for one 128-bit block.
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
        StoreU64Le(out, lo_);
        StoreU64Le(out + 8, hi_);
    }

private:
    uint64_t lo_ = 0;
    uint64_t hi_ = 0;
    uint32_t at_ = 0;
};

// ---------------------------------------------------------------------------
// BC7
// ---------------------------------------------------------------------------

// Whether the mode has the p-bit.
bool PBits(uint32_t mode) {
    return mode == 0 || mode == 1 || mode == 3 || mode == 6 || mode == 7;
}

// The channel a block's alpha trades places with (0: none).  Only modes 4
// and 5 have the field; in the others the control bits 4:3 mean nothing to
// it.
size_t Bc7Rotation(uint16_t ctrl) {
    const uint32_t mode = ctrl & 7u;
    if (mode == 4u || mode == 5u) {
        return static_cast<size_t>((ctrl >> 3) & 3u);
    }
    return 0;
}

// Channel precisions: the p-bit is red's lowest bit; the rotation swaps
// alpha with the rotated channel.
std::array<uint8_t, 4> Bc7Precision(uint16_t ctrl) {
    const uint32_t mode = ctrl & 7u;
    const size_t rot = Bc7Rotation(ctrl);
    std::array<uint8_t, 4> p = {kBcPackBc7Bits[mode][0], kBcPackBc7Bits[mode][1],
                                kBcPackBc7Bits[mode][2], kBcPackBc7Bits[mode][3]};
    if (rot != 0) {
        std::swap(p[3], p[rot - 1]);
    } else if (PBits(mode)) {
        p[0] += 1;
    }
    return p;
}

// One index set of a block: the residuals of the record's bytes at
// `offsets` (each and the next) plus the reference's indices, at `bits` bits
// (1 to 16) and the reference's `ref_bits`.
std::array<int16_t, 16> Bc7Indices(const uint8_t* s, const size_t (&offsets)[4], uint8_t bits,
                                   const int16_t* reference, uint8_t ref_bits) {
    std::array<int16_t, 16> residual{};
    for (size_t k = 0; k < 4; ++k) {
        for (size_t b = 0; b < 2; ++b) {
            const size_t at = 4 * k + 2 * b;
            if (k < 3) {
                residual[at] = kNibbles[s[offsets[k] + b]][1];
                residual[at + 1] = kNibbles[s[offsets[k] + b]][0];
            } else {
                residual[at] = kNibbles[s[offsets[k] + b]][0];
                residual[at + 1] = kNibbles[s[offsets[k] + b]][1];
            }
        }
    }
    const uint32_t down = 16u - bits;
    // A reference of no bits, or of more than 16, adds nothing.
    uint32_t up = 0;
    uint16_t keep = 0;
    if (ref_bits >= 1 && ref_bits <= 16) {
        up = 16u - ref_bits;
        keep = 0xFFFFu;
    }
    std::array<int16_t, 16> out{};
    for (size_t p = 0; p < 16; ++p) {
        const uint16_t sum = static_cast<uint16_t>(static_cast<uint16_t>(residual[p]) << down) +
                             static_cast<uint16_t>(static_cast<uint16_t>(reference[p]) << up & keep);
        out[p] = static_cast<int16_t>(static_cast<int16_t>(sum) >> down);
    }
    return out;
}

// The packing of a BC7 block.
void Bc7Pack(const Bc7Ep& ep, const Bc7Ix& ix, const std::array<uint8_t, 4>& precision,
             uint8_t* out) {
    const uint16_t ctrl = ep.ctrl;
    const uint32_t mode = ctrl & 7u;
    const size_t subsets = static_cast<size_t>((ctrl & 0xFFu) >> 6);
    const size_t part = static_cast<size_t>((ctrl >> 8) & 63u);
    const size_t rot = Bc7Rotation(ctrl);
    BitWriter w;
    w.Put(1ull << mode, mode + 1);
    switch (mode) {
        case 0:
            w.Put(part, 4);
            break;
        case 1:
        case 2:
        case 3:
        case 7:
            w.Put(part, 6);
            break;
        case 4:
            w.Put(rot, 2);
            w.Put(static_cast<uint64_t>((ctrl >> 5) & 1u), 1);
            break;
        case 5:
            w.Put(rot, 2);
            break;
        default:
            break;
    }
    const size_t ends = 2 * subsets;
    auto field = [&](size_t row, size_t col, uint8_t p) -> uint64_t {
        if (p == 0) {
            return 0;
        }
        return static_cast<uint64_t>(ep.rows[row][col] >> (16 - p));
    };
    std::array<size_t, 4> order = {0, 1, 2, 3};
    if (rot != 0) {
        std::swap(order[3], order[rot - 1]);
    }
    for (size_t ch : order) {
        const uint8_t p = precision[ch];
        if (p == 0) {
            continue;
        }
        const uint32_t drop = (ch == 0 && PBits(mode)) ? 1u : 0u;
        // The channel's endpoints side by side (at most six of eight bits).
        const uint32_t n = static_cast<uint32_t>(p) - drop;
        uint64_t fields = 0;
        for (size_t e = 0; e < ends; ++e) {
            fields |= ((field(e / 2, 2 * ch + e % 2, p) >> drop) & ((1ull << n) - 1ull))
                      << (static_cast<uint32_t>(e) * n);
        }
        w.Put(fields, n * static_cast<uint32_t>(ends));
    }
    // The p-bits: one per subset in mode 1, one per endpoint in the others
    // that have them.
    uint64_t shared = 0;
    uint32_t shared_bits = 0;
    if (mode == 1) {
        for (size_t row = 0; row < subsets; ++row) {
            shared |= (field(row, 0, precision[0]) & 1ull) << row;
        }
        shared_bits = static_cast<uint32_t>(subsets);
    } else if (PBits(mode)) {
        for (size_t e = 0; e < ends; ++e) {
            shared |= (field(e / 2, e % 2, precision[0]) & 1ull) << e;
        }
        shared_bits = static_cast<uint32_t>(ends);
    }
    w.Put(shared, shared_bits);
    // The anchors' indices have a bit less.
    uint16_t anchors = 1;
    if (subsets == 2) {
        anchors = static_cast<uint16_t>(anchors | (1u << kBcPackAnchor2[part]));
    } else if (subsets == 3) {
        anchors = static_cast<uint16_t>(anchors | (1u << kBcPackAnchor3a[part]) |
                                        (1u << kBcPackAnchor3b[part]));
    }
    auto indices = [&](size_t set) {
        const uint32_t bits = ix.bits[set];
        if (bits == 0) {
            return;
        }
        // All sixteen at the full width, then each anchor's top bit taken
        // out, the highest first so that the others stay where they are.
        const uint64_t mask = (1ull << bits) - 1ull;
        uint64_t packed = 0;
        for (size_t p = 0; p < 16; ++p) {
            packed |= (static_cast<uint64_t>(static_cast<uint16_t>(ix.ix[set][p])) & mask)
                      << (bits * static_cast<uint32_t>(p));
        }
        uint16_t left = anchors;
        uint32_t at = 16u * bits;
        while (left != 0) {
            size_t p = 0;
            for (size_t k = 0; k < 16; ++k) {
                if ((left >> (15 - k)) & 1u) {
                    p = 15 - k;
                    break;
                }
            }
            left = static_cast<uint16_t>(left ^ (1u << p));
            const uint32_t top = static_cast<uint32_t>(bits) * static_cast<uint32_t>(p) + bits - 1u;
            packed = (packed & ((1ull << top) - 1ull)) | ((packed >> top >> 1) << top);
            --at;
        }
        w.Put(packed, at);
    };
    switch (mode) {
        case 4:
            indices(1);
            indices(0);
            break;
        case 5:
            indices(0);
            indices(1);
            break;
        default:
            indices(0);
            break;
    }
    w.Store(out);
}

// The BC7 blocks of the records.
Status DecodeBc7(const uint8_t* records, size_t blocks, size_t stride, uint8_t* out) {
    const Tables& t = GetTables();
    std::vector<std::pair<Bc7Ep, Bc7Ix>> history(kHistory);
    const std::pair<Bc7Ep, Bc7Ix> zero = {Bc7Ep{}, Bc7Ix{}};
    for (size_t i = 0; i < blocks; ++i) {
        const uint8_t* s = records + i * stride;
        uint8_t* block = out + i * 16;
        size_t ep_ref = 0;
        size_t ix_ref = 0;
        References(s, true, &ep_ref, &ix_ref);
        const uint16_t ctrl = kBcPackCtrl7[(static_cast<size_t>(s[31] & 15u) << 5) |
                                           static_cast<size_t>(s[30] & 31u)];
        if (ctrl == 0) {
            return Status::Error(StatusCode::ParseError, "an unused BC7 control code");
        }
        const uint32_t mode = ctrl & 7u;
        const size_t subsets = static_cast<size_t>((ctrl & 0xFFu) >> 6);
        const std::array<uint8_t, 4> precision = Bc7Precision(ctrl);
        const bool three = subsets == 3;
        auto or0 = [three](uint8_t v) -> uint8_t { return three ? 0u : v; };
        auto if3 = [three](uint8_t v) -> uint8_t { return three ? v : 0u; };
        const uint8_t stored[3][8] = {
            {s[4], s[5], s[6], s[7], s[8], s[9], or0(s[10]), or0(s[11])},
            {s[12], s[13], s[14], s[15], s[16], s[17], or0(s[18]), or0(s[19])},
            {s[20], s[21], if3(s[10]), if3(s[11]), if3(s[18]), if3(s[19]), 0, 0},
        };
        const auto& reference = Pick(i, ep_ref, history, t.bc7, zero).first;
        Bc7Ep ep;
        ep.ctrl = ctrl;
        // The rows the reference lacks build on its first row.
        const size_t common =
            std::min(subsets, static_cast<size_t>((reference.ctrl & 0xFFu) >> 6));
        // A column's residual sits in the top bits of its channel's
        // precision: a multiplication moves it there and keeps the lanes of
        // one row alike (a column of a channel with no bits, 0, stays 0).
        std::array<uint16_t, 8> scale{};
        for (size_t c = 0; c < 8; ++c) {
            const uint8_t p = precision[c / 2];
            scale[c] = (p == 0) ? 0u : static_cast<uint16_t>(1u << (16 - p));
        }
        std::array<uint16_t, 8> keep{};
        for (size_t c = 0; c < 8; ++c) {
            keep[c] = static_cast<uint16_t>(0u - scale[c]);
        }
        for (size_t row = 0; row < subsets; ++row) {
            const uint16_t* base = reference.rows[row < common ? row : 0];
            for (size_t c = 0; c < 8; ++c) {
                const uint8_t v = stored[row][c];
                const uint16_t residual = static_cast<uint16_t>(v >> 1) ^
                                          static_cast<uint16_t>((v & 1u) != 0u ? 0xFFFFu : 0u);
                const uint16_t scaled = static_cast<uint16_t>(
                    static_cast<uint32_t>(residual) * static_cast<uint32_t>(scale[c]));
                ep.rows[row][c] = static_cast<uint16_t>((base[c] & keep[c]) + scaled);
            }
        }
        const auto& ix_reference = Pick(i, ix_ref, history, t.bc7, zero).second;
        Bc7Ix ix;
        ix.bits[0] = kBcPackBc7Index[mode][0];
        ix.bits[1] = kBcPackBc7Index[mode][1];
        const size_t offsets[2][4] = {{22, 24, 26, 28}, {12, 14, 16, 20}};
        for (size_t set = 0; set < 2; ++set) {
            if (ix.bits[set] != 0) {
                const std::array<int16_t, 16> indices =
                    Bc7Indices(s, offsets[set], ix.bits[set], ix_reference.ix[set],
                               ix_reference.bits[set]);
                for (size_t p = 0; p < 16; ++p) {
                    ix.ix[set][p] = indices[p];
                }
            }
        }
        history[i % kHistory] = std::make_pair(ep, ix);
        Bc7Pack(ep, ix, precision, block);
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// BC6H
// ---------------------------------------------------------------------------

// The bits of an index, per mode.
uint8_t Bc6IndexBits(uint8_t mode) {
    if (mode >= 1 && mode <= 10) {
        return 3;
    }
    if (mode >= 11 && mode <= 14) {
        return 4;
    }
    return 0;
}

// Index residual plus reference, both left-aligned to 16 bits at their own
// widths, back to `bits` bits (signed).
int16_t AddIndex(int16_t cur, uint8_t bits, int16_t refv, uint8_t ref_bits) {
    auto up = [](int16_t v, uint8_t b) -> uint16_t {
        if (b == 0 || b > 16) {
            return 0;
        }
        return static_cast<uint16_t>(static_cast<uint16_t>(v) << (16 - b));
    };
    const uint16_t sum = static_cast<uint16_t>(up(cur, bits) + up(refv, ref_bits));
    if (bits == 0) {
        return 0;
    }
    return static_cast<int16_t>(static_cast<int16_t>(sum) >> (16 - bits));
}

// The BC6H blocks of the records.
Status DecodeBc6(const uint8_t* records, size_t blocks, size_t stride, uint8_t* out) {
    const Tables& t = GetTables();
    std::vector<std::pair<Bc6Ep, Bc6Ix>> history(kHistory);
    const std::pair<Bc6Ep, Bc6Ix> zero = {Bc6Ep{}, Bc6Ix{11, {}}};
    auto z = [](uint16_t v) -> uint16_t {
        return static_cast<uint16_t>((v >> 1) ^ ((v & 1u) != 0u ? 0xFFFFu : 0u));
    };
    auto wide = [](uint8_t a, uint8_t b) -> uint16_t {
        uint16_t acc = 0;
        for (int k = 0; k < 8; ++k) {
            acc |= static_cast<uint16_t>(static_cast<uint16_t>((a >> k) & 1u) << (2 * k));
            acc |= static_cast<uint16_t>(static_cast<uint16_t>((b >> k) & 1u) << (2 * k + 1));
        }
        return acc;
    };
    for (size_t i = 0; i < blocks; ++i) {
        const uint8_t* s = records + i * stride;
        uint8_t* block = out + i * 16;
        size_t ep_ref = 0;
        size_t ix_ref = 0;
        References(s, true, &ep_ref, &ix_ref);
        const uint8_t mode = static_cast<uint8_t>(s[30] + 1u);
        if (mode < 1 || mode > 14) {
            return Status::Error(StatusCode::ParseError, "a BC6H mode is out of range");
        }
        const bool two = mode < 11;
        uint32_t shift[4] = {0, 0, 0, 0};
        for (size_t k = 0; k < 4; ++k) {
            shift[k] = 16u - kBcPackBc6Bits[mode][k];
        }
        uint16_t e0[3];
        uint16_t e1[3];
        e0[0] = z(wide(s[4], s[5]));
        e0[1] = z(wide(s[6], s[7]));
        e0[2] = z(wide(s[8], s[9]));
        e1[0] = z(wide(s[10], s[11]));
        e1[1] = z(wide(s[12], s[13]));
        e1[2] = z(wide(s[14], s[15]));
        uint16_t e2[3];
        uint16_t e3[3];
        if (two) {
            e2[0] = z(s[16]);
            e2[1] = z(s[18]);
            e2[2] = z(s[20]);
            e3[0] = z(s[17]);
            e3[1] = z(s[19]);
            e3[2] = z(s[21]);
        } else {
            std::memcpy(e2, e0, sizeof(e0));
            std::memcpy(e3, e1, sizeof(e1));
        }
        const auto& reference = Pick(i, ep_ref, history, t.bc6, zero).first;
        Bc6Ep ep;
        auto mask = [](uint32_t sh) -> uint16_t {
            return static_cast<uint16_t>(0xFFFFu << sh);
        };
        // Endpoint 0 at the base precision, the others per channel; the
        // reference is cut by the mask after the sum.
        for (size_t c = 0; c < 3; ++c) {
            const uint16_t sum =
                static_cast<uint16_t>(reference.e[0][c] + static_cast<uint16_t>(e0[c] << shift[0]));
            ep.e[0][c] = static_cast<uint16_t>(sum & mask(shift[0]));
        }
        const uint16_t* residuals[3] = {e1, e2, e3};
        const size_t count = two ? 3u : 1u;
        for (size_t k = 0; k < count; ++k) {
            for (size_t c = 0; c < 3; ++c) {
                const uint32_t sh = shift[1 + c];
                const uint16_t sum = static_cast<uint16_t>(
                    reference.e[k + 1][c] + static_cast<uint16_t>(residuals[k][c] << sh));
                ep.e[k + 1][c] = static_cast<uint16_t>(sum & mask(sh));
            }
        }
        if (!two) {
            for (size_t c = 0; c < 3; ++c) {
                ep.e[2][c] = static_cast<uint16_t>((ep.e[0][c] >> shift[0]) << shift[1]);
            }
            std::memcpy(ep.e[3], ep.e[1], sizeof(ep.e[1]));
        }
        const auto& ix_reference = Pick(i, ix_ref, history, t.bc6, zero).second;
        const uint8_t bits = Bc6IndexBits(mode);
        Bc6Ix ix;
        ix.mode = mode;
        for (size_t k = 0; k < 8; ++k) {
            int16_t nib[2];
            Nibbles(s[22 + k], k < 6, nib);
            for (size_t h = 0; h < 2; ++h) {
                const size_t p = 2 * k + h;
                ix.ix[p] = AddIndex(nib[h], bits, ix_reference.ix[p],
                                    Bc6IndexBits(ix_reference.mode));
            }
        }
        history[i % kHistory] = std::make_pair(ep, ix);
        // Fields: the working value has its top bit flipped.
        auto field = [&ep, &shift](size_t k, size_t c) -> uint64_t {
            const uint32_t sh = (k == 0) ? shift[0] : shift[1 + c];
            return static_cast<uint64_t>((ep.e[k][c] ^ 0x8000u) >> sh);
        };
        BitWriter w;
        w.Put(kBcPackBc6Code[mode], kBcPackBc6CodeBits[mode]);
        const uint8_t part = static_cast<uint8_t>(s[31] & 31u);
        const uint16_t run_start = kBcPackBc6RunStart[mode];
        const uint8_t run_count = kBcPackBc6RunCount[mode];
        for (uint8_t k = 0; k < run_count; ++k) {
            const Bc6Run& run = kBcPackBc6Runs[run_start + k];
            if (run.ch == 3) {
                w.Put(part, 5);
            } else {
                w.Put(field(run.ep, run.ch) >> run.first, run.len);
            }
        }
        const size_t anchor = two ? kBcPackAnchor2[part] : 0u;
        for (size_t p = 0; p < 16; ++p) {
            const bool short_index = (p == 0 || p == anchor);
            const uint16_t v = static_cast<uint16_t>(static_cast<uint16_t>(ix.ix[p]) +
                                                     (1u << (bits - 1)));
            w.Put(v, static_cast<uint32_t>(bits) - (short_index ? 1u : 0u));
        }
        w.Store(block);
    }
    return Status::Ok();
}

}  // namespace

// ---------------------------------------------------------------------------
// The public interface
// ---------------------------------------------------------------------------

bool BcPackCpuSupportsAvx2() {
    return CpuFeatures().avx2;
}

bool BcPackCpuSupportsBmi2() {
    return CpuFeatures().bmi2;
}

bool BcPackAccelerationEnabled() {
    return Avx2RansActive() || Bmi2Bc7Active();
}

BcPackFastPathStats BcPackFastPathStatsSnapshot() {
    BcPackFastPathStats stats;
    stats.rans_vector_rounds = g_rans_vector_rounds.load(std::memory_order_relaxed);
    stats.rans_scalar_rounds = g_rans_scalar_rounds.load(std::memory_order_relaxed);
    stats.bc7_fast_blocks = g_bc7_fast_blocks.load(std::memory_order_relaxed);
    stats.bc7_scalar_blocks = g_bc7_scalar_blocks.load(std::memory_order_relaxed);
    stats.avx2_available = CpuFeatures().avx2;
    stats.bmi2_available = CpuFeatures().bmi2;
    stats.acceleration_enabled = BcPackAccelerationEnabled();
    return stats;
}

void ResetBcPackFastPathStats() {
    g_rans_vector_rounds.store(0, std::memory_order_relaxed);
    g_rans_scalar_rounds.store(0, std::memory_order_relaxed);
    g_bc7_fast_blocks.store(0, std::memory_order_relaxed);
    g_bc7_scalar_blocks.store(0, std::memory_order_relaxed);
}

void SetBcPackFastPathOverride(int mode) {
    const int clamped = mode < -1 ? -1 : (mode > 1 ? 1 : mode);
    g_fast_override.store(clamped, std::memory_order_relaxed);
}

int BcPackFastPathOverride() {
    return g_fast_override.load(std::memory_order_relaxed);
}

const char* BcPackFastPathName() {
    if (Avx2RansActive() && Bmi2Bc7Active()) {
        return "avx2+bmi2";
    }
    if (Avx2RansActive()) {
        return "avx2";
    }
    return "scalar";
}

Status DecodeBcPackSymbols(
    const uint8_t* data,
    size_t size,
    const BcPackHeader& header,
    BcPackSymbols& out) {
    if (!data || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "the BCPack stream is empty");
    }
    if (header.block_count == 0) {
        return Status::Error(StatusCode::InvalidArgument, "the BCPack stream has no blocks");
    }
    const FormatInfo& info = GetFormatInfo(header.format);
    const size_t stride = static_cast<size_t>(info.width_count) * info.per;
    const size_t target = static_cast<size_t>(header.block_count) * info.per;

    // The entropy layer: the lanes' symbols are the records.
    out.format = header.format;
    out.block_count = header.block_count;
    out.lanes = info.width_count;
    out.per = info.per;
    out.stride = stride;
    out.records.assign(stride * header.block_count, 0);
    out.consumed = 0;

    const Status status = Lanes(GetModels(), info.widths, info.width_count, info.per,
                                header.block_count, data, size, out.records.data());
    if (!status.ok()) {
        return status;
    }
    return Status::Ok();
}

Status DecodeBcPackBlocks(const BcPackSymbols& symbols, std::vector<uint8_t>& out) {
    const FormatInfo& info = GetFormatInfo(symbols.format);
    const size_t blocks = symbols.block_count;
    if (symbols.records.size() != symbols.stride * blocks) {
        return Status::Error(StatusCode::InvalidArgument, "the BCPack records are malformed");
    }
    out.assign(blocks * info.block_bytes, 0);
    const Tables& t = GetTables();
    switch (symbols.format) {
        case BcPackFormat::kBc1:
            DecodePlain(symbols.records.data(), blocks, symbols.stride, out.data(),
                        info.block_bytes, t.bc1, kBc1Widths, Bc1Residual, Bc1Pack);
            break;
        case BcPackFormat::kBc3:
            DecodePlain(symbols.records.data(), blocks, symbols.stride, out.data(),
                        info.block_bytes, t.bc3, kBc3Widths, Bc3Residual, Bc3Pack);
            break;
        case BcPackFormat::kBc4:
            DecodePlain(symbols.records.data(), blocks, symbols.stride, out.data(),
                        info.block_bytes, t.bc4, kBc4Widths, Bc4Residual, Bc4Pack);
            break;
        case BcPackFormat::kBc5:
            DecodePlain(symbols.records.data(), blocks, symbols.stride, out.data(),
                        info.block_bytes, t.bc5, kBc5Widths, Bc5Residual, Bc5Pack);
            break;
        case BcPackFormat::kBc6: {
            const Status status = DecodeBc6(symbols.records.data(), blocks, symbols.stride,
                                            out.data());
            if (!status.ok()) {
                return status;
            }
            break;
        }
        case BcPackFormat::kBc7: {
            Status status = Status::Ok();
            if (Bmi2Bc7Active()) {
                g_bc7_fast_blocks.fetch_add(blocks, std::memory_order_relaxed);
                status = avx2::DecodeBc7Fast(symbols.records.data(), blocks, symbols.stride,
                                             out.data());
            } else {
                g_bc7_scalar_blocks.fetch_add(blocks, std::memory_order_relaxed);
                status = DecodeBc7(symbols.records.data(), blocks, symbols.stride,
                                   out.data());
            }
            if (!status.ok()) {
                return status;
            }
            break;
        }
    }
    return Status::Ok();
}

Status DecodeBcPack(
    const uint8_t* data,
    size_t size,
    const BcPackHeader& header,
    std::vector<uint8_t>& out) {
    BcPackSymbols symbols;
    const Status status = DecodeBcPackSymbols(data, size, header, symbols);
    if (!status.ok()) {
        return status;
    }
    return DecodeBcPackBlocks(symbols, out);
}

}  // namespace blackwall::io
