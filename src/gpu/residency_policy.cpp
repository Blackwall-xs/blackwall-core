// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #578 - the card-memory residency priority policy. Device-free and
// portable: no graphics adapter, no WARP and no host API behind it.

#include "blackwall/gpu/residency_policy.h"

#include <cstdlib>
#include <string>

namespace blackwall::gpu {
namespace {

constexpr ResidencyPriority kOrderedPriorities[kResidencyPriorityCount] = {
    ResidencyPriority::kMinimum,
    ResidencyPriority::kLow,
    ResidencyPriority::kNormal,
    ResidencyPriority::kHigh,
    ResidencyPriority::kMaximum,
};

constexpr ResidencyResourceClass kOrderedClasses[kResidencyResourceClassCount] = {
    ResidencyResourceClass::kRenderTarget,
    ResidencyResourceClass::kDepthStencil,
    ResidencyResourceClass::kFrameConstant,
    ResidencyResourceClass::kStreaming,
    ResidencyResourceClass::kOther,
};

constexpr const char* kPriorityNames[kResidencyPriorityCount] = {
    "MINIMUM",
    "LOW",
    "NORMAL",
    "HIGH",
    "MAXIMUM",
};

constexpr const char* kClassNames[kResidencyResourceClassCount] = {
    "render-target",
    "depth-stencil",
    "frame-constant",
    "streaming",
    "other",
};

}  // namespace

bool ResidencyPriorityPolicySwitchIsOn(const char* value) {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool ResidencyPriorityPolicyEnabled() {
    // Read on every call rather than cached: a test that flips the variable in
    // its own process must see the flip, and one environment read per
    // classification or frame boundary is not the path's cost.
#if defined(_MSC_VER)
    // `_dupenv_s` is the spelling this translation unit's /W4 answers; the
    // buffer it hands back is the caller's to free.
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kResidencyPriorityPolicyEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = ResidencyPriorityPolicySwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return ResidencyPriorityPolicySwitchIsOn(std::getenv(kResidencyPriorityPolicyEnvVar));
#endif
}

bool ResidencyPriorityFromRaw(uint32_t raw, ResidencyPriority* out) {
    for (ResidencyPriority priority : kOrderedPriorities) {
        if (ResidencyPriorityRaw(priority) == raw) {
            if (out) *out = priority;
            return true;
        }
    }
    return false;
}

uint32_t ResidencyPriorityRaw(ResidencyPriority priority) {
    return static_cast<uint32_t>(priority);
}

const char* ResidencyPriorityName(ResidencyPriority priority) {
    const size_t index = ResidencyPriorityIndex(priority);
    return index < kResidencyPriorityCount ? kPriorityNames[index] : "UNKNOWN";
}

size_t ResidencyPriorityIndex(ResidencyPriority priority) {
    for (size_t i = 0; i < kResidencyPriorityCount; ++i) {
        if (kOrderedPriorities[i] == priority) return i;
    }
    return kResidencyPriorityCount;
}

ResidencyPriority NextLowerPriority(ResidencyPriority priority) {
    const size_t index = ResidencyPriorityIndex(priority);
    if (index == kResidencyPriorityCount || index == 0) return ResidencyPriority::kMinimum;
    return kOrderedPriorities[index - 1];
}

ResidencyPriority PriorityForClass(ResidencyResourceClass resource_class) {
    switch (resource_class) {
        case ResidencyResourceClass::kRenderTarget: return ResidencyPriority::kHigh;
        case ResidencyResourceClass::kDepthStencil: return ResidencyPriority::kHigh;
        case ResidencyResourceClass::kFrameConstant: return ResidencyPriority::kMaximum;
        case ResidencyResourceClass::kStreaming: return ResidencyPriority::kLow;
        case ResidencyResourceClass::kOther: return ResidencyPriority::kNormal;
    }
    return ResidencyPriority::kNormal;
}

ResidencyResourceClass ClassifyResidencyResource(const ResidencyResourceInputs& inputs) {
    if (inputs.allow_depth_stencil) return ResidencyResourceClass::kDepthStencil;
    if (inputs.allow_render_target) return ResidencyResourceClass::kRenderTarget;
    if (inputs.is_buffer && inputs.upload_heap && inputs.bytes > 0 &&
        inputs.bytes <= kFrameConstantMaxBytes) {
        return ResidencyResourceClass::kFrameConstant;
    }
    if (inputs.tiled || inputs.streaming ||
        (!inputs.is_buffer && inputs.mip_levels != 1)) {
        return ResidencyResourceClass::kStreaming;
    }
    return ResidencyResourceClass::kOther;
}

const char* ResidencyResourceClassName(ResidencyResourceClass resource_class) {
    const size_t index = ResidencyResourceClassIndex(resource_class);
    return index < kResidencyResourceClassCount ? kClassNames[index] : "other";
}

size_t ResidencyResourceClassIndex(ResidencyResourceClass resource_class) {
    for (size_t i = 0; i < kResidencyResourceClassCount; ++i) {
        if (kOrderedClasses[i] == resource_class) return i;
    }
    return kResidencyResourceClassCount;
}

bool ResidencyPriorityIsFrameProtected(ResidencyResourceClass resource_class) {
    return resource_class == ResidencyResourceClass::kRenderTarget ||
           resource_class == ResidencyResourceClass::kDepthStencil ||
           resource_class == ResidencyResourceClass::kFrameConstant;
}

Status ResidencyPriorityPolicy::RegisterResource(uint64_t resource_id,
                                                ResidencyResourceClass resource_class,
                                                uint64_t bytes) {
    if (resource_id == 0) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "RegisterResource: resource id is zero");
    }
    if (resources_.find(resource_id) != resources_.end()) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "RegisterResource: resource id is already tracked");
    }
    ResidencyResourceRecord record;
    record.resource_id = resource_id;
    record.resource_class = resource_class;
    record.bytes = bytes;
    record.class_priority = PriorityForClass(resource_class);
    record.requested_priority = record.class_priority;
    record.applied_priority = record.class_priority;
    record.requested_raw = ResidencyPriorityRaw(record.class_priority);
    record.applied_raw = record.requested_raw;
    record.has_requested = false;
    auto inserted = resources_.emplace(resource_id, record);
    ApplyLocked(inserted.first->second, record.class_priority);
    return Status::Ok();
}

