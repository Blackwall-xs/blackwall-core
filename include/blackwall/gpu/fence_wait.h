// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

// F81: sliced GPU fence waits with early device-removed detection.
//
// A CPU thread that waits for the GPU holds the whole title hostage while it
// waits, and a wait that never answers - a TDR the driver has not surfaced
// yet, or a hang - is answered by an external watchdog terminating the
// process before the runner has said anything about it. The rule this stage
// puts in place is that a GPU fence is never waited on without a bound and
// never waited on blind: the wait is sliced into one-second intervals, every
// interval's wake asks `ID3D12Device::GetDeviceRemovedReason()` whether the
// device is already gone, and a configurable upper bound (default 30 s) turns
// a silent hang into a diagnostic the runner owns.
//
// The slice schedule and the loop are pure logic over two callbacks, so the
// unit test drives a fake fence; the Windows entry point wraps a real
// `ID3D12Fence` completion event and its device's removal reason.

namespace blackwall::gpu {

/// The default upper bound one fence wait may hold a CPU thread for.
constexpr uint32_t kDefaultFenceWaitTimeoutMs = 30000;

/// The interval the wait is sliced into.
constexpr uint32_t kFenceWaitSliceMs = 1000;

/// The completed value a fence reads when the device behind it is gone or
/// the fence is no longer usable: every bit set. No submission is ever
/// signalled to this value, so it is never completion and never a reason to
/// keep waiting.
inline constexpr uint64_t kFenceInvalidValue = ~uint64_t{0};

/// How one sliced wait ended.
enum class FenceWaitOutcome {
    /// The fence reached the value.
    Signalled,
    /// The upper bound was spent without the fence reaching the value.
    Timeout,
    /// A heartbeat-bounded residency wait spent its upper bound: the named
    /// outcome that keeps a paging stall from blocking without bound.
    HeartbeatTimeout,
    /// The device was removed while waiting; `removed_reason` names the
    /// `HRESULT` the device reports.
    DeviceRemoved,
    /// The completed value read all ones, which no submission can reach: the
    /// device behind the fence is gone or the fence is unusable. Returned at
    /// once, with nothing waited, instead of blocking out the bound.
    InvalidValue,
    /// The wait could not be armed at all (the completion event was refused).
    WaitFailed,
};

/// Human-readable name of one wait outcome, used by the bounded timeout log.
const char* FenceWaitOutcomeName(FenceWaitOutcome outcome) noexcept;

/// True for either bounded timeout outcome.
bool FenceWaitTimedOut(FenceWaitOutcome outcome) noexcept;

/// The switch and slice interval for heartbeat-bounded residency waits.
/// Off unless `BLACKWALL_RESIDENCY_HEARTBEAT` is exactly "1"; the previous
/// one-second fence slicing stays the default until it is armed and measured.
inline constexpr const char* kResidencyHeartbeatEnvVar = "BLACKWALL_RESIDENCY_HEARTBEAT";
inline constexpr const char* kResidencyHeartbeatMsEnvVar = "BLACKWALL_RESIDENCY_HEARTBEAT_MS";
inline constexpr uint32_t kDefaultResidencyHeartbeatMs = 50;
inline constexpr uint32_t kResidencyHeartbeatCeilingMs = 1000;

bool ResidencyHeartbeatSwitchIsOn(const char* value) noexcept;
uint32_t ResidencyHeartbeatFromValue(const char* value) noexcept;
/// The switch and interval read fresh from the environment, so a test can
/// flip them in its own process.
bool ResidencyHeartbeatEnabled() noexcept;
uint32_t ResidencyHeartbeatMs() noexcept;

struct FenceWaitReport {
    FenceWaitOutcome outcome = FenceWaitOutcome::Timeout;
    /// How many slices the wait spent, the final one included.
    uint32_t slices = 0;
    /// The total time the wait held the thread, the last partial slice
    /// counted at its full length (the schedule is bounded, not measured).
    uint32_t waited_ms = 0;
    /// The device's removal reason, valid when the outcome is
    /// `DeviceRemoved`, 0 otherwise.
    int32_t removed_reason = 0;
};

/// The upper bound from the environment: `BLACKWALL_FENCE_WAIT_TIMEOUT_MS`,
/// a plain decimal number of milliseconds, the default standing for anything
/// that is not one (unset, empty, non-numeric, zero or past the 32-bit
/// range). The bound is capped so a mistyped value cannot turn the slice
/// back into an unbounded wait.
uint32_t FenceWaitTimeoutFromValue(const char* value);

/// The upper bound as the process environment holds it, read once per process.
uint32_t FenceWaitTimeoutMs();

/// The length of the next slice: one interval, or whatever of the budget is
/// left when that is shorter.
uint32_t NextFenceSliceMs(uint32_t remaining_ms);

/// What one read of a fence's completed value says about a wait.
enum class FenceCompletedState {
    /// The completed value is still below the value the wait awaits.
    Pending,
    /// The completed value reached or passed the value the wait awaits.
    Reached,
    /// The completed value read all ones, which no submission can reach.
    Invalid,
};

/// Classifies one completed value read against the value a wait awaits. All
/// ones is Invalid whatever the awaited value is; at or past the awaited
/// value is Reached; anything less is Pending.
inline constexpr FenceCompletedState ClassifyFenceCompletedValue(
    uint64_t completed, uint64_t awaited) noexcept {
    if (completed == kFenceInvalidValue) return FenceCompletedState::Invalid;
    return completed >= awaited ? FenceCompletedState::Reached
                                : FenceCompletedState::Pending;
}

/// The fence's completed value, read at the wait's checkpoints. A wait reads
/// it once before the first slice and after every slice that came back empty.
using FenceCompletedFn = FenceCompletedState (*)(void* context);

/// How one wait slice answered.
enum class FenceSliceResult {
    /// The fence reached the value within this slice.
    Signalled,
    /// The slice elapsed without the fence reaching its value; keep waiting.
    Timeout,
    /// The slice could not be served (the wait object failed or was
    /// abandoned); fail fast instead of spending the rest of the bound.
    Failed,
};

/// Waits for one slice and reports how it ended. A Timeout answer is "not
    /// yet", not an error; a Failed answer ends the whole wait at once.
using FenceWaitSliceFn = FenceSliceResult (*)(void* context, uint32_t slice_ms);

/// The device's removal reason: 0 while the device is alive, the failing
/// `HRESULT` once it is gone.
using FenceRemovedReasonFn = int32_t (*)(void* context);

/// The sliced wait over injected callbacks. The removal reason is polled
/// once before the first slice and after every slice that came back empty,
/// so a device removed at any point of the wait is caught on the next wake
/// instead of at the end of the bound. An optional `completed` probe lets the
/// wait answer from the fence's own completed value before spending any
/// slice: Invalid is the all-ones reading (named `InvalidValue` at once, with
/// nothing waited and the removal reason not polled), Reached is completion
/// (`Signalled`, nothing waited), and Pending slices exactly as before.
/// Without a probe the wait behaves as it always has.
FenceWaitReport WaitFenceSliced(void* context, FenceWaitSliceFn wait_slice,
                                FenceRemovedReasonFn removed_reason,
                                uint32_t timeout_ms = kDefaultFenceWaitTimeoutMs,
                                FenceCompletedFn completed = nullptr);

/// The same sliced wait with an explicit slice interval, and the heartbeat
/// form that uses the switch and interval above. With the heartbeat switch
/// off the heartbeat form is exactly `WaitFenceSliced`; with it on every slice
/// is one heartbeat, device removal is still polled between slices, and a
/// spent bound answers `HeartbeatTimeout` instead of an unbounded block. Both
/// take the same optional completed-value probe as `WaitFenceSliced`; a wait
/// that reads the all-ones value answers `InvalidValue` even with the
/// heartbeat switch on.
FenceWaitReport WaitFenceSlicedWithInterval(void* context, FenceWaitSliceFn wait_slice,
                                            FenceRemovedReasonFn removed_reason,
                                            uint32_t timeout_ms, uint32_t slice_ms,
                                            FenceCompletedFn completed = nullptr);
FenceWaitReport WaitResidencyHeartbeat(void* context, FenceWaitSliceFn wait_slice,
                                       FenceRemovedReasonFn removed_reason,
                                       uint32_t timeout_ms = kDefaultFenceWaitTimeoutMs,
                                       FenceCompletedFn completed = nullptr);

/// One bounded summary line for a timeout or device removal, and the helper
/// that prints it no more than a fixed number of times per process.
std::string FenceWaitSummaryLine(const FenceWaitReport& report, uint32_t timeout_ms);

/// How many waits in this process returned the invalid-value outcome. The
/// counter moves on every such wait; `ResetFenceWaitInvalidValueCount` clears
/// it for a test in its own process.
uint64_t FenceWaitInvalidValueCount() noexcept;
void ResetFenceWaitInvalidValueCount() noexcept;

/// The one report line for an invalid-value wait: the summary fields with the
/// outcome named `invalid_value` and the process's invalid-value count so
/// far. A wait that reads the all-ones value prints one such line to stderr,
/// no more than a fixed number of times per process (the counter keeps
/// counting past that cap).
std::string FenceWaitInvalidValueReportLine(const FenceWaitReport& report,
                                            uint32_t timeout_ms);

#if defined(_WIN32)

/// The sliced wait on a real fence: reads the fence's completed value once
/// (an all-ones value returns `InvalidValue` at once, with nothing waited and
/// the event never armed), arms the completion event, then runs the same loop
/// against `WaitForSingleObject`, the fence's completed value and the
/// device's `ID3D12Device::GetDeviceRemovedReason()`. The upper bound is
/// `FenceWaitTimeoutMs()`. The `device` is the `ID3D12Device*` the fence
/// belongs to and the `fence` an `ID3D12Fence*`, both passed untyped so this
/// header stays free of the `d3d12.h` include; the `event` must be an
/// auto-reset event the caller owns and closes. The wait clears the event
/// before arming it and before returning, and it answers Signalled only once
/// the fence reads at or past the awaited value, so a stale signal from an
/// earlier arming is never read as completion.
FenceWaitReport WaitGpuFenceSliced(void* device, void* fence, uint64_t value,
                                   void* event);

#endif  // defined(_WIN32)

}  // namespace blackwall::gpu
