// F49/F9/i378: pure-CPU unit tests for the shader fallback learner, the DXIL
// validator's container/header/error helpers, and the pipeline worker pool.
// No GPU device, no dxil.dll and no adapter are required - every exercise here
// runs on the host bytes the header describes.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sx_check.h"

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "blackwall/core/status.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/shader_fallback_learn.h"

using namespace blackwall;
using namespace blackwall::dxil;
using namespace blackwall::gpu;

namespace {

// One temp file per process, so two instances of this test running in parallel
// never share a path.
std::string TempPath(const char* name) {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = getpid();
#endif
    return (std::filesystem::temp_directory_path() /
            ("test_shader_cpu_units_" + std::to_string(pid) + "_" + name))
        .string();
}

// ---------------------------------------------------------------------------
// blackwall::gpu::StallReasonOfRemoval
// ---------------------------------------------------------------------------

void StallReasonMapping() {
    // A page fault address wins over everything the host reported.
    SX_REQUIRE(StallReasonOfRemoval(0, 0x1000ull, 0, false) == ShaderStallReason::kPageFault);
    SX_REQUIRE(StallReasonOfRemoval(0x887A0006, 0x2000ull, 45u, true) == ShaderStallReason::kPageFault);

    // A known barrier op (45 or 15) names a barrier stall.
    SX_REQUIRE(StallReasonOfRemoval(0, 0, 45u, true) == ShaderStallReason::kBarrierStall);
    SX_REQUIRE(StallReasonOfRemoval(0x887A0006, 0, 15u, true) == ShaderStallReason::kBarrierStall);
    // Unknown op does not.
    SX_REQUIRE(StallReasonOfRemoval(0, 0, 99u, true) == ShaderStallReason::kUnknown);
    SX_REQUIRE(StallReasonOfRemoval(0, 0, 99u, false) == ShaderStallReason::kUnknown);

    // DXGI_ERROR_DEVICE_HUNG names a hung device.
    SX_REQUIRE(StallReasonOfRemoval(0x887A0006, 0, 0, false) == ShaderStallReason::kDeviceHung);

    // Any other removal names a generic device removal.
    SX_REQUIRE(StallReasonOfRemoval(0x887A0005, 0, 0, false) == ShaderStallReason::kDeviceRemoved);
    SX_REQUIRE(StallReasonOfRemoval(-1, 0, 0, false) == ShaderStallReason::kDeviceRemoved);

    // Zero removal reason with no other evidence is unknown.
    SX_REQUIRE(StallReasonOfRemoval(0, 0, 0, false) == ShaderStallReason::kUnknown);
}

// ---------------------------------------------------------------------------
// blackwall::gpu::LearnedShaderFallback
// ---------------------------------------------------------------------------

void SaveLoadRoundTrip() {
    LearnedShaderFallback table;
    SX_REQUIRE(table.Record(0x1111ull, ShaderStallReason::kDeviceHung));
    SX_REQUIRE(table.Record(0x2222ull, ShaderStallReason::kPageFault));
    SX_REQUIRE(table.Record(0x1111ull, ShaderStallReason::kBarrierStall));  // counts again
    SX_REQUIRE(table.Count() == 2u);
    SX_REQUIRE(table.Contains(0x1111ull));
    SX_REQUIRE(table.Contains(0x2222ull));
    SX_REQUIRE(!table.Contains(0x3333ull));
    SX_REQUIRE(table.ReasonOf(0x1111ull) == ShaderStallReason::kBarrierStall);
    SX_REQUIRE(table.ReasonOf(0x2222ull) == ShaderStallReason::kPageFault);
    SX_REQUIRE(table.ReasonOf(0x3333ull) == ShaderStallReason::kUnknown);

    std::filesystem::path tmp = TempPath("learn.bin");
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    SX_REQUIRE(table.Save(tmp.string()));
    SX_REQUIRE(std::filesystem::exists(tmp));

    LearnedShaderFallback loaded;
    SX_REQUIRE(loaded.Load(tmp.string()));
    SX_REQUIRE(loaded.Count() == 2u);
    SX_REQUIRE(loaded.Contains(0x1111ull));
    SX_REQUIRE(loaded.Contains(0x2222ull));
    SX_REQUIRE(loaded.ReasonOf(0x1111ull) == ShaderStallReason::kBarrierStall);
    SX_REQUIRE(loaded.ReasonOf(0x2222ull) == ShaderStallReason::kPageFault);

    std::filesystem::remove(tmp, ec);
}

void MissingFileIsAbsent() {
    LearnedShaderFallback table;
    SX_REQUIRE(!table.Load("does-not-exist-9f3a2b7c.bin"));
    SX_REQUIRE(table.Count() == 0u);
    SX_REQUIRE(!table.Contains(1ull));
}

void CorruptMagicRejected() {
    std::filesystem::path tmp = TempPath("badmagic.bin");
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    {
        std::vector<uint8_t> bytes(16, 0x00);
        std::filesystem::path p = tmp;
        std::error_code w;
        std::ofstream out(p, std::ios::binary);
        SX_REQUIRE(out.good());
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        out.close();
    }
    LearnedShaderFallback table;
    SX_REQUIRE(!table.Load(tmp.string()));
    SX_REQUIRE(table.Count() == 0u);
    std::filesystem::remove(tmp, ec);
}

void TruncatedTableRejected() {
    std::filesystem::path tmp = TempPath("trunc.bin");
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    {
        // Header says 2 entries but only provides room for one.
        std::vector<uint8_t> bytes;
        bytes.insert(bytes.end(), {'B', 'W', 'L', 'F'});
        bytes.push_back(1); bytes.push_back(0); bytes.push_back(0); bytes.push_back(0);  // version 1
        bytes.push_back(2); bytes.push_back(0); bytes.push_back(0); bytes.push_back(0);  // count 2
        // Only one entry follows (16 of the required 32 bytes).
        for (int i = 0; i < 16; ++i) bytes.push_back(static_cast<uint8_t>(i));
        std::ofstream out(tmp.string(), std::ios::binary);
        SX_REQUIRE(out.good());
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        out.close();
    }
    LearnedShaderFallback table;
    SX_REQUIRE(!table.Load(tmp.string()));
    SX_REQUIRE(table.Count() == 0u);
    std::filesystem::remove(tmp, ec);
}

void ZeroHashRefusedAndEviction() {
    LearnedShaderFallback table;
    SX_REQUIRE(!table.Record(0ull, ShaderStallReason::kDeviceHung));
    SX_REQUIRE(table.Count() == 0u);

    // Fill to the cap, then add one more: the least-named entry is evicted.
    for (uint32_t i = 0; i < LearnedShaderFallback::kMaxEntries; ++i) {
        SX_REQUIRE(table.Record(1000ull + i, ShaderStallReason::kDeviceRemoved));
    }
    SX_REQUIRE(table.Count() == LearnedShaderFallback::kMaxEntries);
    // All entries have one removal; adding a new one evicts the first (tie).
    SX_REQUIRE(table.Record(9999ull, ShaderStallReason::kPageFault));
    SX_REQUIRE(table.Count() == LearnedShaderFallback::kMaxEntries);
    SX_REQUIRE(table.Contains(9999ull));
    SX_REQUIRE(!table.Contains(1000ull));

    SX_REQUIRE(table.ReasonOf(9999ull) == ShaderStallReason::kPageFault);
    table.Clear();
    SX_REQUIRE(table.Count() == 0u);
}

// ---------------------------------------------------------------------------
// blackwall::dxil pure-CPU helpers
// ---------------------------------------------------------------------------

void PassthroughPolicy() {
    // auto, unset: AMD passes through, everything else refuses.
    DxilPassthroughDecision d = ResolveDxilPassthrough(AdapterVendorClass::kAmd, nullptr);
    SX_REQUIRE(!d.from_environment && !d.unparseable);
    SX_REQUIRE(d.policy == DxilPassthroughPolicy::kPassThrough);

    d = ResolveDxilPassthrough(AdapterVendorClass::kNvidia, nullptr);
    SX_REQUIRE(d.policy == DxilPassthroughPolicy::kRefuse);
    d = ResolveDxilPassthrough(AdapterVendorClass::kIntel, nullptr);
    SX_REQUIRE(d.policy == DxilPassthroughPolicy::kRefuse);
    d = ResolveDxilPassthrough(AdapterVendorClass::kUnknown, nullptr);
    SX_REQUIRE(d.policy == DxilPassthroughPolicy::kRefuse);

    // Explicit states are case-insensitive and reported as from_environment.
    d = ResolveDxilPassthrough(AdapterVendorClass::kNvidia, "on");
    SX_REQUIRE(d.from_environment && d.policy == DxilPassthroughPolicy::kPassThrough);
    d = ResolveDxilPassthrough(AdapterVendorClass::kAmd, "OFF");
    SX_REQUIRE(d.from_environment && d.policy == DxilPassthroughPolicy::kRefuse);
    d = ResolveDxilPassthrough(AdapterVendorClass::kAmd, "Auto");
    SX_REQUIRE(!d.from_environment && !d.unparseable &&
               d.policy == DxilPassthroughPolicy::kPassThrough);

    // Garbage behaves like auto and is flagged unparseable.
    d = ResolveDxilPassthrough(AdapterVendorClass::kNvidia, "onx");
    SX_REQUIRE(d.unparseable && !d.from_environment &&
               d.policy == DxilPassthroughPolicy::kRefuse);
    d = ResolveDxilPassthrough(AdapterVendorClass::kNvidia, "");
    SX_REQUIRE(!d.from_environment && !d.unparseable &&
               d.policy == DxilPassthroughPolicy::kRefuse);

    SX_REQUIRE(std::string(DxilPassthroughPolicyName(DxilPassthroughPolicy::kPassThrough)) ==
               "pass-through");
    SX_REQUIRE(std::string(DxilPassthroughPolicyName(DxilPassthroughPolicy::kRefuse)) ==
               "refuse");
}

void OutcomeClassification() {
    DxilValidationResult ok;
    ok.available = true;
    ok.passed = true;
    SX_REQUIRE(ClassifyDxilOutcome(ok, DxilPassthroughPolicy::kRefuse) ==
               DxilModuleOutcome::kValidated);

    DxilValidationResult refused;
    refused.available = true;
    refused.passed = false;
    refused.call_failed = false;
    SX_REQUIRE(ClassifyDxilOutcome(refused, DxilPassthroughPolicy::kPassThrough) ==
               DxilModuleOutcome::kJudgedRefusal);

    DxilValidationResult call_failed;
    call_failed.available = true;
    call_failed.passed = false;
    call_failed.call_failed = true;
    SX_REQUIRE(ClassifyDxilOutcome(call_failed, DxilPassthroughPolicy::kPassThrough) ==
               DxilModuleOutcome::kCallFailedPassthrough);
    SX_REQUIRE(ClassifyDxilOutcome(call_failed, DxilPassthroughPolicy::kRefuse) ==
               DxilModuleOutcome::kCallFailedRefused);

    DxilValidationResult unavailable;
    unavailable.available = false;
    SX_REQUIRE(ClassifyDxilOutcome(unavailable, DxilPassthroughPolicy::kPassThrough) ==
               DxilModuleOutcome::kUnavailable);
}

void RuntimeValidationSwitch() {
    RuntimeValidateDecision d = ResolveRuntimeDxilValidation(nullptr);
    SX_REQUIRE(!d.enabled && !d.unparseable);
    d = ResolveRuntimeDxilValidation("");
    SX_REQUIRE(!d.enabled && !d.unparseable);

    d = ResolveRuntimeDxilValidation("on");
    SX_REQUIRE(d.enabled && !d.unparseable);
    d = ResolveRuntimeDxilValidation("1");
    SX_REQUIRE(d.enabled);
    d = ResolveRuntimeDxilValidation("true");
    SX_REQUIRE(d.enabled);
    d = ResolveRuntimeDxilValidation("yes");
    SX_REQUIRE(d.enabled);

    d = ResolveRuntimeDxilValidation("off");
    SX_REQUIRE(!d.enabled && !d.unparseable);
    d = ResolveRuntimeDxilValidation("0");
    SX_REQUIRE(!d.enabled);
    d = ResolveRuntimeDxilValidation("false");
    SX_REQUIRE(!d.enabled);
    d = ResolveRuntimeDxilValidation("no");
    SX_REQUIRE(!d.enabled);

    d = ResolveRuntimeDxilValidation("maybe");
    SX_REQUIRE(!d.enabled && d.unparseable);
    d = ResolveRuntimeDxilValidation("ONX");
    SX_REQUIRE(!d.enabled && d.unparseable);

#ifndef _WIN32
    SX_REQUIRE(FindDxilDllPath().empty());
#endif
}

// Empty/truncated/invalid container bytes are rejected cleanly without a GPU.
// With dxil.dll absent this still returns a clean failure rather than crashing.
void ContainerRejectedWithoutGpu() {
    DxilValidationResult r = ValidateDxbcContainer({});
    SX_REQUIRE(!r.available);
    SX_REQUIRE(!r.passed);
    SX_REQUIRE(!r.error.empty());

    // Truncated DXBC/DXIL-looking bytes: rejected, not judged.
    std::vector<uint8_t> truncated = {'D', 'X', 'B', 'C', 0x01, 0x00};
    r = ValidateDxbcContainer(truncated);
    SX_REQUIRE(!r.passed);

    std::vector<uint8_t> garbage(64, 0xAA);
    r = ValidateDxbcContainer(garbage);
    SX_REQUIRE(!r.passed);
}

// ---------------------------------------------------------------------------
// blackwall::gpu pipeline pool - pure-CPU queueing/priority/status
// ---------------------------------------------------------------------------

void PoolSizingAndOverride() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;

