// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rt_bvh.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <numeric>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall {

namespace {

inline Vec3 Add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 Sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 Mul(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3 MulVec(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 Cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline Vec3 Normalize(Vec3 v) {
    const float len = std::sqrt(Dot(v, v));
    return len > 1e-8f ? Mul(v, 1.0f / len) : Vec3{0.0f, 1.0f, 0.0f};
}
inline Vec3 Reflect(Vec3 dir, Vec3 n) {
    return Sub(dir, Mul(n, 2.0f * Dot(dir, n)));
}

inline void ExpandAabb(RtAabb& box, Vec3 p) {
    box.min.x = std::min(box.min.x, p.x);
    box.min.y = std::min(box.min.y, p.y);
    box.min.z = std::min(box.min.z, p.z);
    box.max.x = std::max(box.max.x, p.x);
    box.max.y = std::max(box.max.y, p.y);
    box.max.z = std::max(box.max.z, p.z);
}

inline Vec3 TriCentroid(const RtTriangle& t) {
    return Mul(Add(Add(t.v0, t.v1), t.v2), 1.0f / 3.0f);
}

inline float AxisVal(Vec3 v, int axis) {
    return axis == 0 ? v.x : (axis == 1 ? v.y : v.z);
}

bool IntersectAabb(const RtAabb& box, const RtRay& ray, float t_best) {
    float tmin = ray.t_min;
    float tmax = t_best;
    for (int a = 0; a < 3; ++a) {
        const float orig = AxisVal(ray.origin, a);
        const float dir = AxisVal(ray.direction, a);
        const float bmin = AxisVal(box.min, a);
        const float bmax = AxisVal(box.max, a);
        if (std::fabs(dir) < 1e-8f) {
            if (orig < bmin || orig > bmax) return false;
            continue;
        }
        const float inv = 1.0f / dir;
        float t0 = (bmin - orig) * inv;
        float t1 = (bmax - orig) * inv;
        if (t0 > t1) std::swap(t0, t1);
        tmin = std::max(tmin, t0);
        tmax = std::min(tmax, t1);
        if (tmax < tmin) return false;
    }
    return true;
}

bool IntersectTriangle(const RtTriangle& tri, const RtRay& ray, float t_best, float& out_t, Vec3& out_normal) {
    const Vec3 e1 = Sub(tri.v1, tri.v0);
    const Vec3 e2 = Sub(tri.v2, tri.v0);
    const Vec3 pvec = Cross(ray.direction, e2);
    const float det = Dot(e1, pvec);
    if (std::fabs(det) < 1e-7f) {
        return false;
    }
    const float inv_det = 1.0f / det;
    const Vec3 tvec = Sub(ray.origin, tri.v0);
    const float u = Dot(tvec, pvec) * inv_det;
    if (u < 0.0f || u > 1.0f) {
        return false;
    }
    const Vec3 qvec = Cross(tvec, e1);
    const float v = Dot(ray.direction, qvec) * inv_det;
    if (v < 0.0f || u + v > 1.0f) {
        return false;
    }
    const float t = Dot(e2, qvec) * inv_det;
    if (t < ray.t_min || t >= t_best) {
        return false;
    }
    out_t = t;
    Vec3 n = Normalize(Cross(e1, e2));
    if (Dot(n, ray.direction) > 0.0f) {
        n = Mul(n, -1.0f);
    }
    out_normal = n;
    return true;
}

uint8_t ToByte(float v) {
    const float clamped = std::max(0.0f, std::min(1.0f, v));
    return static_cast<uint8_t>(std::round(clamped * 255.0f));
}

}  // namespace

Status BvhAccelerationStructure::Build(const std::vector<RtTriangle>& triangles) {
    if (triangles.empty()) {
        return Status::Error(StatusCode::RaytracingError, "Cannot build BVH from 0 triangles");
    }
    // i405: thread-local BVH scratch. The build fills the buffers this thread
    // left behind from its previous build and swaps them into the structure,
    // so the structure keeps the built data and the thread keeps the buffers
    // the structure held before for its next rebuild. A scene that rebuilds
    // under dynamic updates reuses one capacity per thread instead of
    // allocating three fresh vectors per build.
    static thread_local std::vector<RtTriangle> scratch_triangles;
    static thread_local std::vector<uint32_t> scratch_indices;
    static thread_local std::vector<BvhNode> scratch_nodes;
    scratch_triangles.assign(triangles.begin(), triangles.end());
    scratch_indices.resize(scratch_triangles.size());
    std::iota(scratch_indices.begin(), scratch_indices.end(), 0u);
    scratch_nodes.clear();
    scratch_nodes.reserve(scratch_triangles.size() * 2);
    triangles_.swap(scratch_triangles);
    tri_indices_.swap(scratch_indices);
    nodes_.swap(scratch_nodes);
    BuildRecursive(0, static_cast<uint32_t>(triangles_.size()));
    return Status::Ok();
}

uint32_t BvhAccelerationStructure::BuildRecursive(uint32_t first, uint32_t count) {
    const uint32_t node_idx = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(BvhNode{});

    RtAabb bounds;
    for (uint32_t i = 0; i < count; ++i) {
        const RtTriangle& t = triangles_[tri_indices_[first + i]];
        ExpandAabb(bounds, t.v0);
        ExpandAabb(bounds, t.v1);
        ExpandAabb(bounds, t.v2);
    }
    nodes_[node_idx].bounds = bounds;

    if (count <= 2) {
        nodes_[node_idx].left_first = first;
        nodes_[node_idx].tri_count = count;
        return node_idx;
    }

    const Vec3 extent = Sub(bounds.max, bounds.min);
    int axis = 0;
    if (extent.y > extent.x) axis = 1;
    if (extent.z > AxisVal(extent, axis)) axis = 2;

    const uint32_t mid = first + count / 2;
    std::nth_element(tri_indices_.begin() + first,
                     tri_indices_.begin() + mid,
                     tri_indices_.begin() + first + count,
                     [&](uint32_t a, uint32_t b) {
                         return AxisVal(TriCentroid(triangles_[a]), axis) <
                                AxisVal(TriCentroid(triangles_[b]), axis);
                     });

    const uint32_t left_child = BuildRecursive(first, mid - first);
    const uint32_t right_child = BuildRecursive(mid, first + count - mid);
    nodes_[node_idx].left_first = left_child;
    nodes_[node_idx].right_child = right_child;
    nodes_[node_idx].tri_count = 0;
    return node_idx;
}

bool BvhAccelerationStructure::TraceRay(const RtRay& ray, RtHit& out_hit, RtStats* stats) const {
    out_hit = RtHit{};
    out_hit.t = ray.t_max;
    if (nodes_.empty()) {
        return false;
    }

    uint32_t stack[64];
    int sp = 0;
    stack[sp++] = 0;

    while (sp > 0) {
        const uint32_t idx = stack[--sp];
        const BvhNode& node = nodes_[idx];
        if (stats) ++stats->aabb_tests;
        if (!IntersectAabb(node.bounds, ray, out_hit.t)) {
            continue;
        }
        if (node.tri_count > 0) {
            for (uint32_t i = 0; i < node.tri_count; ++i) {
                const uint32_t tri_idx = tri_indices_[node.left_first + i];
                const RtTriangle& tri = triangles_[tri_idx];
                if (stats) ++stats->triangle_tests;
                float t = 0.0f;
                Vec3 n{};
                if (IntersectTriangle(tri, ray, out_hit.t, t, n)) {
                    out_hit.hit = true;
                    out_hit.t = t;
                    out_hit.triangle_index = tri_idx;
                    out_hit.normal = n;
                    out_hit.color = tri.color;
                    out_hit.reflectivity = tri.reflectivity;
                }
            }
        } else if (sp + 2 <= 64) {
            stack[sp++] = node.left_first;
            stack[sp++] = node.right_child;
        }
    }

    return out_hit.hit;
}

Vec3 BvhAccelerationStructure::TraceColor(const RtRay& ray,
                                          const Vec3& light_pos,
                                          uint32_t depth,
                                          RtStats* stats) const {
    RtHit hit{};
    if (!TraceRay(ray, hit, stats)) {
        // Sky gradient miss shader
        const float t = 0.5f * (Normalize(ray.direction).y + 1.0f);
        return Add(Mul({0.06f, 0.09f, 0.16f}, 1.0f - t), Mul({0.18f, 0.34f, 0.58f}, t));
    }

    const Vec3 hit_pos = Add(ray.origin, Mul(ray.direction, hit.t));
    const Vec3 to_light = Sub(light_pos, hit_pos);
    const float light_dist = std::sqrt(Dot(to_light, to_light));
    const Vec3 light_dir = Mul(to_light, 1.0f / std::max(light_dist, 1e-6f));

    // Shadow ray
    RtRay shadow_ray{};
    shadow_ray.origin = Add(hit_pos, Mul(hit.normal, 0.002f));
    shadow_ray.direction = light_dir;
    shadow_ray.t_min = 0.001f;
    shadow_ray.t_max = light_dist - 0.002f;
    if (stats) ++stats->shadow_rays;
    RtHit shadow_hit{};
    const bool in_shadow = TraceRay(shadow_ray, shadow_hit, stats);

    const float ndotl = std::max(0.0f, Dot(hit.normal, light_dir));
    const float ambient = 0.22f;
    const float diffuse = in_shadow ? 0.0f : (0.78f * ndotl);
    Vec3 local_color = Mul(hit.color, ambient + diffuse);

    if (depth > 0 && hit.reflectivity > 0.01f) {
        RtRay refl_ray{};
        refl_ray.origin = Add(hit_pos, Mul(hit.normal, 0.002f));
        refl_ray.direction = Normalize(Reflect(ray.direction, hit.normal));
        if (stats) ++stats->reflection_rays;
        const Vec3 refl_col = TraceColor(refl_ray, light_pos, depth - 1, stats);
        local_color = Add(Mul(local_color, 1.0f - hit.reflectivity), Mul(refl_col, hit.reflectivity));
    }

    return local_color;
}

Status BvhAccelerationStructure::RenderScene(const RtDispatchParams& params,
                                             FrameBufferRgba8& out_frame,
                                             RtStats* out_stats) const {
    if (nodes_.empty()) {
        return Status::Error(StatusCode::RaytracingError, "BVH is empty");
    }
    if (params.width == 0 || params.height == 0) {
        return Status::Error(StatusCode::InvalidArgument, "RT dispatch dimensions must be > 0");
    }

    RtStats local_stats{};
    local_stats.bvh_nodes = NodeCount();

    const Vec3 forward = Normalize(Sub(params.camera_look_at, params.camera_pos));
    const Vec3 right = Normalize(Cross({0.0f, 1.0f, 0.0f}, forward));
    const Vec3 up = Cross(forward, right);
    const float aspect = static_cast<float>(params.width) / static_cast<float>(params.height);
    const float fov_scale = 0.65f;

    out_frame.width = params.width;
    out_frame.height = params.height;
    out_frame.pixels.resize(static_cast<size_t>(params.width) * params.height * 4);

    for (uint32_t y = 0; y < params.height; ++y) {
        const float ndc_y = 1.0f - 2.0f * (static_cast<float>(y) + 0.5f) / static_cast<float>(params.height);
        for (uint32_t x = 0; x < params.width; ++x) {
            const float ndc_x = 2.0f * (static_cast<float>(x) + 0.5f) / static_cast<float>(params.width) - 1.0f;
            RtRay ray{};
            ray.origin = params.camera_pos;
            ray.direction = Normalize(Add(Add(forward, Mul(right, ndc_x * aspect * fov_scale)),
                                          Mul(up, ndc_y * fov_scale)));
            ++local_stats.primary_rays;
            const Vec3 col = TraceColor(ray, params.light_pos, params.max_bounces, &local_stats);
            const size_t idx = (static_cast<size_t>(y) * params.width + x) * 4;
            out_frame.pixels[idx + 0] = ToByte(col.x);
            out_frame.pixels[idx + 1] = ToByte(col.y);
            out_frame.pixels[idx + 2] = ToByte(col.z);
            out_frame.pixels[idx + 3] = 255;
        }
    }

    if (out_stats) {
        *out_stats = local_stats;
    }
    return Status::Ok();
}

std::vector<RtTriangle> BuildDefaultRtTestScene() {
    std::vector<RtTriangle> tris;
    // Reflective floor (y = 0)
    tris.push_back({{-3.0f, 0.0f, -3.0f}, {3.0f, 0.0f, -3.0f}, {3.0f, 0.0f, 3.0f}, {0.72f, 0.75f, 0.80f}, 0.45f});
    tris.push_back({{-3.0f, 0.0f, -3.0f}, {3.0f, 0.0f, 3.0f}, {-3.0f, 0.0f, 3.0f}, {0.72f, 0.75f, 0.80f}, 0.45f});

    // Back wall (z = 2.5)
    tris.push_back({{-3.0f, 0.0f, 2.5f}, {3.0f, 0.0f, 2.5f}, {3.0f, 3.0f, 2.5f}, {0.25f, 0.30f, 0.38f}, 0.10f});
    tris.push_back({{-3.0f, 0.0f, 2.5f}, {3.0f, 3.0f, 2.5f}, {-3.0f, 3.0f, 2.5f}, {0.25f, 0.30f, 0.38f}, 0.10f});

    // Red left wall
    tris.push_back({{-2.5f, 0.0f, -2.5f}, {-2.5f, 0.0f, 2.5f}, {-2.5f, 3.0f, 2.5f}, {0.85f, 0.18f, 0.18f}, 0.05f});
    tris.push_back({{-2.5f, 0.0f, -2.5f}, {-2.5f, 3.0f, 2.5f}, {-2.5f, 3.0f, -2.5f}, {0.85f, 0.18f, 0.18f}, 0.05f});

    // Green right wall (Xbox green accent)
    tris.push_back({{2.5f, 0.0f, 2.5f}, {2.5f, 0.0f, -2.5f}, {2.5f, 3.0f, -2.5f}, {0.10f, 0.78f, 0.22f}, 0.05f});
    tris.push_back({{2.5f, 0.0f, 2.5f}, {2.5f, 3.0f, -2.5f}, {2.5f, 3.0f, 2.5f}, {0.10f, 0.78f, 0.22f}, 0.05f});

    // Floating glossy pyramid in center (casts shadow onto floor + reflects walls)
    const Vec3 apex{0.0f, 1.55f, 0.2f};
    const Vec3 b0{-0.65f, 0.35f, -0.35f};
    const Vec3 b1{0.65f, 0.35f, -0.35f};
    const Vec3 b2{0.65f, 0.35f, 0.75f};
    const Vec3 b3{-0.65f, 0.35f, 0.75f};
    tris.push_back({b0, b1, apex, {0.95f, 0.78f, 0.18f}, 0.30f});
    tris.push_back({b1, b2, apex, {0.18f, 0.72f, 0.95f}, 0.30f});
    tris.push_back({b2, b3, apex, {0.85f, 0.25f, 0.85f}, 0.30f});
    tris.push_back({b3, b0, apex, {0.95f, 0.42f, 0.18f}, 0.30f});
    return tris;
}

// ---------------------------------------------------------------------------
// Issue #751 - the ray tracing unbuilt-structure policy
// ---------------------------------------------------------------------------

namespace {

// The build generation record holds this many structure addresses. A table
// that fills evicts its oldest build generation for the new address: an
// evicted structure reads as unbuilt, the direction the policy treats as
// unsafe (it drops rather than forwarding).
constexpr size_t kRtRecordSlots = 1024;
constexpr size_t kRtRecordMask = kRtRecordSlots - 1;
constexpr uint64_t kRtRecordEmpty = 0;                // a slot nothing has used
constexpr uint64_t kRtRecordTombstone = ~uint64_t{0}; // a slot a forget emptied

struct RtRecordSlot {
    uint64_t address = 0;
    uint64_t build_frame = 0;
    uint32_t generation = 0;
    uint32_t reserved = 0;
    // Issue #929: the command list token that built the current version,
    // whether that version has been submitted, and one earlier version kept
    // while an unsubmitted trace may still name it. A token of 0 is a
    // device-level build, visible at once to every list.
    uint64_t list_token = 0;
    uint64_t submitted = 0;
    uint64_t earlier_build_frame = 0;
    uint32_t earlier_generation = 0;
    uint32_t earlier_reserved = 0;
    uint64_t earlier_list_token = 0;
    uint64_t earlier_submitted = 0;
};

struct RtRecordData {
    uint64_t frame = 0;
    uint64_t builds_seen = 0;
    uint64_t drops = 0;
    uint64_t clears = 0;
    uint64_t first_drop_logged = 0;
    uint64_t evictions = 0;
    uint64_t earlier_version_binds = 0;
    uint64_t unsubmitted_refusals = 0;
    RtRecordSlot slots[kRtRecordSlots];
};

size_t RtRecordSlotFor(uint64_t address) noexcept {
    uint64_t mixed = address + 0x9E3779B97F4A7C15ull;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
    mixed ^= mixed >> 31;
    return static_cast<size_t>(mixed) & kRtRecordMask;
}

bool IsRecordableRtAddress(uint64_t address) noexcept {
    return address != kRtRecordEmpty && address != kRtRecordTombstone;
}

#if defined(_WIN32)

// One page mapped by every module of the process, holding the build
// generation record. blackwall_core is a static library linked into the shim
// DLLs, so a module-local table would hide the builder shim's builds from the
// ray entry points. The name carries the process id, so the page belongs to
// this process alone.
struct RtRecordSharedPage {
    volatile LONG lock;
    RtRecordData data;
};

RtRecordSharedPage* SharedRecordPage() noexcept {
    static RtRecordSharedPage* page = []() -> RtRecordSharedPage* {
        const std::wstring name = std::wstring(L"Local\\BlackwallRtBuildRecord-") +
                                  std::to_wstring(GetCurrentProcessId());
        RtRecordSharedPage* mapped = nullptr;
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(RtRecordSharedPage), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(RtRecordSharedPage));
            if (view != nullptr) {
                mapped = static_cast<RtRecordSharedPage*>(view);
            }
            // The handle stays open for the life of the process: the page has
            // to outlive every other module that maps it.
        }
        if (mapped != nullptr) {
            return mapped;
        }
        // A host that refused the mapping keeps a module-local page, so the
        // record stays consistent inside this module.
        static RtRecordSharedPage local{};
        return &local;
    }();
    return page;
}

#else

RtRecordData& ModuleRecordData() noexcept {
    static RtRecordData data{};
    return data;
}

std::mutex& ModuleRecordMutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

#endif

// Holds the record's lock for one operation. On Windows the lock is a spin on
// the shared page; elsewhere a module-local mutex, since the host executable
// carries the record alone.
class RtRecordScope {
public:
    RtRecordScope() {
#if defined(_WIN32)
        page_ = SharedRecordPage();
        while (InterlockedCompareExchange(&page_->lock, 1, 0) != 0) {
            SwitchToThread();
        }
        data_ = &page_->data;
#else
        mutex_ = &ModuleRecordMutex();
        mutex_->lock();
        data_ = &ModuleRecordData();
#endif
    }
    ~RtRecordScope() {
#if defined(_WIN32)
        InterlockedExchange(&page_->lock, 0);
#else
        mutex_->unlock();
#endif
    }
    RtRecordScope(const RtRecordScope&) = delete;
    RtRecordScope& operator=(const RtRecordScope&) = delete;

