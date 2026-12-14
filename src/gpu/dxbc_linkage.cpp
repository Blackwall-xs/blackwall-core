// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #314: the VS-PS linkage repair. See include/blackwall/gpu/dxbc_linkage.h
// for the claim, the rule and the refusal conditions.
//
// Row layouts, read the way vkd3d's own container parser reads them
// (libs/vkd3d-shader/dxbc.c, shader_parse_signature at 91320c71):
//   ISGN/OSGN  24-byte rows: nameOffset, semanticIndex, sysval, componentType,
//              register, mask dword (byte 0 the mask, byte 1 the rw mask).
//   ISG1/OSG1  32-byte rows: the same, with a stream index ahead of the name
//              offset and a minimum-precision dword behind the mask dword.
// The name offset names a null-terminated string inside the part, relative to
// the part's first byte.

#include "blackwall/gpu/dxbc_linkage.h"

#include "blackwall/gpu/shader_ir.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

namespace blackwall::gpu {
namespace {

constexpr uint32_t kSfi0RequiresBarycentrics = 0x00020000u;

// The system values the rasterizer generates between a vertex and a pixel
// stage, per vkd3d-proton's generated-value list (libs/vkd3d/state.c:5118-5162
// at 91320c71): an input the host provides itself is never a linkage failure
// and is left alone. larp-amd's second implementation of the pre-flight skips
// the same values for a pixel stage (SV_PrimitiveID 7, SV_Barycentrics 23).
bool IsRasterizerGenerated(uint32_t sysval) {
    switch (sysval) {
        case 7:   // SV_PrimitiveID
        case 9:   // SV_IsFrontFace
        case 10:  // SV_SampleIndex
        case 23:  // SV_Barycentrics
        case 24:  // SV_ShadingRate
            return true;
        default:
            return false;
    }
}

uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void WriteU32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

char AsciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool NameEqualsIgnoreCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) return false;
    }
    return true;
}

struct ContainerPart {
    uint32_t offset = 0;  // of the part's FourCC, in container bytes
    char fourcc[5] = {};
    uint32_t size = 0;
};

// Walks a DXBC container's part table. A container that does not parse - wrong
// magic, a part that reaches past the buffer, a part count that cannot fit -
// is refused, never guessed at.
bool ParseDxbcParts(const std::vector<uint8_t>& container, std::vector<ContainerPart>* parts) {
    if (container.size() < 32u) return false;
    if (std::memcmp(container.data(), "DXBC", 4) != 0) return false;
    const uint32_t total_size = ReadU32(container.data() + 24);
    const uint32_t count = ReadU32(container.data() + 28);
    if (total_size != container.size()) return false;
    const size_t table_end = 32ull + static_cast<size_t>(count) * 4ull;
    if (count > 0x100u || table_end > container.size()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(container.data() + 32 + i * 4);
        // 64-bit arithmetic before anything is read at `off`: a part offset
        // near the top of the 32-bit range would wrap the uint32 sum and pass
        // a 32-bit check it must fail.
        if (static_cast<uint64_t>(off) + 8ull > total_size) return false;
        ContainerPart part;
        part.offset = off;
        std::memcpy(part.fourcc, container.data() + off, 4);
        part.fourcc[4] = '\0';
        part.size = ReadU32(container.data() + off + 4);
        if (static_cast<uint64_t>(off) + 8ull + part.size > total_size) return false;
        parts->push_back(part);
    }
    return true;
}

// Whether a signature tag carries a stream index and a minimum precision
// (the 32-byte row) or neither (the 24-byte row). vkd3d reads the stream for
// OSG5 and the 1.x tags, and the minimum precision for ISG1/OSG1/PSG1.
bool SignatureTagIsV1(const char* fourcc) {
    return std::memcmp(fourcc, "ISG1", 4) == 0 || std::memcmp(fourcc, "OSG1", 4) == 0 ||
           std::memcmp(fourcc, "PSG1", 4) == 0 || std::memcmp(fourcc, "OSG5", 4) == 0;
}

