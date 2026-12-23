// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The lossless codecs a DirectStorage request may name, shared by the
// handle-based shim and the guest COM objects so both decode a source the same
// way. See `include/blackwall/io/dstorage_codec.h` for what each one is.

#include "blackwall/io/dstorage_codec.h"

#include "blackwall/core/atomic_write.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "blackwall/gpu/bcpack_gpu.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/io/bcpack.h"

namespace blackwall::io {

namespace {

// A decoded source is never expanded past this: a corrupt header names a size
// and the decode must not try to reserve it.
constexpr uint64_t kMaxDecodedBytes = 1ull << 30;

// Simple lossless packet-RLE codec framed with 'SXCR' magic so both GDeflate-compat
// and LZ_RLE requests round-trip deterministically in headless tests. It is not
// a format of the console's: it exists so a run can hand a known source back
// through the same decode path.
// Packet format:
//   [0..3]  magic 'SXCR'
//   [4..7]  uncompressed_size (u32 LE)
//   stream of control bytes:
//     if (ctrl & 0x80): repeat next byte ((ctrl & 0x7F) + 3) times
//     else:             copy (ctrl + 1) literal bytes
constexpr uint8_t kCodecMagic[4] = {'S', 'X', 'C', 'R'};
constexpr uint8_t kGDeflateId = 0x04u;
constexpr uint8_t kGDeflateMagic = 0xFBu;
constexpr uint32_t kGDeflateTileSize = 65536u;
constexpr uint32_t kGDeflateNumStreams = 32u;

uint32_t ReadU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// The BCPack format of a BC number, and the size of its blocks.
bool BcPackFormatOf(uint8_t bc, BcPackFormat* out_format, uint32_t* out_block_bytes) {
    switch (bc) {
        case 1:
            *out_format = BcPackFormat::kBc1;
            *out_block_bytes = 8u;
            return true;
        case 3:
            *out_format = BcPackFormat::kBc3;
            *out_block_bytes = 16u;
            return true;
        case 4:
            *out_format = BcPackFormat::kBc4;
            *out_block_bytes = 8u;
            return true;
        case 5:
            *out_format = BcPackFormat::kBc5;
            *out_block_bytes = 16u;
            return true;
        case 6:
        case 8:
            // 6 is BC6H_UF16, 8 is BC6H_SF16: both decode the same BC6H
            // block record, and only the DXGI format they answer differs.
            *out_format = BcPackFormat::kBc6;
            *out_block_bytes = 16u;
            return true;
        case 7:
            *out_format = BcPackFormat::kBc7;
            *out_block_bytes = 16u;
            return true;
        default:
            return false;
    }
}

struct GDeflateBitReader {
    const uint8_t* base = nullptr;
    size_t byte_len = 0;
    size_t word_cursor = 0;  // Next 32-bit word index across the 32-lane interleaved stream.

    struct Lane {
        uint64_t bits = 0;
        int count = 0;
    };
    Lane lanes[kGDeflateNumStreams]{};

    bool Init(const uint8_t* data, size_t len) {
        if (!data || len < kGDeflateNumStreams * 4u) return false;
        base = data;
        byte_len = len;
        word_cursor = 0;
        for (uint32_t i = 0; i < kGDeflateNumStreams; ++i) {
            lanes[i].bits = ReadU32Le(base + word_cursor * 4u);
            lanes[i].count = 32;
            ++word_cursor;
        }
        return true;
    }

    // A lane takes the next unclaimed 32-bit packet when its bit buffer drops
    // below 32 bits after a field. Callers process lanes in round order, so
    // packets are claimed in that same order.
    void MaybeRefill(uint32_t lane) {
        Lane& l = lanes[lane];
        if (l.count >= 32) return;
        if (word_cursor >= byte_len / 4u) return;
        const uint64_t w = ReadU32Le(base + word_cursor * 4u);
        ++word_cursor;
        l.bits |= (w << l.count);
        l.count += 32;
    }

    // Reads bits inside one field. A field never refills in the middle: the
    // lane's buffer had at least 32 bits when the field began and a field is at
    // most 31 bits. MaybeRefill runs once the field has been consumed.
    bool ReadRawBits(uint32_t lane, int n, uint32_t& out) {
        if (n == 0) {
            out = 0;
            return true;
        }
        Lane& l = lanes[lane];
        if (n < 0 || n > 32 || l.count < n) return false;
        const uint64_t mask = n == 32 ? 0xFFFFFFFFull : ((1ull << n) - 1ull);
        out = static_cast<uint32_t>(l.bits & mask);
        l.bits >>= n;
        l.count -= n;
        return true;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    int counts[kMaxBits + 1]{};
    int symbols[288]{};
    int num_symbols = 0;
    int single_symbol = -1;
    bool empty = true;

    bool Build(const int* lengths, int n) {
        std::memset(counts, 0, sizeof(counts));
        int nonzero = 0;
        int last_symbol = -1;
        int last_length = 0;
        for (int i = 0; i < n; ++i) {
            if (lengths[i] < 0 || lengths[i] > kMaxBits) return false;
            ++counts[lengths[i]];
            if (lengths[i] != 0) {
                ++nonzero;
                last_symbol = i;
                last_length = lengths[i];
            }
        }
        single_symbol = -1;
        num_symbols = n;
        empty = nonzero == 0;
        if (empty) return true;

        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= counts[len];
            if (left < 0) return false;
        }
        // GDeflate requires a complete code, except an empty distance code and
        // a single-symbol length-one code (where both bit values decode it).
        if (left != 0 && !(nonzero == 1 && last_length == 1)) return false;
        if (nonzero == 1 && last_length == 1) single_symbol = last_symbol;

        int offs[kMaxBits + 1]{};
        for (int len = 1; len < kMaxBits; ++len) {
            offs[len + 1] = offs[len] + counts[len];
        }
        for (int sym = 0; sym < n; ++sym) {
            if (lengths[sym] != 0) {
                symbols[offs[lengths[sym]]++] = sym;
            }
        }
        return true;
    }

