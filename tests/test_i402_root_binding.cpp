// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers issue #402: direct root-signature binding promotion, same-list
// pending-write overlap invalidation, and the bounded cross-list constant
// buffer pool.
//
// Every check runs without a device, because the three layers are decisions
// over plain values and touch no host object. Four groups.
//
//  * Promotion. Reflected bindings are walked once: a single CBV, SRV or UAV
//    with a known byte range and a root-compatible buffer shape becomes a root
//    descriptor of its own, and every refusal names its reason (sampler,
//    non-buffer view, multi-descriptor range, dynamic index, unknown range,
//    already root, duplicate register, promotion limit, cost budget). The
//    opt-out switch and the cache digest folds are checked on their own, and
//    the lift's own resolved bindings are driven through the adapter the
//    reflection path uses.
//  * Same-list writes. The pending-write tracker answers the exact overlap
//    question at every boundary of a range, coalesces writes that touch, drops
//    only a write wholly inside a sync, keeps separate resources apart, and
//    turns conservative when the bounded table overflows.
//  * Cached promoted bindings. A cached binding is usable only while no
//    pending write overlaps its range and its CPU snapshot generation is
//    current; a non-overlapping write or a boundary-touching write leaves it
//    valid, an overlapping write invalidates it, a sync that drops a write
//    advances the epoch and never revalidates the old binding, and the cache's
//    own bound is an eviction (a miss) and never a stale hit.
//  * Constant buffer pool. Reuse across lists of one queue type, separation
//    between queue types, least-recently-used eviction of cached blocks to stay
//    under the cap, refusal rather than evicting a live block, the per-queue
//    cache bound, trim, reset and the size classes up to the 64 KiB view limit.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/root_binding.h"
#include "sx_check.h"

using namespace blackwall::gpu::rootbinding;

#define CHECK_EQ(a, b)                                                            \
    do {                                                                          \
        const auto check_a = (a);                                                 \
        const auto check_b = (b);                                                 \
        if (!(check_a == check_b)) {                                              \
            std::fprintf(stderr,                                                  \
                         "[test_i402_root_binding] FAILED: %s == %s (%llu != %llu)" \
                         " at %s:%d\n",                                           \
                         #a, #b, static_cast<unsigned long long>(check_a),         \
                         static_cast<unsigned long long>(check_b), __FILE__,       \
                         __LINE__);                                               \
            std::fflush(stderr);                                                  \
            std::exit(1);                                                         \
        }                                                                         \
    } while (0)

namespace {

void SetEnvironmentValue(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

ReflectedBinding SingleBinding(ReflectedClass cls, uint32_t space, uint32_t reg,
                               uint64_t byte_size) {
    ReflectedBinding binding;
    binding.cls = cls;
    binding.space = space;
    binding.base_register = reg;
    binding.count = 1;
    binding.byte_size = byte_size;
    if (cls == ReflectedClass::kCbv) {
        binding.view_shape = ReflectedViewShape::kConstantBuffer;
    } else if (cls == ReflectedClass::kSrv || cls == ReflectedClass::kUav) {
        binding.view_shape = ReflectedViewShape::kRawBuffer;
    }
    return binding;
}

// ---------------------------------------------------------------------------
// 1. Promotion of reflected bindings into root descriptors
// ---------------------------------------------------------------------------

void TestEligibleSingleBindingsArePromoted() {
    const std::vector<ReflectedBinding> bindings = {
        SingleBinding(ReflectedClass::kCbv, 0, 2, 256),
        SingleBinding(ReflectedClass::kSrv, 0, 0, 4096),
        SingleBinding(ReflectedClass::kUav, 0, 3, 1024),
    };
    PromotionOptions options;
    const PromotionPlan plan = PlanRootBindingPromotion(bindings, options);

    CHECK_EQ(plan.promoted.size(), 3u);
    CHECK_EQ(plan.decisions.size(), 3u);
    for (const BindingDecision& decision : plan.decisions) {
        CHECK_EQ(static_cast<uint32_t>(decision.verdict),
                 static_cast<uint32_t>(PromotionVerdict::kPromoted));
    }
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK_EQ(plan.promoted[i].binding_index, i);
        CHECK_EQ(plan.promoted[i].root_parameter, i);
        CHECK_EQ(plan.promoted[i].space, 0u);
        CHECK_EQ(plan.promoted[i].visibility, 0u);
    }
    CHECK_EQ(static_cast<uint32_t>(plan.promoted[0].cls),
             static_cast<uint32_t>(ReflectedClass::kCbv));
    CHECK_EQ(plan.promoted[0].shader_register, 2u);
    CHECK_EQ(plan.promoted[0].byte_size, 256u);
    CHECK_EQ(static_cast<uint32_t>(plan.promoted[1].cls),
             static_cast<uint32_t>(ReflectedClass::kSrv));
    CHECK_EQ(plan.promoted[1].shader_register, 0u);
    CHECK_EQ(plan.promoted[1].byte_size, 4096u);
    CHECK_EQ(static_cast<uint32_t>(plan.promoted[2].cls),
             static_cast<uint32_t>(ReflectedClass::kUav));
    CHECK_EQ(plan.promoted[2].shader_register, 3u);
    CHECK_EQ(plan.promoted[2].byte_size, 1024u);

    // Two DWORDs per root descriptor, so three promotions cost six.
    CHECK_EQ(plan.cost_dwords, 6u);
    CHECK_EQ(plan.total_cost_dwords, 6u);
    CHECK_EQ(plan.policy_digest, RootBindingPolicyDigest(options));
    CHECK_EQ(plan.plan_digest, FoldRootBindingPlanDigest(plan.policy_digest, plan));
}

void TestEveryRefusalReasonIsReported() {
    std::vector<ReflectedBinding> bindings;
    // 0: a sampler has no root descriptor form.
    bindings.push_back(SingleBinding(ReflectedClass::kSampler, 0, 0, 1024));
    // 1: a range of two descriptors stays a table.
    {
        ReflectedBinding binding = SingleBinding(ReflectedClass::kSrv, 0, 1, 2048);
        binding.count = 2;
        bindings.push_back(binding);
    }
    // 2: a run-time indexed binding names no single address.
    {
        ReflectedBinding binding = SingleBinding(ReflectedClass::kSrv, 0, 4, 1024);
        binding.dynamic_index = true;
        bindings.push_back(binding);
    }
    // 3: a range whose bytes the caller cannot name is refused.
    bindings.push_back(SingleBinding(ReflectedClass::kSrv, 0, 5, 0));
    // 4: the console already binds it as a root descriptor.
    {
        ReflectedBinding binding = SingleBinding(ReflectedClass::kCbv, 0, 1, 256);
        binding.already_root = true;
        bindings.push_back(binding);
    }
    // 5: eligible.
    bindings.push_back(SingleBinding(ReflectedClass::kCbv, 0, 2, 256));
    // 6: the same class, space and register as 5 is refused.
    bindings.push_back(SingleBinding(ReflectedClass::kCbv, 0, 2, 512));
    // 7: the same register in another space is a different binding.
    bindings.push_back(SingleBinding(ReflectedClass::kUav, 1, 2, 128));

    PromotionOptions options;
    options.max_promotions = 4;
    const PromotionPlan plan = PlanRootBindingPromotion(bindings, options);

    CHECK_EQ(plan.decisions.size(), 8u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kSampler));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[1].verdict),
             static_cast<uint32_t>(PromotionVerdict::kRangeNotSingle));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[2].verdict),
             static_cast<uint32_t>(PromotionVerdict::kDynamicIndex));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[3].verdict),
             static_cast<uint32_t>(PromotionVerdict::kUnknownRange));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[4].verdict),
             static_cast<uint32_t>(PromotionVerdict::kAlreadyRoot));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[5].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[6].verdict),
             static_cast<uint32_t>(PromotionVerdict::kDuplicateRegister));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[7].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));

    CHECK_EQ(plan.promoted.size(), 2u);
    CHECK_EQ(plan.promoted[0].binding_index, 5u);
    CHECK_EQ(plan.promoted[0].root_parameter, 0u);
    CHECK_EQ(plan.promoted[1].binding_index, 7u);
    CHECK_EQ(plan.promoted[1].root_parameter, 1u);
    CHECK_EQ(plan.promoted[1].space, 1u);
    CHECK_EQ(plan.promoted[1].shader_register, 2u);
    CHECK_EQ(plan.cost_dwords, 4u);
    CHECK_EQ(plan.total_cost_dwords, 4u);

    // Every verdict has a name, and the names differ.
    const PromotionVerdict verdicts[] = {
        PromotionVerdict::kPromoted,     PromotionVerdict::kAlreadyRoot,
        PromotionVerdict::kDisabled,     PromotionVerdict::kSampler,
        PromotionVerdict::kRangeNotSingle, PromotionVerdict::kDynamicIndex,
        PromotionVerdict::kUnknownRange, PromotionVerdict::kDuplicateRegister,
        PromotionVerdict::kPromotionLimit, PromotionVerdict::kCostBudget,
        PromotionVerdict::kViewNotBuffer,
    };
    for (size_t i = 0; i < sizeof(verdicts) / sizeof(verdicts[0]); ++i) {
        const char* name = PromotionVerdictName(verdicts[i]);
        CHECK_EQ(std::strcmp(name, "unknown") == 0, false);
        for (size_t j = i + 1; j < sizeof(verdicts) / sizeof(verdicts[0]); ++j) {
            CHECK_EQ(std::strcmp(name, PromotionVerdictName(verdicts[j])) == 0, false);
        }
    }
    CHECK_EQ(std::strcmp(ReflectedClassName(ReflectedClass::kSampler), "sampler") == 0, true);
    CHECK_EQ(std::strcmp(ReflectedClassName(ReflectedClass::kCbv), "cbv") == 0, true);
}