bool SignatureTagHasMinPrecision(const char* fourcc) {
    return std::memcmp(fourcc, "ISG1", 4) == 0 || std::memcmp(fourcc, "OSG1", 4) == 0 ||
           std::memcmp(fourcc, "PSG1", 4) == 0;
}

bool ParseSignaturePart(const std::vector<uint8_t>& container, const ContainerPart& part,
                        std::vector<DxbcSignatureRow>* rows) {
    const uint8_t* data = container.data() + part.offset + 8;
    const uint32_t size = part.size;
    if (size < 8u) return false;
    const uint32_t count = ReadU32(data);
    const uint32_t def_offset = ReadU32(data + 4);
    const bool v1 = SignatureTagIsV1(part.fourcc);
    const bool min_precision = SignatureTagHasMinPrecision(part.fourcc);
    const uint32_t row_stride = v1 ? 32u : 24u;
    if (count > 0x4000u) return false;
    if (static_cast<uint64_t>(def_offset) +
            static_cast<uint64_t>(count) * row_stride >
        size) {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* row = data + def_offset + static_cast<size_t>(i) * row_stride;
        const uint8_t* cursor = row;
        DxbcSignatureRow parsed;
        if (v1) {
            parsed.stream = ReadU32(cursor);
            cursor += 4;
        }
        const uint32_t name_offset = ReadU32(cursor);
        cursor += 4;
        parsed.semantic_index = ReadU32(cursor);
        cursor += 4;
        parsed.sysval = ReadU32(cursor);
        cursor += 4;
        parsed.component_type = ReadU32(cursor);
        cursor += 4;
        parsed.register_index = ReadU32(cursor);
        cursor += 4;
        const uint32_t mask_dword = ReadU32(cursor);
        parsed.mask = static_cast<uint8_t>(mask_dword & 0xFFu);
        parsed.rw_mask = static_cast<uint8_t>((mask_dword >> 8) & 0xFFu);
        cursor += 4;
        if (min_precision) {
            parsed.min_precision = ReadU32(cursor);
        }
        // The name sits inside the part; a row that names past it is refused,
        // not read into whatever follows.
        if (static_cast<uint64_t>(name_offset) >= size) return false;
        const uint8_t* name_begin = data + name_offset;
        const size_t name_room = size - name_offset;
        const void* nul = std::memchr(name_begin, 0, name_room);
        if (nul == nullptr) return false;
        parsed.name.assign(reinterpret_cast<const char*>(name_begin),
                           static_cast<size_t>(static_cast<const uint8_t*>(nul) - name_begin));
        rows->push_back(std::move(parsed));
    }
    return true;
}