    PipelinePoolSizing none = SizePipelinePoolForMachine(0, 0);
    SX_REQUIRE(none.workers == 2u);
    SX_REQUIRE(none.ram_band_gib == 16u);

    PipelinePoolSizing small = SizePipelinePoolForMachine(16, 15 * gib);
    SX_REQUIRE(small.steady_workers == 12u);
    SX_REQUIRE(small.ram_cap_workers == 4u);
    SX_REQUIRE(small.workers == 4u);

    PipelinePoolSizing wide = SizePipelinePoolForMachine(64, 64 * gib);
    SX_REQUIRE(wide.workers == kMaxPipelineWorkers);
    SX_REQUIRE(wide.ram_band_gib == 0u);

    // Override wins over the machine, clamped; unreadable falls to default.
    SX_REQUIRE(ResolvePipelineWorkers(nullptr, 16, 32 * gib - 1) == 8u);
    SX_REQUIRE(ResolvePipelineWorkers("3", 16, 32 * gib - 1) == 3u);
    SX_REQUIRE(ResolvePipelineWorkers("0", 16, 32 * gib - 1) == 1u);
    SX_REQUIRE(ResolvePipelineWorkers("999", 16, 32 * gib - 1) == kMaxPipelineWorkers);
    SX_REQUIRE(ResolvePipelineWorkers("abc", 16, 32 * gib - 1) == kDefaultPipelineWorkers);
}

