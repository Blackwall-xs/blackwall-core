// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1204: the low-RAM host class. Device-free: the class is a pure
// derivation over a measured host RAM figure, and the held-state ceiling is
// exercised on the pipeline book's preload accounting with no device.
#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <string>

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/runtime/spare_heap_trim.h"

namespace {

using namespace blackwall::gpu;

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;

void SetEnv(const char* name, const char* value) {
#if defined(_MSC_VER)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

void TestModeSpellings() {
    SX_REQUIRE(HostMemoryClassModeFromValue(nullptr) == HostMemoryClassMode::kAuto);
    SX_REQUIRE(HostMemoryClassModeFromValue("") == HostMemoryClassMode::kAuto);
    SX_REQUIRE(HostMemoryClassModeFromValue("auto") == HostMemoryClassMode::kAuto);
    SX_REQUIRE(HostMemoryClassModeFromValue("AUTO") == HostMemoryClassMode::kAuto);
    SX_REQUIRE(HostMemoryClassModeFromValue("on") == HostMemoryClassMode::kOn);
    SX_REQUIRE(HostMemoryClassModeFromValue("ON") == HostMemoryClassMode::kOn);
    SX_REQUIRE(HostMemoryClassModeFromValue("1") == HostMemoryClassMode::kOn);
    SX_REQUIRE(HostMemoryClassModeFromValue("true") == HostMemoryClassMode::kOn);
    SX_REQUIRE(HostMemoryClassModeFromValue("yes") == HostMemoryClassMode::kOn);
    SX_REQUIRE(HostMemoryClassModeFromValue("YES") == HostMemoryClassMode::kOn);
    SX_REQUIRE(HostMemoryClassModeFromValue("off") == HostMemoryClassMode::kOff);
    SX_REQUIRE(HostMemoryClassModeFromValue("OFF") == HostMemoryClassMode::kOff);
    SX_REQUIRE(HostMemoryClassModeFromValue("0") == HostMemoryClassMode::kOff);
    SX_REQUIRE(HostMemoryClassModeFromValue("false") == HostMemoryClassMode::kOff);
    SX_REQUIRE(HostMemoryClassModeFromValue("no") == HostMemoryClassMode::kOff);
    SX_REQUIRE(HostMemoryClassModeFromValue("NO") == HostMemoryClassMode::kOff);
    SX_REQUIRE(HostMemoryClassModeFromValue("unknown") == HostMemoryClassMode::kAuto);
    SX_REQUIRE(std::string(HostMemoryClassName(HostMemoryClass::kStandard)) == "standard");
    SX_REQUIRE(std::string(HostMemoryClassName(HostMemoryClass::kLowRam)) == "low-ram");
}

void TestSmallHostDerivesTightenedLimits() {
    const uint64_t small_hosts[] = {8ull * kGiB, 16ull * kGiB, 23ull * kGiB};
    for (uint64_t ram : small_hosts) {
        SX_REQUIRE(ClassifyHostMemoryClass(ram) == HostMemoryClass::kLowRam);
        const HostMemoryClassLimits limits =
            DeriveHostMemoryClassLimits(HostMemoryClassMode::kAuto, ram);
        SX_REQUIRE(limits.mode == HostMemoryClassMode::kAuto);
        SX_REQUIRE(limits.host_class == HostMemoryClass::kLowRam);
        SX_REQUIRE(limits.armed);
        SX_REQUIRE(limits.idle_release_seconds == kLowRamHostIdleReleaseSeconds);
        SX_REQUIRE(limits.idle_release_seconds < kDefaultHostIdleReleaseSeconds);
        SX_REQUIRE(limits.spare_heap_trim_arms);
        SX_REQUIRE(limits.held_pipeline_state_ceiling_bytes ==
                   kLowRamHeldPipelineStateCeilingBytes);
    }
}

void TestLargeHostDerivesTodaysConstants() {
    const uint64_t large_hosts[] = {24ull * kGiB, 32ull * kGiB, 64ull * kGiB, 128ull * kGiB};
    for (uint64_t ram : large_hosts) {
        const HostMemoryClassLimits limits =
            ResolveHostMemoryClassLimits("auto", ram);
        SX_REQUIRE(limits.host_class == HostMemoryClass::kStandard);
        SX_REQUIRE(!limits.armed);
        SX_REQUIRE(limits.idle_release_seconds == kDefaultHostIdleReleaseSeconds);
        SX_REQUIRE(limits.idle_release_seconds == 5u);
        SX_REQUIRE(!limits.spare_heap_trim_arms);
        SX_REQUIRE(limits.held_pipeline_state_ceiling_bytes ==
                   kDefaultHeldPipelineStateCeilingBytes);
        SX_REQUIRE(limits.held_pipeline_state_ceiling_bytes == 0u);
    }
    // An unreadable RAM figure (zero) stays the standard class.
    const HostMemoryClassLimits unreadable = ResolveHostMemoryClassLimits(nullptr, 0);
    SX_REQUIRE(unreadable.host_class == HostMemoryClass::kStandard);
    SX_REQUIRE(!unreadable.armed);
    SX_REQUIRE(unreadable.idle_release_seconds == kDefaultHostIdleReleaseSeconds);
    SX_REQUIRE(unreadable.held_pipeline_state_ceiling_bytes == 0u);
}

void TestExplicitOffKeepsTodaysConstantsOnAnyHost() {
    const uint64_t hosts[] = {8ull * kGiB, 16ull * kGiB, 64ull * kGiB, 128ull * kGiB};
    for (uint64_t ram : hosts) {
        const HostMemoryClassLimits limits = ResolveHostMemoryClassLimits("off", ram);
        SX_REQUIRE(limits.mode == HostMemoryClassMode::kOff);
        SX_REQUIRE(limits.host_class == HostMemoryClass::kStandard);
        SX_REQUIRE(!limits.armed);
        SX_REQUIRE(limits.idle_release_seconds == kDefaultHostIdleReleaseSeconds);
        SX_REQUIRE(!limits.spare_heap_trim_arms);
        SX_REQUIRE(limits.held_pipeline_state_ceiling_bytes ==
                   kDefaultHeldPipelineStateCeilingBytes);
    }
}

void TestExplicitOnArmsTheClassOnAnyHost() {
    const HostMemoryClassLimits limits = ResolveHostMemoryClassLimits("on", 128ull * kGiB);
    SX_REQUIRE(limits.mode == HostMemoryClassMode::kOn);
    SX_REQUIRE(limits.host_class == HostMemoryClass::kLowRam);
    SX_REQUIRE(limits.armed);
    SX_REQUIRE(limits.idle_release_seconds == kLowRamHostIdleReleaseSeconds);
    SX_REQUIRE(limits.spare_heap_trim_arms);
    SX_REQUIRE(limits.held_pipeline_state_ceiling_bytes ==
               kLowRamHeldPipelineStateCeilingBytes);
}

void TestBookHoldRefusesStateAboveClassCeiling() {
    PreloadCeilingLimits limits;
    limits.card_tenths = kDefaultPreloadCardTenths;
    limits.held_state_ceiling_bytes = 1000;
    WarmStartPreloadCeiling ceiling(limits, PreloadMemoryFacts{});
    SX_REQUIRE(ceiling.held_state_ceiling_bytes() == 1000u);
    SX_REQUIRE(ceiling.Admit(600));
    SX_REQUIRE(ceiling.admitted_count() == 1u && ceiling.admitted_bytes() == 600u);
    // The state that would cross the class ceiling is refused and counted.
    SX_REQUIRE(!ceiling.Admit(600));
    SX_REQUIRE(ceiling.held_state_refused() == 1u);
    SX_REQUIRE(ceiling.held_state_refused_bytes() == 600u);
    SX_REQUIRE(ceiling.admitted_count() == 1u && ceiling.admitted_bytes() == 600u);
    SX_REQUIRE(ceiling.deferred_count() == 1u && ceiling.deferred_bytes() == 600u);
    // The refusal is not latched: a state that fits still lands.
    SX_REQUIRE(ceiling.Admit(300));
    SX_REQUIRE(ceiling.admitted_count() == 2u && ceiling.admitted_bytes() == 900u);
    SX_REQUIRE(!ceiling.Admit(101));
    SX_REQUIRE(ceiling.held_state_refused() == 2u);
    SX_REQUIRE(ceiling.held_state_refused_bytes() == 701u);
}

void TestInRunPlanKeepsScanningAfterClassCeilingRefusal() {
    auto make_entry = [](uint64_t key, uint64_t bytes) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.shader_bytes = bytes;
        entry.vs_blob = PipelineBookShaderBlobName(key ^ 0x1204ull);
        return entry;
    };
    const std::vector<PipelineBookEntry> book = {
        make_entry(0x12041ull, 600),
        make_entry(0x12042ull, 600),
        make_entry(0x12043ull, 300),
    };
    PreloadCeilingLimits limits;
    limits.held_state_ceiling_bytes = 1000;
    WarmStartPreloadCeiling ceiling(limits, PreloadMemoryFacts{});
    PipelineWorkerPool pool(1, 100);
    const PipelinePreloadPlan plan = PlanPipelinePreload(book, pool, &ceiling);
    SX_REQUIRE(plan.stats.unique == 3u);
    SX_REQUIRE(plan.stats.admitted == 2u);
    SX_REQUIRE(plan.stats.deferred == 1u);
    SX_REQUIRE(plan.stats.admitted_bytes == 900u);
    SX_REQUIRE(ceiling.held_state_refused() == 1u);
    SX_REQUIRE(ceiling.held_state_refused_bytes() == 600u);
    SX_REQUIRE(plan.stats.stop == PreloadStopReason::kNone);
}

void TestDerivedSmallHostCeilingAppliesToTheBook() {
    const HostMemoryClassLimits small =
        DeriveHostMemoryClassLimits(HostMemoryClassMode::kAuto, 16ull * kGiB);
    PreloadCeilingLimits limits;
    limits.held_state_ceiling_bytes = small.held_pipeline_state_ceiling_bytes;
    WarmStartPreloadCeiling ceiling(limits, PreloadMemoryFacts{});
    SX_REQUIRE(ceiling.Admit(kLowRamHeldPipelineStateCeilingBytes));
    SX_REQUIRE(!ceiling.Admit(1));
    SX_REQUIRE(ceiling.held_state_refused() == 1u);
    SX_REQUIRE(ceiling.held_state_refused_bytes() == 1u);
    // With today's constants (zero ceiling) the book is not capped by class.
    PreloadCeilingLimits today;
    today.held_state_ceiling_bytes = kDefaultHeldPipelineStateCeilingBytes;
    WarmStartPreloadCeiling uncapped(today, PreloadMemoryFacts{});
    SX_REQUIRE(uncapped.Admit(kLowRamHeldPipelineStateCeilingBytes + 1u));
    SX_REQUIRE(uncapped.held_state_refused() == 0u);
    SX_REQUIRE(uncapped.held_state_ceiling_bytes() == 0u);
}

void TestIdleWindowShortensOnlyWhileArmed() {
    SetEnv("BLACKWALL_HOST_MEMORY_CLASS", "off");
    {
        blackwall::runtime::SpareHeapTrimPump pump(1000);
        SX_REQUIRE(!pump.host_memory_limits().armed);
        SX_REQUIRE(pump.idle_age_ms() == 5000u);
        SX_REQUIRE(!pump.host_memory_limits().spare_heap_trim_arms);
    }
    SetEnv("BLACKWALL_HOST_MEMORY_CLASS", "on");
    {
        blackwall::runtime::SpareHeapTrimPump pump(1000);
        SX_REQUIRE(pump.host_memory_limits().armed);
        SX_REQUIRE(pump.idle_age_ms() == 2000u);
        SX_REQUIRE(pump.host_memory_limits().spare_heap_trim_arms);
    }
    SetEnv("BLACKWALL_HOST_MEMORY_CLASS", nullptr);
}

void TestHostMemoryLineNamesClassAndLimits() {
    const HostMemoryClassLimits small =
        DeriveHostMemoryClassLimits(HostMemoryClassMode::kAuto, 16ull * kGiB);
    const std::string line = FormatHostMemoryClassLine(small);
    SX_REQUIRE(line.find("[Blackwall][host-memory]") != std::string::npos);
    SX_REQUIRE(line.find("class=low-ram") != std::string::npos);
    SX_REQUIRE(line.find("switch=auto") != std::string::npos);
    SX_REQUIRE(line.find("armed=1") != std::string::npos);
    SX_REQUIRE(line.find("idle_release_seconds=2") != std::string::npos);
    SX_REQUIRE(line.find("spare_heap_trim=1") != std::string::npos);
    SX_REQUIRE(line.find("held_pipeline_state_ceiling_bytes=536870912") !=
               std::string::npos);
    const std::string today = FormatHostMemoryClassLine(
        DeriveHostMemoryClassLimits(HostMemoryClassMode::kOff, 16ull * kGiB));
    SX_REQUIRE(today.find("class=standard") != std::string::npos);
    SX_REQUIRE(today.find("idle_release_seconds=5") != std::string::npos);
    SX_REQUIRE(today.find("spare_heap_trim=0") != std::string::npos);
    SX_REQUIRE(today.find("held_pipeline_state_ceiling_bytes=0") != std::string::npos);
}

}  // namespace

int main() {
    TestModeSpellings();
    TestSmallHostDerivesTightenedLimits();
    TestLargeHostDerivesTodaysConstants();
    TestExplicitOffKeepsTodaysConstantsOnAnyHost();
    TestExplicitOnArmsTheClassOnAnyHost();
    TestBookHoldRefusesStateAboveClassCeiling();
    TestInRunPlanKeepsScanningAfterClassCeilingRefusal();
    TestDerivedSmallHostCeilingAppliesToTheBook();
    TestIdleWindowShortensOnlyWhileArmed();
    TestHostMemoryLineNamesClassAndLimits();
    return 0;
}
