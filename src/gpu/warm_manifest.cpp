// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// std::getenv is the switch reader the rest of the tree uses; MSVC marks it
// deprecated without this, which this file's warning policy turns into an error.
#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/gpu/warm_manifest.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "blackwall/core/atomic_write.h"
#include "blackwall/gpu/pipeline_pool.h"

namespace blackwall::gpu {
namespace {

constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;
constexpr std::string_view kShaderPrefix = kPipelineShaderPrefix;
constexpr std::string_view kRootSignaturePrefix = kPipelineRootSignaturePrefix;
constexpr std::string_view kPsoPrefix = kPsoBlobPrefix;
constexpr std::string_view kPackfilePrefix = kPsoPackfilePrefix;
constexpr std::string_view kBinSuffix = ".bin";
constexpr std::string_view kLiftSuffix = ".dxilcache";

uint64_t FoldBytes(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (bytes == nullptr) return hash;
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

uint64_t FoldU64(uint64_t hash, uint64_t value) {
    uint8_t bytes[8] = {};
    for (size_t i = 0; i < 8; ++i) bytes[i] = static_cast<uint8_t>(value >> (8 * i));
    return FoldBytes(hash, bytes, sizeof(bytes));
}

uint64_t FoldString(uint64_t hash, std::string_view text) {
    hash = FoldU64(hash, static_cast<uint64_t>(text.size()));
    return FoldBytes(hash, text.data(), text.size());
}

std::string Hex16(uint64_t value) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return std::string(text);
}

bool ParseHex16(std::string_view text, uint64_t* out) {
    if (text.size() != 16) return false;
    for (char c : text) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        if (!digit && !lower) return false;
    }
    const std::string copy(text);
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(copy.c_str(), &end, 16);
    if (end == nullptr || *end != '\0') return false;
    if (out != nullptr) *out = static_cast<uint64_t>(parsed);
    return true;
}

bool ParseDecimal(std::string_view text, uint64_t* out) {
    if (text.empty()) return false;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    if (out != nullptr) *out = value;
    return true;
}

bool IsHexName(std::string_view name, std::string_view prefix, std::string_view suffix) {
    if (name.size() != prefix.size() + 16 + suffix.size()) return false;
    if (name.substr(0, prefix.size()) != prefix) return false;
    if (name.substr(name.size() - suffix.size()) != suffix) return false;
    return ParseHex16(name.substr(prefix.size(), 16), nullptr);
}

bool IsLiftCacheName(std::string_view name) {
    return name.size() == 16 + kLiftSuffix.size() && name.substr(16) == kLiftSuffix &&
           ParseHex16(name.substr(0, 16), nullptr);
}

bool IsShaderBlobName(std::string_view name) {
    return IsHexName(name, kShaderPrefix, kBinSuffix);
}

bool IsRootSignatureBlobName(std::string_view name) {
    return IsHexName(name, kRootSignaturePrefix, kBinSuffix);
}

std::string ArtifactKind(std::string_view name) {
    if (IsHexName(name, kShaderPrefix, kBinSuffix)) return "shader";
    if (IsRootSignatureBlobName(name)) return "rsblob";
    if (IsHexName(name, kPsoPrefix, kBinSuffix)) return "psoblob";
    if (IsHexName(name, kPackfilePrefix, kBinSuffix)) return "psopack";
    if (IsLiftCacheName(name)) return "dxilcache";
    return std::string();
}

uint64_t ArtifactIdentity(std::string_view name) {
    uint64_t key = 0;
    if (IsHexName(name, kShaderPrefix, kBinSuffix)) {
        ParseHex16(name.substr(kShaderPrefix.size(), 16), &key);
    } else if (IsRootSignatureBlobName(name)) {
        ParseHex16(name.substr(kRootSignaturePrefix.size(), 16), &key);
    } else if (IsHexName(name, kPsoPrefix, kBinSuffix)) {
        ParseHex16(name.substr(kPsoPrefix.size(), 16), &key);
    } else if (IsHexName(name, kPackfilePrefix, kBinSuffix)) {
        ParseHex16(name.substr(kPackfilePrefix.size(), 16), &key);
    } else if (IsLiftCacheName(name)) {
        ParseHex16(name.substr(0, 16), &key);
    }
    return key;
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    out.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size > 0) in.read(reinterpret_cast<char*>(out.data()), size);
    return in.good() || in.eof();
}

bool KindValid(std::string_view kind) {
    if (kind.empty()) return false;
    for (char c : kind) {
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alnum && c != '_' && c != '-') return false;
    }
    return true;
}

struct ArtifactRecord {
    std::string kind;
    uint64_t identity = 0;
    uint64_t digest = 0;
    uint64_t size = 0;
    std::string name;
};

struct PipelineRecord {
    uint64_t key = 0;
    uint64_t digest = 0;
    PipelineBookEntry entry;
};

uint64_t PipelineDigest(const PipelineBookEntry& entry,
                        const std::map<std::string, ArtifactRecord>& artifacts) {
    uint64_t hash = kFnvOffset;
    hash = FoldString(hash, entry.kind);
    hash = FoldU64(hash, entry.key);
    hash = FoldU64(hash, entry.vs_digest);
    hash = FoldU64(hash, entry.ps_digest);
    hash = FoldU64(hash, entry.root_signature_digest);
    hash = FoldU64(hash, entry.shader_bytes);
    hash = FoldU64(hash, entry.rtv_format);
    hash = FoldU64(hash, entry.sample_count);
    const std::string* blobs[2] = {&entry.vs_blob, &entry.ps_blob};
    const auto fold_blob = [&hash, &artifacts](const std::string& blob) {
        if (blob.empty()) {
            hash = FoldU64(hash, 0);
            return;
        }
        const auto it = artifacts.find(blob);
        if (it == artifacts.end()) {
            hash = FoldU64(hash, 0);
            return;
        }
        hash = FoldU64(hash, 1);
        hash = FoldU64(hash, it->second.size);
        hash = FoldU64(hash, it->second.digest);
    };
    for (const std::string* blob : blobs) fold_blob(*blob);
    // Issue #746: the compute shader slot is folded only when the record
    // carries one, so a graphics record keeps the digest it always had and a
    // manifest written before compute states were recorded still verifies.
    if (entry.cs_digest != 0 || !entry.cs_blob.empty()) {
        hash = FoldU64(hash, entry.cs_digest);
        fold_blob(entry.cs_blob);
    }
    // Issue #1107: the state-shape, root-signature blob and translation
    // certificate members are folded only when the record carries any of them,
    // so an older record keeps the digest it always had.
    if (!entry.rs_blob.empty() || entry.HasStateShape() || entry.HasLiftCertificate()) {
        hash = FoldU64(hash, 1);
        fold_blob(entry.rs_blob);
        hash = FoldU64(hash, entry.topology);
        hash = FoldU64(hash, entry.blend_state_hash);
        hash = FoldU64(hash, entry.rasterizer_state_hash);
        hash = FoldU64(hash, entry.depth_stencil_state_hash);
        hash = FoldU64(hash, entry.input_layout_hash);
        hash = FoldU64(hash, entry.sample_mask);
        hash = FoldU64(hash, entry.dsv_format);
        hash = FoldU64(hash, entry.lift_options_digest);
        hash = FoldU64(hash, entry.shader_ir_digest);
    }
    // Issue #1197: the recorded state-shape block words are folded only when
    // the record carries any of them, so an older record keeps its digest.
    const bool has_words = !entry.blend_words.empty() || !entry.rasterizer_words.empty() ||
                           !entry.depth_stencil_words.empty() ||
                           !entry.input_layout_words.empty();
    if (has_words) {
        const std::vector<uint32_t>* blocks[4] = {
            &entry.blend_words, &entry.rasterizer_words, &entry.depth_stencil_words,
            &entry.input_layout_words};
        for (const std::vector<uint32_t>* words : blocks) {
            const std::string text = PipelineBookEncodeStateWords(*words);
            hash = FoldBytes(hash, text.data(), text.size());
        }
    }
    return hash;
}

