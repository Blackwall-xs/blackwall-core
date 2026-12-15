// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #425: the bounded memory and coherence hotspot profiler.
//
// The profiler's ranking, its fixed-size tables, its per-frame copy volume and
// its lock/syscall stall samples are checked directly with an injected clock,
// and the two instrumented paths are driven through their real entry points:
// the kernel's read-only dirty-page watch and the coherence ShadowBuffers.
// Nothing boots and no title data is involved: every region token is one the
// test chose.

#include "blackwall/core/memory_hotspots.h"

#include "blackwall/gpu/coherence.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/runtime/diag_mcp.h"
#include "sx_check.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

using blackwall::DirtyRegionHotspot;
using blackwall::FormatMemoryHotspotsSummary;
using blackwall::kMaxDirtyRegions;
using blackwall::MemoryHotspotProfiler;
using blackwall::MemoryHotspots;
using blackwall::MemoryHotspotsJson;
using blackwall::MemoryHotspotSnapshot;
using blackwall::MemoryStallKind;
using blackwall::MemoryStallTimer;
using blackwall::TimedMutexLock;
using blackwall::diag::Json;

constexpr uint64_t kPageBytes = 4096;

bool Near(double a, double b) {
    return std::fabs(a - b) < 0.01;
}

const DirtyRegionHotspot* FindRegion(const MemoryHotspotSnapshot& snapshot, uint64_t region) {
    for (uint32_t i = 0; i < snapshot.top_dirty_count; ++i) {
        if (snapshot.top_dirty[i].region == region) {
            return &snapshot.top_dirty[i];
        }
    }
    return nullptr;
}

void TestDirtyRegionRanking() {
    MemoryHotspotProfiler profiler;
    profiler.Reset(1000000000ull);  // t = 1 s
    profiler.RecordDirtyPages(0x10, 100, 100 * kPageBytes);
    profiler.RecordDirtyPages(0x20, 500, 500 * kPageBytes);
    profiler.RecordDirtyPages(0x30, 25, 25 * kPageBytes);
    profiler.RecordDirtyPages(0x10, 50, 50 * kPageBytes);  // 0x10 is now 150 pages

    const MemoryHotspotSnapshot snapshot = profiler.Snapshot(3000000000ull);  // 2 s later
    SX_REQUIRE(snapshot.elapsed_ms == 2000);
    SX_REQUIRE(snapshot.dirty_pages_total == 675);
    SX_REQUIRE(snapshot.dirty_takes_total == 4);
    SX_REQUIRE(snapshot.top_dirty_count == 3);
    SX_REQUIRE(profiler.TrackedRegionCount() == 3);

    // Highest dirty-page count first.
    SX_REQUIRE(snapshot.top_dirty[0].region == 0x20);
    SX_REQUIRE(snapshot.top_dirty[0].dirty_pages == 500);
    SX_REQUIRE(snapshot.top_dirty[0].dirty_bytes == 500 * kPageBytes);
    SX_REQUIRE(snapshot.top_dirty[0].takes == 1);
    SX_REQUIRE(Near(snapshot.top_dirty[0].pages_per_second, 250.0));

    SX_REQUIRE(snapshot.top_dirty[1].region == 0x10);
    SX_REQUIRE(snapshot.top_dirty[1].dirty_pages == 150);
    SX_REQUIRE(snapshot.top_dirty[1].takes == 2);
    SX_REQUIRE(Near(snapshot.top_dirty[1].pages_per_second, 75.0));

    SX_REQUIRE(snapshot.top_dirty[2].region == 0x30);
    SX_REQUIRE(snapshot.top_dirty[2].dirty_pages == 25);

    // A zero-page record is not a take and does not create a region.
    profiler.RecordDirtyPages(0x40, 0, 0);
    const MemoryHotspotSnapshot after = profiler.Snapshot(3000000000ull);
    SX_REQUIRE(after.top_dirty_count == 3);
    SX_REQUIRE(after.dirty_takes_total == 4);
    SX_REQUIRE(after.dirty_pages_total == 675);
}

