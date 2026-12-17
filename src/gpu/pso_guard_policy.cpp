// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #525 - the compiler guard's resolved policy for one run. The switch
// parsing lives in the plain-C guard; this file joins it to the adapter the run
// is actually on.

#include "blackwall/gpu/pso_guard_policy.h"

#include "blackwall/gpu/pso_seh_guard.h"

namespace blackwall::gpu {

PsoCompilerGuardPolicy ResolvePsoCompilerGuardPolicy(AdapterVendorClass vendor,
                                                      const char* raw_value) {
    const BwPsoGuardPolicy parsed = BwPsoGuardPolicyFromValue(raw_value);
    PsoCompilerGuardPolicy policy;
    policy.vendor = vendor;
    policy.enabled = parsed.enabled;
    policy.from_environment = parsed.from_environment;
    policy.unparseable = parsed.unparseable;
    return policy;
}

PsoCompilerGuardPolicy ResolvePsoCompilerGuardForRun(bool prefer_warp, const char* raw_value) {
    // `prefer_warp` is the run's own value, the same one the i378 DXIL
    // pass-through policy used at device creation, so a WARP run on an AMD host
    // probes the WARP adapter it actually draws on.
    return ResolvePsoCompilerGuardPolicy(ActiveAdapterVendorClass(prefer_warp), raw_value);
}

}  // namespace blackwall::gpu