    bool Decode(GDeflateBitReader& br, uint32_t lane, int& out_sym) const {
        if (single_symbol >= 0) {
            uint32_t bit = 0;
            if (!br.ReadRawBits(lane, 1, bit)) return false;
            out_sym = single_symbol;
            return true;
        }
        if (empty) return false;
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!br.ReadRawBits(lane, 1, bit)) return false;
            code |= static_cast<int>(bit);
            const int count = counts[len];
            if (code - count < first) {
                out_sym = symbols[index + (code - first)];
                return true;
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
};

void BuildFixedTables(HuffTable& litlen, HuffTable& dist) {
    int ll[288]{};
    for (int i = 0; i <= 143; ++i) ll[i] = 8;
    for (int i = 144; i <= 255; ++i) ll[i] = 9;
    for (int i = 256; i <= 279; ++i) ll[i] = 7;
    for (int i = 280; i <= 287; ++i) ll[i] = 8;
    litlen.Build(ll, 288);

    int dl[32]{};
    for (int i = 0; i < 32; ++i) dl[i] = 5;
    dist.Build(dl, 32);
}

bool DecodeDynamicTables(GDeflateBitReader& br, HuffTable& litlen, HuffTable& dist) {
    constexpr int kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint32_t header = 0;
    if (!br.ReadRawBits(0, 14, header)) return false;
    br.MaybeRefill(0);
    const uint32_t hlit = header & 31u;
    const uint32_t hdist = (header >> 5) & 31u;
    const uint32_t hclen = (header >> 10) & 15u;
    const int nlit = static_cast<int>(hlit) + 257;
    const int ndist = static_cast<int>(hdist) + 1;
    const int nclen = static_cast<int>(hclen) + 4;
    if (nlit > 288 || ndist > 32) return false;

    int cl_lens[19]{};
    for (int i = 0; i < nclen; ++i) {
        uint32_t v = 0;
        if (!br.ReadRawBits(static_cast<uint32_t>(i), 3, v)) return false;
        br.MaybeRefill(static_cast<uint32_t>(i));
        cl_lens[kOrder[i]] = static_cast<int>(v);
    }
    HuffTable cl_table;
    if (!cl_table.Build(cl_lens, 19)) return false;

    int all_lens[288 + 32]{};
    const int total = nlit + ndist;
    int idx = 0;
    while (idx < total) {
        // One precode symbol per lane in lane order. Higher lanes do not read
        // once the lengths produced before them already fill the table.
        for (uint32_t lane = 0; lane < kGDeflateNumStreams && idx < total; ++lane) {
            int sym = 0;
            if (!cl_table.Decode(br, lane, sym)) return false;
            if (sym < 0 || sym > 18) return false;
            int rep_val = 0;
            int rep_cnt = 1;
            if (sym < 16) {
                rep_val = sym;
            } else if (sym == 16) {
                if (idx == 0) return false;
                uint32_t extra = 0;
                if (!br.ReadRawBits(lane, 2, extra)) return false;
                rep_val = all_lens[idx - 1];
                rep_cnt = 3 + static_cast<int>(extra);
            } else if (sym == 17) {
                uint32_t extra = 0;
                if (!br.ReadRawBits(lane, 3, extra)) return false;
                rep_cnt = 3 + static_cast<int>(extra);
            } else {
                uint32_t extra = 0;
                if (!br.ReadRawBits(lane, 7, extra)) return false;
                rep_cnt = 11 + static_cast<int>(extra);
            }
            br.MaybeRefill(lane);
            if (idx + rep_cnt > total) return false;
            for (int r = 0; r < rep_cnt; ++r) all_lens[idx++] = rep_val;
        }
    }
    if (nlit > 286 && all_lens[286] != 0) return false;
    if (nlit > 287 && all_lens[287] != 0) return false;
    if (all_lens[256] == 0) return false;
    return litlen.Build(all_lens, nlit) && dist.Build(all_lens + nlit, ndist);
}

bool DecodeGDeflateTile(const uint8_t* tile_data, size_t tile_len, uint8_t* out, size_t expected_out) {
    GDeflateBitReader br;
    if (!br.Init(tile_data, tile_len)) return false;

    // GDeflate's DEFLATE64 length alphabet: 257-284 as RFC 1951, and 285 is a
    // long match of 3-65538 bytes with 16 extra bits.
    static const uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 3};
    static const uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 16};
    static const uint16_t kDistBase[32] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
        32769, 49153};
    static const uint8_t kDistExtra[32] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14};

    size_t out_pos = 0;
    bool bfinal = false;
    HuffTable fixed_ll, fixed_dist;
    BuildFixedTables(fixed_ll, fixed_dist);

    while (!bfinal) {
        uint32_t header = 0;
        if (!br.ReadRawBits(0, 3, header)) return false;
        br.MaybeRefill(0);
        bfinal = (header & 1u) != 0;
        const uint32_t btype = (header >> 1) & 3u;
        if (btype == 3) return false;

        if (btype == 0) {
            uint32_t len = 0;
            if (!br.ReadRawBits(0, 16, len)) return false;
            br.MaybeRefill(0);
            if (out_pos + len > expected_out) return false;
            for (uint32_t i = 0; i < len; i += kGDeflateNumStreams) {
                const uint32_t lanes = std::min<uint32_t>(kGDeflateNumStreams, len - i);
                for (uint32_t lane = 0; lane < lanes; ++lane) {
                    uint32_t byte = 0;
                    if (!br.ReadRawBits(lane, 8, byte)) return false;
                    br.MaybeRefill(lane);
                    out[out_pos + i + lane] = static_cast<uint8_t>(byte);
                }
            }
            out_pos += len;
            continue;
        }

        HuffTable dyn_ll, dyn_dist;
        const HuffTable* ll = &fixed_ll;
        const HuffTable* dl = &fixed_dist;
        if (btype == 2) {
            if (!DecodeDynamicTables(br, dyn_ll, dyn_dist)) return false;
            ll = &dyn_ll;
            dl = &dyn_dist;
        } else if (btype != 1) {
            return false;
        }

        struct LaneState {
            bool in_dist = false;
            uint32_t len = 0;
            size_t pos = 0;
        };
        LaneState state[kGDeflateNumStreams]{};
        bool ended = false;
        bool final_round = false;
        for (;;) {
            size_t round_pos = out_pos;
            for (uint32_t lane = 0; lane < kGDeflateNumStreams; ++lane) {
                LaneState& lane_state = state[lane];
                if (lane_state.in_dist) {
                    int dsym = 0;
                    if (!dl->Decode(br, lane, dsym)) return false;
                    if (dsym < 0 || dsym >= 32) return false;
                    uint32_t dextra = 0;
                    if (!br.ReadRawBits(lane, kDistExtra[dsym], dextra)) return false;
                    br.MaybeRefill(lane);
                    const uint32_t dist = kDistBase[dsym] + dextra;
                    if (dist == 0 || dist > lane_state.pos ||
                        lane_state.pos + lane_state.len > expected_out) {
                        return false;
                    }
                    for (uint32_t k = 0; k < lane_state.len; ++k) {
                        out[lane_state.pos + k] = out[lane_state.pos + k - dist];
                    }
                    lane_state.in_dist = false;
                    lane_state.len = 0;
                    continue;
                }
                if (ended) continue;
                int sym = 0;
                if (!ll->Decode(br, lane, sym)) return false;
                if (sym < 0 || sym > 285) return false;
                if (sym < 256) {
                    br.MaybeRefill(lane);
                    if (round_pos >= expected_out) return false;
                    out[round_pos++] = static_cast<uint8_t>(sym);
                } else if (sym == 256) {
                    br.MaybeRefill(lane);
                    ended = true;
                } else {
                    const int lidx = sym - 257;
                    if (lidx < 0 || lidx >= 29) return false;
                    uint32_t extra = 0;
                    if (!br.ReadRawBits(lane, kLenExtra[lidx], extra)) return false;
                    br.MaybeRefill(lane);
                    const uint32_t match_len = kLenBase[lidx] + extra;
                    if (match_len == 0 || round_pos + match_len > expected_out) return false;
                    lane_state.in_dist = true;
                    lane_state.len = match_len;
                    lane_state.pos = round_pos;
                    round_pos += match_len;
                }
            }
            out_pos = round_pos;
            if (ended) {
                if (final_round) break;
                bool any_pending = false;
                for (uint32_t lane = 0; lane < kGDeflateNumStreams; ++lane) {
                    if (state[lane].in_dist) {
                        any_pending = true;
                        break;
                    }
                }
                if (!any_pending) break;
                // After the end-of-block round one more round reads the pending
                // distances; lanes still in LIT read nothing.
                final_round = true;
            }
        }
    }
    return out_pos == expected_out;
}

}  // namespace

