// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F68 - the smart discrete-GPU adapter selection, the VRAM-based Series
// X/S profile auto-tuning, and the 4-6 GiB low-VRAM OOM guards, all with no
// device and no host API behind any of it.
//
// What is checked here:
//  * the kind a descriptor states: the software flag is WARP whatever its
//    memory says, two GiB of dedicated memory or more is a discrete card,
//    something dedicated but smaller is an integrated GPU, and nothing
//    dedicated is an adapter the descriptors say nothing about;
//  * the selection picks the discrete card when there is one - before an
//    integrated adapter regardless of the order DXGI enumerated them in,
//    before the software adapter, and past a discrete card whose driver
//    refuses its own device; when there is no discrete card the integrated
//    one wins, the larger dedicated memory breaks a kind tie, and the
//    enumeration order breaks an equal-memory tie; an empty or unusable list
//    answers none;
//  * the profile an adapter tunes to: at the Series X figure the Series X
//    profile, one byte under it the Series S one, and the low-VRAM band
//    stated on the Series S side from the 6 GiB soft limit down;
//  * the guard's pressure: none above the soft limit, throttle in the 4-6 GiB
//    band (at the soft limit itself included, one byte above the hard limit
//    included), critical at or under the hard limit;
//  * the guard's decisions per class at each pressure: everything granted
//    with no cap and no eviction when the guard stays out of the way; in the
//    band, a cache or placeable request inside the throttle cap granted, one
//    above it refused, and a title-demand or required request granted with
//    the eviction pass first; at critical, the opportunistic classes refused
//    outright and the drawing classes granted with the eviction pass first;
//  * the stage's switch: unset, empty, `0`, `off` and `false` are off, and
//    `1`, `on` and `true` are on.

#include "sx_check.h"

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/gpu/adapter_selection.h"

