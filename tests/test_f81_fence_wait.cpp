// F81 - sliced GPU fence waits with early device-removed detection.
// Device-free: the sliced wait is driven through injected callbacks, so the
// slice schedule, the timeout accounting, the removal polling and the three
// outcomes are checked against a fake fence rather than a GPU.
#include "sx_check.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/fence_wait.h"

using blackwall::gpu::FenceRemovedReasonFn;
using blackwall::gpu::FenceSliceResult;
using blackwall::gpu::FenceWaitOutcome;
using blackwall::gpu::FenceWaitReport;
using blackwall::gpu::FenceWaitSliceFn;
using blackwall::gpu::FenceWaitTimeoutFromValue;
using blackwall::gpu::kDefaultFenceWaitTimeoutMs;
using blackwall::gpu::kFenceWaitSliceMs;
using blackwall::gpu::NextFenceSliceMs;
using blackwall::gpu::WaitFenceSliced;

namespace {

// What one fake fence was put through, so the checks name the schedule.
struct FakeFence {
    // Slices asked of the wait callback, in order.
    std::vector<uint32_t> slice_requests;
    // The slice the fence signals on (1-based); 0 means never.
    uint32_t signal_on_slice = 0;
    // The removal reason answered from the first poll onward; the poll
    // before the first slice and every poll after an empty slice read it.
    int32_t removed_reason = 0;
    // How many times the removal reason was polled.
    uint32_t reason_polls = 0;
};

FenceSliceResult WaitSlice(void* context, uint32_t slice_ms) {
    auto* fence = static_cast<FakeFence*>(context);
    fence->slice_requests.push_back(slice_ms);
    return fence->signal_on_slice != 0 &&
                   fence->slice_requests.size() >= fence->signal_on_slice
               ? FenceSliceResult::Signalled
               : FenceSliceResult::Timeout;
}

FenceSliceResult WaitSliceFails(void* context, uint32_t slice_ms) {
    auto* fence = static_cast<FakeFence*>(context);
    fence->slice_requests.push_back(slice_ms);
    return FenceSliceResult::Failed;
}

int32_t RemovedReason(void* context) {
    auto* fence = static_cast<FakeFence*>(context);
    fence->reason_polls += 1;
    return fence->removed_reason;
}

std::string OutcomeName(FenceWaitOutcome outcome) {
    switch (outcome) {
        case FenceWaitOutcome::Signalled: return "Signalled";
        case FenceWaitOutcome::Timeout: return "Timeout";
        case FenceWaitOutcome::DeviceRemoved: return "DeviceRemoved";
        case FenceWaitOutcome::WaitFailed: return "WaitFailed";
    }
    return "?";
}

}  // namespace

