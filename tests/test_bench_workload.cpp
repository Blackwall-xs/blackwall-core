// M1: the synthetic workload, end to end on N4's allocator, page store and
// ADR 0004 rung policy.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/bench/benchmark.h"
#include "sx_check.h"

#include <cstdio>
#include <string>

namespace {

using blackwall::StatusCode;
using blackwall::XMemAdapterMemoryInfo;
using blackwall::bench::AdapterMeasurement;
using blackwall::bench::BenchOptions;
using blackwall::bench::EnumerateAdapters;
using blackwall::bench::kMaxBenchPages;
using blackwall::bench::RunSyntheticBenchmark;

// A 256 MiB page store is far more than the workload's few pages need, and it
// keeps a test from reserving the runtime's default 13 GiB ceiling.
constexpr uint64_t kTestStoreBytes = 256ull * 1024ull * 1024ull;

XMemAdapterMemoryInfo DiscreteAdapter() {
    XMemAdapterMemoryInfo adapter{};
    adapter.description = "synthetic discrete adapter";
    adapter.dedicated_video_memory = 8ull * 1024ull * 1024ull * 1024ull;
    adapter.shared_system_memory = 16ull * 1024ull * 1024ull * 1024ull;
    return adapter;
}

XMemAdapterMemoryInfo IntegratedAdapter() {
    XMemAdapterMemoryInfo adapter{};
    adapter.description = "synthetic integrated adapter";
    adapter.shared_system_memory = 16ull * 1024ull * 1024ull * 1024ull;
    adapter.uma = true;
    return adapter;
}

BenchOptions SmallRun() {
    BenchOptions options{};
    options.frames = 6;
    options.warmup_frames = 1;
    options.pages_per_frame = 4;
    return options;
}

void TestRefusesAnUninitializedRuntime() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    AdapterMeasurement measured{};
    const blackwall::Status status = RunSyntheticBenchmark(runtime, SmallRun(), measured);
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::InvalidArgument);
}

void TestRefusesImpossibleOptions() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());
    AdapterMeasurement measured{};

    BenchOptions no_frames = SmallRun();
    no_frames.frames = 0;
    SX_REQUIRE(!RunSyntheticBenchmark(runtime, no_frames, measured).ok());

    BenchOptions no_pages = SmallRun();
    no_pages.pages_per_frame = 0;
    SX_REQUIRE(!RunSyntheticBenchmark(runtime, no_pages, measured).ok());

    BenchOptions too_many_pages = SmallRun();
    too_many_pages.pages_per_frame = kMaxBenchPages + 1;
    SX_REQUIRE(!RunSyntheticBenchmark(runtime, too_many_pages, measured).ok());
}

void TestDiscreteAdapterOnTheOpenedHeapRung() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());

    AdapterMeasurement measured{};
    SX_REQUIRE(RunSyntheticBenchmark(runtime, SmallRun(), measured).ok());

    SX_REQUIRE(measured.description == "synthetic discrete adapter");
    SX_REQUIRE(measured.adapter_class == blackwall::XMemAdapterClass::Discrete);
    SX_REQUIRE(measured.heap_plan == "discrete-staged");
    SX_REQUIRE(measured.needs_staging_copy);
    // The whole sample range is its own allocation and carries the
    // cross-adapter flag, so a host that can open the heap reads the identity
    // pages and copies nothing.
    SX_REQUIRE(measured.r2_rung == "rung3-opened-heap");
    SX_REQUIRE(measured.copies.bytes_per_frame_mean == 0);
    SX_REQUIRE(measured.copies.bytes_total == 0);

    SX_REQUIRE(measured.frame_time.frames == 6);
    SX_REQUIRE(measured.frame_time.mean_ms >= 0.0);
    SX_REQUIRE(measured.frame_time.p99_ms >= measured.frame_time.min_ms);
    SX_REQUIRE(measured.page_ops.page_ops > 0);
    SX_REQUIRE(!measured.page_ops.rows.empty());
    SX_REQUIRE(measured.copies.frames == 6);
}

void TestStagingRungMovesTheBytesItCounts() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(DiscreteAdapter()).ok());

    BenchOptions options = SmallRun();
    // Drop P6 of ADR 0004's predicate: the rung the same workload takes on a
    // host that cannot open the heap.
    options.sample_cross_adapter = false;
    AdapterMeasurement measured{};
    SX_REQUIRE(RunSyntheticBenchmark(runtime, options, measured).ok());

    SX_REQUIRE(measured.r2_rung == "rung2-staging-copy");
    // Rung 2 copies the range up and back, so twice four pages of 64 KiB.
    const uint64_t range_bytes = options.pages_per_frame * blackwall::kXMemPageBytes;
    SX_REQUIRE(measured.copies.bytes_per_frame_mean == 2 * range_bytes);
    SX_REQUIRE(measured.copies.bytes_per_frame_peak == 2 * range_bytes);
    SX_REQUIRE(measured.copies.bytes_total == 2 * range_bytes * options.frames);
}

void TestIntegratedAdapterReadsThePagesInPlace() {
    blackwall::XMemRuntime runtime(kTestStoreBytes);
    SX_REQUIRE(runtime.Initialize(IntegratedAdapter()).ok());

    AdapterMeasurement measured{};
    SX_REQUIRE(RunSyntheticBenchmark(runtime, SmallRun(), measured).ok());
    SX_REQUIRE(measured.adapter_class == blackwall::XMemAdapterClass::Integrated);
    SX_REQUIRE(measured.heap_plan == "uma-identity");
    SX_REQUIRE(!measured.needs_staging_copy);
    // Rung 3 is served by rung 1 on a UMA adapter, so the range never copies.
    SX_REQUIRE(measured.r2_rung == "rung1-custom-uma");
    SX_REQUIRE(measured.copies.bytes_total == 0);
}

void TestEnumerateAdaptersIsCallable() {
    // The list may be empty (a CI host with no observable adapter); what must
    // not happen is a crash or an entry with no description.
    const std::vector<XMemAdapterMemoryInfo> adapters = EnumerateAdapters();
    for (const XMemAdapterMemoryInfo& adapter : adapters) {
        SX_REQUIRE(!adapter.description.empty());
    }
}

}  // namespace

int main() {
    TestRefusesAnUninitializedRuntime();
    TestRefusesImpossibleOptions();
    TestDiscreteAdapterOnTheOpenedHeapRung();
    TestStagingRungMovesTheBytesItCounts();
    TestIntegratedAdapterReadsThePagesInPlace();
    TestEnumerateAdaptersIsCallable();
    std::printf("test_bench_workload: all checks passed\n");
    return 0;
}
