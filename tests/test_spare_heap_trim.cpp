// Issue #927 - the VRAM slab pool's spare-heap probe, its bounded Trim and the
// counted device-lifetime registration. Device-free: the pool is the real
// device-free VramSlabPool, the clock and card usage reading are fakes, and the
// probe registry is driven with no worker thread.
#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/runtime/spare_heap_trim.h"

using namespace blackwall::gpu;

namespace {

constexpr uint64_t kKiB = 1024;
constexpr uint64_t kMiB = 1024 * 1024;

size_t At(SpareHeapPool pool) { return static_cast<size_t>(pool); }

void ResetSwitch() {
    // Issue #1204: pin today's default so the low-RAM host class does not arm
    // the trimmer on a small test host.
    _putenv_s("BLACKWALL_HOST_MEMORY_CLASS", "off");
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "");
}

SpareHeapPoolProbe MakeSlabProbe(VramSlabPool& pool) {
    SpareHeapPoolProbe probe;
    probe.pool = SpareHeapPool::kVramSlabs;
    probe.spare_reading = [&pool]() { return pool.SpareBytes(); };
    probe.trim = [&pool]() {
        return pool.TrimBounded(kSpareHeapTrimMaxBytesPerPass);
    };
    return probe;
}

void TestSpareBytesAndBoundedTrim() {
    VramSlabPool pool;
    SX_REQUIRE(pool.SpareBytes() == 0);
    SX_REQUIRE(pool.TrimBounded(0) == 0);

    VramSlabBlock block;
    SX_REQUIRE(pool.Allocate(256, block).ok());
    // A slab with a block in flight is not spare.
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);
    SX_REQUIRE(pool.SpareBytes() == 0);
    SX_REQUIRE(pool.TrimBounded(kSpareHeapTrimMaxBytesPerPass) == 0);
    SX_REQUIRE(pool.Release(block).ok());
    SX_REQUIRE(pool.SpareBytes() == kVramSlabBytes);
    SX_REQUIRE(pool.IsSlabTrimmed(block.slab) == false);
    SX_REQUIRE(pool.Trim() == kVramSlabBytes);
    SX_REQUIRE(pool.GetStats().committed_bytes == 0);

    // Two empty slabs: a bounded Trim gives back only one slab's worth.
    std::vector<VramSlabBlock> slabs;
    const uint64_t blocks_per_slab = kVramSlabBytes / (64 * kKiB);
    for (uint64_t i = 0; i < blocks_per_slab * 2 + 1; ++i) {
        VramSlabBlock made;
        SX_REQUIRE(pool.Allocate(64 * kKiB, made).ok());
        slabs.push_back(made);
    }
    for (uint64_t i = 0; i < blocks_per_slab * 2; ++i) {
        SX_REQUIRE(pool.Release(slabs[i]).ok());
    }
    SX_REQUIRE(pool.SpareBytes() == 2 * kVramSlabBytes);
    const uint64_t bounded = pool.TrimBounded(kVramSlabBytes);
    SX_REQUIRE(bounded == kVramSlabBytes);
    SX_REQUIRE(pool.SpareBytes() == kVramSlabBytes);
    SX_REQUIRE(pool.GetStats().committed_bytes == 2 * kVramSlabBytes);
    SX_REQUIRE(pool.IsSlabTrimmed(slabs[0].slab) == true);
    SX_REQUIRE(pool.IsSlabTrimmed(slabs[blocks_per_slab * 2].slab) == false);
    SX_REQUIRE(pool.Trim() == kVramSlabBytes);
    SX_REQUIRE(pool.SpareBytes() == 0);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);
    SX_REQUIRE(pool.Release(slabs[blocks_per_slab * 2]).ok());
    SX_REQUIRE(pool.Trim() == kVramSlabBytes);
    SX_REQUIRE(pool.GetStats().committed_bytes == 0);
}