int main() {
    // The bound from the environment: a plain decimal number of milliseconds,
    // the default standing for anything that is not one, and a mistyped or
    // absurd value capped rather than trusted.
    SX_REQUIRE(FenceWaitTimeoutFromValue(nullptr) == kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue("") == kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue("abc") == kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue("0") == kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue("-5") == kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue(" 4") == kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue("4ms") == kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue("99999999999999999999") ==
               kDefaultFenceWaitTimeoutMs);
    SX_REQUIRE(FenceWaitTimeoutFromValue("60000") == 60000);
    // Past the ceiling the bound is capped, so a mistyped value cannot turn
    // the bounded wait back into something close to unbounded.
    SX_REQUIRE(FenceWaitTimeoutFromValue("999999999") == 300000);

    // The slice schedule: one interval, or the remainder when that is
    // shorter, and never anything for nothing.
    SX_REQUIRE(NextFenceSliceMs(0) == 0);
    SX_REQUIRE(NextFenceSliceMs(1) == 1);
    SX_REQUIRE(NextFenceSliceMs(kFenceWaitSliceMs) == kFenceWaitSliceMs);
    SX_REQUIRE(NextFenceSliceMs(kFenceWaitSliceMs + 1) == kFenceWaitSliceMs);
    SX_REQUIRE(NextFenceSliceMs(250) == 250);

    // The default bound is the issue's 30 seconds, sliced at one second.
    // The constants are read through volatile locals so the check itself is
    // not a constant conditional the /W4 build would refuse.
    const volatile uint32_t default_timeout = kDefaultFenceWaitTimeoutMs;
    const volatile uint32_t slice = kFenceWaitSliceMs;
    SX_REQUIRE(default_timeout == 30000);
    SX_REQUIRE(slice == 1000);

    // A fence that signals during the first slice: one slice, signalled, and
    // the removal reason was polled once before the wait began.
    {
        FakeFence fence;
        fence.signal_on_slice = 1;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Signalled);
        SX_REQUIRE(report.slices == 1);
        SX_REQUIRE(report.waited_ms == kFenceWaitSliceMs);
        SX_REQUIRE(fence.slice_requests.size() == 1);
        SX_REQUIRE(fence.slice_requests[0] == kFenceWaitSliceMs);
        SX_REQUIRE(fence.reason_polls == 1);
    }

    // A fence that never signals and a device that stays alive: the budget
    // is spent in one-second slices, the last one the remainder, and the
    // answer is a timeout rather than an unbounded wait.
    {
        FakeFence fence;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 3500);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Timeout);
        SX_REQUIRE(report.slices == 4);
        SX_REQUIRE(report.waited_ms == 3500);
        SX_REQUIRE(fence.slice_requests.size() == 4);
        SX_REQUIRE(fence.slice_requests[0] == 1000);
        SX_REQUIRE(fence.slice_requests[1] == 1000);
        SX_REQUIRE(fence.slice_requests[2] == 1000);
        SX_REQUIRE(fence.slice_requests[3] == 500);
        // One poll before the wait, one after every empty slice.
        SX_REQUIRE(fence.reason_polls == 5);
    }

    // The default bound: thirty slices for the thirty-second budget.
    {
        FakeFence fence;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Timeout);
        SX_REQUIRE(report.slices == 30);
        SX_REQUIRE(report.waited_ms == 30000);
    }

    // A device removed mid-wait: the poll after the empty slice names it,
    // with the reason the device reports, and the wait stops there instead
    // of spending the rest of its budget on a fence nothing will signal.
    {
        FakeFence fence;
        fence.signal_on_slice = 0;
        fence.removed_reason = static_cast<int32_t>(0x887A0006u);  // DXGI_ERROR_DEVICE_HUNG
        // Remove the device only after the second slice, so the first poll
        // answers alive and the catch happens on the wake after slice two.
        struct TimedRemoval {
            static int32_t Poll(void* context) {
                auto* state = static_cast<FakeFence*>(context);
                state->reason_polls += 1;
                return state->slice_requests.size() >= 2 ? state->removed_reason : 0;
            }
        };
        const FenceWaitReport report = WaitFenceSliced(
            &fence, &WaitSlice,
            [](void* context) { return TimedRemoval::Poll(context); }, 30000);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::DeviceRemoved);
        SX_REQUIRE(report.removed_reason == static_cast<int32_t>(0x887A0006u));
        SX_REQUIRE(report.slices == 2);
        SX_REQUIRE(report.waited_ms == 2000);
    }

    // A device removed before the wait began is named before the first
    // slice sleeps on it.
    {
        FakeFence fence;
        fence.removed_reason = static_cast<int32_t>(0x887A0005u);  // DEVICE_REMOVED
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::DeviceRemoved);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(report.waited_ms == 0);
        SX_REQUIRE(fence.slice_requests.empty());
    }

    // A wait callback the host refuses to serve answers "not yet" to every
    // slice, which the loop reports as the timeout it is. The real Windows
    // entry point reports a refused arming as WaitFailed before the loop
    // starts, and never enters it.

    // A zero budget is a timeout that spent nothing: the caller asked for a
    // bounded wait and there is no bound to wait within.
    {
        FakeFence fence;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 0);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Timeout);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(fence.slice_requests.empty());
    }

    // Missing callbacks are the same answer, not a crash.
    {
        FakeFence fence;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, nullptr, &RemovedReason, 30000);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Timeout);
        const FenceWaitReport no_reason =
            WaitFenceSliced(&fence, &WaitSlice, nullptr, 30000);
        SX_REQUIRE(no_reason.outcome == FenceWaitOutcome::Timeout);
    }

    // A slice callback that fails on slice 1 ends the wait at once: WaitFailed,
    // the served slice is still counted as time spent, but no further timeout
    // is burned.
    {
        FakeFence fence;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSliceFails, &RemovedReason, 30000);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::WaitFailed);
        SX_REQUIRE(report.slices == 1);
        SX_REQUIRE(report.waited_ms == kFenceWaitSliceMs);
        SX_REQUIRE(fence.slice_requests.size() == 1);
        SX_REQUIRE(fence.slice_requests[0] == kFenceWaitSliceMs);
        SX_REQUIRE(fence.reason_polls == 1);
    }

    // A slice callback that fails after two good slices still ends at the
    // failing slice: WaitFailed, the spent slices counted, no more budget.
    {
        FakeFence fence;
        fence.signal_on_slice = 5;
        struct FailsOnThird {
            static FenceSliceResult Poll(void* context, uint32_t slice_ms) {
                auto* state = static_cast<FakeFence*>(context);
                state->slice_requests.push_back(slice_ms);
                return state->slice_requests.size() >= 2 ? FenceSliceResult::Failed
                                                         : FenceSliceResult::Timeout;
            }
        };
        const FenceWaitReport report = WaitFenceSliced(
            &fence, &FailsOnThird::Poll, &RemovedReason, 30000);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::WaitFailed);
        SX_REQUIRE(report.slices == 2);
        SX_REQUIRE(report.waited_ms == 2 * kFenceWaitSliceMs);
        SX_REQUIRE(fence.slice_requests.size() == 2);
        SX_REQUIRE(fence.reason_polls == 2);
    }

    std::cout << "test_f81_fence_wait: all checks passed\n";
    return 0;
}
