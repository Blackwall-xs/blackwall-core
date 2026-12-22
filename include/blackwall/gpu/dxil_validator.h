// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/gpu/adapter_vendor.h"

namespace blackwall::dxil {

/// Result of validating a DXBC container with the system dxil.dll.
struct DxilValidationResult {
    /// True when dxil.dll was found and an IDxcValidator was created.
    bool available = false;
    /// True when validation succeeded (container is valid DXIL).
    bool passed = false;
    /// True when the IDxcValidator::Validate call itself failed (a negative
    /// HRESULT or no operation result came back) instead of answering for the
    /// container.  That is the tool failing, not the container being refused:
    /// a module this happened to carries no verdict, so a caller that drops
    /// stages on `!passed` alone would drop a module nobody has judged.
    bool call_failed = false;
    /// The HRESULT the failed Validate call returned, when `call_failed`.
    uint32_t call_hr = 0;
    /// On failure: the validator error text, or the DLL load failure reason.
    std::string error;
    /// The path dxil.dll was loaded from (empty when using default search).
    std::string dll_path;
};

/// Validates a full DXBC container (must contain a DXIL part) using the
/// system dxil.dll (IDxcValidator). The container is copied internally so
/// the caller's data is not modified. Returns a result indicating whether
/// the DLL was available and whether validation passed. Issue #1016: the loaded
/// dxil.dll module and its IDxcValidator are cached across calls, so the Kits
/// scan and the load happen once per process instead of once per shader, and
/// concurrent calls are serialised on the one cached validator.
DxilValidationResult ValidateDxbcContainer(const std::vector<uint8_t>& container);

/// Issue #1016: releases the cached dxil.dll module and its validator, and
/// forgets the resolved path so the next validation resolves and loads again.
/// Validator interfaces are released before the module they came from is
/// unloaded. A no-op on platforms without the Windows validator.
void UnloadDxilValidator() noexcept;

/// Resolves the dxil.dll path that ValidateDxbcContainer would use:
/// env BLACKWALL_DXIL if set, else the newest Windows Kits
/// bin\<version>\x64\dxil.dll. Empty when relying on the DLL search path.
std::string FindDxilDllPath();

/// i378: what a run does with a module whose Validate call failed.  The i339
/// behaviour - pass such a module through on this AMD host - is right here but
/// was unconditional, and a machine on the other side of the vendor line had
/// no way to force either side without a rebuild.  The switch is one
/// environment variable, `BLACKWALL_DXIL_PASSTHROUGH`, with three states:
///
///  - `auto` (the default when the variable is unset, empty or unparseable):
///   pass through when the active adapter is AMD (vendor id 0x1002), refuse
///   on every other vendor.  Unknown or no adapter resolves to strict.
///  - `on`: pass through whatever the vendor is.
///  - `off`: refuse whatever the vendor is.
///
/// The states are case-insensitive.  An unparseable value behaves like auto
/// and is reported so the run can say a typo did not silently change it.
/// This function is the only place the variable is read: the shim's decision
/// site and the validator both ask it, so every combination of state and
/// vendor is testable without a device.
inline constexpr const char* kDxilPassthroughEnv = "BLACKWALL_DXIL_PASSTHROUGH";

/// The behaviour a resolved policy names.
enum class DxilPassthroughPolicy : uint8_t {
    kRefuse = 0,       // a failed Validate call is treated as a refusal
    kPassThrough = 1,  // a failed Validate call passes the module through
};

/// "pass-through" or "refuse", as a log line wants it.
const char* DxilPassthroughPolicyName(DxilPassthroughPolicy policy) noexcept;

/// One resolved decision.  `from_environment` is true when the variable named
/// a state explicitly (`on` or `off`); `unparseable` is true when the value
/// was garbage, in which case the behaviour is auto's and the caller logs a
/// warning.  Both false is a plain auto resolution.
struct DxilPassthroughDecision {
    DxilPassthroughPolicy policy = DxilPassthroughPolicy::kRefuse;
    bool from_environment = false;
    bool unparseable = false;
};

/// The policy decision, pure: the vendor class of the active adapter and the
/// variable's raw value in, the behaviour out.  No environment read, no
/// logging, no caching - the caller owns all three, which is what keeps the
/// parser side-effect free.
DxilPassthroughDecision ResolveDxilPassthrough(gpu::AdapterVendorClass vendor,
                                               const char* env_value) noexcept;

/// i378: the four ways a module can leave the validator call, as the shim's
/// counters see them.  A judged refusal and a call failure stay apart (i339);
/// a call failure now also splits on the policy, so a refusal caused by the
/// switch is counted in its own bucket and never folded into the judged
/// refusals.
enum class DxilModuleOutcome : uint8_t {
    kValidated = 0,             // dxil.dll judged the module and passed it
    kJudgedRefusal = 1,         // dxil.dll judged the module and refused it
    kCallFailedPassthrough = 2, // the call failed; the policy passes it through
    kCallFailedRefused = 3,     // the call failed; the policy refuses it
    kUnavailable = 4,           // no validator answered; the module is unjudged
};

/// The outcome class of one validation result under one policy.  Pure, so a
/// test can state the counter split without a device or a dxil.dll.
DxilModuleOutcome ClassifyDxilOutcome(const DxilValidationResult& result,
                                      DxilPassthroughPolicy policy) noexcept;

// ---------------------------------------------------------------------------
// #356: the runtime path does not validate.  Every caller that used to load
// dxil.dll on the shim's own path (the cache-desc shader-binding path, the
// indirect clamp and BVH sanitize programs, the VS-PS module repair) asks this
// switch first.  It defaults off: the batch (dxil_batch.h) is the only place
// the validator runs, and the runtime contract is the container hash
// BuildDxbcContainer already writes into the header.
//
// `BLACKWALL_DXIL_VALIDATE` is the explicit debug switch that puts the
// in-process verdict back for one boot while an emitter defect is studied:
//  - unset, empty, or any value that is not one of the words below: off.
//  - `on`, `1`, `true`, `yes`: on.
//  - `off`, `0`, `false`, `no`: off, stated by the run so a boot trace says
//    which side it took.
// An unparseable value behaves like off (the default) and is reported, so a
// typo cannot silently put the validator back on the hot path.
// ---------------------------------------------------------------------------
inline constexpr const char* kRuntimeValidateEnv = "BLACKWALL_DXIL_VALIDATE";

/// The switch's decision for one raw variable value.  Pure: no environment
/// read, so a test states every spelling without touching the process's own.
/// `unparseable` is true when the value is set and is none of the words above.
struct RuntimeValidateDecision {
    bool enabled = false;
    bool unparseable = false;
};

RuntimeValidateDecision ResolveRuntimeDxilValidation(const char* env_value) noexcept;

/// Whether this run validates on the runtime path, read from the environment
/// once per process.  False by default.
bool RuntimeDxilValidationEnabled() noexcept;

}  // namespace blackwall::dxil
