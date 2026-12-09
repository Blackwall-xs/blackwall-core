// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_native.h"

#include <algorithm>
#include <cstring>

namespace blackwall::rdna2 {

namespace {

uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t ReadU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint64_t ReadU64(const uint8_t* p) {
    return static_cast<uint64_t>(ReadU32(p)) |
           (static_cast<uint64_t>(ReadU32(p + 4)) << 32);
}

struct BitStream {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t byte_pos = 0;
    uint64_t bit_buf = 0;
    int bit_count = 0;

    void Ensure(int n) {
        while (bit_count < n && byte_pos < size) {
            bit_buf |= static_cast<uint64_t>(data[byte_pos++]) << bit_count;
            bit_count += 8;
        }
    }

    bool ReadBits(int n, uint32_t& out) {
        Ensure(n);
        if (bit_count < n) return false;
        out = static_cast<uint32_t>(bit_buf & ((1ULL << n) - 1ULL));
        bit_buf >>= n;
        bit_count -= n;
        return true;
    }

    void AlignToByte() {
        const int discard = bit_count & 7;
        bit_buf >>= discard;
        bit_count -= discard;
    }

    bool ReadAlignedU16(uint16_t& out) {
        AlignToByte();
        while (bit_count >= 8) {
            bit_count -= 8;
            byte_pos--;
        }
        bit_buf = 0;
        bit_count = 0;
        if (byte_pos + 2 > size) return false;
        out = ReadU16(data + byte_pos);
        byte_pos += 2;
        return true;
    }

    bool ReadAlignedBytes(uint8_t* dst, size_t n) {
        if (byte_pos + n > size) return false;
        std::memcpy(dst, data + byte_pos, n);
        byte_pos += n;
        return true;
    }
};

struct HuffTree {
    static constexpr int kMaxBits = 15;
    static constexpr int kMaxSyms = 320;
    uint16_t count[kMaxBits + 1]{};
    uint16_t symbol[kMaxSyms]{};

    bool Build(const uint8_t* lengths, int num_syms) {
        if (num_syms > kMaxSyms) return false;
        std::memset(count, 0, sizeof(count));
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] > kMaxBits) return false;
            count[lengths[i]]++;
        }
        if (count[0] == num_syms) return true;

        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return false;
        }

        uint16_t offs[kMaxBits + 1]{};
        for (int len = 1; len < kMaxBits; ++len) {
            offs[len + 1] = static_cast<uint16_t>(offs[len] + count[len]);
        }
        for (int sym = 0; sym < num_syms; ++sym) {
            if (lengths[sym] != 0) {
                symbol[offs[lengths[sym]]++] = static_cast<uint16_t>(sym);
            }
        }
        return true;
    }

    bool Decode(BitStream& bs, int& out_sym) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t b = 0;
            if (!bs.ReadBits(1, b)) return false;
            code |= static_cast<int>(b);
            const int c = count[len];
            if (code - c < first) {
                out_sym = symbol[index + (code - first)];
                return true;
            }
            index += c;
            first += c;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
};