void TestPolicyToggleDisablesPromotion() {
    const std::vector<ReflectedBinding> bindings = {
        SingleBinding(ReflectedClass::kCbv, 0, 0, 256),
        SingleBinding(ReflectedClass::kSrv, 0, 1, 1024),
    };
    PromotionOptions options;
    options.enabled = false;
    options.reserved_cost_dwords = 4;
    const PromotionPlan plan = PlanRootBindingPromotion(bindings, options);

    CHECK_EQ(plan.promoted.size(), 0u);
    CHECK_EQ(plan.decisions.size(), 2u);
    for (const BindingDecision& decision : plan.decisions) {
        CHECK_EQ(static_cast<uint32_t>(decision.verdict),
                 static_cast<uint32_t>(PromotionVerdict::kDisabled));
    }
    CHECK_EQ(plan.cost_dwords, 0u);
    CHECK_EQ(plan.total_cost_dwords, 4u);
    // The recorded set is empty, and it stays empty whatever the bindings are,
    // so a disabled plan's digest depends on the policy alone.
    CHECK_EQ(plan.plan_digest, FoldRootBindingPlanDigest(plan.policy_digest, plan));
}

void TestPromotionLimitAndCostBudget() {
    const std::vector<ReflectedBinding> eligible = {
        SingleBinding(ReflectedClass::kCbv, 0, 0, 256),
        SingleBinding(ReflectedClass::kSrv, 0, 1, 1024),
        SingleBinding(ReflectedClass::kUav, 0, 2, 512),
    };

    // The caller's own promotion limit.
    {
        PromotionOptions options;
        options.max_promotions = 1;
        const PromotionPlan plan = PlanRootBindingPromotion(eligible, options);
        CHECK_EQ(plan.promoted.size(), 1u);
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kPromoted));
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[1].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kPromotionLimit));
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[2].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kPromotionLimit));
    }

    // One DWORD of room takes no root descriptor (two DWORDs each).
    {
        PromotionOptions options;
        options.reserved_cost_dwords = 63;
        const PromotionPlan plan = PlanRootBindingPromotion(eligible, options);
        CHECK_EQ(plan.promoted.size(), 0u);
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kCostBudget));
        CHECK_EQ(plan.total_cost_dwords, 63u);
    }

    // Exactly enough room for one, none for a second.
    {
        PromotionOptions options;
        options.reserved_cost_dwords = 62;
        const PromotionPlan plan = PlanRootBindingPromotion(eligible, options);
        CHECK_EQ(plan.promoted.size(), 1u);
        CHECK_EQ(plan.promoted[0].root_parameter, 0u);
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[1].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kCostBudget));
        CHECK_EQ(plan.total_cost_dwords, 64u);
    }

    // A signature that already spends all 64 DWORDs promotes nothing.
    {
        PromotionOptions options;
        options.reserved_cost_dwords = 64;
        const PromotionPlan plan = PlanRootBindingPromotion(eligible, options);
        CHECK_EQ(plan.promoted.size(), 0u);
        for (const BindingDecision& decision : plan.decisions) {
            CHECK_EQ(static_cast<uint32_t>(decision.verdict),
                     static_cast<uint32_t>(PromotionVerdict::kCostBudget));
        }
        CHECK_EQ(plan.total_cost_dwords, 64u);
    }

    // 33 eligible bindings with an empty signature: 32 fit in the 64 DWORDs,
    // the 33rd is refused for the budget.
    {
        std::vector<ReflectedBinding> many;
        for (uint32_t i = 0; i < 33; ++i) {
            many.push_back(SingleBinding(ReflectedClass::kSrv, 0, i, 1024));
        }
        PromotionOptions options;
        const PromotionPlan plan = PlanRootBindingPromotion(many, options);
        CHECK_EQ(plan.promoted.size(), 32u);
        CHECK_EQ(plan.promoted[31].root_parameter, 31u);
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[32].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kCostBudget));
        CHECK_EQ(plan.cost_dwords, 64u);
        CHECK_EQ(plan.total_cost_dwords, 64u);
    }

    // The host's parameter count is its own bound: slot 63 is the last one.
    {
        PromotionOptions options;
        options.first_root_parameter = 63;
        const PromotionPlan plan = PlanRootBindingPromotion(eligible, options);
        CHECK_EQ(plan.promoted.size(), 1u);
        CHECK_EQ(plan.promoted[0].root_parameter, 63u);
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[1].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kCostBudget));
    }
    {
        PromotionOptions options;
        options.first_root_parameter = 64;
        const PromotionPlan plan = PlanRootBindingPromotion(eligible, options);
        CHECK_EQ(plan.promoted.size(), 0u);
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kCostBudget));
    }
}

void TestRootParameterAssignmentChainsFromFirstSlot() {
    std::vector<ReflectedBinding> bindings = {
        SingleBinding(ReflectedClass::kCbv, 0, 0, 256),
        SingleBinding(ReflectedClass::kSrv, 0, 0, 512),
    };
    bindings[1].visibility = 1;  // a stated visibility is kept
    PromotionOptions options;
    options.first_root_parameter = 4;
    options.reserved_cost_dwords = 4;
    options.default_visibility = 2;  // an unstated one takes the policy's
    const PromotionPlan plan = PlanRootBindingPromotion(bindings, options);
    CHECK_EQ(plan.promoted.size(), 2u);
    CHECK_EQ(plan.promoted[0].root_parameter, 4u);
    CHECK_EQ(plan.promoted[1].root_parameter, 5u);
    CHECK_EQ(plan.promoted[0].visibility, 2u);
    CHECK_EQ(plan.promoted[1].visibility, 1u);
    CHECK_EQ(plan.cost_dwords, 4u);
    CHECK_EQ(plan.total_cost_dwords, 8u);
}

void TestPlanDigestFollowsTheDecision() {
    const std::vector<ReflectedBinding> two = {
        SingleBinding(ReflectedClass::kCbv, 0, 0, 256),
        SingleBinding(ReflectedClass::kSrv, 0, 1, 1024),
    };
    std::vector<ReflectedBinding> three = two;
    three.push_back(SingleBinding(ReflectedClass::kUav, 0, 2, 512));
    PromotionOptions options;

    const PromotionPlan plan_two = PlanRootBindingPromotion(two, options);
    const PromotionPlan plan_two_again = PlanRootBindingPromotion(two, options);
    const PromotionPlan plan_three = PlanRootBindingPromotion(three, options);

    CHECK_EQ(plan_two.plan_digest, plan_two_again.plan_digest);
    CHECK_EQ(plan_two.plan_digest == plan_three.plan_digest, false);

    // The same promoted count and policy, a different byte range: the digest
    // follows the range because the overlap check is made against it.
    std::vector<ReflectedBinding> larger = two;
    larger[1].byte_size = 2048;
    const PromotionPlan plan_larger = PlanRootBindingPromotion(larger, options);
    CHECK_EQ(plan_two.promoted.size(), plan_larger.promoted.size());
    CHECK_EQ(plan_two.plan_digest == plan_larger.plan_digest, false);

    // The same bindings under a different policy digest differently too.
    PromotionOptions other = options;
    other.max_promotions = 1;
    const PromotionPlan plan_limited = PlanRootBindingPromotion(two, other);
    CHECK_EQ(plan_limited.policy_digest == plan_two.policy_digest, false);
    CHECK_EQ(plan_limited.plan_digest == plan_two.plan_digest, false);

    // Folding a plan into a state digest keeps the state digest's own input
    // and mixes the promoted set in.
    const uint64_t folded_a = FoldRootBindingPlanDigest(0x1234567890ull, plan_two);
    const uint64_t folded_b = FoldRootBindingPlanDigest(0x1234567890ull, plan_three);
    const uint64_t folded_other_state = FoldRootBindingPlanDigest(0x1234567891ull, plan_two);
    CHECK_EQ(folded_a == folded_b, false);
    CHECK_EQ(folded_a == folded_other_state, false);
    CHECK_EQ(folded_a, FoldRootBindingPlanDigest(0x1234567890ull, plan_two_again));
}

void TestPolicyDigestFollowsThePolicy() {
    const PromotionOptions base;
    const uint64_t base_digest = RootBindingPolicyDigest(base);
    CHECK_EQ(base_digest, RootBindingPolicyDigest(PromotionOptions{}));

    PromotionOptions changed = base;
    changed.enabled = false;
    CHECK_EQ(base_digest == RootBindingPolicyDigest(changed), false);
    changed = base;
    changed.reserved_cost_dwords = 8;
    CHECK_EQ(base_digest == RootBindingPolicyDigest(changed), false);
    changed = base;
    changed.max_promotions = 4;
    CHECK_EQ(base_digest == RootBindingPolicyDigest(changed), false);
    changed = base;
    changed.first_root_parameter = 3;
    CHECK_EQ(base_digest == RootBindingPolicyDigest(changed), false);
    changed = base;
    changed.default_visibility = 1;
    CHECK_EQ(base_digest == RootBindingPolicyDigest(changed), false);
}

