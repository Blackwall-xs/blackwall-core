// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1018: console descriptor decoding keeps the full 64-bit size,
// PlanConsoleBufferSrv computes the starting element in 64 bits, the texture
// pool's trim keeps live block handles stable, DrainAll drains cascades, and
// WriteWatch reuses its read scratch memory.
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/runtime/memory_telemetry.h"

using namespace blackwall;
using blackwall::gpu::ConsoleDescriptor;
using blackwall::gpu::ConsoleDescriptorKind;
using blackwall::gpu::DeferredReleaseWiring;
using blackwall::gpu::DirtyRange;
using blackwall::gpu::HostBufferSrvPlan;
using blackwall::gpu::TexturePoolAllocation;
using blackwall::gpu::TexturePoolAllocator;
using blackwall::gpu::TexturePoolClass;
using blackwall::gpu::TexturePoolConfig;
using blackwall::gpu::TexturePoolOutcome;
using blackwall::gpu::TexturePoolRequest;
using blackwall::gpu::WriteWatch;

namespace {

constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;

void BuildDescriptor(uint8_t* raw, size_t bytes, uint32_t kind, uint64_t address, uint64_t size) {
    std::memset(raw, 0, bytes);
    const uint32_t w0 = kind & 0x3u;
    std::memcpy(raw + 0, &w0, 4);
    std::memcpy(raw + 8, &address, 8);
    std::memcpy(raw + 16, &size, 8);
}

ConsoleDescriptor Decode(const uint8_t* raw, size_t bytes) {
    ConsoleDescriptor d{};
    SX_REQUIRE(gpu::DecodeConsoleDescriptor(raw, bytes, d).ok());
    return d;
}

void TestDecodeLargeSizeKeepsFormat() {
    uint8_t raw[32] = {};
    const uint64_t large_size = (1ull << 32) + 0x12345678ull;
    BuildDescriptor(raw, sizeof(raw), 1u, 0x40000000ull, large_size);
    const uint32_t flags = 0xA5A5u;
    std::memcpy(raw + 24, &flags, 4);
    const ConsoleDescriptor d = Decode(raw, sizeof(raw));
    SX_REQUIRE(d.kind == ConsoleDescriptorKind::kShaderResource);
    SX_REQUIRE(d.address == 0x40000000ull);
    SX_REQUIRE(d.size == large_size);
    SX_REQUIRE(d.format == 0u);
    SX_REQUIRE(d.flags == flags);
}

void TestBufferSrvWideElementArithmetic() {
    uint8_t raw[32] = {};
    BuildDescriptor(raw, sizeof(raw), 1u, 0x40000000ull, 4096u);
    const ConsoleDescriptor d = Decode(raw, sizeof(raw));

    // Byte-offset form: a resource offset of 16 GiB is 0x100000000 elements
    // of four bytes, which must clamp to 0xFFFFFFFF instead of wrapping to 0.
    {
        const uint64_t resource_offset = 0x400000000ull;
        HostBufferSrvPlan plan{};
        SX_REQUIRE(gpu::PlanConsoleBufferSrv(d, 4u, 0u, resource_offset, true, plan).ok());
        SX_REQUIRE(plan.byte_offset_views);
        SX_REQUIRE(!plan.sanitized);
        SX_REQUIRE(plan.byte_offset == resource_offset);
        SX_REQUIRE(plan.first_element == 0xFFFFFFFFu);
    }
    // A first element near 32 bits plus an aligned offset also clamps rather
    // than adding in 32 bits and wrapping to a small index.
    {
        const uint64_t resource_offset = 0x40ull;
        HostBufferSrvPlan plan{};
        SX_REQUIRE(gpu::PlanConsoleBufferSrv(d, 4u, 0xFFFFFFF0u, resource_offset, true, plan).ok());
        SX_REQUIRE(plan.byte_offset_views);
        SX_REQUIRE(plan.byte_offset ==
                   static_cast<uint64_t>(0xFFFFFFF0u) * 4ull + resource_offset);
        SX_REQUIRE(plan.first_element == 0xFFFFFFFFu);
    }
    // The element form sanitizes a range whose wide first element does not
    // fit in 32 bits, and a huge resource offset whose addition would overflow
    // 64 bits is refused as sanitized too.
    {
        HostBufferSrvPlan plan{};
        SX_REQUIRE(gpu::PlanConsoleBufferSrv(d, 4u, 0xFFFFFFF0u, 0x40ull, false, plan).ok());
        SX_REQUIRE(plan.sanitized);
        SX_REQUIRE(plan.first_element == 0u);
        SX_REQUIRE(plan.byte_offset == 0u);
        SX_REQUIRE(plan.num_elements == 0u);
    }
    {
        uint8_t zero_raw[32] = {};
        BuildDescriptor(zero_raw, sizeof(zero_raw), 1u, 0x40000000ull, 0u);
        const ConsoleDescriptor zero = Decode(zero_raw, sizeof(zero_raw));
        HostBufferSrvPlan plan{};
        SX_REQUIRE(gpu::PlanConsoleBufferSrv(zero, 4u, 0u, ~0ull - 3ull, false, plan).ok());
        SX_REQUIRE(plan.sanitized);
        // The byte-offset form cannot state a start past the 64-bit address
        // space either: it is sanitized too, never left with a wrapped offset.
        SX_REQUIRE(gpu::PlanConsoleBufferSrv(zero, 4u, 0xFFFFFFFFu, ~0ull - 3ull, true, plan).ok());
        SX_REQUIRE(plan.sanitized && !plan.byte_offset_views);
        SX_REQUIRE(plan.byte_offset == 0u && plan.byte_size == 0u);
    }
}

void TestTexturePoolTrimKeepsBlockHandles() {
    TexturePoolConfig config;
    config.non_rt_block_bytes = 2 * kMiB;
    config.non_rt_alignment = 64 * kKiB;
    TexturePoolAllocator pools(config);

    TexturePoolAllocation a{};
    TexturePoolAllocation b{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{1, 2 * kMiB, false}, a) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{2, 2 * kMiB, false}, b) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(a.block == 0u && b.block == 1u);