namespace {

using blackwall::gpu::AdapterCandidate;
using blackwall::gpu::AdapterKind;
using blackwall::gpu::ConsoleProfile;
using blackwall::gpu::kLowVramHardLimitBytes;
using blackwall::gpu::kLowVramSoftLimitBytes;
using blackwall::gpu::kLowVramThrottleMaxRequestBytes;
using blackwall::gpu::kSeriesSVramBytes;
using blackwall::gpu::kSeriesXVramBytes;
using blackwall::gpu::kVramGiB;
using blackwall::gpu::OomDecision;
using blackwall::gpu::OomGuardOptions;
using blackwall::gpu::OomGuardPlan;
using blackwall::gpu::OomGuardRequest;
using blackwall::gpu::OomPressure;
using blackwall::gpu::PlanLowVramAllocation;
using blackwall::gpu::SelectConsoleProfile;
using blackwall::gpu::SelectDiscreteAdapter;
using blackwall::gpu::SmartAdapterSelectionFromEnvironment;
using blackwall::VramBudgetClass;

AdapterCandidate Candidate(uint64_t dedicated_mib, bool software, bool creatable,
                           size_t order) {
    AdapterCandidate candidate;
    candidate.description = "adapter";
    candidate.dedicated_video_memory = dedicated_mib * 1024ull * 1024ull;
    candidate.shared_system_memory = 8ull * kVramGiB;
    candidate.vendor_id = 0x1002;
    candidate.device_id = 0x73BF;
    candidate.software = software;
    candidate.device_creatable = creatable;
    candidate.enumeration_order = order;
    return candidate;
}

void CheckClassification() {
    SX_REQUIRE(blackwall::gpu::ClassifyAdapterKind(Candidate(24576, false, true, 0)) ==
               AdapterKind::kDiscrete);
    // Exactly the two GiB line is a discrete card; one byte under it is not.
    SX_REQUIRE(blackwall::gpu::ClassifyAdapterKind(Candidate(2048, false, true, 0)) ==
               AdapterKind::kDiscrete);
    // One byte under the two GiB line is an integrated GPU, not a discrete one.
    AdapterCandidate just_under_discrete;
    just_under_discrete.description = "adapter";
    just_under_discrete.dedicated_video_memory = kVramGiB * 2ull - 1;
    just_under_discrete.shared_system_memory = 8ull * kVramGiB;
    just_under_discrete.vendor_id = 0x1002;
    just_under_discrete.device_id = 0x73BF;
    SX_REQUIRE(blackwall::gpu::ClassifyAdapterKind(just_under_discrete) ==
               AdapterKind::kIntegrated);
    // The software flag wins over whatever memory the descriptor reports.
    SX_REQUIRE(blackwall::gpu::ClassifyAdapterKind(Candidate(24576, true, true, 0)) ==
               AdapterKind::kSoftware);
    // A small dedicated value is an integrated GPU, not a guess upward.
    SX_REQUIRE(blackwall::gpu::ClassifyAdapterKind(Candidate(512, false, true, 0)) ==
               AdapterKind::kIntegrated);
    // Nothing dedicated and nothing shared: the kind is unknown, not a guess.
    AdapterCandidate silent;
    silent.dedicated_video_memory = 0;
    silent.shared_system_memory = 0;
    SX_REQUIRE(blackwall::gpu::ClassifyAdapterKind(silent) == AdapterKind::kUnknown);

    SX_REQUIRE(std::string(blackwall::gpu::AdapterKindName(AdapterKind::kDiscrete)) ==
               "discrete");
    SX_REQUIRE(std::string(blackwall::gpu::AdapterKindName(AdapterKind::kIntegrated)) ==
               "integrated");
    SX_REQUIRE(std::string(blackwall::gpu::AdapterKindName(AdapterKind::kSoftware)) ==
               "software");
    SX_REQUIRE(std::string(blackwall::gpu::AdapterKindName(AdapterKind::kUnknown)) ==
               "unknown");
}

void CheckSelection() {
    // The discrete card wins wherever DXGI enumerated it.
    std::vector<AdapterCandidate> igpu_first = {
        Candidate(512, false, true, 0),     // integrated, enumerated first
        Candidate(12288, false, true, 1),   // discrete, enumerated second
    };
    const size_t picked = SelectDiscreteAdapter(igpu_first);
    SX_REQUIRE(picked != static_cast<size_t>(-1));
    SX_REQUIRE(picked == 1);

    std::vector<AdapterCandidate> dgpu_first = {
        Candidate(12288, false, true, 0),
        Candidate(512, false, true, 1),
    };
    SX_REQUIRE(SelectDiscreteAdapter(dgpu_first) == 0);

    // WARP is the last resort, even when it is enumerated first and the
    // integrated card is a small one.
    std::vector<AdapterCandidate> warp_first = {
        Candidate(0, true, true, 0),
        Candidate(512, false, true, 1),
    };
    SX_REQUIRE(SelectDiscreteAdapter(warp_first) == 1);

    // Nothing but WARP: WARP it is, so a host without a real card still boots.
    std::vector<AdapterCandidate> warp_only = {Candidate(0, true, true, 0)};
    SX_REQUIRE(SelectDiscreteAdapter(warp_only) == 0);

    // A discrete card whose driver refuses its own device is never the
    // answer; the integrated one that works is.
    std::vector<AdapterCandidate> dead_dgpu = {
        Candidate(12288, false, false, 0),
        Candidate(512, false, true, 1),
    };
    SX_REQUIRE(SelectDiscreteAdapter(dead_dgpu) == 1);

    // No discrete card: the larger integrated card wins over the smaller one
    // and over the software adapter.
    std::vector<AdapterCandidate> igpu_and_warp = {
        Candidate(0, true, true, 0),
        Candidate(512, false, true, 1),
        Candidate(1024, false, true, 2),
    };
    SX_REQUIRE(SelectDiscreteAdapter(igpu_and_warp) == 2);

    // Within a kind, the larger dedicated memory wins.
    std::vector<AdapterCandidate> two_dgpus = {
        Candidate(8192, false, true, 0),
        Candidate(16384, false, true, 1),
    };
    SX_REQUIRE(SelectDiscreteAdapter(two_dgpus) == 1);

    // Equal memory: the lower enumeration order wins, so the selection is
    // stable on a host with two equal cards.
    std::vector<AdapterCandidate> equal_dgpus = {
        Candidate(16384, false, true, 1),
        Candidate(16384, false, true, 0),
    };
    SX_REQUIRE(SelectDiscreteAdapter(equal_dgpus) == 1);

    // An empty list, and a list where nothing can create a device, answer
    // none rather than picking something that cannot start.
    SX_REQUIRE(SelectDiscreteAdapter({}) == static_cast<size_t>(-1));
    std::vector<AdapterCandidate> all_dead = {
        Candidate(12288, false, false, 0),
        Candidate(512, false, false, 1),
    };
    SX_REQUIRE(SelectDiscreteAdapter(all_dead) == static_cast<size_t>(-1));
}

void CheckProfile() {
    // At the Series X figure the Series X profile; one byte under it the
    // Series S one.
    blackwall::gpu::ConsoleProfilePlan x = SelectConsoleProfile(kSeriesXVramBytes);
    SX_REQUIRE(x.profile == ConsoleProfile::kSeriesX);
    SX_REQUIRE(std::string(x.profile_name) == "Series X");
    SX_REQUIRE(x.console_memory_bytes == kSeriesXVramBytes);
    SX_REQUIRE(!x.low_vram);

    blackwall::gpu::ConsoleProfilePlan just_under =
        SelectConsoleProfile(kSeriesXVramBytes - 1);
    SX_REQUIRE(just_under.profile == ConsoleProfile::kSeriesS);
    SX_REQUIRE(std::string(just_under.profile_name) == "Series S");
    SX_REQUIRE(just_under.console_memory_bytes == kSeriesSVramBytes);
    SX_REQUIRE(!just_under.low_vram);

    // A 12 GiB card tunes to the Series S profile and stays out of the
    // low-VRAM band; a 10 GiB one tunes to Series S as well.
    blackwall::gpu::ConsoleProfilePlan twelve = SelectConsoleProfile(12ull * kVramGiB);
    SX_REQUIRE(twelve.profile == ConsoleProfile::kSeriesS);
    SX_REQUIRE(!twelve.low_vram);
    blackwall::gpu::ConsoleProfilePlan ten = SelectConsoleProfile(kSeriesSVramBytes);
    SX_REQUIRE(ten.profile == ConsoleProfile::kSeriesS);
    SX_REQUIRE(!ten.low_vram);

    // The low-VRAM band: at the 6 GiB soft limit the guards arm, one byte
    // above it they do not, and everything under the limit arms too.
    blackwall::gpu::ConsoleProfilePlan six = SelectConsoleProfile(kLowVramSoftLimitBytes);
    SX_REQUIRE(six.profile == ConsoleProfile::kSeriesS);
    SX_REQUIRE(six.low_vram);
    blackwall::gpu::ConsoleProfilePlan just_over =
        SelectConsoleProfile(kLowVramSoftLimitBytes + 1);
    SX_REQUIRE(!just_over.low_vram);
    SX_REQUIRE(SelectConsoleProfile(kLowVramHardLimitBytes).low_vram);
    SX_REQUIRE(SelectConsoleProfile(2ull * kVramGiB).low_vram);

    SX_REQUIRE(blackwall::gpu::LowVramGuardsApply(kLowVramSoftLimitBytes));
    SX_REQUIRE(!blackwall::gpu::LowVramGuardsApply(kLowVramSoftLimitBytes + 1));
    SX_REQUIRE(blackwall::gpu::LowVramGuardsApply(0));
}

void CheckGuardPressure() {
    OomGuardOptions options;

    // Above the soft limit the guard stays out of the way.
    OomGuardRequest request;
    request.cls = VramBudgetClass::kCache;
    request.request_bytes = 1024ull * 1024ull * 1024ull;
    request.available_bytes = kLowVramSoftLimitBytes + 1;
    OomGuardPlan plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kGranted);
    SX_REQUIRE(plan.pressure == OomPressure::kNone);
    SX_REQUIRE(plan.throttle_max_request_bytes == 0);
    SX_REQUIRE(!plan.evict_first);

