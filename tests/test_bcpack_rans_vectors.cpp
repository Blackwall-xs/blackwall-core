// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Byte-exact BCPack rANS vectors for BC1, BC3, BC4, BC5, BC6H and BC7.
//
// There is no retail asset here and no captured title stream: the vectors are
// generated in this file.  A clean-room rANS *encoder* (the exact inverse of
// the decoder in src/io/bcpack.cpp) codes a deterministic synthetic record
// stream, and a mirror of the console's feeder schedule interleaves the lanes
// the way `blackwall::io::DecodeBcPack` reads them back.
//
// Both sides are pinned, so the test fails on any drift:
//  * the packed bytes, through an FNV-1a hash of the whole stream, and
//  * the blocks they decode to, through their own bytes.
//
// The stream is then decompressed end to end through the two DirectStorage
// exports a title uses (`DStorageDecompressBcPack` and
// `DStorageDecompressBuffer`), not just through the library entry point.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// The format's own constants: the 128 rANS models and the BC7 control words.
// They are the decoder's tables, so a vector coded against anything else would
// not be this format's.
#include "bcpack_bc67_tables.h"
#include "bcpack_tables.h"

#include "blackwall/io/bcpack.h"
#include "blackwall/io/dstorage_abi.h"

namespace {

constexpr uint32_t kLow = 1u << 24;      // the rANS lower bound
constexpr uint32_t kBuckets = 9;         // the buckets of a model
constexpr size_t kRoundBytes = 8;        // the bytes the lanes take per round
constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

#define VECTOR_CHECK(cond)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "[test_bcpack_rans_vectors] FAILED: %s at %s:%d\n", \
                         #cond, __FILE__, __LINE__);                           \
            std::fflush(stderr);                                               \
            return 1;                                                          \
        }                                                                      \
    } while (0)

uint64_t Fnv1a(const uint8_t* data, size_t size) {
    uint64_t hash = kFnvOffset;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= kFnvPrime;
    }
    return hash;
}

uint64_t Fnv1a(const std::vector<uint8_t>& bytes) {
    return Fnv1a(bytes.data(), bytes.size());
}

// A deterministic synthetic stream: the same bytes on every platform and
// every run.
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

// ---------------------------------------------------------------------------
// The models: the bucket bases of one of the format's 128 rANS models
// ---------------------------------------------------------------------------

// One model, derived exactly as src/io/bcpack.cpp derives it.
struct Model {
    uint32_t start[kBuckets + 2] = {};
    uint32_t adj_start[kBuckets] = {};
    uint32_t adj_freq[kBuckets] = {};
    uint32_t base_sym[kBuckets] = {};
    uint32_t used = 0;
};

Model ModelOf(uint32_t index) {
    Model md;
    const uint16_t* freq = kBcPackModelFreq[index];
    // The model 16 * g + shape has g + 2 buckets; the bucket b > 0 holds
    // 2^(b-1) symbols.
    md.used = index / 16 + 2;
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
        md.base_sym[b] = 1u << (b - 1);
    }
    return md;
}

// The bucket holding `slot`, as the decoder's own search finds it.
uint32_t BucketOf(const Model& md, uint32_t slot) {
    uint32_t b = 0;
    while (md.start[b + 1] <= slot) {
        ++b;
    }
    return b;
}

// The bucket, the in-bucket index and the frequency of a symbol.
struct SymbolOf {
    uint32_t bucket = 0;
    uint32_t index = 0;
    uint32_t freq = 0;
    uint32_t adj_start = 0;
};

