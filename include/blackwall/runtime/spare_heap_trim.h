// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The periodic spare-heap trim worker (issue #752).
//
// `SpareHeapTrimmer` in `include/blackwall/gpu/coherence.h` is the gate and the
// accounting: it calls the four pools' own `Trim` methods only while the card
// usage reading is at or past its target, the tick interval has elapsed and a
// pool has stayed idle past the age threshold. This layer is the periodic
// caller: the pump that reads the switch fresh on every tick, and the worker
// thread that ticks it every `kSpareHeapTrimTickMs`.
//
// The switch `BLACKWALL_TRIM_SPARE_HEAP` is opt-in: only the exact value "1"
// arms it, read fresh on every consultation. A pool owner registers its pool's
// probe (its spare-bytes reading and its Trim) with RegisterSpareHeapTrimProbe
// and notes each touch with NoteSpareHeapTrimPoolTouched; with no probe
// registered the worker ticks the gate and trims nothing. Register once: the
// worker keeps the probe and calls its `spare_reading` on every tick, so a
// probe without a live reading keeps whatever `spare_bytes` it was given.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "blackwall/gpu/coherence.h"

namespace blackwall::runtime {

// True when BLACKWALL_TRIM_SPARE_HEAP is the exact string "1". Absent, empty,
// "0", "on", "true", " 1", "11" and anything else leave the trimmer off.
bool SpareHeapTrimEnabled();

// The pump: one SpareHeapTrimmer whose switch is read fresh on every tick, so
// a run with the switch unset never calls a pool's Trim.
class SpareHeapTrimPump {
public:
    using LogSink = std::function<void(const std::string& line)>;

    explicit SpareHeapTrimPump(uint64_t card_target_bytes = 0,
                               gpu::SpareHeapTrimConfig base = {});

    // One tick of the pump. The switch is read from the environment; the
    // reading, the clock and the probes are the caller's.
    gpu::SpareHeapTrimResult Tick(uint64_t now_ms, uint64_t usage_bytes,
                                  const std::vector<gpu::SpareHeapPoolProbe>& pools);
    void NotePoolTouched(gpu::SpareHeapPool pool, uint64_t now_ms);
    gpu::SpareHeapTrimStats GetStats() const;
    // With no sink set a pass that trimmed or skipped a pool writes one
    // `[Blackwall][spare-trim]` line to stderr.
    void SetLogSink(LogSink sink);
    uint64_t card_target_bytes() const noexcept { return card_target_bytes_; }

private:
    uint64_t card_target_bytes_ = 0;
    gpu::SpareHeapTrimConfig base_{};
    gpu::SpareHeapTrimmer trimmer_;
};

// The pool probes the worker ticks against. Registering stores the probe for
// the worker, which reads `spare_reading` on every tick (register once with a
// live reading, not a snapshot); registering replaces an earlier probe of the
// same pool kind. ClearSpareHeapTrimProbes drops every probe, so call it before
// destroying a pool a probe points at.
void RegisterSpareHeapTrimProbe(const gpu::SpareHeapPoolProbe& probe);
void ClearSpareHeapTrimProbes();

// Records that `pool` served work just now, so the worker's idle age counts
// from here. Does nothing when the worker is not running.
void NoteSpareHeapTrimPoolTouched(gpu::SpareHeapPool pool);

// Starts the periodic worker when BLACKWALL_TRIM_SPARE_HEAP is the exact value
// "1". Each tick reads the card usage from `usage_reading` (empty reads the
// tracked GPU allocation bytes of the XMem page registry) and ticks the pump
// against the registered probes. Returns true when the worker is running
// afterwards; calling it again while it runs returns true without starting a
// second thread. Returns false when the switch is off.
bool StartSpareHeapTrimmer(uint64_t card_target_bytes,
                           std::function<uint64_t()> usage_reading = {});

// Stops the worker and joins its thread. Safe to call when it never started.
void StopSpareHeapTrimmer();

// True between a successful StartSpareHeapTrimmer and StopSpareHeapTrimmer.
bool SpareHeapTrimmerRunning();

}  // namespace blackwall::runtime