    RtRecordData& data() noexcept { return *data_; }

private:
#if defined(_WIN32)
    RtRecordSharedPage* page_ = nullptr;
#else
    std::mutex* mutex_ = nullptr;
#endif
    RtRecordData* data_ = nullptr;
};

bool LookupRecordSlotLocked(const RtRecordData& data, uint64_t address,
                            RtRecordSlot* out_slot) noexcept {
    if (!IsRecordableRtAddress(address)) {
        return false;
    }
    const size_t start = RtRecordSlotFor(address);
    for (size_t n = 0; n < kRtRecordSlots; ++n) {
        const RtRecordSlot& slot = data.slots[(start + n) & kRtRecordMask];
        if (slot.address == kRtRecordEmpty) {
            return false;
        }
        if (slot.address == address) {
            if (out_slot != nullptr) {
                *out_slot = slot;
            }
            return true;
        }
    }
    return false;
}

bool LookupRecordLocked(const RtRecordData& data, uint64_t address, uint32_t* out_generation,
                        uint32_t* out_frames_since_build) noexcept {
    RtRecordSlot slot{};
    if (!LookupRecordSlotLocked(data, address, &slot)) {
        return false;
    }
    if (out_generation != nullptr) {
        *out_generation = slot.generation;
    }
    if (out_frames_since_build != nullptr) {
        const uint64_t elapsed = data.frame >= slot.build_frame ? data.frame - slot.build_frame : 0;
        *out_frames_since_build =
            elapsed > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(elapsed);
    }
    return true;
}

uint32_t RecordBuildLocked(RtRecordData& data, uint64_t address, uint64_t list_token) noexcept {
    if (!IsRecordableRtAddress(address)) {
        return 0;
    }
    const uint64_t submitted = list_token == 0 ? 1 : 0;
    const size_t start = RtRecordSlotFor(address);
    size_t tombstone = kRtRecordSlots;
    for (size_t n = 0; n < kRtRecordSlots; ++n) {
        const size_t index = (start + n) & kRtRecordMask;
        RtRecordSlot& slot = data.slots[index];
        if (slot.address == address) {
            // Issue #929: keep the version that was current as the one earlier
            // version, so a trace already bound to it keeps binding it while the
            // new build is unsubmitted on its own list.
            slot.earlier_generation = slot.generation;
            slot.earlier_build_frame = slot.build_frame;
            slot.earlier_list_token = slot.list_token;
            slot.earlier_submitted = slot.submitted;
            ++slot.generation;
            slot.build_frame = data.frame;
            slot.list_token = list_token;
            slot.submitted = submitted;
            ++data.builds_seen;
            return slot.generation;
        }
        if (slot.address == kRtRecordTombstone) {
            if (tombstone == kRtRecordSlots) {
                tombstone = index;
            }
            continue;
        }
        if (slot.address == kRtRecordEmpty) {
            RtRecordSlot& target = tombstone == kRtRecordSlots ? slot : data.slots[tombstone];
            target = RtRecordSlot{};
            target.address = address;
            target.generation = 1;
            target.build_frame = data.frame;
            target.list_token = list_token;
            target.submitted = submitted;
            ++data.builds_seen;
            return 1;
        }
    }
    // Issue #1018: a table with no empty slot can still have tombstones left
    // by Forget; reuse one before evicting a live build generation.
    if (tombstone != kRtRecordSlots) {
        RtRecordSlot& target = data.slots[tombstone];
        target = RtRecordSlot{};
        target.address = address;
        target.generation = 1;
        target.build_frame = data.frame;
        target.list_token = list_token;
        target.submitted = submitted;
        ++data.builds_seen;
        return 1;
    }
    // No free slot: the oldest build generation makes room for the new one.
    size_t oldest = start;
    for (size_t n = 1; n < kRtRecordSlots; ++n) {
        const size_t index = (start + n) & kRtRecordMask;
        if (data.slots[index].build_frame < data.slots[oldest].build_frame) {
            oldest = index;
        }
    }
    RtRecordSlot& evicted = data.slots[oldest];
    evicted = RtRecordSlot{};
    evicted.address = address;
    evicted.generation = 1;
    evicted.build_frame = data.frame;
    evicted.list_token = list_token;
    evicted.submitted = submitted;
    ++data.evictions;
    ++data.builds_seen;
    return 1;
}

// Issue #929: marks every recorded version whose build list is `list_token` as
// submitted, so a trace on another list binds the submitted version.
void MarkListSubmittedLocked(RtRecordData& data, uint64_t list_token) noexcept {
    if (list_token == 0 || data.builds_seen == 0) {
        return;
    }
    for (size_t i = 0; i < kRtRecordSlots; ++i) {
        RtRecordSlot& slot = data.slots[i];
        if (slot.address == kRtRecordEmpty || slot.address == kRtRecordTombstone) {
            continue;
        }
        if (slot.list_token == list_token) {
            slot.submitted = 1;
        }
        if (slot.earlier_generation != 0 && slot.earlier_list_token == list_token) {
            slot.earlier_submitted = 1;
        }
    }
}

struct RtChosenVersion {
    uint32_t generation = 0;
    uint32_t frames_since_build = 0;
    bool earlier_version_bind = false;
    bool unsubmitted_refusal = false;
};

// Issue #929: the version a call on `list_token` binds. Same-list and
// device-level builds are visible at once; another list's build is visible
// once that list has submitted; otherwise the kept earlier version is used
// when it is visible, and when no version is visible the unsubmitted build is
// refused and the caller sees the structure as unbuilt.
RtChosenVersion ChooseVisibleVersionLocked(const RtRecordData& data, const RtRecordSlot& slot,
                                           uint64_t list_token) noexcept {
    RtChosenVersion chosen;
    auto frames_of = [&data](uint64_t build_frame) noexcept -> uint32_t {
        const uint64_t elapsed = data.frame >= build_frame ? data.frame - build_frame : 0;
        return elapsed > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(elapsed);
    };
    auto visible = [list_token](uint32_t generation, uint64_t token,
                                uint64_t submitted) noexcept -> bool {
        if (generation == 0) {
            return false;
        }
        if (token == 0) {
            return true;
        }
        if (token == list_token) {
            return true;
        }
        return submitted != 0;
    };
    if (visible(slot.generation, slot.list_token, slot.submitted)) {
        chosen.generation = slot.generation;
        chosen.frames_since_build = frames_of(slot.build_frame);
        return chosen;
    }
    if (visible(slot.earlier_generation, slot.earlier_list_token, slot.earlier_submitted)) {
        chosen.generation = slot.earlier_generation;
        chosen.frames_since_build = frames_of(slot.earlier_build_frame);
        chosen.earlier_version_bind = true;
        return chosen;
    }
    if (slot.generation != 0) {
        chosen.unsubmitted_refusal = true;
    }
    return chosen;
}

bool ForgetLocked(RtRecordData& data, uint64_t address) noexcept {
    if (!IsRecordableRtAddress(address)) {
        return false;
    }
    const size_t start = RtRecordSlotFor(address);
    for (size_t n = 0; n < kRtRecordSlots; ++n) {
        RtRecordSlot& slot = data.slots[(start + n) & kRtRecordMask];
        if (slot.address == kRtRecordEmpty) {
            return false;
        }
        if (slot.address == address) {
            slot = RtRecordSlot{};
            slot.address = kRtRecordTombstone;
            return true;
        }
    }
    return false;
}

bool EqualsIgnoreCase(const char* value, const char* word) noexcept {
    if (value == nullptr || word == nullptr) {
        return false;
    }
    size_t i = 0;
    for (; value[i] != '\0' && word[i] != '\0'; ++i) {
        char a = value[i];
        char b = word[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) {
            return false;
        }
    }
    return value[i] == '\0' && word[i] == '\0';
}

std::mutex& LogSinkMutex() {
    static std::mutex mutex;
    return mutex;
}

std::function<void(const std::string&)>& LogSink() {
    static std::function<void(const std::string&)> sink;
    return sink;
}

void EmitLogLine(const std::string& line) {
    std::function<void(const std::string&)> sink;
    {
        std::lock_guard<std::mutex> lock(LogSinkMutex());
        sink = LogSink();
    }
    if (sink) {
        sink(line);
        return;
    }
    std::fputs(line.c_str(), stderr);
    std::fputc('\n', stderr);
}

}  // namespace

