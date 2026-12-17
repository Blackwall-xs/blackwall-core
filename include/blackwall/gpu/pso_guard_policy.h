// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #525 - the compiler guard's resolved policy for one run.
//
// The guard itself (pso_seh_guard.h) is plain C and knows only the raw switch
// value. This header is the C++ half the shim calls: it resolves the switch
// against the adapter the run is actually on and names the vendor in the log
// line. Both functions are pure, so a test can pin the resolved default for
// (AMD, hardware), (AMD, WARP) and non-AMD without a device.

#include <cstdint>

#include "blackwall/gpu/adapter_vendor.h"

namespace blackwall::gpu {

struct PsoCompilerGuardPolicy {
    AdapterVendorClass vendor = AdapterVendorClass::kUnknown;
    // 1 when the guard wraps the driver Create*PipelineState call.
    int32_t enabled = 1;
    int32_t from_environment = 0;
    int32_t unparseable = 0;
};

// The switch resolved against a known vendor class. Unset, empty, `auto` and an
// unparseable value are on for every vendor; `off` and the other false words
// turn the guard off for the run.
PsoCompilerGuardPolicy ResolvePsoCompilerGuardPolicy(AdapterVendorClass vendor,
                                                      const char* raw_value);

// The per-run resolution: the active adapter class for `prefer_warp` (the same
// value the DXIL pass-through policy resolves at device creation) and the
// published switch value.
PsoCompilerGuardPolicy ResolvePsoCompilerGuardForRun(bool prefer_warp, const char* raw_value);

}  // namespace blackwall::gpu
