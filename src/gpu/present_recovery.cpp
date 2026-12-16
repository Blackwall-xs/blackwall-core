// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/present_recovery.h"

namespace blackwall::gpu {

namespace {

// DXGI status codes as HRESULT bit patterns, named here so the classifier does
// not depend on a host header being present for every platform this library
// builds on.
constexpr int32_t kDxgiErrorNotCurrentlyAvailable = static_cast<int32_t>(0x887A0022u);
constexpr int32_t kDxgiErrorModeChangeInProgress = static_cast<int32_t>(0x887A0025u);
constexpr int32_t kDxgiErrorAccessLost = static_cast<int32_t>(0x887A0026u);

}  // namespace

PresentRecovery PresentRecoveryForHresult(int32_t hr) {
    switch (hr) {
        case kDxgiErrorAccessLost:
        case kDxgiErrorNotCurrentlyAvailable:
            return PresentRecovery::kLeaveExclusiveAndRetry;
        case kDxgiErrorModeChangeInProgress:
            return PresentRecovery::kRetryPresent;
        default:
            return PresentRecovery::kNone;
    }
}

const char* PresentRecoveryName(PresentRecovery action) {
    switch (action) {
        case PresentRecovery::kRetryPresent:
            return "retry-present";
        case PresentRecovery::kLeaveExclusiveAndRetry:
            return "leave-exclusive-and-retry";
        case PresentRecovery::kNone:
        default:
            return "none";
    }
}

}  // namespace blackwall::gpu