// ---- BCPack ---------------------------------------------------------------

bool DsBcPackBlockBytes(uint8_t bc_format, uint32_t* out_block_bytes) {
    if (!out_block_bytes) return false;
    // BC2 has 16-byte blocks but no BCPack record decoder here, so it is
    // named for the container, block-count and swizzle paths only.
    if (bc_format == 2u) {
        *out_block_bytes = 16u;
        return true;
    }
    BcPackFormat format = BcPackFormat::kBc1;
    return BcPackFormatOf(bc_format, &format, out_block_bytes);
}

bool DsBcPackDxgiFormat(uint8_t bc_format, uint32_t* out_dxgi_format) {
    if (!out_dxgi_format) return false;
    switch (bc_format) {
        case 1: *out_dxgi_format = 71; return true;   // DXGI_FORMAT_BC1_UNORM
        case 2: *out_dxgi_format = 74; return true;   // DXGI_FORMAT_BC2_UNORM
        case 3: *out_dxgi_format = 77; return true;   // DXGI_FORMAT_BC3_UNORM
        case 4: *out_dxgi_format = 80; return true;   // DXGI_FORMAT_BC4_UNORM
        case 5: *out_dxgi_format = 83; return true;   // DXGI_FORMAT_BC5_UNORM
        case 6: *out_dxgi_format = 95; return true;   // DXGI_FORMAT_BC6H_UF16
        case 7: *out_dxgi_format = 98; return true;   // DXGI_FORMAT_BC7_UNORM
        case 8: *out_dxgi_format = 96; return true;   // DXGI_FORMAT_BC6H_SF16
        default: return false;
    }
}

