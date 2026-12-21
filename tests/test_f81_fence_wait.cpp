// F81 - sliced GPU fence waits with early device-removed detection.
// Device-free: the sliced wait is driven through injected callbacks, so the
// slice schedule, the timeout accounting, the removal polling, the completed
// value checkpoints and the outcomes are checked against a fake fence rather
// than a GPU.
#include "sx_check.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#endif

#include "blackwall/gpu/fence_wait.h"

using blackwall::gpu::ClassifyFenceCompletedValue;
using blackwall::gpu::FenceCompletedState;
using blackwall::gpu::FenceRemovedReasonFn;
using blackwall::gpu::FenceSliceResult;
using blackwall::gpu::FenceWaitInvalidValueCount;
using blackwall::gpu::FenceWaitInvalidValueReportLine;
using blackwall::gpu::FenceWaitOutcome;
using blackwall::gpu::FenceWaitReport;
using blackwall::gpu::FenceWaitSliceFn;
using blackwall::gpu::FenceWaitTimeoutFromValue;
using blackwall::gpu::kDefaultFenceWaitTimeoutMs;
using blackwall::gpu::kFenceInvalidValue;
using blackwall::gpu::kFenceWaitSliceMs;
using blackwall::gpu::kMemoryWaitWord32;
using blackwall::gpu::kMemoryWaitWord64;
using blackwall::gpu::MemoryWaitOutcome;
using blackwall::gpu::MemoryWaitOutcomeName;
using blackwall::gpu::MemoryWaitStats;
using blackwall::gpu::MemoryWaitStatsSnapshot;
using blackwall::gpu::MemoryWaitTeardown;
using blackwall::gpu::NextFenceSliceMs;
using blackwall::gpu::NotifyMemoryValueWrite;
using blackwall::gpu::ResetFenceWaitInvalidValueCount;
using blackwall::gpu::WaitFenceSliced;
using blackwall::gpu::WaitOnMemoryValue;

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
    // Completed-value state the probe answers. A read takes the next entry
    // of `completed_states` while one is left, then `completed` forever.
    FenceCompletedState completed = FenceCompletedState::Pending;
    std::vector<FenceCompletedState> completed_states;
    // How many times the completed value was read through the probe.
    uint32_t completed_reads = 0;
};

FenceCompletedState CompletedProbe(void* context) {
    auto* fence = static_cast<FakeFence*>(context);
    const uint32_t read = fence->completed_reads;
    fence->completed_reads += 1;
    if (read < fence->completed_states.size()) return fence->completed_states[read];
    return fence->completed;
}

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
        case FenceWaitOutcome::HeartbeatTimeout: return "HeartbeatTimeout";
        case FenceWaitOutcome::DeviceRemoved: return "DeviceRemoved";
        case FenceWaitOutcome::InvalidValue: return "InvalidValue";
        case FenceWaitOutcome::WaitFailed: return "WaitFailed";
    }
    return "?";
}

#if defined(_WIN32)
// Captures what a wait writes to stderr, so the invalid-value report line can
// be checked as printed. Windows CRT descriptor only.
class StderrCapture {
public:
    explicit StderrCapture(const char* path) : path_(path) {
        std::fflush(stderr);
        saved_fd_ = _dup(_fileno(stderr));
        if (fopen_s(&file_, path_.c_str(), "w+") != 0) {
            file_ = nullptr;
        }
        if (file_ != nullptr) {
            _dup2(_fileno(file_), _fileno(stderr));
        }
    }

    ~StderrCapture() {
        if (saved_fd_ >= 0) {
            std::fflush(stderr);
            _dup2(saved_fd_, _fileno(stderr));
            _close(saved_fd_);
        }
        if (file_ != nullptr) {
            std::fclose(file_);
        }
        std::remove(path_.c_str());
    }

