// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// #412: lifted module dump dedup by content hash plus first-hit bound
// accounting, so truncation at 4096 distinct files is never silent.

#include "blackwall/gpu/dxil_lifted_dump.h"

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

}  // namespace blackwall