RtUnbuiltPolicyMode ResolveRtUnbuiltPolicyMode(const char* env_value) noexcept {
    if (env_value == nullptr || env_value[0] == '\0') {
        return RtUnbuiltPolicyMode::kForward;
    }
    if (EqualsIgnoreCase(env_value, "1") || EqualsIgnoreCase(env_value, "on") ||
        EqualsIgnoreCase(env_value, "true") || EqualsIgnoreCase(env_value, "yes") ||
        EqualsIgnoreCase(env_value, "drop")) {
        return RtUnbuiltPolicyMode::kDrop;
    }
    return RtUnbuiltPolicyMode::kForward;
}

const char* RtUnbuiltPolicyModeName(RtUnbuiltPolicyMode mode) noexcept {
    return mode == RtUnbuiltPolicyMode::kDrop ? "drop" : "forward";
}

RtUnbuiltPolicy ResolveRtUnbuiltPolicy(const char* env_value) noexcept {
    RtUnbuiltPolicy policy;
    policy.mode = ResolveRtUnbuiltPolicyMode(env_value);
    policy.hold_frames = kRtUnbuiltDefaultHoldFrames;
    if (policy.mode == RtUnbuiltPolicyMode::kDrop) {
        policy.drop_unbuilt_builds = true;
        policy.drop_unbuilt_dispatches = true;
        policy.clear_written_outputs = true;
    }
    return policy;
}

