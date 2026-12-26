// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The memory figures the periodic `[STATS]` summary carries, the tracked GPU
// allocation reading, and the long-run growth check of issue #582.
//
// The process side says what the runner costs (working set and private commit,
// current and peak, in bytes and whole MiB); the system side says what is left
// on the machine (available physical RAM and available commit charge). The
// whole-MiB fields keep the `[STATS]` line short, and the byte fields are what
// the frame and session reports record.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace blackwall {

struct MemoryTelemetry {
    // Process working set (RSS on other platforms), whole MiB.
    uint64_t ram_mb = 0;
    // Process private commit charge, whole MiB.
    uint64_t committed_mb = 0;
    // System available physical RAM, whole MiB.
    uint64_t pc_ram_free_mb = 0;
    // System available commit charge (RAM plus page file not yet committed), whole MiB.
    uint64_t pc_commit_free_mb = 0;

    // The same process figures in bytes, plus the operating system's lifetime
    // peaks (GetProcessMemoryInfo's PeakWorkingSetSize and PeakPagefileUsage on
    // Windows). A platform that cannot answer one leaves it zero.
    uint64_t rss_bytes = 0;
    uint64_t peak_rss_bytes = 0;
    uint64_t commit_bytes = 0;
    uint64_t peak_commit_bytes = 0;

    // GPU allocation bytes the runner tracks through the shared XMem page
    // registry (ranges registered as GPU-visible).
    uint64_t tracked_gpu_bytes = 0;
    // Issue #1015: the largest tracked GPU allocation reading observed over the
    // run. A sampler that keeps no running maximum leaves it zero and the
    // memory document falls back to the instantaneous reading.
    uint64_t peak_tracked_gpu_bytes = 0;

    // Issue #1206: the counted upload bytes a texture released mid-read
    // returned to the upload queue, and the releases that returned them. Both
    // are process-wide totals sampled from the coherence ledger and stay zero
    // until a release gives bytes back.
    uint64_t upload_bytes_returned = 0;
    uint64_t upload_release_returns = 0;
};

// Samples the host figures from the operating system. A figure the host cannot
// answer stays zero rather than being guessed.
MemoryTelemetry SampleMemoryTelemetry();

// The GPU allocation bytes currently registered as GPU-visible in the shared
// XMem page registry.
uint64_t SampleTrackedGpuAllocationBytes();

// Formats the four whole-MiB figures as one line fragment, unchanged from the
// pre-#582 format:
//   ram_mb=N committed_mb=N pc_ram_free_mb=N pc_commit_free_mb=N
// Issue #1206: a give-back adds ` upload_bytes_returned=N
// upload_release_returns=M` to the fragment. A run with no give-back prints
// neither field, so its line is the one it was.
std::string FormatMemoryTelemetry(const MemoryTelemetry& telemetry);

// ---------------------------------------------------------------------------
// Long-run memory growth check (issue #582)
// ---------------------------------------------------------------------------

// The default tolerance above which monotonic growth is reported, and the
// fewest samples a drift needs before a trend is read from it.
inline constexpr uint64_t kMemoryGrowthToleranceBytes = 16ull * 1024ull * 1024ull;
inline constexpr size_t kMemoryGrowthMinSamples = 3;

// One sample of the three tracked quantities.
struct MemoryGrowthSample {
    uint64_t rss_bytes = 0;
    uint64_t commit_bytes = 0;
    uint64_t tracked_gpu_bytes = 0;
};

// One quantity's drift over the samples recorded so far. `drift_bytes` is the
// signed change from the first sample to the last; `peak_bytes` is the largest
// reading seen. `monotonic_growth` is true only when the samples never fell,
// at least one rose, there are at least min_samples of them, and the total
// rise is strictly greater than tolerance_bytes.
struct MemoryMetricDrift {
    uint64_t first_bytes = 0;
    uint64_t last_bytes = 0;
    uint64_t peak_bytes = 0;
    int64_t drift_bytes = 0;
    bool monotonic = false;
    bool above_tolerance = false;
    bool monotonic_growth = false;
};

struct MemoryGrowthReport {
    uint64_t samples = 0;
    MemoryMetricDrift rss;
    MemoryMetricDrift commit;
    MemoryMetricDrift tracked_gpu;
    bool growth_detected = false;
};

// The pure math behind the tracker: true when `samples` has at least
// `min_samples` entries, is non-decreasing throughout, rises at least once,
// and its last value is more than `tolerance_bytes` above its first. A drop
// (a freed allocation) makes the series non-monotonic, so the answer is false.
bool DetectMonotonicGrowth(const std::vector<uint64_t>& samples,
                           uint64_t tolerance_bytes,
                           size_t min_samples = kMemoryGrowthMinSamples) noexcept;

// Accumulates samples in O(1) memory and reports the drift per quantity. A run
// that allocates steadily above tolerance is flagged; a run whose allocations
// are freed falls out of the monotonic condition and is not flagged.
class MemoryGrowthTracker {
public:
    explicit MemoryGrowthTracker(uint64_t tolerance_bytes = kMemoryGrowthToleranceBytes) noexcept;

    void Reset() noexcept;
    void Record(const MemoryGrowthSample& sample) noexcept;

    uint64_t sample_count() const noexcept { return samples_; }
    MemoryGrowthReport Report() const noexcept;

private:
    uint64_t tolerance_bytes_ = kMemoryGrowthToleranceBytes;
    uint64_t samples_ = 0;
    uint64_t first_[3] = {};
    uint64_t last_[3] = {};
    uint64_t peak_[3] = {};
    bool monotonic_[3] = {true, true, true};
    bool increased_[3] = {false, false, false};
};

}  // namespace blackwall
