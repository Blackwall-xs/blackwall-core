// Issue #996 - constant-specialized PSO twins with runtime assumption guards.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Device-free checks over the guard value types and the twin set:
//
//   1. The switch parser accepts exact "1" only and refuses every other value.
//   2. Assumption sets normalize to a stable order, refuse contradictory words
//      and hash to the same digest whatever order they were supplied in.
//   3. The twin key folds the generic state key with the assumption digest, so
//      a one-bit change in an assumed root constant or constant-buffer word
//      names a different twin.
//   4. The snapshot keeps the latest value for a word, reads both root
//      constants and constant-buffer words, and reports the first mismatching
//      assumption.
//   5. Selecting with the switch off answers the generic PSO and moves no
//      counter; a matching snapshot selects the specialized twin and counts a
//      hit; any mismatch selects the generic PSO and counts a fallback.
//   6. EnsureTwin plans the twin from the observed snapshot, invokes the
//      compiler once, and counts compile failures and the per-state cap.

#include "sx_check.h"

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/gpu/pipeline_pool.h"

namespace {

using blackwall::gpu::ConstantTwinSelection;
using blackwall::gpu::ConstantTwinStats;
using blackwall::gpu::PsoConstantAssumption;
using blackwall::gpu::PsoConstantSnapshot;
using blackwall::gpu::PsoConstantSource;
using blackwall::gpu::PsoConstantTwinSet;

PsoConstantAssumption Root(uint32_t slot, uint32_t offset, uint32_t value) {
    PsoConstantAssumption a;
    a.source = PsoConstantSource::kRootConstant;
    a.slot = slot;
    a.offset = offset;
    a.value = value;
    return a;
}

PsoConstantAssumption Buffer(uint32_t slot, uint32_t offset, uint32_t value) {
    PsoConstantAssumption a;
    a.source = PsoConstantSource::kConstantBuffer;
    a.slot = slot;
    a.offset = offset;
    a.value = value;
    return a;
}

void TestSwitchParser() {
    SX_REQUIRE(blackwall::gpu::PipelineConstSpecializationFromValue("1"));
    SX_REQUIRE(!blackwall::gpu::PipelineConstSpecializationFromValue(nullptr));
    SX_REQUIRE(!blackwall::gpu::PipelineConstSpecializationFromValue(""));
    SX_REQUIRE(!blackwall::gpu::PipelineConstSpecializationFromValue("0"));
    SX_REQUIRE(!blackwall::gpu::PipelineConstSpecializationFromValue("on"));
    SX_REQUIRE(!blackwall::gpu::PipelineConstSpecializationFromValue("11"));
    SX_REQUIRE(!blackwall::gpu::PipelineConstSpecializationFromValue("1 "));
}

void TestAssumptionNormalizationAndDigest() {
    std::vector<PsoConstantAssumption> a = {Buffer(2, 4, 9), Root(0, 1, 5), Root(0, 0, 7)};
    std::vector<PsoConstantAssumption> b = {Root(0, 0, 7), Buffer(2, 4, 9), Root(0, 1, 5)};
    SX_REQUIRE(blackwall::gpu::NormalizePsoConstantAssumptions(&a));
    SX_REQUIRE(blackwall::gpu::NormalizePsoConstantAssumptions(&b));
    SX_REQUIRE(a.size() == 3u);
    SX_REQUIRE(a == b);
    SX_REQUIRE(a[0].source == PsoConstantSource::kRootConstant);
    SX_REQUIRE(a[0].slot == 0u && a[0].offset == 0u);
    SX_REQUIRE(a[2].source == PsoConstantSource::kConstantBuffer);
    SX_REQUIRE(blackwall::gpu::PsoConstantAssumptionDigest(a) ==
               blackwall::gpu::PsoConstantAssumptionDigest(b));
    SX_REQUIRE(blackwall::gpu::PsoConstantAssumptionDigest(a) != 0u);

    // Duplicate identical words collapse to one entry.
    std::vector<PsoConstantAssumption> dup = {Root(0, 0, 7), Root(0, 0, 7)};
    SX_REQUIRE(blackwall::gpu::NormalizePsoConstantAssumptions(&dup));
    SX_REQUIRE(dup.size() == 1u);

    // The same word with two different values is never a valid assumption set.
    std::vector<PsoConstantAssumption> contradictory = {Root(0, 0, 7), Root(0, 0, 8)};
    SX_REQUIRE(!blackwall::gpu::NormalizePsoConstantAssumptions(&contradictory));

    // One bit in an assumed word changes the digest and the twin key.
    std::vector<PsoConstantAssumption> c = {Root(0, 0, 7), Root(0, 1, 5)};
    std::vector<PsoConstantAssumption> d = {Root(0, 0, 7), Root(0, 1, 4)};
    SX_REQUIRE(blackwall::gpu::PsoConstantAssumptionDigest(c) !=
               blackwall::gpu::PsoConstantAssumptionDigest(d));
    SX_REQUIRE(blackwall::gpu::PsoConstantTwinKey(0x1000ull, c) !=
               blackwall::gpu::PsoConstantTwinKey(0x1000ull, d));
    SX_REQUIRE(blackwall::gpu::PsoConstantTwinKey(0x1000ull, c) !=
               blackwall::gpu::PsoConstantTwinKey(0x1001ull, c));

    // The empty set has no assumptions; only a non-empty set has a key.
    std::vector<PsoConstantAssumption> empty;
    SX_REQUIRE(blackwall::gpu::PsoConstantAssumptionDigest(empty) == 0u);
}

void TestSnapshotAndMatching() {
    PsoConstantSnapshot snapshot;
    SX_REQUIRE(snapshot.Empty());
    snapshot.Set(PsoConstantSource::kRootConstant, 1, 2, 0xAAAAu);
    snapshot.Set(PsoConstantSource::kConstantBuffer, 3, 0, 0xBBBBu);
    snapshot.SetRange(PsoConstantSource::kRootConstant, 0, 1, nullptr, 4);
    const uint32_t values[3] = {10u, 11u, 12u};
    snapshot.SetRange(PsoConstantSource::kRootConstant, 0, 0, values, 3u);
    SX_REQUIRE(snapshot.size() == 5u);

    // Setting a word again keeps the latest value and does not grow the set.
    snapshot.Set(PsoConstantSource::kRootConstant, 0, 1, 99u);
    SX_REQUIRE(snapshot.size() == 5u);
    uint32_t value = 0;
    SX_REQUIRE(snapshot.Read(PsoConstantSource::kRootConstant, 0, 1, &value));
    SX_REQUIRE(value == 99u);
    SX_REQUIRE(!snapshot.Read(PsoConstantSource::kRootConstant, 0, 9, &value));

    const std::vector<PsoConstantAssumption> assumptions = {
        Root(0, 0, 10u), Root(1, 2, 0xAAAAu), Buffer(3, 0, 0xBBBBu)};
    SX_REQUIRE(snapshot.Matches(assumptions));
    SX_REQUIRE(snapshot.Assumptions(2).size() == 2u);
    SX_REQUIRE(snapshot.Assumptions().size() == 5u);

    const std::vector<PsoConstantAssumption> bad_value = {
        Root(0, 0, 10u), Root(1, 2, 0xAAABu)};
    PsoConstantAssumption mismatch;
    SX_REQUIRE(!snapshot.Matches(bad_value, &mismatch));
    SX_REQUIRE(mismatch.slot == 1u && mismatch.offset == 2u && mismatch.value == 0xAAABu);

    const std::vector<PsoConstantAssumption> absent = {Root(7, 0, 1u)};
    SX_REQUIRE(!snapshot.Matches(absent, &mismatch));
    SX_REQUIRE(mismatch.slot == 7u);

    snapshot.Clear();
    SX_REQUIRE(snapshot.Empty());
}

void TestTwinSelectionAndCounters() {
    PsoConstantTwinSet twins(0x1234ull, /*max_twins=*/1, /*max_assumptions=*/8);
    PsoConstantSnapshot matching;
    matching.Set(PsoConstantSource::kRootConstant, 0, 0, 2u);
    matching.Set(PsoConstantSource::kRootConstant, 0, 1, 7u);
    matching.Set(PsoConstantSource::kConstantBuffer, 2, 4, 9u);

    const uintptr_t kGeneric = 0x1000u;
    const uintptr_t kCompiledTwin = 0x2000u;

    // With the switch off the generic PSO is answered and no counter moves.
    auto decision = twins.Select(kGeneric, matching, /*armed=*/false);
    SX_REQUIRE(decision.outcome == ConstantTwinSelection::kDisabled);
    SX_REQUIRE(decision.pso == kGeneric);
    SX_REQUIRE(twins.Stats().hits == 0u && twins.Stats().fallbacks == 0u);

    // An empty set is "no twin", never a fallback.
    decision = twins.Select(kGeneric, matching, /*armed=*/true);
    SX_REQUIRE(decision.outcome == ConstantTwinSelection::kNoTwin);
    SX_REQUIRE(decision.pso == kGeneric);
    SX_REQUIRE(twins.Stats().no_twin == 1u);
    SX_REQUIRE(twins.Stats().fallbacks == 0u);

    // EnsureTwin plans from the observed snapshot and compiles once.
    int compiles = 0;
    uint64_t seen_key = 0;
    std::vector<PsoConstantAssumption> seen_assumptions;
    const PsoConstantTwinSet::TwinCompiler compiler =
        [&](uint64_t key, const std::vector<PsoConstantAssumption>& assumptions,
            uintptr_t* out_twin) {
            ++compiles;
            seen_key = key;
            seen_assumptions = assumptions;
            *out_twin = kCompiledTwin;
            return true;
        };
    uint64_t twin_key = 0;
    SX_REQUIRE(twins.EnsureTwin(matching, compiler, &twin_key));
    SX_REQUIRE(compiles == 1);
    SX_REQUIRE(twin_key != 0u);
    SX_REQUIRE(seen_key == twin_key);
    SX_REQUIRE(seen_assumptions == matching.Assumptions());
    ConstantTwinStats stats = twins.Stats();
    SX_REQUIRE(stats.twins == 1u);
    SX_REQUIRE(stats.compiles == 1u);
    SX_REQUIRE(stats.compile_failures == 0u);
    SX_REQUIRE(twins.size() == 1u);
    uintptr_t stored_pso = 0;
    std::vector<PsoConstantAssumption> stored_assumptions;
    SX_REQUIRE(twins.FindTwin(twin_key, &stored_pso, &stored_assumptions));
    SX_REQUIRE(stored_pso == kCompiledTwin);
    SX_REQUIRE(stored_assumptions == matching.Assumptions());

    // A second request for the same snapshot reuses the registered twin.
    SX_REQUIRE(twins.EnsureTwin(matching, compiler));
    SX_REQUIRE(compiles == 1);
    SX_REQUIRE(twins.Stats().compiles == 1u);

    // Every recorded assumption holds: the specialized twin is selected.
    decision = twins.Select(kGeneric, matching, /*armed=*/true);
    SX_REQUIRE(decision.outcome == ConstantTwinSelection::kTwinHit);
    SX_REQUIRE(decision.pso == kCompiledTwin);
    SX_REQUIRE(decision.twin_key == twin_key);
    SX_REQUIRE(!decision.has_mismatch);
    SX_REQUIRE(twins.Stats().hits == 1u);
    SX_REQUIRE(twins.Stats().fallbacks == 0u);

    // Change one assumed word: the twin mismatches and the generic PSO is bound.
    PsoConstantSnapshot changed = matching;
    changed.Set(PsoConstantSource::kRootConstant, 0, 0, 3u);
    decision = twins.Select(kGeneric, changed, /*armed=*/true);
    SX_REQUIRE(decision.outcome == ConstantTwinSelection::kTwinFallback);
    SX_REQUIRE(decision.pso == kGeneric);
    SX_REQUIRE(decision.twin_key == twin_key);
    SX_REQUIRE(decision.has_mismatch);
    SX_REQUIRE(decision.mismatch.slot == 0u && decision.mismatch.offset == 0u);
    SX_REQUIRE(decision.mismatch.value == 2u);
    SX_REQUIRE(twins.Stats().hits == 1u);
    SX_REQUIRE(twins.Stats().fallbacks == 1u);

    // Removing an assumed word is also a mismatch.
    PsoConstantSnapshot missing = matching;
    missing.Clear();
    missing.Set(PsoConstantSource::kRootConstant, 0, 0, 2u);
    decision = twins.Select(kGeneric, missing, /*armed=*/true);
    SX_REQUIRE(decision.outcome == ConstantTwinSelection::kTwinFallback);
    SX_REQUIRE(decision.pso == kGeneric);
    SX_REQUIRE(twins.Stats().fallbacks == 2u);

    // The default cap holds one twin per generic state.
    const PsoConstantTwinSet::TwinCompiler refuse =
        [](uint64_t, const std::vector<PsoConstantAssumption>&, uintptr_t*) { return false; };
    SX_REQUIRE(!twins.EnsureTwin(changed, compiler));
    SX_REQUIRE(twins.Stats().capacity_refused == 1u);
    SX_REQUIRE(twins.Stats().twins == 1u);

    // The same outcome names are stable and never null.
    SX_REQUIRE(std::string(blackwall::gpu::ConstantTwinSelectionName(
                   ConstantTwinSelection::kDisabled)) == "disabled");
    SX_REQUIRE(std::string(blackwall::gpu::ConstantTwinSelectionName(
                   ConstantTwinSelection::kNoTwin)) == "no-twin");
    SX_REQUIRE(std::string(blackwall::gpu::ConstantTwinSelectionName(
                   ConstantTwinSelection::kTwinHit)) == "twin-hit");
    SX_REQUIRE(std::string(blackwall::gpu::ConstantTwinSelectionName(
                   ConstantTwinSelection::kTwinFallback)) == "twin-fallback");

    // A compile failure changes no registered twin and is counted.
    PsoConstantTwinSet failing(0x55ull);
    PsoConstantSnapshot one;
    one.Set(PsoConstantSource::kRootConstant, 0, 0, 1u);
    SX_REQUIRE(!failing.EnsureTwin(one, refuse));
    SX_REQUIRE(failing.Stats().compiles == 1u);
    SX_REQUIRE(failing.Stats().compile_failures == 1u);
    SX_REQUIRE(failing.Stats().twins == 0u);
    SX_REQUIRE(failing.size() == 0u);

    // A compiler that claims success without a handle is a failure too.
    const PsoConstantTwinSet::TwinCompiler null_twin =
        [](uint64_t, const std::vector<PsoConstantAssumption>&, uintptr_t* out) {
            *out = 0;
            return true;
        };
    SX_REQUIRE(!failing.EnsureTwin(one, null_twin));
    SX_REQUIRE(failing.Stats().compile_failures == 2u);
    SX_REQUIRE(failing.size() == 0u);

    // Register refuses a zero handle, empty assumptions and contradictions.
    PsoConstantTwinSet direct(0x77ull, /*max_twins=*/2, /*max_assumptions=*/4);
    SX_REQUIRE(!direct.Register({}, 0x10u));
    SX_REQUIRE(!direct.Register({Root(0, 0, 1u)}, 0u));
    SX_REQUIRE(!direct.Register({Root(0, 0, 1u), Root(0, 0, 2u)}, 0x10u));
    uint64_t registered_key = 0;
    SX_REQUIRE(direct.Register({Root(0, 0, 1u)}, 0x10u, &registered_key));
    SX_REQUIRE(registered_key != 0u);
    SX_REQUIRE(direct.Stats().twins == 1u);
    direct.Clear();
    SX_REQUIRE(direct.size() == 0u);
    SX_REQUIRE(direct.Stats().twins == 0u && direct.Stats().hits == 0u);
}

}  // namespace

int main() {
    TestSwitchParser();
    TestAssumptionNormalizationAndDigest();
    TestSnapshotAndMatching();
    TestTwinSelectionAndCounters();
    return 0;
}