// Rebuilds a signature part from explicit rows: the count and definition
// offset, one row per entry, then the name blob with shared names sharing one
// string, the shape dxc and this repo's own BuildSignaturePart both write.
std::vector<uint8_t> BuildSignaturePartFromRows(const std::vector<DxbcSignatureRow>& rows,
                                                bool v1, bool min_precision) {
    std::vector<uint8_t> out;
    auto push_u32 = [&out](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    push_u32(static_cast<uint32_t>(rows.size()));
    push_u32(8u);
    const uint32_t row_stride = v1 ? 32u : 24u;
    uint32_t next_name = 8u + row_stride * static_cast<uint32_t>(rows.size());
    // The validator rebuilds this part from the module's elements and
    // compares the bytes, so the name offsets are assigned the way its
    // writer does: in element order, one copy per arbitrary semantic and
    // one string per distinct name - and the rows then leave sorted by
    // stream, register and name offset.
    std::vector<uint32_t> name_offsets(rows.size(), 0u);
    for (size_t i = 0; i < rows.size(); ++i) {
        std::optional<size_t> shared;
        for (size_t j = 0; j < i; ++j) {
            if (rows[j].name == rows[i].name) {
                shared = j;
                break;
            }
        }
        if (shared.has_value()) {
            name_offsets[i] = name_offsets[*shared];
            continue;
        }
        name_offsets[i] = next_name;
        next_name += static_cast<uint32_t>(rows[i].name.size()) + 1u;
    }
    std::vector<size_t> order(rows.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (rows[a].stream != rows[b].stream) return rows[a].stream < rows[b].stream;
        if (rows[a].register_index != rows[b].register_index) {
            return rows[a].register_index < rows[b].register_index;
        }
        return name_offsets[a] < name_offsets[b];
    });
    for (size_t idx : order) {
        const DxbcSignatureRow& row = rows[idx];
        if (v1) push_u32(row.stream);
        push_u32(name_offsets[idx]);
        push_u32(row.semantic_index);
        push_u32(row.sysval);
        push_u32(row.component_type);
        push_u32(row.register_index);
        push_u32(static_cast<uint32_t>(row.mask) | (static_cast<uint32_t>(row.rw_mask) << 8));
        if (v1) push_u32(row.min_precision);
    }
    std::vector<size_t> blob(rows.size());
    for (size_t i = 0; i < blob.size(); ++i) blob[i] = i;
    std::stable_sort(blob.begin(), blob.end(), [&](size_t a, size_t b) {
        return name_offsets[a] < name_offsets[b];
    });
    uint32_t written_to = 0;
    bool first = true;
    for (size_t idx : blob) {
        if (!first && name_offsets[idx] == written_to) continue;
        written_to = name_offsets[idx];
        first = false;
        out.insert(out.end(), rows[idx].name.begin(), rows[idx].name.end());
        out.push_back(0u);
    }
    while ((out.size() % 4u) != 0u) out.push_back(0u);
    return out;
}

// The DXBC modified-MD5 digest over bytes [20..size), the recipe scarlett-layer
// states (src/shims/d3d12_xs/shader_stripper.hpp:81-114 at 0e436b3). This
// repo's ComputeDxbcHash is the same digest; it is static inside
// dxil_bitcode.cpp, so the MD5 rounds are carried here rather than widening
// that header. One block-compression step, then the padded tail.
void Md5Compress(uint32_t state[4], const uint8_t block[64]);

void Md5Compress(uint32_t state[4], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au,
        0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u,
        0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
        0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
        0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u,
        0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
    static const uint32_t kShifts[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) {
        m[i] = ReadU32(block + 4 * i);
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f, g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) & 15u;
        } else {
            f = c ^ (b | ~d);
            g = (7u * i) & 15u;
        }
        const uint32_t tmp = d;
        d = c;
        c = b;
        const uint32_t sum = a + f + k[i] + m[g];
        b = b + ((sum << kShifts[i]) | (sum >> (32u - kShifts[i])));
        a = tmp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void ComputeDxbcDigest(const uint8_t* payload, size_t len, uint8_t out_digest[16]) {
    uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    const size_t full_blocks = len / 64u;
    for (size_t i = 0; i < full_blocks; ++i) {
        Md5Compress(state, payload + i * 64u);
    }
    const size_t rem = len % 64u;
    const uint8_t* tail = payload + full_blocks * 64u;
    const uint32_t num_bits = static_cast<uint32_t>(len) * 8u;
    const uint32_t tail_tag = (static_cast<uint32_t>(len) << 1u) | 1u;
    uint8_t pad[64] = {};
    if (rem >= 56u) {
        std::memcpy(pad, tail, rem);
        pad[rem] = 0x80u;
        Md5Compress(state, pad);
        std::memset(pad, 0, sizeof(pad));
        std::memcpy(pad, &num_bits, sizeof(num_bits));
        std::memcpy(pad + 60, &tail_tag, sizeof(tail_tag));
        Md5Compress(state, pad);
    } else {
        std::memcpy(pad, &num_bits, sizeof(num_bits));
        if (rem > 0u) {
            std::memcpy(pad + 4, tail, rem);
        }
        pad[4 + rem] = 0x80u;
        std::memcpy(pad + 60, &tail_tag, sizeof(tail_tag));
        Md5Compress(state, pad);
    }
    for (int i = 0; i < 4; ++i) {
        out_digest[4 * i + 0] = static_cast<uint8_t>(state[i] & 0xFFu);
        out_digest[4 * i + 1] = static_cast<uint8_t>((state[i] >> 8) & 0xFFu);
        out_digest[4 * i + 2] = static_cast<uint8_t>((state[i] >> 16) & 0xFFu);
        out_digest[4 * i + 3] = static_cast<uint8_t>((state[i] >> 24) & 0xFFu);
    }
}

