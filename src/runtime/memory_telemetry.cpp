// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/memory_telemetry.h"

#include <cstdio>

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

}  // namespace

MemoryTelemetry SampleMemoryTelemetry() {
    MemoryTelemetry telemetry;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters)) != 0) {
        telemetry.ram_mb = BytesToMiB(static_cast<uint64_t>(counters.WorkingSetSize));
        telemetry.committed_mb = BytesToMiB(static_cast<uint64_t>(counters.PrivateUsage));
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
    return telemetry;
}

std::string FormatMemoryTelemetry(const MemoryTelemetry& telemetry) {
    char line[160] = {};
    std::snprintf(line, sizeof(line),
                  "ram_mb=%llu committed_mb=%llu pc_ram_free_mb=%llu pc_commit_free_mb=%llu",
                  static_cast<unsigned long long>(telemetry.ram_mb),
                  static_cast<unsigned long long>(telemetry.committed_mb),
                  static_cast<unsigned long long>(telemetry.pc_ram_free_mb),
                  static_cast<unsigned long long>(telemetry.pc_commit_free_mb));
    return std::string(line);
}

}  // namespace blackwall