    // At the soft limit itself the throttle arms, and it holds through the
    // band down to one byte above the hard limit.
    request.available_bytes = kLowVramSoftLimitBytes;
    SX_REQUIRE(PlanLowVramAllocation(options, request).pressure == OomPressure::kThrottle);
    request.available_bytes = 5ull * kVramGiB;
    SX_REQUIRE(PlanLowVramAllocation(options, request).pressure == OomPressure::kThrottle);
    request.available_bytes = kLowVramHardLimitBytes + 1;
    SX_REQUIRE(PlanLowVramAllocation(options, request).pressure == OomPressure::kThrottle);

    // At the hard limit and under it, critical pressure.
    request.available_bytes = kLowVramHardLimitBytes;
    SX_REQUIRE(PlanLowVramAllocation(options, request).pressure == OomPressure::kCritical);
    request.available_bytes = 3ull * kVramGiB;
    SX_REQUIRE(PlanLowVramAllocation(options, request).pressure == OomPressure::kCritical);

    SX_REQUIRE(std::string(blackwall::gpu::OomPressureName(OomPressure::kNone)) == "none");
    SX_REQUIRE(std::string(blackwall::gpu::OomPressureName(OomPressure::kThrottle)) ==
               "throttle");
    SX_REQUIRE(std::string(blackwall::gpu::OomPressureName(OomPressure::kCritical)) ==
               "critical");
}

