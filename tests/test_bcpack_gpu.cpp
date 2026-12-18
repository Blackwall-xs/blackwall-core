// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Stage F62: the GPU-compute BCPack block decoder and the Gfx10 untile kernel,
// pinned bit for bit against the CPU reference decoders.
//
// The streams are the same kind the rANS vectors test builds: a clean-room
// encoder (copied here so this test stands on its own) codes a deterministic
// synthetic record stream for each of the six BCPack block formats and the
// feeder mirror interleaves the lanes. The pinned test holds those streams'
// bytes; this one hands the records the entropy layer decodes to the compute
// kernels and requires the blocks that come back to equal the CPU decoder's,
// block for block, for stream lengths that cross the reference history's own
// window. The untile kernel is pinned the same way against
// `xg::CopyIntoSubresource`, over the three swizzle block sizes and both
// element widths the shim places, with the bytes the placement does not touch
// left exactly where they were.
//
// The live half needs a real hardware D3D12 adapter (BC block compression is
// not implemented on WARP): WARP is picked first and the discrete adapter
// only when `BLACKWALL_PREFER_WARP=0`. Without a device, or on a software
// adapter, the test reports the skip through the CTest skip contract (exit
// code 77, `tests/skip_report.h`) and CTest lists it as Skipped.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/bcpack_gpu.h"
#include "blackwall/io/bcpack.h"
#include "blackwall/io/dstorage_codec.h"
#include "skip_report.h"

#if defined(_WIN32)
#include <cstdlib>

#include "bcpack_bc67_tables.h"
#include "bcpack_tables.h"

namespace gpu = blackwall::gpu;
namespace bwio = blackwall::io;
namespace xg = blackwall::gpu::xg;

namespace {

constexpr uint32_t kLow = 1u << 24;      // the rANS lower bound
constexpr uint32_t kBuckets = 9;         // the buckets of a model
constexpr size_t kRoundBytes = 8;        // the bytes the lanes take per round
constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

#define GPU_CHECK(cond)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[test_bcpack_gpu] FAILED: %s at %s:%d\n",  \
                         #cond, __FILE__, __LINE__);                          \
            std::fflush(stderr);                                              \
            return 1;                                                         \
        }                                                                     \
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


bwio::BcPackFormat FormatOf(uint32_t bc) {
    switch (bc) {
        case 1: return bwio::BcPackFormat::kBc1;
        case 3: return bwio::BcPackFormat::kBc3;
        case 4: return bwio::BcPackFormat::kBc4;
        case 5: return bwio::BcPackFormat::kBc5;
        case 6: return bwio::BcPackFormat::kBc6;
        default: return bwio::BcPackFormat::kBc7;
    }
}

// ---------------------------------------------------------------------------
// The decode parity: GPU records-to-blocks against the CPU reference
// ---------------------------------------------------------------------------

int TestDecodeParity(uint32_t bc, uint32_t blocks) {
    Vector vector;
    if (!BuildVector(bc, blocks, vector)) {
        std::fprintf(stderr, "[test_bcpack_gpu] BuildVector(bc=%u, blocks=%u) failed\n", bc,
                     blocks);
        return 1;
    }

    bwio::BcPackHeader header;
    header.format = FormatOf(bc);
    header.block_count = blocks;
    bwio::BcPackSymbols symbols;
    const blackwall::Status symbols_status =
        bwio::DecodeBcPackSymbols(vector.stream.data(), vector.stream.size(), header, symbols);
    GPU_CHECK(symbols_status.ok());

    std::vector<uint8_t> cpu_blocks;
    const blackwall::Status cpu_status = bwio::DecodeBcPackBlocks(symbols, cpu_blocks);
    GPU_CHECK(cpu_status.ok());

    std::vector<uint8_t> gpu_blocks;
    const bool gpu_ok = gpu::GpuDecodeBcPackBlocks(
        static_cast<uint8_t>(bc), symbols.records.data(), symbols.records.size(), blocks,
        static_cast<uint32_t>(symbols.stride), symbols.per, gpu_blocks);
    GPU_CHECK(gpu_ok);
    if (gpu_blocks.size() != cpu_blocks.size()) {
        std::fprintf(stderr, "[test_bcpack_gpu] size mismatch: gpu=%zu cpu=%zu\n",
                     gpu_blocks.size(), cpu_blocks.size());
    }
    GPU_CHECK(gpu_blocks.size() == cpu_blocks.size());
    if (gpu_blocks.size() == cpu_blocks.size() &&
        std::memcmp(gpu_blocks.data(), cpu_blocks.data(), cpu_blocks.size()) != 0) {
        for (size_t i = 0; i < cpu_blocks.size(); ++i) {
            if (gpu_blocks[i] != cpu_blocks[i]) {
                std::fprintf(stderr,
                             "[test_bcpack_gpu] first diff at byte %zu of %zu:"
                             " cpu=%02x gpu=%02x\n",
                             i, cpu_blocks.size(), cpu_blocks[i], gpu_blocks[i]);
                std::fprintf(stderr, "[test_bcpack_gpu] cpu block0:");
                for (size_t b = 0; b < 16 && b < cpu_blocks.size(); ++b) {
                    std::fprintf(stderr, " %02x", cpu_blocks[b]);
                }
                std::fprintf(stderr, "\n[test_bcpack_gpu] gpu block0:");
                for (size_t b = 0; b < 16 && b < gpu_blocks.size(); ++b) {
                    std::fprintf(stderr, " %02x", gpu_blocks[b]);
                }
                std::fprintf(stderr, "\n");
                break;
            }
        }
    }
    GPU_CHECK(std::memcmp(gpu_blocks.data(), cpu_blocks.data(), cpu_blocks.size()) == 0);

    // The same stream through the codec entry point the shim calls, with the
    // switch on: the answer must be the CPU reference's own.
    std::vector<uint8_t> decoded;
    const size_t destination = cpu_blocks.size();
    const blackwall::Status through = bwio::DsDecodeSource(bwio::DsCompression::kBcPack,
                                                      static_cast<uint8_t>(bc),
                                                      vector.stream.data(),
                                                      vector.stream.size(), destination,
                                                      decoded);
    GPU_CHECK(through.ok());
    GPU_CHECK(decoded.size() == destination);
    GPU_CHECK(std::memcmp(decoded.data(), cpu_blocks.data(), destination) == 0);
    return 0;
}