bool DsBcPackBlockCount(uint8_t bc_format, size_t dst_bytes, uint32_t* out_block_count) {
    if (!out_block_count) return false;
    uint32_t block_bytes = 0;
    if (!DsBcPackBlockBytes(bc_format, &block_bytes) || block_bytes == 0) return false;
    if (dst_bytes % block_bytes != 0) return false;
    const size_t blocks = dst_bytes / block_bytes;
    if (blocks > 0xFFFFFFFFull) return false;
    *out_block_count = static_cast<uint32_t>(blocks);
    return true;
}

Status DsDecodeBcPack(
    uint8_t bc_format,
    const uint8_t* src,
    size_t src_size,
    uint32_t block_count,
    std::vector<uint8_t>& out) {
    out.clear();
    if (src_size > 0 && !src) return Status::Error(StatusCode::InvalidArgument, "BCPack: no source");
    if (bc_format == 2u) {
        return Status::Error(StatusCode::UnsupportedFormat, "BCPack: BC2 records have no decoder");
    }
    BcPackFormat format = BcPackFormat::kBc1;
    uint32_t block_bytes = 0;
    if (!BcPackFormatOf(bc_format, &format, &block_bytes)) {
        return Status::Error(StatusCode::InvalidArgument, "BCPack: unknown BC number");
    }
    if (static_cast<uint64_t>(block_count) * block_bytes > kMaxDecodedBytes) {
        return Status::Error(StatusCode::InvalidArgument, "BCPack: block count past the ceiling");
    }
    BcPackHeader header;
    header.format = format;
    header.block_count = block_count;
    // The entropy layer stays on the CPU - the lanes' byte schedule is a serial
    // one - and the blocks go back together on the compute path when the run
    // asked for it (`BLACKWALL_GPU_BCPACK=1`). A switch that is off, a host
    // without the device or a dispatch that fails leaves the decode exactly
    // where it was, on the CPU reference.
    BcPackSymbols symbols;
    const Status symbols_status = DecodeBcPackSymbols(src, src_size, header, symbols);
    if (!symbols_status.ok()) return symbols_status;
    std::vector<uint8_t> blocks;
    if (gpu::GpuDecodeBcPackBlocks(bc_format, symbols.records.data(), symbols.records.size(),
                                   block_count, symbols.stride, symbols.per, blocks)) {
        if (blocks.size() != static_cast<size_t>(block_count) * block_bytes) {
            return Status::Error(StatusCode::ParseError, "BCPack: decoded block count disagrees");
        }
        out = std::move(blocks);
        return Status::Ok();
    }
    const Status status = DecodeBcPackBlocks(symbols, blocks);
    if (!status.ok()) return status;
    if (blocks.size() != static_cast<size_t>(block_count) * block_bytes) {
        return Status::Error(StatusCode::ParseError, "BCPack: decoded block count disagrees");
    }
    out = std::move(blocks);
    return Status::Ok();
}

// ---- packet RLE -----------------------------------------------------------