void TestOptOutSwitchAndEnvironment() {
    // Opt-out: everything except the single character '0' leaves promotion on.
    CHECK_EQ(RootBindingPromotionSwitchIsOn(nullptr), true);
    CHECK_EQ(RootBindingPromotionSwitchIsOn(""), true);
    CHECK_EQ(RootBindingPromotionSwitchIsOn("1"), true);
    CHECK_EQ(RootBindingPromotionSwitchIsOn("off"), true);
    CHECK_EQ(RootBindingPromotionSwitchIsOn("00"), true);
    CHECK_EQ(RootBindingPromotionSwitchIsOn("0 "), true);
    CHECK_EQ(RootBindingPromotionSwitchIsOn("0"), false);

    SetEnvironmentValue("BLACKWALL_ROOT_BINDING_PROMOTION", nullptr);
    CHECK_EQ(RootBindingPromotionEnabled(), true);
    CHECK_EQ(DefaultPromotionOptions().enabled, true);

    SetEnvironmentValue("BLACKWALL_ROOT_BINDING_PROMOTION", "0");
    CHECK_EQ(RootBindingPromotionEnabled(), false);
    CHECK_EQ(DefaultPromotionOptions().enabled, false);
    // A disabled default plan promotes nothing and records the refusal.
    const std::vector<ReflectedBinding> binding = {
        SingleBinding(ReflectedClass::kCbv, 0, 0, 256)};
    const PromotionPlan plan = PlanRootBindingPromotion(binding, DefaultPromotionOptions());
    CHECK_EQ(plan.promoted.size(), 0u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kDisabled));

    SetEnvironmentValue("BLACKWALL_ROOT_BINDING_PROMOTION", "1");
    CHECK_EQ(RootBindingPromotionEnabled(), true);

    SetEnvironmentValue("BLACKWALL_ROOT_BINDING_PROMOTION", nullptr);
    CHECK_EQ(RootBindingPromotionEnabled(), true);
}

void TestNonBufferViewsStayInDescriptorTables() {
    // Direct reflection input: a texture SRV, a typed-buffer UAV and an SRV
    // whose shape is unknown all refuse with the view-shape reason, while a
    // structured-buffer UAV and a raw-buffer SRV are promoted.
    std::vector<ReflectedBinding> bindings;
    {
        ReflectedBinding binding = SingleBinding(ReflectedClass::kSrv, 0, 0, 4096);
        binding.view_shape = ReflectedViewShape::kTexture;
        bindings.push_back(binding);
    }
    {
        ReflectedBinding binding = SingleBinding(ReflectedClass::kUav, 0, 1, 1024);
        binding.view_shape = ReflectedViewShape::kTypedBuffer;
        bindings.push_back(binding);
    }
    {
        ReflectedBinding binding = SingleBinding(ReflectedClass::kSrv, 0, 2, 4096);
        binding.view_shape = ReflectedViewShape::kUnknown;
        bindings.push_back(binding);
    }
    {
        ReflectedBinding binding = SingleBinding(ReflectedClass::kSrv, 0, 3, 4096);
        binding.view_shape = ReflectedViewShape::kStructuredBuffer;
        bindings.push_back(binding);
    }
    PromotionOptions options;
    const PromotionPlan plan = PlanRootBindingPromotion(bindings, options);
    CHECK_EQ(plan.decisions.size(), 4u);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK_EQ(static_cast<uint32_t>(plan.decisions[i].verdict),
                 static_cast<uint32_t>(PromotionVerdict::kViewNotBuffer));
    }
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[3].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));
    CHECK_EQ(plan.promoted.size(), 1u);
    CHECK_EQ(plan.promoted[0].shader_register, 3u);

    // The lift adapter maps the DXIL resource kind onto the view shape, so a
    // texture SRV or typed-buffer UAV offered from the lift is refused too.
    blackwall::rdna2::NativeProgram program;
    blackwall::rdna2::RootLayoutEntry table{};
    table.root_slot = 0;
    table.root_type = static_cast<uint32_t>(blackwall::rdna2::RootKind::kDescriptorTable);
    program.layout.push_back(table);
    blackwall::rdna2::ResourceBindings lift;
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kSrv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kTexture2D);
        binding.lower_bound = 0;
        binding.root_slot = 0;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kUav;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kTypedBuffer);
        binding.element_type = 9;  // a f32 element type is carried through
        binding.components = 4;
        binding.lower_bound = 1;
        binding.root_slot = 0;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kSrv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kStructuredBuffer);
        binding.stride = 16;
        binding.lower_bound = 2;
        binding.root_slot = 0;
        lift.bindings.push_back(binding);
    }
    std::vector<ReflectedBinding> reflected = ReflectedBindingsFromLift(program, lift);
    CHECK_EQ(reflected.size(), 3u);
    CHECK_EQ(static_cast<uint32_t>(reflected[0].view_shape),
             static_cast<uint32_t>(ReflectedViewShape::kTexture));
    CHECK_EQ(static_cast<uint32_t>(reflected[1].view_shape),
             static_cast<uint32_t>(ReflectedViewShape::kTypedBuffer));
    CHECK_EQ(reflected[1].element_type, 9u);
    CHECK_EQ(reflected[1].components, 4u);
    CHECK_EQ(static_cast<uint32_t>(reflected[2].view_shape),
             static_cast<uint32_t>(ReflectedViewShape::kStructuredBuffer));
    CHECK_EQ(reflected[2].stride, 16u);
    // Give the buffer view the size the caller would read from the resource.
    reflected[2].byte_size = 1024;
    const PromotionPlan lift_plan = PlanRootBindingPromotion(reflected, options);
    CHECK_EQ(static_cast<uint32_t>(lift_plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kViewNotBuffer));
    CHECK_EQ(static_cast<uint32_t>(lift_plan.decisions[1].verdict),
             static_cast<uint32_t>(PromotionVerdict::kViewNotBuffer));
    CHECK_EQ(static_cast<uint32_t>(lift_plan.decisions[2].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));
    CHECK_EQ(lift_plan.promoted.size(), 1u);
}

void TestLiftReflectionBecomesPromotionInput() {
    blackwall::rdna2::NativeProgram program;
    for (uint32_t slot = 0; slot < 6; ++slot) {
        blackwall::rdna2::RootLayoutEntry entry{};
        entry.root_slot = static_cast<uint8_t>(slot);
        entry.root_type = static_cast<uint32_t>(blackwall::rdna2::RootKind::kDescriptorTable);
        program.layout.push_back(entry);
    }
    blackwall::rdna2::ResourceBindings lift;
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kCbv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kCbuffer);
        binding.space = 0;
        binding.lower_bound = 2;
        binding.range = 1;
        binding.cbv_size = 256;
        binding.root_slot = 3;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kCbv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kCbuffer);
        binding.space = 0;
        binding.lower_bound = 3;
        binding.range = 1;
        binding.cbv_size = 0;  // the lift states no size
        binding.root_slot = 4;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kSrv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kRawBuffer);
        binding.space = 0;
        binding.lower_bound = 0;
        binding.range = 2;  // a two-register span stays a table
        binding.root_slot = 0;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kSrv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kRawBuffer);
        binding.space = 0;
        binding.lower_bound = 4;
        binding.range = 1;
        binding.root_slot = 1;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kUav;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kStructuredBuffer);
        binding.space = 1;
        binding.lower_bound = 0;
        binding.range = 1;
        binding.root_slot = 2;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kSampler;
        binding.space = 0;
        binding.lower_bound = 0;
        binding.range = 1;
        binding.root_slot = 5;
        lift.bindings.push_back(binding);
    }
    {
        blackwall::rdna2::DescriptorUse use;
        use.cls = blackwall::rdna2::ResourceClass::kCbv;
        use.binding = 0;
        lift.uses.push_back(use);
    }
    {
        blackwall::rdna2::DescriptorUse use;
        use.cls = blackwall::rdna2::ResourceClass::kSrv;
        use.binding = 3;
        use.dynamic_index = true;
        lift.uses.push_back(use);
    }

    const std::vector<ReflectedBinding> reflected = ReflectedBindingsFromLift(program, lift);
    // The sampler is dropped: it has no root descriptor form to promote.
    CHECK_EQ(reflected.size(), 5u);
    CHECK_EQ(static_cast<uint32_t>(reflected[0].cls),
             static_cast<uint32_t>(ReflectedClass::kCbv));
    CHECK_EQ(reflected[0].space, 0u);
    CHECK_EQ(reflected[0].base_register, 2u);
    CHECK_EQ(reflected[0].count, 1u);
    CHECK_EQ(reflected[0].root_slot, 3u);
    CHECK_EQ(reflected[0].byte_size, 256u);
    CHECK_EQ(reflected[0].dynamic_index, false);
    CHECK_EQ(reflected[1].byte_size, 0u);
    CHECK_EQ(reflected[2].count, 2u);
    CHECK_EQ(reflected[3].dynamic_index, true);
    CHECK_EQ(static_cast<uint32_t>(reflected[4].cls),
             static_cast<uint32_t>(ReflectedClass::kUav));
    CHECK_EQ(reflected[4].space, 1u);
    CHECK_EQ(reflected[4].byte_size, 0u);

    PromotionOptions options;
    const PromotionPlan plan = PlanRootBindingPromotion(reflected, options);
    CHECK_EQ(plan.decisions.size(), 5u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[1].verdict),
             static_cast<uint32_t>(PromotionVerdict::kUnknownRange));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[2].verdict),
             static_cast<uint32_t>(PromotionVerdict::kRangeNotSingle));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[3].verdict),
             static_cast<uint32_t>(PromotionVerdict::kDynamicIndex));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[4].verdict),
             static_cast<uint32_t>(PromotionVerdict::kUnknownRange));
    CHECK_EQ(plan.promoted.size(), 1u);
    CHECK_EQ(plan.promoted[0].binding_index, 0u);
    CHECK_EQ(plan.promoted[0].root_parameter, 0u);
    CHECK_EQ(plan.promoted[0].shader_register, 2u);
    CHECK_EQ(plan.promoted[0].byte_size, 256u);
}