// Re-emits a container from its parts with a rebuilt offset table and a
// recomputed digest. Each part's payload is copied either from `source` (the
// original container, at the part's own offset) or, for the one part named by
// `replaced_index`, from `replacement` - which carries the payload only, not
// the FourCC header. `parts` may hold one part absent from `source` (an added
// signature), whose payload is `replacement`. Parts keep their order; the
// cursor is 4-byte aligned the way scarlett-layer's stripper aligns it.
std::vector<uint8_t> RebuildContainer(const std::vector<uint8_t>& source,
                                      const std::vector<ContainerPart>& parts,
                                      int replaced_index,
                                      const std::vector<uint8_t>& replacement) {
    const size_t table = 32u + parts.size() * 4u;
    size_t total = table;
    for (size_t i = 0; i < parts.size(); ++i) {
        const size_t payload_size =
            static_cast<size_t>(i) == static_cast<size_t>(replaced_index)
                ? replacement.size()
                : parts[i].size;
        total += 8ull + payload_size;
        total = (total + 3u) & ~static_cast<size_t>(3u);
    }
    std::vector<uint8_t> out(total, 0u);
    std::memcpy(out.data(), source.data(), 24u);  // magic, digest placeholder, version
    WriteU32(out.data() + 24, static_cast<uint32_t>(total));
    WriteU32(out.data() + 28, static_cast<uint32_t>(parts.size()));
    size_t cursor = table;
    for (size_t i = 0; i < parts.size(); ++i) {
        const size_t payload_size =
            static_cast<size_t>(i) == static_cast<size_t>(replaced_index)
                ? replacement.size()
                : parts[i].size;
        WriteU32(out.data() + 32 + i * 4, static_cast<uint32_t>(cursor));
        std::memcpy(out.data() + cursor, parts[i].fourcc, 4u);
        WriteU32(out.data() + cursor + 4, static_cast<uint32_t>(payload_size));
        if (static_cast<size_t>(i) == static_cast<size_t>(replaced_index)) {
            std::memcpy(out.data() + cursor + 8, replacement.data(), replacement.size());
        } else {
            std::memcpy(out.data() + cursor + 8, source.data() + parts[i].offset + 8,
                        parts[i].size);
        }
        cursor += 8ull + payload_size;
        cursor = (cursor + 3u) & ~static_cast<size_t>(3u);
    }
    uint8_t digest[16] = {};
    ComputeDxbcDigest(out.data() + 20, out.size() - 20u, digest);
    std::memcpy(out.data() + 4, digest, 16u);
    return out;
}

int FindPart(const std::vector<ContainerPart>& parts, const char* fourcc) {
    for (size_t i = 0; i < parts.size(); ++i) {
        if (std::memcmp(parts[i].fourcc, fourcc, 4) == 0) return static_cast<int>(i);
    }
    return -1;
}

// The shared walk: parse both sides, check coverage, decide. Returns an error
// string on a refusal, empty when the walk produced a decision.
struct CoverageDecision {
    bool parse_ok = false;
    bool coverage_complete = false;
    bool barycentrics_required = false;
    bool vs_has_osg = false;
    bool ps_signature_parsed = false;
    bool vs_signature_parsed = false;
    std::vector<DxbcSignatureRow> vs_rows;
    std::vector<DxbcSignatureRow> ps_rows;
    std::vector<DxbcSignatureRow> missing_rows;
    std::string refusal_reason;
    std::string first_uncovered;
    uint32_t uncovered = 0;
};