Status DsEncodePacketRle(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out) {
    out.clear();
    if (src_size > 0 && !src) return Status::Error(StatusCode::InvalidArgument, "no source");
    if (src_size > 0xFFFFFFFFull) return Status::Error(StatusCode::InvalidArgument, "source past 4 GiB");

    out.reserve(src_size + 16);
    out.insert(out.end(), kCodecMagic, kCodecMagic + 4);
    out.push_back(static_cast<uint8_t>(src_size & 0xFFu));
    out.push_back(static_cast<uint8_t>((src_size >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((src_size >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((src_size >> 24) & 0xFFu));

    uint32_t i = 0;
    const uint32_t size = static_cast<uint32_t>(src_size);
    while (i < size) {
        // A run of three or more identical bytes becomes one repeat.
        uint32_t run = 1;
        while (i + run < size && src[i + run] == src[i] && run < 130) ++run;
        if (run >= 3) {
            out.push_back(static_cast<uint8_t>(0x80u | (run - 3u)));
            out.push_back(src[i]);
            i += run;
            continue;
        }

        // Otherwise literals, up to a run worth encoding or 128 bytes.
        const uint32_t lit_start = i;
        while (i < size && (i - lit_start) < 128) {
            if (i + 2 < size && src[i] == src[i + 1] && src[i] == src[i + 2]) break;
            ++i;
        }
        const uint32_t lit_len = i - lit_start;
        out.push_back(static_cast<uint8_t>(lit_len - 1u));
        out.insert(out.end(), src + lit_start, src + lit_start + lit_len);
    }
    return Status::Ok();
}

Status DsDecodePacketRle(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out) {
    out.clear();
    if (!src || src_size < 8) return Status::Error(StatusCode::InvalidArgument, "packet stream too small");
    if (std::memcmp(src, kCodecMagic, 4) != 0) {
        return Status::Error(StatusCode::ParseError, "packet stream magic");
    }
    const uint32_t expected = ReadU32Le(src + 4);
    if (expected > kMaxDecodedBytes) {
        return Status::Error(StatusCode::ParseError, "packet stream past the ceiling");
    }
    out.resize(expected);

    size_t in_pos = 8;
    size_t out_pos = 0;
    while (in_pos < src_size && out_pos < expected) {
        const uint8_t ctrl = src[in_pos++];
        if (ctrl & 0x80u) {
            if (in_pos >= src_size) return Status::Error(StatusCode::ParseError, "truncated repeat");
            const size_t run = static_cast<size_t>(ctrl & 0x7Fu) + 3u;
            const uint8_t value = src[in_pos++];
            if (out_pos + run > expected) return Status::Error(StatusCode::ParseError, "repeat past the size");
            std::memset(out.data() + out_pos, value, run);
            out_pos += run;
        } else {
            const size_t literal = static_cast<size_t>(ctrl) + 1u;
            if (in_pos + literal > src_size || out_pos + literal > expected) {
                return Status::Error(StatusCode::ParseError, "literal past the stream");
            }
            std::memcpy(out.data() + out_pos, src + in_pos, literal);
            in_pos += literal;
            out_pos += literal;
        }
    }
    if (out_pos != expected) {
        out.clear();
        return Status::Error(StatusCode::ParseError, "packet stream short of its own size");
    }
    return Status::Ok();
}

// ---- GDeflate -------------------------------------------------------------

Status DsDecodeGDeflate(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out) {
    out.clear();
    if (!src || src_size < 8) return Status::Error(StatusCode::InvalidArgument, "GDeflate stream too small");
    if (src[0] != kGDeflateId || src[1] != kGDeflateMagic) {
        return Status::Error(StatusCode::ParseError, "not a GDeflate stream");
    }

    const uint16_t num_tiles = static_cast<uint16_t>(src[2]) | (static_cast<uint16_t>(src[3]) << 8);
    const uint32_t flags = ReadU32Le(src + 4);
    const uint32_t tile_size_idx = flags & 0x3u;
    if (tile_size_idx != 0) {
        return Status::Error(StatusCode::UnsupportedFormat, "GDeflate tile size other than 64 KiB");
    }
    const uint32_t last_tile_raw = (flags >> 2) & 0x3FFFFu;
    const uint32_t last_tile_size = (last_tile_raw == 0) ? kGDeflateTileSize : last_tile_raw;
    if (num_tiles == 0) return Status::Ok();

    const uint64_t expected_u64 =
        static_cast<uint64_t>(num_tiles - 1u) * kGDeflateTileSize + last_tile_size;
    if (expected_u64 > kMaxDecodedBytes) {
        return Status::Error(StatusCode::ParseError, "GDeflate stream past the ceiling");
    }
    const size_t expected = static_cast<size_t>(expected_u64);

    const size_t table_end = 8u + static_cast<size_t>(num_tiles) * 4u;
    if (src_size < table_end) return Status::Error(StatusCode::ParseError, "GDeflate table truncated");

    out.resize(expected);
    uint32_t prev_end = 0;
    for (uint16_t t = 0; t < num_tiles; ++t) {
        const uint32_t tile_end = ReadU32Le(src + 8u + static_cast<size_t>(t) * 4u);
        if (tile_end < prev_end || table_end + tile_end > src_size) {
            out.clear();
            return Status::Error(StatusCode::ParseError, "GDeflate tile table");
        }
        const size_t tile_out = (t + 1u == num_tiles) ? last_tile_size : kGDeflateTileSize;
        if (!DecodeGDeflateTile(src + table_end + prev_end, tile_end - prev_end,
                                out.data() + static_cast<size_t>(t) * kGDeflateTileSize, tile_out)) {
            out.clear();
            return Status::Error(StatusCode::ParseError, "GDeflate tile did not decode");
        }
        prev_end = tile_end;
    }
    return Status::Ok();
}

// ---- zlib -----------------------------------------------------------------

Status DsInflateZlib(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out) {
    // The DEFLATE reader the shader container reader already carries reads an
    // RFC 1950 stream as it is, so the tree holds one inflate and not two.
    out.clear();
    if (!src || src_size < 6) return Status::Error(StatusCode::InvalidArgument, "zlib stream too small");
    Status status = rdna2::InflateZlib(src, src_size, 0, out);
    if (!status.ok()) {
        out.clear();
        return Status::Error(StatusCode::ParseError, "zlib: " + status.message);
    }
    return Status::Ok();
}

// ---- the container the shim's own compressor writes ------------------------

namespace {

constexpr uint8_t kBcPackContainerMagic[4] = {'B', 'C', 'P', 'K'};

}  // namespace

Status DsDecodeBcPackSource(
    uint8_t bc_format,
    const uint8_t* src,
    size_t src_size,
    size_t destination_capacity,
    std::vector<uint8_t>& out) {
    out.clear();
    if (!src) return Status::Error(StatusCode::InvalidArgument, "BCPack: no source");
    if (src_size >= 12u && std::memcmp(src, kBcPackContainerMagic, 4) == 0) {
        const uint32_t block_bytes =
            static_cast<uint32_t>(src[4]) | (static_cast<uint32_t>(src[5]) << 8);
        const uint32_t expected = ReadU32Le(src + 8);
        if (block_bytes == 0 || expected % block_bytes != 0) {
            return Status::Error(StatusCode::ParseError, "BCPK container: block size");
        }
        if (expected > destination_capacity) {
            return Status::Error(StatusCode::InvalidArgument, "BCPK container: past the destination");
        }
        // Byte 6 says what the payload is: 0 the shim's transposed packet
        // stream, 1 a BCPack stream of the format in byte 7.
        if (src[6] == 1u) {
            uint32_t bc_block_bytes = 0;
            if (!DsBcPackBlockBytes(src[7], &bc_block_bytes) || bc_block_bytes != block_bytes) {
                return Status::Error(StatusCode::ParseError, "BCPK container: BC number");
            }
            return DsDecodeBcPack(src[7], src + 12, src_size - 12u, expected / block_bytes, out);
        }
        std::vector<uint8_t> transposed;
        const Status status = DsDecodePacketRle(src + 12, src_size - 12u, transposed);
        if (!status.ok()) return status;
        if (transposed.size() != expected) {
            return Status::Error(StatusCode::ParseError, "BCPK container: decoded size");
        }
        // The transposed stream holds a lane's bytes of every block in turn, so
        // putting the blocks back is reading it back the other way round.
        const size_t num_blocks = expected / block_bytes;
        out.resize(expected);
        for (size_t b = 0; b < num_blocks; ++b) {
            for (uint32_t lane = 0; lane < block_bytes; ++lane) {
                out[b * block_bytes + lane] = transposed[static_cast<size_t>(lane) * num_blocks + b];
            }
        }
        return Status::Ok();
    }
    uint32_t block_count = 0;
    if (!DsBcPackBlockCount(bc_format, destination_capacity, &block_count)) {
        return Status::Error(StatusCode::InvalidArgument, "BCPack: destination is not whole blocks");
    }
    return DsDecodeBcPack(bc_format, src, src_size, block_count, out);
}

// ---- the one entry point --------------------------------------------------

Status DsDecodeSource(
    DsCompression compression,
    uint8_t bc_format,
    const uint8_t* src,
    size_t src_size,
    size_t destination_capacity,
    std::vector<uint8_t>& out) {
    switch (compression) {
        case DsCompression::kNone:
            out.clear();
            if (src_size > 0 && !src) return Status::Error(StatusCode::InvalidArgument, "no source");
            if (src_size > kMaxDecodedBytes) {
                return Status::Error(StatusCode::InvalidArgument, "source past the ceiling");
            }
            if (src_size > 0) out.assign(src, src + src_size);
            return Status::Ok();
        case DsCompression::kZlib:
            return DsInflateZlib(src, src_size, out);
        case DsCompression::kGDeflate: {
            const Status tiled = DsDecodeGDeflate(src, src_size, out);
            if (tiled.ok()) return tiled;
            // A GDeflate request whose source is not in the tile framing is the
            // shim's own framed stream, which is what its compressor writes.
            if (tiled.code == StatusCode::ParseError && src && src_size >= 8) {
                const Status framed = DsDecodePacketRle(src, src_size, out);
                if (framed.ok()) return framed;
            }
            return tiled;
        }
        case DsCompression::kBcPack:
            // A BCPack stream carries no block count: the destination states
            // it, and a destination that is not a whole number of blocks is
            // refused rather than truncated. The decode goes through the
            // disk cache, which is off unless a directory names it.
            return BcPackDecodeCache::Shared().Decode(bc_format, src, src_size,
                                                      destination_capacity, out);
        case DsCompression::kLzRle:
            return DsDecodePacketRle(src, src_size, out);
    }
    return Status::Error(StatusCode::InvalidArgument, "unknown compression");
}

// ---------------------------------------------------------------------------
// Decoded BCPack disk cache (stage F51)
// ---------------------------------------------------------------------------

namespace {

// "BWBKPKC1": eight bytes, so a file of another format is refused by its first
// eight bytes alone.
constexpr uint8_t kBcPackCacheMagic[8] = {'B', 'W', 'B', 'K', 'P', 'K', 'C', '1'};

uint64_t FoldChecksum(uint64_t h, uint64_t value) {
    h ^= value;
    h *= kDsCacheFnvPrime;
    return h;
}

std::string CacheDirectoryFromEnvironment() {
    const char* value = std::getenv(BcPackDecodeCache::kDirectoryVariable);
    if (!value || value[0] == '\0') return std::string();
    return std::string(value);
}

bool EndsWithEntrySuffix(const std::string& name) {
    const size_t suffix = std::strlen(BcPackDecodeCache::kEntrySuffix);
    if (name.size() <= suffix) return false;
    return name.compare(name.size() - suffix, suffix, BcPackDecodeCache::kEntrySuffix) == 0;
}

// A replace a crash cannot leave half done: the entry is written to a temporary
// name in the same directory and replaced under one call, so a reader sees the
// old entry or the new one and never a torn one.
bool ReplaceFileAtomically(const std::string& temp_path, const std::string& final_path) {
    return blackwall::ReplaceFileWithRetry(temp_path, final_path).ok;
}

// A per-process counter, so two stores of the same entry from two threads cannot
// pick the same temporary name.
// Issue #404: a 16-way sharded index gives every temp file a unique name
// without a shared atomic. It replaces the single process-wide counter.
ShardedIndex g_bcpack_cache_temp_counter;

bool WriteWholeFile(const std::string& path, const void* head, size_t head_bytes,
                    const void* payload, size_t payload_bytes) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) return false;
    bool ok = true;
    if (head_bytes != 0) ok = ok && std::fwrite(head, 1, head_bytes, file) == head_bytes;
    if (payload_bytes != 0) ok = ok && std::fwrite(payload, 1, payload_bytes, file) == payload_bytes;
    if (std::fflush(file) != 0) ok = false;
    if (std::fclose(file) != 0) ok = false;
    return ok;
}

}  // namespace

uint64_t DsCacheChecksum(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = kDsCacheFnvOffsetBasis;
    if (bytes == nullptr) return h;
    for (size_t i = 0; i < size; ++i) h = FoldChecksum(h, bytes[i]);
    return h;
}

BcPackDecodeCache& BcPackDecodeCache::Shared() {
    static BcPackDecodeCache cache;
    return cache;
}

void BcPackDecodeCache::SetDirectory(std::string directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    directory_ = std::move(directory);
    directory_resolved_ = true;
}

std::string BcPackDecodeCache::Directory() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!directory_resolved_) {
        directory_ = CacheDirectoryFromEnvironment();
        directory_resolved_ = true;
    }
    return directory_;
}