void TestEmptyAndNullInputs() {
    PromotionOptions options;
    options.reserved_cost_dwords = 6;

    const PromotionPlan null_plan = PlanRootBindingPromotion(nullptr, 0, options);
    CHECK_EQ(null_plan.promoted.size(), 0u);
    CHECK_EQ(null_plan.decisions.size(), 0u);
    CHECK_EQ(null_plan.cost_dwords, 0u);
    CHECK_EQ(null_plan.total_cost_dwords, 6u);

    // A null array with a nonzero count reads nothing.
    const PromotionPlan null_count = PlanRootBindingPromotion(nullptr, 4, options);
    CHECK_EQ(null_count.decisions.size(), 0u);
    CHECK_EQ(null_count.plan_digest, null_plan.plan_digest);

    const std::vector<ReflectedBinding> empty;
    const PromotionPlan empty_plan = PlanRootBindingPromotion(empty, options);
    CHECK_EQ(empty_plan.decisions.size(), 0u);
    CHECK_EQ(empty_plan.plan_digest, null_plan.plan_digest);

    blackwall::rdna2::NativeProgram no_program;
    blackwall::rdna2::ResourceBindings no_bindings;
    CHECK_EQ(ReflectedBindingsFromLift(no_program, no_bindings).size(), 0u);
}

void TestLiftReflectionDerivesAlreadyRootFromLayout() {
    blackwall::rdna2::NativeProgram program;
    {
        blackwall::rdna2::RootLayoutEntry entry{};
        entry.root_slot = 0;
        entry.root_type = static_cast<uint32_t>(blackwall::rdna2::RootKind::kCbv);
        program.layout.push_back(entry);
    }
    {
        blackwall::rdna2::RootLayoutEntry entry{};
        entry.root_slot = 1;
        entry.root_type = static_cast<uint32_t>(blackwall::rdna2::RootKind::kDescriptorTable);
        program.layout.push_back(entry);
    }
    {
        blackwall::rdna2::RootLayoutEntry entry{};
        entry.root_slot = 2;
        entry.root_type = static_cast<uint32_t>(blackwall::rdna2::RootKind::kSrv);
        program.layout.push_back(entry);
    }
    blackwall::rdna2::ResourceBindings lift;
    {
        // A console root CBV: already bound through the shim's root descriptor.
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kCbv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kCbuffer);
        binding.lower_bound = 0;
        binding.cbv_size = 256;
        binding.root_slot = 0;
        lift.bindings.push_back(binding);
    }
    {
        // A descriptor-table CBV: still a promotion candidate.
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kCbv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kCbuffer);
        binding.lower_bound = 1;
        binding.cbv_size = 256;
        binding.root_slot = 1;
        lift.bindings.push_back(binding);
    }
    {
        // A console root SRV: already root, even with a buffer shape and size.
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kSrv;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kRawBuffer);
        binding.lower_bound = 2;
        binding.root_slot = 2;
        lift.bindings.push_back(binding);
    }
    {
        // A binding whose root slot is absent from the layout stays a candidate.
        blackwall::rdna2::ResourceBinding binding;
        binding.cls = blackwall::rdna2::ResourceClass::kUav;
        binding.dxil_kind = static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kStructuredBuffer);
        binding.stride = 8;
        binding.lower_bound = 3;
        binding.root_slot = 9;
        lift.bindings.push_back(binding);
    }
    std::vector<ReflectedBinding> reflected = ReflectedBindingsFromLift(program, lift);
    CHECK_EQ(reflected.size(), 4u);
    CHECK_EQ(reflected[0].already_root, true);
    CHECK_EQ(reflected[1].already_root, false);
    CHECK_EQ(reflected[2].already_root, true);
    CHECK_EQ(reflected[3].already_root, false);
    reflected[2].byte_size = 1024;
    reflected[3].byte_size = 512;

    PromotionOptions options;
    const PromotionPlan plan = PlanRootBindingPromotion(reflected, options);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kAlreadyRoot));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[1].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[2].verdict),
             static_cast<uint32_t>(PromotionVerdict::kAlreadyRoot));
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[3].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));
    CHECK_EQ(plan.promoted.size(), 2u);
    CHECK_EQ(plan.promoted[0].binding_index, 1u);
    CHECK_EQ(plan.promoted[1].binding_index, 3u);
}

// ---------------------------------------------------------------------------
// 2. Same-list pending writes: exact range-aware overlap
// ---------------------------------------------------------------------------

void TestPendingWriteOverlapAtEveryBoundary() {
    const uint64_t resource = 0x1000;
    PendingWriteRanges pending;
    CHECK_EQ(pending.Overlaps(resource, 100, 100), false);

    pending.NoteWrite(resource, 100, 100);  // [100, 200)
    CHECK_EQ(pending.pending_count(), 1u);
    CHECK_EQ(pending.GetStats().writes, 1u);
    CHECK_EQ(pending.Overlaps(resource, 0, 100), false);    // ends where the write starts
    CHECK_EQ(pending.Overlaps(resource, 0, 101), true);     // one byte into the write
    CHECK_EQ(pending.Overlaps(resource, 100, 1), true);
    CHECK_EQ(pending.Overlaps(resource, 100, 100), true);
    CHECK_EQ(pending.Overlaps(resource, 120, 40), true);
    CHECK_EQ(pending.Overlaps(resource, 199, 1), true);
    CHECK_EQ(pending.Overlaps(resource, 200, 1), false);    // starts where the write ends
    CHECK_EQ(pending.Overlaps(resource, 150, 0), true);     // rest of the resource from 150
    CHECK_EQ(pending.Overlaps(resource, 200, 0), false);    // rest from 200 misses [100, 200)
    CHECK_EQ(pending.Overlaps(resource, 0, 0), true);       // whole resource
    CHECK_EQ(pending.Overlaps(resource + 1, 100, 100), false);  // another resource
}

void TestPendingWritesCoalesceAndKeepResourcesApart() {
    PendingWriteRanges pending;
    pending.NoteWrite(1, 0, 100);
    pending.NoteWrite(1, 100, 100);  // touches [0, 100), so one run [0, 200)
    CHECK_EQ(pending.pending_count(), 1u);
    CHECK_EQ(pending.GetStats().coalesced, 1u);
    CHECK_EQ(pending.Overlaps(1, 150, 10), true);
    CHECK_EQ(pending.Overlaps(1, 199, 1), true);
    CHECK_EQ(pending.Overlaps(1, 200, 1), false);

    pending.NoteWrite(1, 50, 100);  // [50, 150) overlaps the run, which is unchanged
    CHECK_EQ(pending.pending_count(), 1u);
    CHECK_EQ(pending.GetStats().coalesced, 2u);

    pending.NoteWrite(1, 300, 50);  // a separate run [300, 350)
    CHECK_EQ(pending.pending_count(), 2u);
    pending.NoteWrite(1, 200, 100);  // [200, 300) bridges the two into [0, 350)
    CHECK_EQ(pending.pending_count(), 1u);
    CHECK_EQ(pending.Overlaps(1, 250, 10), true);
    CHECK_EQ(pending.Overlaps(1, 350, 1), false);

    pending.NoteWrite(2, 0, 1000);  // another resource keeps its own entry
    CHECK_EQ(pending.pending_count(), 2u);
    CHECK_EQ(pending.Overlaps(1, 0, 10), true);
    CHECK_EQ(pending.Overlaps(2, 900, 200), true);
    CHECK_EQ(pending.Overlaps(3, 0, 10), false);
}

