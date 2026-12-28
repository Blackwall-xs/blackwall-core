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
//   5. Issue #1235: the pipeline-cache description record's pre-translation key
//      is stable for one raw record and changes with any stage block, shape
//      word or signature; issue #1241 removed the two leading structure
//      blocks, the copied metadata and the record size word from the key, so a
//      repeated identical record increments reuse and not created. The
//      record-answer classifier never counts a reuse hit as a created cache-desc
//      state while a miss and a refusal keep their counts.
//   6. Issue #1225: the record call ceiling parser and the device-free
//      cache-desc record sequence: a record call counts reuse hits and creations
//      alike, a new record past the ceiling is refused while a reuse hit is
//      still answered, and the refusal is counted separately from the
//      created-state ceiling.

#include "sx_check.h"

#include <cstdint>
#include <vector>

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/shader_ir.h"

namespace {

using blackwall::gpu::CacheDescRecordCounts;
using blackwall::gpu::ClassifyCacheDescRecordAnswer;
using blackwall::gpu::ComCacheDescKeyInputs;
using blackwall::gpu::ComCacheDescRecordKey;
using blackwall::gpu::ComCacheRecordStats;
using blackwall::gpu::ComGraphicsCacheKeyInputs;
using blackwall::gpu::ComGraphicsCacheRecordKey;
using blackwall::gpu::ComPsoCacheRecord;
using blackwall::gpu::ComSweepTargetFromValue;
using blackwall::gpu::ComSweepTargetResident;
using blackwall::gpu::ComSweepTargetSpec;
using blackwall::CacheFixedFunctionState;
using blackwall::HashCacheFixedFunctionShape;
using blackwall::HashCacheInputSignatureShape;
using blackwall::HashCacheStageMetadataShape;
using blackwall::ShaderStageMetadata;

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

void TestSweepToNamedTarget() {
    // Issue #1224: the switch parser accepts a positive decimal count or an
    // A/B fraction and leaves every invalid spelling unarmed.
    ComSweepTargetSpec spec = ComSweepTargetFromValue(nullptr);
    SX_REQUIRE(!spec.armed());
    SX_REQUIRE(!ComSweepTargetFromValue("").armed());
    SX_REQUIRE(!ComSweepTargetFromValue("0").armed());
    SX_REQUIRE(!ComSweepTargetFromValue("0/4").armed());
    SX_REQUIRE(!ComSweepTargetFromValue("1/0").armed());
    SX_REQUIRE(!ComSweepTargetFromValue("4/3").armed());
    SX_REQUIRE(!ComSweepTargetFromValue("1/4x").armed());
    SX_REQUIRE(!ComSweepTargetFromValue(" 128").armed());
    SX_REQUIRE(!ComSweepTargetFromValue("1000001").armed());
    spec = ComSweepTargetFromValue("128");
    SX_REQUIRE(spec.armed());
    SX_REQUIRE(spec.kind == ComSweepTargetSpec::Kind::kCount);
    SX_REQUIRE(ComSweepTargetResident(spec, 512u) == 128u);
    spec = ComSweepTargetFromValue("1/4");
    SX_REQUIRE(spec.armed());
    SX_REQUIRE(spec.kind == ComSweepTargetSpec::Kind::kFraction);
    SX_REQUIRE(ComSweepTargetResident(spec, 512u) == 128u);
    SX_REQUIRE(ComSweepTargetResident(spec, 5u) == 2u);  // rounded up

    // A 512 state resident set swept against a quarter target: the first
    // sweep opens the window, the second names the oldest undrawn states down
    // to the target, leaves the states drawn since the first sweep and keeps a
    // state whose persist write failed.
    ComPsoCacheRecord record(/*resident_ceiling=*/4096, /*created_ceiling=*/0,
                             /*cold_after_sweeps=*/1);
    record.SetSweepTarget(ComSweepTargetFromValue("1/4"));
    SX_REQUIRE(record.sweep_target().armed());
    for (uint64_t key = 1; key <= 512u; ++key) {
        SX_REQUIRE(record.Admit(key) == ComPsoCacheRecord::Decision::kCreate);
    }
    SX_REQUIRE(record.ShouldSweep());
    SX_REQUIRE(record.Stats().resident == 512u);

    std::vector<uint64_t> released;
    auto persist_all = [](uint64_t) { return true; };
    auto release = [&released](uint64_t key) { released.push_back(key); };
    SX_REQUIRE(record.Sweep(persist_all, release).evicted == 0u);
    SX_REQUIRE(released.empty());

    // Keys 510 to 512 were drawn since the last sweep and must survive.
    record.MarkDrawn(510u);
    record.MarkDrawn(511u);
    record.MarkDrawn(512u);
    const blackwall::gpu::PsoEvictionOutcome outcome = record.Sweep(
        [](uint64_t key) { return key != 7u; }, release);
    SX_REQUIRE(outcome.considered == 384u);
    SX_REQUIRE(outcome.evicted == 383u);
    SX_REQUIRE(outcome.persist_failed == 1u);
    SX_REQUIRE(released.size() == 383u);
    SX_REQUIRE(!record.Holds(1u));
    SX_REQUIRE(record.Holds(7u));  // persist refused: kept resident
    SX_REQUIRE(record.Holds(510u));
    SX_REQUIRE(record.Holds(511u));
    SX_REQUIRE(record.Holds(512u));

    const ComCacheRecordStats stats = record.Stats();
    SX_REQUIRE(stats.sweep_resident_before == 512u);
    SX_REQUIRE(stats.sweep_resident_after == 129u);
    SX_REQUIRE(stats.sweep_evicted == 383u);
    SX_REQUIRE(stats.sweep_refused == 1u);
    SX_REQUIRE(stats.sweep_target == 128u);
    SX_REQUIRE(stats.resident == 129u);

    // An explicit positive count is the other target form. Below the target
    // the trigger is the residency ceiling it always was, and the sweep aims
    // for the named count.
    ComPsoCacheRecord counted(/*resident_ceiling=*/4096, /*created_ceiling=*/0,
                              /*cold_after_sweeps=*/1);
    counted.SetSweepTarget(ComSweepTargetFromValue("16"));
    for (uint64_t key = 1; key <= 32u; ++key) {
        SX_REQUIRE(counted.Admit(key) == ComPsoCacheRecord::Decision::kCreate);
    }
    SX_REQUIRE(counted.Sweep(persist_all, release).evicted == 0u);
    const blackwall::gpu::PsoEvictionOutcome counted_outcome =
        counted.Sweep(persist_all, release);
    SX_REQUIRE(counted_outcome.evicted == 16u);
    SX_REQUIRE(counted.Stats().sweep_target == 16u);
    SX_REQUIRE(counted.Stats().sweep_resident_before == 32u);
    SX_REQUIRE(counted.Stats().sweep_resident_after == 16u);

    // The eviction cap bounds one sweep: 600 states down to one can release at
    // most kComSweepMaxEvictions here.
    ComPsoCacheRecord capped(/*resident_ceiling=*/4096, /*created_ceiling=*/0,
                             /*cold_after_sweeps=*/0);
    capped.SetSweepTarget(ComSweepTargetFromValue("1"));
    for (uint64_t key = 1; key <= 600u; ++key) {
        SX_REQUIRE(capped.Admit(key) == ComPsoCacheRecord::Decision::kCreate);
    }
    SX_REQUIRE(capped.Sweep(persist_all, release).evicted ==
               blackwall::gpu::kComSweepMaxEvictions);

    // Below an explicit target the trigger is unchanged and stays quiet on the
    // residency rule.
    ComPsoCacheRecord quiet(/*resident_ceiling=*/4096, /*created_ceiling=*/0,
                            /*cold_after_sweeps=*/1);
    quiet.SetSweepTarget(ComSweepTargetFromValue("100"));
    for (uint64_t key = 1; key <= 10u; ++key) {
        SX_REQUIRE(quiet.Admit(key) == ComPsoCacheRecord::Decision::kCreate);
    }
    SX_REQUIRE(!quiet.ShouldSweep());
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

void TestCacheDescRecordKey() {
    // Issue #1241: the key carries only the stable identity fields: root
    // signature, stage-slot block count and code digests/sizes, and the
    // fixed-function shape. This is the input a record whose two leading
    // structure blocks and copied metadata changed between requests produces.
    ComCacheDescKeyInputs base{};
    base.root_signature_digest = 0x5555u;
    base.block_count = 2u;
    base.code_digests[0] = 0x1111u;
    base.code_sizes[0] = 64u;
    base.code_digests[1] = 0x3333u;
    base.code_sizes[1] = 128u;
    base.render_target_count = 1u;
    base.rtv_formats[0] = 28u;
    base.dsv_format = 0u;
    base.sample_count = 1u;
    const uint64_t key = ComCacheDescRecordKey(base);
    SX_REQUIRE(key != 0u);
    SX_REQUIRE(ComCacheDescRecordKey(base) == key);

    // A block past the block count is not part of the record.
    ComCacheDescKeyInputs extra_block = base;
    extra_block.code_digests[2] = 0x7777u;
    extra_block.code_sizes[2] = 4096u;
    SX_REQUIRE(ComCacheDescRecordKey(extra_block) == key);

    // A shape word past the render target count is ignored.
    ComCacheDescKeyInputs extra_target = base;
    extra_target.rtv_formats[1] = 99u;
    SX_REQUIRE(ComCacheDescRecordKey(extra_target) == key);

    // Every folded input changes the key.
    ComCacheDescKeyInputs changed = base;
    changed.root_signature_digest = 0x5556u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    changed = base;
    changed.block_count = 1u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    for (int block = 0; block < 2; ++block) {
        changed = base;
        changed.code_digests[block] ^= 0xFFu;
        SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
        changed = base;
        changed.code_sizes[block] += 1u;
        SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    }
    changed = base;
    changed.render_target_count = 2u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    changed = base;
    changed.rtv_formats[0] = 29u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    changed = base;
    changed.dsv_format = 41u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    changed = base;
    changed.sample_count = 2u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);

    // Issue #1261: the decoded state inputs are folded too, so distinct
    // fixed-function, input-signature or stage-metadata shapes never collide.
    changed = base;
    changed.fixed_function_digest = 0x9999u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    changed = base;
    changed.input_signature_digest = 0x9999u;
    SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    for (int block = 0; block < 2; ++block) {
        changed = base;
        changed.stage_metadata_digests[block] = 0x9999u;
        SX_REQUIRE(ComCacheDescRecordKey(changed) != key);
    }
    // A metadata digest past the stage block count is ignored.
    ComCacheDescKeyInputs extra_meta = base;
    extra_meta.stage_metadata_digests[2] = 0x9999u;
    SX_REQUIRE(ComCacheDescRecordKey(extra_meta) == key);
}

void TestDecodedStateInputDigests() {
    // Issue #1261: distinct decoded fixed-function states never share a shape
    // digest, while the decode accounting fields the key does not depend on
    // change nothing.
    CacheFixedFunctionState fx{};
    fx.fill_mode = 1u;
    fx.cull_mode = 2u;
    fx.depth_enable = 1u;
    fx.depth_func = 7u;
    fx.num_render_targets = 2u;
    fx.rtv_formats[0] = 28u;
    fx.rtv_formats[1] = 10u;
    fx.dsv_format = 40u;
    fx.sample_count = 1u;
    fx.primitive_topology_type = 3u;
    fx.blend_targets[0].blend_enable = 1u;
    fx.blend_targets[0].src_blend = 1u;
    fx.blend_targets[7].write_mask = 0x0Fu;
    const uint64_t fx_digest = HashCacheFixedFunctionShape(fx);
    SX_REQUIRE(fx_digest != 0u);
    SX_REQUIRE(HashCacheFixedFunctionShape(fx) == fx_digest);
    CacheFixedFunctionState fx_counters = fx;
    fx_counters.decoded_fields = 9u;
    fx_counters.defaulted_fields = 3u;
    SX_REQUIRE(HashCacheFixedFunctionShape(fx_counters) == fx_digest);

    CacheFixedFunctionState fx_other = fx;
    fx_other.blend_targets[0].blend_enable = 2u;
    SX_REQUIRE(HashCacheFixedFunctionShape(fx_other) != fx_digest);
    fx_other = fx;
    fx_other.depth_func = 8u;
    SX_REQUIRE(HashCacheFixedFunctionShape(fx_other) != fx_digest);
    fx_other = fx;
    fx_other.cull_mode = 3u;
    SX_REQUIRE(HashCacheFixedFunctionShape(fx_other) != fx_digest);
    fx_other = fx;
    fx_other.sample_quality = 1u;
    SX_REQUIRE(HashCacheFixedFunctionShape(fx_other) != fx_digest);

    // Input-signature shape: every element field and the order are part of
    // the key, and a repeated list hashes the same.
    std::vector<blackwall::rdna2::CacheInputElement> sig;
    blackwall::rdna2::CacheInputElement position;
    position.name = "POSITION";
    position.index = 0u;
    position.format = 6u;
    position.offset = 0u;
    blackwall::rdna2::CacheInputElement texcoord;
    texcoord.name = "TEXCOORD";
    texcoord.index = 0u;
    texcoord.format = 34u;
    texcoord.offset = 12u;
    sig.push_back(position);
    sig.push_back(texcoord);
    const uint64_t sig_digest = HashCacheInputSignatureShape(sig);
    SX_REQUIRE(sig_digest != 0u);
    SX_REQUIRE(HashCacheInputSignatureShape(sig) == sig_digest);
    std::vector<blackwall::rdna2::CacheInputElement> sig_changed = sig;
    sig_changed[1].offset = 16u;
    SX_REQUIRE(HashCacheInputSignatureShape(sig_changed) != sig_digest);
    sig_changed = sig;
    sig_changed[0].format = 7u;
    SX_REQUIRE(HashCacheInputSignatureShape(sig_changed) != sig_digest);
    sig_changed = sig;
    sig_changed[1].name = "COLOR";
    SX_REQUIRE(HashCacheInputSignatureShape(sig_changed) != sig_digest);
    sig_changed = sig;
    std::swap(sig_changed[0], sig_changed[1]);
    SX_REQUIRE(HashCacheInputSignatureShape(sig_changed) != sig_digest);

    // Stage-metadata shape: the root layout rows, used rows and stage
    // signature are all part of the key.
    ShaderStageMetadata meta{};
    blackwall::rdna2::RootLayoutEntry root{};
    root.root_type = 1u;
    root.table_offset = 2u;
    root.register_space = 3u;
    meta.layout.push_back(root);
    blackwall::rdna2::UsedResourceEntry used{};
    used.resource_type = 1u;
    used.root_type = 2u;
    used.table_offset = 4u;
    used.lower_bound = 5u;
    meta.used.push_back(used);
    meta.signature = {0x44u, 0x58u, 0x42u, 0x43u, 1u, 2u, 3u, 4u};
    const uint64_t meta_digest = HashCacheStageMetadataShape(meta);
    SX_REQUIRE(meta_digest != 0u);
    SX_REQUIRE(HashCacheStageMetadataShape(meta) == meta_digest);
    ShaderStageMetadata meta_changed = meta;
    meta_changed.layout[0].register_space = 4u;
    SX_REQUIRE(HashCacheStageMetadataShape(meta_changed) != meta_digest);
    meta_changed = meta;
    meta_changed.used[0].lower_bound = 9u;
    SX_REQUIRE(HashCacheStageMetadataShape(meta_changed) != meta_digest);
    meta_changed = meta;
    meta_changed.signature[4] = 0x99u;
    SX_REQUIRE(HashCacheStageMetadataShape(meta_changed) != meta_digest);

    // Distinct state inputs never collide on one record key, while repeating
    // the same inputs always produces the same key and admits once.
    ComCacheDescKeyInputs base{};
    base.block_count = 1u;
    base.code_digests[0] = 0x1234u;
    base.code_sizes[0] = 64u;
    base.fixed_function_digest = fx_digest;
    base.input_signature_digest = sig_digest;
    base.stage_metadata_digests[0] = meta_digest;
    base.render_target_count = 1u;
    base.rtv_formats[0] = 28u;
    base.sample_count = 1u;
    const uint64_t base_key = ComCacheDescRecordKey(base);
    std::vector<uint64_t> keys;
    keys.push_back(base_key);
    ComCacheDescKeyInputs variants[6] = {};
    for (int i = 0; i < 6; ++i) variants[i] = base;
    variants[0].fixed_function_digest = fx_digest ^ 1u;
    variants[1].input_signature_digest = sig_digest ^ 1u;
    variants[2].stage_metadata_digests[0] = meta_digest ^ 1u;
    variants[3].code_digests[0] = 0x1235u;
    variants[4].code_sizes[0] = 65u;
    variants[5].root_signature_digest = 0x7777u;
    for (int i = 0; i < 6; ++i) {
        const uint64_t key = ComCacheDescRecordKey(variants[i]);
        for (uint64_t previous : keys) SX_REQUIRE(key != previous);
        keys.push_back(key);
    }
    ComPsoCacheRecord held(4u, 8u);
    SX_REQUIRE(held.Admit(base_key) == ComPsoCacheRecord::Decision::kCreate);
    for (uint32_t repeat = 0; repeat < 3u; ++repeat) {
        SX_REQUIRE(held.Admit(ComCacheDescRecordKey(base)) ==
                   ComPsoCacheRecord::Decision::kReuse);
    }
    SX_REQUIRE(held.created() == 1u);
    SX_REQUIRE(held.Stats().reused == 3u);
}

void TestRepeatedCacheDescRecordReuses() {
    // Issue #1241: repeated identical records increment reuse and never move
    // the created count. The volatile structure blocks and metadata are not
    // key inputs, so the same stage fields and shape admit one state.
    ComCacheDescKeyInputs record{};
    record.root_signature_digest = 0x7777u;
    record.block_count = 2u;
    record.code_digests[0] = 0xAAAAu;
    record.code_sizes[0] = 256u;
    record.code_digests[1] = 0xBBBBu;
    record.code_sizes[1] = 200u;
    record.render_target_count = 1u;
    record.rtv_formats[0] = 28u;
    record.sample_count = 1u;
    const uint64_t key = ComCacheDescRecordKey(record);
    ComPsoCacheRecord held(4u, 8u);
    SX_REQUIRE(held.Admit(key) == ComPsoCacheRecord::Decision::kCreate);
    for (uint32_t repeat = 0; repeat < 4u; ++repeat) {
        SX_REQUIRE(held.Admit(ComCacheDescRecordKey(record)) ==
                   ComPsoCacheRecord::Decision::kReuse);
    }
    SX_REQUIRE(held.created() == 1u);
    SX_REQUIRE(held.Stats().reused == 4u);

    // A changed stage block is a new record and creates one more state.
    ComCacheDescKeyInputs changed = record;
    changed.code_digests[1] ^= 0x1u;
    SX_REQUIRE(held.Admit(ComCacheDescRecordKey(changed)) ==
               ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(held.created() == 2u);
}

void TestRecordCallCeiling() {
    // Issue #1225: the record call ceiling parses the same plain positive
    // decimal and turns off for anything else.
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue(nullptr) == 0u);
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue("") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue("0") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue("4096") == 4096u);
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue(" 4096") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue("12x") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue("-1") == 0u);
    SX_REQUIRE(blackwall::gpu::PsoRecordCallCeilingFromValue("99999999999") ==
               10000000u);

    // A non-record admission (the description-level path) spends neither the
    // record call ceiling nor its counter.
    ComPsoCacheRecord record(/*resident_ceiling=*/4096, /*created_ceiling=*/0);
    record.SetRecordCeiling(2);
    SX_REQUIRE(record.record_ceiling() == 2u);
    SX_REQUIRE(record.Admit(0x1) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.record_calls() == 0u);

    // The first cache-desc record call creates and spends one record call.
    bool refused_by_record_ceiling = false;
    SX_REQUIRE(record.Admit(0xA, blackwall::gpu::PsoKind::kGraphics,
                            blackwall::gpu::PsoChainRole::kNone, /*record_call=*/true,
                            &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(!refused_by_record_ceiling);
    SX_REQUIRE(record.record_calls() == 1u);

    // A reuse hit spends the second record call and is still answered.
    SX_REQUIRE(record.Admit(0xA, blackwall::gpu::PsoKind::kGraphics,
                            blackwall::gpu::PsoChainRole::kNone, /*record_call=*/true,
                            &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kReuse);
    SX_REQUIRE(!refused_by_record_ceiling);
    SX_REQUIRE(record.record_calls() == 2u);

    // At the ceiling a new record is refused before any creation, and the
    // refusal is counted on the record ceiling alone.
    SX_REQUIRE(record.Admit(0xB, blackwall::gpu::PsoKind::kGraphics,
                            blackwall::gpu::PsoChainRole::kNone, /*record_call=*/true,
                            &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kRefused);
    SX_REQUIRE(refused_by_record_ceiling);
    SX_REQUIRE(!record.Holds(0xB));
    SX_REQUIRE(record.created() == 2u);
    SX_REQUIRE(record.Stats().ceiling_refused == 0u);

    // A reuse hit is still answered at the ceiling and moves the record count
    // past the ceiling, while a new record stays refused.
    SX_REQUIRE(record.Admit(0xA, blackwall::gpu::PsoKind::kGraphics,
                            blackwall::gpu::PsoChainRole::kNone, /*record_call=*/true,
                            &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kReuse);
    SX_REQUIRE(!refused_by_record_ceiling);
    SX_REQUIRE(record.Admit(0xC, blackwall::gpu::PsoKind::kGraphics,
                            blackwall::gpu::PsoChainRole::kNone, /*record_call=*/true,
                            &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kRefused);
    SX_REQUIRE(refused_by_record_ceiling);
    ComCacheRecordStats stats = record.Stats();
    SX_REQUIRE(stats.record_calls == 3u);
    SX_REQUIRE(stats.record_ceiling_refused == 2u);
    SX_REQUIRE(stats.ceiling_refused == 0u);

    // Turning the record ceiling off lets a new record through again.
    record.SetRecordCeiling(0);
    SX_REQUIRE(record.Admit(0xD, blackwall::gpu::PsoKind::kGraphics,
                            blackwall::gpu::PsoChainRole::kNone, /*record_call=*/true,
                            &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(!refused_by_record_ceiling);
    SX_REQUIRE(record.record_calls() == 4u);

    // A created-state ceiling refusal is not a record call ceiling refusal and
    // does not move the record count.
    ComPsoCacheRecord created_capped(/*resident_ceiling=*/4096, /*created_ceiling=*/1);
    created_capped.SetRecordCeiling(8);
    SX_REQUIRE(created_capped.Admit(0x11, blackwall::gpu::PsoKind::kGraphics,
                                    blackwall::gpu::PsoChainRole::kNone,
                                    /*record_call=*/true, &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(!refused_by_record_ceiling);
    SX_REQUIRE(created_capped.Admit(0x12, blackwall::gpu::PsoKind::kGraphics,
                                    blackwall::gpu::PsoChainRole::kNone,
                                    /*record_call=*/true, &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kRefused);
    SX_REQUIRE(!refused_by_record_ceiling);
    stats = created_capped.Stats();
    SX_REQUIRE(stats.record_calls == 1u);
    SX_REQUIRE(stats.record_ceiling_refused == 0u);
    SX_REQUIRE(stats.ceiling_refused == 1u);
}

void TestCacheDescRecordAnswerCounts() {
    // Issue #1235: a reuse hit returns the held proxy and created no state, so
    // it never counts as a created cache-desc state, depth-only or not.
    const CacheDescRecordCounts reuse = ClassifyCacheDescRecordAnswer(true, true, false);
    SX_REQUIRE(!reuse.created);
    SX_REQUIRE(!reuse.depth_only);
    SX_REQUIRE(!reuse.refused);
    SX_REQUIRE(reuse.reused);
    const CacheDescRecordCounts depth_reuse = ClassifyCacheDescRecordAnswer(true, true, true);
    SX_REQUIRE(!depth_reuse.created);
    SX_REQUIRE(!depth_reuse.depth_only);
    SX_REQUIRE(depth_reuse.reused);

    // A miss that built a state keeps counting as one created record, and a
    // depth-only state counts as one created depth-only record as well.
    const CacheDescRecordCounts created = ClassifyCacheDescRecordAnswer(true, false, false);
    SX_REQUIRE(created.created);
    SX_REQUIRE(!created.depth_only);
    SX_REQUIRE(!created.reused);
    SX_REQUIRE(!created.refused);
    const CacheDescRecordCounts depth_created =
        ClassifyCacheDescRecordAnswer(true, false, true);
    SX_REQUIRE(depth_created.created);
    SX_REQUIRE(depth_created.depth_only);
    SX_REQUIRE(!depth_created.reused);

    // A refusal counts as refused only.
    const CacheDescRecordCounts refused = ClassifyCacheDescRecordAnswer(false, false, false);
    SX_REQUIRE(refused.refused);
    SX_REQUIRE(!refused.created);
    SX_REQUIRE(!refused.depth_only);
    SX_REQUIRE(!refused.reused);
    const CacheDescRecordCounts refused_reuse =
        ClassifyCacheDescRecordAnswer(false, true, true);
    SX_REQUIRE(refused_reuse.refused);
    SX_REQUIRE(!refused_reuse.created);
    SX_REQUIRE(!refused_reuse.depth_only);

    // The record itself counts one creation for a repeated key: the repeat is
    // a reuse and the created count stays put, which is the rule the shim's
    // created counter follows.
    ComPsoCacheRecord record(4u, 8u);
    const uint64_t key = ComCacheDescRecordKey(ComCacheDescKeyInputs{});
    SX_REQUIRE(record.Admit(key) == ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(record.created() == 1u);
    SX_REQUIRE(record.Admit(key) == ComPsoCacheRecord::Decision::kReuse);
    SX_REQUIRE(record.created() == 1u);
    SX_REQUIRE(record.Stats().reused == 1u);
}

}  // namespace

int main() {
    TestCeilingParser();
    TestAdmitReuseAndCeiling();
    TestSweepReleasesColdAndKeepsDrawn();
    TestSweepToNamedTarget();
    TestPreTranslationCacheRecordKey();
    TestCacheDescRecordKey();
    TestDecodedStateInputDigests();
    TestRepeatedCacheDescRecordReuses();
    TestCacheDescRecordAnswerCounts();
    TestRecordCallCeiling();
    return 0;
}
