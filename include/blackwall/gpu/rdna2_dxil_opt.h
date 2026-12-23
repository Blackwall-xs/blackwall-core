// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_native.h"

namespace blackwall::dxil {

// Issue #993: opt-in DXIL register-pressure relief and wave-uniform promotion
// passes for the RDNA2-to-DXIL lifter. The passes run on the module the
// translator built (after the optimization fixpoint) and are selected by the
// class B switch `BLACKWALL_DXIL_REG_PRESSURE` (off by default, exact `1`, read
// fresh on each lift and folded into the lift key). With the switch off no pass
// runs and the emitted container is byte for byte the one the lift produced
// before.
//
// The four passes are:
//  1. SinkStageInputs: move `dx.op.loadInput.*` stage-input reads closer to the
//     instruction that first uses them, inside the same block or into the single
//     block that dominates every use, so the input does not hold a register
//     across a long live range.
//  2. FuseCbvRowLoads: coalesce duplicate `dx.op.cbufferLoadLegacy.i32` calls
//     that name the same constant-buffer handle and row (the shape the lowering
//     emits for adjacent dword reads of one 16-byte row) into one call, keeping
//     the dominating call when the duplicates sit in different blocks.
//  3. RematerializeIntegerArithmetic: guided by CFG liveness, clone cheap pure
//     integer arithmetic (`add`, `sub`, `mul`, `and`, `or`, `xor`, shifts and
//     integer casts) immediately before uses whose live range is long, when
//     every non-constant operand is already live at the clone site, so the
//     original value's live range shrinks without extending another value's.
//  4. PromoteWaveUniformValues: prove which scalar values are wave-uniform
//     (constants, uniform constant-buffer loads and handles, pure arithmetic
//     over uniform operands, uniform phis under uniform control flow and values
//     that already pass through `dx.op.waveReadLaneFirst`) and route them
//     through `dx.op.waveReadLaneFirst` so host compilers can allocate hardware
//     uniform registers instead of VGPRs and scratch spills.
//
// Every pass is sound by construction: a moved read is side-effect free and
// its operands dominate its new site, a fused row load has identical handle and
// row operands and the surviving call dominates every rewritten use, a
// rematerialized instruction is an exact copy of the original with identical
// operands, and a promoted value is proven wave-uniform so reading the first
// active lane's value is the value itself.

struct RegisterPressureReport {
    uint32_t stage_inputs_sunk = 0;
    uint32_t cbv_rows_fused = 0;
    uint32_t integers_rematerialized = 0;
    uint32_t wave_uniform_promoted = 0;

    uint32_t total() const noexcept {
        return stage_inputs_sunk + cbv_rows_fused + integers_rematerialized +
               wave_uniform_promoted;
    }
};

// The minimum flattened instruction span of a value's live range before the
// rematerialization pass clones it at a use site. A value whose definition and
// last use sit closer than this is left alone so the pass does not grow the
// module for short live ranges.
inline constexpr uint32_t kRematLiveRangeThreshold = 8;

// Issue #993 class B switch. Exact `1` only, read fresh on each lift.
inline constexpr const char* kDxilRegPressureEnvVar = "BLACKWALL_DXIL_REG_PRESSURE";
bool DxilRegPressureEnabled() noexcept;

class DxilRegPressureOptimizer {
public:
    explicit DxilRegPressureOptimizer(BitcodeModule& module) : module_(module) {}

    // Each pass returns how many changes it made and accumulates into the
    // report `report()` carries. A second call on a settled module returns 0.
    size_t SinkStageInputs();
    size_t FuseCbvRowLoads();
    size_t RematerializeIntegerArithmetic();
    size_t PromoteWaveUniformValues();

    // Runs the four passes in the order above.
    size_t Run();

    const RegisterPressureReport& report() const noexcept { return report_; }
    RegisterPressureReport& report() noexcept { return report_; }

private:
    bool BlockDropped(size_t block) const;
    std::vector<size_t> Successors(size_t block) const;
    // Per-block dominance matrix over the module's blocks: `dom[b][a]` is true
    // when block `a` dominates block `b` in the body that contains them.
    std::vector<std::vector<uint8_t>> ComputeDominators() const;
    std::string FunctionName(uint32_t func_id) const;

