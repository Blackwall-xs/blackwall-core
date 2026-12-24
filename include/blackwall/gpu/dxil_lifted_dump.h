// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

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

// Issue #527: the host loop-cap report sink.  Opt-in through
// BLACKWALL_LOOP_REPORT=1 (read by the lifter), a lift records the program's
// code digest and the indices of the loops whose emitted guard can leave at the
// stage-scaled cap.  Each program is stored and named once; a second lift of
// the same program is a no-op, so a boot's report is one line per program.
// Distinct programs are bounded at kMaxPrograms (matching the dump sink) so a
// long report-on run cannot grow the map without limit; further programs are
// counted in refused() and dropped.
class LoopCapReportSink {
public:
    static constexpr uint32_t kMaxPrograms = 4096u;

    LoopCapReportSink() = default;
    ~LoopCapReportSink() = default;

    LoopCapReportSink(const LoopCapReportSink&) = delete;
    LoopCapReportSink& operator=(const LoopCapReportSink&) = delete;

    // Records the capped loop indices of one program.  Returns true the first
    // time `program_hash` is recorded, false when the program was already
    // reported (its stored loop list is left as it was) or when the bound was
    // already reached (the program is counted in refused() and dropped).
    bool Record(uint64_t program_hash, const std::vector<uint32_t>& loop_indices);
    // The same, also recording how many loops of the program the literal-counted
    // exemption took off the cap (issue #840): the cap report then names the
    // exempt count beside the capped loop indices.
    bool Record(uint64_t program_hash, const std::vector<uint32_t>& loop_indices,
                uint32_t exempt_loops);
    // The same, also recording how many helper-lane loop exit tests the lift
    // emitted for the program (issue #1157): the cap report then names the
    // helper-lane exit count beside the exempt count.
    bool Record(uint64_t program_hash, const std::vector<uint32_t>& loop_indices,
                uint32_t exempt_loops, uint32_t helper_lane_exits);

    // How many distinct programs were recorded, and the total loop entries.
    uint32_t programs() const noexcept;
    uint32_t entries() const noexcept;
    // Total exempt loops recorded across the programs.
    uint32_t exempt_entries() const noexcept;
    // Total helper-lane loop exit tests recorded across the programs.
    uint32_t helper_lane_exit_entries() const noexcept;
    // Distinct programs refused because the bound was already reached.
    uint32_t refused() const noexcept;
    bool Reported(uint64_t program_hash) const;
    std::vector<uint32_t> LoopsOf(uint64_t program_hash) const;
    uint32_t ExemptOf(uint64_t program_hash) const;
    uint32_t HelperLaneExitsOf(uint64_t program_hash) const;

private:
    mutable std::mutex mutex_;
    std::map<uint64_t, std::vector<uint32_t>> programs_;
    std::map<uint64_t, uint32_t> exempt_;
    std::map<uint64_t, uint32_t> helper_lane_exits_;
    uint32_t entries_ = 0;
    uint32_t exempt_entries_ = 0;
    uint32_t helper_lane_exit_entries_ = 0;
    uint32_t refused_ = 0;
};

// One report line for a program: the program hash in sixteen lowercase hex
// digits followed by each capped loop index, sorted and comma separated.
std::string FormatLoopCapReportLine(uint64_t program_hash,
                                    const std::vector<uint32_t>& loop_indices);
// The same line with the count of loops the literal-counted exemption took off
// the cap appended as ` exempt <n>` (issue #840).
std::string FormatLoopCapReportLine(uint64_t program_hash,
                                    const std::vector<uint32_t>& loop_indices,
                                    uint32_t exempt_loops);
// The same line with the helper-lane loop exit test count appended as
// ` helper_exit <n>` (issue #1157).  The three-argument form above reports zero.
std::string FormatLoopCapReportLine(uint64_t program_hash,
                                    const std::vector<uint32_t>& loop_indices,
                                    uint32_t exempt_loops,
                                    uint32_t helper_lane_exit_tests);

}  // namespace blackwall