void CheckGuardDecisions() {
    OomGuardOptions options;
    OomGuardRequest request;

    // In the band: a cache request inside the throttle cap is granted, at the
    // cap exactly granted, and one byte above it refused - the opportunistic
    // classes wait instead of spending the headroom the next frame needs.
    request.cls = VramBudgetClass::kCache;
    request.request_bytes = kLowVramThrottleMaxRequestBytes;
    request.available_bytes = 5ull * kVramGiB;
    OomGuardPlan plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kGranted);
    SX_REQUIRE(plan.pressure == OomPressure::kThrottle);
    SX_REQUIRE(plan.throttle_max_request_bytes == kLowVramThrottleMaxRequestBytes);
    SX_REQUIRE(!plan.evict_first);

    request.request_bytes = kLowVramThrottleMaxRequestBytes + 1;
    plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kRefused);
    SX_REQUIRE(plan.pressure == OomPressure::kThrottle);

    // A placeable request follows the same rule in the band.
    request.cls = VramBudgetClass::kPlaceable;
    request.request_bytes = kLowVramThrottleMaxRequestBytes + 1;
    SX_REQUIRE(PlanLowVramAllocation(options, request).decision == OomDecision::kRefused);
    request.request_bytes = 1024ull * 1024ull;
    SX_REQUIRE(PlanLowVramAllocation(options, request).decision == OomDecision::kGranted);

    // The classes the frame draws with are granted in the band, but asked to
    // evict first so the request lands on memory that was actually free.
    request.cls = VramBudgetClass::kTitleDemand;
    request.request_bytes = kLowVramThrottleMaxRequestBytes + 1;
    plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kGranted);
    SX_REQUIRE(plan.evict_first);
    request.cls = VramBudgetClass::kRequired;
    plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kGranted);
    SX_REQUIRE(plan.evict_first);

    // At critical pressure the opportunistic classes are refused outright -
    // the fail-soft path - and the drawing classes still go through, with the
    // eviction pass first.
    request.cls = VramBudgetClass::kCache;
    request.request_bytes = 1024ull;
    request.available_bytes = kLowVramHardLimitBytes;
    plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kRefused);
    SX_REQUIRE(plan.pressure == OomPressure::kCritical);
    request.cls = VramBudgetClass::kPlaceable;
    SX_REQUIRE(PlanLowVramAllocation(options, request).decision == OomDecision::kRefused);

    request.cls = VramBudgetClass::kTitleDemand;
    plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kGranted);
    SX_REQUIRE(plan.evict_first);
    request.cls = VramBudgetClass::kRequired;
    plan = PlanLowVramAllocation(options, request);
    SX_REQUIRE(plan.decision == OomDecision::kGranted);
    SX_REQUIRE(plan.evict_first);

    SX_REQUIRE(std::string(blackwall::gpu::OomDecisionName(OomDecision::kGranted)) ==
               "granted");
    SX_REQUIRE(std::string(blackwall::gpu::OomDecisionName(OomDecision::kRefused)) ==
               "refused");
}

void CheckSwitch() {
    // Off until the environment says otherwise.
    SX_REQUIRE(!SmartAdapterSelectionFromEnvironment(nullptr));
    SX_REQUIRE(!SmartAdapterSelectionFromEnvironment(""));
    SX_REQUIRE(!SmartAdapterSelectionFromEnvironment("0"));
    SX_REQUIRE(!SmartAdapterSelectionFromEnvironment("off"));
    SX_REQUIRE(!SmartAdapterSelectionFromEnvironment("false"));
    SX_REQUIRE(SmartAdapterSelectionFromEnvironment("1"));
    SX_REQUIRE(SmartAdapterSelectionFromEnvironment("on"));
    SX_REQUIRE(SmartAdapterSelectionFromEnvironment("true"));
}

}  // namespace

int main() {
    CheckClassification();
    CheckSelection();
    CheckProfile();
    CheckGuardPressure();
    CheckGuardDecisions();
    CheckSwitch();
    return 0;
}