    BitcodeModule& module_;
    RegisterPressureReport report_{};
};

}  // namespace blackwall::dxil

// Issue #994: opt-in DXIL passes that remove redundant group barriers proven
// unnecessary by LDS read/write dataflow, elide monotonic waveAnyTrue checks
// and hoist uniform lane-0 broadcasts out of divergent blocks, parallelize
// thread-0-only LDS clear loops across the full wave, and fuse/hoist duplicate
// cross-half wave exchanges. The whole set sits behind the class B switch
// BLACKWALL_DXIL_BARRIER_LDS (exact "1", off by default); with the switch off
// a lift never calls these passes and its DXIL bytes are unchanged.

namespace blackwall::gpu {

inline constexpr const char* kDxilBarrierLdsEnv = "BLACKWALL_DXIL_BARRIER_LDS";

// Pure parser: exact "1" arms the passes; unset, empty or any other value
// leaves them off.
bool DxilBarrierLdsEnabled(const char* env_value) noexcept;

// Reads kDxilBarrierLdsEnv fresh on every call.
bool DxilBarrierLdsEnabled() noexcept;

struct DxilBarrierLdsReport {
    uint32_t barriers_elided = 0;
    uint32_t wave_any_true_elided = 0;
    uint32_t broadcasts_hoisted = 0;
    uint32_t lds_clears_parallelized = 0;
    uint32_t wave_exchanges_fused = 0;
};

// Removes dx.op.barrier calls that separate no cross-lane LDS write/read
// hazard (and are not needed for another memory fence). Required barriers
// across genuine cross-lane LDS writes and reads are kept.
size_t ElideRedundantBarriers(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);

// Eliminates duplicate monotonic dx.op.waveAnyTrue checks dominated by an
// earlier check on the same predicate, and folds checks on a path dominated by
// a true or false result to that constant.
size_t ElideMonotonicWaveAnyTrue(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);

// Hoists uniform dx.op.waveReadLaneFirst lane-0 broadcasts out of divergent
// blocks to the nearest dominating point where the operand is available.
size_t HoistUniformLaneBroadcasts(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);

// Fuses duplicate dx.op.waveReadLaneAt/WaveReadLaneFirst exchanges with the
// same operands into the first result along dominance order.
size_t FuseCrossHalfWaveExchanges(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);

// Rewrites a thread-0-only loop that clears group-shared memory into a
// per-lane strided clear over the whole wave (lane index start, wave lane
// count step) and drops the lane-0 guard.
size_t ParallelizeSerialLdsClears(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);

// Runs every pass in a fixed order and sweeps unused declarations.
size_t RunDxilBarrierLdsPasses(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);

// Issue #1075: opt-in DXIL store-provenance and finite legacy-multiply passes.
// Both sit behind class B switches (exact "1", off by default, read fresh on
// each lift and folded into the lift key), so with a switch off no pass runs
// and the emitted container is byte for byte the one the lift produced before.
//
// The store-provenance analysis tracks a per-shader footprint for every UAV
// store (dx.op.rawBufferStore.i32) and group-shared store: the resource or LDS
// root the write names, its byte size and its byte offset when the offset is a
// constant expression. A write that a later write to the same proven footprint
// overwrites before any read can observe it is dead and is removed; a UAV-only
// barrier whose adjacent accesses name disjoint footprints fences nothing and
// is removed too. Anything the analysis cannot bound (an unknown handle, a
// symbolic offset, an unrecognised memory call) keeps the store or barrier.
//
// The finite legacy-multiply pass propagates finite-operand facts through the
// module (finite f32 constants, saturate and rounding results, integer to
// float conversions, selects and phis over finite arms and the safe unary and
// binary float forms) and folds the guard scaffolding EmitLegacyMulGuard
// emits for v_mul_legacy_f32 (0 * Inf = 0) back to the native fmul when both
// operands of the multiply are proven finite.
inline constexpr const char* kDxilStoreProvenanceEnv =
    "BLACKWALL_DXIL_STORE_PROVENANCE";
inline constexpr const char* kDxilFiniteLegacyMulEnv =
    "BLACKWALL_DXIL_FINITE_LEGACY_MUL";

// Pure parsers: exact "1" arms the pass; unset, empty or any other value
// leaves it off.
bool DxilStoreProvenanceEnabled(const char* env_value) noexcept;
bool DxilFiniteLegacyMulEnabled(const char* env_value) noexcept;
// Read their switches fresh on every call.
bool DxilStoreProvenanceEnabled() noexcept;
bool DxilFiniteLegacyMulEnabled() noexcept;

struct DxilStoreProvenanceReport {
    uint32_t stores_analyzed = 0;
    uint32_t stores_elided = 0;
    uint32_t uav_barriers_elided = 0;
};

struct DxilFiniteLegacyMulReport {
    uint32_t values_proven_finite = 0;
    uint32_t legacy_muls_simplified = 0;
};

// Emits the legacy-multiply guard scaffolding for the f32 multiply of `a` and
// `b` in `block`: the product, the bit tests that recognise a zero operand
// beside an infinite one, and the select that answers zero for that pair, as
// v_mul_legacy_f32 defines 0 * Inf = 0. Returns the guarded f32 result.
dxil::V EmitLegacyMulGuard(dxil::BitcodeModule& mod, size_t block, dxil::V a,
                           dxil::V b);

// Removes stores a later store to the same proven footprint overwrites before
// any read can observe them.
size_t ElideRedundantStores(dxil::BitcodeModule& mod, DxilStoreProvenanceReport* report);
// Removes UAV-only barriers whose adjacent accesses are proven disjoint.
size_t ElideDisjointUavBarriers(dxil::BitcodeModule& mod,
                                DxilStoreProvenanceReport* report);
// Runs both store-provenance passes in a fixed order and sweeps unused
// declarations.
size_t RunDxilStoreProvenancePasses(dxil::BitcodeModule& mod,
                                    DxilStoreProvenanceReport* report);

// Propagates finite-operand facts and folds the legacy-multiply guard
// scaffolding to a native fmul when both operands are proven finite.
size_t SimplifyFiniteLegacyMuls(dxil::BitcodeModule& mod,
                                DxilFiniteLegacyMulReport* report);
size_t RunDxilFiniteLegacyMulPasses(dxil::BitcodeModule& mod,
                                    DxilFiniteLegacyMulReport* report);

// Issue #1008: opt-in compute wave-plan uniform split.  A 64-lane compute
// program that touches neither the other half of its wave, group-shared
// memory, nor a scalar register is independent across the two 32-lane halves
// and can run as two native 32-lane waves instead of the paired mapping that
// executes both halves in one thread.  The class B switch
// BLACKWALL_COMPUTE_WAVE_PLAN_SPLIT (exact "1", off by default) arms the
// selection; with it off the caller's pairing and the emitted bytes are
// unchanged.
inline constexpr const char* kComputeWavePlanSplitEnv = "BLACKWALL_COMPUTE_WAVE_PLAN_SPLIT";

bool ComputeWavePlanSplitEnabled(const char* env_value) noexcept;
bool ComputeWavePlanSplitEnabled() noexcept;

struct ComputeWavePlan {
    enum class Choice : uint8_t {
        kKeepPaired = 0,
        kUniformSplit = 1,
    };