std::vector<std::string> SplitSpaces(const std::string& line) {
    std::vector<std::string> fields;
    size_t start = 0;
    while (start <= line.size()) {
        const size_t space = line.find(' ', start);
        if (space == std::string::npos) {
            fields.push_back(line.substr(start));
            break;
        }
        fields.push_back(line.substr(start, space - start));
        start = space + 1;
    }
    return fields;
}

std::string ArtifactLine(const ArtifactRecord& record) {
    return "b " + record.kind + " " + Hex16(record.identity) + " " + Hex16(record.digest) +
           " " + std::to_string(record.size) + " " + record.name;
}

std::string PipelineLine(const PipelineRecord& record) {
    const PipelineBookEntry& entry = record.entry;
    const std::string vs_blob = entry.vs_blob.empty() ? "-" : entry.vs_blob;
    const std::string ps_blob = entry.ps_blob.empty() ? "-" : entry.ps_blob;
    std::string line =
        "p " + Hex16(record.key) + " " + Hex16(record.digest) + " " + entry.kind + " " +
        Hex16(entry.vs_digest) + " " + Hex16(entry.ps_digest) + " " +
        Hex16(entry.root_signature_digest) + " " + std::to_string(entry.shader_bytes) + " " +
        std::to_string(entry.rtv_format) + " " + std::to_string(entry.sample_count) + " " +
        vs_blob + " " + ps_blob;
    const bool extended =
        !entry.rs_blob.empty() || entry.HasStateShape() || entry.HasLiftCertificate();
    // Issue #746: a record with a compute shader slot carries two more fields;
    // a graphics record keeps the twelve-field line it always had.
    if (entry.cs_digest != 0 || !entry.cs_blob.empty() || extended) {
        const std::string cs_blob = entry.cs_blob.empty() ? "-" : entry.cs_blob;
        line += " " + Hex16(entry.cs_digest) + " " + cs_blob;
    }
    // Issue #1107: the extended form adds ten fields after the compute slot,
    // and only a record carrying one of them is written extended, so an older
    // line keeps its twelve or fourteen fields and verifies unchanged.
    if (extended) {
        const std::string rs_blob = entry.rs_blob.empty() ? "-" : entry.rs_blob;
        line += " " + rs_blob + " " + std::to_string(entry.topology) + " " +
                Hex16(entry.blend_state_hash) + " " + Hex16(entry.rasterizer_state_hash) + " " +
                Hex16(entry.depth_stencil_state_hash) + " " + Hex16(entry.input_layout_hash) +
                " " + std::to_string(entry.sample_mask) + " " + std::to_string(entry.dsv_format) +
                " " + Hex16(entry.lift_options_digest) + " " + Hex16(entry.shader_ir_digest);
    }
    // Issue #1197: the recorded state-shape block words extend the record with
    // four more fields when present, so a record without them keeps its line.
    const bool has_words = !entry.blend_words.empty() || !entry.rasterizer_words.empty() ||
                           !entry.depth_stencil_words.empty() ||
                           !entry.input_layout_words.empty();
    if (extended && has_words) {
        const auto text_or_dash = [](const std::vector<uint32_t>& words) {
            const std::string encoded = PipelineBookEncodeStateWords(words);
            return encoded.empty() ? std::string("-") : encoded;
        };
        line += " " + text_or_dash(entry.blend_words) + " " +
                text_or_dash(entry.rasterizer_words) + " " +
                text_or_dash(entry.depth_stencil_words) + " " +
                text_or_dash(entry.input_layout_words);
    }
    return line;
}

bool ParseArtifactLine(const std::vector<std::string>& fields, ArtifactRecord* out) {
    if (fields.size() != 6 || fields[0] != "b") return false;
    if (!KindValid(fields[1])) return false;
    if (!ParseHex16(fields[2], &out->identity)) return false;
    if (!ParseHex16(fields[3], &out->digest)) return false;
    if (!ParseDecimal(fields[4], &out->size)) return false;
    out->kind = fields[1];
    out->name = fields[5];
    return true;
}

bool ParsePipelineLine(const std::vector<std::string>& fields, PipelineRecord* out) {
    if ((fields.size() != 12 && fields.size() != 14 && fields.size() != 24 &&
         fields.size() != 28) ||
        fields[0] != "p") {
        return false;
    }
    if (!ParseHex16(fields[1], &out->key)) return false;
    if (!ParseHex16(fields[2], &out->digest)) return false;
    if (!KindValid(fields[3])) return false;
    PipelineBookEntry& entry = out->entry;
    entry.key = out->key;
    entry.kind = fields[3];
    if (!ParseHex16(fields[4], &entry.vs_digest)) return false;
    if (!ParseHex16(fields[5], &entry.ps_digest)) return false;
    if (!ParseHex16(fields[6], &entry.root_signature_digest)) return false;
    if (!ParseDecimal(fields[7], &entry.shader_bytes)) return false;
    uint64_t rtv = 0;
    uint64_t samples = 0;
    if (!ParseDecimal(fields[8], &rtv) || rtv > 0xFFFFFFFFull) return false;
    if (!ParseDecimal(fields[9], &samples) || samples > 0xFFFFFFFFull) return false;
    entry.rtv_format = static_cast<uint32_t>(rtv);
    entry.sample_count = static_cast<uint32_t>(samples);
    if (fields[10] == "-") {
        entry.vs_blob.clear();
    } else {
        entry.vs_blob = fields[10];
    }
    if (fields[11] == "-") {
        entry.ps_blob.clear();
    } else {
        entry.ps_blob = fields[11];
    }
    if (fields.size() == 14 || fields.size() == 24 || fields.size() == 28) {
        if (!ParseHex16(fields[12], &entry.cs_digest)) return false;
        if (fields[13] == "-") {
            entry.cs_blob.clear();
        } else {
            entry.cs_blob = fields[13];
        }
    }
    if (fields.size() == 24 || fields.size() == 28) {
        if (fields[14] == "-") {
            entry.rs_blob.clear();
        } else {
            entry.rs_blob = fields[14];
        }
        uint64_t value = 0;
        if (!ParseDecimal(fields[15], &value) || value > 0xFFFFFFFFull) return false;
        entry.topology = static_cast<uint32_t>(value);
        if (!ParseHex16(fields[16], &entry.blend_state_hash)) return false;
        if (!ParseHex16(fields[17], &entry.rasterizer_state_hash)) return false;
        if (!ParseHex16(fields[18], &entry.depth_stencil_state_hash)) return false;
        if (!ParseHex16(fields[19], &entry.input_layout_hash)) return false;
        if (!ParseDecimal(fields[20], &value) || value > 0xFFFFFFFFull) return false;
        entry.sample_mask = static_cast<uint32_t>(value);
        if (!ParseDecimal(fields[21], &value) || value > 0xFFFFFFFFull) return false;
        entry.dsv_format = static_cast<uint32_t>(value);
        if (!ParseHex16(fields[22], &entry.lift_options_digest)) return false;
        if (!ParseHex16(fields[23], &entry.shader_ir_digest)) return false;
    }
    if (fields.size() == 28) {
        const auto read_words = [&fields](size_t index, std::vector<uint32_t>* words) {
            if (fields[index] == "-") {
                words->clear();
                return true;
            }
            return PipelineBookDecodeStateWords(fields[index], words);
        };
        if (!read_words(24, &entry.blend_words)) return false;
        if (!read_words(25, &entry.rasterizer_words)) return false;
        if (!read_words(26, &entry.depth_stencil_words)) return false;
        if (!read_words(27, &entry.input_layout_words)) return false;
    }
    return true;
}

}  // namespace

uint64_t WarmManifestDigest64(const void* data, size_t size) {
    return FoldBytes(kFnvOffset, data, size);
}

uint64_t WarmManifestBodyDigest(std::string_view body) {
    return FoldBytes(kFnvOffset, body.data(), body.size());
}

bool IsBlackwallWarmArtifactName(std::string_view name) {
    return !ArtifactKind(name).empty();
}