RtUnbuiltPolicy ResolveRtUnbuiltPolicyFromEnvironment() noexcept {
    return ResolveRtUnbuiltPolicy(std::getenv(kRtUnbuiltPolicyEnv));
}

RtAabb EmptyRtRootBounds() noexcept {
    // The default RtAabb is the empty box: min +1e30, max -1e30 on every axis.
    return RtAabb{};
}

RtUnbuiltDecision EvaluateRtUnbuiltStructure(const RtUnbuiltPolicy& policy, bool is_build,
                                             uint32_t generation,
                                             uint32_t frames_since_build) noexcept {
    RtUnbuiltDecision decision;
    decision.generation = generation;
    decision.frames_since_build = generation == 0 ? 0 : frames_since_build;
    decision.empty_root = EmptyRtRootBounds();
    // The facts about the structure are answered with either mode; only the
    // drop and the clear are the switch's to decide.
    decision.unbuilt = generation == 0;
    decision.held = !decision.unbuilt && decision.frames_since_build < policy.hold_frames;
    if (policy.mode == RtUnbuiltPolicyMode::kDrop) {
        const bool drop_half = is_build ? policy.drop_unbuilt_builds : policy.drop_unbuilt_dispatches;
        decision.drop = drop_half && (decision.unbuilt || decision.held);
        decision.clear_outputs = decision.drop && policy.clear_written_outputs;
    }
    return decision;
}

