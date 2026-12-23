// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>

// Process-local shared state for the diagnostics primitives (issues #1000 and
// #1010). blackwall_core is a static library linked into the runner and into
// every shim DLL, so a plain static in one of its translation units gives each
// module its own copy. The arming flags and the process recorder slots live in
// one pagefile-backed mapping named after the process id instead, so arming a
// probe in blackwall.exe arms the same probe in d3d12_xs.dll and every other
// shim loaded into the process.

namespace blackwall {
class CpuFlightRecorder;
}

namespace blackwall::gpu::capture {
class GpuBurstFlightRecorder;
}

namespace blackwall::diag_process {

// The state shared by every module of the process. Every field is an atomic
// that stays lock free on the target, because a shim hot path touches it on
// every frame.
struct DiagProcessSharedState {
    // Bit 0: the wait-holder probe is armed. Bit 1: the switch was resolved.
    // Both bits travel in one word so arming and resolving cannot race.
    std::atomic<uint32_t> wait_probe_state{0};
    std::atomic<bool> cpu_flight_armed{false};
    std::atomic<bool> cpu_flight_resolved{false};
    std::atomic<blackwall::CpuFlightRecorder*> cpu_flight_recorder{nullptr};
    std::atomic<bool> gpu_flight_armed{false};
    std::atomic<bool> gpu_flight_resolved{false};
    std::atomic<blackwall::gpu::capture::GpuBurstFlightRecorder*> gpu_flight_recorder{nullptr};
};

static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "the shared diagnostics state must stay lock free");
static_assert(std::atomic<bool>::is_always_lock_free,
              "the shared diagnostics state must stay lock free");
static_assert(std::atomic<void*>::is_always_lock_free,
              "the shared diagnostics state must stay lock free");

// The process-wide shared state, mapped on first use. A host that refuses the
// mapping still gets a module-local instance with the same fields.
DiagProcessSharedState& SharedDiagState() noexcept;

}  // namespace blackwall::diag_process
