// Issue #752 - the spare-heap trimmer. Device-free: the four pools are the
// real device-free pool types, the clock and the card usage reading are fakes,
// and the runtime pump is driven with the switch set in this process.
#include "sx_check.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/root_binding.h"
#include "blackwall/runtime/spare_heap_trim.h"

using namespace blackwall::gpu;

namespace {

constexpr uint64_t kKiB = 1024;
constexpr uint64_t kMiB = 1024 * 1024;
constexpr uint64_t kFourMiB = 4 * kMiB;

size_t At(SpareHeapPool pool) { return static_cast<size_t>(pool); }

// A pool double: counts the Trim calls and answers a fixed byte count.
struct FakePool {
    uint64_t spare_bytes = 0;
    uint64_t gives_back = 0;
    uint64_t trim_calls = 0;

    SpareHeapPoolProbe Probe(SpareHeapPool pool) {
        SpareHeapPoolProbe probe;
        probe.pool = pool;
        probe.spare_bytes = spare_bytes;
        probe.trim = [this]() {
            trim_calls += 1;
            return gives_back;
        };
        return probe;
    }
};

SpareHeapTrimConfig ArmedConfig(uint64_t target) {
    SpareHeapTrimConfig config;
    config.card_target_bytes = target;
    config.idle_age_ms = kSpareHeapTrimIdleAgeMs;
    config.tick_interval_ms = 1000;
    config.enabled = true;
    return config;
}

void TestSwitchAndNames() {
    SX_REQUIRE(SpareHeapTrimSwitchIsOn("1"));
    SX_REQUIRE(!SpareHeapTrimSwitchIsOn(nullptr));
    SX_REQUIRE(!SpareHeapTrimSwitchIsOn(""));
    SX_REQUIRE(!SpareHeapTrimSwitchIsOn("0"));
    SX_REQUIRE(!SpareHeapTrimSwitchIsOn("on"));
    SX_REQUIRE(!SpareHeapTrimSwitchIsOn("true"));
    SX_REQUIRE(!SpareHeapTrimSwitchIsOn(" 1"));
    SX_REQUIRE(!SpareHeapTrimSwitchIsOn("11"));
    SX_REQUIRE(std::string(SpareHeapTrimGateName(SpareHeapTrimGate::kRan)) == "ran");
    SX_REQUIRE(std::string(SpareHeapTrimGateName(SpareHeapTrimGate::kBelowTarget)) ==
               "below-target");
    SX_REQUIRE(std::string(SpareHeapPoolName(SpareHeapPool::kConstantBuffers)) ==
               "constant-buffers");
}

void TestCardTargetFromBand() {
    // Zero dedicated VRAM selects the lowest band, the same band as 2 GiB.
    SX_REQUIRE(SpareHeapTrimCardTargetBytes(0) == SpareHeapTrimCardTargetBytes(2 * kMiB * 1024));
    // The target is the band's warn threshold: above 70 percent of the band's
    // tracked GPU ceiling and below the ceiling itself.
    for (uint64_t vram : {uint64_t{0}, 5 * kMiB * 1024, 8 * kMiB * 1024, 16 * kMiB * 1024}) {
        const uint64_t limit = MemoryBudgetPolicyForDevice(vram).limits.gpu_bytes;
        const uint64_t target = SpareHeapTrimCardTargetBytes(vram);
        SX_REQUIRE(target > limit * 7 / 10 && target < limit);
    }
    SX_REQUIRE(SpareHeapTrimCardTargetBytes(16 * kMiB * 1024) > SpareHeapTrimCardTargetBytes(0));
}

void TestGateBelowAndAtTarget() {
    SpareHeapTrimmer trimmer(ArmedConfig(1000));
    std::vector<std::string> lines;
    trimmer.SetLogSink([&lines](const std::string& line) { lines.push_back(line); });
    FakePool slab{4096, 4096, 0};
    std::vector<SpareHeapPoolProbe> probes{slab.Probe(SpareHeapPool::kVramSlabs)};

    // Usage below the target: no Trim is called and the tick counts as a skip.
    SpareHeapTrimResult result = trimmer.Tick(10000, 999, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kBelowTarget);
    SX_REQUIRE(!result.ran);
    SX_REQUIRE(slab.trim_calls == 0);
    SX_REQUIRE(result.bytes_total == 0);
    SpareHeapTrimStats stats = trimmer.GetStats();
    SX_REQUIRE(stats.ticks == 1 && stats.passes == 0 && stats.passes_skipped == 1);
    SX_REQUIRE(stats.skipped_below_target == 1);
    SX_REQUIRE(lines.empty());

    // At the target exactly: the Trim runs and the bytes are reported.
    result = trimmer.Tick(11000, 1000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan && result.ran);
    SX_REQUIRE(slab.trim_calls == 1);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kVramSlabs)] == 4096);
    SX_REQUIRE(result.bytes_total == 4096 && result.pools_trimmed == 1);

    // Past the target: another pass, the counters accumulate.
    result = trimmer.Tick(12000, 5000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan && slab.trim_calls == 2);
    stats = trimmer.GetStats();
    SX_REQUIRE(stats.passes == 2);
    SX_REQUIRE(stats.bytes_returned[At(SpareHeapPool::kVramSlabs)] == 8192);
    SX_REQUIRE(stats.bytes_total == 8192 && stats.pools_trimmed == 2);

    // The switch off: no Trim is called however high the reading is.
    SpareHeapTrimConfig off = ArmedConfig(1000);
    off.enabled = false;
    trimmer.Configure(off);
    result = trimmer.Tick(13000, 100000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kDisabled && slab.trim_calls == 2);
    SX_REQUIRE(trimmer.GetStats().skipped_disabled == 1);

    // A zero target is unset: the gate refuses rather than trimming blind.
    trimmer.Configure(ArmedConfig(0));
    result = trimmer.Tick(14000, 100000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kBelowTarget && slab.trim_calls == 2);
}