CoverageDecision DecideCoverage(const std::vector<uint8_t>& vs_container,
                                const std::vector<uint8_t>& ps_container) {
    CoverageDecision decision;
    std::vector<ContainerPart> vs_parts;
    std::vector<ContainerPart> ps_parts;
    if (!ParseDxbcParts(vs_container, &vs_parts) || !ParseDxbcParts(ps_container, &ps_parts)) {
        decision.refusal_reason = "container does not parse as DXBC";
        return decision;
    }
    const int vs_osg = FindPart(vs_parts, "OSG1") >= 0
                           ? FindPart(vs_parts, "OSG1")
                           : FindPart(vs_parts, "OSGN");
    const int ps_isg = FindPart(ps_parts, "ISG1") >= 0
                           ? FindPart(ps_parts, "ISG1")
                           : FindPart(ps_parts, "ISGN");
    if (vs_osg >= 0) {
        decision.vs_has_osg = true;
        decision.vs_signature_parsed =
            ParseSignaturePart(vs_container, vs_parts[static_cast<size_t>(vs_osg)],
                               &decision.vs_rows);
    }
    if (ps_isg >= 0) {
        decision.ps_signature_parsed =
            ParseSignaturePart(ps_container, ps_parts[static_cast<size_t>(ps_isg)],
                               &decision.ps_rows);
    }
    if (!decision.ps_signature_parsed || decision.ps_rows.empty()) {
        decision.refusal_reason = decision.ps_signature_parsed
                                      ? "pixel stage declares no input rows"
                                      : "pixel input signature does not parse";
        return decision;
    }
    // The barycentrics refusal, read from the pixel stage's own SFI0 feature
    // flags the way larp-amd reads it (host.rs:527-534 at 3b762b7).
    const int ps_sfi0 = FindPart(ps_parts, "SFI0");
    if (ps_sfi0 >= 0 && ps_parts[static_cast<size_t>(ps_sfi0)].size >= 8u) {
        const uint64_t flags = static_cast<uint64_t>(ReadU32(ps_container.data() +
                                                             ps_parts[static_cast<size_t>(ps_sfi0)].offset + 8)) |
                               (static_cast<uint64_t>(ReadU32(ps_container.data() +
                                                              ps_parts[static_cast<size_t>(ps_sfi0)].offset + 12))
                                << 32);
        if ((flags & kSfi0RequiresBarycentrics) != 0u) {
            decision.barycentrics_required = true;
            decision.refusal_reason =
                "pixel stage requires barycentrics; the linkage is left to the host's refusal";
            return decision;
        }
    }
    // The coverage walk, per vkd3d-proton's rule list (state.c:5176-5209):
    // every non-generated input row needs an output row with the same name
    // (case-insensitive), index and stream, the same register, component type
    // and minimum precision, and a mask that covers the input's mask.
    for (const DxbcSignatureRow& input : decision.ps_rows) {
        if (IsRasterizerGenerated(input.sysval)) continue;
        const DxbcSignatureRow* match = nullptr;
        for (const DxbcSignatureRow& candidate : decision.vs_rows) {
            if (candidate.stream != input.stream) continue;
            if (candidate.semantic_index != input.semantic_index) continue;
            if (!NameEqualsIgnoreCase(candidate.name, input.name)) continue;
            match = &candidate;
            break;
        }
        if (match == nullptr) {
            ++decision.uncovered;
            decision.missing_rows.push_back(input);
            if (decision.first_uncovered.empty()) {
                decision.first_uncovered = input.name + std::to_string(input.semantic_index);
            }
            continue;
        }
        const bool register_ok = match->register_index == input.register_index;
        const bool type_ok = match->component_type == input.component_type;
        const bool precision_ok = match->min_precision == input.min_precision;
        const bool mask_ok = (input.mask & ~match->mask & 0xFu) == 0u;
        if (!register_ok || !type_ok || !precision_ok || !mask_ok) {
            ++decision.uncovered;
            decision.missing_rows.push_back(input);
            if (decision.first_uncovered.empty()) {
                decision.first_uncovered = input.name + std::to_string(input.semantic_index);
            }
        }
    }
    decision.coverage_complete = decision.uncovered == 0u;
    decision.parse_ok = true;
    return decision;
}

}  // namespace

