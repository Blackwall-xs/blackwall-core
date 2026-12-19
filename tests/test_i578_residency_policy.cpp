// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #578 - the card-memory residency priority policy. Device-free and
// portable: no graphics adapter, no WARP, no dxil.dll and no host API behind
// it. The test pins the D3D12 priority words, the class-to-priority mapping,
// the classification rules, the requested/applied recording, invalid input
// refusals and the budget pressure decision with its protected frame classes.

#include <cstdint>
#include <cstdio>
#include <string>

#include "sx_check.h"

#include "blackwall/gpu/residency_policy.h"

namespace {

using blackwall::StatusCode;
using blackwall::gpu::ClassifyResidencyResource;
using blackwall::gpu::kFrameConstantMaxBytes;
using blackwall::gpu::NextLowerPriority;
using blackwall::gpu::PriorityForClass;
using blackwall::gpu::ResidencyBudgetDecision;
using blackwall::gpu::ResidencyPolicyDecision;
using blackwall::gpu::ResidencyPriority;
using blackwall::gpu::ResidencyPriorityChange;
using blackwall::gpu::ResidencyPriorityPolicy;
using blackwall::gpu::ResidencyPriorityPolicySwitchIsOn;
using blackwall::gpu::ResidencyPriorityRaw;
using blackwall::gpu::ResidencyPriorityFromRaw;
using blackwall::gpu::ResidencyPriorityIsFrameProtected;
using blackwall::gpu::ResidencyPriorityName;
using blackwall::gpu::ResidencyResourceClass;
using blackwall::gpu::ResidencyResourceInputs;
using blackwall::gpu::ResidencyResourceRecord;

void TestSwitchSpellings() {
    SX_REQUIRE(ResidencyPriorityPolicySwitchIsOn("1"));
    SX_REQUIRE(!ResidencyPriorityPolicySwitchIsOn(nullptr));
    SX_REQUIRE(!ResidencyPriorityPolicySwitchIsOn(""));
    SX_REQUIRE(!ResidencyPriorityPolicySwitchIsOn("0"));
    SX_REQUIRE(!ResidencyPriorityPolicySwitchIsOn("true"));
    SX_REQUIRE(!ResidencyPriorityPolicySwitchIsOn("01"));
    SX_REQUIRE(!ResidencyPriorityPolicySwitchIsOn("1 "));
}

void TestPriorityWordsAndMapping() {
    // The exact D3D12_RESIDENCY_PRIORITY values.
    SX_REQUIRE(ResidencyPriorityRaw(ResidencyPriority::kMinimum) == 0x28000000u);
    SX_REQUIRE(ResidencyPriorityRaw(ResidencyPriority::kLow) == 0x50000000u);
    SX_REQUIRE(ResidencyPriorityRaw(ResidencyPriority::kNormal) == 0x78000000u);
    SX_REQUIRE(ResidencyPriorityRaw(ResidencyPriority::kHigh) == 0xa0010000u);
    SX_REQUIRE(ResidencyPriorityRaw(ResidencyPriority::kMaximum) == 0xc8000000u);

    ResidencyPriority mapped = ResidencyPriority::kMinimum;
    SX_REQUIRE(ResidencyPriorityFromRaw(0xa0010000u, &mapped));
    SX_REQUIRE(mapped == ResidencyPriority::kHigh);
    SX_REQUIRE(ResidencyPriorityFromRaw(0xc8000000u, &mapped));
    SX_REQUIRE(mapped == ResidencyPriority::kMaximum);
    SX_REQUIRE(!ResidencyPriorityFromRaw(0u, &mapped));
    SX_REQUIRE(!ResidencyPriorityFromRaw(0x78000001u, &mapped));
    SX_REQUIRE(!ResidencyPriorityFromRaw(0xffffffffu, &mapped));

    SX_REQUIRE(PriorityForClass(ResidencyResourceClass::kRenderTarget) ==
               ResidencyPriority::kHigh);
    SX_REQUIRE(PriorityForClass(ResidencyResourceClass::kDepthStencil) ==
               ResidencyPriority::kHigh);
    SX_REQUIRE(PriorityForClass(ResidencyResourceClass::kFrameConstant) ==
               ResidencyPriority::kMaximum);
    SX_REQUIRE(PriorityForClass(ResidencyResourceClass::kStreaming) ==
               ResidencyPriority::kLow);
    SX_REQUIRE(PriorityForClass(ResidencyResourceClass::kOther) ==
               ResidencyPriority::kNormal);

    SX_REQUIRE(NextLowerPriority(ResidencyPriority::kMaximum) == ResidencyPriority::kHigh);
    SX_REQUIRE(NextLowerPriority(ResidencyPriority::kHigh) == ResidencyPriority::kNormal);
    SX_REQUIRE(NextLowerPriority(ResidencyPriority::kNormal) == ResidencyPriority::kLow);
    SX_REQUIRE(NextLowerPriority(ResidencyPriority::kLow) ==
               ResidencyPriority::kMinimum);
    SX_REQUIRE(NextLowerPriority(ResidencyPriority::kMinimum) ==
               ResidencyPriority::kMinimum);

    SX_REQUIRE(ResidencyPriorityIsFrameProtected(ResidencyResourceClass::kRenderTarget));
    SX_REQUIRE(ResidencyPriorityIsFrameProtected(ResidencyResourceClass::kDepthStencil));
    SX_REQUIRE(ResidencyPriorityIsFrameProtected(ResidencyResourceClass::kFrameConstant));
    SX_REQUIRE(!ResidencyPriorityIsFrameProtected(ResidencyResourceClass::kStreaming));
    SX_REQUIRE(!ResidencyPriorityIsFrameProtected(ResidencyResourceClass::kOther));

    SX_REQUIRE(std::string(ResidencyPriorityName(ResidencyPriority::kMaximum)) == "MAXIMUM");
    SX_REQUIRE(std::string(ResidencyPriorityName(ResidencyPriority::kHigh)) == "HIGH");
}

void TestClassificationRules() {
    ResidencyResourceInputs inputs;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kOther);