void TestIdleAgeAndIntervalGate() {
    SpareHeapTrimmer trimmer(ArmedConfig(100));
    FakePool slabs{4096, 2048, 0};
    FakePool textures{65536, 65536, 0};
    std::vector<SpareHeapPoolProbe> probes{slabs.Probe(SpareHeapPool::kVramSlabs),
                                           textures.Probe(SpareHeapPool::kTextureBlocks)};

    // The texture pool was just touched; the slab pool was never touched.
    trimmer.NotePoolTouched(SpareHeapPool::kTextureBlocks, 10000);
    SpareHeapTrimResult result = trimmer.Tick(10000, 100, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(slabs.trim_calls == 1 && textures.trim_calls == 0);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kVramSlabs)] == 2048);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kTextureBlocks)] == 0);
    SX_REQUIRE(result.pools_trimmed == 1 && result.pools_skipped_active == 1);

    // Inside the tick interval: the gate does not open and nothing is trimmed.
    result = trimmer.Tick(10500, 100, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kInterval && !result.ran);
    SX_REQUIRE(slabs.trim_calls == 1 && textures.trim_calls == 0);
    SX_REQUIRE(trimmer.GetStats().skipped_interval == 1);

    // One millisecond short of the idle age: still skipped.
    result = trimmer.Tick(14999, 100, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(textures.trim_calls == 0 && result.pools_skipped_active == 1);
    SX_REQUIRE(slabs.trim_calls == 2);

    // A tick 1 ms later is inside the interval gate, so it does not open.
    result = trimmer.Tick(15000, 100, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kInterval);

    // Past the idle age: the texture pool's Trim runs and reports its bytes.
    result = trimmer.Tick(16000, 100, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan && textures.trim_calls == 1);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kTextureBlocks)] == 65536);
    SX_REQUIRE(result.pools_skipped_active == 0 && result.pools_trimmed == 2);
}

