// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/memory_telemetry.h"

#include <algorithm>
#include <climits>
#include <cstdio>

#include "blackwall/gpu/coherence.h"
#include "blackwall/kernel/xmem_mapping.h"

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace blackwall {

namespace {

uint64_t BytesToMiB(uint64_t bytes) {
    // Rounded to the nearest whole MiB, so a nearly full megabyte does not read
    // as the lower value.
    return (bytes + (1024ull * 1024ull) / 2ull) / (1024ull * 1024ull);
}

const uint64_t& SampleMetric(const MemoryGrowthSample& sample, size_t index) noexcept {
    switch (index) {
        case 0: return sample.rss_bytes;
        case 1: return sample.commit_bytes;
        default: return sample.tracked_gpu_bytes;
    }
}

MemoryMetricDrift ComputeDrift(uint64_t samples, uint64_t first, uint64_t last, uint64_t peak,
                               bool monotonic, bool increased, uint64_t tolerance_bytes) noexcept {
    MemoryMetricDrift drift;
    drift.first_bytes = first;
    drift.last_bytes = last;
    drift.peak_bytes = peak;
    if (last >= first) {
        const uint64_t rise = last - first;
        drift.drift_bytes = rise > static_cast<uint64_t>(INT64_MAX)
                                ? INT64_MAX
                                : static_cast<int64_t>(rise);
        drift.above_tolerance = rise > tolerance_bytes;
    } else {
        const uint64_t fall = first - last;
        drift.drift_bytes = fall > static_cast<uint64_t>(INT64_MAX)
                                ? INT64_MIN
                                : -static_cast<int64_t>(fall);
        drift.above_tolerance = false;
    }
    drift.monotonic = monotonic && increased;
    drift.monotonic_growth = samples >= 2 && drift.monotonic && drift.above_tolerance;
    return drift;
}

}  // namespace

MemoryTelemetry SampleMemoryTelemetry() {
    MemoryTelemetry telemetry;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters)) != 0) {
        telemetry.rss_bytes = static_cast<uint64_t>(counters.WorkingSetSize);
        telemetry.peak_rss_bytes = static_cast<uint64_t>(counters.PeakWorkingSetSize);
        telemetry.commit_bytes = static_cast<uint64_t>(counters.PrivateUsage);
        telemetry.peak_commit_bytes = static_cast<uint64_t>(counters.PeakPagefileUsage);
        telemetry.ram_mb = BytesToMiB(telemetry.rss_bytes);
        telemetry.committed_mb = BytesToMiB(telemetry.commit_bytes);
    }
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0) {
        telemetry.pc_ram_free_mb = BytesToMiB(static_cast<uint64_t>(status.ullAvailPhys));
        telemetry.pc_commit_free_mb = BytesToMiB(static_cast<uint64_t>(status.ullAvailPageFile));
    }
#else
    // The portable fallback has no host memory telemetry; leave the figures zero.
#endif
    telemetry.tracked_gpu_bytes = SampleTrackedGpuAllocationBytes();
    // Issue #1206: the counted upload bytes the coherence give-back returned
    // to the upload queue, and the releases that returned them.
    const gpu::UploadByteGiveBackTotals give_back = gpu::SampleUploadByteGiveBackTotals();
    telemetry.upload_bytes_returned = give_back.upload_bytes_returned;
    telemetry.upload_release_returns = give_back.upload_release_returns;
    return telemetry;
}

uint64_t SampleTrackedGpuAllocationBytes() {
    return SharedXMemPageRegistry().Snapshot().gpu_bytes;
}

std::string FormatMemoryTelemetry(const MemoryTelemetry& telemetry) {
    char line[160] = {};
    std::snprintf(line, sizeof(line),
                  "ram_mb=%llu committed_mb=%llu pc_ram_free_mb=%llu pc_commit_free_mb=%llu",
                  static_cast<unsigned long long>(telemetry.ram_mb),
                  static_cast<unsigned long long>(telemetry.committed_mb),
                  static_cast<unsigned long long>(telemetry.pc_ram_free_mb),
                  static_cast<unsigned long long>(telemetry.pc_commit_free_mb));
    std::string fragment(line);
    // Issue #1206: the give-back fields appear only once a release returned
    // counted upload bytes, so a run with no give-back prints the line it
    // printed before.
    if (telemetry.upload_bytes_returned != 0 || telemetry.upload_release_returns != 0) {
        char give_back[128] = {};
        std::snprintf(give_back, sizeof(give_back),
                      " upload_bytes_returned=%llu upload_release_returns=%llu",
                      static_cast<unsigned long long>(telemetry.upload_bytes_returned),
                      static_cast<unsigned long long>(telemetry.upload_release_returns));
        fragment += give_back;
    }
    return fragment;
}

bool DetectMonotonicGrowth(const std::vector<uint64_t>& samples, uint64_t tolerance_bytes,
                           size_t min_samples) noexcept {
    if (samples.size() < min_samples || samples.size() < 2) {
        return false;
    }
    bool increased = false;
    for (size_t index = 1; index < samples.size(); ++index) {
        if (samples[index] < samples[index - 1]) {
            return false;
        }
        if (samples[index] > samples[index - 1]) {
            increased = true;
        }
    }
    if (!increased || samples.back() <= samples.front()) {
        return false;
    }
    return samples.back() - samples.front() > tolerance_bytes;
}

MemoryGrowthTracker::MemoryGrowthTracker(uint64_t tolerance_bytes) noexcept
    : tolerance_bytes_(tolerance_bytes) {}

void MemoryGrowthTracker::Reset() noexcept {
    *this = MemoryGrowthTracker(tolerance_bytes_);
}

void MemoryGrowthTracker::Record(const MemoryGrowthSample& sample) noexcept {
    for (int metric = 0; metric < 3; ++metric) {
        const size_t index = static_cast<size_t>(metric);
        const uint64_t value = SampleMetric(sample, index);
        if (samples_ == 0) {
            first_[index] = value;
            last_[index] = value;
            peak_[index] = value;
            monotonic_[index] = true;
            increased_[index] = false;
            continue;
        }
        if (value < last_[index]) {
            monotonic_[index] = false;
        } else if (value > last_[index]) {
            increased_[index] = true;
        }
        last_[index] = value;
        peak_[index] = std::max(peak_[index], value);
    }
    ++samples_;
}

MemoryGrowthReport MemoryGrowthTracker::Report() const noexcept {
    MemoryGrowthReport report;
    report.samples = samples_;
    const auto build = [&](size_t index) {
        MemoryMetricDrift drift = ComputeDrift(samples_, first_[index], last_[index], peak_[index],
                                               monotonic_[index], increased_[index],
                                               tolerance_bytes_);
        if (samples_ < kMemoryGrowthMinSamples) {
            drift.monotonic_growth = false;
        }
        return drift;
    };
    report.rss = build(0);
    report.commit = build(1);
    report.tracked_gpu = build(2);
    report.growth_detected =
        report.rss.monotonic_growth || report.commit.monotonic_growth ||
        report.tracked_gpu.monotonic_growth;
    return report;
}

}  // namespace blackwall