void TestAnUnboundedWriteCoversTheRestOfTheResource() {
    PendingWriteRanges pending;
    pending.NoteWrite(9, 64, 0);  // [64, unbounded)
    CHECK_EQ(pending.Overlaps(9, 0, 64), false);
    CHECK_EQ(pending.Overlaps(9, 0, 65), true);
    CHECK_EQ(pending.Overlaps(9, 64, 0), true);
    CHECK_EQ(pending.Overlaps(9, 100000, 1), true);

    // A later write that touches it joins it and the joined range stays open.
    pending.NoteWrite(9, 32, 32);  // [32, 64) touches [64, unbounded)
    CHECK_EQ(pending.pending_count(), 1u);
    CHECK_EQ(pending.Overlaps(9, 40, 1), true);
    CHECK_EQ(pending.Overlaps(9, 0, 32), false);

    // A write whose offset + size wraps is unbounded from its offset too.
    pending.NoteWrite(10, 1000, ~0ull);
    CHECK_EQ(pending.Overlaps(10, 500, 10), false);
    CHECK_EQ(pending.Overlaps(10, 2000, 10), true);
}

void TestASyncDropsOnlyWhatItCovers() {
    PendingWriteRanges pending;
    pending.NoteWrite(1, 0, 1000);  // [0, 1000)
    // A sync inside the write does not make the rest current.
    pending.NoteSync(1, 100, 100);
    CHECK_EQ(pending.pending_count(), 1u);
    CHECK_EQ(pending.Overlaps(1, 500, 10), true);
    CHECK_EQ(pending.GetStats().syncs, 0u);

    // A sync that covers it drops it.
    pending.NoteSync(1, 0, 1000);
    CHECK_EQ(pending.pending_count(), 0u);
    CHECK_EQ(pending.GetStats().syncs, 1u);
    CHECK_EQ(pending.Overlaps(1, 0, 1000), false);

    // A sync covers only the resource it names.
    pending.NoteWrite(1, 100, 100);
    pending.NoteWrite(2, 100, 100);
    pending.NoteSync(1, 0, 1000);
    CHECK_EQ(pending.Overlaps(1, 150, 10), false);
    CHECK_EQ(pending.Overlaps(2, 150, 10), true);
    pending.NoteSyncAll(2);
    CHECK_EQ(pending.pending_count(), 0u);
    CHECK_EQ(pending.GetStats().syncs, 3u);

    // A sync that starts inside a pending write keeps that write whole.
    pending.NoteWrite(3, 0, 200);
    pending.NoteSync(3, 100, 200);
    CHECK_EQ(pending.pending_count(), 1u);
    CHECK_EQ(pending.Overlaps(3, 50, 10), true);

    // A write wholly inside the sync's range is dropped.
    pending.NoteWrite(4, 150, 50);
    pending.NoteSync(4, 100, 300);
    CHECK_EQ(pending.Overlaps(4, 150, 50), false);
    CHECK_EQ(pending.pending_count(), 1u);
}

void TestTheTrackerIsBoundedAndConservativeOnOverflow() {
    PendingWriteRanges pending;
    for (uint32_t i = 0; i < kPendingWriteCapacity; ++i) {
        pending.NoteWrite(1, static_cast<uint64_t>(i) * 2u, 1);
    }
    CHECK_EQ(pending.pending_count(), kPendingWriteCapacity);
    CHECK_EQ(pending.overflowed(), false);
    CHECK_EQ(pending.Overlaps(1, 10, 1), true);
    CHECK_EQ(pending.Overlaps(1, 11, 1), false);
    CHECK_EQ(pending.GetStats().overflows, 0u);

    // One more distinct range has no room: the tracker turns conservative.
    pending.NoteWrite(1, 5000, 1);
    CHECK_EQ(pending.overflowed(), true);
    CHECK_EQ(pending.GetStats().overflows, 1u);
    CHECK_EQ(pending.pending_count(), kPendingWriteCapacity);
    CHECK_EQ(pending.Overlaps(1, 11, 1), true);
    CHECK_EQ(pending.Overlaps(999, 0, 1), true);

    // A sync does not lift the conservative mode; only Reset does.
    pending.NoteSyncAll(1);
    CHECK_EQ(pending.overflowed(), true);
    CHECK_EQ(pending.Overlaps(1, 11, 1), true);
    CHECK_EQ(pending.Overlaps(999, 0, 1), true);

    pending.Reset();
    CHECK_EQ(pending.overflowed(), false);
    CHECK_EQ(pending.pending_count(), 0u);
    CHECK_EQ(pending.GetStats().writes, 0u);
    CHECK_EQ(pending.GetStats().overflows, 0u);
    CHECK_EQ(pending.Overlaps(1, 10, 1), false);

    // The capacity is usable again after a reset.
    pending.NoteWrite(1, 10, 1);
    CHECK_EQ(pending.Overlaps(1, 10, 1), true);
}

// ---------------------------------------------------------------------------
// 2b. The cached promoted bindings of one list
// ---------------------------------------------------------------------------

void TestCachedBindingsStayValidUntilAWriteOverlaps() {
    PendingWriteRanges pending;
    PromotedBindingCache cache;
    const uint64_t resource = 42;
    const BindingRange range{resource, 0, 256};

    CHECK_EQ(cache.Usable(7, pending, 5), false);  // nothing recorded yet
    cache.Record(7, range, pending, 5, 0x10000);
    CHECK_EQ(cache.count(), 1u);
    uint64_t address = 0;
    CHECK_EQ(cache.Lookup(7, &address), true);
    CHECK_EQ(address, 0x10000u);
    CHECK_EQ(cache.Usable(7, pending, 5), true);

    // A write into the next block leaves the binding valid: the boundary is exact.
    pending.NoteWrite(resource, 256, 256);
    CHECK_EQ(cache.Usable(7, pending, 5), true);

    // A write to another resource leaves it valid.
    pending.NoteWrite(resource + 1, 0, 4096);
    CHECK_EQ(cache.Usable(7, pending, 5), true);

    // A write of the last byte of the range invalidates it.
    pending.NoteWrite(resource, 255, 1);
    CHECK_EQ(cache.Usable(7, pending, 5), false);
    CHECK_EQ(cache.GetStats().invalidated_overlap, 1u);
    CHECK_EQ(cache.GetStats().hits, 3u);
    CHECK_EQ(cache.GetStats().misses, 2u);

    // A snapshot generation bump invalidates it as well, even with no write.
    pending.Reset();
    CHECK_EQ(cache.Usable(7, pending, 6), false);
    CHECK_EQ(cache.GetStats().invalidated_snapshot, 1u);
    CHECK_EQ(cache.Usable(7, pending, 5), true);
}

void TestOverlapInvalidationDropsOnlyOverlappingCacheEntries() {
    PendingWriteRanges pending;
    PromotedBindingCache cache;
    // Three bindings of one resource, plus one of another: [0,256), [256,512),
    // [1024,1280) and [0,256) of resource 6.
    cache.Record(1, BindingRange{5, 0, 256}, pending, 1, 0x1000);
    cache.Record(2, BindingRange{5, 256, 256}, pending, 1, 0x2000);
    cache.Record(3, BindingRange{5, 1024, 256}, pending, 1, 0x3000);
    cache.Record(4, BindingRange{6, 0, 256}, pending, 1, 0x4000);
    CHECK_EQ(cache.count(), 4u);

    // A write at the boundary of the first binding invalidates only the second.
    pending.NoteWrite(5, 256, 16);
    CHECK_EQ(cache.InvalidateOverlapping(5, 256, 16), 1u);
    CHECK_EQ(cache.count(), 3u);
    uint64_t address = 0;
    CHECK_EQ(cache.Lookup(1, &address), true);
    CHECK_EQ(cache.Lookup(2, &address), false);
    CHECK_EQ(cache.Lookup(3, &address), true);
    CHECK_EQ(cache.Lookup(4, &address), true);

    // A write over the whole resource drops the two that remain on it.
    CHECK_EQ(cache.InvalidateOverlapping(5, 0, 0), 2u);
    CHECK_EQ(cache.count(), 1u);
    CHECK_EQ(cache.Lookup(4, &address), true);

    // InvalidateStale drops the entries whose snapshot generation moved.
    CHECK_EQ(cache.InvalidateStale(2), 1u);
    CHECK_EQ(cache.count(), 0u);
    CHECK_EQ(cache.GetStats().invalidated_overlap, 3u);
    CHECK_EQ(cache.GetStats().invalidated_snapshot, 1u);
}

void TestANoteSyncCannotRevalidateAStaleCachedBinding() {
    // The documented contract: a pending write recorded after the binding was
    // cached invalidates it; a later sync that drops the write advances the
    // tracker's epoch, so the old binding stays refused until the caller
    // re-records it from the current snapshot.
    PendingWriteRanges pending;
    PromotedBindingCache cache;
    const uint64_t resource = 91;
    const BindingRange range{resource, 0, 256};
    cache.Record(3, range, pending, 4, 0x111000);
    CHECK_EQ(cache.Usable(3, pending, 4), true);
    const uint64_t epoch_before = pending.sync_epoch();

    pending.NoteWrite(resource, 64, 32);
    CHECK_EQ(pending.OverlapsAfter(resource, 0, 256, 0), true);
    CHECK_EQ(cache.Usable(3, pending, 4), false);

    // A sync that does not cover the write leaves it and does not advance the
    // epoch.
    pending.NoteSync(resource, 0, 64);
    CHECK_EQ(pending.sync_epoch(), epoch_before);
    CHECK_EQ(pending.OverlapsAfter(resource, 0, 256, 0), true);

    // The sync that covers the write drops it, advances the epoch, and the old
    // cached binding is not revalidated by the overlap query turning false.
    pending.NoteSync(resource, 64, 32);
    CHECK_EQ(pending.OverlapsAfter(resource, 0, 256, 0), false);
    CHECK_EQ(pending.sync_epoch(), epoch_before + 1u);
    CHECK_EQ(cache.Usable(3, pending, 4), false);
    CHECK_EQ(cache.GetStats().invalidated_sync, 1u);
    uint64_t stale_address = 0;
    CHECK_EQ(cache.Lookup(3, &stale_address), true);
    CHECK_EQ(stale_address, 0x111000u);

    // Re-recording from the current snapshot makes the binding usable again.
    cache.Record(3, range, pending, 4, 0x222000);
    CHECK_EQ(cache.Usable(3, pending, 4), true);
    uint64_t fresh_address = 0;
    CHECK_EQ(cache.Lookup(3, &fresh_address), true);
    CHECK_EQ(fresh_address, 0x222000u);
}

