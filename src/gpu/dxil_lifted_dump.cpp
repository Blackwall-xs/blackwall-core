// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// #412: lifted module dump dedup by content hash plus first-hit bound
// accounting, so truncation at 4096 distinct files is never silent.

#include "blackwall/gpu/dxil_lifted_dump.h"

#include <algorithm>
#include <cstdio>

namespace blackwall {

DxilLiftedDumpSink::DxilLiftedDumpSink() = default;
DxilLiftedDumpSink::~DxilLiftedDumpSink() = default;

uint64_t DxilLiftedDumpSink::Fnv1a(const void* data, size_t len) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ull;
    }
    return h;
}

std::string DxilLiftedDumpSink::DumpDir() {
    const char* dir = std::getenv("BLACKWALL_DXIL_DUMP_DIR");
    if (dir == nullptr || dir[0] == '\0') return {};
    return dir;
}

bool DxilLiftedDumpSink::Write(uint32_t record_index, uint32_t block_index,
                               const void* lifted, size_t lifted_size) {
    if (lifted == nullptr || lifted_size == 0u) return false;
    const std::string dir = DumpDir();
    if (dir.empty()) return false;

    const uint64_t hash = Fnv1a(lifted, lifted_size);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!written_hashes_.insert(hash).second) {
        ++duplicates_;
        return false;
    }
    if (written_ >= kMaxFiles) {
        ++refused_;
        if (!bound_hit_) {
            bound_hit_ = true;
            std::fprintf(stderr,
                         "[Blackwall][d3d12_xs] dxil dump bound hit: %u distinct "
                         "containers written, %u duplicates dropped, further "
                         "distinct containers refused\n",
                         written_, duplicates_);
        }
        return false;
    }

    char path[4096] = {};
    std::snprintf(path, sizeof(path), "%s\\dxil-rec%u-blk%u-lifted.bin", dir.c_str(),
                  record_index, block_index);
    FILE* out = std::fopen(path, "wb");
    if (out == nullptr) {
        ++refused_;
        if (!bound_hit_) {
            bound_hit_ = true;
            std::fprintf(stderr,
                         "[Blackwall][d3d12_xs] dxil dump bound hit: %u distinct "
                         "containers written, %u duplicates dropped, further "
                         "distinct containers refused\n",
                         written_, duplicates_);
        }
        return false;
    }
    const size_t wrote = std::fwrite(lifted, 1, lifted_size, out);
    std::fclose(out);
    if (wrote != lifted_size) {
        std::remove(path);
        ++refused_;
        if (!bound_hit_) {
            bound_hit_ = true;
            std::fprintf(stderr,
                         "[Blackwall][d3d12_xs] dxil dump bound hit: %u distinct "
                         "containers written, %u duplicates dropped, further "
                         "distinct containers refused\n",
                         written_, duplicates_);
        }
        return false;
    }

    ++written_;
    return true;
}

bool LoopCapReportSink::Record(uint64_t program_hash,
                               const std::vector<uint32_t>& loop_indices) {
    return Record(program_hash, loop_indices, 0u);
}

bool LoopCapReportSink::Record(uint64_t program_hash,
                               const std::vector<uint32_t>& loop_indices,
                               uint32_t exempt_loops) {
    return Record(program_hash, loop_indices, exempt_loops, 0u);
}

bool LoopCapReportSink::Record(uint64_t program_hash,
                               const std::vector<uint32_t>& loop_indices,
                               uint32_t exempt_loops, uint32_t helper_lane_exits) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (programs_.find(program_hash) != programs_.end()) return false;
    if (programs_.size() >= kMaxPrograms) {
        ++refused_;
        return false;
    }
    std::vector<uint32_t> sorted = loop_indices;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    entries_ += static_cast<uint32_t>(sorted.size());
    exempt_entries_ += exempt_loops;
    helper_lane_exit_entries_ += helper_lane_exits;
    programs_.emplace(program_hash, std::move(sorted));
    exempt_.emplace(program_hash, exempt_loops);
    helper_lane_exits_.emplace(program_hash, helper_lane_exits);
    return true;
}

uint32_t LoopCapReportSink::programs() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint32_t>(programs_.size());
}

uint32_t LoopCapReportSink::entries() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_;
}

uint32_t LoopCapReportSink::exempt_entries() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return exempt_entries_;
}

uint32_t LoopCapReportSink::helper_lane_exit_entries() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return helper_lane_exit_entries_;
}

uint32_t LoopCapReportSink::refused() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return refused_;
}

bool LoopCapReportSink::Reported(uint64_t program_hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return programs_.find(program_hash) != programs_.end();
}

std::vector<uint32_t> LoopCapReportSink::LoopsOf(uint64_t program_hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = programs_.find(program_hash);
    if (it == programs_.end()) return {};
    return it->second;
}

uint32_t LoopCapReportSink::ExemptOf(uint64_t program_hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = exempt_.find(program_hash);
    if (it == exempt_.end()) return 0u;
    return it->second;
}

uint32_t LoopCapReportSink::HelperLaneExitsOf(uint64_t program_hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = helper_lane_exits_.find(program_hash);
    if (it == helper_lane_exits_.end()) return 0u;
    return it->second;
}

std::string FormatLoopCapReportLine(uint64_t program_hash,
                                    const std::vector<uint32_t>& loop_indices) {
    char head[64] = {};
    std::snprintf(head, sizeof(head), "loop cap report: program %016llx loops",
                  static_cast<unsigned long long>(program_hash));
    std::string line = head;
    if (loop_indices.empty()) {
        line += " none";
        return line;
    }
    for (size_t i = 0; i < loop_indices.size(); ++i) {
        char part[24] = {};
        std::snprintf(part, sizeof(part), "%s%u", i == 0 ? " " : ",", loop_indices[i]);
        line += part;
    }
    return line;
}

std::string FormatLoopCapReportLine(uint64_t program_hash,
                                    const std::vector<uint32_t>& loop_indices,
                                    uint32_t exempt_loops) {
    return FormatLoopCapReportLine(program_hash, loop_indices, exempt_loops, 0u);
}

std::string FormatLoopCapReportLine(uint64_t program_hash,
                                    const std::vector<uint32_t>& loop_indices,
                                    uint32_t exempt_loops,
                                    uint32_t helper_lane_exit_tests) {
    std::string line = FormatLoopCapReportLine(program_hash, loop_indices);
    char tail[64] = {};
    std::snprintf(tail, sizeof(tail), " exempt %u helper_exit %u", exempt_loops,
                  helper_lane_exit_tests);
    line += tail;
    return line;
}

}  // namespace blackwall
