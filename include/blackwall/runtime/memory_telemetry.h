// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The memory figures the periodic `[STATS]` summary carries.
//
// The process side says what the runner costs (working set and private commit);
// the system side says what is left on the machine (available physical RAM and
// available commit charge). All four are whole mebibytes so a log line stays
// short and a long run's summary is easy to compare across frames.

#include <cstdint>
#include <string>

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
};

// Samples the four figures from the host operating system. A figure the host
// cannot answer stays zero rather than being guessed.
MemoryTelemetry SampleMemoryTelemetry();

// Formats the four figures as one line fragment:
//   ram_mb=N committed_mb=N pc_ram_free_mb=N pc_commit_free_mb=N
std::string FormatMemoryTelemetry(const MemoryTelemetry& telemetry);

}  // namespace blackwall