void TestTheCacheIsBoundedAndEvictsOldest() {
    PendingWriteRanges pending;
    PromotedBindingCache cache;
    for (uint32_t key = 0; key < PromotedBindingCache::kCapacity; ++key) {
        cache.Record(key, BindingRange{1, static_cast<uint64_t>(key) * 256ull, 256}, pending, 1,
                     0x100 + key);
    }
    CHECK_EQ(cache.count(), PromotedBindingCache::kCapacity);
    CHECK_EQ(cache.GetStats().evictions, 0u);

    cache.Record(100, BindingRange{1, 0, 256}, pending, 1, 0x999);
    CHECK_EQ(cache.count(), PromotedBindingCache::kCapacity);
    CHECK_EQ(cache.GetStats().evictions, 1u);
    uint64_t address = 0;
    CHECK_EQ(cache.Lookup(0, &address), false);  // the oldest was dropped
    CHECK_EQ(cache.Lookup(100, &address), true);
    CHECK_EQ(address, 0x999u);

    // Recording an existing key replaces it in place and evicts nothing.
    cache.Record(100, BindingRange{1, 0, 512}, pending, 2, 0xAAA);
    CHECK_EQ(cache.count(), PromotedBindingCache::kCapacity);
    CHECK_EQ(cache.GetStats().evictions, 1u);
    CHECK_EQ(cache.Lookup(100, &address), true);
    CHECK_EQ(address, 0xAAAu);

    cache.Forget(100);
    CHECK_EQ(cache.Lookup(100, &address), false);
    CHECK_EQ(cache.count(), PromotedBindingCache::kCapacity - 1u);

    cache.Reset();
    CHECK_EQ(cache.count(), 0u);
    CHECK_EQ(cache.GetStats().recorded, 0u);
}

void TestACachedBindingIsRebuiltAfterAnOverlappingWrite() {
    // The end-to-end same-list sequence: a promoted binding is cached from a
    // CPU snapshot, another op on the list writes into its range, the cached
    // binding is refused and the caller rebinds from the new snapshot.
    PendingWriteRanges pending;
    PromotedBindingCache cache;
    const uint64_t resource = 77;
    const BindingRange range{resource, 0, 256};
    cache.Record(1, range, pending, 10, 0xABC000);
    CHECK_EQ(cache.Usable(1, pending, 10), true);
    uint64_t address = 0;
    CHECK_EQ(cache.Lookup(1, &address), true);
    CHECK_EQ(address, 0xABC000u);

    pending.NoteWrite(resource, 128, 16);
    CHECK_EQ(cache.Usable(1, pending, 10), false);
    CHECK_EQ(cache.InvalidateOverlapping(resource, 128, 16), 1u);
    CHECK_EQ(cache.count(), 0u);

    // Rebinding after the write records the fresh GPU address at the next
    // snapshot generation: the write is ordered before the new snapshot, so
    // the rebuilt binding is usable.
    cache.Record(1, range, pending, 11, 0xDEF000);
    CHECK_EQ(cache.Usable(1, pending, 11), true);
    CHECK_EQ(cache.Lookup(1, &address), true);
    CHECK_EQ(address, 0xDEF000u);

    // A snapshot bump refuses it until the caller rebinds again.
    CHECK_EQ(cache.Usable(1, pending, 12), false);

    // A write recorded after the rebuild invalidates it even at the same
    // snapshot generation: it is ordered after the snapshot the binding holds.
    pending.NoteWrite(resource, 0, 8);
    CHECK_EQ(cache.Usable(1, pending, 11), false);

    // A list reset clears the pending writes, and the sequence stays monotonic
    // across the reset so a later write is still seen as newer.
    const uint64_t sequence_before_reset = pending.sequence();
    pending.Reset();
    CHECK_EQ(pending.sequence(), sequence_before_reset);
    cache.Record(1, range, pending, 12, 0xF00000);
    CHECK_EQ(cache.Usable(1, pending, 12), true);
    pending.NoteWrite(resource, 200, 8);
    CHECK_EQ(cache.Usable(1, pending, 12), false);
    CHECK_EQ(pending.sequence() > sequence_before_reset, true);
}

// ---------------------------------------------------------------------------
// 3. Bounded cross-list constant buffer pool
// ---------------------------------------------------------------------------

void TestConstantBufferSizeClassesAndConstants() {
    static_assert(kConstantBufferPoolCapBytes == 32ull * 1024ull * 1024ull,
                  "the default cap is 32 MiB");
    static_assert(kConstantBufferAlignmentBytes == 256ull,
                  "a constant buffer block is 256-byte aligned");
    static_assert(kConstantBufferMinBlockBytes == 256ull, "the smallest class is 256 B");
    static_assert(kConstantBufferMaxBlockBytes == 64ull * 1024ull,
                  "the largest class is the 64 KiB view limit");
    static_assert(kConstantBufferSizeClasses == 9u, "256 B to 64 KiB is nine classes");

    CHECK_EQ(ConstantBufferSizeClassFor(0), kConstantBufferSizeClasses);
    CHECK_EQ(ConstantBufferSizeClassFor(1), 0u);
    CHECK_EQ(ConstantBufferSizeClassFor(256), 0u);
    CHECK_EQ(ConstantBufferSizeClassFor(257), 1u);
    CHECK_EQ(ConstantBufferSizeClassFor(512), 1u);
    CHECK_EQ(ConstantBufferSizeClassFor(513), 2u);
    CHECK_EQ(ConstantBufferSizeClassFor(1024), 2u);
    CHECK_EQ(ConstantBufferSizeClassFor(65536), 8u);
    CHECK_EQ(ConstantBufferSizeClassFor(65537), kConstantBufferSizeClasses);
    CHECK_EQ(ConstantBufferClassBytes(0), 256u);
    CHECK_EQ(ConstantBufferClassBytes(1), 512u);
    CHECK_EQ(ConstantBufferClassBytes(8), 65536u);
    CHECK_EQ(ConstantBufferClassBytes(kConstantBufferSizeClasses), 0u);

    CHECK_EQ(std::strcmp(QueueTypeName(QueueType::kDirect), "direct") == 0, true);
    CHECK_EQ(std::strcmp(QueueTypeName(QueueType::kCompute), "compute") == 0, true);
    CHECK_EQ(std::strcmp(QueueTypeName(QueueType::kCopy), "copy") == 0, true);
    CHECK_EQ(std::strcmp(QueueTypeName(QueueType::Count), "unknown") == 0, true);
    CHECK_EQ(std::strcmp(ConstantBufferPoolOutcomeName(ConstantBufferPoolOutcome::kAcquired),
                         "acquired") == 0,
             true);
    CHECK_EQ(std::strcmp(ConstantBufferPoolOutcomeName(ConstantBufferPoolOutcome::kReused),
                         "reused") == 0,
             true);
    CHECK_EQ(std::strcmp(ConstantBufferPoolOutcomeName(ConstantBufferPoolOutcome::kInvalid),
                         "invalid") == 0,
             true);
    CHECK_EQ(std::strcmp(ConstantBufferPoolOutcomeName(ConstantBufferPoolOutcome::kCapRefused),
                         "cap-refused") == 0,
             true);
}

