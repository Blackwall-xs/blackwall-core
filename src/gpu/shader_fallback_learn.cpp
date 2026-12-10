// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/shader_fallback_learn.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace blackwall::gpu {

namespace {

constexpr char kMagic[4] = {'B', 'W', 'L', 'F'};
// magic, version, count.
constexpr size_t kHeaderBytes = sizeof(kMagic) + 4 + 4;
// hash, reason, removals.
constexpr size_t kEntryBytes = 8 + 4 + 4;

void WriteU32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

void WriteU64(std::vector<uint8_t>& out, uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<uint8_t>((value >> shift) & 0xFFu));
    }
}

uint32_t ReadU32(const uint8_t* bytes) {
    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
}

uint64_t ReadU64(const uint8_t* bytes) {
    uint64_t value = 0;
    for (int i = 7; i >= 0; --i) {
        value = (value << 8) | static_cast<uint64_t>(bytes[i]);
    }
    return value;
}

bool IsKnownReason(uint32_t reason) {
    return reason <= static_cast<uint32_t>(ShaderStallReason::kBarrierStall);
}

}  // namespace

const char* ShaderStallReasonName(ShaderStallReason reason) {
    switch (reason) {
        case ShaderStallReason::kUnknown: return "unknown";
        case ShaderStallReason::kDeviceHung: return "device-hung";
        case ShaderStallReason::kDeviceRemoved: return "device-removed";
        case ShaderStallReason::kPageFault: return "page-fault";
        case ShaderStallReason::kBarrierStall: return "barrier-stall";
    }
    return "unknown";
}

ShaderStallReason StallReasonOfRemoval(int32_t removal_reason, uint64_t page_fault_va,
                                       uint32_t stalled_op, bool stalled_op_known) {
    // A page fault is the strongest evidence DRED offers, so it wins over the
    // reason the host reported. `DXGI_ERROR_DEVICE_HUNG` is the hang, and a
    // stalled command whose op is the barrier (45) or the resource barrier (15)
    // is the shape a broken barrier lowering has.
    if (page_fault_va != 0) return ShaderStallReason::kPageFault;
    if (stalled_op_known && (stalled_op == 45u || stalled_op == 15u)) {
        return ShaderStallReason::kBarrierStall;
    }
    // `DXGI_ERROR_DEVICE_HUNG`.
    if (static_cast<uint32_t>(removal_reason) == 0x887A0006u) {
        return ShaderStallReason::kDeviceHung;
    }
    if (removal_reason == 0) return ShaderStallReason::kUnknown;
    return ShaderStallReason::kDeviceRemoved;
}

bool LearnedShaderFallback::Load(const std::string& path) {
    entries_.clear();
    if (path.empty()) return false;
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
    if (bytes.size() < kHeaderBytes) return false;
    if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) return false;
    const uint32_t version = ReadU32(bytes.data() + sizeof(kMagic));
    if (version != kFormatVersion) return false;
    const uint32_t count = ReadU32(bytes.data() + sizeof(kMagic) + 4);
    if (count > kMaxEntries) return false;
    if (bytes.size() != kHeaderBytes + static_cast<size_t>(count) * kEntryBytes) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* record = bytes.data() + kHeaderBytes + static_cast<size_t>(i) * kEntryBytes;
        LearnedShaderEntry entry;
        entry.shader_hash = ReadU64(record);
        const uint32_t reason = ReadU32(record + 8);
        if (!IsKnownReason(reason)) return false;
        entry.reason = static_cast<ShaderStallReason>(reason);
        entry.removals = ReadU32(record + 12);
        if (entry.shader_hash == 0) return false;
        entries_.push_back(entry);
    }
    return true;
}

bool LearnedShaderFallback::Save(const std::string& path) const {
    if (path.empty()) return false;
    std::error_code ec;
    const std::filesystem::path target(path);
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(kHeaderBytes + entries_.size() * kEntryBytes);
    bytes.insert(bytes.end(), kMagic, kMagic + sizeof(kMagic));
    WriteU32(bytes, kFormatVersion);
    WriteU32(bytes, static_cast<uint32_t>(entries_.size()));
    for (const LearnedShaderEntry& entry : entries_) {
        WriteU64(bytes, entry.shader_hash);
        WriteU32(bytes, static_cast<uint32_t>(entry.reason));
        WriteU32(bytes, entry.removals);
    }
    // The bytes are written beside the file and moved over it, so a reader that
    // opens the table while it is being learned either sees the old table or the
    // new one, never half of either.
    const std::filesystem::path temporary = target.string() + ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        file.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        file.flush();
        if (!file) return false;
    }
    std::filesystem::rename(temporary, target, ec);
    if (ec) {
        // A platform that refuses to replace an existing file gets the old one
        // removed first, which is the only window where no table exists at all.
        ec.clear();
        std::filesystem::remove(target, ec);
        ec.clear();
        std::filesystem::rename(temporary, target, ec);
        if (ec) {
            std::filesystem::remove(temporary, ec);
            return false;
        }
    }
    return true;
}

bool LearnedShaderFallback::Record(uint64_t shader_hash, ShaderStallReason reason) {
    if (shader_hash == 0) return false;
    for (LearnedShaderEntry& entry : entries_) {
        if (entry.shader_hash != shader_hash) continue;
        entry.reason = reason;
        if (entry.removals != 0xFFFFFFFFu) ++entry.removals;
        return true;
    }
    if (entries_.size() < kMaxEntries) {
        entries_.push_back(LearnedShaderEntry{shader_hash, reason, 1});
        return true;
    }
    // Full: the entry named by the fewest removals goes, which keeps the shader
    // that keeps hanging. Ties go to the first one recorded.
    auto weakest = entries_.begin();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->removals < weakest->removals) weakest = it;
    }
    *weakest = LearnedShaderEntry{shader_hash, reason, 1};
    return true;
}

bool LearnedShaderFallback::Contains(uint64_t shader_hash) const {
    for (const LearnedShaderEntry& entry : entries_) {
        if (entry.shader_hash == shader_hash) return true;
    }
    return false;
}

ShaderStallReason LearnedShaderFallback::ReasonOf(uint64_t shader_hash) const {
    for (const LearnedShaderEntry& entry : entries_) {
        if (entry.shader_hash == shader_hash) return entry.reason;
    }
    return ShaderStallReason::kUnknown;
}

std::string LearnedShaderFallback::DefaultPath() {
    const char* named = std::getenv("BLACKWALL_LEARNED_FALLBACK");
    if (named != nullptr && named[0] != '\0') return named;
    const char* local = std::getenv("LOCALAPPDATA");
    if (local == nullptr || local[0] == '\0') return std::string();
    return std::filesystem::path(local).append("Blackwall").append("learned_fallback.bin").string();
}

rdna2::LiftOptions ApplyLearnedQuadFallback(const LearnedShaderFallback* learned,
                                            uint64_t shader_hash, rdna2::HwStage stage,
                                            rdna2::LiftOptions options) {
    if (learned == nullptr || shader_hash == 0) return options;
    if (stage != rdna2::HwStage::Ps) return options;
    if (!learned->Contains(shader_hash)) return options;
    options.quad_helper_lanes = rdna2::LiftOptions::QuadHelperLanes::kImmediateExit;
    return options;
}

}  // namespace blackwall::gpu
