// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>

namespace blackwall {

// Content-addressed dedup sink for lifted DXIL module dumps (#412).
//
// Writes each distinct container (by FNV-1a content hash of the container
// bytes) once into BLACKWALL_DXIL_DUMP_DIR, bounded at 4096 distinct files.
// Duplicate containers of an already-written hash are dropped without counting
// against the bound, so a default boot that hands over >7674 blocks hashing to
// ~183 distinct containers fills ~183 files instead of truncating at 4096.
//
// Emits one clear stderr line the first time the bound is hit, so truncation
// is never silent. All state lives on the instance so the sink is unit-testable
// (a fresh instance per test), while the shim keeps one static sink for the
// run.
class DxilLiftedDumpSink {
public:
    static constexpr uint32_t kMaxFiles = 4096u;

    DxilLiftedDumpSink();
    ~DxilLiftedDumpSink();

    DxilLiftedDumpSink(const DxilLiftedDumpSink&) = delete;
    DxilLiftedDumpSink& operator=(const DxilLiftedDumpSink&) = delete;

    // Writes `lifted` (`lifted_size` bytes) as a distinct container when its
    // FNV-1a content hash has not been written before and the bound has not
    // been reached. Returns true when the bytes were written to a new file,
    // false when dropped (duplicate hash, bound reached, or dump dir unset).
    //
    // The file is named `dxil-rec<record_index>-blk<block_index>-lifted.bin`
    // under BLACKWALL_DXIL_DUMP_DIR, matching the name the offline batch
    // (`blackwall_dxil_batch --dir`) walks.
    bool Write(uint32_t record_index, uint32_t block_index, const void* lifted,
               size_t lifted_size);

    uint32_t written() const noexcept { return written_; }
    // Containers dropped because they were duplicates of an already-written
    // container.
    uint32_t duplicates() const noexcept { return duplicates_; }
    // Distinct containers refused because the bound was already reached.
    uint32_t refused() const noexcept { return refused_; }
    // Total writes that did not produce a new file (duplicates + refused).
    uint32_t dropped() const noexcept { return duplicates_ + refused_; }
    // True once the bound has been hit (and the first-hit log line emitted).
    bool bound_hit() const noexcept { return bound_hit_; }

private:
    static uint64_t Fnv1a(const void* data, size_t len);
    static std::string DumpDir();

    mutable std::mutex mutex_;
    std::unordered_set<uint64_t> written_hashes_;
    uint32_t written_ = 0;
    uint32_t duplicates_ = 0;
    uint32_t refused_ = 0;
    bool bound_hit_ = false;
};

}  // namespace blackwall