    SX_REQUIRE(pools.Free(1));
    const gpu::TexturePoolTrimStats trimmed = pools.Trim();
    SX_REQUIRE(trimmed.blocks_released == 1u);
    SX_REQUIRE(trimmed.bytes_released == 2 * kMiB);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 1u);
    SX_REQUIRE(pools.BlockBytes() == 2 * kMiB);
    SX_REQUIRE(pools.IdleBlockBytes() == 0u);

    // The released block's index is reused by a new allocation, so the live
    // placement keeps block 1 and never collides with a new block 1.
    TexturePoolAllocation c{};
    SX_REQUIRE(pools.Allocate(TexturePoolRequest{3, 2 * kMiB, false}, c) ==
               TexturePoolOutcome::Placed);
    SX_REQUIRE(c.block == 0u);
    SX_REQUIRE(b.block == 1u);
    SX_REQUIRE(c.block != b.block);
    SX_REQUIRE(pools.Usage(TexturePoolClass::kNonRenderTarget).blocks == 2u);
    SX_REQUIRE(pools.Free(2));
    SX_REQUIRE(pools.Free(3));
    SX_REQUIRE(pools.UsedBytes() == 0u);
}

void TestDrainAllDrainsCascades() {
    DeferredReleaseWiring wiring;
    std::vector<int> order;
    const uint64_t outer = wiring.Retire(
        DeferredReleaseWiring::DestroyAction([&]() {
            order.push_back(1);
            wiring.Retire(DeferredReleaseWiring::DestroyAction([&]() {
                order.push_back(2);
                wiring.Retire(DeferredReleaseWiring::DestroyAction([&]() {
                    order.push_back(3);
                }), 0, 0);
            }), 0, 0);
        }),
        0, 0);
    SX_REQUIRE(outer != 0u);
    SX_REQUIRE(wiring.DrainAll(false) == 3u);
    SX_REQUIRE(order.size() == 3u && order[0] == 1 && order[1] == 2 && order[2] == 3);
    SX_REQUIRE(wiring.PendingCount() == 0u);
}

void TestWriteWatchScratchReuse() {
#if defined(_WIN32)
    if (!WriteWatch::Supported()) return;
    WriteWatch watch;
    SX_REQUIRE(watch.Allocate(64 * kKiB).ok());
    auto* bytes = static_cast<uint8_t*>(watch.base());
    bytes[0] = 1;
    std::vector<DirtyRange> ranges;
    SX_REQUIRE(watch.TakeDirtyRanges(ranges).ok());
    SX_REQUIRE(!ranges.empty());
    const size_t pages = (watch.size() + 4095u) / 4096u;
    const size_t first_capacity = watch.ReadScratchCapacity();
    SX_REQUIRE(first_capacity >= pages);
    bytes[4096] = 2;
    SX_REQUIRE(watch.TakeDirtyRanges(ranges).ok());
    SX_REQUIRE(watch.ReadScratchCapacity() == first_capacity);
    bytes[8192] = 3;
    SX_REQUIRE(watch.PeekDirtyRanges(ranges).ok());
    SX_REQUIRE(watch.ReadScratchCapacity() == first_capacity);
#endif
}