namespace {

// The repaired container, cached per shader pair: a title that asks for the
// same state twice - or asks for many states built from the same two modules -
// pays for one parse, one repair and one container rebuild. The key is both
// containers' digests, so two pairs whose vertex containers differ are two
// entries even when the repair itself agrees; a repair is a property of the
// pair, never of one stage alone. Negative answers are cached beside the
// positive ones: a pair whose coverage holds, and a pair whose containers
// cannot be parsed or patched, would otherwise pay for the parse on every
// state. The cache is bounded; past the bound it stops taking entries and
// every caller runs the repair itself. Each entry carries the report the
// decision produced, so a hit answers with the same shape a fresh run would:
// a cached refusal keeps its refusal reason and flags, which is what the
// caller's counters and trace read.
struct LinkageCacheEntry {
    bool repaired = false;
    std::vector<uint8_t> bytes;
    DxbcLinkageReport report;
};

constexpr size_t kLinkageCacheBound = 8192u;

std::mutex g_linkage_cache_mutex;
std::map<std::pair<uint64_t, uint64_t>, LinkageCacheEntry> g_linkage_cache;

}  // namespace

bool DxbcContainerHasDxilProgram(const std::vector<uint8_t>& container) {
    std::vector<ContainerPart> parts;
    if (!ParseDxbcParts(container, &parts)) return false;
    return FindPart(parts, "DXIL") >= 0;
}

bool DxbcOutputSignatureRows(const std::vector<uint8_t>& container,
                             std::vector<DxbcSignatureRow>* rows) {
    if (rows == nullptr) return false;
    rows->clear();
    std::vector<ContainerPart> parts;
    if (!ParseDxbcParts(container, &parts)) return false;
    int part = FindPart(parts, "OSG1");
    if (part < 0) part = FindPart(parts, "OSGN");
    if (part < 0) part = FindPart(parts, "OSG5");
    if (part < 0) return false;
    return ParseSignaturePart(container, parts[static_cast<size_t>(part)], rows);
}

bool GraphicsPsInputsCoveredByVs(const std::vector<uint8_t>& vs_container,
                                 const std::vector<uint8_t>& ps_container,
                                 DxbcLinkageReport* report) {
    DxbcLinkageReport local;
    DxbcLinkageReport* out = report != nullptr ? report : &local;
    *out = DxbcLinkageReport{};
    const CoverageDecision decision = DecideCoverage(vs_container, ps_container);
    out->ps_signature_parsed = decision.ps_signature_parsed;
    out->vs_signature_parsed = decision.vs_signature_parsed;
    out->coverage_complete = decision.coverage_complete;
    out->barycentrics_required = decision.barycentrics_required;
    out->uncovered_rows = decision.uncovered;
    out->missing_rows = decision.missing_rows;
    out->first_uncovered = decision.first_uncovered;
    out->refusal_reason = decision.refusal_reason;
    return decision.parse_ok && decision.coverage_complete;
}

