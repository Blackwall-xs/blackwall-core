// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Exclusive-fullscreen recovery for the present path.
//
// A swap chain can lose an exclusive-fullscreen session to a mode change, an
// alt-tab or another application taking the output. Present then fails with an
// HRESULT that is not a device loss: the chain is still alive, it just has to
// leave fullscreen and present again. Classifying the HRESULT keeps that policy
// pure, so a unit test pins which failures recover and which are left alone.

#include <cstdint>

namespace blackwall::gpu {

enum class PresentRecovery {
    // Not a recoverable present failure: count the frame as refused.
    kNone,
    // A mode change is still in progress; present again after a short pause.
    kRetryPresent,
    // The exclusive-fullscreen session was lost or is unavailable; leave
    // fullscreen and present again.
    kLeaveExclusiveAndRetry,
};

// How many times the present path retries a recoverable failure before it
// gives up on the frame.
inline constexpr int kPresentRecoveryRetries = 3;

// The recovery action for a failed Present HRESULT.
PresentRecovery PresentRecoveryForHresult(int32_t hr);

// Stable name for tracing.
const char* PresentRecoveryName(PresentRecovery action);

}  // namespace blackwall::gpu