void TestBoundedRegionTable() {
    MemoryHotspotProfiler profiler;
    profiler.Reset(1000000000ull);
    // A heavy region recorded first must still be in the table after a flood of
    // one-page regions: the table never grows and the weakest entry is only
    // replaced by a larger challenger.
    profiler.RecordDirtyPages(0xABC, 100000, 100000 * kPageBytes);

    const auto start = std::chrono::steady_clock::now();
    for (uint64_t region = 1; region <= 100000; ++region) {
        profiler.RecordDirtyPages(0x1000 + region, 1, kPageBytes);
    }
    const long long elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count();
    // Bounded CPU: 100k records against a fixed 16-entry table is milliseconds.
    // The ceiling is generous on purpose: it catches an accidental unbounded
    // walk or allocation, not a slow machine.
    SX_REQUIRE(elapsed_ms < 5000);

    MemoryHotspotSnapshot snapshot = profiler.Snapshot(2000000000ull);
    SX_REQUIRE(snapshot.top_dirty_count == kMaxDirtyRegions);
    SX_REQUIRE(profiler.TrackedRegionCount() == kMaxDirtyRegions);
    SX_REQUIRE(FindRegion(snapshot, 0xABC) != nullptr);
    SX_REQUIRE(FindRegion(snapshot, 0xABC)->dirty_pages == 100000);
    SX_REQUIRE(snapshot.top_dirty[0].region == 0xABC);
    SX_REQUIRE(snapshot.dirty_regions_dropped > 0);
    SX_REQUIRE(snapshot.dirty_pages_total == 100000 + 100000);

    // A challenger larger than the weakest entry takes its slot, and the table
    // stays at its fixed size.
    profiler.RecordDirtyPages(0xBEEF, 200000, 200000 * kPageBytes);
    snapshot = profiler.Snapshot(2000000000ull);
    SX_REQUIRE(profiler.TrackedRegionCount() == kMaxDirtyRegions);
    SX_REQUIRE(snapshot.top_dirty_count == kMaxDirtyRegions);
    SX_REQUIRE(snapshot.top_dirty[0].region == 0xBEEF);
    SX_REQUIRE(FindRegion(snapshot, 0xABC) != nullptr);
}

void TestFrameCopyVolume() {
    MemoryHotspotProfiler profiler;
    profiler.Reset(0);
    profiler.RecordUploadBytes(4096);
    profiler.RecordReadbackBytes(512);
    profiler.RecordUploadBytes(1024);

    MemoryHotspotSnapshot snapshot = profiler.Snapshot();
    SX_REQUIRE(snapshot.copy.upload_bytes_total == 5120);
    SX_REQUIRE(snapshot.copy.upload_bytes_frame == 5120);
    SX_REQUIRE(snapshot.copy.readback_bytes_total == 512);
    SX_REQUIRE(snapshot.copy.readback_bytes_frame == 512);
    SX_REQUIRE(snapshot.copy.frames == 0);
    SX_REQUIRE(snapshot.copy.upload_bytes_per_frame == 0);

    profiler.RollFrame();
    snapshot = profiler.Snapshot();
    SX_REQUIRE(snapshot.copy.frames == 1);
    SX_REQUIRE(snapshot.copy.upload_bytes_last_frame == 5120);
    SX_REQUIRE(snapshot.copy.readback_bytes_last_frame == 512);
    SX_REQUIRE(snapshot.copy.upload_bytes_peak_frame == 5120);
    SX_REQUIRE(snapshot.copy.readback_bytes_peak_frame == 512);
    SX_REQUIRE(snapshot.copy.upload_bytes_frame == 0);
    SX_REQUIRE(snapshot.copy.readback_bytes_frame == 0);
    SX_REQUIRE(snapshot.copy.upload_bytes_per_frame == 5120);
    SX_REQUIRE(snapshot.copy.readback_bytes_per_frame == 512);

    profiler.RecordUploadBytes(100);
    profiler.RollFrame();
    snapshot = profiler.Snapshot();
    SX_REQUIRE(snapshot.copy.frames == 2);
    SX_REQUIRE(snapshot.copy.upload_bytes_last_frame == 100);
    SX_REQUIRE(snapshot.copy.upload_bytes_peak_frame == 5120);
    SX_REQUIRE(snapshot.copy.upload_bytes_total == 5220);
    SX_REQUIRE(snapshot.copy.upload_bytes_per_frame == 2610);
    SX_REQUIRE(snapshot.copy.readback_bytes_last_frame == 0);
    SX_REQUIRE(snapshot.copy.readback_bytes_peak_frame == 512);
}