void SubmitAwaitStatusBehavior() {
    PipelineWorkerPool pool(2, 10000);

    int runs = 0;
    SX_REQUIRE(pool.Submit(0x100ull, [&runs]() {
        ++runs;
        return Status::Ok();
    }));
    // Same key is not submitted twice.
    SX_REQUIRE(!pool.Submit(0x100ull, []() { return Status::Ok(); }));

    const PipelineAwaitResult r = pool.Await(0x100ull);
    SX_REQUIRE(r.outcome == PipelineWait::kReady);
    SX_REQUIRE(!r.waited_before);
    SX_REQUIRE(runs == 1);

    // Already finished: a later await answers the finished state at once. It
    // does not consume the wait budget, so waited_before stays false (that
    // flag belongs to a key whose one wait was spent while its compile was
    // still running).
    const PipelineAwaitResult again = pool.Await(0x100ull);
    SX_REQUIRE(again.outcome == PipelineWait::kReady);
    SX_REQUIRE(!again.waited_before);
    SX_REQUIRE(again.waited_us == 0u);
    SX_REQUIRE(pool.IsDone(0x100ull));
    SX_REQUIRE(!pool.IsBad(0x100ull));
    SX_REQUIRE(!pool.IsSlow(0x100ull));

    pool.Drain();
    SX_REQUIRE(pool.Stats().compiled == 1u);
}