    Choice choice = Choice::kKeepPaired;
    bool eligible = false;
    bool decode_ok = false;
    uint32_t cross_half_ops = 0;
    uint32_t lds_ops = 0;
    uint32_t scalar_writes = 0;

    bool UniformSplit() const noexcept { return eligible && choice == Choice::kUniformSplit; }
};

// Analyses a decoded RDNA2 program's SSA IR for the three independence facts:
// operations that cross the 32-lane halves, group-shared LDS usage and scalar
// register writes.  A 64-lane compute program with none of them qualifies.
ComputeWavePlan AnalyzeComputeWavePlan(const rdna2::IrProgram& ir, bool is_compute_wave64) noexcept;
ComputeWavePlan AnalyzeComputeWavePlan(const rdna2::NativeProgram& program);

// Issue #1008: opt-in software-lowered BVH RayNodes fallback.  When the host
// ray query is unavailable or disabled, a BVH traversal lowers to a bounded
// walk over box and triangle nodes read with raw buffer loads instead of
// dx.op.allocateRayQuery/rayQuery_*.  The class B switch
// BLACKWALL_BVH_SOFTWARE_RAYNODES (exact "1", off by default) disables the
// hardware path; LiftOptions::host_ray_query_available=false selects the same
// fallback for a host without RayQuery.  Null or empty TLAS input sanitizes to
// a zero node count and a miss.
inline constexpr const char* kBvhSoftwareRayNodesEnv = "BLACKWALL_BVH_SOFTWARE_RAYNODES";

bool BvhSoftwareRayNodesEnabled(const char* env_value) noexcept;
bool BvhSoftwareRayNodesEnabled() noexcept;

struct RayNodes {
    enum class Mode : uint8_t {
        kHardwareRayQuery = 0,
        kLowered = 1,
    };