// ---------------------------------------------------------------------------
// The untile parity: the kernel's placement against the CPU copy
// ---------------------------------------------------------------------------

uint32_t DxgiFormatOf(uint32_t bc) {
    uint32_t format = 0;
    GPU_CHECK(bwio::DsBcPackDxgiFormat(static_cast<uint8_t>(bc), &format));
    return format;
}

int TestUntileParity(uint32_t swizzle, uint32_t bc, uint32_t width, uint32_t height) {
    uint32_t block_bytes = 0;
    uint32_t dxgi_format = 0;
    GPU_CHECK(bwio::DsBcPackBlockBytes(static_cast<uint8_t>(bc), &block_bytes));
    GPU_CHECK(bwio::DsBcPackDxgiFormat(static_cast<uint8_t>(bc), &dxgi_format));

    XG_TEXTURE2D_DESC desc = {};
    desc.Width = width * 4u;
    desc.Height = height * 4u;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = dxgi_format;
    desc.SampleDesc.Count = 1;
    desc.SwizzleMode = swizzle;
    XG_RESOURCE_LAYOUT layout = {};
    xg::ComputeTexture2DLayout(desc, &layout);
    GPU_CHECK(xg::IsAddressable(layout));

    // The linear rows the placement reads, and the two destinations the two
    // paths place them into, both starting from the same canary so the bytes
    // the placement does not touch are checked as well.
    Lcg rng(0xC0FFEE00u + swizzle * 31u + bc * 7u + width);
    const size_t source_bytes = static_cast<size_t>(width) * height * block_bytes;
    std::vector<uint8_t> source(source_bytes);
    for (size_t i = 0; i < source_bytes; ++i) {
        source[i] = static_cast<uint8_t>(rng.Next());
    }
    std::vector<uint8_t> cpu_destination(static_cast<size_t>(layout.SizeBytes), 0xA5);
    GPU_CHECK(xg::CopyIntoSubresource(layout, cpu_destination.data(), 0, 0, source.data(),
                                      width * block_bytes));

    xg::UntileParams params;
    GPU_CHECK(xg::UntileParamsFor(layout, 0, 0, &params));
    std::vector<uint8_t> gpu_destination(static_cast<size_t>(layout.SizeBytes), 0xA5);
    GPU_CHECK(gpu::GpuUntileSubresource(params, source.data(), source.size(),
                                        gpu_destination.data(), gpu_destination.size()));
    GPU_CHECK(std::memcmp(gpu_destination.data(), cpu_destination.data(),
                          cpu_destination.size()) == 0);
    return 0;
}

}  // namespace

#endif  // _WIN32