    StderrCapture(const StderrCapture&) = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    std::string Text() {
        std::fflush(stderr);
        if (file_ == nullptr) return {};
        std::fflush(file_);
        if (std::fseek(file_, 0, SEEK_SET) != 0) return {};
        std::string out;
        char buffer[256];
        size_t got = 0;
        while ((got = std::fread(buffer, 1, sizeof(buffer), file_)) > 0) {
            out.append(buffer, got);
        }
        return out;
    }

private:
    std::string path_;
    std::FILE* file_ = nullptr;
    int saved_fd_ = -1;
};
#endif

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

    // Issue #946: the all-ones completed value is the invalid-value outcome.
    // It is not completion and not a timeout, and it is spelled out in the
    // outcome name.
    const volatile uint64_t invalid_value = kFenceInvalidValue;
    SX_REQUIRE(invalid_value == ~static_cast<uint64_t>(0));
    SX_REQUIRE(ClassifyFenceCompletedValue(kFenceInvalidValue, 0) ==
               FenceCompletedState::Invalid);
    SX_REQUIRE(ClassifyFenceCompletedValue(kFenceInvalidValue, 1) ==
               FenceCompletedState::Invalid);
    SX_REQUIRE(ClassifyFenceCompletedValue(kFenceInvalidValue, kFenceInvalidValue) ==
               FenceCompletedState::Invalid);
    SX_REQUIRE(ClassifyFenceCompletedValue(4, 5) == FenceCompletedState::Pending);
    SX_REQUIRE(ClassifyFenceCompletedValue(5, 5) == FenceCompletedState::Reached);
    SX_REQUIRE(ClassifyFenceCompletedValue(6, 5) == FenceCompletedState::Reached);
    SX_REQUIRE(std::strcmp(blackwall::gpu::FenceWaitOutcomeName(FenceWaitOutcome::InvalidValue),
                           "invalid_value") == 0);
    SX_REQUIRE(!blackwall::gpu::FenceWaitTimedOut(FenceWaitOutcome::InvalidValue));

    // An all-ones completed value answers InvalidValue at once: no slice is
    // asked for, no time is counted, the removal reason is not polled, and
    // the wait is counted and named in one report line.
    {
        ResetFenceWaitInvalidValueCount();
        FakeFence fence;
        fence.completed = FenceCompletedState::Invalid;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000, &CompletedProbe);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::InvalidValue);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(report.waited_ms == 0);
        SX_REQUIRE(report.removed_reason == 0);
        SX_REQUIRE(fence.slice_requests.empty());
        SX_REQUIRE(fence.reason_polls == 0);
        SX_REQUIRE(fence.completed_reads == 1);
        SX_REQUIRE(FenceWaitInvalidValueCount() == 1);
        const std::string line = FenceWaitInvalidValueReportLine(report, 30000);
        SX_REQUIRE(line.find("outcome=invalid_value") != std::string::npos);
        SX_REQUIRE(line.find("slices=0") != std::string::npos);
        SX_REQUIRE(line.find("waited_ms=0") != std::string::npos);
        SX_REQUIRE(line.find("invalid_value_count=1") != std::string::npos);
    }

    // The invalid-value reading is answered even when there is no way to
    // slice or no budget to wait within: the fence already said everything.
    {
        ResetFenceWaitInvalidValueCount();
        FakeFence fence;
        fence.completed = FenceCompletedState::Invalid;
        const FenceWaitReport no_callbacks =
            WaitFenceSliced(&fence, nullptr, nullptr, 30000, &CompletedProbe);
        SX_REQUIRE(no_callbacks.outcome == FenceWaitOutcome::InvalidValue);
        SX_REQUIRE(no_callbacks.slices == 0);
        SX_REQUIRE(no_callbacks.waited_ms == 0);
        const FenceWaitReport zero_budget =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 0, &CompletedProbe);
        SX_REQUIRE(zero_budget.outcome == FenceWaitOutcome::InvalidValue);
        SX_REQUIRE(zero_budget.waited_ms == 0);
        SX_REQUIRE(fence.slice_requests.empty());
        SX_REQUIRE(FenceWaitInvalidValueCount() == 2);
    }

    // A completed value still returns complete, with nothing waited and no
    // slice asked for.
    {
        FakeFence fence;
        fence.completed = FenceCompletedState::Reached;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000, &CompletedProbe);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Signalled);
        SX_REQUIRE(report.slices == 0);
        SX_REQUIRE(report.waited_ms == 0);
        SX_REQUIRE(fence.slice_requests.empty());
        SX_REQUIRE(fence.reason_polls == 0);
        SX_REQUIRE(fence.completed_reads == 1);
    }

    // A pending value still slices: the probe is read once before the first
    // slice and once after every empty slice, and a fence that signals on the
    // second slice ends there as before.
    {
        FakeFence fence;
        fence.completed = FenceCompletedState::Pending;
        fence.signal_on_slice = 2;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000, &CompletedProbe);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Signalled);
        SX_REQUIRE(report.slices == 2);
        SX_REQUIRE(report.waited_ms == 2 * kFenceWaitSliceMs);
        SX_REQUIRE(fence.slice_requests.size() == 2);
        SX_REQUIRE(fence.completed_reads == 2);
    }

    // The all-ones value read after an empty slice ends the wait on that wake:
    // InvalidValue, the spent slice counted, nothing beyond it asked for.
    {
        ResetFenceWaitInvalidValueCount();
        FakeFence fence;
        fence.completed_states = {FenceCompletedState::Pending, FenceCompletedState::Invalid};
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000, &CompletedProbe);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::InvalidValue);
        SX_REQUIRE(report.slices == 1);
        SX_REQUIRE(report.waited_ms == kFenceWaitSliceMs);
        SX_REQUIRE(fence.slice_requests.size() == 1);
        SX_REQUIRE(fence.completed_reads == 2);
        SX_REQUIRE(FenceWaitInvalidValueCount() == 1);
    }

    // A value that reaches the awaited value between slices answers Signalled
    // on that wake, with the spent slice counted.
    {
        FakeFence fence;
        fence.completed_states = {FenceCompletedState::Pending, FenceCompletedState::Reached};
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000, &CompletedProbe);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::Signalled);
        SX_REQUIRE(report.slices == 1);
        SX_REQUIRE(report.waited_ms == kFenceWaitSliceMs);
        SX_REQUIRE(fence.slice_requests.size() == 1);
    }

    // A device removed mid-wait is still named DeviceRemoved with its reason,
    // the removal poll standing ahead of the completed-value read on a wake.
    {
        FakeFence fence;
        fence.removed_reason = static_cast<int32_t>(0x887A0006u);
        fence.completed = FenceCompletedState::Invalid;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000, &CompletedProbe);
        // The pre-wait completed read answers first on an all-ones value.
        SX_REQUIRE(report.outcome == FenceWaitOutcome::InvalidValue);
        ResetFenceWaitInvalidValueCount();
        FakeFence awake;
        awake.completed_states = {FenceCompletedState::Pending};
        awake.removed_reason = static_cast<int32_t>(0x887A0005u);
        struct RemovedAfterFirstSlice {
            static int32_t Poll(void* context) {
                auto* state = static_cast<FakeFence*>(context);
                state->reason_polls += 1;
                return state->slice_requests.empty() ? 0 : state->removed_reason;
            }
        };
        const FenceWaitReport removed =
            WaitFenceSliced(&awake, &WaitSlice, &RemovedAfterFirstSlice::Poll, 30000,
                            &CompletedProbe);
        SX_REQUIRE(removed.outcome == FenceWaitOutcome::DeviceRemoved);
        SX_REQUIRE(removed.removed_reason == static_cast<int32_t>(0x887A0005u));
        SX_REQUIRE(removed.slices == 1);
        SX_REQUIRE(FenceWaitInvalidValueCount() == 0);
    }