void TestFourPoolsWithFakeClockAndUsage() {
    // A synthetic allocate and release sequence on each of the four real
    // pools, leaving spare memory behind.
    VramSlabPool slabs;
    VramSlabBlock slab_block;
    SX_REQUIRE(slabs.Allocate(256, slab_block).ok());
    SX_REQUIRE(slabs.Release(slab_block).ok());
    SX_REQUIRE(slabs.GetStats().committed_bytes == kVramSlabBytes);

    TexturePoolConfig texture_config;
    texture_config.non_rt_block_bytes = 64 * kKiB;
    texture_config.rt_block_bytes = 64 * kKiB;
    texture_config.small_block_bytes = 64 * kKiB;
    texture_config.non_rt_alignment = 4 * kKiB;
    texture_config.rt_alignment = 4 * kKiB;
    texture_config.small_alignment = 4 * kKiB;
    texture_config.small_max_texture_bytes = 4 * kKiB;
    TexturePoolAllocator textures(texture_config);
    TexturePoolRequest request;
    request.id = 1;
    request.size = 8 * kKiB;
    TexturePoolAllocation placement;
    SX_REQUIRE(textures.Allocate(request, placement) == TexturePoolOutcome::Placed);
    SX_REQUIRE(textures.Free(1));
    SX_REQUIRE(textures.IdleBlockBytes() == 64 * kKiB);

    // Issue #765 removed the duplicate F80 ShadowSlabPool, so the shadow-slab
    // probe drives the surviving PlacedShadowSlabAllocator: its RetireUnusedSlabs
    // gives the empty slab back and the bytes it reclaimed are the trim answer.
    PlacedShadowSlabAllocator shadows(1 * kMiB, 4 * kKiB);
    SlabAllocation shadow_placement;
    SX_REQUIRE(shadows.Allocate(8 * kKiB, 4 * kKiB, &shadow_placement).ok());
    SX_REQUIRE(shadows.Free(shadow_placement).ok());
    SX_REQUIRE(shadows.Stats().kept_slab_bytes == 1 * kMiB);
    auto trim_shadows = [&shadows]() -> uint64_t {
        const uint64_t before = shadows.Stats().kept_slab_bytes;
        (void)shadows.RetireUnusedSlabs();
        return before - shadows.Stats().kept_slab_bytes;
    };

    rootbinding::ConstantBufferPool buffers;
    rootbinding::ConstantBufferBlock buffer_block;
    SX_REQUIRE(buffers.Acquire(256, rootbinding::QueueType::kDirect, 1, buffer_block) ==
               rootbinding::ConstantBufferPoolOutcome::kAcquired);
    SX_REQUIRE(buffers.Release(buffer_block.id, 1));
    SX_REQUIRE(buffers.cached_bytes() == 256);

    // The probes read each pool's spare bytes fresh, as one tick's caller does.
    auto make_probes = [&]() {
        return std::vector<SpareHeapPoolProbe>{
            {.pool = SpareHeapPool::kVramSlabs,
             .spare_bytes = slabs.GetStats().committed_bytes,
             .trim = [&slabs]() { return slabs.Trim(); }},
            {.pool = SpareHeapPool::kTextureBlocks,
             .spare_bytes = textures.IdleBlockBytes(),
             .trim = [&textures]() { return textures.Trim().bytes_released; }},
            {.pool = SpareHeapPool::kShadowSlabs,
             .spare_bytes = shadows.Stats().kept_slab_bytes,
             .trim = trim_shadows},
            {.pool = SpareHeapPool::kConstantBuffers,
             .spare_bytes = buffers.cached_bytes(),
             .trim = [&buffers]() { return buffers.Trim(); }}};
    };
    std::vector<SpareHeapPoolProbe> probes = make_probes();

    SpareHeapTrimmer trimmer(ArmedConfig(64 * kMiB));
    std::vector<std::string> lines;
    trimmer.SetLogSink([&lines](const std::string& line) { lines.push_back(line); });

    // Fake usage reading below target: no pool is trimmed.
    SpareHeapTrimResult result = trimmer.Tick(20000, 64 * kMiB - 1, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kBelowTarget);
    SX_REQUIRE(slabs.GetStats().committed_bytes == kVramSlabBytes);
    SX_REQUIRE(textures.IdleBlockBytes() == 64 * kKiB);
    SX_REQUIRE(shadows.Stats().kept_slab_bytes == 1 * kMiB);
    SX_REQUIRE(buffers.cached_bytes() == 256);

    // Fake usage reading at the target: every idle pool's Trim runs and the
    // counters match the bytes each pool had spare.
    const uint64_t expected_total = kVramSlabBytes + 64 * kKiB + 1 * kMiB + 256;
    result = trimmer.Tick(21000, 64 * kMiB, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan && result.pools_trimmed == 4);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kVramSlabs)] == kVramSlabBytes);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kTextureBlocks)] == 64 * kKiB);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kShadowSlabs)] == 1 * kMiB);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kConstantBuffers)] == 256);
    SX_REQUIRE(result.bytes_total == expected_total);
    // The pools really gave the memory back.
    SX_REQUIRE(slabs.GetStats().committed_bytes == 0);
    SX_REQUIRE(textures.IdleBlockBytes() == 0 && textures.BlockBytes() == 0);
    SX_REQUIRE(shadows.Stats().kept_slab_bytes == 0);
    SX_REQUIRE(buffers.cached_bytes() == 0);
    const SpareHeapTrimStats stats = trimmer.GetStats();
    SX_REQUIRE(stats.passes == 1 && stats.bytes_total == expected_total);
    SX_REQUIRE(stats.bytes_returned[At(SpareHeapPool::kVramSlabs)] == kVramSlabBytes);
    SX_REQUIRE(stats.pools_trimmed == 4);

    // The pass logged one line naming the bytes per pool and the gate skip.
    SX_REQUIRE(lines.size() == 1);
    SX_REQUIRE(lines[0].find("gate=ran") != std::string::npos);
    SX_REQUIRE(lines[0].find("vram=4194304") != std::string::npos);
    SX_REQUIRE(lines[0].find("skipped_target=1") != std::string::npos);
    SX_REQUIRE(lines[0].find("skipped_interval=0") != std::string::npos);

    // With nothing spare left no Trim is called and no line is logged.
    probes = make_probes();
    SpareHeapTrimResult empty = trimmer.Tick(22000, 64 * kMiB, probes);
    SX_REQUIRE(empty.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(empty.pools_trimmed == 0 && empty.bytes_total == 0);
    SX_REQUIRE(lines.size() == 1);
}