void TestABlockIsReusedAcrossListsOfTheSameQueue() {
    ConstantBufferPool pool;
    ConstantBufferBlock first;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(200, QueueType::kDirect, 1, first)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(first.bytes, 256u);
    CHECK_EQ(first.requested_bytes, 200u);
    CHECK_EQ(first.size_class, 0u);
    CHECK_EQ(first.queue, QueueType::kDirect);
    CHECK_EQ(first.id, 1u);

    ConstantBufferBlock second;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, second)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(second.id, 2u);
    CHECK_EQ(pool.live_bytes(), 512u);
    CHECK_EQ(pool.cached_bytes(), 0u);

    CHECK_EQ(pool.Release(first.id, 1), true);
    CHECK_EQ(pool.live_bytes(), 256u);
    CHECK_EQ(pool.cached_bytes(), 256u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect, 0), 1u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect), 1u);

    // A second list of the same queue type takes the released block back.
    ConstantBufferBlock third;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 2, third)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kReused));
    CHECK_EQ(third.id, first.id);
    CHECK_EQ(third.bytes, 256u);
    CHECK_EQ(third.requested_bytes, 256u);
    CHECK_EQ(pool.live_bytes(), 512u);
    CHECK_EQ(pool.cached_bytes(), 0u);
    ConstantBufferPoolStats stats = pool.GetStats();
    CHECK_EQ(stats.acquires, 3u);
    CHECK_EQ(stats.reuses, 1u);
    CHECK_EQ(stats.cross_list_reuses, 1u);
    CHECK_EQ(stats.releases, 1u);
    CHECK_EQ(stats.live_blocks, 2u);
    CHECK_EQ(stats.live_bytes, 512u);
    CHECK_EQ(stats.cached_blocks, 0u);

    // A larger request does not take a smaller cached block.
    CHECK_EQ(pool.Release(second.id, 1), true);
    ConstantBufferBlock larger;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(512, QueueType::kDirect, 2, larger)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(larger.bytes, 512u);
    CHECK_EQ(larger.size_class, 1u);
    CHECK_EQ(larger.id == second.id, false);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect, 0), 1u);  // the 256-byte block stays

    // A release and reacquire by the same list is a reuse, not a cross-list one.
    CHECK_EQ(pool.Release(larger.id, 2), true);
    ConstantBufferBlock same_list;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(512, QueueType::kDirect, 2, same_list)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kReused));
    CHECK_EQ(same_list.id, larger.id);
    CHECK_EQ(pool.GetStats().cross_list_reuses, 1u);

    // The cached 256-byte block is taken by another list: a cross-list reuse.
    ConstantBufferBlock small;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 3, small)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kReused));
    CHECK_EQ(small.id, second.id);
    CHECK_EQ(pool.GetStats().cross_list_reuses, 2u);
    CHECK_EQ(pool.GetStats().reuses, 3u);
}

void TestQueueTypesKeepTheirOwnReusableLists() {
    ConstantBufferPool pool;
    ConstantBufferBlock direct;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, direct)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(pool.Release(direct.id, 1), true);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect, 0), 1u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kCompute, 0), 0u);

    // A compute list does not take the direct list's cached block.
    ConstantBufferBlock compute;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kCompute, 2, compute)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(compute.id == direct.id, false);
    CHECK_EQ(compute.queue, QueueType::kCompute);

    ConstantBufferBlock compute_again;
    CHECK_EQ(pool.Release(compute.id, 2), true);
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kCompute, 3, compute_again)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kReused));
    CHECK_EQ(compute_again.id, compute.id);
    CHECK_EQ(pool.GetStats().cross_list_reuses, 1u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect, 0), 1u);

    // A queue type that is not one of the three is refused.
    ConstantBufferBlock bad;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::Count, 1, bad)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kInvalid));
    CHECK_EQ(pool.GetStats().refusals, 1u);
}

void TestCachedBlocksAreEvictedLeastRecentlyUsedUnderTheCap() {
    ConstantBufferPoolConfig config;
    config.cap_bytes = 1024;
    ConstantBufferPool pool(config);
    ConstantBufferBlock blocks[4];
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, blocks[i])),
                 static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
        CHECK_EQ(blocks[i].id, i + 1);
    }
    CHECK_EQ(pool.live_bytes(), 1024u);
    CHECK_EQ(pool.total_bytes(), 1024u);

    // A fifth request while all four are live is refused: live blocks are never
    // evicted.
    ConstantBufferBlock refused;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, refused)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kCapRefused));
    CHECK_EQ(pool.GetStats().refusals, 1u);
    CHECK_EQ(pool.live_bytes(), 1024u);

    // Release in order 1, 2, 3, 4: the reusable list holds all four.
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK_EQ(pool.Release(blocks[i].id, 1), true);
    }
    CHECK_EQ(pool.cached_bytes(), 1024u);
    CHECK_EQ(pool.live_bytes(), 0u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect), 4u);

    // A 512-byte request needs 512 bytes of room: the two oldest cached blocks
    // (ids 1 and 2) are evicted and the fresh block is id 5.
    ConstantBufferBlock large;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(512, QueueType::kDirect, 2, large)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(large.id, 5u);
    CHECK_EQ(large.bytes, 512u);
    CHECK_EQ(pool.GetStats().evictions, 2u);
    CHECK_EQ(pool.live_bytes(), 512u);
    CHECK_EQ(pool.cached_bytes(), 512u);
    CHECK_EQ(pool.total_bytes(), 1024u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect, 0), 2u);  // ids 3 and 4 remain

    // Evicted ids are gone: releasing one is not a release the pool accepts.
    CHECK_EQ(pool.Release(1, 1), false);
    CHECK_EQ(pool.Release(2, 1), false);
    CHECK_EQ(pool.GetStats().releases, 4u);

    // The most recently released remaining block is the one a 256-byte request
    // takes, so id 4 comes back.
    ConstantBufferBlock reused;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 3, reused)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kReused));
    CHECK_EQ(reused.id, 4u);
    CHECK_EQ(pool.GetStats().cross_list_reuses, 1u);
    CHECK_EQ(pool.total_bytes(), 1024u);
}

void TestALiveBlockIsNeverEvicted() {
    ConstantBufferPoolConfig config;
    config.cap_bytes = 512;
    ConstantBufferPool pool(config);
    ConstantBufferBlock a;
    ConstantBufferBlock b;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, a)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, b)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(pool.Release(a.id, 1), true);  // a is cached, b is still live

    // A 512-byte request cannot fit beside the live 256-byte block. The cached
    // block is evicted to make room, and then the request is refused because
    // the live block is still held.
    ConstantBufferBlock large;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(512, QueueType::kDirect, 2, large)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kCapRefused));
    CHECK_EQ(pool.GetStats().evictions, 1u);
    CHECK_EQ(pool.cached_bytes(), 0u);
    CHECK_EQ(pool.live_bytes(), 256u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect), 0u);

    // Once the live block is released the same request fits, evicting the
    // cached block it just became on the way.
    CHECK_EQ(pool.Release(b.id, 1), true);
    CHECK_EQ(pool.cached_bytes(), 256u);
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(512, QueueType::kDirect, 2, large)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(large.id, 3u);
    CHECK_EQ(pool.GetStats().evictions, 2u);
    CHECK_EQ(pool.live_bytes(), 512u);
    CHECK_EQ(pool.cached_bytes(), 0u);
}

void TestInvalidAndOversizedRequestsAreRefused() {
    ConstantBufferPool pool;
    ConstantBufferBlock block;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(0, QueueType::kDirect, 1, block)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kInvalid));
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(65537, QueueType::kDirect, 1, block)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kInvalid));
    CHECK_EQ(block.id, 0u);
    CHECK_EQ(pool.GetStats().refusals, 2u);
    CHECK_EQ(pool.total_bytes(), 0u);

    // 64 KiB is the largest block and is accepted when the cap holds it.
    ConstantBufferBlock largest;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(65536, QueueType::kCompute, 1, largest)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(largest.bytes, 65536u);
    CHECK_EQ(largest.size_class, 8u);

    // A cap smaller than the request refuses it as a cap refusal.
    ConstantBufferPoolConfig tiny;
    tiny.cap_bytes = 1024;
    ConstantBufferPool small(tiny);
    ConstantBufferBlock refused;
    CHECK_EQ(static_cast<uint32_t>(small.Acquire(2048, QueueType::kDirect, 1, refused)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kCapRefused));
    CHECK_EQ(small.GetStats().refusals, 1u);
    CHECK_EQ(small.total_bytes(), 0u);
}

void TestThePerQueueReusableListIsBounded() {
    ConstantBufferPoolConfig config;
    config.max_cached_blocks_per_queue = 1;
    ConstantBufferPool pool(config);
    ConstantBufferBlock one;
    ConstantBufferBlock two;
    ConstantBufferBlock three;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, one)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 2, two)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 3, three)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(pool.Release(one.id, 1), true);
    CHECK_EQ(pool.Release(two.id, 2), true);
    CHECK_EQ(pool.Release(three.id, 3), true);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect), 1u);
    CHECK_EQ(pool.GetStats().evictions, 2u);
    CHECK_EQ(pool.cached_bytes(), 256u);

    ConstantBufferBlock more;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 4, more)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kReused));
    CHECK_EQ(more.id, three.id);

    // A cached block on compute is bounded separately from direct's list.
    ConstantBufferBlock other;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kCompute, 5, other)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(pool.Release(other.id, 5), true);
    CHECK_EQ(pool.CachedBlocks(QueueType::kCompute), 1u);
}

