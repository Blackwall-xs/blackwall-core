// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/fence_wait.h"

#include <cerrno>
#include <cstdlib>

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

}  // namespace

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

FenceWaitReport WaitFenceSliced(void* context, FenceWaitSliceFn wait_slice,
                                FenceRemovedReasonFn removed_reason, uint32_t timeout_ms) {
    FenceWaitReport report;
    report.outcome = FenceWaitOutcome::Timeout;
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
    uint32_t remaining = timeout_ms;
    while (remaining > 0) {
        const uint32_t slice = NextFenceSliceMs(remaining);
        if (wait_slice(context, slice)) {
            report.outcome = FenceWaitOutcome::Signalled;
            report.waited_ms += slice;
            report.slices += 1;
            return report;
        }
        report.waited_ms += slice;
        report.slices += 1;
        remaining -= slice;
        report.removed_reason = removed_reason(context);
        if (report.removed_reason != 0) {
            report.outcome = FenceWaitOutcome::DeviceRemoved;
            return report;
        }
    }
    return report;
}

#if defined(_WIN32)

namespace {

struct GpuFenceContext {
    ID3D12Device* device;
    ID3D12Fence* fence;
    HANDLE event;
};

bool WaitSliceOnEvent(void* context, uint32_t slice_ms) {
    auto* state = static_cast<GpuFenceContext*>(context);
    return WaitForSingleObject(state->event, slice_ms) == WAIT_OBJECT_0;
}

int32_t FenceDeviceRemovedReason(void* context) {
    auto* state = static_cast<GpuFenceContext*>(context);
    const HRESULT reason = state->device->GetDeviceRemovedReason();
    return SUCCEEDED(reason) ? 0 : static_cast<int32_t>(reason);
}

}  // namespace

FenceWaitReport WaitGpuFenceSliced(void* device_ptr, void* fence_ptr, uint64_t value,
                                   void* event) {
    auto* device = static_cast<ID3D12Device*>(device_ptr);
    auto* fence = static_cast<ID3D12Fence*>(fence_ptr);
    FenceWaitReport report;
    report.outcome = FenceWaitOutcome::WaitFailed;
    if (!device || !fence || !event) return report;
    if (fence->GetCompletedValue() >= value) {
        report.outcome = FenceWaitOutcome::Signalled;
        return report;
    }
    // The helper owns the arming, and arms exactly once. A second
    // `SetEventOnCompletion` for a value the fence has already reached sets
    // the event at once, and an auto-reset event nobody waits on afterwards
    // stays signalled - the next frame's wait would then return before that
    // frame's GPU work has run, which is the bug this single call avoids.
    if (FAILED(fence->SetEventOnCompletion(value, static_cast<HANDLE>(event)))) {
        return report;
    }
    GpuFenceContext context{device, fence, static_cast<HANDLE>(event)};
    return WaitFenceSliced(&context, &WaitSliceOnEvent, &FenceDeviceRemovedReason,
                           FenceWaitTimeoutMs());
}

#endif  // defined(_WIN32)

}  // namespace blackwall::gpu