#if defined(_WIN32)
    // The report line is printed to stderr with the outcome name and the
    // running invalid-value count.
    {
        ResetFenceWaitInvalidValueCount();
        StderrCapture capture("test_f81_fence_wait_stderr.tmp");
        FakeFence fence;
        fence.completed = FenceCompletedState::Invalid;
        const FenceWaitReport report =
            WaitFenceSliced(&fence, &WaitSlice, &RemovedReason, 30000, &CompletedProbe);
        SX_REQUIRE(report.outcome == FenceWaitOutcome::InvalidValue);
        const std::string text = capture.Text();
        SX_REQUIRE(text.find("[Blackwall][fence] ") != std::string::npos);
        SX_REQUIRE(text.find("outcome=invalid_value") != std::string::npos);
        SX_REQUIRE(text.find("invalid_value_count=1") != std::string::npos);
    }
#endif

    // Memory-value wait watcher: a value written completes the wait and
    // increments `completed`, with no watcher thread until a wait registers.
    {
        MemoryWaitTeardown();
        // Already-set: value present at registration answers at once.
        alignas(8) uint32_t cell7 = 7;
        const MemoryWaitStats before_already = MemoryWaitStatsSnapshot();
        const MemoryWaitOutcome already = WaitOnMemoryValue(&cell7, 7, kMemoryWaitWord32, 200);
        SX_REQUIRE(already == MemoryWaitOutcome::AlreadySet);
        SX_REQUIRE(std::strcmp(MemoryWaitOutcomeName(already), "already_set") == 0);
        const MemoryWaitStats before = MemoryWaitStatsSnapshot();
        SX_REQUIRE(before.already_set >= before_already.already_set + 1);
        // Watcher-not-shown check: the already-set fast path registers no wait,
        // so no watcher thread is created; `watcher_created` only moves once a
        // real wait registers.
        SX_REQUIRE(before.watcher_created == before_already.watcher_created);
        // A value written by another thread completes the waiter.
        alignas(8) uint32_t cell_write = 0;
        std::thread writer([&cell_write]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            cell_write = 42;
            NotifyMemoryValueWrite(&cell_write);
        });
        const MemoryWaitOutcome written =
            WaitOnMemoryValue(&cell_write, 42, kMemoryWaitWord32, 1000);
        writer.join();
        SX_REQUIRE(written == MemoryWaitOutcome::Completed);
        const MemoryWaitStats after = MemoryWaitStatsSnapshot();
        SX_REQUIRE(after.completed >= before.completed + 1);
        SX_REQUIRE(after.watcher_created >= 1);
        SX_REQUIRE(std::strcmp(MemoryWaitOutcomeName(written), "completed") == 0);
        MemoryWaitTeardown();
    }

    // Memory-value wait watcher: timeout completes and increments `timed_out`.
    {
        MemoryWaitTeardown();
        alignas(8) uint32_t cell = 0;
        const MemoryWaitOutcome timed =
            WaitOnMemoryValue(&cell, 99, kMemoryWaitWord32, 80);
        SX_REQUIRE(timed == MemoryWaitOutcome::TimedOut);
        const MemoryWaitStats stats = MemoryWaitStatsSnapshot();
        SX_REQUIRE(stats.timed_out >= 1);
        MemoryWaitTeardown();
    }

    // Memory-value wait watcher: already-set returns at once and increments
    // `already_set` without spawning a watcher thread.
    {
        MemoryWaitTeardown();
        alignas(8) uint64_t cell64 = 0xdeadbeefu;
        const MemoryWaitStats before = MemoryWaitStatsSnapshot();
        const MemoryWaitOutcome already =
            WaitOnMemoryValue(&cell64, 0xdeadbeefu, kMemoryWaitWord64, 1000);
        SX_REQUIRE(already == MemoryWaitOutcome::AlreadySet);
        const MemoryWaitStats stats = MemoryWaitStatsSnapshot();
        SX_REQUIRE(stats.already_set >= before.already_set + 1);
        SX_REQUIRE(stats.watcher_created == before.watcher_created);
        MemoryWaitTeardown();
    }

    // Memory-value wait watcher: with nothing waited on, teardown starts no
    // watcher thread (`watcher_created` does not move) and `active_waiters`
    // stays 0.
    {
        MemoryWaitTeardown();
        const MemoryWaitStats before = MemoryWaitStatsSnapshot();
        MemoryWaitTeardown();
        const MemoryWaitStats empty = MemoryWaitStatsSnapshot();
        // With nothing waited on, teardown leaves no active waiter and starts
        // no watcher thread of its own.
        SX_REQUIRE(empty.active_waiters == 0);
        SX_REQUIRE(empty.watcher_created == before.watcher_created);
        MemoryWaitTeardown();
    }

    std::cout << "test_f81_fence_wait: all checks passed\n";
    return 0;
}