void TestPoolWithBlocksInFlightKeepsItsSlabs() {
    // Fill one 4 MiB slab of 64 KiB blocks exactly, then open a second slab
    // with a block that stays in flight.
    VramSlabPool slabs;
    std::vector<VramSlabBlock> first_slab;
    for (uint32_t i = 0; i < kVramSlabBytes / (64 * kKiB); ++i) {
        VramSlabBlock block;
        SX_REQUIRE(slabs.Allocate(64 * kKiB, block).ok());
        first_slab.push_back(block);
    }
    VramSlabBlock in_flight;
    SX_REQUIRE(slabs.Allocate(64 * kKiB, in_flight).ok());
    SX_REQUIRE(slabs.GetStats().committed_bytes == 2 * kVramSlabBytes);
    for (const VramSlabBlock& block : first_slab) SX_REQUIRE(slabs.Release(block).ok());
    SX_REQUIRE(slabs.GetStats().blocks_in_use == 1);

    // The idle slab goes back and the slab with a block in flight stays.
    SpareHeapTrimmer trimmer(ArmedConfig(1000));
    std::vector<SpareHeapPoolProbe> probes{
        {.pool = SpareHeapPool::kVramSlabs,
         .spare_bytes = slabs.GetStats().committed_bytes,
         .trim = [&slabs]() { return slabs.Trim(); }}};
    const SpareHeapTrimResult result = trimmer.Tick(10000, 1000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kVramSlabs)] == kVramSlabBytes);
    SX_REQUIRE(slabs.GetStats().committed_bytes == kVramSlabBytes);
    SX_REQUIRE(slabs.GetStats().blocks_in_use == 1 && slabs.GetStats().slabs == 1);

    // A texture pool whose block still holds a live placement keeps the block.
    TexturePoolConfig texture_config;
    texture_config.non_rt_block_bytes = 64 * kKiB;
    texture_config.non_rt_alignment = 4 * kKiB;
    texture_config.small_max_texture_bytes = 4 * kKiB;
    TexturePoolAllocator textures(texture_config);
    TexturePoolRequest request;
    request.id = 1;
    request.size = 8 * kKiB;
    TexturePoolAllocation placement;
    SX_REQUIRE(textures.Allocate(request, placement) == TexturePoolOutcome::Placed);
    request.id = 2;
    SX_REQUIRE(textures.Allocate(request, placement) == TexturePoolOutcome::Placed);
    SX_REQUIRE(textures.Free(1));
    SX_REQUIRE(textures.IdleBlockBytes() == 0);
    SX_REQUIRE(textures.Trim().bytes_released == 0);
    SX_REQUIRE(textures.BlockBytes() == 64 * kKiB);
}

