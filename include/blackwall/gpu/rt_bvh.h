// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/d3d12_backend.h"

namespace blackwall {

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct RtTriangle {
    Vec3 v0;
    Vec3 v1;
    Vec3 v2;
    Vec3 color;
    float reflectivity = 0.0f;
};

struct RtAabb {
    Vec3 min{1e30f, 1e30f, 1e30f};
    Vec3 max{-1e30f, -1e30f, -1e30f};
};

struct RtRay {
    Vec3 origin;
    Vec3 direction;
    float t_min = 0.001f;
    float t_max = 1e30f;
};

struct RtHit {
    bool hit = false;
    float t = 1e30f;
    uint32_t triangle_index = 0;
    Vec3 normal{};
    Vec3 color{};
    float reflectivity = 0.0f;
};

struct RtDispatchParams {
    uint32_t width = 160;
    uint32_t height = 120;
    Vec3 camera_pos{0.0f, 1.0f, -3.5f};
    Vec3 camera_look_at{0.0f, 0.5f, 0.0f};
    Vec3 light_pos{1.5f, 3.0f, -1.5f};
    uint32_t max_bounces = 2;
};

struct RtStats {
    uint64_t primary_rays = 0;
    uint64_t shadow_rays = 0;
    uint64_t reflection_rays = 0;
    uint64_t aabb_tests = 0;
    uint64_t triangle_tests = 0;
    uint32_t bvh_nodes = 0;
};

// Emulates Scarlett's XboxBvhBuilder / DXR BLAS + TLAS acceleration structure & ray traversal.
class BvhAccelerationStructure {
public:
    Status Build(const std::vector<RtTriangle>& triangles);
    bool TraceRay(const RtRay& ray, RtHit& out_hit, RtStats* stats = nullptr) const;
    Status RenderScene(const RtDispatchParams& params,
                       FrameBufferRgba8& out_frame,
                       RtStats* out_stats = nullptr) const;

    uint32_t NodeCount() const noexcept { return static_cast<uint32_t>(nodes_.size()); }
    uint32_t TriangleCount() const noexcept { return static_cast<uint32_t>(triangles_.size()); }
    RtAabb RootBounds() const noexcept { return nodes_.empty() ? RtAabb{} : nodes_[0].bounds; }

private:
    struct BvhNode {
        RtAabb bounds;
        uint32_t left_first = 0;   // left child index if tri_count == 0, else first triangle index
        uint32_t right_child = 0;  // right child index if tri_count == 0
        uint32_t tri_count = 0;
    };

    uint32_t BuildRecursive(uint32_t first, uint32_t count);
    Vec3 TraceColor(const RtRay& ray, const Vec3& light_pos, uint32_t depth, RtStats* stats) const;