void TestPumpGatesOnPressureAndIdleAge() {
    const char* env = "BLACKWALL_TRIM_SPARE_HEAP";
    ResetSwitch();

    VramSlabPool pool;
    VramSlabBlock block;
    SX_REQUIRE(pool.Allocate(256, block).ok());
    SX_REQUIRE(pool.Release(block).ok());
    SpareHeapPoolProbe probe = MakeSlabProbe(pool);
    std::vector<SpareHeapPoolProbe> probes{probe};

    blackwall::runtime::SpareHeapTrimPump pump(1000);
    std::vector<std::string> lines;
    pump.SetLogSink([&lines](const std::string& line) { lines.push_back(line); });

    // The switch is off by default: the pump never calls Trim.
    _putenv_s(env, "0");
    SpareHeapTrimResult result = pump.Tick(1000, 5000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kDisabled);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);

    _putenv_s(env, "1");
    // Below the card target: no Trim even though the pool is idle.
    result = pump.Tick(10000, 999, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kBelowTarget);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);

    // Pressure is met, but the pool was touched just now: never trimmed before
    // the idle age passes.
    pump.NotePoolTouched(SpareHeapPool::kVramSlabs, 10000);
    result = pump.Tick(11000, 1000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(result.pools_skipped_active == 1);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kVramSlabs)] == 0);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);

    result = pump.Tick(13000, 1000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(result.pools_skipped_active == 1);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);

    // Inside the tick interval: the gate stays closed and nothing trims.
    result = pump.Tick(13100, 1000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kInterval);
    SX_REQUIRE(pool.GetStats().committed_bytes == kVramSlabBytes);

    // At the idle age with pressure met: the bounded Trim runs and returns the
    // pool's spare bytes.
    result = pump.Tick(15000, 1000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kVramSlabs)] == kVramSlabBytes);
    SX_REQUIRE(result.bytes_total == kVramSlabBytes);
    SX_REQUIRE(pool.GetStats().committed_bytes == 0);
    SX_REQUIRE(pool.SpareBytes() == 0);
    SX_REQUIRE(lines.size() == 3);
    SX_REQUIRE(lines.back().find("vram=4194304") != std::string::npos);

    _putenv_s(env, "");
}

void TestRegistrationAndTeardownCounting() {
    const char* env = "BLACKWALL_TRIM_SPARE_HEAP";
    ResetSwitch();
    _putenv_s(env, "0");
    blackwall::runtime::ClearSpareHeapTrimProbes();
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount() == 0);
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimDeviceRegistrationCount() == 0);

    VramSlabPool pool;
    SpareHeapPoolProbe probe = MakeSlabProbe(pool);

    // The first device registers the probe for its lifetime.
    SX_REQUIRE(blackwall::runtime::AcquireSpareHeapTrimProbeForDevice(probe));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimDeviceRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 1);
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 1);

    // A second device in the same process only counts its lifetime and never
    // double-registers the probe.
    SX_REQUIRE(blackwall::runtime::AcquireSpareHeapTrimProbeForDevice(probe));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimDeviceRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 2);
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 1);
    SX_REQUIRE(!blackwall::runtime::RegisterSpareHeapTrimProbe(probe));

    // The first teardown leaves the second device's registration live.
    SX_REQUIRE(blackwall::runtime::ReleaseSpareHeapTrimProbeForDevice(
        SpareHeapPool::kVramSlabs));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimDeviceRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 1);
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 1);

    // The last teardown brings both counts back to zero and drops the probe.
    SX_REQUIRE(blackwall::runtime::ReleaseSpareHeapTrimProbeForDevice(
        SpareHeapPool::kVramSlabs));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimDeviceRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 0);
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 0);
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount() == 0);
    SX_REQUIRE(!blackwall::runtime::ReleaseSpareHeapTrimProbeForDevice(
        SpareHeapPool::kVramSlabs));

    // Direct registration keeps its one-probe-per-pool rule and unregisters.
    SX_REQUIRE(blackwall::runtime::RegisterSpareHeapTrimProbe(probe));
    SX_REQUIRE(!blackwall::runtime::RegisterSpareHeapTrimProbe(probe));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount(
                   SpareHeapPool::kVramSlabs) == 1);
    SX_REQUIRE(blackwall::runtime::UnregisterSpareHeapTrimProbe(
        SpareHeapPool::kVramSlabs));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimProbeRegistrationCount() == 0);

    blackwall::runtime::ClearSpareHeapTrimProbes();
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimDeviceRegistrationCount() == 0);
    _putenv_s(env, "");
}

}  // namespace

int main() {
    TestSpareBytesAndBoundedTrim();
    TestPumpGatesOnPressureAndIdleAge();
    TestRegistrationAndTeardownCounting();
    return 0;
}