    inputs = {};
    inputs.allow_render_target = true;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kRenderTarget);

    inputs = {};
    inputs.allow_depth_stencil = true;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kDepthStencil);

    inputs = {};
    inputs.is_buffer = true;
    inputs.upload_heap = true;
    inputs.bytes = 65536;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kFrameConstant);

    inputs.bytes = kFrameConstantMaxBytes;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kFrameConstant);

    inputs.bytes = kFrameConstantMaxBytes + 1;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kOther);

    inputs = {};
    inputs.is_buffer = true;
    inputs.bytes = 4096;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kOther);

    inputs = {};
    inputs.is_buffer = false;
    inputs.mip_levels = 8;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kStreaming);

    inputs = {};
    inputs.is_buffer = false;
    inputs.mip_levels = 1;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kOther);

    inputs = {};
    inputs.tiled = true;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kStreaming);

    inputs = {};
    inputs.streaming = true;
    SX_REQUIRE(ClassifyResidencyResource(inputs) == ResidencyResourceClass::kStreaming);
}

void TestRegistrationAndRequestRecording() {
    ResidencyPriorityPolicy policy;

    // Invalid input: zero id, unknown resource and an unsupported word.
    SX_REQUIRE(policy.RegisterResource(0, ResidencyResourceClass::kOther, 1024).code ==
               StatusCode::InvalidArgument);
    SX_REQUIRE(policy.GetStats().invalid_requests == 1u);

    SX_REQUIRE(policy.RequestPriority(11, 0x78000000u).code == StatusCode::NotFound);
    SX_REQUIRE(policy.GetStats().unknown_resources == 1u);

    SX_REQUIRE(policy.RegisterResource(11, ResidencyResourceClass::kRenderTarget,
                                       16ull * 1024 * 1024).ok());
    SX_REQUIRE(policy.RegisterResource(11, ResidencyResourceClass::kRenderTarget,
                                       16ull * 1024 * 1024).code ==
               StatusCode::InvalidArgument);
    SX_REQUIRE(policy.ResourceCount() == 1u);

    ResidencyResourceRecord record;
    SX_REQUIRE(policy.GetResource(11, &record));
    SX_REQUIRE(record.class_priority == ResidencyPriority::kHigh);
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kHigh);
    SX_REQUIRE(record.applied_raw == 0xa0010000u);
    SX_REQUIRE(!record.has_requested);

    // A valid request with an unsupported word is refused and counted.
    SX_REQUIRE(policy.RequestPriority(11, 0x12345678u).code == StatusCode::InvalidArgument);
    SX_REQUIRE(policy.GetStats().invalid_requests == 3u);

    // A valid request records the requested word; the applied word moves only
    // when the host forward succeeded.
    SX_REQUIRE(policy.RequestPriority(11, 0xc8000000u).ok());
    SX_REQUIRE(policy.GetStats().requests == 1u);
    SX_REQUIRE(policy.GetResource(11, &record));
    SX_REQUIRE(record.has_requested);
    SX_REQUIRE(record.requested_raw == 0xc8000000u);
    SX_REQUIRE(record.requested_priority == ResidencyPriority::kMaximum);
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kHigh);

    policy.CompleteRequest(11, true, ResidencyPriority::kMaximum);
    SX_REQUIRE(policy.GetResource(11, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kMaximum);
    SX_REQUIRE(record.applied_raw == 0xc8000000u);
    SX_REQUIRE(record.apply_count == 2u);

    // A failed host forward keeps the applied priority and counts the failure.
    SX_REQUIRE(policy.RequestPriority(11, 0x50000000u).ok());
    policy.CompleteRequest(11, false, ResidencyPriority::kLow);
    SX_REQUIRE(policy.GetResource(11, &record));
    SX_REQUIRE(record.requested_priority == ResidencyPriority::kLow);
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kMaximum);
    SX_REQUIRE(policy.GetStats().host_failures == 1u);
    SX_REQUIRE(policy.GetStats().applied_by_priority[4] == 1u);

    SX_REQUIRE(policy.UnregisterResource(11).ok());
    SX_REQUIRE(!policy.HasResource(11));
    SX_REQUIRE(policy.UnregisterResource(11).code == StatusCode::NotFound);
    SX_REQUIRE(policy.GetStats().unknown_resources == 2u);
}

