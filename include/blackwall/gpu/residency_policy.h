// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #578 - the card-memory residency priority policy and the device-free
// half of SetResidencyPriority forwarding.
//
// A title past the card budget leaves the host free to demote whichever
// resources it likes, so a render target or a frame constant can be paged out
// while a streaming texture stays resident. This module assigns every tracked
// resource a class and a D3D12 residency priority, records the priority the
// title requested and the one that was applied, and decides at frame
// boundaries which resources may be demoted when the adapter's local video
// memory use sits above its budget.
//
// The class mapping is fixed and generic (no title data, no guest offset):
//
//   class          priority   notes
//   FrameConstant  MAXIMUM    an upload-heap buffer of at most 1 MiB
//   RenderTarget   HIGH       ALLOW_RENDER_TARGET
//   DepthStencil   HIGH       ALLOW_DEPTH_STENCIL
//   Streaming      LOW        a tiled resource, an explicitly marked streaming
//                             resource, or a texture with more than one mip
//   Other          NORMAL     everything else
//
// A render target, depth stencil or frame constant is a protected frame class:
// the policy never demotes one under budget pressure and raises it back to its
// class priority at a frame boundary if it sits below that. Under budget
// pressure a streaming resource is demoted first (one D3D12 priority step at a
// time, stopping at MINIMUM), then an other-class resource, until the overuse
// is covered; when the next frame boundary is under budget every resource the
// policy demoted is restored to its class priority.
//
// The module is a decision layer over plain values: no device, no host API and
// no WARP. The shim owns the host calls, behind the class B switch
// BLACKWALL_RESIDENCY_PRIORITY_POLICY (exact "1", off by default, read fresh):
// it forwards SetResidencyPriority to the host resource or heap, applies the
// class priority at creation and consults this policy at each frame boundary.
// With the switch off no resource is classified, no host priority call is made
// and SetResidencyPriority keeps its old S_OK no-op answer.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::gpu {

inline constexpr const char* kResidencyPriorityPolicyEnvVar =
    "BLACKWALL_RESIDENCY_PRIORITY_POLICY";

// The largest upload-heap buffer the policy treats as a frame constant.
inline constexpr uint64_t kFrameConstantMaxBytes = 1ull << 20;

// The five D3D12_RESIDENCY_PRIORITY values, kept as raw words so this header
// needs no D3D12 include and the device-free test can pin the exact values.
enum class ResidencyPriority : uint32_t {
    kMinimum = 0x28000000u,
    kLow = 0x50000000u,
    kNormal = 0x78000000u,
    kHigh = 0xa0010000u,
    kMaximum = 0xc8000000u,
};

inline constexpr size_t kResidencyPriorityCount = 5;

enum class ResidencyResourceClass : uint8_t {
    kRenderTarget = 0,
    kDepthStencil = 1,
    kFrameConstant = 2,
    kStreaming = 3,
    kOther = 4,
};

inline constexpr size_t kResidencyResourceClassCount = 5;

// The description facts the classifier reads. Every field is optional and a
// default-constructed input classifies as Other.
struct ResidencyResourceInputs {
    bool allow_render_target = false;
    bool allow_depth_stencil = false;
    bool is_buffer = false;
    bool upload_heap = false;
    bool tiled = false;
    bool streaming = false;
    uint32_t mip_levels = 1;
    uint64_t bytes = 0;
};

// Exact "1" arms the policy; absent, empty or any other value leaves it off.
bool ResidencyPriorityPolicySwitchIsOn(const char* value);

// Reads kResidencyPriorityPolicyEnvVar fresh through std::getenv.
bool ResidencyPriorityPolicyEnabled();

// The raw-word mapping and its names. ResidencyPriorityFromRaw refuses any
// word that is not one of the five enum values above.
bool ResidencyPriorityFromRaw(uint32_t raw, ResidencyPriority* out);
uint32_t ResidencyPriorityRaw(ResidencyPriority priority);
const char* ResidencyPriorityName(ResidencyPriority priority);
size_t ResidencyPriorityIndex(ResidencyPriority priority);
ResidencyPriority NextLowerPriority(ResidencyPriority priority);

// The class mapping and the classifier.
ResidencyPriority PriorityForClass(ResidencyResourceClass resource_class);
ResidencyResourceClass ClassifyResidencyResource(const ResidencyResourceInputs& inputs);
const char* ResidencyResourceClassName(ResidencyResourceClass resource_class);
size_t ResidencyResourceClassIndex(ResidencyResourceClass resource_class);
bool ResidencyPriorityIsFrameProtected(ResidencyResourceClass resource_class);

// One tracked resource's recorded state.
struct ResidencyResourceRecord {
    uint64_t resource_id = 0;
    ResidencyResourceClass resource_class = ResidencyResourceClass::kOther;
    uint64_t bytes = 0;
    ResidencyPriority class_priority = ResidencyPriority::kNormal;
    ResidencyPriority requested_priority = ResidencyPriority::kNormal;
    ResidencyPriority applied_priority = ResidencyPriority::kNormal;
    uint32_t requested_raw = 0;
    uint32_t applied_raw = 0;
    bool has_requested = false;
    bool policy_demoted = false;
    uint64_t apply_count = 0;
};