bool IsBlackwallWarmFileName(std::string_view name) {
    if (IsBlackwallWarmArtifactName(name)) return true;
    return name == kPipelineBookFileName || name == kPipelineJournalFileName ||
           name == kPipelineFaultedListFileName ||
           name == kPipelineRefusalJournalFileName || name == kWarmManifestFileName;
}

WarmManifestBuildResult BuildWarmManifest(const std::string& directory) {
    WarmManifestBuildResult result;
    const std::filesystem::path dir(directory);
    std::error_code ec;
    if (directory.empty() || !std::filesystem::is_directory(dir, ec)) return result;
    result.path = (dir / std::string(kWarmManifestFileName)).string();

    // Artifacts first: only names Blackwall itself writes are considered, and
    // a foreign file in the directory is counted and left alone.
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (!IsBlackwallWarmArtifactName(name)) {
            if (!IsBlackwallWarmFileName(name)) ++result.ignored_foreign;
            continue;
        }
        names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    std::map<std::string, ArtifactRecord> artifacts;
    std::vector<ArtifactRecord> artifact_lines;
    for (const std::string& name : names) {
        std::vector<uint8_t> bytes;
        if (!ReadWholeFile(dir / name, bytes)) continue;
        ArtifactRecord record;
        record.kind = ArtifactKind(name);
        record.identity = ArtifactIdentity(name);
        record.size = static_cast<uint64_t>(bytes.size());
        record.digest = WarmManifestDigest64(bytes.data(), bytes.size());
        record.name = name;
        artifacts.emplace(name, record);
        artifact_lines.push_back(std::move(record));
    }

    // Pipelines from the book the shim wrote, deduplicated by identity with
    // the last record winning, ordered by identity so the manifest is stable.
    std::map<uint64_t, PipelineBookEntry> book;
    for (const PipelineBookEntry& entry :
         ReadPipelineBook((dir / std::string(kPipelineBookFileName)).string())) {
        book[entry.key] = entry;
    }
    std::vector<PipelineRecord> pipeline_lines;
    for (const auto& [key, entry] : book) {
        if (!KindValid(entry.kind)) {
            ++result.skipped_entries;
            continue;
        }
        bool covered = true;
        const std::string* blobs[3] = {&entry.vs_blob, &entry.ps_blob, &entry.cs_blob};
        for (const std::string* blob : blobs) {
            if (blob->empty()) continue;
            if (!IsShaderBlobName(*blob) || artifacts.find(*blob) == artifacts.end()) {
                covered = false;
                break;
            }
        }
        if (covered && !entry.rs_blob.empty() &&
            (!IsRootSignatureBlobName(entry.rs_blob) ||
             artifacts.find(entry.rs_blob) == artifacts.end())) {
            covered = false;
        }
        if (!covered) {
            ++result.skipped_entries;
            continue;
        }
        PipelineRecord record;
        record.key = key;
        record.entry = entry;
        record.digest = PipelineDigest(entry, artifacts);
        pipeline_lines.push_back(std::move(record));
    }

    std::string body;
    for (const ArtifactRecord& record : artifact_lines) {
        body += ArtifactLine(record);
        body.push_back('\n');
    }
    for (const PipelineRecord& record : pipeline_lines) {
        body += PipelineLine(record);
        body.push_back('\n');
    }
    std::string text;
    text += kWarmManifestHeader;
    text.push_back('\n');
    text += body;
    text += "# end ";
    text += Hex16(WarmManifestBodyDigest(body));
    text.push_back('\n');
    const AtomicWriteOutcome outcome =
        WriteFileAtomicWithRetry(result.path, text.data(), text.size());
    result.ok = outcome.ok;
    result.artifacts = artifact_lines.size();
    result.pipelines = pipeline_lines.size();
    return result;
}

WarmManifestVerify VerifyWarmManifest(const std::string& directory) {
    WarmManifestVerify summary;
    const std::filesystem::path dir(directory);
    const std::filesystem::path path = dir / std::string(kWarmManifestFileName);
    std::vector<uint8_t> bytes;
    if (!ReadWholeFile(path, bytes)) return summary;
    summary.present = true;
    const std::string text(bytes.begin(), bytes.end());

    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size()) {
        const size_t newline = text.find('\n', start);
        std::string line = newline == std::string::npos ? text.substr(start)
                                                        : text.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    if (lines.size() < 2 || lines.front() != kWarmManifestHeader) {
        summary.damaged = true;
        return summary;
    }
    const std::string& trailer = lines.back();
    constexpr std::string_view kTrailerPrefix = "# end ";
    uint64_t recorded_body = 0;
    if (trailer.size() != kTrailerPrefix.size() + 16 ||
        trailer.compare(0, kTrailerPrefix.size(), kTrailerPrefix) != 0 ||
        !ParseHex16(trailer.substr(kTrailerPrefix.size()), &recorded_body)) {
        summary.damaged = true;
        return summary;
    }
    std::string body;
    for (size_t i = 1; i + 1 < lines.size(); ++i) {
        body += lines[i];
        body.push_back('\n');
    }
    if (WarmManifestBodyDigest(body) != recorded_body) {
        summary.damaged = true;
        return summary;
    }

    std::map<std::string, ArtifactRecord> artifacts;
    std::vector<PipelineRecord> pipelines;
    std::vector<std::string> mismatched_lines;
    for (size_t i = 1; i + 1 < lines.size(); ++i) {
        const std::vector<std::string> fields = SplitSpaces(lines[i]);
        if (fields.empty()) continue;
        if (fields[0] == "b") {
            ArtifactRecord record;
            if (!ParseArtifactLine(fields, &record)) {
                mismatched_lines.push_back(lines[i]);
                continue;
            }
            artifacts.emplace(record.name, record);
        } else if (fields[0] == "p") {
            PipelineRecord record;
            if (!ParsePipelineLine(fields, &record)) {
                mismatched_lines.push_back(lines[i]);
                continue;
            }
            pipelines.push_back(std::move(record));
        } else {
            mismatched_lines.push_back(lines[i]);
        }
    }

    summary.expected = artifacts.size() + pipelines.size() + mismatched_lines.size();
    summary.mismatched = mismatched_lines.size();
    for (const auto& [name, record] : artifacts) {
        if (!IsBlackwallWarmArtifactName(name)) {
            ++summary.mismatched;
            continue;
        }
        std::error_code ec;
        const std::filesystem::path file = dir / name;
        if (!std::filesystem::exists(file, ec)) {
            ++summary.skipped;
            continue;
        }
        std::vector<uint8_t> content;
        if (!ReadWholeFile(file, content)) {
            ++summary.mismatched;
            continue;
        }
        const std::string kind = ArtifactKind(name);
        const bool matches = kind == record.kind && ArtifactIdentity(name) == record.identity &&
                             static_cast<uint64_t>(content.size()) == record.size &&
                             WarmManifestDigest64(content.data(), content.size()) == record.digest;
        if (matches) {
            ++summary.loaded;
        } else {
            ++summary.mismatched;
        }
    }
    for (const PipelineRecord& record : pipelines) {
        bool ok = true;
        const std::string* blobs[3] = {&record.entry.vs_blob, &record.entry.ps_blob,
                                       &record.entry.cs_blob};
        for (const std::string* blob : blobs) {
            if (blob->empty()) continue;
            if (!IsShaderBlobName(*blob) || artifacts.find(*blob) == artifacts.end()) {
                ok = false;
                break;
            }
        }
        if (ok && !record.entry.rs_blob.empty() &&
            (!IsRootSignatureBlobName(record.entry.rs_blob) ||
             artifacts.find(record.entry.rs_blob) == artifacts.end())) {
            ok = false;
        }
        if (!ok) {
            ++summary.mismatched;
            continue;
        }
        if (PipelineDigest(record.entry, artifacts) == record.digest) {
            ++summary.loaded;
        } else {
            ++summary.mismatched;
        }
    }
    return summary;
}