uint64_t BcPackDecodeCache::KeyFor(uint8_t bc_format, const void* src, size_t src_size,
                                   size_t destination_capacity) const {
    // The decode is a function of the three, so all three are in the key: the
    // source's own bytes, the BC number and the room the destination has (which
    // is what states the block count of a raw stream).
    uint64_t h = kDsCacheFnvOffsetBasis;
    h = FoldChecksum(h, kFormatVersion);
    h = FoldChecksum(h, bc_format);
    h = FoldChecksum(h, static_cast<uint64_t>(destination_capacity));
    h = FoldChecksum(h, static_cast<uint64_t>(src_size));
    const auto* bytes = static_cast<const uint8_t*>(src);
    for (size_t i = 0; bytes != nullptr && i < src_size; ++i) h = FoldChecksum(h, bytes[i]);
    // Spread the result so a change in one part cannot cancel a change in another.
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return h;
}

std::string BcPackDecodeCache::EntryPath(uint64_t key) {
    const std::string directory = Directory();
    if (directory.empty()) return std::string();
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx%s", static_cast<unsigned long long>(key),
                  kEntrySuffix);
    return (std::filesystem::path(directory) / text).string();
}

BcPackDecodeCache::Read BcPackDecodeCache::ReadEntry(const std::string& path, uint64_t key,
                                                     uint8_t bc_format, size_t capacity,
                                                     std::vector<uint8_t>& out) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return Read::kMiss;
    BcPackCacheEntryHeader header{};
    const size_t head_read = std::fread(&header, 1, sizeof(header), file);
    if (head_read != sizeof(header)) {
        std::fclose(file);
        return Read::kCorrupt;
    }
    bool ok = std::memcmp(header.magic, kBcPackCacheMagic, sizeof(kBcPackCacheMagic)) == 0;
    ok = ok && header.format_version == kFormatVersion;
    ok = ok && header.header_bytes == sizeof(BcPackCacheEntryHeader);
    if (ok) {
        BcPackCacheEntryHeader checksummed = header;
        checksummed.header_checksum = 0;
        ok = DsCacheChecksum(&checksummed, sizeof(checksummed)) == header.header_checksum;
    }
    // The key is repeated in the entry beside the three inputs it was made from,
    // so a file written for another source, another format or another capacity is
    // refused even when it is otherwise intact.
    ok = ok && header.key == key;
    ok = ok && header.bc_format == bc_format;
    ok = ok && header.destination_capacity == capacity;
    uint32_t block_bytes = 0;
    ok = ok && DsBcPackBlockBytes(bc_format, &block_bytes);
    // A length word past the ceiling is refused before anything is sized from it,
    // and the file has to hold exactly the header and that many payload bytes: a
    // truncated file and a file with anything appended are both refused.
    ok = ok && header.payload_bytes <= kMaxEntryBytes;
    ok = ok && header.payload_bytes <= capacity;
    ok = ok && (block_bytes == 0 || header.payload_bytes % block_bytes == 0);
    if (ok) {
        std::error_code ec;
        const auto file_bytes = std::filesystem::file_size(path, ec);
        ok = !ec && static_cast<uint64_t>(file_bytes) ==
                         static_cast<uint64_t>(sizeof(BcPackCacheEntryHeader)) +
                             header.payload_bytes;
    }
    if (!ok) {
        std::fclose(file);
        return Read::kCorrupt;
    }
    std::vector<uint8_t> payload(static_cast<size_t>(header.payload_bytes));
    const size_t got = payload.empty() ? 0 : std::fread(payload.data(), 1, payload.size(), file);
    std::fclose(file);
    if (got != payload.size()) return Read::kCorrupt;
    if (DsCacheChecksum(payload.data(), payload.size()) != header.payload_checksum) {
        return Read::kCorrupt;
    }
    out = std::move(payload);
    return Read::kHit;
}

