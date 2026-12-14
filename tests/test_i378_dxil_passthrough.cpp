// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// i378 - the DXIL pass-through decision as a documented three-state switch,
// with the policy as a pure function over the vendor class and the variable's
// raw value.
//
// What is checked here:
//  * the policy across every state word and the states around it - unset,
//    empty, `auto`, `on`, `off`, mixed case, and garbage - against every
//    vendor class, amd, nvidia, intel, other and unknown;
//  * the auto arm: pass-through on AMD only, strict on every other vendor and
//    on an adapter nobody could classify;
//  * the forced arms: `on` passes through whatever the vendor is, `off`
//    refuses whatever the vendor is;
//  * the parser's side-effect freedom: the same call twice answers the same,
//    and the value handed in is not modified;
//  * the outcome classification the shim's counters split on: a validated
//    module, a judged refusal, and a failed call split into the pass-through
//    and the refused bucket by the policy alone, with the unavailable answer
//    untouched by it.

#include "sx_check.h"

#include <cstring>
#include <iostream>
#include <string>

#include "blackwall/gpu/dxil_validator.h"

namespace {

using blackwall::gpu::AdapterVendorClass;
using blackwall::dxil::ClassifyDxilOutcome;
using blackwall::dxil::DxilModuleOutcome;
using blackwall::dxil::DxilPassthroughDecision;
using blackwall::dxil::DxilPassthroughPolicy;
using blackwall::dxil::DxilValidationResult;
using blackwall::dxil::kDxilPassthroughEnv;
using blackwall::dxil::ResolveDxilPassthrough;

// The vendor classes the policy has to answer for, in the order the policy
// names them.
constexpr AdapterVendorClass kVendors[] = {
    AdapterVendorClass::kAmd,    AdapterVendorClass::kNvidia,
    AdapterVendorClass::kIntel,  AdapterVendorClass::kOther,
    AdapterVendorClass::kUnknown,
};

bool IsPassThrough(const DxilPassthroughDecision& decision) {
    return decision.policy == DxilPassthroughPolicy::kPassThrough;
}

void CheckPolicyTable() {
    // Unset and empty are auto: the vendor decides, AMD alone passes through.
    for (const char* absent : {static_cast<const char*>(nullptr), ""}) {
        for (const AdapterVendorClass vendor : kVendors) {
            const DxilPassthroughDecision d = ResolveDxilPassthrough(vendor, absent);
            SX_REQUIRE(IsPassThrough(d) == (vendor == AdapterVendorClass::kAmd));
            SX_REQUIRE(!d.from_environment);
            SX_REQUIRE(!d.unparseable);
        }
    }

    // `auto` in every case spelling behaves exactly like unset.
    for (const char* value : {"auto", "AUTO", "Auto", "aUtO"}) {
        for (const AdapterVendorClass vendor : kVendors) {
            const DxilPassthroughDecision d = ResolveDxilPassthrough(vendor, value);
            SX_REQUIRE(IsPassThrough(d) == (vendor == AdapterVendorClass::kAmd));
            SX_REQUIRE(!d.from_environment);
            SX_REQUIRE(!d.unparseable);
        }
    }

    // `on` forces the pass-through side whatever the vendor is, including the
    // vendor classes auto would refuse.
    for (const char* value : {"on", "ON", "On", "oN"}) {
        for (const AdapterVendorClass vendor : kVendors) {
            const DxilPassthroughDecision d = ResolveDxilPassthrough(vendor, value);
            SX_REQUIRE(IsPassThrough(d));
            SX_REQUIRE(d.from_environment);
            SX_REQUIRE(!d.unparseable);
        }
    }

    // `off` forces the refuse side whatever the vendor is, including AMD,
    // where auto would pass through.
    for (const char* value : {"off", "OFF", "Off", "oFf"}) {
        for (const AdapterVendorClass vendor : kVendors) {
            const DxilPassthroughDecision d = ResolveDxilPassthrough(vendor, value);
            SX_REQUIRE(!IsPassThrough(d));
            SX_REQUIRE(d.from_environment);
            SX_REQUIRE(!d.unparseable);
        }
    }

    // Garbage - and a value that merely starts with a state word - behaves
    // like auto, and says so: the vendor decides, and the caller is told to
    // warn once.  AMD still passes through under garbage, because the typo
    // must not silently change the machine's default.
    for (const char* value : {"garbage", "1", "0", "true", "yes", "enable", "onx", " off",
                              "off ", "automatic"}) {
        for (const AdapterVendorClass vendor : kVendors) {
            const DxilPassthroughDecision d = ResolveDxilPassthrough(vendor, value);
            SX_REQUIRE(IsPassThrough(d) == (vendor == AdapterVendorClass::kAmd));
            SX_REQUIRE(!d.from_environment);
            SX_REQUIRE(d.unparseable);
        }
    }

    // The variable's name is the one the docs state.
    SX_REQUIRE(std::strcmp(kDxilPassthroughEnv, "BLACKWALL_DXIL_PASSTHROUGH") == 0);
}

void CheckParserHasNoSideEffects() {
    const AdapterVendorClass vendor = AdapterVendorClass::kAmd;
    const char value[] = "AuTo";
    char mutable_value[sizeof(value)];
    std::memcpy(mutable_value, value, sizeof(value));

    const DxilPassthroughDecision first = ResolveDxilPassthrough(vendor, mutable_value);
    const DxilPassthroughDecision second = ResolveDxilPassthrough(vendor, mutable_value);
    SX_REQUIRE(first.policy == second.policy);
    SX_REQUIRE(first.from_environment == second.from_environment);
    SX_REQUIRE(first.unparseable == second.unparseable);

    // The value the caller handed in is untouched: the parser reads, never
    // writes.
    SX_REQUIRE(std::memcmp(mutable_value, value, sizeof(value)) == 0);
}

// One validation result with the fields the classification reads.
DxilValidationResult ResultOf(bool available, bool passed, bool call_failed) {
    DxilValidationResult result;
    result.available = available;
    result.passed = passed;
    result.call_failed = call_failed;
    return result;
}

void CheckOutcomeClassification() {
    const DxilValidationResult validated = ResultOf(true, true, false);
    const DxilValidationResult judged_refusal = ResultOf(true, false, false);
    const DxilValidationResult call_failed = ResultOf(true, false, true);
    const DxilValidationResult unavailable = ResultOf(false, false, false);

    // A module dxil.dll judged and passed, and one it judged and refused, are
    // the same outcome under either policy: the policy only governs the
    // failed-call class.
    SX_REQUIRE(ClassifyDxilOutcome(validated, DxilPassthroughPolicy::kPassThrough) ==
               DxilModuleOutcome::kValidated);
    SX_REQUIRE(ClassifyDxilOutcome(validated, DxilPassthroughPolicy::kRefuse) ==
               DxilModuleOutcome::kValidated);
    SX_REQUIRE(ClassifyDxilOutcome(judged_refusal, DxilPassthroughPolicy::kPassThrough) ==
               DxilModuleOutcome::kJudgedRefusal);
    SX_REQUIRE(ClassifyDxilOutcome(judged_refusal, DxilPassthroughPolicy::kRefuse) ==
               DxilModuleOutcome::kJudgedRefusal);

    // A failed call splits exactly on the policy: the pass-through side keeps
    // the i339 accounting, the refuse side lands in its own bucket and is
    // never folded into the judged refusals.
    SX_REQUIRE(ClassifyDxilOutcome(call_failed, DxilPassthroughPolicy::kPassThrough) ==
               DxilModuleOutcome::kCallFailedPassthrough);
    SX_REQUIRE(ClassifyDxilOutcome(call_failed, DxilPassthroughPolicy::kRefuse) ==
               DxilModuleOutcome::kCallFailedRefused);

    // An unavailable validator is unjudged under either policy.
    SX_REQUIRE(ClassifyDxilOutcome(unavailable, DxilPassthroughPolicy::kPassThrough) ==
               DxilModuleOutcome::kUnavailable);
    SX_REQUIRE(ClassifyDxilOutcome(unavailable, DxilPassthroughPolicy::kRefuse) ==
               DxilModuleOutcome::kUnavailable);

    // The names a log line prints.
    SX_REQUIRE(std::strcmp(blackwall::dxil::DxilPassthroughPolicyName(
                               DxilPassthroughPolicy::kPassThrough),
                           "pass-through") == 0);
    SX_REQUIRE(std::strcmp(blackwall::dxil::DxilPassthroughPolicyName(
                               DxilPassthroughPolicy::kRefuse),
                           "refuse") == 0);
}

}  // namespace

int main() {
    CheckPolicyTable();
    CheckParserHasNoSideEffects();
    CheckOutcomeClassification();
    std::cout << "[test_i378_dxil_passthrough] the policy answers\n";
    return 0;
}