// ---------------------------------------------------------------------------
// Issue #999: the small-buffer GPU_UPLOAD sub-allocator and standing copy
// slabs switches and the small-buffer route plan.
// ---------------------------------------------------------------------------
void SetSwitch(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void TestGpuUploadSmallBufferRoute() {
    using blackwall::gpu::GpuUploadSmallBufferRoute;

    // Both class B switches are exact "1": absent, empty or any other value
    // leaves them off.
    SetSwitch(blackwall::gpu::kGpuUploadSuballocSlabsEnvVar, "");
    SetSwitch(blackwall::gpu::kStandingCopySlabsEnvVar, "");
    SX_REQUIRE(!blackwall::gpu::GpuUploadSuballocSlabsEnabled());
    SX_REQUIRE(!blackwall::gpu::StandingCopySlabsEnabled());
    for (const char* spelling : {"0", "true", "11", " 1", "1 "}) {
        SetSwitch(blackwall::gpu::kGpuUploadSuballocSlabsEnvVar, spelling);
        SetSwitch(blackwall::gpu::kStandingCopySlabsEnvVar, spelling);
        SX_REQUIRE(!blackwall::gpu::GpuUploadSuballocSlabsEnabled());
        SX_REQUIRE(!blackwall::gpu::StandingCopySlabsEnabled());
    }
    SetSwitch(blackwall::gpu::kGpuUploadSuballocSlabsEnvVar, "1");
    SetSwitch(blackwall::gpu::kStandingCopySlabsEnvVar, "1");
    SX_REQUIRE(blackwall::gpu::GpuUploadSuballocSlabsEnabled());
    SX_REQUIRE(blackwall::gpu::StandingCopySlabsEnabled());
    SetSwitch(blackwall::gpu::kGpuUploadSuballocSlabsEnvVar, "");
    SetSwitch(blackwall::gpu::kStandingCopySlabsEnvVar, "");
    SX_REQUIRE(!blackwall::gpu::GpuUploadSuballocSlabsEnabled());
    SX_REQUIRE(!blackwall::gpu::StandingCopySlabsEnabled());

    // Switch off: the caller keeps its existing path whatever the host says.
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(true, true, true, false, 4096) ==
               GpuUploadSmallBufferRoute::kSwitchOff);
    SX_REQUIRE(std::strcmp(blackwall::gpu::GpuUploadSmallBufferRouteName(
                               GpuUploadSmallBufferRoute::kSwitchOff),
                           "switch-off") == 0);

    // Switch on and a supported host: small buffers take a slab, a zero-size
    // or over-threshold buffer and an unsupported or opted-out host fall back.
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(true, true, true, true, 256) ==
               GpuUploadSmallBufferRoute::kSuballocSlab);
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(
                   true, true, true, true, blackwall::gpu::kGpuUploadSmallBufferMaxBytes) ==
               GpuUploadSmallBufferRoute::kSuballocSlab);
    SX_REQUIRE(std::strcmp(blackwall::gpu::GpuUploadSmallBufferRouteName(
                               GpuUploadSmallBufferRoute::kSuballocSlab),
                           "suballoc-slab") == 0);
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(
                   true, true, true, true,
                   blackwall::gpu::kGpuUploadSmallBufferMaxBytes + 1) ==
               GpuUploadSmallBufferRoute::kStandaloneCommit);
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(true, true, true, true, 0) ==
               GpuUploadSmallBufferRoute::kStandaloneCommit);
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(false, true, true, true, 4096) ==
               GpuUploadSmallBufferRoute::kStandaloneCommit);
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(true, false, true, true, 4096) ==
               GpuUploadSmallBufferRoute::kStandaloneCommit);
    SX_REQUIRE(blackwall::gpu::PlanGpuUploadSmallBuffer(true, true, false, true, 4096) ==
               GpuUploadSmallBufferRoute::kStandaloneCommit);
    SX_REQUIRE(std::strcmp(blackwall::gpu::GpuUploadSmallBufferRouteName(
                               GpuUploadSmallBufferRoute::kStandaloneCommit),
                           "standalone-commit") == 0);
}

