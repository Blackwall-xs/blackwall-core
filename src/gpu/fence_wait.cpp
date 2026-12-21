// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/fence_wait.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "blackwall/runtime/frame_stall_watchdog.h"
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#endif

namespace blackwall::gpu {

namespace {

// The ceiling one bound may be set to: five minutes. The point of the bound
// is that a hang is named by the runner before anything external answers;
// a bound of hours would give that up.
constexpr uint32_t kFenceWaitTimeoutCeilingMs = 300000;
constexpr uint32_t kResidencyLogLineCap = 16;
// One report line per invalid-value wait, capped so a title whose fence stays
// all-ones cannot flood the log; the counter keeps counting past the cap.
constexpr uint32_t kFenceInvalidValueLogLineCap = 16;

std::atomic<uint64_t> g_fence_invalid_value_count{0};

uint32_t HeartbeatSliceFor(uint32_t remaining_ms, uint32_t slice_ms) {
    if (remaining_ms == 0) return 0;
    return remaining_ms < slice_ms ? remaining_ms : slice_ms;
}

void LogFenceInvalidValueSummary(const FenceWaitReport& report, uint32_t timeout_ms) {
    static std::atomic<uint32_t> emitted{0};
    if (emitted.fetch_add(1, std::memory_order_relaxed) >= kFenceInvalidValueLogLineCap) {
        return;
    }
    const std::string line = FenceWaitInvalidValueReportLine(report, timeout_ms);
    std::fprintf(stderr, "[Blackwall][fence] %s\n", line.c_str());
}

// Answers a wait from one completed-value read. True when the read settled
// the wait: Reached is completion and Invalid is the all-ones reading, which
// is counted and named in one report line. False means still pending or no
// probe was supplied, and the wait carries on as before.
bool SettleFromCompletedValue(FenceCompletedFn completed, void* context,
                              uint32_t timeout_ms, FenceWaitReport* report) {
    if (!completed) return false;
    const FenceCompletedState state = completed(context);
    if (state == FenceCompletedState::Pending) return false;
    if (state == FenceCompletedState::Reached) {
        report->outcome = FenceWaitOutcome::Signalled;
        return true;
    }
    report->outcome = FenceWaitOutcome::InvalidValue;
    g_fence_invalid_value_count.fetch_add(1, std::memory_order_relaxed);
    LogFenceInvalidValueSummary(*report, timeout_ms);
    return true;
}

}  // namespace

const char* FenceWaitOutcomeName(FenceWaitOutcome outcome) noexcept {
    switch (outcome) {
        case FenceWaitOutcome::Signalled: return "signalled";
        case FenceWaitOutcome::Timeout: return "timeout";
        case FenceWaitOutcome::HeartbeatTimeout: return "heartbeat_timeout";
        case FenceWaitOutcome::DeviceRemoved: return "device_removed";
        case FenceWaitOutcome::InvalidValue: return "invalid_value";
        case FenceWaitOutcome::WaitFailed: return "wait_failed";
    }
    return "timeout";
}

bool FenceWaitTimedOut(FenceWaitOutcome outcome) noexcept {
    return outcome == FenceWaitOutcome::Timeout || outcome == FenceWaitOutcome::HeartbeatTimeout;
}

bool ResidencyHeartbeatSwitchIsOn(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

uint32_t ResidencyHeartbeatFromValue(const char* value) noexcept {
    if (!value || value[0] == '\0') return kDefaultResidencyHeartbeatMs;
    if (value[0] < '0' || value[0] > '9') return kDefaultResidencyHeartbeatMs;
    char* end = nullptr;
    errno = 0;
    const long long parsed = std::strtoll(value, &end, 10);
    if (errno == ERANGE) return kDefaultResidencyHeartbeatMs;
    if (end == value || *end != '\0' || parsed <= 0) return kDefaultResidencyHeartbeatMs;
    if (parsed > static_cast<long long>(kResidencyHeartbeatCeilingMs)) {
        return kResidencyHeartbeatCeilingMs;
    }
    return static_cast<uint32_t>(parsed);
}

bool ResidencyHeartbeatEnabled() noexcept {
    return ResidencyHeartbeatSwitchIsOn(std::getenv(kResidencyHeartbeatEnvVar));
}

uint32_t ResidencyHeartbeatMs() noexcept {
    return ResidencyHeartbeatFromValue(std::getenv(kResidencyHeartbeatMsEnvVar));
}

uint32_t FenceWaitTimeoutFromValue(const char* value) {
    if (!value || value[0] == '\0') return kDefaultFenceWaitTimeoutMs;
    // A plain decimal number only: strtoll would accept leading whitespace
    // and a sign, and neither is a millisecond bound this stage stands
    // behind.
    if (value[0] < '0' || value[0] > '9') return kDefaultFenceWaitTimeoutMs;
    char* end = nullptr;
    errno = 0;
    const long long parsed = std::strtoll(value, &end, 10);
    // A value the parse itself cannot carry (ERANGE, the digits ran past
    // the type) is not a bound anyone wrote down on purpose.
    if (errno == ERANGE) return kDefaultFenceWaitTimeoutMs;
    if (end == value || *end != '\0' || parsed <= 0) return kDefaultFenceWaitTimeoutMs;
    if (parsed > static_cast<long long>(kFenceWaitTimeoutCeilingMs)) {
        return kFenceWaitTimeoutCeilingMs;
    }
    return static_cast<uint32_t>(parsed);
}

uint32_t FenceWaitTimeoutMs() {
    static const uint32_t timeout = FenceWaitTimeoutFromValue(std::getenv("BLACKWALL_FENCE_WAIT_TIMEOUT_MS"));
    return timeout;
}

uint32_t NextFenceSliceMs(uint32_t remaining_ms) {
    if (remaining_ms == 0) return 0;
    return remaining_ms < kFenceWaitSliceMs ? remaining_ms : kFenceWaitSliceMs;
}

FenceWaitReport WaitFenceSlicedWithInterval(void* context, FenceWaitSliceFn wait_slice,
                                            FenceRemovedReasonFn removed_reason,
                                            uint32_t timeout_ms, uint32_t slice_ms,
                                            FenceCompletedFn completed) {
    const uint32_t interval = slice_ms == 0 ? kFenceWaitSliceMs : slice_ms;
    const FenceWaitOutcome timeout_outcome =
        interval == kFenceWaitSliceMs ? FenceWaitOutcome::Timeout
                                      : FenceWaitOutcome::HeartbeatTimeout;
    FenceWaitReport report;
    report.outcome = timeout_outcome;
    // The fence's own completed value decides the wait before any slice is
    // spent: the all-ones value answers InvalidValue at once with nothing
    // waited, a value already at or past what the wait awaits answers
    // Signalled with nothing waited, and a pending value slices as before.
    if (SettleFromCompletedValue(completed, context, timeout_ms, &report)) {
        return report;
    }
    if (!wait_slice || !removed_reason || timeout_ms == 0) {
        // No way to wait, or no budget to wait within: the caller asked for
        // a bounded wait and cannot have one, which is reported as a timeout
        // that spent nothing rather than as a wait that never started.
        report.waited_ms = 0;
        return report;
    }
    // The device's removal reason is polled once before the first slice
    // sleeps, so a device that was already removed when the wait began is
    // named here instead of after a full slice of waiting on a fence
    // nothing will ever signal.
    report.removed_reason = removed_reason(context);
    if (report.removed_reason != 0) {
        report.outcome = FenceWaitOutcome::DeviceRemoved;
        return report;
    }
    // Issue #617: name the fence wait in the frame-stall wait table while the
    // watchdog is armed. With the switch off this enters nothing.
    runtime::FrameStallWaitScope frame_stall_wait(
        runtime::StallWaitKind::FenceWait, static_cast<uint64_t>(timeout_ms), "fence wait");
    (void)frame_stall_wait;
    uint32_t remaining = timeout_ms;
    while (remaining > 0) {
        const uint32_t slice = HeartbeatSliceFor(remaining, interval);
        const FenceSliceResult slice_result = wait_slice(context, slice);
        if (slice_result == FenceSliceResult::Signalled) {
            report.outcome = FenceWaitOutcome::Signalled;
            report.waited_ms += slice;
            report.slices += 1;
            return report;
        }
        if (slice_result == FenceSliceResult::Failed) {
            // Fail fast: a slice the host could not serve ends the wait at
            // once without burning the rest of the bound. The slice was still
            // served, so its time counts like the Signalled and Timeout ones.
            report.waited_ms += slice;
            report.slices += 1;
            report.outcome = FenceWaitOutcome::WaitFailed;
            return report;
        }
        // Timeout: "not yet", the slice's time is spent and the loop
        // continues while budget remains.
        report.waited_ms += slice;
        report.slices += 1;
        remaining -= slice;
        report.removed_reason = removed_reason(context);
        if (report.removed_reason != 0) {
            report.outcome = FenceWaitOutcome::DeviceRemoved;
            return report;
        }
        // The wake reads the fence's completed value too, so a fence that
        // starts reading all ones after the wait began is named on that wake
        // instead of spending the rest of the bound on it.
        if (SettleFromCompletedValue(completed, context, timeout_ms, &report)) {
            return report;
        }
    }
    return report;
}

FenceWaitReport WaitFenceSliced(void* context, FenceWaitSliceFn wait_slice,
                                FenceRemovedReasonFn removed_reason, uint32_t timeout_ms,
                                FenceCompletedFn completed) {
    return WaitFenceSlicedWithInterval(context, wait_slice, removed_reason, timeout_ms,
                                       kFenceWaitSliceMs, completed);
}

FenceWaitReport WaitResidencyHeartbeat(void* context, FenceWaitSliceFn wait_slice,
                                       FenceRemovedReasonFn removed_reason,
                                       uint32_t timeout_ms, FenceCompletedFn completed) {
    if (!ResidencyHeartbeatEnabled()) {
        return WaitFenceSliced(context, wait_slice, removed_reason, timeout_ms, completed);
    }
    FenceWaitReport report = WaitFenceSlicedWithInterval(
        context, wait_slice, removed_reason, timeout_ms, ResidencyHeartbeatMs(), completed);
    if (report.outcome == FenceWaitOutcome::Timeout) {
        report.outcome = FenceWaitOutcome::HeartbeatTimeout;
    }
    return report;
}

std::string FenceWaitSummaryLine(const FenceWaitReport& report, uint32_t timeout_ms) {
    char line[192] = {};
    std::snprintf(line, sizeof(line),
                  "wait outcome=%s slices=%u waited_ms=%u budget_ms=%u removed=0x%08x",
                  FenceWaitOutcomeName(report.outcome), report.slices, report.waited_ms,
                  timeout_ms, static_cast<unsigned>(report.removed_reason));
    return std::string(line);
}

uint64_t FenceWaitInvalidValueCount() noexcept {
    return g_fence_invalid_value_count.load(std::memory_order_relaxed);
}

void ResetFenceWaitInvalidValueCount() noexcept {
    g_fence_invalid_value_count.store(0, std::memory_order_relaxed);
}

std::string FenceWaitInvalidValueReportLine(const FenceWaitReport& report,
                                            uint32_t timeout_ms) {
    return FenceWaitSummaryLine(report, timeout_ms) +
           " invalid_value_count=" +
           std::to_string(g_fence_invalid_value_count.load(std::memory_order_relaxed));
}

namespace {

void LogResidencyWaitSummary(const FenceWaitReport& report, uint32_t timeout_ms) {
    static std::atomic<uint32_t> emitted{0};
    if (emitted.fetch_add(1, std::memory_order_relaxed) >= kResidencyLogLineCap) {
        return;
    }
    const std::string line = FenceWaitSummaryLine(report, timeout_ms);
    std::fprintf(stderr, "[Blackwall][residency] %s\n", line.c_str());
}

}  // namespace

#if defined(_WIN32)

namespace {

struct GpuFenceContext {
    ID3D12Device* device;
    ID3D12Fence* fence;
    HANDLE event;
    uint64_t awaited;
};

FenceSliceResult WaitSliceOnEvent(void* context, uint32_t slice_ms) {
    auto* state = static_cast<GpuFenceContext*>(context);
    const DWORD result = WaitForSingleObject(state->event, slice_ms);
    if (result == WAIT_OBJECT_0) {
        // The event can carry a signal that belongs to an earlier arming of
        // the same event. Only the fence's own completed value answers for
        // this wait: a value still below the awaited one is not completion.
        return ClassifyFenceCompletedValue(state->fence->GetCompletedValue(),
                                           state->awaited) == FenceCompletedState::Reached
                   ? FenceSliceResult::Signalled
                   : FenceSliceResult::Timeout;
    }
    if (result == WAIT_TIMEOUT) return FenceSliceResult::Timeout;
    // WAIT_FAILED, WAIT_ABANDONED and anything else the wait object reports:
    // the slice could not be served, fail fast instead of burning the bound.
    return FenceSliceResult::Failed;
}

int32_t FenceDeviceRemovedReason(void* context) {
    auto* state = static_cast<GpuFenceContext*>(context);
    const HRESULT reason = state->device->GetDeviceRemovedReason();
    return SUCCEEDED(reason) ? 0 : static_cast<int32_t>(reason);
}

FenceCompletedState CompletedFenceState(void* context) {
    auto* state = static_cast<GpuFenceContext*>(context);
    return ClassifyFenceCompletedValue(state->fence->GetCompletedValue(), state->awaited);
}

FenceCompletedState ArmedCompletedFenceState(void* context) {
    auto* state = static_cast<GpuFenceContext*>(context);
    const FenceCompletedState state_read =
        ClassifyFenceCompletedValue(state->fence->GetCompletedValue(), state->awaited);
    // Once the completion event is armed, completion is answered by the event
    // wait, which consumes the auto-reset signal. Settling on Reached here
    // would return with the armed event still signalled, and the next wait
    // would read that leftover signal as its own completion. Only the
    // all-ones value settles the wait from the probe, because no submission
    // will ever signal the event for it.
    return state_read == FenceCompletedState::Invalid ? FenceCompletedState::Invalid
                                                      : FenceCompletedState::Pending;
}

}  // namespace

FenceWaitReport WaitGpuFenceSliced(void* device_ptr, void* fence_ptr, uint64_t value,
                                   void* event) {
    auto* device = static_cast<ID3D12Device*>(device_ptr);
    auto* fence = static_cast<ID3D12Fence*>(fence_ptr);
    FenceWaitReport report;
    report.outcome = FenceWaitOutcome::WaitFailed;
    if (!device || !fence || !event) return report;
    const uint32_t timeout_ms = FenceWaitTimeoutMs();
    const bool heartbeat = ResidencyHeartbeatEnabled();
    GpuFenceContext context{device, fence, static_cast<HANDLE>(event), value};
    // The fence is read once before the completion event is armed. The
    // all-ones completed value is the invalid-value outcome: the wait answers
    // it at once, with nothing waited and the event never armed, because no
    // submission will ever signal it. A value already reached is Signalled
    // the same way, and the event is armed only for a pending value.
    if (ClassifyFenceCompletedValue(fence->GetCompletedValue(), value) !=
        FenceCompletedState::Pending) {
        return WaitResidencyHeartbeat(&context, &WaitSliceOnEvent, &FenceDeviceRemovedReason,
                                      timeout_ms, &CompletedFenceState);
    }
    // The helper owns the arming, and arms exactly once. A second
    // `SetEventOnCompletion` for a value the fence has already reached sets
    // the event at once, and an auto-reset event nobody waits on afterwards
    // stays signalled - the next frame's wait would then return before that
    // frame's GPU work has run, which is the bug this single call avoids.
    // A signal left over from an earlier arming of the same event is cleared
    // before arming, so it cannot be read as this wait's completion either.
    HANDLE completion_event = static_cast<HANDLE>(event);
    ResetEvent(completion_event);
    if (FAILED(fence->SetEventOnCompletion(value, completion_event))) {
        return report;
    }
    const FenceWaitReport wait_report =
        WaitResidencyHeartbeat(&context, &WaitSliceOnEvent, &FenceDeviceRemovedReason,
                               timeout_ms, &ArmedCompletedFenceState);
    // The wait leaves the event clear for the next wait, whether it ended on
    // the event, on the probe or on the bound.
    ResetEvent(completion_event);
    if (heartbeat &&
        (FenceWaitTimedOut(wait_report.outcome) ||
         wait_report.outcome == FenceWaitOutcome::DeviceRemoved)) {
        LogResidencyWaitSummary(wait_report, timeout_ms);
    }
    return wait_report;
}

#endif  // defined(_WIN32)

}  // namespace blackwall::gpu