Status InflateDeflateStream(
    const uint8_t* src,
    size_t src_size,
    size_t expected_size,
    std::vector<uint8_t>& out) {
    out.clear();
    if (expected_size > 0) out.reserve(expected_size);

    static constexpr uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr uint8_t kCodeOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    BitStream bs{src, src_size, 0, 0, 0};
    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!bs.ReadBits(1, bfinal) || !bs.ReadBits(2, btype)) {
            return Status::Error(StatusCode::ShaderError, "Truncated DEFLATE block header");
        }
        if (btype == 0) {
            uint16_t len = 0;
            uint16_t nlen = 0;
            if (!bs.ReadAlignedU16(len) || !bs.ReadAlignedU16(nlen) ||
                static_cast<uint16_t>(len ^ 0xFFFFu) != nlen) {
                return Status::Error(StatusCode::ShaderError, "Invalid stored DEFLATE block");
            }
            const size_t old = out.size();
            out.resize(old + len);
            if (!bs.ReadAlignedBytes(out.data() + old, len)) {
                return Status::Error(StatusCode::ShaderError, "Truncated stored DEFLATE payload");
            }
            continue;
        }
        if (btype == 3) {
            return Status::Error(StatusCode::ShaderError, "Reserved DEFLATE block type 3");
        }

        HuffTree litlen_tree{};
        HuffTree dist_tree{};
        if (btype == 1) {
            uint8_t ll[288]{};
            for (int i = 0; i <= 143; ++i) ll[i] = 8;
            for (int i = 144; i <= 255; ++i) ll[i] = 9;
            for (int i = 256; i <= 279; ++i) ll[i] = 7;
            for (int i = 280; i <= 287; ++i) ll[i] = 8;
            uint8_t dl[32]{};
            std::fill(std::begin(dl), std::end(dl), uint8_t{5});
            if (!litlen_tree.Build(ll, 288) || !dist_tree.Build(dl, 32)) {
                return Status::Error(StatusCode::ShaderError, "Failed to build fixed Huffman tables");
            }
        } else {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!bs.ReadBits(5, hlit) || !bs.ReadBits(5, hdist) || !bs.ReadBits(4, hclen)) {
                return Status::Error(StatusCode::ShaderError, "Truncated dynamic Huffman header");
            }
            hlit += 257;
            hdist += 1;
            hclen += 4;
            if (hlit > 286 || hdist > 30) {
                return Status::Error(StatusCode::ShaderError, "Invalid dynamic Huffman table counts");
            }
            uint8_t cl[19]{};
            for (uint32_t i = 0; i < hclen; ++i) {
                uint32_t v = 0;
                if (!bs.ReadBits(3, v)) {
                    return Status::Error(StatusCode::ShaderError, "Truncated code-length table");
                }
                cl[kCodeOrder[i]] = static_cast<uint8_t>(v);
            }
            HuffTree cl_tree{};
            if (!cl_tree.Build(cl, 19)) {
                return Status::Error(StatusCode::ShaderError, "Invalid code-length Huffman tree");
            }
            uint8_t lengths[320]{};
            const uint32_t total = hlit + hdist;
            uint32_t idx = 0;
            while (idx < total) {
                int sym = 0;
                if (!cl_tree.Decode(bs, sym)) {
                    return Status::Error(StatusCode::ShaderError, "Failed decoding Huffman lengths");
                }
                if (sym < 16) {
                    lengths[idx++] = static_cast<uint8_t>(sym);
                } else {
                    uint32_t rep = 0;
                    uint8_t val = 0;
                    if (sym == 16) {
                        if (idx == 0 || !bs.ReadBits(2, rep)) {
                            return Status::Error(StatusCode::ShaderError, "Invalid Huffman repeat");
                        }
                        rep += 3;
                        val = lengths[idx - 1];
                    } else if (sym == 17) {
                        if (!bs.ReadBits(3, rep)) {
                            return Status::Error(StatusCode::ShaderError, "Invalid Huffman zero-repeat");
                        }
                        rep += 3;
                    } else {
                        if (!bs.ReadBits(7, rep)) {
                            return Status::Error(StatusCode::ShaderError, "Invalid Huffman long zero-repeat");
                        }
                        rep += 11;
                    }
                    if (idx + rep > total) {
                        return Status::Error(StatusCode::ShaderError, "Huffman lengths overflow table");
                    }
                    for (uint32_t r = 0; r < rep; ++r) {
                        lengths[idx++] = val;
                    }
                }
            }
            if (!litlen_tree.Build(lengths, static_cast<int>(hlit)) ||
                !dist_tree.Build(lengths + hlit, static_cast<int>(hdist))) {
                return Status::Error(StatusCode::ShaderError, "Invalid dynamic Huffman trees");
            }
        }

        while (true) {
            int sym = 0;
            if (!litlen_tree.Decode(bs, sym)) {
                return Status::Error(StatusCode::ShaderError, "Truncated DEFLATE symbol stream");
            }
            if (sym < 256) {
                out.push_back(static_cast<uint8_t>(sym));
            } else if (sym == 256) {
                break;
            } else {
                const int lidx = sym - 257;
                if (lidx < 0 || lidx >= 29) {
                    return Status::Error(StatusCode::ShaderError, "Invalid DEFLATE length symbol");
                }
                uint32_t extra = 0;
                if (kLenExtra[lidx] > 0 && !bs.ReadBits(kLenExtra[lidx], extra)) {
                    return Status::Error(StatusCode::ShaderError, "Truncated DEFLATE length extra bits");
                }
                const uint32_t match_len = kLenBase[lidx] + extra;

                int dsym = 0;
                if (!dist_tree.Decode(bs, dsym) || dsym < 0 || dsym >= 30) {
                    return Status::Error(StatusCode::ShaderError, "Invalid DEFLATE distance symbol");
                }
                uint32_t dextra = 0;
                if (kDistExtra[dsym] > 0 && !bs.ReadBits(kDistExtra[dsym], dextra)) {
                    return Status::Error(StatusCode::ShaderError, "Truncated DEFLATE distance extra bits");
                }
                const uint32_t dist = kDistBase[dsym] + dextra;
                if (dist == 0 || dist > out.size()) {
                    return Status::Error(StatusCode::ShaderError, "DEFLATE back-reference out of bounds");
                }
                for (uint32_t k = 0; k < match_len; ++k) {
                    out.push_back(out[out.size() - dist]);
                }
            }
        }
    } while (!bfinal);

    if (expected_size > 0 && out.size() != expected_size) {
        return Status::Error(StatusCode::ShaderError, "Inflated size mismatch");
    }
    return Status::Ok();
}