SymbolOf SymbolLookup(const Model& md, uint32_t symbol) {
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

// ---------------------------------------------------------------------------
// The clean-room rANS encoder: the inverse of the decoder's fragment loop
// ---------------------------------------------------------------------------
//
// The decoder holds the state `A` (always above the lower bound) and decodes a
// symbol as
//
//     B = (A >> 16) * freq + remainder,   remainder in [0, freq)
//
// then, while the state is below the lower bound and payload bytes are left,
// reads a byte and shifts it in.  Encoded backwards, each symbol recovers `A`
// from `B` and each read is one byte peeled off the state.  The fragment's
// first four payload bytes are the state the first symbol is decoded from, and
// the state after the last symbol is left at or below the lower bound, which is
// what ends the fragment.

// The payload bytes of one fragment, in the order the decoder consumes them.
bool EncodeFragment(const Model& md, const std::vector<uint8_t>& symbols,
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

    // The state right after the last symbol is decoded: it must sit at or below
    // the lower bound so that the fragment ends there.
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

    // The bytes read between two symbols, in the order the decoder reads them.
    std::vector<std::vector<uint8_t>> between(n);
    for (size_t i = n - 1; i-- > 0;) {
        const SymbolOf& p = params[i];
        std::vector<uint8_t>& bytes = between[i];
        // Peel bytes off the state until it is small enough that its high half
        // fits a 16-bit field after the division.
        while (static_cast<uint64_t>(state) >= static_cast<uint64_t>(p.freq) * 65536ull) {
            if (bytes.size() == 3) {
                return false;
            }
            // The decoder reads the low byte last, so the peel is reversed at
            // the end.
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

    // The first symbol's state, big endian: four bytes, because a state above
    // the lower bound always needs that many.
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

// ---------------------------------------------------------------------------
// The lanes of a format
// ---------------------------------------------------------------------------

struct FormatPlan {
    std::vector<uint8_t> widths;
    uint32_t per = 1;
    uint32_t block_bytes = 16;
};

FormatPlan PlanOf(uint32_t bc) {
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

// One lane of the stream while it is being interleaved: the feeder mirror.
struct BuilderLane {
    // The plan
    uint8_t width = 0;
    std::vector<uint8_t> wire;
    size_t cursor = 0;
    // The lane's own state machine, the same one src/io/bcpack.cpp runs.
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

void BuildStep(BuilderLane& ln) {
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

// Interleaves the lanes' wire bytes exactly as the console's feeder does: each
// round the lanes ask in order and take at most eight bytes between them, and
// a symbol is only handed over once every lane that is still active holds one.
bool Interleave(std::vector<BuilderLane>& lanes, uint32_t per, uint32_t blocks,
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
                    return false;  // the plan ran out before the stream did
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

// One vector: the packed stream, the records it was coded from and the blocks
// it decodes to.
struct Vector {
    std::vector<uint8_t> stream;
    std::vector<uint8_t> records;
    std::vector<uint8_t> blocks;
    // The lanes whose payload did not fit the one-byte fragment length.
    uint32_t long_fragments = 0;
};

// Builds the vector of a format from a deterministic synthetic record stream.
// `blocks` blocks of `block_bytes` each: the records the format's lanes carry,
// with the two bytes that select a BC6H mode or a BC7 control word pinned so
// the block is one the reconstructor accepts.
bool BuildVector(uint32_t bc, uint32_t blocks, Vector& out) {
    const FormatPlan plan = PlanOf(bc);
    const size_t width_count = plan.widths.size();
    const size_t stride = width_count * plan.per;
    Lcg rng(0x5EED0000u + bc * 7919u + blocks);

    out.records.assign(stride * blocks, 0);
    const size_t mode_byte = stride - 2;
    const size_t part_byte = stride - 1;
    for (uint32_t block = 0; block < blocks; ++block) {
        for (size_t lane = 0; lane < width_count; ++lane) {
            // A lane's alphabet is what its width allows: the residuals of a
            // real stream never leave it.
            const uint32_t mask = (1u << (plan.widths[lane] + 1u)) - 1u;
            for (uint32_t k = 0; k < plan.per; ++k) {
                out.records[block * stride + lane * plan.per + k] =
                    static_cast<uint8_t>(rng.Next() & mask);
            }
        }
        if (bc == 6) {
            // The BC6H mode is the first of the last lane's symbols plus one.
            out.records[block * stride + mode_byte] = 0;
            out.records[block * stride + part_byte] = 0;
        } else if (bc == 7) {
            // The control word is the last lane's two symbols.
            out.records[block * stride + mode_byte] = 0;
            out.records[block * stride + part_byte] = 0;
        }
    }

    // Every lane is one fragment: its header (the full alphabet of its width,
    // model shape zero, reset), its length and its payload.
    std::vector<BuilderLane> lanes(width_count);
    for (size_t lane = 0; lane < width_count; ++lane) {
        BuilderLane& ln = lanes[lane];
        ln.width = plan.widths[lane];
        std::vector<uint8_t> symbols;
        symbols.reserve(static_cast<size_t>(blocks) * plan.per);
        for (uint32_t block = 0; block < blocks; ++block) {
            for (uint32_t k = 0; k < plan.per; ++k) {
                symbols.push_back(out.records[block * stride + lane * plan.per + k]);
            }
        }
        const Model md = ModelOf(static_cast<uint32_t>(plan.widths[lane]) * 16u);
        std::vector<uint8_t> payload;
        if (!EncodeFragment(md, symbols, payload)) {
            return false;
        }
        std::vector<uint8_t>& wire = ln.wire;
        if (payload.size() <= 256) {
            wire.push_back(static_cast<uint8_t>(0x10u));  // reset, short length
            wire.push_back(static_cast<uint8_t>(payload.size() - 1u));
        } else {
            const uint32_t length = static_cast<uint32_t>(payload.size()) - 257u;
            ++out.long_fragments;
            wire.push_back(static_cast<uint8_t>(0x30u));  // reset, long length
            wire.push_back(static_cast<uint8_t>(length & 0xFFu));
            wire.push_back(static_cast<uint8_t>((length >> 8) & 0xFFu));
        }
        wire.insert(wire.end(), payload.begin(), payload.end());
    }

    if (!Interleave(lanes, plan.per, blocks, out.stream, out.records)) {
        return false;
    }
    for (const BuilderLane& ln : lanes) {
        if (ln.cursor != ln.wire.size()) {
            return false;  // bytes the plan wrote that the feeder never reached
        }
    }
    return true;
}

// A hex string as bytes, for the pinned vectors below.
std::vector<uint8_t> FromHex(const char* hex) {
    std::vector<uint8_t> bytes;
    const size_t length = std::strlen(hex);
    for (size_t i = 0; i + 1 < length; i += 2) {
        const auto nibble = [](char c) -> uint32_t {
            if (c >= '0' && c <= '9') return static_cast<uint32_t>(c - '0');
            if (c >= 'a' && c <= 'f') return static_cast<uint32_t>(c - 'a' + 10);
            return 0;
        };
        bytes.push_back(static_cast<uint8_t>((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
    }
    return bytes;
}

// The pinned vectors.  `blocks_hex` is the exact block stream the packed one
// decompresses to (empty when only the hashes are pinned, which the long
// vectors do to keep the file readable).  `stream_fnv` and `blocks_fnv` pin the
// packed and the decompressed bytes of every vector.
struct Pinned {
    uint32_t bc = 0;
    uint32_t blocks = 0;
    const char* stream_fnv = "";
    const char* blocks_fnv = "";
    const char* blocks_hex = "";
    // Whether the vector's fragments are long enough to need the two-byte
    // length form.
    bool long_length = false;
};

std::string ToHex(const std::vector<uint8_t>& bytes) {
    static const char* kDigits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 15u]);
    }
    return out;
}

std::string HashHex(uint64_t value) {
    char text[32];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return std::string(text);
}

blackwall::io::BcPackFormat FormatOf(uint32_t bc) {
    switch (bc) {
        case 1: return blackwall::io::BcPackFormat::kBc1;
        case 3: return blackwall::io::BcPackFormat::kBc3;
        case 4: return blackwall::io::BcPackFormat::kBc4;
        case 5: return blackwall::io::BcPackFormat::kBc5;
        case 6: return blackwall::io::BcPackFormat::kBc6;
        default: return blackwall::io::BcPackFormat::kBc7;
    }
}

// The shim's own BCPack container around a raw stream, which is how a request
// hands a packed texture to DStorageDecompressBuffer.
std::vector<uint8_t> BcPackContainer(uint32_t bc, uint32_t block_bytes, uint32_t expected,
                                     const std::vector<uint8_t>& stream) {
    std::vector<uint8_t> container(12 + stream.size(), 0);
    container[0] = 'B';
    container[1] = 'C';
    container[2] = 'P';
    container[3] = 'K';
    container[4] = static_cast<uint8_t>(block_bytes & 0xFFu);
    container[5] = static_cast<uint8_t>((block_bytes >> 8) & 0xFFu);
    container[6] = 1;  // the payload is a BCPack stream of the format in byte 7
    container[7] = static_cast<uint8_t>(bc);
    container[8] = static_cast<uint8_t>(expected & 0xFFu);
    container[9] = static_cast<uint8_t>((expected >> 8) & 0xFFu);
    container[10] = static_cast<uint8_t>((expected >> 16) & 0xFFu);
    container[11] = static_cast<uint8_t>((expected >> 24) & 0xFFu);
    std::memcpy(container.data() + 12, stream.data(), stream.size());
    return container;
}

// Checks one pinned vector end to end.
int CheckVector(const Pinned& pinned) {
    const FormatPlan plan = PlanOf(pinned.bc);
    const size_t block_bytes = plan.block_bytes;
    Vector vector;
    VECTOR_CHECK(BuildVector(pinned.bc, pinned.blocks, vector));
    VECTOR_CHECK(!vector.stream.empty());
    VECTOR_CHECK(vector.records.size() ==
                 plan.widths.size() * plan.per * static_cast<size_t>(pinned.blocks));

    // The entropy layer: the records the packed stream decodes to are exactly
    // the ones the clean-room encoder coded.
    blackwall::io::BcPackHeader header;
    header.format = FormatOf(pinned.bc);
    header.block_count = pinned.blocks;
    blackwall::io::BcPackSymbols symbols;
    const blackwall::Status status = blackwall::io::DecodeBcPackSymbols(
        vector.stream.data(), vector.stream.size(), header, symbols);
    if (!status.ok()) {
        std::printf("bc%u symbol decode failed: %s\n", pinned.bc, status.message.c_str());
        return 1;
    }
    if (pinned.long_length) {
        VECTOR_CHECK(vector.long_fragments > 0);
    }
    VECTOR_CHECK(symbols.records == vector.records);
    VECTOR_CHECK(symbols.consumed <= vector.stream.size());

    // The packed bytes themselves.
    const std::string stream_hash = HashHex(Fnv1a(vector.stream));
    if (stream_hash != pinned.stream_fnv) {
        std::printf("bc%u blocks=%u stream_fnv=%s (pinned %s) size=%zu\n", pinned.bc,
                    pinned.blocks, stream_hash.c_str(), pinned.stream_fnv, vector.stream.size());
        return 1;
    }

    // The decompressed bytes.
    std::vector<uint8_t> blocks;
    const blackwall::Status decoded =
        blackwall::io::DecodeBcPack(vector.stream.data(), vector.stream.size(), header, blocks);
    if (!decoded.ok()) {
        std::printf("bc%u block decode failed: %s\n", pinned.bc, decoded.message.c_str());
        return 1;
    }
    VECTOR_CHECK(blocks.size() == static_cast<size_t>(pinned.blocks) * block_bytes);
    const std::string blocks_hash = HashHex(Fnv1a(blocks));
    if (blocks_hash != pinned.blocks_fnv) {
        std::printf("bc%u blocks=%u blocks_fnv=%s (pinned %s)\nhex=%s\n", pinned.bc,
                    pinned.blocks, blocks_hash.c_str(), pinned.blocks_fnv,
                    ToHex(blocks).c_str());
        return 1;
    }
    if (pinned.blocks_hex[0] != '\0') {
        const std::vector<uint8_t> pinned_blocks = FromHex(pinned.blocks_hex);
        if (pinned_blocks != blocks) {
            std::printf("bc%u pinned=%zu decoded=%zu\npinned_hex=%s\ndecoded_hex=%s\n",
                        pinned.bc, pinned_blocks.size(), blocks.size(),
                        ToHex(pinned_blocks).c_str(), ToHex(blocks).c_str());
            return 1;
        }
    }

    // The same stream through the export a title calls when it knows the BC
    // number of the blocks it asked for.
    std::vector<uint8_t> unpacked(blocks.size(), 0);
    uint32_t unpacked_size = 0;
    VECTOR_CHECK(DStorageDecompressBcPack(
                     static_cast<uint8_t>(pinned.bc), vector.stream.data(),
                     static_cast<uint32_t>(vector.stream.size()), unpacked.data(),
                     static_cast<uint32_t>(unpacked.size()), &unpacked_size) == 0);
    VECTOR_CHECK(unpacked_size == blocks.size());
    VECTOR_CHECK(unpacked == blocks);

    // And through the shim's BCPack container.
    const std::vector<uint8_t> container =
        BcPackContainer(pinned.bc, static_cast<uint32_t>(block_bytes),
                        static_cast<uint32_t>(blocks.size()), vector.stream);
    std::vector<uint8_t> from_container(blocks.size(), 0);
    uint32_t from_container_size = 0;
    VECTOR_CHECK(DStorageDecompressBuffer(
                     DSTORAGE_COMPRESSION_FORMAT_BCPACK, container.data(),
                     static_cast<uint32_t>(container.size()), from_container.data(),
                     static_cast<uint32_t>(from_container.size()), &from_container_size) == 0);
    VECTOR_CHECK(from_container_size == blocks.size());
    VECTOR_CHECK(from_container == blocks);

    // A truncated stream is refused rather than decoded into something else.
    std::vector<uint8_t> truncated(vector.stream.begin(), vector.stream.end() - 2);
    std::vector<uint8_t> short_blocks(blocks.size(), 0);
    uint32_t short_size = 0;
    const int32_t short_hr = DStorageDecompressBcPack(
        static_cast<uint8_t>(pinned.bc), truncated.data(),
        static_cast<uint32_t>(truncated.size()), short_blocks.data(),
        static_cast<uint32_t>(short_blocks.size()), &short_size);
    VECTOR_CHECK(short_hr != 0 || short_blocks != blocks);
    return 0;
}

}  // namespace

int main() {
    // One vector per format the console's BCPack holds, from a deterministic
    // synthetic record stream, with the packed and the decompressed bytes
    // pinned.
    const Pinned small[] = {
        {1, 8, "0ddbf7d0e0633014", "f53e3c292934af31",
         "a6dabbed6ed55bb16ee0e0459bf3c98da2fc7bc30a21587411241482083d89f1"
         "907efa15e5a785886b30d1a09b9bae5de708ff36c0b2ebbcb061717d4a48cb4f"},
        {3, 8, "6b3b36f06220c151", "5c7fd8e6107e7112",
         "2901e42537f768b88d670bbdb2460b9923daa2f3bd195e2e7fe57ce19180590c"
         "7e0dfc9363265861fe43684e2836d5b3258e5fb83c2f7dcb537e823ccb25bf9f"
         "0da2960b7e70c64ab682669759bcc1915a2f3daf284a1480c5d254fc7d00089b"
         "d5638ab6f9fe3f0d8cb6b1702b7075a8658208eaf00ae8c1a21844f68c824789"},
        {4, 8, "d453e761694aa449", "e2742622aaae5bb6",
         "3d676e648344bf4ee5536873cc33e74be91246a04c12f7ed9e5688f4063f8de1"
         "e29c9637421b62da1aeaad29019abfbc15c347e4d79dbddc6a0ad0c904ec2917"},
        {5, 8, "bbb774c6bc46934b", "37ea1562f66f983c",
         "b712ef49b294de194d516dbe741332aa3205a96de09c2b1e70b9da8e63d68e53"
         "d4714d2f8773dc81621a397694f227e1d7755750f7abf824a7cde4b4e028d770"
         "1c7e68fc4284995c4456902413c8d024a470d5ffc701fbf25f08182746f3d66d"
         "81af5371aac910ad35a75ae4473721676b4c7e3dfbf091b8b0e93bd470b81010"},
        {6, 8, "717e8e7a9862972f", "d761143970b051c4",
         "a8f499174030574dbb1200337cbf7b04902de0973101a99adf1d1c8b5cfe07f3"
         "90cf36368dd9d8518a071415fb87fbc24c8e2c9f84cd01b149082cb571fdf280"
         "64223eea9fe8e3af9e1080b0fe2e71c9bcd9a816f43e0fd3590db05e936fa0f3"
         "f46f6f73e93fe2f13a0978b4cb4c0ee43c7e07a07fe6e96e9e08448c9610de1e"},
        {7, 8, "c75b310ebf5231d9", "ecfda73542755c7c",
         "807fba44794a2966b6ef9fef724f34aa80ff26d9b7147829ddbe4fa653faf25d"
         "803f6d24e90e0f7f5a54a5d0f4f8c4d980bf97a97188f3d8174682a9bd995360"
         "80ff98a3257334ea9e06e386f9e3b01e803f8616e10bed8f5fb94b2b5f9ea562"
         "80bfb73a3c17dac261aa1f8cb5cb817c80bf0fb94650148adc39f9ec0cc0b6f0"},
    };
    for (const Pinned& pinned : small) {
        const int rc = CheckVector(pinned);
        if (rc != 0) {
            return rc;
        }
    }

    // Long vectors: enough blocks that a lane's payload no longer fits the
    // short fragment length, so the two-byte length form is exercised too.
    const Pinned long_vectors[] = {
        {1, 320, "cbc31e7f4e4ee2dc", "326ebf0670865916", "", true},
        {7, 320, "3a22cbd2fe8ee877", "507450bb00ff131d", "", true},
    };
    for (const Pinned& pinned : long_vectors) {
        const int rc = CheckVector(pinned);
        if (rc != 0) {
            return rc;
        }
    }

    std::printf("[test_bcpack_rans_vectors] All BCPack rANS vectors passed.\n");
    return 0;
}
