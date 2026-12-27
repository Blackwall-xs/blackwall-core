// Issue #1219 - COM cache-record residency record and created-state ceiling.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Device-free checks over the COM cache-record record the shim uses to track,
// reuse and sweep the states its cache-record path created:
//
//   1. The created-state ceiling parser accepts a plain positive decimal only
//      and keeps zero for anything that does not name a ceiling.
//   2. Admit counts a new key as a creation, answers a held key as a reuse
//      without counting, refuses a new key at the ceiling, and Rollback takes
//      a failed creation back so it neither spends the ceiling nor stays held.
//   3. A state a frame draws with survives a sweep while the undrawn cold ones
//      are released in creation order, a persist refusal keeps its state, and
//      a released key can be created again under the ceiling.
//   4. Issue #1221: the pre-translation cache-record key is stable for one raw
//      description and changes when any raw stage digest, target format or
//      sample field changes, so the early lookup before translation names the
//      same record the creation admitted.

#include "sx_check.h"

#include <cstdint>
#include <vector>

#include "blackwall/gpu/pipeline_pool.h"

namespace {

using blackwall::gpu::ComCacheRecordStats;
using blackwall::gpu::ComGraphicsCacheKeyInputs;
using blackwall::gpu::ComGraphicsCacheRecordKey;
using blackwall::gpu::ComPsoCacheRecord;

void TestCeilingParser() {
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue(nullptr) == 0u);
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue("") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue("0") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue("8192") == 8192u);
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue(" 8192") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue("12x") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue("-1") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoCreatedCeilingFromValue("99999999999") == 10000000u);
}

void TestAdmitReuseAndCeiling() {
    ComPsoCacheRecord record(/*resident_ceiling=*/4096, /*created_ceiling=*/3);
    SX_REQUIRE(record.created_ceiling() == 3u);
    SX_REQUIRE(!record.CeilingReached());
    SX_REQUIRE(!record.ShouldSweep());

    SX_REQUIRE(record.Admit(0xA) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.Holds(0xA));
    SX_REQUIRE(record.created() == 1u);
    // A held key is answered from the record and never counts as a creation.
    SX_REQUIRE(record.Admit(0xA) == ComPsoCacheRecord::Decision::kReuse);
    SX_REQUIRE(record.created() == 1u);

    SX_REQUIRE(record.Admit(0xB) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.Admit(0xC) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.created() == 3u);
    SX_REQUIRE(record.CeilingReached());
    // At the ceiling a new key is refused, but a held one is still a reuse.
    SX_REQUIRE(record.Admit(0xD) == ComPsoCacheRecord::Decision::kRefused);
    SX_REQUIRE(!record.Holds(0xD));
    SX_REQUIRE(record.Admit(0xA) == ComPsoCacheRecord::Decision::kReuse);

    // A creation that failed rolls back: it frees the ceiling slot and the key.
    record.Rollback(0xC);
    SX_REQUIRE(!record.Holds(0xC));
    SX_REQUIRE(record.created() == 2u);
    SX_REQUIRE(!record.CeilingReached());
    SX_REQUIRE(record.Admit(0xD) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.created() == 3u);
    // A second rollback of the same key changes nothing.
    record.Rollback(0xC);
    SX_REQUIRE(record.created() == 3u);

    // Zero turns the ceiling off: a new key is created again.
    record.SetCreatedCeiling(0);
    SX_REQUIRE(!record.CeilingReached());
    SX_REQUIRE(record.Admit(0xE) == ComPsoCacheRecord::Decision::kCreate);

    const ComCacheRecordStats stats = record.Stats();
    SX_REQUIRE(stats.created == 4u);
    SX_REQUIRE(stats.reused == 2u);
    SX_REQUIRE(stats.ceiling_refused == 1u);
    SX_REQUIRE(stats.resident == 4u);
    SX_REQUIRE(stats.swept == 0u);
}