void TestPumpReadsSwitchFresh() {
    // Issue #1204: pin today's default so the low-RAM host class does not arm
    // the trimmer on a small test host.
    _putenv_s("BLACKWALL_HOST_MEMORY_CLASS", "off");
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "");
    SX_REQUIRE(!blackwall::runtime::SpareHeapTrimEnabled());

    blackwall::runtime::SpareHeapTrimPump pump(1000);
    std::vector<std::string> lines;
    pump.SetLogSink([&lines](const std::string& line) { lines.push_back(line); });
    FakePool slabs{4096, 4096, 0};
    std::vector<SpareHeapPoolProbe> probes{slabs.Probe(SpareHeapPool::kVramSlabs)};

    // Switch unset: the gate stays closed and no pool is trimmed.
    SpareHeapTrimResult result = pump.Tick(100, 5000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kDisabled && slabs.trim_calls == 0);

    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "1");
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimEnabled());
    result = pump.Tick(200, 5000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan && slabs.trim_calls == 1);
    SX_REQUIRE(pump.GetStats().bytes_total == 4096 && lines.size() == 1);

    // Back off: the next tick reads the switch again.
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "0");
    result = pump.Tick(300, 5000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kDisabled && slabs.trim_calls == 1);
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "");
    _putenv_s("BLACKWALL_HOST_MEMORY_CLASS", "");
}

void TestFormatLine() {
    SpareHeapTrimResult result;
    result.gate = SpareHeapTrimGate::kRan;
    result.ran = true;
    result.bytes_returned[At(SpareHeapPool::kShadowSlabs)] = 1048576;
    result.bytes_total = 1048576;
    result.pools_trimmed = 1;
    result.pools_skipped_active = 2;
    SpareHeapTrimStats stats;
    stats.passes = 3;
    stats.passes_skipped = 4;
    stats.skipped_below_target = 1;
    stats.skipped_interval = 2;
    stats.skipped_disabled = 1;
    const std::string line = FormatSpareHeapTrimLine(result, stats, 2048, 1024);
    for (const char* token : {"gate=ran", "usage=2048", "target=1024", "shadow=1048576",
                              "total=1048576", "trimmed=1", "active=2", "passes=3",
                              "skipped=4", "skipped_target=1", "skipped_interval=2",
                              "skipped_off=1"}) {
        SX_REQUIRE(line.find(token) != std::string::npos);
    }
}

void TestWorkerStartStop() {
    // Issue #1204: pin today's default on any host.
    _putenv_s("BLACKWALL_HOST_MEMORY_CLASS", "off");
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "");
    blackwall::runtime::StopSpareHeapTrimmer();
    SX_REQUIRE(!blackwall::runtime::StartSpareHeapTrimmer(1000));
    SX_REQUIRE(!blackwall::runtime::SpareHeapTrimmerRunning());

    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "1");
    SX_REQUIRE(blackwall::runtime::StartSpareHeapTrimmer(1000));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimmerRunning());
    // A second start returns true without starting another worker.
    SX_REQUIRE(blackwall::runtime::StartSpareHeapTrimmer(1000));
    blackwall::runtime::StopSpareHeapTrimmer();
    SX_REQUIRE(!blackwall::runtime::SpareHeapTrimmerRunning());
    blackwall::runtime::ClearSpareHeapTrimProbes();
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "");
    _putenv_s("BLACKWALL_HOST_MEMORY_CLASS", "");
}