bool BcPackDecodeCache::StoreEntry(const std::string& path, uint64_t key, uint8_t bc_format,
                                   size_t capacity, const std::vector<uint8_t>& payload) {
    if (payload.size() > kMaxEntryBytes) return false;
    BcPackCacheEntryHeader header{};
    std::memcpy(header.magic, kBcPackCacheMagic, sizeof(kBcPackCacheMagic));
    header.format_version = static_cast<uint32_t>(kFormatVersion);
    header.header_bytes = sizeof(BcPackCacheEntryHeader);
    header.key = key;
    header.bc_format = bc_format;
    header.destination_capacity = capacity;
    header.payload_bytes = payload.size();
    header.payload_checksum = DsCacheChecksum(payload.data(), payload.size());
    header.header_checksum = 0;
    header.header_checksum = DsCacheChecksum(&header, sizeof(header));

    const std::filesystem::path final_path(path);
    char text[64] = {};
    std::snprintf(text, sizeof(text), "tmp-%016llx%s",
                  static_cast<unsigned long long>(
                      g_bcpack_cache_temp_counter.Next(ShardHint())),
                  kEntrySuffix);
    const std::string temp_path = (final_path.parent_path() / text).string();
    if (!WriteWholeFile(temp_path, &header, sizeof(header), payload.data(), payload.size())) {
        std::remove(temp_path.c_str());
        return false;
    }
    if (!ReplaceFileAtomically(temp_path, path)) {
        std::remove(temp_path.c_str());
        return false;
    }
    return true;
}