void TestSweepReleasesColdAndKeepsDrawn() {
    // Resident ceiling 2, no created ceiling, one cold sweep of grace.
    ComPsoCacheRecord record(/*resident_ceiling=*/2, /*created_ceiling=*/0,
                             /*cold_after_sweeps=*/1);
    for (uint64_t key = 1; key <= 4; ++key) {
        SX_REQUIRE(record.Admit(key) == ComPsoCacheRecord::Decision::kCreate);
    }
    SX_REQUIRE(record.created() == 4u);
    SX_REQUIRE(record.ShouldSweep());

    std::vector<uint64_t> persisted;
    std::vector<uint64_t> released;
    auto persist_all = [&persisted](uint64_t key) {
        persisted.push_back(key);
        return true;
    };
    auto release = [&released](uint64_t key) { released.push_back(key); };

    // First sweep opens the window: every state is still hot.
    SX_REQUIRE(record.Sweep(persist_all, release).evicted == 0u);
    SX_REQUIRE(released.empty());
    SX_REQUIRE(record.Stats().resident == 4u);

    // Key 4 is drawn with, so the next sweep may only name 1 and 2, the two
    // oldest undrawn states over the ceiling.
    record.MarkDrawn(4);
    const blackwall::gpu::PsoEvictionOutcome outcome = record.Sweep(persist_all, release);
    SX_REQUIRE(outcome.considered == 2u);
    SX_REQUIRE(outcome.evicted == 2u);
    SX_REQUIRE(outcome.persist_failed == 0u);
    SX_REQUIRE(released.size() == 2u);
    SX_REQUIRE(released[0] == 1u);
    SX_REQUIRE(released[1] == 2u);
    SX_REQUIRE(!record.Holds(1u));
    SX_REQUIRE(!record.Holds(2u));
    SX_REQUIRE(record.Holds(3u));
    SX_REQUIRE(record.Holds(4u));
    SX_REQUIRE(record.created() == 4u);

    ComCacheRecordStats stats = record.Stats();
    SX_REQUIRE(stats.swept == 2u);
    SX_REQUIRE(stats.resident == 2u);

    // A state a sweep persisted but could not write stays held and counted.
    SX_REQUIRE(record.Admit(5u) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.Admit(6u) == ComPsoCacheRecord::Decision::kCreate);
    std::vector<uint64_t> failed;
    const blackwall::gpu::PsoEvictionOutcome kept = record.Sweep(
        [&failed](uint64_t key) {
            if (key == 3u) {
                failed.push_back(key);
                return false;
            }
            return true;
        },
        [](uint64_t) {});
    SX_REQUIRE(kept.evicted >= 1u);
    SX_REQUIRE(kept.persist_failed == 1u);
    SX_REQUIRE(failed.size() == 1u && failed[0] == 3u);
    SX_REQUIRE(record.Holds(3u));
    SX_REQUIRE(record.Stats().persist_failed == 1u);

    // A released key can be created again, and the created count still climbs.
    const uint64_t before = record.created();
    SX_REQUIRE(record.Admit(1u) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.created() == before + 1u);
    SX_REQUIRE(record.Holds(1u));
}

void TestPreTranslationCacheRecordKey() {
    ComGraphicsCacheKeyInputs base{};
    base.stage_digests[0] = 0x1111u;
    base.stage_digests[1] = 0x2222u;
    base.render_target_count = 2u;
    base.rtv_formats[0] = 28u;
    base.rtv_formats[1] = 10u;
    base.rtv_formats[2] = 99u;  // past render_target_count, must not be folded
    base.dsv_format = 40u;
    base.sample_count = 1u;
    base.root_signature_digest = 0x3333u;
    const uint64_t key = ComGraphicsCacheRecordKey(base);
    SX_REQUIRE(key != 0u);
    SX_REQUIRE(ComGraphicsCacheRecordKey(base) == key);

    // A target slot past the count is not part of the state.
    ComGraphicsCacheKeyInputs extra_slot = base;
    extra_slot.rtv_formats[2] = 123u;
    SX_REQUIRE(ComGraphicsCacheRecordKey(extra_slot) == key);

    // Every folded input changes the key.
    for (int stage = 0; stage < 5; ++stage) {
        ComGraphicsCacheKeyInputs changed = base;
        changed.stage_digests[stage] ^= 0xFF00u;
        SX_REQUIRE(ComGraphicsCacheRecordKey(changed) != key);
    }
    ComGraphicsCacheKeyInputs changed = base;
    changed.render_target_count = 1u;
    SX_REQUIRE(ComGraphicsCacheRecordKey(changed) != key);
    changed = base;
    changed.rtv_formats[1] = 11u;
    SX_REQUIRE(ComGraphicsCacheRecordKey(changed) != key);
    changed = base;
    changed.dsv_format = 41u;
    SX_REQUIRE(ComGraphicsCacheRecordKey(changed) != key);
    changed = base;
    changed.sample_count = 2u;
    SX_REQUIRE(ComGraphicsCacheRecordKey(changed) != key);
    changed = base;
    changed.root_signature_digest = 0x4444u;
    SX_REQUIRE(ComGraphicsCacheRecordKey(changed) != key);
}

}  // namespace

int main() {
    TestCeilingParser();
    TestAdmitReuseAndCeiling();
    TestSweepReleasesColdAndKeepsDrawn();
    TestPreTranslationCacheRecordKey();
    return 0;
}
