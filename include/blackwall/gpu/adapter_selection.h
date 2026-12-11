// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/kernel/xmem_mapping.h"

// Stage F68: smart discrete-GPU adapter selection, VRAM-based Series X/S
// profile auto-tuning, and the 4-6 GiB low-VRAM OOM guards.
//
// The runner's device creation used to take the first adapter D3D12 accepted:
// a host that enumerates its integrated GPU first, which is the common order,
// booted the runner on the iGPU even with a discrete card sitting idle beside
// it, and every memory decision downstream was then made from the wrong
// adapter's budget. The selection here ranks the adapters DXGI enumerated
// before one device is created, so the discrete card wins when there is one,
// the integrated card wins when there is not, and the software adapter stays
// the last resort it always was.
//
// The console profiles follow the same idea from the other side: a Series X
// title is written against 16 GiB of console memory and a Series S title
// against 10, so the profile a run tunes itself to is a fact about the host's
// dedicated video memory, not a command-line guess. The two figures are the
// console's own, and an adapter between them, or under the 10 GiB line, gets
// the Series S profile.
//
// The OOM guards exist for the hosts the profiles cannot help: a 4-6 GiB card
// has less dedicated memory than either console, and a runner that allocates
// first-come-first-served on one does not degrade, it dies. The guard arms in
// that band and states what a caller may do at the memory it has: throttle
// large opportunistic requests while there is more than the hard limit left,
// demand an eviction pass before anything new lands under it, and refuse the
// requests that are not worth making rather than taking the device down. The
// eviction order is the one the 4-class budget (`VramBudgetClass`,
// `xmem_mapping.h`) already ranks: cache first, required never.
//
// Everything here is off until `BLACKWALL_SMART_ADAPTER=1` says otherwise, so
// a run that never heard of this stage behaves exactly as it did before it.
namespace blackwall::gpu {

// One GiB, so the thresholds below read the way the issue names them.
inline constexpr uint64_t kVramGiB = 1024ull * 1024ull * 1024ull;

// The console's own memory figures: the profile an adapter tunes to.
inline constexpr uint64_t kSeriesXVramBytes = 16ull * kVramGiB;
inline constexpr uint64_t kSeriesSVramBytes = 10ull * kVramGiB;

// The low-VRAM band the OOM guards arm in. The soft limit is where throttling
// starts (6 GiB of dedicated VRAM or less on the adapter), the hard limit is
// where eviction and the fail-soft refusals start (4 GiB of free VRAM or
// less). An adapter at or above the soft limit runs unguarded.
inline constexpr uint64_t kLowVramSoftLimitBytes = 6ull * kVramGiB;
inline constexpr uint64_t kLowVramHardLimitBytes = 4ull * kVramGiB;

// The dedicated VRAM a card needs before the descriptor alone can call it
// discrete. Below it the descriptor cannot separate a small card from an
// integrated GPU sharing system memory, and the kind says integrated rather
// than guessing upward: ranking an iGPU as a dGPU is the one mistake the
// selection exists to prevent.
inline constexpr uint64_t kDiscreteMinDedicatedBytes = 2ull * kVramGiB;

// The largest single allocation the guard admits while throttling. A request
// above it waits for the pressure to clear instead of taking the headroom the
// next frame needs.
inline constexpr uint64_t kLowVramThrottleMaxRequestBytes = 256ull * 1024ull * 1024ull;

// What an adapter is, from the values DXGI hands out before a device exists.
// The software adapter is WARP or any other DLL-backed device; the integrated
// and discrete kinds are separated by dedicated video memory, because the
// architecture query that settles it for certain needs the device the
// selection exists to create. `kUnknown` is an adapter with neither dedicated
// nor shared memory reported, which no real DXGI answer looks like.
enum class AdapterKind : uint8_t {
    kUnknown = 0,
    kSoftware = 1,
    kIntegrated = 2,
    kDiscrete = 3,
};

// "discrete", "integrated", "software" and "unknown".
const char* AdapterKindName(AdapterKind kind) noexcept;

// One adapter as the selection sees it, filled from a `DXGI_ADAPTER_DESC1`
// and one `D3D12CreateDevice` probe. Every field is a plain value so a test
// can state a host without holding one.
struct AdapterCandidate {
    std::string description;
    uint64_t dedicated_video_memory = 0;
    uint64_t shared_system_memory = 0;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    // `DXGI_ADAPTER_FLAG_SOFTWARE`: WARP and its kind.
    bool software = false;
    // Whether D3D12 accepted the adapter at all. A driver that refuses its own
    // device is never the answer, whatever its memory says.
    bool device_creatable = false;
    // The order DXGI enumerated the adapter in, kept as the last tie-break so
    // the selection is stable on a host with two equal cards.
    size_t enumeration_order = 0;
};

// The kind of one candidate, by the rule the header documents.
AdapterKind ClassifyAdapterKind(const AdapterCandidate& candidate) noexcept;

// The index of the adapter a run should create its device on, or npos when no
// candidate is usable. The rank order is: a usable discrete card, then a
// usable integrated one, then an unclassifiable one, then the software
// adapter; within a kind, the larger dedicated video memory; within equal
// memory, the lower enumeration order. Candidates that cannot create a device
// are never selected.
size_t SelectDiscreteAdapter(const std::vector<AdapterCandidate>& candidates) noexcept;

// The console profile an adapter's dedicated video memory tunes to.
enum class ConsoleProfile : uint8_t {
    kSeriesX = 0,  // 16 GiB console memory
    kSeriesS = 1,  // 10 GiB console memory
};

// The profile plan one run tunes itself to.
struct ConsoleProfilePlan {
    ConsoleProfile profile = ConsoleProfile::kSeriesS;
    // "Series X" or "Series S", for the log line.
    const char* profile_name = "Series S";
    // The console memory the profile stands for.
    uint64_t console_memory_bytes = kSeriesSVramBytes;
    // The adapter sits in the 4-6 GiB low-VRAM band (or under it), where the
    // OOM guards arm. A Series X profile is never low-VRAM by construction.
    bool low_vram = false;
};

// The profile for `dedicated_video_memory` bytes of dedicated VRAM: at or
// above the Series X figure the Series X profile, otherwise the Series S one,
// with the low-VRAM band stated beside it.
ConsoleProfilePlan SelectConsoleProfile(uint64_t dedicated_video_memory) noexcept;

// Whether the OOM guards arm for an adapter with this much dedicated VRAM:
// at or below the 6 GiB soft limit, and never on a Series X profile.
bool LowVramGuardsApply(uint64_t dedicated_video_memory) noexcept;

// How much memory pressure the guard is in, from the free VRAM DXGI last
// reported.
enum class OomPressure : uint8_t {
    kNone = 0,     // above the soft limit: the guard stays out of the way
    kThrottle = 1, // in the 4-6 GiB band: large opportunistic requests wait
    kCritical = 2, // at or under the hard limit: evict first, refuse the rest
};

const char* OomPressureName(OomPressure pressure) noexcept;

// What the guard answers for one allocation request.
enum class OomDecision : uint8_t {
    kGranted = 0,  // proceed; the budget tracker plans the eviction if any
    kThrottled = 1, // proceed only if the request fits the throttle cap
    kEvict = 2,    // run a reclaim of the evictable classes first, then retry
    kRefused = 3,  // fail soft: the request is not worth making at this memory
};

const char* OomDecisionName(OomDecision decision) noexcept;

// The guard's thresholds and budget, as plain values so a test states them.
// The defaults are the figures the header documents.
struct OomGuardOptions {
    // Throttling arms at or below this much free VRAM.
    uint64_t soft_limit_bytes = kLowVramSoftLimitBytes;
    // Eviction and the fail-soft refusals arm at or below this much free VRAM.
    uint64_t hard_limit_bytes = kLowVramHardLimitBytes;
    // The cap on one request while throttling.
    uint64_t throttle_max_request_bytes = kLowVramThrottleMaxRequestBytes;
};

// One allocation request as the guard sees it: the class the request lives in
// (the same 4-class ranking the budget tracker evicts by), its size, and the
// free VRAM the adapter reported when it was made.
struct OomGuardRequest {
    VramBudgetClass cls = VramBudgetClass::kCache;
    uint64_t request_bytes = 0;
    uint64_t available_bytes = 0;
};

// What the guard decided, and what the caller should do about it.
struct OomGuardPlan {
    OomDecision decision = OomDecision::kGranted;
    OomPressure pressure = OomPressure::kNone;
    // The cap a throttled request has to fit under. Zero when none applies.
    uint64_t throttle_max_request_bytes = 0;
    // True when the caller should run a reclaim of the evictable classes
    // (cache, then placeable) before the retry the decision names.
    bool evict_first = false;
};

// The decision for one request under `options`. The rules, in the order they
// are checked:
//
//  - above the soft limit the guard stays out of the way: every class is
//    granted and nothing is capped;
//  - in the band between the limits, throttling arms: a request at or under
//    the cap is granted, a cache or placeable request above the cap is
//    refused (it waits for the pressure to clear), and a title-demand or
//    required request is granted but asked to evict first;
//  - at or under the hard limit, critical pressure: cache and placeable
//    requests are refused outright, title-demand and required requests are
//    granted but asked to evict first - a required resource is never evicted
//    by the budget, so refusing one would fail the frame for nothing, and
//    granting one is what the fail-soft path is for.
OomGuardPlan PlanLowVramAllocation(const OomGuardOptions& options,
                                   const OomGuardRequest& request) noexcept;

// The stage's switch: `BLACKWALL_SMART_ADAPTER`. `1`, `on` and `true` turn
// the stage on; unset, empty, `0`, `off` and `false` leave it off, which is
// the default, so a run that never heard of the stage behaves exactly as it
// did before it.
bool SmartAdapterSelectionFromEnvironment(const char* value) noexcept;
bool SmartAdapterSelectionEnabled();

}  // namespace blackwall::gpu