std::string FormatRtUnbuiltDropLine(const char* entry_point, uint64_t structure_address,
                                    bool is_build, const RtUnbuiltPolicy& policy,
                                    const RtUnbuiltDecision& decision,
                                    const RtUnbuiltCounters& counters) {
    char line[384];
    std::snprintf(line, sizeof(line),
                  "[Blackwall][rt-unbuilt] drop entry=%s structure=0x%llx kind=%s reason=%s "
                  "generation=%u frames_since_build=%u policy=%s hold_frames=%u "
                  "drops=%llu clears=%llu builds_seen=%llu earlier_version_binds=%llu "
                  "unsubmitted_refusals=%llu",
                  entry_point != nullptr ? entry_point : "unknown",
                  static_cast<unsigned long long>(structure_address), is_build ? "build" : "dispatch",
                  decision.unbuilt ? "unbuilt" : (decision.held ? "held" : "built"),
                  decision.generation, decision.frames_since_build,
                  RtUnbuiltPolicyModeName(policy.mode), policy.hold_frames,
                  static_cast<unsigned long long>(counters.drops),
                  static_cast<unsigned long long>(counters.clears),
                  static_cast<unsigned long long>(counters.builds_seen),
                  static_cast<unsigned long long>(counters.earlier_version_binds),
                  static_cast<unsigned long long>(counters.unsubmitted_refusals));
    return std::string(line);
}