Status ParseFssm(const uint8_t* blob, size_t size, std::vector<NativeProgram>& out_programs) {
    if (size < 0x10u || std::memcmp(blob, "FSSM", 4) != 0) {
        return Status::Error(StatusCode::ShaderError, "Invalid FSSM header");
    }
    const uint32_t version = ReadU32(blob + 4);
    if (version != 0x101u) {
        return Status::Error(StatusCode::ShaderError, "Unsupported FSSM version");
    }
    const uint64_t payload_size = ReadU64(blob + 8);
    if (0x10ull + payload_size > size) {
        return Status::Error(StatusCode::ShaderError, "FSSM payload out of bounds");
    }
    const uint8_t* payload = blob + 0x10;
    const size_t psize = static_cast<size_t>(payload_size);
    if (psize < 0x68u) {
        return Status::Error(StatusCode::ShaderError, "FSSM payload too small");
    }

    struct Slot {
        HwStage stage;
        size_t offset;
    };
    static constexpr Slot kSlots[9] = {
        {HwStage::Ls, 0x08}, {HwStage::Hs, 0x10}, {HwStage::Es, 0x18}, {HwStage::Gs, 0x20},
        {HwStage::Vs, 0x28}, {HwStage::Ps, 0x30}, {HwStage::Ms, 0x48}, {HwStage::As, 0x50},
        {HwStage::Cs, 0x60},
    };
    static constexpr uint64_t kAbsent = 0xDEADBEEFDEADBEEFULL;

    for (const auto& s : kSlots) {
        const uint64_t rec_off = ReadU64(payload + s.offset);
        if (rec_off == kAbsent || rec_off == 0) continue;
        if (rec_off + 0x54ull > psize) {
            return Status::Error(StatusCode::ShaderError, "FSSM stage record out of bounds");
        }
        const uint8_t* rec = payload + rec_off;
        const uint64_t code_off = ReadU64(rec + 0x00);
        const uint64_t code_size = ReadU64(rec + 0x08);
        if (code_off + code_size > psize) {
            return Status::Error(StatusCode::ShaderError, "FSSM code range out of bounds");
        }
        const uint32_t flags = ReadU32(rec + 0x14);
        const uint64_t layout_off = ReadU64(rec + 0x28);
        const uint64_t used_off = ReadU64(rec + 0x30);
        const uint32_t layout_count = ReadU32(rec + 0x38);
        const uint32_t used_count = ReadU32(rec + 0x3C);
        const uint32_t lds_bytes = ReadU32(rec + 0x4C);
        const uint32_t regs = ReadU32(rec + 0x50);

        NativeProgram prog{};
        prog.stage = s.stage;
        prog.wave64 = (flags & (1u << 5)) == 0u;
        prog.vgprs = static_cast<uint16_t>(regs & 0x3FFu);
        prog.sgprs = static_cast<uint16_t>((regs >> 20) & 0xFFu);
        prog.lds_bytes = lds_bytes;
        prog.code.assign(payload + code_off, payload + code_off + code_size);

        if (layout_count > 0) {
            if (layout_off + static_cast<uint64_t>(layout_count) * 20ull > psize) {
                return Status::Error(StatusCode::ShaderError, "FSSM layout table out of bounds");
            }
            prog.layout.reserve(layout_count);
            for (uint32_t i = 0; i < layout_count; ++i) {
                const uint8_t* e = payload + layout_off + static_cast<size_t>(i) * 20u;
                RootLayoutEntry rl{};
                rl.root_type = ReadU32(e + 0);
                rl.table_offset = ReadU32(e + 4);
                rl.user_sgprs = ReadU32(e + 8);
                rl.base_register = ReadU32(e + 12);
                rl.first_user_data_dword = e[16];
                rl.root_slot = e[17];
                rl.register_space = e[18];
                prog.layout.push_back(rl);
            }
        }

        if (used_count > 0) {
            if (used_off + static_cast<uint64_t>(used_count) * 20ull > psize) {
                return Status::Error(StatusCode::ShaderError, "FSSM used-resource table out of bounds");
            }
            prog.used.reserve(used_count);
            for (uint32_t i = 0; i < used_count; ++i) {
                const uint8_t* e = payload + used_off + static_cast<size_t>(i) * 20u;
                UsedResourceEntry ur{};
                ur.resource_type = e[0];
                ur.root_type = e[1];
                ur.table_offset = ReadU32(e + 4);
                ur.lower_bound = ReadU32(e + 8);
                ur.stride = ReadU32(e + 12);
                ur.descriptor_dwords = e[16];
                ur.first_user_data_dword = e[17];
                ur.root_slot = e[18];
                // The record's remaining tail: the typed view's element type
                // and component count and the range's register space.
                ur.value_type = e[2];
                ur.components = e[3];
                ur.register_space = e[19];
                prog.used.push_back(ur);
            }
        }

        if (s.stage == HwStage::Cs && rec_off + 0x54ull + 0x34ull <= psize) {
            const uint8_t* e = rec + 0x54;
            prog.threads[0] = ReadU32(e + 0x28);
            prog.threads[1] = ReadU32(e + 0x2C);
            prog.threads[2] = ReadU32(e + 0x30);
        }
        // An amplification record carries its group size in the same trailing
        // block a compute record does, and the payload size one dword after
        // the third count.  A record that does not reach that far keeps the
        // single-lane group and the empty payload.
        if (s.stage == HwStage::As && rec_off + 0x54ull + 0x38ull <= psize) {
            const uint8_t* e = rec + 0x54;
            prog.threads[0] = ReadU32(e + 0x28);
            prog.threads[1] = ReadU32(e + 0x2C);
            prog.threads[2] = ReadU32(e + 0x30);
            prog.as_payload_bytes = ReadU32(e + 0x34);
        }

        out_programs.push_back(std::move(prog));
    }
    return Status::Ok();
}