void TestTrimQueueAndReset() {
    ConstantBufferPool pool;
    ConstantBufferBlock direct;
    ConstantBufferBlock compute;
    ConstantBufferBlock live;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, direct)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(512, QueueType::kCompute, 1, compute)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(1024, QueueType::kCopy, 1, live)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(pool.Release(direct.id, 1), true);
    CHECK_EQ(pool.Release(compute.id, 1), true);
    CHECK_EQ(pool.cached_bytes(), 768u);
    CHECK_EQ(pool.live_bytes(), 1024u);

    // TrimQueue gives back only that queue type's reusable blocks.
    CHECK_EQ(pool.TrimQueue(QueueType::kDirect), 256u);
    CHECK_EQ(pool.cached_bytes(), 512u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kDirect), 0u);
    CHECK_EQ(pool.CachedBlocks(QueueType::kCompute), 1u);
    CHECK_EQ(pool.GetStats().trimmed_blocks, 1u);
    CHECK_EQ(pool.GetStats().trimmed_bytes, 256u);

    // Trim gives back the rest and leaves the live block alone.
    CHECK_EQ(pool.Trim(), 512u);
    CHECK_EQ(pool.cached_bytes(), 0u);
    CHECK_EQ(pool.live_bytes(), 1024u);
    CHECK_EQ(pool.total_bytes(), 1024u);
    CHECK_EQ(pool.GetStats().trimmed_blocks, 2u);
    CHECK_EQ(pool.GetStats().trimmed_bytes, 768u);

    // A live block survives the trim and is still releasable.
    CHECK_EQ(pool.Release(live.id, 1), true);
    CHECK_EQ(pool.cached_bytes(), 1024u);
    CHECK_EQ(pool.total_bytes(), 1024u);
    const ConstantBufferPoolStats stats = pool.GetStats();
    CHECK_EQ(stats.peak_bytes, 1792u);
    CHECK_EQ(stats.acquires, 3u);
    CHECK_EQ(stats.releases, 3u);

    CHECK_EQ(pool.TrimQueue(QueueType::Count), 0u);
    pool.Reset();
    const ConstantBufferPoolStats cleared = pool.GetStats();
    CHECK_EQ(cleared.acquires, 0u);
    CHECK_EQ(cleared.cached_blocks, 0u);
    CHECK_EQ(cleared.live_blocks, 0u);
    CHECK_EQ(pool.total_bytes(), 0u);

    // The ids restart after a reset.
    ConstantBufferBlock fresh;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, fresh)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(fresh.id, 1u);
}

void TestReleaseOfAnUnknownBlockIsRefused() {
    ConstantBufferPool pool;
    CHECK_EQ(pool.Release(12345, 1), false);
    ConstantBufferBlock block;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, block)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
    CHECK_EQ(pool.Release(block.id, 1), true);
    CHECK_EQ(pool.Release(block.id, 1), false);  // already released
    CHECK_EQ(pool.GetStats().releases, 1u);
    CHECK_EQ(pool.cached_bytes(), 256u);
    CHECK_EQ(pool.live_bytes(), 0u);
}

void TestTheDefaultCapIsThirtyTwoMebibytes() {
    ConstantBufferPool pool;
    std::vector<ConstantBufferBlock> live;
    live.reserve(512);
    for (uint32_t i = 0; i < 512; ++i) {
        ConstantBufferBlock block;
        CHECK_EQ(static_cast<uint32_t>(pool.Acquire(65536, QueueType::kDirect, 1, block)),
                 static_cast<uint32_t>(ConstantBufferPoolOutcome::kAcquired));
        live.push_back(block);
    }
    CHECK_EQ(pool.live_bytes(), kConstantBufferPoolCapBytes);
    CHECK_EQ(pool.GetStats().peak_bytes, kConstantBufferPoolCapBytes);

    // The cap is full and every block is live: a 256-byte request is refused.
    ConstantBufferBlock extra;
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(256, QueueType::kDirect, 1, extra)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kCapRefused));
    CHECK_EQ(pool.total_bytes(), kConstantBufferPoolCapBytes);

    // Releasing one 64 KiB block lets the next 64 KiB request reuse it.
    CHECK_EQ(pool.Release(live[0].id, 1), true);
    CHECK_EQ(static_cast<uint32_t>(pool.Acquire(65536, QueueType::kDirect, 2, extra)),
             static_cast<uint32_t>(ConstantBufferPoolOutcome::kReused));
    CHECK_EQ(extra.id, live[0].id);
    CHECK_EQ(pool.live_bytes(), kConstantBufferPoolCapBytes);
    CHECK_EQ(pool.cached_bytes(), 0u);
}

// Issue #1226: the shim's one-register table path feeds the same planner a
// table parameter as one reflected binding: a one-register table is a single
// promotion, a multi-register table is left on the descriptor-table path, and
// with the switch off no binding is promoted.
ReflectedBinding TableReflectedBinding(ReflectedClass cls, uint32_t space,
                                       uint32_t base_register, uint32_t count) {
    ReflectedBinding binding;
    binding.cls = cls;
    binding.space = space;
    binding.base_register = base_register;
    binding.count = count;
    binding.byte_size = 1;
    binding.view_shape = cls == ReflectedClass::kCbv
                             ? ReflectedViewShape::kConstantBuffer
                             : ReflectedViewShape::kStructuredBuffer;
    return binding;
}

void TestOneRegisterTableBindingProducesOnePromotion() {
    PromotionOptions options;
    options.enabled = true;
    const ReflectedBinding table =
        TableReflectedBinding(ReflectedClass::kSrv, 0, 4, 1);
    const PromotionPlan plan = PlanRootBindingPromotion(&table, 1, options);
    CHECK_EQ(plan.promoted.size(), 1u);
    CHECK_EQ(plan.promoted[0].root_parameter, 0u);
    CHECK_EQ(static_cast<uint32_t>(plan.promoted[0].cls),
             static_cast<uint32_t>(ReflectedClass::kSrv));
    CHECK_EQ(plan.promoted[0].space, 0u);
    CHECK_EQ(plan.promoted[0].shader_register, 4u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions.size()), 1u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kPromoted));
    CHECK_EQ(plan.cost_dwords, kRootDescriptorCostDwords);
}

void TestMultiRegisterTableBindingFallsBackToTheTable() {
    PromotionOptions options;
    options.enabled = true;
    const ReflectedBinding table =
        TableReflectedBinding(ReflectedClass::kCbv, 0, 0, 4);
    const PromotionPlan plan = PlanRootBindingPromotion(&table, 1, options);
    CHECK_EQ(plan.promoted.size(), 0u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions.size()), 1u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kRangeNotSingle));
    CHECK_EQ(plan.cost_dwords, 0u);
}

void TestTableBindingWithSwitchOffStaysOnTheTable() {
    PromotionOptions options;
    options.enabled = false;
    const ReflectedBinding table =
        TableReflectedBinding(ReflectedClass::kCbv, 0, 2, 1);
    const PromotionPlan plan = PlanRootBindingPromotion(&table, 1, options);
    CHECK_EQ(plan.promoted.size(), 0u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions.size()), 1u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kDisabled));
    CHECK_EQ(plan.cost_dwords, 0u);
}

void TestSamplerTableNeverPromotes() {
    PromotionOptions options;
    options.enabled = true;
    const ReflectedBinding table =
        TableReflectedBinding(ReflectedClass::kSampler, 0, 0, 1);
    const PromotionPlan plan = PlanRootBindingPromotion(&table, 1, options);
    CHECK_EQ(plan.promoted.size(), 0u);
    CHECK_EQ(static_cast<uint32_t>(plan.decisions[0].verdict),
             static_cast<uint32_t>(PromotionVerdict::kSampler));
}

}  // namespace

int main() {
    // Promotion of reflected bindings into root descriptors.
    TestEligibleSingleBindingsArePromoted();
    TestEveryRefusalReasonIsReported();
    TestPolicyToggleDisablesPromotion();
    TestPromotionLimitAndCostBudget();
    TestRootParameterAssignmentChainsFromFirstSlot();
    TestPlanDigestFollowsTheDecision();
    TestPolicyDigestFollowsThePolicy();
    TestOptOutSwitchAndEnvironment();
    TestNonBufferViewsStayInDescriptorTables();
    TestLiftReflectionBecomesPromotionInput();
    TestEmptyAndNullInputs();
    TestLiftReflectionDerivesAlreadyRootFromLayout();
    TestOneRegisterTableBindingProducesOnePromotion();
    TestMultiRegisterTableBindingFallsBackToTheTable();
    TestTableBindingWithSwitchOffStaysOnTheTable();
    TestSamplerTableNeverPromotes();

    // Same-list pending writes and the cached promoted bindings.
    TestPendingWriteOverlapAtEveryBoundary();
    TestPendingWritesCoalesceAndKeepResourcesApart();
    TestAnUnboundedWriteCoversTheRestOfTheResource();
    TestASyncDropsOnlyWhatItCovers();
    TestTheTrackerIsBoundedAndConservativeOnOverflow();
    TestCachedBindingsStayValidUntilAWriteOverlaps();
    TestOverlapInvalidationDropsOnlyOverlappingCacheEntries();
    TestANoteSyncCannotRevalidateAStaleCachedBinding();
    TestTheCacheIsBoundedAndEvictsOldest();
    TestACachedBindingIsRebuiltAfterAnOverlappingWrite();

    // The bounded cross-list constant buffer pool.
    TestConstantBufferSizeClassesAndConstants();
    TestABlockIsReusedAcrossListsOfTheSameQueue();
    TestQueueTypesKeepTheirOwnReusableLists();
    TestCachedBlocksAreEvictedLeastRecentlyUsedUnderTheCap();
    TestALiveBlockIsNeverEvicted();
    TestInvalidAndOversizedRequestsAreRefused();
    TestThePerQueueReusableListIsBounded();
    TestTrimQueueAndReset();
    TestReleaseOfAnUnknownBlockIsRefused();
    TestTheDefaultCapIsThirtyTwoMebibytes();

    std::printf("test_i402_root_binding: all checks passed\n");
    return 0;
}