bool RepairGraphicsVsPsLinkage(const std::vector<uint8_t>& vs_container,
                               const std::vector<uint8_t>& ps_container,
                               std::vector<uint8_t>* repaired_vs,
                               DxbcLinkageReport* report) {
    DxbcLinkageReport local;
    DxbcLinkageReport* out = report != nullptr ? report : &local;
    *out = DxbcLinkageReport{};
    if (repaired_vs == nullptr) return false;

    const CoverageDecision decision = DecideCoverage(vs_container, ps_container);
    out->ps_signature_parsed = decision.ps_signature_parsed;
    out->vs_signature_parsed = decision.vs_signature_parsed;
    out->barycentrics_required = decision.barycentrics_required;
    out->uncovered_rows = decision.uncovered;
    out->missing_rows = decision.missing_rows;
    out->first_uncovered = decision.first_uncovered;
    out->refusal_reason = decision.refusal_reason;
    if (!decision.parse_ok) return false;
    if (decision.coverage_complete) {
        out->coverage_complete = true;
        return false;
    }
    if (decision.barycentrics_required) return false;

    // The repair, on the vertex side only: the consumer's declared inputs are
    // the interface the producer's output signature has to describe
    // (xbox-emulator's consumer-to-producer rule, hlsl.rs:525 and hlsl.rs:1275
    // at a618736). Missing rows are added from the pixel input row - name,
    // index, stream, register, component type, minimum precision and the read
    // mask - so the linkage rule's every equality holds by construction. Rows
    // that exist but disagree are widened to cover the input mask and
    // re-pointed at the consumer's register and type, the widen-and-zero-fill
    // move xsemu's strip_gs justifies (core/crates/shader/src/translate/
    // rect.rs:57-80 at 0256e09e): the extra components are defined values the
    // consumer reads instead of garbage, which matches the console pairing it
    // never validated.
    std::vector<ContainerPart> vs_parts;
    if (!ParseDxbcParts(vs_container, &vs_parts)) return false;  // already parsed once
    int vs_osg = FindPart(vs_parts, "OSG1") >= 0
                     ? FindPart(vs_parts, "OSG1")
                     : FindPart(vs_parts, "OSGN");
    const bool v1 = vs_osg >= 0 ? SignatureTagIsV1(vs_parts[static_cast<size_t>(vs_osg)].fourcc)
                                : true;
    const bool min_precision =
        vs_osg >= 0 ? SignatureTagHasMinPrecision(vs_parts[static_cast<size_t>(vs_osg)].fourcc)
                    : true;
    if (!decision.vs_signature_parsed) {
        if (vs_osg >= 0) {
            // A signature part the parser refused is not a shape this module
            // guesses at; the state fails as it did.
            out->refusal_reason = "vertex output signature does not parse";
            return false;
        }
        // A vertex container without a signature part gets one, inserted ahead
        // of the PSV0 part where the lift's own containers carry it.
        int insert_at = FindPart(vs_parts, "PSV0");
        if (insert_at < 0) insert_at = FindPart(vs_parts, "DXIL");
        if (insert_at < 0) insert_at = static_cast<int>(vs_parts.size());
        ContainerPart osg{};
        std::memcpy(osg.fourcc, v1 ? "OSG1" : "OSGN", 4);
        osg.offset = 0;
        osg.size = 0;
        vs_parts.insert(vs_parts.begin() + static_cast<long>(insert_at), osg);
        vs_osg = insert_at;
    }
    std::vector<DxbcSignatureRow> rows = decision.vs_rows;
    for (const DxbcSignatureRow& input : decision.ps_rows) {
        if (IsRasterizerGenerated(input.sysval)) continue;
        DxbcSignatureRow* match = nullptr;
        for (DxbcSignatureRow& candidate : rows) {
            if (candidate.stream != input.stream) continue;
            if (candidate.semantic_index != input.semantic_index) continue;
            if (!NameEqualsIgnoreCase(candidate.name, input.name)) continue;
            match = &candidate;
            break;
        }
        if (match == nullptr) {
            DxbcSignatureRow added;
            added.stream = input.stream;
            added.name = input.name;
            added.semantic_index = input.semantic_index;
            added.sysval = input.sysval;
            added.component_type = input.component_type;
            added.register_index = input.register_index;
            added.mask = input.mask;
            added.rw_mask = 0u;
            added.min_precision = input.min_precision;
            rows.push_back(std::move(added));
            ++out->added_rows;
            continue;
        }
        const bool mask_ok = (input.mask & ~match->mask & 0xFu) == 0u;
        const bool same_register = match->register_index == input.register_index;
        const bool same_type = match->component_type == input.component_type;
        const bool same_precision = match->min_precision == input.min_precision;
        if (mask_ok && same_register && same_type && same_precision) continue;
        match->mask = static_cast<uint8_t>(match->mask | input.mask);
        if (!same_register) match->register_index = input.register_index;
        if (!same_type) match->component_type = input.component_type;
        if (!same_precision) match->min_precision = input.min_precision;
        ++out->widened_rows;
    }
    if (out->added_rows == 0u && out->widened_rows == 0u) {
        // Nothing changed; the coverage walk and the repair walk disagreed,
        // which is a defect in this module. Refuse rather than hand over a
        // container that differs from what was decided.
        out->refusal_reason = "repair changed nothing; refusing to hand over bytes";
        return false;
    }

    // The rebuilt output map must not collide: two output rows on one register
    // and stream is an interface the host refuses, and a repair that would
    // produce one is refused rather than traded for a different E_INVALIDARG.
    for (size_t i = 0; i < rows.size(); ++i) {
        for (size_t j = i + 1; j < rows.size(); ++j) {
            if (rows[i].stream == rows[j].stream &&
                rows[i].register_index == rows[j].register_index) {
                out->refusal_reason = "repaired output rows would share register " +
                                      std::to_string(rows[i].register_index);
                return false;
            }
        }
    }

    const std::vector<uint8_t> osg_payload =
        BuildSignaturePartFromRows(rows, v1, min_precision);
    // The repaired container: every part kept in its order, the output
    // signature's payload replaced, offsets rebuilt and the digest recomputed.
    *repaired_vs = RebuildContainer(vs_container, vs_parts, vs_osg, osg_payload);
    out->uncovered_rows = 0u;
    out->coverage_complete = true;
    out->refusal_reason.clear();
    return true;
}