Status BcPackDecodeCache::Decode(uint8_t bc_format, const void* src, size_t src_size,
                                 size_t destination_capacity, std::vector<uint8_t>& out) {
    const std::string directory = Directory();
    if (directory.empty()) {
        // Off: the request is decoded exactly as the decoder decodes it.
        return DsDecodeBcPackSource(bc_format, static_cast<const uint8_t*>(src), src_size,
                                   destination_capacity, out);
    }
    const uint64_t key = KeyFor(bc_format, src, src_size, destination_capacity);
    const std::string path = EntryPath(key);
    const Read read = path.empty() ? Read::kMiss : ReadEntry(path, key, bc_format, destination_capacity, out);
    if (read == Read::kHit) {
        hits_.Increment();
        return Status::Ok();
    }
    if (read == Read::kCorrupt) {
        // A refused entry is deleted and healed by the decode below: the source
        // is still the authority on what the blocks are.
        std::remove(path.c_str());
        corrupt_rejections_.Increment();
    }
    Status status = DsDecodeBcPackSource(bc_format, static_cast<const uint8_t*>(src), src_size,
                                         destination_capacity, out);
    misses_.Increment();
    if (!status.ok()) return status;
    if (!path.empty() && StoreEntry(path, key, bc_format, destination_capacity, out)) {
        stores_.Increment();
        bytes_written_.Add(out.size());
    } else if (!path.empty()) {
        write_failures_.Increment();
    }
    return status;
}

BcPackCacheStats BcPackDecodeCache::Stats() {
    BcPackCacheStats stats;
    stats.hits = hits_.Value();
    stats.misses = misses_.Value();
    stats.stores = stores_.Value();
    stats.corrupt_rejections = corrupt_rejections_.Value();
    stats.write_failures = write_failures_.Value();
    stats.bytes_written = bytes_written_.Value();
    return stats;
}

void BcPackDecodeCache::ResetStats() {
    hits_.Reset();
    misses_.Reset();
    stores_.Reset();
    corrupt_rejections_.Reset();
    write_failures_.Reset();
    bytes_written_.Reset();
}

void BcPackDecodeCache::Clear() {
    const std::string directory = Directory();
    if (directory.empty()) return;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (!EndsWithEntrySuffix(name)) continue;
        std::filesystem::remove(entry.path(), ec);
    }
}

}  // namespace blackwall::io