uint32_t RecordRtBuildGeneration(uint64_t structure_address) noexcept {
    return RecordRtBuildGeneration(structure_address, 0);
}

uint32_t RecordRtBuildGeneration(uint64_t structure_address, uint64_t list_token) noexcept {
    RtRecordScope scope;
    return RecordBuildLocked(scope.data(), structure_address, list_token);
}

void MarkListSubmitted(uint64_t list_token) noexcept {
    RtRecordScope scope;
    MarkListSubmittedLocked(scope.data(), list_token);
}

uint32_t RtVisibleBuildGeneration(uint64_t structure_address, uint64_t list_token) noexcept {
    RtRecordScope scope;
    RtRecordSlot slot{};
    if (!LookupRecordSlotLocked(scope.data(), structure_address, &slot)) {
        return 0;
    }
    return ChooseVisibleVersionLocked(scope.data(), slot, list_token).generation;
}

bool ForgetRtBuildGeneration(uint64_t structure_address) noexcept {
    RtRecordScope scope;
    return ForgetLocked(scope.data(), structure_address);
}

uint32_t RtBuildGeneration(uint64_t structure_address) noexcept {
    RtRecordScope scope;
    uint32_t generation = 0;
    LookupRecordLocked(scope.data(), structure_address, &generation, nullptr);
    return generation;
}