struct ResidencyPriorityStats {
    // Valid title requests recorded and refused requests (a malformed call or
    // an unsupported priority word).
    uint64_t requests = 0;
    uint64_t invalid_requests = 0;
    uint64_t unknown_resources = 0;
    // Priority applications recorded, by priority and by resource class.
    uint64_t applied = 0;
    uint64_t applied_by_priority[kResidencyPriorityCount] = {};
    uint64_t applied_by_class[kResidencyResourceClassCount] = {};
    // Budget-pressure demotions and the bytes they cover, and restorations of
    // a policy-demoted resource once the boundary is under budget again.
    uint64_t demotions = 0;
    uint64_t demoted_bytes = 0;
    uint64_t restorations = 0;
    uint64_t frame_boundaries = 0;
    uint64_t pressure_frames = 0;
    // Host SetResidencyPriority calls the shim reported as failed.
    uint64_t host_failures = 0;
};

// One priority change the policy decided at a frame boundary, for the caller to
// apply to the host object.
struct ResidencyPriorityChange {
    uint64_t resource_id = 0;
    ResidencyResourceClass resource_class = ResidencyResourceClass::kOther;
    ResidencyPriority from_priority = ResidencyPriority::kNormal;
    ResidencyPriority to_priority = ResidencyPriority::kNormal;
    uint32_t from_raw = 0;
    uint32_t to_raw = 0;
    bool demotion = false;
};

enum class ResidencyBudgetDecision : uint8_t {
    kUnderBudget = 0,
    kOverBudget = 1,
};

struct ResidencyPolicyDecision {
    ResidencyBudgetDecision decision = ResidencyBudgetDecision::kUnderBudget;
    uint64_t budget_bytes = 0;
    uint64_t used_bytes = 0;
    uint64_t overshoot_bytes = 0;
    // The overuse left after every demotable resource reached MINIMUM.
    uint64_t unmet_bytes = 0;
    uint64_t demoted_bytes = 0;
    uint64_t protected_bytes = 0;
    uint64_t streaming_bytes = 0;
    uint64_t demotions = 0;
    // Every priority change to apply, in resource id order, demotions and
    // restorations of a policy-demoted resource, plus a protected frame class
    // raised back to its class priority.
    std::vector<ResidencyPriorityChange> changes;
};

class ResidencyPriorityPolicy {
public:
    ResidencyPriorityPolicy() = default;

    // Registers a resource and applies its class priority. A zero id or an id
    // already tracked is refused with InvalidArgument, counted as an invalid
    // request and changes nothing.
    Status RegisterResource(uint64_t resource_id, ResidencyResourceClass resource_class,
                            uint64_t bytes);

    // Forgets a resource. NotFound for an unknown id.
    Status UnregisterResource(uint64_t resource_id);

    bool HasResource(uint64_t resource_id) const;
    size_t ResourceCount() const noexcept { return resources_.size(); }

    // Records a title priority request. InvalidArgument (with
    // invalid_requests moved) for an unsupported priority word, NotFound (with
    // unknown_resources moved) for an untracked id.
    Status RequestPriority(uint64_t resource_id, uint32_t requested_raw);

    // Records the host's answer to a request: a successful forward sets the
    // applied priority, a failed one counts host_failures and leaves the
    // applied priority as it was.
    void CompleteRequest(uint64_t resource_id, bool host_applied, ResidencyPriority applied);

    // Counts a request the shim refused before reaching the policy (a null
    // array, a zero count or an unknown object proxy).
    void NoteInvalidRequest();

    // Counts a failed host SetResidencyPriority call that was not a title
    // request (a creation or frame-boundary application).
    void NoteHostFailure();

    // Applies the policy at a frame boundary. A zero budget means the host
    // answered no budget: the decision is under budget and only restorations
    // apply. A used value above a positive budget is over budget and demotes
    // streaming resources first, then other-class resources, never a protected
    // frame class.
    ResidencyPolicyDecision OnFrameBoundary(uint64_t budget_bytes, uint64_t used_bytes);

    // Read-only lookup of one resource record.
    bool GetResource(uint64_t resource_id, ResidencyResourceRecord* out) const;

    ResidencyPriorityStats GetStats() const noexcept { return stats_; }

    // Clears the counters but keeps every tracked resource and its state.
    void ResetStats();

    // Clears the counters and every tracked resource.
    void Clear();

private:
    void ApplyLocked(ResidencyResourceRecord& record, ResidencyPriority priority);
    void RaiseProtectedAtBoundary(ResidencyPolicyDecision* decision);

    std::map<uint64_t, ResidencyResourceRecord> resources_;
    ResidencyPriorityStats stats_{};
};

}  // namespace blackwall::gpu
