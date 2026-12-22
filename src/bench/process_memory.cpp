// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M2: the process memory a run and each of its rungs use.
//
// On Windows the numbers come from `GetProcessMemoryInfo` and its
// `PROCESS_MEMORY_COUNTERS_EX` block, which is the one source the operating
// system offers for working set, commit and page faults. On a platform without
// it the reader falls back to `/proc/self/status` and reports `measured` false
// when even that is absent, so a zero is never read as a reading.

#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <psapi.h>
#endif

#include "blackwall/bench/benchmark.h"
#include "blackwall/runtime/memory_telemetry.h"

namespace blackwall::bench {

ProcessMemorySample ParseLinuxProcessMemoryStatusText(const char* text) noexcept {
    ProcessMemorySample sample{};
    if (text == nullptr) {
        return sample;
    }
    bool have_rss = false;
    bool have_peak = false;
    const char* cursor = text;
    while (*cursor != '\0') {
        const char* end = std::strchr(cursor, '\n');
        const size_t length = end != nullptr ? static_cast<size_t>(end - cursor)
                                             : std::strlen(cursor);
        char line[256] = {};
        const size_t copied = length < sizeof(line) - 1 ? length : sizeof(line) - 1;
        std::memcpy(line, cursor, copied);
        const auto parse_kb = [](const char* text_line, const char* key, uint64_t& out) {
            const size_t key_length = std::strlen(key);
            if (std::strncmp(text_line, key, key_length) != 0) {
                return false;
            }
            const char* digits = text_line + key_length;
            while (*digits == ' ' || *digits == '\t') {
                ++digits;
            }
            if (*digits < '0' || *digits > '9') {
                return false;
            }
            uint64_t value = 0;
            while (*digits >= '0' && *digits <= '9') {
                value = value * 10ull + static_cast<uint64_t>(*digits - '0');
                ++digits;
            }
            out = value * 1024ull;
            return true;
        };
        uint64_t value = 0;
        if (parse_kb(line, "VmRSS:", value)) {
            sample.rss_bytes = value;
            have_rss = true;
        } else if (parse_kb(line, "VmHWM:", value)) {
            sample.peak_rss_bytes = value;
            have_peak = true;
        }
        if (end == nullptr) {
            break;
        }
        cursor = end + 1;
    }
    if (have_rss) {
        sample.peak_rss_bytes = have_peak ? sample.peak_rss_bytes : sample.rss_bytes;
        // Commit has no direct twin in /proc/self/status, so it stays zero
        // instead of being guessed from RSS; measured says which fields have a
        // real reading (VmRSS and VmHWM).
        sample.measured = true;
    }
    return sample;
}

ProcessMemorySample SampleProcessMemory() noexcept {
    ProcessMemorySample sample{};
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters)) != 0) {
        sample.rss_bytes = static_cast<uint64_t>(counters.WorkingSetSize);
        sample.peak_rss_bytes = static_cast<uint64_t>(counters.PeakWorkingSetSize);
        sample.commit_bytes = static_cast<uint64_t>(counters.PrivateUsage);
        sample.peak_commit_bytes = static_cast<uint64_t>(counters.PeakPagefileUsage);
        sample.page_faults = static_cast<uint64_t>(counters.PageFaultCount);
        sample.measured = true;
    }
#else
    // Linux exposes VmRSS and VmHWM in /proc/self/status as kilobytes. Commit
    // has no direct twin there, so it stays zero instead of being guessed from
    // RSS.
    std::FILE* status = std::fopen("/proc/self/status", "r");
    if (status != nullptr) {
        char buffer[8192] = {};
        const size_t read = std::fread(buffer, 1, sizeof(buffer) - 1, status);
        std::fclose(status);
        buffer[read] = '\0';
        sample = ParseLinuxProcessMemoryStatusText(buffer);
    }
#endif
    sample.tracked_gpu_bytes = blackwall::SampleTrackedGpuAllocationBytes();
    return sample;
}

void ProcessMemorySampler::Reset() noexcept {
    *this = ProcessMemorySampler{};
}

void ProcessMemorySampler::Sample() noexcept {
    Record(SampleProcessMemory());
}

void ProcessMemorySampler::Record(const ProcessMemorySample& sample) noexcept {
    // An unmeasured reading is not a sample of zero: it is an absent reading,
    // and counting it would report a peak of zero for a platform that has no
    // number to give.
    if (!sample.measured) {
        return;
    }
    if (!have_first_) {
        first_ = sample;
        have_first_ = true;
    }
    last_ = sample;
    ++samples_;
    measured_ = true;
    if (sample.rss_bytes > observed_peak_rss_bytes_) {
        observed_peak_rss_bytes_ = sample.rss_bytes;
    }
    if (sample.commit_bytes > observed_peak_commit_bytes_) {
        observed_peak_commit_bytes_ = sample.commit_bytes;
    }
    if (sample.peak_rss_bytes > peak_rss_bytes_) {
        peak_rss_bytes_ = sample.peak_rss_bytes;
    }
    if (sample.peak_commit_bytes > peak_commit_bytes_) {
        peak_commit_bytes_ = sample.peak_commit_bytes;
    }
    tracked_gpu_bytes_ = sample.tracked_gpu_bytes;
    if (sample.tracked_gpu_bytes > peak_tracked_gpu_bytes_) {
        peak_tracked_gpu_bytes_ = sample.tracked_gpu_bytes;
    }
}

ProcessMemoryReport ProcessMemorySampler::Report() const noexcept {
    ProcessMemoryReport report{};
    report.samples = samples_;
    report.measured = measured_;
    report.rss_bytes = last_.rss_bytes;
    report.commit_bytes = last_.commit_bytes;
    report.peak_rss_bytes = peak_rss_bytes_;
    report.peak_commit_bytes = peak_commit_bytes_;
    report.tracked_gpu_bytes = tracked_gpu_bytes_;
    report.peak_tracked_gpu_bytes = peak_tracked_gpu_bytes_;
    report.observed_peak_rss_bytes = observed_peak_rss_bytes_;
    report.observed_peak_commit_bytes = observed_peak_commit_bytes_;
    report.page_faults = (have_first_ && last_.page_faults >= first_.page_faults)
                             ? last_.page_faults - first_.page_faults
                             : 0;
    return report;
}

}  // namespace blackwall::bench