// ---------------------------------------------------------------------------
// Issue #1206: the counted upload byte ledger and the mid-read give-back.
// ---------------------------------------------------------------------------
void TestUploadByteGiveBackMidRead() {
    using blackwall::gpu::CountedUploadStore;
    using blackwall::gpu::UploadByteGiveBack;

    CountedUploadStore store;
    UploadByteGiveBack ledger(store);
    SX_REQUIRE(ledger.queue_bytes() == 0);

    // The upload queue counts two charges for one texture, with two reads of
    // it in flight.
    ledger.Charge(7, 64 * kKiB);
    ledger.Charge(7, 32 * kKiB);
    SX_REQUIRE(ledger.queue_bytes() == 96 * kKiB);
    SX_REQUIRE(ledger.peak_queue_bytes() == 96 * kKiB);
    ledger.BeginRead(7);
    ledger.BeginRead(7);

    // One read completing leaves the other in flight, so the bytes stay.
    SX_REQUIRE(ledger.CompleteRead(7) == 0);
    SX_REQUIRE(ledger.queue_bytes() == 96 * kKiB);
    SX_REQUIRE(store.Find(7) != nullptr);
    SX_REQUIRE(store.Find(7)->counted_bytes == 96 * kKiB);
    SX_REQUIRE(store.Find(7)->reads_in_flight == 1);

    // The texture released mid-read returns exactly its counted bytes once.
    const blackwall::gpu::UploadByteGiveBackTotals before =
        blackwall::gpu::SampleUploadByteGiveBackTotals();
    SX_REQUIRE(ledger.Release(7) == 96 * kKiB);
    SX_REQUIRE(ledger.queue_bytes() == 0);
    SX_REQUIRE(store.Find(7)->counted_bytes == 0);
    SX_REQUIRE(store.Find(7)->released);
    const UploadByteGiveBack::Stats returned = ledger.GetStats();
    SX_REQUIRE(returned.release_returns == 1);
    SX_REQUIRE(returned.returned_bytes == 96 * kKiB);
    SX_REQUIRE(returned.clamped_bytes == 0);

    // A double release returns nothing and moves no give-back counter.
    SX_REQUIRE(ledger.Release(7) == 0);
    const UploadByteGiveBack::Stats doubled = ledger.GetStats();
    SX_REQUIRE(doubled.double_releases == 1);
    SX_REQUIRE(doubled.release_returns == 1);
    SX_REQUIRE(doubled.returned_bytes == 96 * kKiB);
    SX_REQUIRE(ledger.queue_bytes() == 0);

    // The process-wide totals and the memory telemetry carry the give-back,
    // and the stats-line fragment prints its two fields.
    const blackwall::gpu::UploadByteGiveBackTotals after =
        blackwall::gpu::SampleUploadByteGiveBackTotals();
    SX_REQUIRE(after.upload_bytes_returned - before.upload_bytes_returned == 96 * kKiB);
    SX_REQUIRE(after.upload_release_returns - before.upload_release_returns == 1);
    const blackwall::MemoryTelemetry memory = blackwall::SampleMemoryTelemetry();
    SX_REQUIRE(memory.upload_bytes_returned == after.upload_bytes_returned);
    SX_REQUIRE(memory.upload_release_returns == after.upload_release_returns);
    const std::string line = blackwall::FormatMemoryTelemetry(memory);
    SX_REQUIRE(line.find(" upload_bytes_returned=") != std::string::npos);
    SX_REQUIRE(line.find(" upload_release_returns=") != std::string::npos);

    // A run with no give-back prints the line it printed before.
    blackwall::MemoryTelemetry quiet;
    quiet.ram_mb = 1;
    SX_REQUIRE(blackwall::FormatMemoryTelemetry(quiet) ==
               "ram_mb=1 committed_mb=0 pc_ram_free_mb=0 pc_commit_free_mb=0");
}