void TestBudgetPressureDecision() {
    ResidencyPriorityPolicy policy;
    // 64 MiB of render target and 16 MiB of depth stencil: protected frame
    // working set. 64 MiB of frame constant: protected. 400 MiB streaming and
    // 100 MiB other: demotable.
    const uint64_t kMiB = 1024ull * 1024;
    SX_REQUIRE(policy.RegisterResource(1, ResidencyResourceClass::kRenderTarget,
                                       64 * kMiB).ok());
    SX_REQUIRE(policy.RegisterResource(2, ResidencyResourceClass::kDepthStencil,
                                       16 * kMiB).ok());
    SX_REQUIRE(policy.RegisterResource(3, ResidencyResourceClass::kFrameConstant,
                                       64 * kMiB).ok());
    SX_REQUIRE(policy.RegisterResource(4, ResidencyResourceClass::kStreaming,
                                       400 * kMiB).ok());
    SX_REQUIRE(policy.RegisterResource(5, ResidencyResourceClass::kOther, 100 * kMiB).ok());

    ResidencyResourceRecord record;
    SX_REQUIRE(policy.GetResource(4, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kLow);

    const uint64_t used = (64 + 16 + 64 + 400 + 100) * kMiB;

    // Under budget: nothing changes.
    ResidencyPolicyDecision decision = policy.OnFrameBoundary(2000 * kMiB, used);
    SX_REQUIRE(decision.decision == ResidencyBudgetDecision::kUnderBudget);
    SX_REQUIRE(decision.changes.empty());
    SX_REQUIRE(decision.demotions == 0u);
    SX_REQUIRE(decision.protected_bytes == 144 * kMiB);
    SX_REQUIRE(decision.streaming_bytes == 400 * kMiB);

    // One byte over budget: the streaming resource is demoted first (LOW to
    // MINIMUM) and the other-class resource is left alone.
    decision = policy.OnFrameBoundary(used - 1, used);
    SX_REQUIRE(decision.decision == ResidencyBudgetDecision::kOverBudget);
    SX_REQUIRE(decision.overshoot_bytes == 1u);
    SX_REQUIRE(decision.unmet_bytes == 0u);
    SX_REQUIRE(decision.demotions == 1u);
    SX_REQUIRE(decision.demoted_bytes == 400 * kMiB);
    SX_REQUIRE(decision.changes.size() == 1u);
    SX_REQUIRE(decision.changes[0].resource_id == 4u);
    SX_REQUIRE(decision.changes[0].demotion);
    SX_REQUIRE(decision.changes[0].from_priority == ResidencyPriority::kLow);
    SX_REQUIRE(decision.changes[0].to_priority == ResidencyPriority::kMinimum);
    SX_REQUIRE(decision.changes[0].to_raw == 0x28000000u);
    SX_REQUIRE(policy.GetResource(4, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kMinimum);
    SX_REQUIRE(record.policy_demoted);
    SX_REQUIRE(policy.GetResource(5, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kNormal);
    SX_REQUIRE(policy.GetResource(1, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kHigh);
    SX_REQUIRE(policy.GetResource(3, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kMaximum);
    SX_REQUIRE(policy.GetStats().demotions == 1u);
    SX_REQUIRE(policy.GetStats().pressure_frames == 1u);

    // Under budget again: the streaming resource is restored to LOW.
    decision = policy.OnFrameBoundary(2000 * kMiB, used);
    SX_REQUIRE(decision.decision == ResidencyBudgetDecision::kUnderBudget);
    SX_REQUIRE(decision.changes.size() == 1u);
    SX_REQUIRE(decision.changes[0].resource_id == 4u);
    SX_REQUIRE(!decision.changes[0].demotion);
    SX_REQUIRE(decision.changes[0].to_priority == ResidencyPriority::kLow);
    SX_REQUIRE(policy.GetResource(4, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kLow);
    SX_REQUIRE(!record.policy_demoted);
    SX_REQUIRE(policy.GetStats().restorations == 1u);

    // A deep overuse demotes streaming to MINIMUM and then the other-class
    // resource one step (NORMAL to LOW), never a protected class.
    decision = policy.OnFrameBoundary(used - 450 * kMiB, used);
    SX_REQUIRE(decision.decision == ResidencyBudgetDecision::kOverBudget);
    SX_REQUIRE(decision.overshoot_bytes == 450 * kMiB);
    SX_REQUIRE(decision.unmet_bytes == 0u);
    SX_REQUIRE(decision.demotions == 2u);
    SX_REQUIRE(decision.changes.size() == 2u);
    SX_REQUIRE(decision.changes[0].resource_id == 4u);
    SX_REQUIRE(decision.changes[1].resource_id == 5u);
    SX_REQUIRE(decision.changes[1].from_priority == ResidencyPriority::kNormal);
    SX_REQUIRE(decision.changes[1].to_priority == ResidencyPriority::kLow);
    SX_REQUIRE(policy.GetResource(5, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kLow);

    // A title request that lowered a protected class is raised back to its
    // class priority at the frame boundary.
    SX_REQUIRE(policy.RequestPriority(2, 0x28000000u).ok());
    policy.CompleteRequest(2, true, ResidencyPriority::kMinimum);
    SX_REQUIRE(policy.GetResource(2, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kMinimum);
    decision = policy.OnFrameBoundary(2000 * kMiB, used);
    bool restored_depth = false;
    for (const ResidencyPriorityChange& change : decision.changes) {
        if (change.resource_id == 2u) {
            restored_depth = true;
            SX_REQUIRE(!change.demotion);
            SX_REQUIRE(change.to_priority == ResidencyPriority::kHigh);
        }
    }
    SX_REQUIRE(restored_depth);
    SX_REQUIRE(policy.GetResource(2, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kHigh);
}

void TestProtectedOnlyOverBudget() {
    ResidencyPriorityPolicy policy;
    const uint64_t kMiB = 1024ull * 1024;
    SX_REQUIRE(policy.RegisterResource(1, ResidencyResourceClass::kRenderTarget,
                                       32 * kMiB).ok());
    SX_REQUIRE(policy.RegisterResource(2, ResidencyResourceClass::kDepthStencil,
                                       8 * kMiB).ok());
    SX_REQUIRE(policy.RegisterResource(3, ResidencyResourceClass::kFrameConstant,
                                       1 * kMiB).ok());
    ResidencyPolicyDecision decision = policy.OnFrameBoundary(16 * kMiB, 41 * kMiB);
    SX_REQUIRE(decision.decision == ResidencyBudgetDecision::kOverBudget);
    SX_REQUIRE(decision.changes.empty());
    SX_REQUIRE(decision.demotions == 0u);
    SX_REQUIRE(decision.unmet_bytes == 25 * kMiB);
    ResidencyResourceRecord record;
    SX_REQUIRE(policy.GetResource(1, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kHigh);
    SX_REQUIRE(policy.GetResource(2, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kHigh);
    SX_REQUIRE(policy.GetResource(3, &record));
    SX_REQUIRE(record.applied_priority == ResidencyPriority::kMaximum);
}

}  // namespace

int main() {
    TestSwitchSpellings();
    TestPriorityWordsAndMapping();
    TestClassificationRules();
    TestRegistrationAndRequestRecording();
    TestBudgetPressureDecision();
    TestProtectedOnlyOverBudget();
    std::printf("[test_i578_residency_policy] all checks passed\n");
    return 0;
}
