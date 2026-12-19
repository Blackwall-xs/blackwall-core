// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/spare_heap_trim.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "blackwall/runtime/memory_telemetry.h"

namespace blackwall::runtime {

bool SpareHeapTrimEnabled() {
    return gpu::SpareHeapTrimSwitchIsOn(std::getenv(gpu::kSpareHeapTrimEnvVar));
}

SpareHeapTrimPump::SpareHeapTrimPump(uint64_t card_target_bytes,
                                     gpu::SpareHeapTrimConfig base)
    : card_target_bytes_(card_target_bytes), base_(base) {
    base_.card_target_bytes = card_target_bytes_;
    base_.enabled = false;
    trimmer_.Configure(base_);
}

gpu::SpareHeapTrimResult SpareHeapTrimPump::Tick(
    uint64_t now_ms, uint64_t usage_bytes,
    const std::vector<gpu::SpareHeapPoolProbe>& pools) {
    gpu::SpareHeapTrimConfig config = base_;
    config.card_target_bytes = card_target_bytes_;
    config.enabled = SpareHeapTrimEnabled();
    trimmer_.Configure(config);
    return trimmer_.Tick(now_ms, usage_bytes, pools);
}

void SpareHeapTrimPump::NotePoolTouched(gpu::SpareHeapPool pool, uint64_t now_ms) {
    trimmer_.NotePoolTouched(pool, now_ms);
}

gpu::SpareHeapTrimStats SpareHeapTrimPump::GetStats() const { return trimmer_.GetStats(); }

void SpareHeapTrimPump::SetLogSink(LogSink sink) { trimmer_.SetLogSink(std::move(sink)); }

namespace {

std::mutex g_worker_mutex;
std::condition_variable g_worker_cv;
bool g_worker_stop = false;
bool g_worker_running = false;
std::thread g_worker;
std::shared_ptr<SpareHeapTrimPump> g_worker_pump;
std::vector<gpu::SpareHeapPoolProbe> g_worker_probes;

uint64_t SteadyNowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void WorkerLoop(std::shared_ptr<SpareHeapTrimPump> pump,
                std::function<uint64_t()> usage_reading) {
    for (;;) {
        std::vector<gpu::SpareHeapPoolProbe> probes;
        {
            std::unique_lock<std::mutex> lock(g_worker_mutex);
            const bool stopped = g_worker_cv.wait_for(
                lock, std::chrono::milliseconds(gpu::kSpareHeapTrimTickMs),
                [] { return g_worker_stop; });
            if (stopped || g_worker_stop) return;
            probes = g_worker_probes;
        }
        const uint64_t usage = usage_reading ? usage_reading() : SampleTrackedGpuAllocationBytes();
        (void)pump->Tick(SteadyNowMs(), usage, probes);
    }
}

}  // namespace

void RegisterSpareHeapTrimProbe(const gpu::SpareHeapPoolProbe& probe) {
    const size_t index = static_cast<size_t>(probe.pool);
    if (index >= gpu::kSpareHeapPoolCount) return;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    for (gpu::SpareHeapPoolProbe& existing : g_worker_probes) {
        if (existing.pool == probe.pool) {
            existing = probe;
            return;
        }
    }
    g_worker_probes.push_back(probe);
}

void ClearSpareHeapTrimProbes() {
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    g_worker_probes.clear();
}

void NoteSpareHeapTrimPoolTouched(gpu::SpareHeapPool pool) {
    std::shared_ptr<SpareHeapTrimPump> pump;
    {
        std::lock_guard<std::mutex> lock(g_worker_mutex);
        pump = g_worker_pump;
    }
    const uint64_t now_ms = SteadyNowMs();
    if (pump) pump->NotePoolTouched(pool, now_ms);
}

bool StartSpareHeapTrimmer(uint64_t card_target_bytes,
                           std::function<uint64_t()> usage_reading) {
    if (!SpareHeapTrimEnabled()) return false;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    if (g_worker_running) return true;
    g_worker_stop = false;
    g_worker_pump = std::make_shared<SpareHeapTrimPump>(card_target_bytes);
    std::shared_ptr<SpareHeapTrimPump> pump = g_worker_pump;
    g_worker = std::thread([pump, usage_reading = std::move(usage_reading)]() {
        WorkerLoop(pump, usage_reading);
    });
    g_worker_running = true;
    return true;
}

void StopSpareHeapTrimmer() {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(g_worker_mutex);
        if (!g_worker_running) return;
        g_worker_stop = true;
        worker = std::move(g_worker);
    }
    g_worker_cv.notify_all();
    if (worker.joinable()) worker.join();
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    g_worker_running = false;
    g_worker_pump.reset();
}

bool SpareHeapTrimmerRunning() {
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    return g_worker_running;
}

}  // namespace blackwall::runtime