void TestStallSamples() {
    MemoryHotspotProfiler profiler;
    profiler.Reset(0);
    profiler.RecordStall(MemoryStallKind::LockWait, 100);
    profiler.RecordStall(MemoryStallKind::LockWait, 300);
    profiler.RecordStall(MemoryStallKind::Map, 50);
    profiler.RecordStall(MemoryStallKind::Map, 25);

    const MemoryHotspotSnapshot snapshot = profiler.Snapshot();
    const auto& lock_wait = snapshot.stalls[static_cast<size_t>(MemoryStallKind::LockWait)];
    SX_REQUIRE(lock_wait.count == 2);
    SX_REQUIRE(lock_wait.total_ns == 400);
    SX_REQUIRE(lock_wait.max_ns == 300);
    SX_REQUIRE(lock_wait.AverageNs() == 200);
    const auto& map = snapshot.stalls[static_cast<size_t>(MemoryStallKind::Map)];
    SX_REQUIRE(map.count == 2);
    SX_REQUIRE(map.total_ns == 75);
    SX_REQUIRE(map.max_ns == 50);
    const auto& vq = snapshot.stalls[static_cast<size_t>(MemoryStallKind::VirtualQuery)];
    SX_REQUIRE(vq.count == 0);
    SX_REQUIRE(vq.AverageNs() == 0);

    SX_REQUIRE(std::string(blackwall::MemoryStallKindName(MemoryStallKind::LockWait)) ==
               "lock_wait");
    SX_REQUIRE(std::string(blackwall::MemoryStallKindName(MemoryStallKind::VirtualQuery)) ==
               "virtual_query");
    SX_REQUIRE(std::string(blackwall::MemoryStallKindName(MemoryStallKind::Map)) == "map");
    SX_REQUIRE(std::string(blackwall::MemoryStallKindName(MemoryStallKind::Protect)) ==
               "protect");
    SX_REQUIRE(std::string(blackwall::MemoryStallKindName(MemoryStallKind::WriteWatch)) ==
               "write_watch");
}

void TestScopedStallHelpers() {
    MemoryHotspotProfiler& profiler = MemoryHotspots();
    profiler.Reset();
    {
        std::mutex mutex;
        TimedMutexLock lock(mutex, MemoryStallKind::LockWait);
    }
    {
        MemoryStallTimer timer(MemoryStallKind::VirtualQuery);
    }
    const MemoryHotspotSnapshot snapshot = profiler.Snapshot();
    SX_REQUIRE(snapshot.stalls[static_cast<size_t>(MemoryStallKind::LockWait)].count == 1);
    SX_REQUIRE(snapshot.stalls[static_cast<size_t>(MemoryStallKind::VirtualQuery)].count == 1);
}