int main() {
#if !defined(_WIN32)
    return blackwall::test::ReportSkip("test_bcpack_gpu", "not a Windows host");
#else
    namespace test = blackwall::test;
    // The switch is read per call, so the test turns the path on for its live
    // half and proves the off answer at the end.
    if (_putenv("BLACKWALL_GPU_BCPACK=1") != 0) {
        std::fprintf(stderr, "[test_bcpack_gpu] could not set the switch\n");
        return 1;
    }
    if (!gpu::BcPackGpuAvailable()) {
        return test::ReportSkip("test_bcpack_gpu",
                                "no D3D12 device for the compute decoders");
    }
    // The BC decode kernels keep a hardware gate: WARP does not implement the
    // BC block-compression formats, so on a software adapter no BC decode or
    // untile parity runs and the live half is skipped. The CPU switch-off
    // answer below still runs, so a WARP host keeps that check.
    const bool on_software = gpu::BcPackGpuDeviceIsSoftware();

    // One stream per format, at lengths that cross the reference history's own
    // 256-block window and the chunk the BC6H and BC7 kernel walks.
    const uint32_t lengths[] = {8u, 320u, 1000u};
    uint32_t first_bc = 1u;
    char* only = nullptr;
    size_t only_size = 0;
    _dupenv_s(&only, &only_size, "BLACKWALL_TEST_BC");
    if (only) {
        first_bc = static_cast<uint32_t>(atoi(only));
    }
    for (const uint32_t bc : {1u, 3u, 4u, 5u, 6u, 7u}) {
        if (bc < first_bc || on_software) {
            continue;
        }
        for (const uint32_t blocks : lengths) {
            if (TestDecodeParity(bc, blocks) != 0) {
                std::fprintf(stderr, "[test_bcpack_gpu] decode parity failed: BC%u, %u blocks\n",
                             bc, blocks);
                return 1;
            }
        }
    }
    if (!on_software &&
        (TestDecodeParity(1, 5000) != 0 || TestDecodeParity(7, 5000) != 0 ||
         TestDecodeParity(6, 5000) != 0)) {
        std::fprintf(stderr, "[test_bcpack_gpu] decode parity failed at 5000 blocks\n");
        return 1;
    }

    // The untile kernel over the three swizzle block sizes, their display
    // variants and both element widths the shim places, at sizes that cut
    // across a block and a block row.
    // On a software adapter (WARP) there is no real hardware to run the
    // untile path against, so the live parity comparison is not run and the
    // test reports the skip at the end, the same way BC decode does.
    const uint32_t swizzles[] = {XG_SWIZZLE_MODE_256B_S, XG_SWIZZLE_MODE_256B_D,
                                 XG_SWIZZLE_MODE_4KB_S,  XG_SWIZZLE_MODE_4KB_D,
                                 XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_D};
    const uint32_t bc_formats[] = {1u, 7u};
    if (!on_software) {
        for (const uint32_t swizzle : swizzles) {
            for (const uint32_t bc : bc_formats) {
                if (TestUntileParity(swizzle, bc, 8, 6) != 0 ||
                    TestUntileParity(swizzle, bc, 21, 13) != 0) {
                    std::fprintf(stderr,
                                 "[test_bcpack_gpu] untile parity failed: swizzle %u, BC%u\n",
                                 swizzle, bc);
                    return 1;
                }
            }
        }
    }

    // The off answer: the switch read as it is, the entry points take no
    // device work and leave the caller on the CPU path.
    GPU_CHECK(_putenv("BLACKWALL_GPU_BCPACK=0") == 0);
    GPU_CHECK(!gpu::BcPackGpuEnabled());
    GPU_CHECK(!gpu::BcPackGpuAvailable());
    uint32_t bc1 = 1;
    Vector vector;
    GPU_CHECK(BuildVector(1, 64, vector));
    bwio::BcPackHeader header;
    header.format = bwio::BcPackFormat::kBc1;
    header.block_count = 64u;
    bwio::BcPackSymbols symbols;
    GPU_CHECK(bwio::DecodeBcPackSymbols(vector.stream.data(), vector.stream.size(), header,
                                        symbols));
    std::vector<uint8_t> not_used;
    GPU_CHECK(!gpu::GpuDecodeBcPackBlocks(static_cast<uint8_t>(bc1), symbols.records.data(),
                                          symbols.records.size(), 64u,
                                          static_cast<uint32_t>(symbols.stride),
                                          symbols.per, not_used));
    GPU_CHECK(not_used.empty());
    GPU_CHECK(_putenv("BLACKWALL_GPU_BCPACK=1") == 0);

    if (on_software) {
        // The live half (decode and untile parity and their stats) did not
        // run on this adapter; the CPU switch-off checks above did.
        return test::ReportSkip(
            "test_bcpack_gpu",
            "software adapter (WARP): BC decode and untile parity need a real hardware adapter");
    }
    const gpu::BcPackGpuStats stats = gpu::BcPackGpuStatsSnapshot();
    GPU_CHECK(stats.decodes == 42u);
    GPU_CHECK(stats.untiles == 24u);

    std::cout << "[test_bcpack_gpu] " << stats.decodes << " GPU decodes and " << stats.untiles
              << " GPU untiles, all bit-exact against the CPU references\n";
    return 0;
#endif
}