Status ParseFspx(const uint8_t* part, size_t size, std::vector<NativeProgram>& out_programs) {
    if (size < 16u || std::memcmp(part, "FSPX", 4) != 0) {
        return Status::Error(StatusCode::ShaderError, "Invalid FSPX header");
    }
    const uint32_t entry_count = ReadU32(part + 8);
    if (entry_count > 64u || 16ull + static_cast<size_t>(entry_count) * 16ull > size) {
        return Status::Error(StatusCode::ShaderError, "Invalid FSPX entry table");
    }
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    for (uint32_t i = 0; i < entry_count; ++i) {
        const uint8_t* e = part + 16u + static_cast<size_t>(i) * 16u;
        const uint32_t kind = ReadU32(e + 0);
        const uint32_t off = ReadU32(e + 4);
        const uint32_t sz = ReadU32(e + 8);
        if (static_cast<uint64_t>(off) + sz > size) {
            return Status::Error(StatusCode::ShaderError, "FSPX entry out of bounds");
        }
        if (kind == 0u && sz >= 0x1Cu) {
            const uint8_t* r = part + off;
            prog.threads[0] = ReadU16(r + 0x0C);
            prog.threads[1] = ReadU16(r + 0x0E);
            prog.threads[2] = ReadU16(r + 0x10);
            const uint16_t flags = ReadU16(r + 0x12);
            prog.wave64 = (flags & (1u << 4)) == 0u;
        } else if (kind == 6u) {
            prog.code.assign(part + off, part + off + sz);
        }
    }
    if (prog.code.empty()) {
        return Status::Error(StatusCode::ShaderError, "FSPX container has no code section");
    }
    out_programs.push_back(std::move(prog));
    return Status::Ok();
}

}  // namespace