void TestJsonAndSummary() {
    MemoryHotspotProfiler profiler;
    profiler.Reset(1000000000ull);
    profiler.RecordDirtyPages(0x30, 25, 25 * kPageBytes);
    profiler.RecordDirtyPages(0x20, 500, 500 * kPageBytes);
    profiler.RecordDirtyPages(0x10, 150, 150 * kPageBytes);
    profiler.RecordUploadBytes(4096);
    profiler.RecordReadbackBytes(2048);
    profiler.RollFrame();
    profiler.RecordStall(MemoryStallKind::LockWait, 1500000);
    profiler.RecordStall(MemoryStallKind::Map, 250000);

    const MemoryHotspotSnapshot snapshot = profiler.Snapshot(3000000000ull);
    const std::string json = MemoryHotspotsJson(snapshot);
    Json parsed;
    std::string error;
    SX_REQUIRE(Json::Parse(json, &parsed, &error));
    SX_REQUIRE(parsed.Find("schema") != nullptr);
    SX_REQUIRE(parsed.Find("schema")->text == "blackwall.memory_hotspots/1");
    SX_REQUIRE(parsed.Find("elapsed_ms")->number == 2000.0);
    SX_REQUIRE(parsed.Find("dirty_pages_total")->number == 675.0);
    const Json* regions = parsed.Find("top_dirty_regions");
    SX_REQUIRE(regions != nullptr && regions->type == Json::Type::kArray);
    SX_REQUIRE(regions->array.size() == 3);
    SX_REQUIRE(regions->array[0].Find("region")->text == "0x0000000000000020");
    SX_REQUIRE(regions->array[0].Find("dirty_pages")->number == 500.0);
    SX_REQUIRE(regions->array[0].Find("dirty_bytes")->number == 500.0 * kPageBytes);
    SX_REQUIRE(regions->array[0].Find("pages_per_second")->number == 250.0);
    const Json* copy = parsed.Find("copy");
    SX_REQUIRE(copy != nullptr);
    SX_REQUIRE(copy->Find("upload_bytes_total")->number == 4096.0);
    SX_REQUIRE(copy->Find("readback_bytes_total")->number == 2048.0);
    SX_REQUIRE(copy->Find("frames")->number == 1.0);
    SX_REQUIRE(copy->Find("upload_bytes_per_frame")->number == 4096.0);
    const Json* stalls = parsed.Find("stalls");
    SX_REQUIRE(stalls != nullptr);
    SX_REQUIRE(stalls->Find("lock_wait")->Find("count")->number == 1.0);
    SX_REQUIRE(stalls->Find("lock_wait")->Find("total_ns")->number == 1500000.0);
    SX_REQUIRE(stalls->Find("map")->Find("max_ns")->number == 250000.0);
    SX_REQUIRE(stalls->Find("virtual_query")->Find("count")->number == 0.0);

    const std::string summary = FormatMemoryHotspotsSummary(snapshot);
    SX_REQUIRE(summary.find("dirty_pages=675") != std::string::npos);
    SX_REQUIRE(summary.find("top_region=0x0000000000000020") != std::string::npos);
    SX_REQUIRE(summary.find("top_pages=500") != std::string::npos);
    SX_REQUIRE(summary.find("shadow_upKB/f=4.0") != std::string::npos);
    SX_REQUIRE(summary.find("shadow_rbKB/f=2.0") != std::string::npos);
    SX_REQUIRE(summary.find("lock_ms=1.500") != std::string::npos);
    SX_REQUIRE(summary.find("map_ms=0.250") != std::string::npos);
}

void TestDiagMcpTool() {
    MemoryHotspots().Reset();
    MemoryHotspots().RecordDirtyPages(0x99, 7, 7 * kPageBytes);
    bool is_error = true;
    const std::string payload = blackwall::diag::CallTool("memory_hotspots", "{}", &is_error);
    SX_REQUIRE(!is_error);
    Json parsed;
    std::string error;
    SX_REQUIRE(Json::Parse(payload, &parsed, &error));
    SX_REQUIRE(parsed.Find("schema") != nullptr);
    SX_REQUIRE(parsed.Find("schema")->text == "blackwall.memory_hotspots/1");
    SX_REQUIRE(parsed.Find("dirty_pages_total")->number == 7.0);
    SX_REQUIRE(parsed.Find("top_dirty_regions") != nullptr);
    SX_REQUIRE(parsed.Find("top_dirty_regions")->array.size() == 1);
    SX_REQUIRE(parsed.Find("top_dirty_regions")->array[0].Find("region")->text ==
               "0x0000000000000099");
    SX_REQUIRE(parsed.Find("stalls") != nullptr);
    SX_REQUIRE(parsed.Find("stalls")->Find("lock_wait") != nullptr);
}