Status ResidencyPriorityPolicy::UnregisterResource(uint64_t resource_id) {
    auto it = resources_.find(resource_id);
    if (it == resources_.end()) {
        stats_.unknown_resources += 1;
        return Status::Error(StatusCode::NotFound, "UnregisterResource: unknown resource");
    }
    resources_.erase(it);
    return Status::Ok();
}

bool ResidencyPriorityPolicy::HasResource(uint64_t resource_id) const {
    return resources_.find(resource_id) != resources_.end();
}

Status ResidencyPriorityPolicy::RequestPriority(uint64_t resource_id,
                                                uint32_t requested_raw) {
    ResidencyPriority mapped = ResidencyPriority::kNormal;
    if (!ResidencyPriorityFromRaw(requested_raw, &mapped)) {
        stats_.invalid_requests += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "RequestPriority: unsupported priority word");
    }
    auto it = resources_.find(resource_id);
    if (it == resources_.end()) {
        stats_.unknown_resources += 1;
        return Status::Error(StatusCode::NotFound, "RequestPriority: unknown resource");
    }
    it->second.requested_raw = requested_raw;
    it->second.requested_priority = mapped;
    it->second.has_requested = true;
    stats_.requests += 1;
    return Status::Ok();
}

void ResidencyPriorityPolicy::CompleteRequest(uint64_t resource_id, bool host_applied,
                                              ResidencyPriority applied) {
    auto it = resources_.find(resource_id);
    if (it == resources_.end()) {
        stats_.unknown_resources += 1;
        return;
    }
    if (!host_applied) {
        stats_.host_failures += 1;
        return;
    }
    ApplyLocked(it->second, applied);
}

void ResidencyPriorityPolicy::NoteInvalidRequest() {
    stats_.invalid_requests += 1;
}

void ResidencyPriorityPolicy::NoteHostFailure() {
    stats_.host_failures += 1;
}

void ResidencyPriorityPolicy::ApplyLocked(ResidencyResourceRecord& record,
                                          ResidencyPriority priority) {
    if (record.applied_priority == priority && record.apply_count != 0) return;
    record.applied_priority = priority;
    record.applied_raw = ResidencyPriorityRaw(priority);
    record.apply_count += 1;
    stats_.applied += 1;
    const size_t priority_index = ResidencyPriorityIndex(priority);
    if (priority_index < kResidencyPriorityCount) {
        stats_.applied_by_priority[priority_index] += 1;
    }
    const size_t class_index = ResidencyResourceClassIndex(record.resource_class);
    if (class_index < kResidencyResourceClassCount) {
        stats_.applied_by_class[class_index] += 1;
    }
}

