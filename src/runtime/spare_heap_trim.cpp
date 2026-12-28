// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/spare_heap_trim.h"

#include <algorithm>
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
    if (gpu::SpareHeapTrimSwitchIsOn(std::getenv(gpu::kSpareHeapTrimEnvVar))) return true;
    // Issue #1204: the low-RAM host class arms the trimmer without the switch.
    const std::string name(gpu::kHostMemoryClassEnvVar);
    const gpu::HostMemoryClassLimits limits = gpu::ResolveHostMemoryClassLimits(
        std::getenv(name.c_str()), gpu::QueryHostPhysicalRamBytes());
    return limits.spare_heap_trim_arms;
}

SpareHeapTrimPump::SpareHeapTrimPump(uint64_t card_target_bytes,
                                     gpu::SpareHeapTrimConfig base)
    : card_target_bytes_(card_target_bytes), base_(base) {
    // Issue #1204: the class decides the idle release window and whether the
    // trimmer arms. With the class not armed the base config is today's.
    host_memory_limits_ = gpu::ResolveHostMemoryClassForProcess();
    base_.card_target_bytes = card_target_bytes_;
    base_.idle_age_ms = static_cast<uint64_t>(host_memory_limits_.idle_release_seconds) * 1000ull;
    base_.enabled = false;
    trimmer_.Configure(base_);
}

gpu::SpareHeapTrimResult SpareHeapTrimPump::Tick(
    uint64_t now_ms, uint64_t usage_bytes,
    const std::vector<gpu::SpareHeapPoolProbe>& pools) {
    gpu::SpareHeapTrimConfig config = base_;
    const std::string name(gpu::kHostMemoryClassEnvVar);
    const gpu::HostMemoryClassLimits limits = gpu::ResolveHostMemoryClassLimits(
        std::getenv(name.c_str()), gpu::QueryHostPhysicalRamBytes());
    config.card_target_bytes = card_target_bytes_;
    config.idle_age_ms = static_cast<uint64_t>(limits.idle_release_seconds) * 1000ull;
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
uint32_t g_device_registrations[gpu::kSpareHeapPoolCount] = {};

std::vector<gpu::SpareHeapPoolProbe>::iterator FindProbeLocked(gpu::SpareHeapPool pool) {
    return std::find_if(g_worker_probes.begin(), g_worker_probes.end(),
                        [pool](const gpu::SpareHeapPoolProbe& probe) {
                            return probe.pool == pool;
                        });
}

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

bool RegisterSpareHeapTrimProbe(const gpu::SpareHeapPoolProbe& probe) {
    const size_t index = static_cast<size_t>(probe.pool);
    if (index >= gpu::kSpareHeapPoolCount) return false;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    if (FindProbeLocked(probe.pool) != g_worker_probes.end()) return false;
    g_worker_probes.push_back(probe);
    return true;
}

bool UnregisterSpareHeapTrimProbe(gpu::SpareHeapPool pool) {
    const size_t index = static_cast<size_t>(pool);
    if (index >= gpu::kSpareHeapPoolCount) return false;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    const auto it = FindProbeLocked(pool);
    if (it == g_worker_probes.end()) return false;
    g_worker_probes.erase(it);
    return true;
}

uint32_t SpareHeapTrimProbeRegistrationCount() {
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    return static_cast<uint32_t>(g_worker_probes.size());
}

uint32_t SpareHeapTrimProbeRegistrationCount(gpu::SpareHeapPool pool) {
    const size_t index = static_cast<size_t>(pool);
    if (index >= gpu::kSpareHeapPoolCount) return 0;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    return FindProbeLocked(pool) == g_worker_probes.end() ? 0u : 1u;
}

void ClearSpareHeapTrimProbes() {
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    g_worker_probes.clear();
    for (uint32_t& count : g_device_registrations) count = 0;
}

bool AcquireSpareHeapTrimProbeForDevice(const gpu::SpareHeapPoolProbe& probe) {
    const size_t index = static_cast<size_t>(probe.pool);
    if (index >= gpu::kSpareHeapPoolCount) return false;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    g_device_registrations[index] += 1;
    if (g_device_registrations[index] > 1) return true;
    if (FindProbeLocked(probe.pool) == g_worker_probes.end()) {
        g_worker_probes.push_back(probe);
    }
    return true;
}

bool ReleaseSpareHeapTrimProbeForDevice(gpu::SpareHeapPool pool) {
    const size_t index = static_cast<size_t>(pool);
    if (index >= gpu::kSpareHeapPoolCount) return false;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    if (g_device_registrations[index] == 0) return false;
    g_device_registrations[index] -= 1;
    if (g_device_registrations[index] != 0) return true;
    const auto it = FindProbeLocked(pool);
    if (it != g_worker_probes.end()) g_worker_probes.erase(it);
    return true;
}

uint32_t SpareHeapTrimDeviceRegistrationCount(gpu::SpareHeapPool pool) {
    const size_t index = static_cast<size_t>(pool);
    if (index >= gpu::kSpareHeapPoolCount) return 0;
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    return g_device_registrations[index];
}

uint32_t SpareHeapTrimDeviceRegistrationCount() {
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    uint32_t total = 0;
    for (uint32_t count : g_device_registrations) total += count;
    return total;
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