uint32_t RtBuildFramesSinceBuild(uint64_t structure_address) noexcept {
    RtRecordScope scope;
    uint32_t frames = 0;
    LookupRecordLocked(scope.data(), structure_address, nullptr, &frames);
    return frames;
}

void AdvanceRtBuildFrame() noexcept {
    RtRecordScope scope;
    ++scope.data().frame;
}

uint64_t RtBuildFrame() noexcept {
    RtRecordScope scope;
    return scope.data().frame;
}

RtUnbuiltDecision ConsultRtUnbuiltPolicy(uint64_t structure_address, bool is_build,
                                         const RtUnbuiltPolicy& policy,
                                         const char* entry_point) {
    return ConsultRtUnbuiltPolicy(structure_address, is_build, policy, entry_point, 0);
}

RtUnbuiltDecision ConsultRtUnbuiltPolicy(uint64_t structure_address, bool is_build,
                                         const RtUnbuiltPolicy& policy,
                                         const char* entry_point, uint64_t list_token) {
    RtUnbuiltDecision decision;
    bool first_drop = false;
    RtUnbuiltCounters counters;
    {
        RtRecordScope scope;
        RtRecordData& data = scope.data();
        RtChosenVersion chosen;
        RtRecordSlot slot{};
        if (LookupRecordSlotLocked(data, structure_address, &slot)) {
            chosen = ChooseVisibleVersionLocked(data, slot, list_token);
        }
        decision = EvaluateRtUnbuiltStructure(policy, is_build, chosen.generation,
                                              chosen.frames_since_build);
        if (policy.mode == RtUnbuiltPolicyMode::kDrop) {
            if (chosen.unsubmitted_refusal) {
                ++data.unsubmitted_refusals;
            }
            if (chosen.earlier_version_bind) {
                ++data.earlier_version_binds;
            }
        }
        if (decision.drop) {
            ++data.drops;
            if (decision.clear_outputs) {
                ++data.clears;
            }
            if (data.first_drop_logged == 0) {
                data.first_drop_logged = 1;
                first_drop = true;
            }
        }
        counters.drops = data.drops;
        counters.clears = data.clears;
        counters.builds_seen = data.builds_seen;
        counters.earlier_version_binds = data.earlier_version_binds;
        counters.unsubmitted_refusals = data.unsubmitted_refusals;
    }
    if (first_drop) {
        EmitLogLine(FormatRtUnbuiltDropLine(entry_point, structure_address, is_build, policy,
                                            decision, counters));
    }
    return decision;
}

RtUnbuiltCounters RtUnbuiltPolicyCounters() noexcept {
    RtRecordScope scope;
    const RtRecordData& data = scope.data();
    RtUnbuiltCounters counters;
    counters.drops = data.drops;
    counters.clears = data.clears;
    counters.builds_seen = data.builds_seen;
    counters.earlier_version_binds = data.earlier_version_binds;
    counters.unsubmitted_refusals = data.unsubmitted_refusals;
    return counters;
}

void ResetRtUnbuiltPolicyState() noexcept {
    RtRecordScope scope;
    scope.data() = RtRecordData{};
}

void SetRtUnbuiltLogSink(std::function<void(const std::string& line)> sink) {
    std::lock_guard<std::mutex> lock(LogSinkMutex());
    LogSink() = std::move(sink);
}

}  // namespace blackwall