void ResidencyPriorityPolicy::RaiseProtectedAtBoundary(ResidencyPolicyDecision* decision) {
    for (auto& [id, record] : resources_) {
        if (!ResidencyPriorityIsFrameProtected(record.resource_class)) continue;
        if (ResidencyPriorityIndex(record.applied_priority) >=
            ResidencyPriorityIndex(record.class_priority)) {
            continue;
        }
        ResidencyPriorityChange change;
        change.resource_id = id;
        change.resource_class = record.resource_class;
        change.from_priority = record.applied_priority;
        change.to_priority = record.class_priority;
        change.from_raw = ResidencyPriorityRaw(change.from_priority);
        change.to_raw = ResidencyPriorityRaw(change.to_priority);
        change.demotion = false;
        ApplyLocked(record, record.class_priority);
        decision->changes.push_back(change);
    }
}

ResidencyPolicyDecision ResidencyPriorityPolicy::OnFrameBoundary(uint64_t budget_bytes,
                                                                uint64_t used_bytes) {
    stats_.frame_boundaries += 1;
    ResidencyPolicyDecision decision;
    decision.budget_bytes = budget_bytes;
    decision.used_bytes = used_bytes;

    for (const auto& [id, record] : resources_) {
        (void)id;
        if (ResidencyPriorityIsFrameProtected(record.resource_class)) {
            decision.protected_bytes += record.bytes;
        }
        if (record.resource_class == ResidencyResourceClass::kStreaming) {
            decision.streaming_bytes += record.bytes;
        }
    }

    const bool over_budget = budget_bytes > 0 && used_bytes > budget_bytes;
    decision.decision = over_budget ? ResidencyBudgetDecision::kOverBudget
                                    : ResidencyBudgetDecision::kUnderBudget;

    // A protected frame class never sits below its class priority at a frame
    // boundary, whether the budget is tight or not.
    RaiseProtectedAtBoundary(&decision);

    if (!over_budget) {
        // Restore every resource the policy demoted under an earlier pressure
        // decision, in resource id order.
        for (auto& [id, record] : resources_) {
            if (!record.policy_demoted) continue;
            if (record.applied_priority == record.class_priority) {
                record.policy_demoted = false;
                continue;
            }
            ResidencyPriorityChange change;
            change.resource_id = id;
            change.resource_class = record.resource_class;
            change.from_priority = record.applied_priority;
            change.to_priority = record.class_priority;
            change.from_raw = ResidencyPriorityRaw(change.from_priority);
            change.to_raw = ResidencyPriorityRaw(change.to_priority);
            change.demotion = false;
            ApplyLocked(record, record.class_priority);
            record.policy_demoted = false;
            stats_.restorations += 1;
            decision.changes.push_back(change);
        }
        return decision;
    }

    stats_.pressure_frames += 1;
    decision.overshoot_bytes = used_bytes - budget_bytes;
    uint64_t remaining = decision.overshoot_bytes;

    // Two passes: streaming resources first, then every other demotable class.
    // A protected frame class is never a candidate.
    const ResidencyResourceClass passes[2] = {ResidencyResourceClass::kStreaming,
                                              ResidencyResourceClass::kOther};
    for (ResidencyResourceClass pass_class : passes) {
        if (remaining == 0) break;
        for (auto& [id, record] : resources_) {
            if (remaining == 0) break;
            if (record.resource_class != pass_class) continue;
            if (ResidencyPriorityIsFrameProtected(record.resource_class)) continue;
            if (record.applied_priority == ResidencyPriority::kMinimum) continue;
            ResidencyPriority lowered = NextLowerPriority(record.applied_priority);
            if (lowered == record.applied_priority) continue;
            ResidencyPriorityChange change;
            change.resource_id = id;
            change.resource_class = record.resource_class;
            change.from_priority = record.applied_priority;
            change.to_priority = lowered;
            change.from_raw = ResidencyPriorityRaw(change.from_priority);
            change.to_raw = ResidencyPriorityRaw(change.to_priority);
            change.demotion = true;
            ApplyLocked(record, lowered);
            record.policy_demoted = true;
            decision.changes.push_back(change);
            decision.demotions += 1;
            decision.demoted_bytes += record.bytes;
            stats_.demotions += 1;
            stats_.demoted_bytes += record.bytes;
            remaining = record.bytes >= remaining ? 0 : remaining - record.bytes;
        }
    }
    decision.unmet_bytes = remaining;
    return decision;
}

bool ResidencyPriorityPolicy::GetResource(uint64_t resource_id,
                                          ResidencyResourceRecord* out) const {
    if (!out) return false;
    auto it = resources_.find(resource_id);
    if (it == resources_.end()) return false;
    *out = it->second;
    return true;
}

void ResidencyPriorityPolicy::ResetStats() {
    stats_ = ResidencyPriorityStats{};
}

void ResidencyPriorityPolicy::Clear() {
    resources_.clear();
    stats_ = ResidencyPriorityStats{};
}

}  // namespace blackwall::gpu