void TestUploadByteGiveBackClampAndDrain() {
    using blackwall::gpu::CountedUploadStore;
    using blackwall::gpu::UploadByteGiveBack;

    CountedUploadStore store;
    UploadByteGiveBack ledger(store);

    // A read that completes with no release drains the texture's bytes: no
    // give-back is counted for it.
    ledger.Charge(11, 8 * kKiB);
    ledger.BeginRead(11);
    SX_REQUIRE(ledger.CompleteRead(11) == 8 * kKiB);
    SX_REQUIRE(ledger.queue_bytes() == 0);
    SX_REQUIRE(ledger.GetStats().release_returns == 0);
    SX_REQUIRE(ledger.GetStats().returned_bytes == 0);
    SX_REQUIRE(ledger.GetStats().drained_bytes == 8 * kKiB);

    // A release with no read in flight gives nothing back.
    ledger.Charge(12, 4 * kKiB);
    SX_REQUIRE(ledger.Release(12) == 0);
    SX_REQUIRE(ledger.queue_bytes() == 0);
    SX_REQUIRE(ledger.GetStats().release_returns == 0);

    // An id the store does not hold gives nothing back.
    SX_REQUIRE(ledger.Release(999) == 0);
    SX_REQUIRE(ledger.GetStats().unknown_releases == 1);

    // The queue never underflows: a frame roll starts the count at zero, so
    // the give-back of a texture still mid-read clamps to nothing.
    ledger.Charge(21, 16 * kKiB);
    ledger.BeginRead(21);
    ledger.RollFrame();
    SX_REQUIRE(ledger.queue_bytes() == 0);
    SX_REQUIRE(ledger.Release(21) == 0);
    SX_REQUIRE(ledger.queue_bytes() == 0);
    // The clamped remainder stays on the record: the queue gave back nothing.
    SX_REQUIRE(store.Find(21)->counted_bytes == 16 * kKiB);
    SX_REQUIRE(ledger.GetStats().clamped_returns == 1);
    SX_REQUIRE(ledger.GetStats().clamped_bytes == 16 * kKiB);

    // An injected store whose record counts more than the queue holds is
    // clamped to what the queue has, and the rest stays on the record.
    store.Clear();
    blackwall::gpu::CountedUploadRecord planted;
    planted.counted_bytes = 12 * kKiB;
    planted.reads_in_flight = 1;
    store.GetOrCreate(31) = planted;
    ledger.Charge(32, 4 * kKiB);
    SX_REQUIRE(ledger.queue_bytes() == 4 * kKiB);
    SX_REQUIRE(ledger.Release(31) == 4 * kKiB);
    SX_REQUIRE(ledger.queue_bytes() == 0);
    SX_REQUIRE(store.Find(31)->counted_bytes == 8 * kKiB);
    SX_REQUIRE(ledger.GetStats().clamped_bytes == 24 * kKiB);
    SX_REQUIRE(ledger.GetStats().clamped_returns == 2);
}

void TestTexturePoolReleaseGivesBackCountedBytes() {
    using blackwall::gpu::CountedUploadStore;
    using blackwall::gpu::UploadByteGiveBack;

    CountedUploadStore store;
    UploadByteGiveBack ledger(store);
    TexturePoolAllocator pool;
    pool.SetUploadByteLedger(&ledger);
    SX_REQUIRE(pool.GetUploadByteLedger() == &ledger);

    TexturePoolRequest request;
    request.id = 100;
    request.size = 64 * kKiB;
    TexturePoolAllocation placement;
    SX_REQUIRE(pool.Allocate(request, placement) == TexturePoolOutcome::Placed);

    // The texture's upload is counted and a read of it is still in flight
    // when its placement is released.
    ledger.Charge(100, 128 * kKiB);
    ledger.BeginRead(100);
    SX_REQUIRE(pool.Free(100));
    SX_REQUIRE(ledger.queue_bytes() == 0);
    SX_REQUIRE(ledger.GetStats().release_returns == 1);
    SX_REQUIRE(ledger.GetStats().returned_bytes == 128 * kKiB);
    // A released placement frees nothing a second time.
    SX_REQUIRE(!pool.Free(100));
    SX_REQUIRE(ledger.GetStats().release_returns == 1);

    // With no ledger bound the release leaves the counted bytes where they are.
    TexturePoolAllocator plain;
    TexturePoolRequest second;
    second.id = 101;
    second.size = 64 * kKiB;
    SX_REQUIRE(plain.Allocate(second, placement) == TexturePoolOutcome::Placed);
    ledger.Charge(101, 64 * kKiB);
    ledger.BeginRead(101);
    SX_REQUIRE(plain.Free(101));
    SX_REQUIRE(ledger.queue_bytes() == 64 * kKiB);
}

}  // namespace

int main() {
    TestDecodeLargeSizeKeepsFormat();
    TestBufferSrvWideElementArithmetic();
    TestTexturePoolTrimKeepsBlockHandles();
    TestDrainAllDrainsCascades();
    TestWriteWatchScratchReuse();
    TestGpuUploadSmallBufferRoute();
    TestUploadByteGiveBackMidRead();
    TestUploadByteGiveBackClampAndDrain();
    TestTexturePoolReleaseGivesBackCountedBytes();
    std::printf("[test_coherence] descriptor, SRV, pool, drain and write-watch checks passed\n");
    return 0;
}