// Stage F26: the two questions a DXR export's signature answers.  A miss and a
// closest-hit or any-hit export are handed the ray payload (`inout`), and only
// the two hit kinds are handed the intersection attributes too; a ray
// generation, intersection and callable export take neither.
bool DxrExportTakesPayload(DxrExportKind kind) {
    switch (kind) {
        case DxrExportKind::kMiss:
        case DxrExportKind::kAnyHit:
        case DxrExportKind::kClosestHit: return true;
        default: return false;
    }
}

bool DxrExportTakesAttributes(DxrExportKind kind) {
    switch (kind) {
        case DxrExportKind::kAnyHit:
        case DxrExportKind::kClosestHit: return true;
        default: return false;
    }
}

Status InflateZlib(
    const uint8_t* src,
    size_t src_size,
    size_t expected_size,
    std::vector<uint8_t>& out) {
    out.clear();
    if (!src || src_size < 6) {
        return Status::Error(StatusCode::ShaderError, "Zlib stream too small");
    }
    const uint8_t cmf = src[0];
    const uint8_t flg = src[1];
    if ((cmf & 0x0Fu) != 8u || (((static_cast<uint16_t>(cmf) << 8) | flg) % 31u) != 0u) {
        return Status::Error(StatusCode::ShaderError, "Invalid zlib header");
    }
    if ((flg & 0x20u) != 0u) {
        return Status::Error(StatusCode::ShaderError, "Preset zlib dictionary not supported");
    }
    // Strip 2-byte zlib header and 4-byte Adler-32 trailer.
    return InflateDeflateStream(src + 2, src_size - 6, expected_size, out);
}

Status ExtractNativePrograms(
    const uint8_t* part,
    size_t size,
    std::vector<NativeProgram>& out_programs) {
    out_programs.clear();
    if (!part || size < 16u) {
        return Status::Error(StatusCode::ShaderError, "Native shader part too small");
    }
    if (std::memcmp(part, "FSPX", 4) == 0) {
        return ParseFspx(part, size, out_programs);
    }
    if (size < 0x24u || std::memcmp(part + 0x18, "XDAT", 4) != 0) {
        return Status::Ok();
    }
    const uint32_t count = ReadU32(part + 0x1C);
    if (count > 64u || 0x24ull + static_cast<size_t>(count) * 12ull > size) {
        return Status::Error(StatusCode::ShaderError, "Invalid XDAT entry table");
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = part + 0x24u + static_cast<size_t>(i) * 12u;
        const uint32_t kind = ReadU32(e + 0);
        const uint32_t off = ReadU32(e + 4);
        const uint32_t sz = ReadU32(e + 8);
        if (kind != 0x0Cu && kind != 0x0Du) continue;
        if (static_cast<uint64_t>(off) + sz > size) {
            return Status::Error(StatusCode::ShaderError, "XDAT entry out of bounds");
        }
        const uint8_t* blob = part + off;
        if (kind == 0x0Cu) {
            Status st = ParseFssm(blob, sz, out_programs);
            if (!st.ok()) return st;
        } else {
            if (sz < 0x18u || std::memcmp(blob, "XBCH", 4) != 0) {
                return Status::Error(StatusCode::ShaderError, "Invalid XBCH header");
            }
            const uint32_t version = ReadU32(blob + 4);
            if (version != 3u) {
                return Status::Error(StatusCode::ShaderError, "Unsupported XBCH version");
            }
            const uint64_t packed_sz = ReadU64(blob + 8);
            const uint64_t unpacked_sz = ReadU64(blob + 16);
            if (0x18ull + packed_sz > sz) {
                return Status::Error(StatusCode::ShaderError, "XBCH packed stream out of bounds");
            }
            std::vector<uint8_t> unpacked;
            Status st = InflateZlib(
                blob + 0x18,
                static_cast<size_t>(packed_sz),
                static_cast<size_t>(unpacked_sz),
                unpacked);
            if (!st.ok()) return st;
            st = ParseFssm(unpacked.data(), unpacked.size(), out_programs);
            if (!st.ok()) return st;
        }
    }
    return Status::Ok();
}

}  // namespace blackwall::rdna2