    // The named software-lowered mode, `RayNodes::Lowered`.
    static constexpr Mode Lowered = Mode::kLowered;

    // The software node layout, in bytes: a 32-byte header whose first dword
    // is the node count, then fixed 96-byte nodes (six bounds floats, a kind,
    // a payload word and nine inline triangle vertex floats).
    static constexpr uint32_t kHeaderBytes = 32;
    static constexpr uint32_t kNodeStrideBytes = 96;
    static constexpr uint32_t kKindWordOffset = 24;
    static constexpr uint32_t kTriangleWordOffset = 32;
    static constexpr uint32_t kMaxNodes = 256;

    static Mode Resolve(bool host_ray_query_available, bool disabled_by_switch) noexcept;
    static Mode ResolveForHost(bool host_ray_query_available) noexcept;
    static bool UsesSoftwareLowering(bool host_ray_query_available, bool disabled_by_switch) noexcept;
    static const char* ModeName(Mode mode) noexcept;

    // Null-TLAS sanitization: an absent address, an empty node table and a
    // table past kMaxNodes all answer zero nodes, which the lowered walk reads
    // as a miss without touching node memory.
    static uint32_t SanitizeNodeCount(uint64_t tlas_address, uint32_t declared_nodes) noexcept;

    // The result the software walk reports: the hit status (1 hit, 0 miss),
    // the best distance (the ray tmax on a miss), the barycentrics of the
    // winning triangle, and the node word reads the walk performed.  A read
    // past the supplied TLAS buffer is counted in `out_of_bounds_reads` instead
    // of touching memory.
    struct WalkResult {
        uint32_t status = 0;
        float best = 0.0f;
        float bary_u = 0.0f;
        float bary_v = 0.0f;
        uint32_t node_dwords_read = 0;
        uint32_t out_of_bounds_reads = 0;
    };

    // Host reference rule of the software-lowered walk, the rule the DXIL the
    // lifter emits repeats over DXIL values (issue #1008, issue #1059).  A zero
    // node count bypasses the walk with a miss and reads no node word; a node
    // count of one or more tests each fixed 96-byte node in order (slab box,
    // then Moller-Trumbore when the kind word is 1) and reports the values
    // after the final iteration, so a hit on the last node is kept.  The TLAS
    // buffer is `tlas` (`tlas_words` dwords from the header onward): the header
    // dword 0 carries the node count, nodes start at kHeaderBytes and every
    // word is read at its fixed byte offset.
    static WalkResult SoftwareWalk(uint32_t node_count, const float* origin,
                                   const float* dir, float tmax, const uint32_t* tlas,
                                   uint32_t tlas_words) noexcept;
};

}  // namespace blackwall::gpu