void TestWorkerReadsSpareLive() {
    // The worker registry keeps the probe, so the gate must evaluate
    // `spare_reading` on every tick instead of a `spare_bytes` snapshot taken at
    // registration: a pool registered empty still trims once it holds slabs.
    blackwall::runtime::StopSpareHeapTrimmer();
    blackwall::runtime::ClearSpareHeapTrimProbes();
    _putenv_s("BLACKWALL_HOST_MEMORY_CLASS", "off");
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "1");

    std::atomic<uint64_t> spare{0};
    std::atomic<uint64_t> trims{0};
    SpareHeapPoolProbe probe;
    probe.pool = SpareHeapPool::kVramSlabs;
    probe.spare_bytes = 0;
    probe.spare_reading = [&spare]() { return spare.load(); };
    probe.trim = [&trims]() {
        trims.fetch_add(1, std::memory_order_relaxed);
        return uint64_t{4096};
    };
    // Registered while the pool holds nothing.
    blackwall::runtime::RegisterSpareHeapTrimProbe(probe);
    SX_REQUIRE(blackwall::runtime::StartSpareHeapTrimmer(
        1000, []() { return uint64_t{5000}; }));
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimmerRunning());

    // The pool gains spare slabs after registration: the worker's tick reads
    // the live figure and trims. Poll the predicate with a generous bound
    // instead of sleeping a fixed time that can lose to a loaded host.
    spare.store(8192);
    const auto trim_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (trims.load() == 0 && std::chrono::steady_clock::now() < trim_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    SX_REQUIRE(trims.load() >= 1);
    SX_REQUIRE(blackwall::runtime::SpareHeapTrimmerRunning());

    // The pool drains: the gate sees zero spare bytes and stops calling Trim.
    // Wait until the trim count has been unchanged for one full tick interval
    // plus margin, so an in-flight tick from before the drain is allowed to
    // finish before the quiet window is measured.
    spare.store(0);
    const auto quiet_required =
        std::chrono::milliseconds(kSpareHeapTrimTickMs + 500);
    const auto quiet_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    auto quiet_since = std::chrono::steady_clock::now();
    uint64_t settled = trims.load();
    bool quiet = false;
    while (std::chrono::steady_clock::now() < quiet_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        const uint64_t now = trims.load();
        if (now != settled) {
            settled = now;
            quiet_since = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - quiet_since >= quiet_required) {
            quiet = true;
            break;
        }
    }
    SX_REQUIRE(quiet);
    SX_REQUIRE(trims.load() == settled);

    blackwall::runtime::StopSpareHeapTrimmer();
    SX_REQUIRE(!blackwall::runtime::SpareHeapTrimmerRunning());
    blackwall::runtime::ClearSpareHeapTrimProbes();
    _putenv_s("BLACKWALL_TRIM_SPARE_HEAP", "");
    _putenv_s("BLACKWALL_HOST_MEMORY_CLASS", "");
}

// Issue #1063: Tick snapshots the probe callbacks under the trimmer's mutex and
// releases it before invoking either callback, so a probe that reads the
// trimmer back cannot deadlock the tick.
void TestCallbacksRunOutsideTrimmerLock() {
    SpareHeapTrimmer trimmer(ArmedConfig(1000));
    std::vector<std::string> lines;
    trimmer.SetLogSink([&lines](const std::string& line) { lines.push_back(line); });
    uint64_t spare_calls = 0;
    uint64_t trim_calls = 0;
    uint64_t observed_ticks = 0;
    SpareHeapPoolProbe probe;
    probe.pool = SpareHeapPool::kShadowSlabs;
    probe.spare_reading = [&]() {
        ++spare_calls;
        observed_ticks = trimmer.GetStats().ticks;
        trimmer.NotePoolTouched(SpareHeapPool::kTextureBlocks, 20000);
        return uint64_t{4096};
    };
    probe.trim = [&]() {
        ++trim_calls;
        (void)trimmer.GetConfig();
        (void)trimmer.GetStats();
        return uint64_t{2048};
    };
    std::vector<SpareHeapPoolProbe> probes{probe};
    const SpareHeapTrimResult result = trimmer.Tick(20000, 1000, probes);
    SX_REQUIRE(result.gate == SpareHeapTrimGate::kRan);
    SX_REQUIRE(result.ran);
    SX_REQUIRE(spare_calls == 1u);
    SX_REQUIRE(trim_calls == 1u);
    SX_REQUIRE(observed_ticks == 1u);
    SX_REQUIRE(result.bytes_returned[At(SpareHeapPool::kShadowSlabs)] == 2048u);
    SX_REQUIRE(result.bytes_total == 2048u);
    SX_REQUIRE(result.pools_trimmed == 1u);
    const SpareHeapTrimStats stats = trimmer.GetStats();
    SX_REQUIRE(stats.ticks == 1u);
    SX_REQUIRE(stats.passes == 1u);
    SX_REQUIRE(stats.bytes_total == 2048u);
    SX_REQUIRE(stats.pools_trimmed == 1u);
    SX_REQUIRE(lines.size() == 1u);
}

}  // namespace

int main() {
    TestSwitchAndNames();
    TestCardTargetFromBand();
    TestGateBelowAndAtTarget();
    TestIdleAgeAndIntervalGate();
    TestFourPoolsWithFakeClockAndUsage();
    TestPoolWithBlocksInFlightKeepsItsSlabs();
    TestPumpReadsSwitchFresh();
    TestFormatLine();
    TestWorkerStartStop();
    TestWorkerReadsSpareLive();
    TestCallbacksRunOutsideTrimmerLock();
    return 0;
}