void TestShadowBuffersIntegration() {
#if defined(_WIN32)
    MemoryHotspots().Reset();
    constexpr uint64_t kGuestVa = 0x0000016000000000ull;
    constexpr uint64_t kShadowBytes = 64 * 1024;
    blackwall::gpu::ShadowBuffers shadows;
    uint32_t handle = 0;
    SX_REQUIRE(shadows.Acquire(kGuestVa, kShadowBytes, &handle).ok());
    SX_REQUIRE(handle != 0);

    // Lock waits are measured on the shadow's own shard mutex.
    SX_REQUIRE(MemoryHotspots()
                   .Snapshot()
                   .stalls[static_cast<size_t>(MemoryStallKind::LockWait)]
                   .count > 0);

    const MemoryHotspotSnapshot before = MemoryHotspots().Snapshot();
    SX_REQUIRE(shadows.MarkDirty(kGuestVa, 0, 8192).ok());
    std::vector<blackwall::gpu::DirtyRange> ranges;
    SX_REQUIRE(shadows.TakeDirtyRanges(kGuestVa, ranges).ok());
    SX_REQUIRE(!ranges.empty());
    uint64_t dirty_bytes = 0;
    for (const auto& range : ranges) {
        dirty_bytes += range.size;
    }
    SX_REQUIRE(dirty_bytes >= 8192);
    MemoryHotspotSnapshot after = MemoryHotspots().Snapshot();
    SX_REQUIRE(after.copy.upload_bytes_total ==
               before.copy.upload_bytes_total + dirty_bytes);

    uint8_t readback[8192] = {};
    SX_REQUIRE(shadows.ReadBack(kGuestVa, 0, sizeof(readback), readback).ok());
    after = MemoryHotspots().Snapshot();
    SX_REQUIRE(after.copy.readback_bytes_total ==
               before.copy.readback_bytes_total + sizeof(readback));
    shadows.Forget(kGuestVa);
#endif
}

void TestKernelWatchIntegration() {
#if defined(_WIN32)
    if (!blackwall::XMemDirtyPageWatch::Supported()) {
        return;
    }
    MemoryHotspots().Reset();
    void* region = VirtualAlloc(nullptr, kPageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    SX_REQUIRE(region != nullptr);
    auto* bytes = static_cast<uint8_t*>(region);
    constexpr uint64_t kToken = 0xF425;
    blackwall::XMemDirtyPageWatch& watch = blackwall::XMemDirtyPageWatch::Instance();
    SX_REQUIRE(watch.Watch(bytes, kPageBytes, kToken, 3).ok());
    bytes[0] ^= 0x5A;
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(kToken, dirty).ok());
    SX_REQUIRE(dirty.size() == 1 && dirty[0] == 3);

    const MemoryHotspotSnapshot snapshot = MemoryHotspots().Snapshot();
    SX_REQUIRE(snapshot.dirty_pages_total == 1);
    const DirtyRegionHotspot* region_hotspot = FindRegion(snapshot, kToken);
    SX_REQUIRE(region_hotspot != nullptr);
    SX_REQUIRE(region_hotspot->dirty_pages == 1);
    SX_REQUIRE(region_hotspot->dirty_bytes == kPageBytes);
    SX_REQUIRE(region_hotspot->takes == 1);
    SX_REQUIRE(snapshot.stalls[static_cast<size_t>(MemoryStallKind::Protect)].count >= 1);

    // Reported once and re-armed: an empty take adds no dirty pages.
    SX_REQUIRE(watch.TakeDirty(kToken, dirty).ok());
    SX_REQUIRE(dirty.empty());
    SX_REQUIRE(MemoryHotspots().Snapshot().dirty_pages_total == 1);
    watch.Forget(kToken);
    VirtualFree(region, 0, MEM_RELEASE);
#endif
}

}  // namespace

int main() {
    TestDirtyRegionRanking();
    TestBoundedRegionTable();
    TestFrameCopyVolume();
    TestStallSamples();
    TestScopedStallHelpers();
    TestJsonAndSummary();
    TestDiagMcpTool();
    TestShadowBuffersIntegration();
    TestKernelWatchIntegration();
    std::puts("test_memory_hotspots: all checks passed");
    return 0;
}