    std::vector<RtTriangle> triangles_;
    std::vector<uint32_t> tri_indices_;
    std::vector<BvhNode> nodes_;
};

// Creates a deterministic 3D Cornell-style test scene (reflective floor + colored walls + floating prism).
std::vector<RtTriangle> BuildDefaultRtTestScene();

// ---------------------------------------------------------------------------
// Issue #751 - the ray tracing unbuilt-structure policy
// ---------------------------------------------------------------------------
//
// A ray dispatch or a build that names an acceleration structure nothing has
// built yet hands the host driver an empty structure, which is the documented
// device-removal shape on the discrete AMD path. The policy below is the
// runner's answer: the work is dropped, counted, whatever the call had already
// written is cleared, and the call answers an empty, valid root (the bounds of
// an acceleration structure with no geometry) instead of handing the driver an
// empty structure.
//
// The build generation record is keyed by structure address. An address that
// has never been built answers generation 0; every recorded build raises its
// generation by one. The record also holds the frame each build landed on, so
// the policy can hold a fresh build for `hold_frames` frames before work that
// names it passes.
//
// The switch BLACKWALL_RT_UNBUILT_POLICY forces either side of the policy:
//   forward (unset, empty, 0, off, false, no, forward, or anything else):
//       today's forward path; nothing is dropped and every call reaches the
//       host exactly as it did before this policy existed.
//   drop (1, on, true, yes, drop, case-insensitive): the policy is armed.

inline constexpr const char* kRtUnbuiltPolicyEnv = "BLACKWALL_RT_UNBUILT_POLICY";
inline constexpr uint32_t kRtUnbuiltDefaultHoldFrames = 0;

enum class RtUnbuiltPolicyMode : uint8_t {
    kForward = 0,  // the default: unchanged behaviour
    kDrop = 1,     // the policy is armed
};

// The mode a raw switch value names. Unset, empty, 0, off, false, no, forward
// and any unrecognised value select kForward; 1, on, true, yes and drop select
// kDrop.
RtUnbuiltPolicyMode ResolveRtUnbuiltPolicyMode(const char* env_value) noexcept;
const char* RtUnbuiltPolicyModeName(RtUnbuiltPolicyMode mode) noexcept;

// The policy value type: the mode the switch resolved to, the two drop halves,
// whether a dropped call's written outputs are cleared, and how many frames a
// build generation is held before work naming it passes.
struct RtUnbuiltPolicy {
    RtUnbuiltPolicyMode mode = RtUnbuiltPolicyMode::kForward;
    bool drop_unbuilt_builds = false;
    bool drop_unbuilt_dispatches = false;
    bool clear_written_outputs = false;
    uint32_t hold_frames = kRtUnbuiltDefaultHoldFrames;
};

RtUnbuiltPolicy ResolveRtUnbuiltPolicy(const char* env_value) noexcept;
RtUnbuiltPolicy ResolveRtUnbuiltPolicyFromEnvironment() noexcept;

// What the policy answers for one structure address, computed by the pure
// EvaluateRtUnbuiltStructure and returned by the record's consultation.
struct RtUnbuiltDecision {
    bool drop = false;
    bool clear_outputs = false;
    bool unbuilt = false;  // no build generation recorded for the address
    bool held = false;     // built, but fewer than hold_frames since the build
    uint32_t generation = 0;
    uint32_t frames_since_build = 0;
    RtAabb empty_root{};   // the empty, valid root a dropped call answers
};

// The pure decision for one structure whose build generation is `generation`
// (0 when nothing built it) and which was built `frames_since_build` frames
// ago. `is_build` selects the build half of the policy from the dispatch half.
RtUnbuiltDecision EvaluateRtUnbuiltStructure(const RtUnbuiltPolicy& policy, bool is_build,
                                             uint32_t generation,
                                             uint32_t frames_since_build) noexcept;

// The policy's counters: every dropped call, every dropped call whose written
// outputs were cleared, every build generation recorded, and, for issue #929,
// every trace that bound a kept earlier version of a rebuilt structure and
// every trace refused an unsubmitted build on another command list.
struct RtUnbuiltCounters {
    uint64_t drops = 0;
    uint64_t clears = 0;
    uint64_t builds_seen = 0;
    uint64_t earlier_version_binds = 0;
    uint64_t unsubmitted_refusals = 0;
};

// The empty, valid root: the root bounds of an acceleration structure with no
// geometry, the empty axis-aligned box (min 1e30, max -1e30 on every axis)
// that no ray intersects. Its 24 bytes are the same ones a default-constructed
// RtAabb and BvhAccelerationStructure::RootBounds() of an unbuilt tree answer.
RtAabb EmptyRtRootBounds() noexcept;

// The one bounded line the first drop of the process logs.
std::string FormatRtUnbuiltDropLine(const char* entry_point, uint64_t structure_address,
                                    bool is_build, const RtUnbuiltPolicy& policy,
                                    const RtUnbuiltDecision& decision,
                                    const RtUnbuiltCounters& counters);

// The process-wide build generation record, keyed by structure address. It
// lives in one page shared by every module of the process (the runner and each
// shim DLL statically link blackwall_core, so a module-local table would hide
// the builder shim's builds from the ray entry points), and the Windows build
// maps that page by process id. Address 0 and ~0 are reserved: 0 means no
// structure address and is never recorded.
//
// Issue #929: each record also carries the command list token that built its
// current version, whether that version has been submitted, and one earlier
// version kept while an unsubmitted trace may still name it. A list token of 0
// is a device-level call (a build outside any command list): its version is
// visible at once to every list. A build on the same list binds at once. A
// build on another list that has not submitted is not visible to a trace on
// another list and takes the unbuilt treatment while the policy is armed; once
// its list is submitted the trace binds the submitted version. An in-place
// rebuild keeps the earlier version for a trace already bound to it.
uint32_t RecordRtBuildGeneration(uint64_t structure_address) noexcept;
uint32_t RecordRtBuildGeneration(uint64_t structure_address, uint64_t list_token) noexcept;
// Marks every recorded version built on `list_token` as submitted. Called at
// the queue execute site for each command list in the submission.
void MarkListSubmitted(uint64_t list_token) noexcept;
// The build generation of `structure_address` a call on `list_token` would
// bind: the current version when it was built on the same list, is
// device-level, or its build list has submitted; otherwise the kept earlier
// version when that version is visible; otherwise 0 (unbuilt).
uint32_t RtVisibleBuildGeneration(uint64_t structure_address, uint64_t list_token) noexcept;
bool ForgetRtBuildGeneration(uint64_t structure_address) noexcept;
uint32_t RtBuildGeneration(uint64_t structure_address) noexcept;
uint32_t RtBuildFramesSinceBuild(uint64_t structure_address) noexcept;
void AdvanceRtBuildFrame() noexcept;
uint64_t RtBuildFrame() noexcept;

// Consults the record for one structure address and accounts the outcome. A
// drop increments the drops counter, and the clears counter when the policy
// clears written outputs; the first drop of the process logs one line through
// the log sink (stderr by default). The list overload selects the version the
// calling command list token binds; the four-argument form is the device-level
// call with token 0.
RtUnbuiltDecision ConsultRtUnbuiltPolicy(uint64_t structure_address, bool is_build,
                                         const RtUnbuiltPolicy& policy,
                                         const char* entry_point);
RtUnbuiltDecision ConsultRtUnbuiltPolicy(uint64_t structure_address, bool is_build,
                                         const RtUnbuiltPolicy& policy,
                                         const char* entry_point, uint64_t list_token);

RtUnbuiltCounters RtUnbuiltPolicyCounters() noexcept;
// Zeroes every counter, every generation and the one-time log flag. For tests.
void ResetRtUnbuiltPolicyState() noexcept;
// Replaces the log destination. With none set the first drop writes its line
// to stderr.
void SetRtUnbuiltLogSink(std::function<void(const std::string& line)> sink);

}  // namespace blackwall
