// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1018: RecordBuildLocked reuses a forgotten slot (tombstone) instead of
// evicting a live build generation when the table has no empty slot left.
#include "sx_check.h"

#include <cstdint>
#include <cstdio>

#include "blackwall/gpu/rt_bvh.h"

namespace {

constexpr uint64_t kSlots = 1024;
constexpr uint64_t kBase = 0x10000;

void TestTombstoneReuseWithoutEviction() {
    blackwall::ResetRtUnbuiltPolicyState();
    for (uint64_t i = 0; i < kSlots; ++i) {
        blackwall::AdvanceRtBuildFrame();
        SX_REQUIRE(blackwall::RecordRtBuildGeneration(kBase + i * 0x10ull) == 1u);
    }
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == kSlots);

    constexpr uint64_t kForgotten = 64;
    for (uint64_t i = 0; i < kForgotten; ++i) {
        SX_REQUIRE(blackwall::ForgetRtBuildGeneration(kBase + i * 0x10ull));
        SX_REQUIRE(blackwall::RtBuildGeneration(kBase + i * 0x10ull) == 0u);
    }

    // The table is full with no empty slot, only tombstones. New builds must
    // reuse those tombstones and leave every live generation intact.
    for (uint64_t i = 0; i < kForgotten; ++i) {
        SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x800000ull + i * 0x10ull) == 1u);
    }
    for (uint64_t i = kForgotten; i < kSlots; ++i) {
        const uint64_t address = kBase + i * 0x10ull;
        SX_REQUIRE(blackwall::RtBuildGeneration(address) == 1u);
    }
    for (uint64_t i = 0; i < kForgotten; ++i) {
        const uint64_t address = 0x800000ull + i * 0x10ull;
        SX_REQUIRE(blackwall::RtBuildGeneration(address) == 1u);
    }
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == kSlots + kForgotten);

    // Rebuilding a forgotten address also reuses a tombstone.
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(kBase) == 1u);
    SX_REQUIRE(blackwall::RtBuildGeneration(kBase) == 1u);
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == kSlots + kForgotten + 1u);
    blackwall::ResetRtUnbuiltPolicyState();
}

}  // namespace

int main() {
    TestTombstoneReuseWithoutEviction();
    std::printf("[test_rt_bvh] tombstone reuse keeps live generations passed\n");
    return 0;
}