void FailedCompileRememberedAsBad() {
    PipelineWorkerPool pool(1, 10000, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes);
    SX_REQUIRE(pool.Submit(0x200ull, []() { return Status{StatusCode::ShaderError}; }));
    const PipelineAwaitResult r = pool.Await(0x200ull);
    // The compile finished and failed, so the state is remembered as bad.
    SX_REQUIRE(r.outcome == PipelineWait::kBad);
    SX_REQUIRE(!r.waited_before);
    SX_REQUIRE(pool.IsBad(0x200ull));
    // A bad key is not submitted again.
    SX_REQUIRE(!pool.Submit(0x200ull, []() { return Status::Ok(); }));
    // CompileNow on a bad key refuses without running.
    bool ran = false;
    Status s = pool.CompileNow(0x200ull, [&ran]() { ran = true; return Status::Ok(); });
    SX_REQUIRE(!s.ok());
    SX_REQUIRE(!ran);
    pool.Drain();
}

void WaitTimesOutOnceThenAnswers() {
    // The gate holds the compile open until this test releases it, so the
    // timeout does not depend on how fast a worker thread picks the job up.
    PipelineWorkerPool pool(1, 5, kDefaultSlowPipelineMicros);
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool released = false;
    SX_REQUIRE(pool.Submit(0x300ull, [&gate_mutex, &gate_cv, &released]() {
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate_cv.wait(lock, [&released]() { return released; });
        return Status::Ok();
    }));

    // First wait: the compile cannot finish, so the five millisecond budget
    // runs out and is spent.
    const PipelineAwaitResult first = pool.Await(0x300ull);
    SX_REQUIRE(first.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(!first.waited_before);
    SX_REQUIRE(pool.Stats().waits == 1u);
    SX_REQUIRE(pool.Stats().timeouts == 1u);

    // Second wait: the budget is already spent, so it answers at once without
    // waiting and says so.
    const PipelineAwaitResult second = pool.Await(0x300ull);
    SX_REQUIRE(second.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(second.waited_before);
    SX_REQUIRE(second.waited_us == 0u);
    SX_REQUIRE(pool.Stats().waits == 1u);

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        released = true;
    }
    gate_cv.notify_all();
    pool.Drain();

    // Once the compile has finished, a later await answers the state itself.
    const PipelineAwaitResult third = pool.Await(0x300ull);
    SX_REQUIRE(third.outcome == PipelineWait::kReady);
    SX_REQUIRE(!third.waited_before);
}

}  // namespace

int main() {
    StallReasonMapping();
    SaveLoadRoundTrip();
    MissingFileIsAbsent();
    CorruptMagicRejected();
    TruncatedTableRejected();
    ZeroHashRefusedAndEviction();
    PassthroughPolicy();
    OutcomeClassification();
    RuntimeValidationSwitch();
    ContainerRejectedWithoutGpu();
    PoolSizingAndOverride();
    SubmitAwaitStatusBehavior();
    FailedCompileRememberedAsBad();
    WaitTimesOutOnceThenAnswers();
    std::cout << "[test_shader_cpu_units] PASSED\n";
    return 0;
}