bool RepairGraphicsVsPsLinkageCached(const std::vector<uint8_t>& vs_container,
                                     const std::vector<uint8_t>& ps_container,
                                     std::vector<uint8_t>* repaired_vs,
                                     DxbcLinkageReport* report) {
    DxbcLinkageReport local;
    DxbcLinkageReport* out = report != nullptr ? report : &local;
    const uint64_t vs_digest = HashShaderBytes(vs_container.data(), vs_container.size());
    const uint64_t ps_digest = HashShaderBytes(ps_container.data(), ps_container.size());
    const std::pair<uint64_t, uint64_t> key{vs_digest, ps_digest};
    {
        std::lock_guard<std::mutex> lock(g_linkage_cache_mutex);
        const auto it = g_linkage_cache.find(key);
        if (it != g_linkage_cache.end()) {
            // The cached decision's own report, not a fabricated one: a
            // cached refusal must keep saying it was refused, or the caller
            // counts it as a linked pair and its trace stays silent.
            *out = it->second.report;
            if (it->second.repaired) {
                *repaired_vs = it->second.bytes;
                return true;
            }
            return false;
        }
    }
    std::vector<uint8_t> built;
    const bool repaired =
        RepairGraphicsVsPsLinkage(vs_container, ps_container, &built, out);
    if (repaired_vs != nullptr && repaired) *repaired_vs = built;
    if (repaired || out->coverage_complete || !out->refusal_reason.empty()) {
        std::lock_guard<std::mutex> lock(g_linkage_cache_mutex);
        if (g_linkage_cache.size() < kLinkageCacheBound) {
            LinkageCacheEntry entry;
            entry.repaired = repaired;
            if (repaired) entry.bytes = built;
            entry.report = *out;
            g_linkage_cache[key] = std::move(entry);
        }
    }
    return repaired;
}

}  // namespace blackwall::gpu
