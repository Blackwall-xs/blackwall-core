// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/adapter_selection.h"

#include <cstring>
#include <cstdlib>

namespace blackwall::gpu {

namespace {

// The rank of a kind: lower is picked first. An unclassifiable adapter ranks
// below an integrated one because a card the descriptors say nothing about is
// more likely to be a small board than a discrete one, but still above the
// software adapter, which is the last resort by definition.
uint32_t KindRank(AdapterKind kind) {
    switch (kind) {
        case AdapterKind::kDiscrete: return 0;
        case AdapterKind::kIntegrated: return 1;
        case AdapterKind::kUnknown: return 2;
        case AdapterKind::kSoftware: return 3;
    }
    return 4;
}

}  // namespace

const char* AdapterKindName(AdapterKind kind) noexcept {
    switch (kind) {
        case AdapterKind::kDiscrete: return "discrete";
        case AdapterKind::kIntegrated: return "integrated";
        case AdapterKind::kSoftware: return "software";
        case AdapterKind::kUnknown: break;
    }
    return "unknown";
}

AdapterKind ClassifyAdapterKind(const AdapterCandidate& candidate) noexcept {
    if (candidate.software) {
        return AdapterKind::kSoftware;
    }
    if (candidate.dedicated_video_memory >= kDiscreteMinDedicatedBytes) {
        return AdapterKind::kDiscrete;
    }
    if (candidate.dedicated_video_memory > 0) {
        return AdapterKind::kIntegrated;
    }
    return AdapterKind::kUnknown;
}

size_t SelectDiscreteAdapter(const std::vector<AdapterCandidate>& candidates) noexcept {
    size_t best = static_cast<size_t>(-1);
    uint32_t best_kind_rank = 0;
    uint64_t best_vram = 0;
    size_t best_order = 0;
    for (size_t index = 0; index < candidates.size(); ++index) {
        const AdapterCandidate& candidate = candidates[index];
        if (!candidate.device_creatable) {
            continue;
        }
        const uint32_t kind_rank = KindRank(ClassifyAdapterKind(candidate));
        // The rank decides; then the larger dedicated memory wins; then the
        // lower enumeration order, which is what two equal cards fall back to.
        if (best == static_cast<size_t>(-1) || kind_rank < best_kind_rank ||
            (kind_rank == best_kind_rank &&
             (candidate.dedicated_video_memory > best_vram ||
              (candidate.dedicated_video_memory == best_vram &&
               candidate.enumeration_order < best_order)))) {
            best = index;
            best_kind_rank = kind_rank;
            best_vram = candidate.dedicated_video_memory;
            best_order = candidate.enumeration_order;
        }
    }
    return best;
}

ConsoleProfilePlan SelectConsoleProfile(uint64_t dedicated_video_memory) noexcept {
    ConsoleProfilePlan plan;
    if (dedicated_video_memory >= kSeriesXVramBytes) {
        plan.profile = ConsoleProfile::kSeriesX;
        plan.profile_name = "Series X";
        plan.console_memory_bytes = kSeriesXVramBytes;
        plan.low_vram = false;
        return plan;
    }
    plan.profile = ConsoleProfile::kSeriesS;
    plan.profile_name = "Series S";
    plan.console_memory_bytes = kSeriesSVramBytes;
    plan.low_vram = LowVramGuardsApply(dedicated_video_memory);
    return plan;
}

bool LowVramGuardsApply(uint64_t dedicated_video_memory) noexcept {
    return dedicated_video_memory <= kLowVramSoftLimitBytes;
}

const char* OomPressureName(OomPressure pressure) noexcept {
    switch (pressure) {
        case OomPressure::kNone: return "none";
        case OomPressure::kThrottle: return "throttle";
        case OomPressure::kCritical: return "critical";
    }
    return "unknown";
}

const char* OomDecisionName(OomDecision decision) noexcept {
    switch (decision) {
        case OomDecision::kGranted: return "granted";
        case OomDecision::kThrottled: return "throttled";
        case OomDecision::kEvict: return "evict";
        case OomDecision::kRefused: return "refused";
    }
    return "unknown";
}

OomGuardPlan PlanLowVramAllocation(const OomGuardOptions& options,
                                   const OomGuardRequest& request) noexcept {
    OomGuardPlan plan;
    plan.pressure = OomPressure::kNone;
    if (request.available_bytes > options.soft_limit_bytes) {
        plan.decision = OomDecision::kGranted;
        return plan;
    }
    if (request.available_bytes > options.hard_limit_bytes) {
        plan.pressure = OomPressure::kThrottle;
        plan.throttle_max_request_bytes = options.throttle_max_request_bytes;
        // Opportunistic memory yields in the band: a cache or placeable
        // request that does not fit the cap waits instead of spending the
        // headroom the next frame's required resources need. The memory the
        // title is drawing with goes through, but the caller is told to evict
        // first so the request lands on memory that was actually free.
        if (request.cls == VramBudgetClass::kCache ||
            request.cls == VramBudgetClass::kPlaceable) {
            plan.decision = request.request_bytes <= options.throttle_max_request_bytes
                                ? OomDecision::kGranted
                                : OomDecision::kRefused;
        } else {
            plan.decision = OomDecision::kGranted;
            plan.evict_first = true;
        }
        return plan;
    }
    plan.pressure = OomPressure::kCritical;
    // At or under the hard limit the fail-soft path is the path: the
    // opportunistic classes are refused outright rather than paged in, and
    // the classes the frame cannot draw without are granted, with the
    // eviction pass first - the budget tracker refuses what still does not
    // fit, which is the one place a required request is told no.
    if (request.cls == VramBudgetClass::kCache ||
        request.cls == VramBudgetClass::kPlaceable) {
        plan.decision = OomDecision::kRefused;
    } else {
        plan.decision = OomDecision::kGranted;
        plan.evict_first = true;
    }
    return plan;
}

bool SmartAdapterSelectionFromEnvironment(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return false;
    }
    // `0`, `off` and `false` are the same answer as leaving it unset: the
    // stage is opt-in, and a run that wants the old first-adapter behaviour
    // says so.
    if ((value[0] == '0' && value[1] == '\0') || std::strcmp(value, "off") == 0 ||
        std::strcmp(value, "false") == 0) {
        return false;
    }
    return true;
}

bool SmartAdapterSelectionEnabled() {
    static const bool enabled =
        SmartAdapterSelectionFromEnvironment(std::getenv("BLACKWALL_SMART_ADAPTER"));
    return enabled;
}

}  // namespace blackwall::gpu