std::string DescribeWarmManifestVerify(const WarmManifestVerify& summary) {
    return "present=" + std::string(summary.present ? "yes" : "no") +
           " damaged=" + std::string(summary.damaged ? "yes" : "no") +
           " expected=" + std::to_string(summary.expected) +
           " loaded=" + std::to_string(summary.loaded) +
           " mismatched=" + std::to_string(summary.mismatched) +
           " skipped=" + std::to_string(summary.skipped);
}

std::string DescribeWarmStartManifestLine(const WarmManifestVerify& summary) {
    return "warm-start manifest: expected=" + std::to_string(summary.expected) +
           " loaded=" + std::to_string(summary.loaded) +
           " mismatched=" + std::to_string(summary.mismatched) +
           " skipped=" + std::to_string(summary.skipped) +
           " present=" + (summary.present ? "yes" : "no") +
           " damaged=" + (summary.damaged ? "yes" : "no");
}

const std::vector<WarmEnvSwitchClass>& WarmEnvSwitchClassifications() {
    static const std::vector<WarmEnvSwitchClass> kClasses = {
        {"BLACKWALL_ASYNC_SUBMIT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_AUDIO_EVIDENCE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_AUDIO_RATE_STRETCH", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #619: the live sync evidence feed observes the present and audio
        // paths and writes one document; it changes no cached bytes or identity.
        {"BLACKWALL_AV_SYNC_EVIDENCE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_AV_TRACE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_BCPACK_AVX2", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_BCPACK_CACHE_DIR", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #945: the switch changes the mask walk term order and caps and is
        // folded into the lift key, so it can change the translated module bytes.
        {"BLACKWALL_BDD_NEWEST_AT_ROOT", WarmEnvCacheClass::kCacheAffecting},
        // Issue #1008: the software RayNodes fallback changes the lifted module
        // bytes and is folded into the lift key.
        {"BLACKWALL_BVH_SOFTWARE_RAYNODES", WarmEnvCacheClass::kCacheAffecting},
        // Issue #1237: the pre-first-frame window status is a title-bar display only
        // and changes no cached bytes or cache identity.
        {"BLACKWALL_BOOT_STATUS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_BOOT_TRACE", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1077: the descriptor-write pre-copy queue moves run-time copy
        // work only; it changes no cached bytes or cache identity.
        {"BLACKWALL_BUFAHEAD_PRECOPY", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_CACHE_DUMP_DIR", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #628: the live frame capture observes the boundary calls only;
        // it changes no cached bytes and no cache identity.
        {"BLACKWALL_CAPTURE_FRAMES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_CAPTURE_PATH", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #747: the child run-state page carries run counters only and
        // changes no cached bytes and no cache identity.
        {"BLACKWALL_CHILD_RUN_STATE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_COMMIT_HEADROOM_FLOOR_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_COMMIT_VALVE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_COMMIT_VALVE_CEILING_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #575: the compute compiler containment changes how a faulted
        // compute state is answered at run time; it changes no cached bytes and
        // no cache identity.
        {"BLACKWALL_COMPUTE_FAULT_CONTAINMENT", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1008: the compute wave-plan uniform split changes the lifted
        // module bytes and is folded into the lift key.
        {"BLACKWALL_COMPUTE_WAVE_PLAN_SPLIT", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_CONSOLE_RESERVATION", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #833: the console sampler description is decoded into a host
        // sampler at a device call and changes no cached shader bytes and no
        // cache identity.
        {"BLACKWALL_CONSOLE_SAMPLER_DECODE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_CORES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_CPU_FLIGHT_RECORDER", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_D3D_DEBUG_ECHO", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_D3D_LOST_TRAP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_D3D12_DEBUG", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #944: the copy shape compatibility plan changes which copies
        // reach the host at run time; it changes no cached bytes and no cache
        // identity.
        {"BLACKWALL_D3D12X_CMDLIST_V5", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_D3D12X_COPY_COMPAT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_D3D12X_EXTENDED_SLOTS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_D3D12X_FORMAT_PARITY", WarmEnvCacheClass::kCacheAffecting},
        // Issue #928: the resolve validation plan changes which resolves reach
        // the host at run time; it changes no cached bytes and no cache identity.
        {"BLACKWALL_D3D12X_RESOLVE_VALIDATION", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_D3D12X_TRANSLATE", WarmEnvCacheClass::kCacheAffecting},
        // Issue #763: the shim recording path reads this once per process; the
        // recording is runtime only, so it invalidates no cached translation.
        {"BLACKWALL_DEFERRED_CMD_LISTS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #531 folds the probed view-heap limit into the lift cache key, so
        // changing this switch invalidates cached translations.
        // Issue #581: the shim reads this switch at retirement and at the poll site; a
        // retired resource proxy is destroyed from memory, so no cached translation changes.
        {"BLACKWALL_DEFERRED_RELEASE_QUEUE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DESCRIPTOR_HOST_LIMIT", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_DESCRIPTOR_MIRROR", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DEVPROXY_WATCH", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DIAG_IPC_CONTROL", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DIAG_IPC_ENDPOINT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DISABLE_ECOQOS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DRED", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DUMP_FRAME", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DUMP_FRAME_AT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_DXIL", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #994: the opt-in DXIL barrier/LDS passes change the lifted
        // compute module bytes and are folded into the lift key.
        {"BLACKWALL_DXIL_BARRIER_LDS", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_DXIL_DUMP_DIR", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1075: the finite legacy-multiply pass changes the emitted
        // module bytes and is folded into the lift key.
        {"BLACKWALL_DXIL_FINITE_LEGACY_MUL", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_DXIL_PASSTHROUGH", WarmEnvCacheClass::kCacheAffecting},
        // Issue #993: the register-pressure and wave-uniform passes change the
        // translated module bytes and are folded into the lift key.
        {"BLACKWALL_DXIL_REG_PRESSURE", WarmEnvCacheClass::kCacheAffecting},
        // Issue #1075: the store-provenance passes change the emitted module
        // bytes and are folded into the lift key.
        {"BLACKWALL_DXIL_STORE_PROVENANCE", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_DXIL_VALIDATE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_EMULATE_MESH_SHADERS", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_EVIDENCE_EXIT_CLASS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_EVIDENCE_OUT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_EVIDENCE_TIER", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FCAP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FENCE_WAIT_TIMEOUT_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FRAME_EVENT_PACING", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FRAME_LOG", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FRAME_LOG_GPU_US", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FRAME_LOG_PATH", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #649: the session metadata transport feeds the frame log only
        // and changes no cached bytes and no cache identity.
        {"BLACKWALL_FRAME_LOG_SESSION", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #617: the frame-stall watchdog only observes the present path
        // and exits; it changes no cached bytes and no cache identity.
        {"BLACKWALL_FRAME_STALL_GRACE_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FRAME_STALL_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_FRAME_STALL_REPORT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GBV", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_BACKEND", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_GPU_BARRIER_SCOPE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_BCPACK", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_DIFF", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_DUMP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_FLIGHT_RECORDER", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_PROBE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_SKIP_DISPATCH", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_STATE_SHADOW", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPU_UPLOAD", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #999: the small-buffer GPU_UPLOAD sub-allocator and the
        // background standing copy slabs are memory-policy choices over host
        // staging bytes; they change no cached shader bytes or cache identity.
        {"BLACKWALL_GPU_UPLOAD_SUBALLOC_SLABS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1078: the watchdog observes live values and changes no cached
        // bytes or cache identity.
        {"BLACKWALL_GPU_WATCHDOG", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GPUVA_FAULTS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GUEST_BP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GUEST_CPU_TOPOLOGY", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_GUEST_REGPROBE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_HDR10", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_HEADLESS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1204: the host memory class changes memory policy only and
        // no cached shader bytes or cache identity.
        {"BLACKWALL_HOST_MEMORY_CLASS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_HOST_WAVE", WarmEnvCacheClass::kCacheAffecting},
        // Issue #625: the diagnostic HUD observes the present path only; it
        // changes no cached bytes and no cache identity.
        {"BLACKWALL_HUD", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_HUD_IMAGE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_IMPACT_STATS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_IMPORT_ROUTING", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #998: immutable range tracking and list-close constant fills
        // move run-time copy work only; they change no cached bytes or identity.
        {"BLACKWALL_IMMUTABLE_RANGE_TRACKING", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #845: the device-slot answers change no cached bytes or cache
        // identity.
        {"BLACKWALL_INPUT_DEVICE_SLOTS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_INPUT_EVIDENCE", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #850: the poll cadence starts a background input sampler and
        // changes no cached bytes or cache identity.
        {"BLACKWALL_INPUT_POLL_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_IN_PROCESS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_INT3_SKIP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_KEPT_MIPS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_KEPT_MIPS_MB", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_LARGE_PAGES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_LDS_WAVE_FENCES", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_LEARNED_FALLBACK", WarmEnvCacheClass::kCacheAffecting},
        // Issue #930: the in-memory byte cap of the lift cache drops resident
        // copies only and reads them back from the unchanged disk entry; it
        // changes no cached bytes and no cache identity.
        {"BLACKWALL_LIFT_CACHE_DIR", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_LIFT_CACHE_MAX_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_LIFTER_TRACE_KIND", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_LIST_CLOSE_TRANSIENT_CONST", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_LOCALE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_LOOP_COUNTER_CAP", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_LOOP_PHI_WIRING", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_LOOP_REPORT", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_LOOP_SHAPE", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_LOW4G_CUSHION", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_MAX_FRAMES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_MEMORY_WAIT_WATCHER", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_MINIDUMP_DIR", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_MINIDUMP_KEEP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_MIP_RESIDENCY_GUARD", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_NET_HOST_SOCKETS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PACKAGE_DRIVE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PACKAGE_ROOT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_BOOK", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #997: cull-chain protection and the compile grace decide when a
        // state is dropped, skipped or held; they change no cached bytes and no
        // cache identity.
        // Issue #1224: the COM cache-record per-sweep target decides which held
        // states are evicted; it changes no cached bytes and no cache identity.
        {"BLACKWALL_PIPELINE_COM_SWEEP_TARGET", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_COMPILE_GRACE_FRAMES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_COMPILE_GRACE_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_COMPILE_JOBS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #753: the faulted-pipeline list is bookkeeping beside the warm
        // manifest; arming it changes no cached bytes and no cache identity.
        // Issue #642: the shader-family pre-request only queues work on the
        // pool; it changes no cached bytes and no cache identity.
        // Issue #996: the constant-specialized PSO twins are built beside the
        // generic state at draw time and change no cached bytes or cache identity.
        {"BLACKWALL_PIPELINE_CONST_SPECIALIZATION", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1219: the COM cache-record created-state ceiling refuses new
        // creations; it changes no cached bytes and no cache identity.
        {"BLACKWALL_PIPELINE_CREATED_CEILING", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1147: the VS digest skip and dump switches are diagnostics;
        // they change no cached bytes and no cache identity.
        {"BLACKWALL_PIPELINE_DUMP_VS_DIGEST", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_FAMILY_PREFETCH", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_FAULTED_LIST", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #593: the per-frame compile wait budget and the free-memory gate
        // for large compiles decide when a frame defers or refuses a compile;
        // they change no cached bytes and no cache identity.
        {"BLACKWALL_PIPELINE_FRAME_BUDGET_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_LARGE_COMPILE_KB", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_MEMORY_RESERVE_MB", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #616: the stall bound decides when a caller stops waiting for a
        // compile; it changes no cached bytes and no cache identity.
        {"BLACKWALL_PIPELINE_RECORD_CALL_CEILING", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_SKIP_VS_DIGEST", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_STALL_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_WAIT_MS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #576: the in-run preload reads the recorded book at device creation;
        // it changes no cached bytes and no cache identity.
        {"BLACKWALL_PIPELINE_WARMUP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIPELINE_WORKERS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIX3_EVENTS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIX3_TIMING", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PIXEL_LANE", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_PREFER_WARP", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_PRELOAD_CARD_TENTHS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PRELOAD_RAM_FLOOR_MB", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PRESENT_VSYNC", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PRESENT_PACE", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #577: the asynchronous blob writer and the read-ahead prefetch
        // change when and how blobs are read and written, never the cached
        // bytes or the cache identity.
        {"BLACKWALL_PSO_BLOB_ASYNC", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_BLOB_CACHE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_BLOB_PREFETCH", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_COMPILER_GUARD", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_CULL_CHAIN_PROTECT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_DUMP_DIR", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_EVICT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_HOTSET_DIR", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_OOM_GUARD", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1078: the sharded packfile layout is a storage policy; it is
        // keyed by the translation certificate, not the cache identity.
        {"BLACKWALL_PSO_PACKFILE_SHARDED", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_PSO_RESIDENT_MAX", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_RASTER_DUMP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_RDNA2_CLASS", WarmEnvCacheClass::kCacheAffecting},
        // Issue #644: the RDNA 2 driver hazard gates are folded into the lift
        // key, so changing the gate set invalidates cached translations.
        {"BLACKWALL_RDNA2_HAZARD_GATES", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_REAL_TITLE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_RESERVED_CORES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_RESIDENCY_HEARTBEAT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_RESIDENCY_HEARTBEAT_MS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #578: the residency priority policy assigns and demotes host
        // resource priorities; it changes no cached bytes and no cache identity.
        {"BLACKWALL_RESIDENCY_PRIORITY_POLICY", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_ROOT_BINDING_PROMOTION", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_RT_DUMP", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #751: the unbuilt-structure policy drops unbuilt ray work and
        // changes no shader or pipeline bytes, so it is runtime only.
        {"BLACKWALL_RT_UNBUILT_POLICY", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #588: the safe-mode switch itself is resolved once at boot; the
        // cache identity is carried by the mechanism switches it publishes as
        // 0 (for example BLACKWALL_D3D12X_TRANSLATE), each classified above.
        {"BLACKWALL_SAFE_MODE", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #759: the one-time retry flag resolves the same safe-mode set
        // one boot; it changes no cached bytes and no cache identity.
        {"BLACKWALL_SAFE_MODE_RETRY", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #742: the save evidence producer only counts save calls and
        // writes its document at run end; it changes no cached bytes and no
        // cache identity.
        {"BLACKWALL_SAVE_EVIDENCE_OUT", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #849: the second interrupt test point of the save journal,
        // read at use; it changes no warm-cache identity or cached bytes.
        {"BLACKWALL_SAVE_INTERRUPT_AFTER_PUBLISHED_BLOBS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SAVE_QUOTA_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SAVE_ROOT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SHADER_HEAP_CEILING", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SHADER_HEAP_LIMIT_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #639: the mode-register rule and the mid-block trap lowering are
        // folded into the lift key, so flipping the switch invalidates cached
        // translations.
        {"BLACKWALL_SHADER_MODE_TRAPS", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_SHADER_OVERRIDE_DIR", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_SHADOW_BUFFERS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SHADOW_SLAB_ALLOCATOR", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #754: the shared-memory spill guard is a memory-policy valve
        // over pool allocations; it changes no cached bytes and no identity.
        {"BLACKWALL_SHARED_MEMORY_SPILL_GUARD", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SKIP_BINK", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SMART_ADAPTER", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1001: thread scheduling only; no cached bytes or identity change.
        {"BLACKWALL_SOFT_CPUSET", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SPILL_ARENA", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SPILL_ARENA_BYTES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SPLIT_SUBMISSIONS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_STANDING_COPY_SLABS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_STATS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1110: the device-removal stop ends the run at the first
        // removal; it changes no cached bytes and no cache identity.
        {"BLACKWALL_STOP_ON_DEVICE_REMOVAL", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_STRUCTURAL_POLICY", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_SYNC_TRACE", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #772: the metadata buffer is written and bound at a table bind
        // and changes no cached shader bytes and no cache identity.
        {"BLACKWALL_TABLE_INDIRECTION_METADATA", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1001: task-graph scheduling only; no cached bytes or identity change.
        {"BLACKWALL_TASK_GRAPH_JOIN_WAKE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TEXTURE_DETILE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TEXTURE_STREAM_PRESSURE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TEXTURE_UPLOAD_DEBOUNCE_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_THREAD_PLACEMENT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_THREAD_PRIORITY", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1205: the title priority ceiling only schedules title threads;
        // no cached translation bytes or warm-cache identity change.
        {"BLACKWALL_THREAD_PRIORITY_CEILING", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_THREAD_SAMPLE_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TITLE_ID", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TLS_SLOT0_REDIRECT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TRACE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TRACE_AV", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TRIM_DRIVER_CACHE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_TRIM_SPARE_HEAP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_UAV_WRITEBACK", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #759: the marker directory is a boot-lifecycle path only; it
        // changes no cached bytes and no cache identity.
        {"BLACKWALL_UNCLEAN_END_DIR", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #564 sets the lift's unsupported-opcode option, which is folded
        // into the lift key, so changing this switch invalidates cached
        // translations of a program that uses an unlowered form.
        {"BLACKWALL_UNSUPPORTED_OPCODE_POLICY", WarmEnvCacheClass::kCacheAffecting},
        {"BLACKWALL_USER_XUID", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1078: the dynamic VRAM budget is a memory policy and changes
        // no cached shader bytes or cache identity.
        {"BLACKWALL_VRAM_DYNAMIC_BUDGET", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_VRAM_SLABS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1004: the descriptor buffer and push descriptor binding paths
        // change runtime binding work only; no cached bytes or identity change.
        {"BLACKWALL_VULKAN_DESCRIPTOR_BUFFERS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1005: the Vulkan slab/ReBAR sub-allocator, sparse virtual
        // arena and VRAM trimming are run-time memory policy choices; they
        // change no cached shader bytes and no warm-cache identity.
        {"BLACKWALL_VULKAN_MEMORY_SLABS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_VULKAN_PRESENT_TIMING", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_WAIT_HOLDER_PROBE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_WATCHDOG", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_WATCHDOG_POLL_MS", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_WATCHDOG_THRESHOLD_MS", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1151: the Win32 write redirection changes which path an open
        // lands on and writes its journal; no cached shader or pipeline bytes
        // and no warm-cache identity change.
        {"BLACKWALL_WIN32_WRITE_SAVE_ROOT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XAUDIO2_SILENT", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XGR_DISCOVER", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMA_NO_AVX2", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMA_SYNC_DECODE", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMEM_FILEBACKED", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMEM_HUGE_CODE_PAGES", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMEM_MAPPING", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMEM_OPEN_HEAP", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMEM_PROMOTION", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMEM_SECTION_DIR", WarmEnvCacheClass::kRuntimeOnly},
        {"BLACKWALL_XMEM_VEH_WATCH", WarmEnvCacheClass::kRuntimeOnly},
        // Issue #1077: the list-close indirect record zeroing writes run-time
        // argument buffers only; it changes no cached bytes or cache identity.
        {"BLACKWALL_ZERO_INDIRECT_AT_CLOSE", WarmEnvCacheClass::kRuntimeOnly},
    };
    return kClasses;
}

bool IsCacheAffectingEnvSwitch(std::string_view name) {
    for (const WarmEnvSwitchClass& entry : WarmEnvSwitchClassifications()) {
        if (name == entry.name) {
            return entry.cache_class == WarmEnvCacheClass::kCacheAffecting;
        }
    }
    return false;
}

// Issue #753: the warm cache identity digest. Only the switches classified
// cache-affecting above enter it, so a logging, pacing, memory-policy or path
// switch leaves the identity (and the faulted-pipeline list keyed by it)
// unchanged. Unset and an empty value read the same.
uint64_t WarmCacheIdentity() {
    uint64_t hash = kFnvOffset;
    hash = FoldString(hash, "blackwall.warm.identity/1");
    for (const WarmEnvSwitchClass& entry : WarmEnvSwitchClassifications()) {
        if (entry.cache_class != WarmEnvCacheClass::kCacheAffecting) continue;
        hash = FoldString(hash, entry.name);
        const char* value = std::getenv(entry.name);
        hash = FoldString(hash, value == nullptr ? "" : value);
    }
    return hash;
}

std::string WarmCacheFaultedListPath(const std::string& directory) {
    if (directory.empty()) return {};
    return (std::filesystem::path(directory) /
            std::string(kPipelineFaultedListFileName)).string();
}

std::string WarmCacheRefusalJournalPath(const std::string& directory) {
    if (directory.empty()) return {};
    return (std::filesystem::path(directory) /
            std::string(kPipelineRefusalJournalFileName)).string();
}

// ---------------------------------------------------------------------------
// Issue #584 - warm cache coverage report
// ---------------------------------------------------------------------------

namespace {

// A blob that passes its recorded check: present, readable, and matching the
// manifest's own kind, identity, size and digest. A corrupt or missing blob is
// counted by the caller and never fatal.
bool ArtifactBlobValid(const std::filesystem::path& dir, const std::string& name,
                       uint64_t* size_out,
                       const std::map<std::string, ArtifactRecord>& artifacts) {
    if (!IsBlackwallWarmArtifactName(name)) return false;
    const auto it = artifacts.find(name);
    if (it == artifacts.end()) return false;
    const ArtifactRecord& recorded = it->second;
    std::error_code ec;
    const std::filesystem::path file = dir / name;
    if (!std::filesystem::exists(file, ec)) return false;
    std::vector<uint8_t> content;
    if (!ReadWholeFile(file, content)) return false;
    const uint64_t size = static_cast<uint64_t>(content.size());
    const uint64_t digest = WarmManifestDigest64(content.data(), content.size());
    const bool matches = recorded.kind == ArtifactKind(name) &&
                         recorded.identity == ArtifactIdentity(name) &&
                         size == recorded.size && digest == recorded.digest;
    if (!matches) return false;
    if (size_out != nullptr) *size_out = size;
    return true;
}

}  // namespace

WarmCacheCoverageReport ComputeWarmCacheCoverage(const std::string& directory) {
    WarmCacheCoverageReport report;
    const std::filesystem::path dir(directory);
    const std::filesystem::path path = dir / std::string(kWarmManifestFileName);
    std::vector<uint8_t> bytes;
    if (!ReadWholeFile(path, bytes)) return report;
    const std::string text(bytes.begin(), bytes.end());

    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size()) {
        const size_t newline = text.find('\n', start);
        std::string line = newline == std::string::npos ? text.substr(start)
                                                        : text.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    if (lines.size() < 2 || lines.front() != kWarmManifestHeader) return report;
    const std::string& trailer = lines.back();
    constexpr std::string_view kTrailerPrefix = "# end ";
    uint64_t recorded_body = 0;
    if (trailer.size() != kTrailerPrefix.size() + 16 ||
        trailer.compare(0, kTrailerPrefix.size(), kTrailerPrefix) != 0 ||
        !ParseHex16(trailer.substr(kTrailerPrefix.size()), &recorded_body)) {
        return report;
    }
    std::string body;
    for (size_t i = 1; i + 1 < lines.size(); ++i) {
        body += lines[i];
        body.push_back('\n');
    }
    if (WarmManifestBodyDigest(body) != recorded_body) return report;

    // Collect the artifact records the manifest lists, keyed by name so a
    // duplicate name is counted once.
    std::map<std::string, ArtifactRecord> artifacts;
    std::vector<PipelineRecord> pipelines;
    for (size_t i = 1; i + 1 < lines.size(); ++i) {
        const std::vector<std::string> fields = SplitSpaces(lines[i]);
        if (fields.empty()) continue;
        if (fields[0] == "b") {
            ArtifactRecord record;
            if (ParseArtifactLine(fields, &record)) {
                artifacts.emplace(record.name, record);
            }
        } else if (fields[0] == "p") {
            PipelineRecord record;
            if (ParsePipelineLine(fields, &record)) {
                pipelines.push_back(std::move(record));
            }
        }
    }

    report.recorded_states = static_cast<uint64_t>(pipelines.size());

    // Blobs that pass their recorded check count their bytes toward blob_bytes.
    std::map<std::string, bool> blob_valid_cache;
    auto blob_valid = [&](const std::string& name) -> bool {
        const auto it = blob_valid_cache.find(name);
        if (it != blob_valid_cache.end()) return it->second;
        uint64_t size = 0;
        const bool ok = ArtifactBlobValid(dir, name, &size, artifacts);
        blob_valid_cache.emplace(name, ok);
        return ok;
    };

    report.blob_bytes = 0;
    for (const auto& [name, record] : artifacts) {
        uint64_t size = 0;
        if (ArtifactBlobValid(dir, name, &size, artifacts)) {
            report.blob_bytes += size;
        }
    }

    std::set<std::string> missing_or_corrupt;
    for (const PipelineRecord& record : pipelines) {
        bool missing = false;
        bool corrupt = false;
        const std::string* blobs[3] = {&record.entry.vs_blob, &record.entry.ps_blob,
                                       &record.entry.cs_blob};
        for (const std::string* blob : blobs) {
            if (blob->empty()) continue;
            if (!IsShaderBlobName(*blob) || artifacts.find(*blob) == artifacts.end()) {
                // A record naming a file Blackwall does not own is corrupt.
                corrupt = true;
                missing_or_corrupt.insert(*blob);
                continue;
            }
            std::error_code ec;
            if (!std::filesystem::exists(dir / *blob, ec)) {
                missing = true;
                missing_or_corrupt.insert(*blob);
                continue;
            }
            if (!blob_valid(*blob)) {
                corrupt = true;
                missing_or_corrupt.insert(*blob);
            }
        }
        // The pipeline's own digest over its entry and artifacts must match:
        // a mismatched pipeline record is corrupt even when its blobs hold.
        if (PipelineDigest(record.entry, artifacts) != record.digest) {
            corrupt = true;
        }
        WarmCacheStateStatus status = WarmCacheStateStatus::kHit;
        if (missing) {
            ++report.miss_count;
            status = WarmCacheStateStatus::kMiss;
        } else if (corrupt) {
            ++report.corrupt_count;
            status = WarmCacheStateStatus::kCorrupt;
        } else {
            ++report.hit_count;
        }
        report.states.push_back(WarmCacheStateCoverage{record.key, status});
    }

    report.missing_or_corrupt.assign(missing_or_corrupt.begin(),
                                     missing_or_corrupt.end());
    if (report.recorded_states > 0) {
        report.coverage_pct = (static_cast<double>(report.hit_count) * 100.0) /
                              static_cast<double>(report.recorded_states);
    }
    return report;
}

namespace {

// A tiny JSON writer used only by FormatWarmCacheCoverageJson: one member or
// item per line, two-space indentation, commas kept in BeginItem alone.
class CoverageJsonWriter {
public:
    void OpenObject() { OpenContainer('{'); }
    void OpenArray() { OpenContainer('['); }
    void CloseObject() { CloseContainer('}'); }
    void CloseArray() { CloseContainer(']'); }

    void Name(const char* name) {
        BeginItem();
        out_ += '"';
        out_ += JsonEscape(name != nullptr ? name : "");
        out_ += "\": ";
        pending_name_ = true;
    }

    void String(const std::string& text) { WriteValue('"' + JsonEscape(text) + '"'); }
    void Count(uint64_t value) { WriteValue(std::to_string(value)); }
    void Number(double value) { WriteValue(FormatFixed(value)); }
    void Bool(bool value) { WriteValue(value ? "true" : "false"); }

    void Field(const char* name, const std::string& text) { Name(name); String(text); }
    void Field(const char* name, uint64_t value) { Name(name); Count(value); }
    void Field(const char* name, double value) { Name(name); Number(value); }

    std::string Take() { return std::move(out_); }

private:
    static std::string JsonEscape(const std::string& text) {
        std::string out;
        out.reserve(text.size() + 2);
        for (const char ch : text) {
            switch (ch) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default: {
                    const auto byte = static_cast<unsigned char>(ch);
                    if (byte < 0x20) {
                        char escape[8] = {};
                        std::snprintf(escape, sizeof(escape), "\\u%04x", static_cast<unsigned>(byte));
                        out += escape;
                    } else {
                        out += ch;
                    }
                }
            }
        }
        return out;
    }

    static std::string FormatFixed(double value) {
        char text[64] = {};
        std::snprintf(text, sizeof(text), "%.6f", value);
        std::string s(text);
        if (s.find('.') != std::string::npos) {
            size_t last = s.find_last_not_of('0');
            // When the last non-zero digit is the decimal point, step past it
            // so we keep one trailing zero: 0.0 stays "0.0", 100.0 stays
            // "100.0" (never "0." / "100.").
            if (s[last] == '.') ++last;
            s.erase(last + 1);
        }
        return s;
    }

    void BeginItem() {
        if (need_comma_) {
            out_ += ',';
        }
        if (depth_ > 0) {
            out_ += '\n';
            out_.append(static_cast<size_t>(depth_) * 2, ' ');
        }
        need_comma_ = false;
    }

    void WriteValue(const std::string& json) {
        if (!pending_name_) {
            BeginItem();
        }
        pending_name_ = false;
        out_ += json;
        need_comma_ = true;
        if (!had_items_.empty()) {
            had_items_.back() = true;
        }
    }

    void OpenContainer(char open) {
        if (pending_name_) {
            pending_name_ = false;
        } else {
            BeginItem();
        }
        out_ += open;
        ++depth_;
        had_items_.push_back(false);
        need_comma_ = false;
    }

    void CloseContainer(char close) {
        const bool had_items = !had_items_.empty() && had_items_.back();
        if (!had_items_.empty()) {
            had_items_.pop_back();
        }
        --depth_;
        if (had_items) {
            out_ += '\n';
            out_.append(static_cast<size_t>(depth_) * 2, ' ');
        }
        out_ += close;
        need_comma_ = true;
        if (!had_items_.empty()) {
            had_items_.back() = true;
        }
    }

    std::string out_;
    std::vector<bool> had_items_;
    int depth_ = 0;
    bool need_comma_ = false;
    bool pending_name_ = false;
};

}  // namespace

namespace {

// The members shared by the standalone hot set document and the additive
// `hotset_coverage` member of the coverage document.
void WriteHotsetCoverageFields(CoverageJsonWriter& writer, const HotsetCoverageReport& report) {
    writer.Field("schema", report.schema);
    writer.Field("drawn_states", report.drawn_states);
    writer.Field("covered_drawn_states", report.covered_drawn_states);
    writer.Field("uncovered_drawn_states", report.uncovered_drawn_states);
    writer.Field("absent_drawn_states", report.absent_drawn_states);
    writer.Field("corrupt_drawn_states", report.corrupt_drawn_states);
    writer.Field("missing_drawn_states", report.missing_drawn_states);
    writer.Field("key_mismatch_drawn_states", report.key_mismatch_drawn_states);
    writer.Field("coverage_pct", report.coverage_pct);
    writer.Name("uncovered_hashes");
    writer.OpenArray();
    for (uint64_t hash : report.uncovered_hashes) {
        writer.String(Hex16(hash));
    }
    writer.CloseArray();
}

}  // namespace

std::string FormatWarmCacheCoverageJson(const WarmCacheCoverageReport& report,
                                        const HotsetCoverageReport* hotset_coverage) {
    CoverageJsonWriter writer;
    writer.OpenObject();
    writer.Field("schema", report.schema);
    writer.Field("recorded_states", report.recorded_states);
    writer.Field("hit_count", report.hit_count);
    writer.Field("miss_count", report.miss_count);
    writer.Field("corrupt_count", report.corrupt_count);
    writer.Field("blob_bytes", report.blob_bytes);
    writer.Field("coverage_pct", report.coverage_pct);
    writer.Name("missing_or_corrupt");
    writer.OpenArray();
    for (const std::string& name : report.missing_or_corrupt) {
        writer.String(name);
    }
    writer.CloseArray();
    if (hotset_coverage != nullptr) {
        writer.Name("hotset_coverage");
        writer.OpenObject();
        WriteHotsetCoverageFields(writer, *hotset_coverage);
        writer.CloseObject();
    }
    writer.CloseObject();
    return writer.Take();
}

// ---------------------------------------------------------------------------
// Issue #654 - drawn hot set coverage
// ---------------------------------------------------------------------------

namespace {

// The best of several manifest records for one key: a hit outranks a corrupt
// record, which outranks a record missing a blob.
int StateStatusRank(WarmCacheStateStatus status) {
    switch (status) {
        case WarmCacheStateStatus::kHit: return 0;
        case WarmCacheStateStatus::kCorrupt: return 1;
        case WarmCacheStateStatus::kMiss: return 2;
    }
    return 2;
}

}  // namespace

HotsetCoverageReport ComputeHotsetCoverage(const WarmCacheCoverageReport& report,
                                           const std::vector<HotsetEntry>& hotset) {
    HotsetCoverageReport out;
    std::map<uint64_t, WarmCacheStateStatus> best;
    for (const WarmCacheStateCoverage& state : report.states) {
        const auto it = best.find(state.key);
        if (it == best.end()) {
            best.emplace(state.key, state.status);
        } else if (StateStatusRank(state.status) < StateStatusRank(it->second)) {
            it->second = state.status;
        }
    }
    // A set sorts and deduplicates the hot set: a repeated drawn hash is one
    // state, and a zero hash is not a state. The manifest pipeline key recorded
    // beside a hash is folded into the same state; a repeated line with a key
    // fills in one the earlier line did not carry.
    std::map<uint64_t, uint64_t> drawn;
    for (const HotsetEntry& entry : hotset) {
        if (entry.hash == 0) continue;
        const auto inserted = drawn.emplace(entry.hash, entry.manifest_key);
        if (!inserted.second && inserted.first->second == 0 && entry.manifest_key != 0) {
            inserted.first->second = entry.manifest_key;
        }
    }
    out.drawn_states = static_cast<uint64_t>(drawn.size());
    for (const auto& [hash, manifest_key] : drawn) {
        const bool has_manifest_key = manifest_key != 0 && manifest_key != hash;
        if (has_manifest_key) ++out.key_mismatch_drawn_states;
        // Match on either identity the line carries: the draw-time digest and
        // the manifest pipeline key both name a record of `report`. When both
        // match records, the best status wins, the same rule duplicate records
        // of one key follow.
        bool matched = false;
        WarmCacheStateStatus status = WarmCacheStateStatus::kMiss;
        const auto consider = [&best, &matched, &status](uint64_t key) {
            const auto it = best.find(key);
            if (it == best.end()) return;
            if (!matched || StateStatusRank(it->second) < StateStatusRank(status)) {
                status = it->second;
            }
            matched = true;
        };
        consider(hash);
        if (has_manifest_key) consider(manifest_key);
        bool uncovered = false;
        if (!matched) {
            ++out.absent_drawn_states;
            uncovered = true;
        } else if (status == WarmCacheStateStatus::kHit) {
            ++out.covered_drawn_states;
        } else {
            if (status == WarmCacheStateStatus::kCorrupt) {
                ++out.corrupt_drawn_states;
            } else {
                ++out.missing_drawn_states;
            }
            uncovered = true;
        }
        if (uncovered && out.uncovered_hashes.size() < kMaxHotsetUncoveredHashes) {
            out.uncovered_hashes.push_back(hash);
        }
    }
    out.uncovered_drawn_states = out.drawn_states - out.covered_drawn_states;
    if (out.drawn_states > 0) {
        out.coverage_pct = (static_cast<double>(out.covered_drawn_states) * 100.0) /
                           static_cast<double>(out.drawn_states);
    }
    return out;
}

std::string FormatHotsetCoverageJson(const HotsetCoverageReport& report) {
    CoverageJsonWriter writer;
    writer.OpenObject();
    WriteHotsetCoverageFields(writer, report);
    writer.CloseObject();
    return writer.Take();
}

// ---------------------------------------------------------------------------
// Issue #577 - bounded read-ahead plan for the recorded per-state blobs
// ---------------------------------------------------------------------------

namespace {

// Splits the manifest text into lines, dropping a trailing carriage return.
std::vector<std::string> SplitManifestLines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size()) {
        const size_t newline = text.find('\n', start);
        std::string line = newline == std::string::npos ? text.substr(start)
                                                        : text.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    return lines;
}

// True when the manifest's header, trailer and body digest hold. On false the
// caller trusts no line of it.
bool ManifestIntegrityHolds(const std::vector<std::string>& lines) {
    if (lines.size() < 2 || lines.front() != kWarmManifestHeader) return false;
    const std::string& trailer = lines.back();
    constexpr std::string_view kTrailerPrefix = "# end ";
    uint64_t recorded_body = 0;
    if (trailer.size() != kTrailerPrefix.size() + 16 ||
        trailer.compare(0, kTrailerPrefix.size(), kTrailerPrefix) != 0 ||
        !ParseHex16(trailer.substr(kTrailerPrefix.size()), &recorded_body)) {
        return false;
    }
    std::string body;
    for (size_t i = 1; i + 1 < lines.size(); ++i) {
        body += lines[i];
        body.push_back('\n');
    }
    return WarmManifestBodyDigest(body) == recorded_body;
}

}  // namespace

WarmPsoBlobPrefetchPlan PlanWarmPsoBlobPrefetch(const std::string& directory,
                                               uint64_t max_bytes,
                                               uint64_t max_entries) {
    WarmPsoBlobPrefetchPlan plan;
    const std::filesystem::path path =
        std::filesystem::path(directory) / std::string(kWarmManifestFileName);
    std::vector<uint8_t> bytes;
    if (!ReadWholeFile(path, bytes)) return plan;
    plan.manifest_present = true;
    const std::string text(bytes.begin(), bytes.end());
    const std::vector<std::string> lines = SplitManifestLines(text);
    if (!ManifestIntegrityHolds(lines)) {
        plan.manifest_damaged = true;
        return plan;
    }
    for (size_t i = 1; i + 1 < lines.size(); ++i) {
        const std::vector<std::string> fields = SplitSpaces(lines[i]);
        if (fields.empty() || fields[0] != "b") continue;
        ArtifactRecord record;
        if (!ParseArtifactLine(fields, &record)) continue;
        if (record.kind != "psoblob") continue;
        // The name must be a name Blackwall itself writes for the identity the
        // line records, so a hand-edited line cannot point the read-ahead at
        // another file in the directory.
        if (ArtifactKind(record.name) != "psoblob" ||
            ArtifactIdentity(record.name) != record.identity) {
            continue;
        }
        ++plan.listed;
        if (max_entries != 0 && plan.selected >= max_entries) {
            ++plan.left_out;
            continue;
        }
        if (record.size > max_bytes ||
            record.size > max_bytes - plan.selected_bytes) {
            ++plan.left_out;
            continue;
        }
        WarmPsoBlobRecord out;
        out.name = record.name;
        out.key = record.identity;
        out.size = record.size;
        out.digest = record.digest;
        plan.entries.push_back(std::move(out));
        ++plan.selected;
        plan.selected_bytes += record.size;
    }
    return plan;
}

const std::vector<SyntheticShaderBlob>& SyntheticShaderBlobSet() {
    // Issue #841: mirrors tests/fixtures/warm-cache/blobs.txt. The keys are
    // synthetic identities and the bytes are generic fixture text; no binary
    // and no title data.
    static const std::vector<SyntheticShaderBlob> kBlobs = {
        {0x000000000000a001ull, "shader-000000000000a001.bin", "blackwall-fixture-blob-a"},
        {0x000000000000a002ull, "shader-000000000000a002.bin", "blackwall-fixture-blob-b"},
        {0x000000000000a003ull, "shader-000000000000a003.bin", "blackwall-fixture-blob-c"},
        {0x000000000000a004ull, "shader-000000000000a004.bin", "blackwall-fixture-blob-d"},
    };
    return kBlobs;
}

}  // namespace blackwall::gpu
