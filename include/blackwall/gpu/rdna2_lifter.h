// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/lift_cache.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_native.h"

namespace blackwall::rdna2 {

// How much of a program's own wave the DXIL may keep.  A console program that
// runs 64 lanes per wave and a PC GPU that runs 32 need the lifter to say which
// of the two it is emitting for, and by which mapping the 64 lanes fit in 32.
//
// The two mappings differ in how many guest lanes one host thread executes, and
// so in which cross-lane forms the lowering can serve exactly.
//
// `kSplit` is stage B4's emulation: guest lanes 0-31 are one host wave and
// 32-63 the other.  A form that reads across the halves has no host wave that
// holds both of its operands, so it is refused with a stated reason.
//
// `kPaired` is stage F5's: one host wave of 32 threads covers a whole 64-lane
// guest wave and each thread executes guest lane `n` and lane `n + 32`, so both
// halves' values are live in the thread and a cross-half read is a selection
// between them.  It needs a compute program whose thread group is a whole
// number of 32-thread host waves and whose x dimension is the whole group, and
// the caller dispatches half the guest's threads per group (see
// `PairedHostThread` in `rdna2_isa.h`).
enum class Wave64Pairing : uint8_t {
    kSplit = 0,
    kPaired = 1,
};

// i322: an output row a state's consumer names that this program's own
// exports do not provide. The lift declares it - in the module's entry
// signature metadata, the container's output signature part and the PSV0
// output table, which all derive from one list - and stores nothing: the
// console pairing the consumer came from read values the producer never
// wrote, so the values are as undefined on the host as they were on the
// console, and the host needs the declaration complete to build the state at
// all. Editing a lifted container's signature part alone is refused by
// dxil.dll ("Container part 'Program Output Signature' does not match
// expected for module"), which is why the declaration happens on the lift,
// where every representation still derives from one list. The component type
// is the DXBC signature encoding (1 u32, 2 i32, 3 f32); the mask is the
// consumer's own read mask.
struct ExtraOutputRow {
    std::string name;
    uint32_t index = 0;
    uint32_t register_index = 0;
    uint32_t component_type = 3;
    uint8_t mask = 0xF;
};

struct LiftOptions {
    // The wave size the DXIL will run on: 0 follows the program, 32 asks for
    // 32-lane host waves. A 64-lane program on 32-lane waves is emulated as two
    // host waves per guest wave, which the lowering refuses where it cannot be
    // exact instead of guessing.
    uint8_t host_wave_size = 0;
    // Which of the two emulations a 64-lane program on 32-lane host waves uses.
    // It changes nothing unless `host_wave_size` is 32 and the program is a
    // 64-lane one.
    Wave64Pairing wave64_pairing = Wave64Pairing::kSplit;
    // Run the module's optimization fixpoint (constant folding, the integer
    // identities, phi and branch simplification, dead-code elimination and
    // unreachable-block removal) before the module is written.  On by default
    // from stage N10; a caller that wants the translator's own instruction
    // stream can set it false.
    bool optimize = true;

    // What a lift does with an instruction it has no DXIL lowering for.  A
    // form the table names but the lowering cannot express is never zeroed
    // silently: `kDiagnose` names it in `LiftReport::unsupported_opcodes` and
    // keeps the conservative fallback, and `kReject` refuses the whole program
    // with every such name in the error, which is what a caller that has to
    // tell a complete lowering from a partial one asks for.
    enum class UnsupportedOpcode : uint8_t {
        kDiagnose = 0,
        kReject = 1,
    };
    UnsupportedOpcode unsupported_opcode = UnsupportedOpcode::kDiagnose;

    // What a pixel program's quad helper lanes lower to (stage F25).  A console
    // pixel shader widens EXEC with `s_wqm_b32`/`s_wqm_b64` so that the whole
    // quad a live lane belongs to stays live; DXIL's own helper lanes already do
    // that for derivatives, so the default keeps the mask the program found.
    // `kImmediateExit` is the fallback for a driver whose helper lanes are not
    // kept: a wave with no live lane left at the `s_wqm` exits at once instead
    // of running the block for lanes the quad does not need.
    enum class QuadHelperLanes : uint8_t {
        kInline = 0,
        kImmediateExit = 1,
    };
    QuadHelperLanes quad_helper_lanes = QuadHelperLanes::kInline;

    // How a pixel program's heap or descriptor-table index that may differ per
    // lane is emitted (stage F25), once `pixel_binding_handles` has given the
    // program a run-time index to scalarize.  AMD's D3D12 runtime is documented to want a
    // uniform heap index in a pixel shader, so the default takes the index of
    // the wave's first active lane with `dx.op.waveReadLaneFirst` and marks the
    // handle as uniform; `kPerLane` keeps the lane's own index and the
    // non-uniform handle the console's program describes.
    enum class PixelHeapIndex : uint8_t {
        kFirstLane = 0,
        kPerLane = 1,
    };
    PixelHeapIndex pixel_heap_index = PixelHeapIndex::kFirstLane;

    // Name a pixel program's descriptors the shader-model 6.6 way
    // (`dx.op.createHandleFromBinding`) instead of the legacy per-register
    // `dx.op.createHandle`, whose index has to be a constant and so cannot carry
    // a run-time table offset at all (stage F25).  Off by default: the legacy
    // form is what a pixel shader below 6.6 uses.  A caller whose device runs a
    // 6.6 pixel shader turns it on, and it is what makes
    // `pixel_heap_index` reach a pixel program's run-time index.
    bool pixel_binding_handles = false;

    // i322: the extra output rows a state's consumer asks the lift to declare
    // (`rdna2::ExtraOutputRow` below).
    std::vector<ExtraOutputRow> extra_outputs;

    // Stage F65: fence after every plain group-shared store (`ds_write`,
    // `ds_write2`).  An Intel Xe-HPG or Xe2 driver lets one wave read a store
    // another wave wrote only after the module orders the group-shared memory
    // itself, so a shadow or compute kernel that splits a tile across waves
    // leaves an 8x8 checkerboard where the other vendors' drivers read the
    // store through.  The fence is the group-shared pair the GDS lowering
    // already emits (`dx.op.barrier` with the group-sync and group-shared
    // bits), which `dxil.dll` validates on every compute program the tree
    // lifts.  Off by default: an AMD or NVIDIA driver reads the store through
    // without it, and the console's own semantics do not ask for one.
    bool lds_wave_fences = false;

    // Issue #530: the device class the translation is for, as
    // `blackwall::gpu::HostDeviceClassTag` names it (bit 0 an AMD adapter, bit 1
    // the RDNA 2 generation class). It changes no lowering by itself; it is
    // folded into the lift key so a module lifted under one device class is
    // never served for another, beside the gated choices that are option
    // fields of their own (`host_wave_size`, `pixel_heap_index`,
    // `lds_wave_fences`).
    uint32_t host_device_class_tag = 0;

    // Issue #995: gate the inline BVH traversal RayQuery substitution on the
    // CFG/dataflow site derivation and structural checker.  Off by default so
    // the historical lowering is unchanged; with it on, every derived site is
    // checked and an invalid site falls back to zeroed results with the named
    // refusal recorded in `LiftReport::ray_query_site_refusal_reason`.
    bool ray_query_site_gate = false;

    // Issue #1008: whether the host can execute DXIL inline RayQuery.  When
    // false (or when BLACKWALL_BVH_SOFTWARE_RAYNODES=1 disables it) an inline
    // BVH traversal lowers to the software RayNodes buffer walk instead.
    bool host_ray_query_available = true;

    // Issue #644: the RDNA 2 driver hazard gates this lift applies, as the bits
    // `blackwall::HazardGate` (`shader_ir.h`) names. Zero (every gate off, the
    // default) emits the module bytes the tree emitted before the gates
    // existed. The count-test fold is the one gate that also reads
    // `host_device_class_tag`: it fires only when the AMD bit is set, never on
    // another vendor's class. The mask is folded into the lift key, so a
    // changed gate set invalidates cached translations.
    uint32_t hazard_gates = 0;
};

/// Issue #644: whether the repeated-count test fold runs for a lift under
/// `options`. The `count-fold` gate bit must be set and the device class tag
/// must carry the AMD vendor bit, so the fold fires on an AMD host class and
/// never on another class: a zero tag and the RDNA 2 bit on its own both answer
/// false.
bool HazardCountTestFoldEnabled(const LiftOptions& options) noexcept;

/// The iteration cap a guarded loop's counter reaches before the guard takes
/// its exit edge, for a program of `stage` (stage i354).  The cap is per stage
/// because a loop's cost is: a fragment program runs its loop once per pixel and
/// gets the smallest bound, the compute and mesh stages the largest, and the
/// per-vertex and per-patch stages sit between them.  Every value is far past
/// what a console program's own loop counts, so a program that leaves on its own
/// condition never reaches it.
uint32_t DefaultLoopCounterCap(HwStage stage);

/// The cap an override value names: a plain decimal number, or 0 for anything
/// that is not one (unset, empty, non-numeric, zero), so a mistyped value leaves
/// the stage's own default in place rather than removing the bound.  A value
/// past the ceiling is capped.
uint32_t LoopCounterCapOverrideFromValue(const char* value);

/// The cap as the process environment holds it (`BLACKWALL_LOOP_COUNTER_CAP`),
/// read fresh on every call, or the stage's default when it holds no number.
uint32_t LoopCounterCap(HwStage stage);

/// Issue #527 switches.  Both are opt-in, exact "1" only, and read fresh on
/// every call so a test can flip them in-process.  `BLACKWALL_LOOP_REPORT`
/// records the guarded loops of each lifted program in the host loop report;
/// `BLACKWALL_LOOP_SHAPE` runs the loop-shape normalizer before the module is
/// written.  Both are read by the lift key, and the shape switch changes the
/// emitted module.
inline constexpr const char* kLoopReportEnvVar = "BLACKWALL_LOOP_REPORT";
inline constexpr const char* kLoopShapeEnvVar = "BLACKWALL_LOOP_SHAPE";
bool LoopReportEnabled() noexcept;
bool LoopShapeEnabled() noexcept;

/// Issue #639 switch: the mode register's effect on the float operations after
/// a write, and the mid-block wave-ending trap forms.  Opt-in, exact "1" only,
/// and read fresh on every lift so a test can flip it in process.  With the
/// switch off the lift emits the bytes it emitted before the stage existed:
/// a mode write only changes what a later register read answers, and a trap in
/// the middle of a block is left whole.  With it on, a write of the mode
/// register's rounding or denormal field to a value other than the reset state
/// is recorded in the lift report and named in `LiftReport::unsupported_opcodes`
/// when a float operation can follow it, so `kReject` refuses the program
/// instead of emitting a numeric path with the wrong rounding; and a trap form
/// ends its block on a branch to a shared trap exit whether or not it is the
/// last instruction, with the dead successor edges dropped from the successors'
/// phis.  The switch is folded into the lift key because it changes the emitted
/// module.
inline constexpr const char* kShaderModeTrapsEnvVar = "BLACKWALL_SHADER_MODE_TRAPS";
bool ShaderModeTrapsEnabled() noexcept;

/// Issue #945 switch: build the mask decision diagram in bounded mode with the
/// newest term at the root.  Opt-in, exact "1" only, and read fresh on every
/// lift so a test can flip it in process.  With the switch off the mask walk is
/// the unbounded oldest-term-at-root walk the tree ran before.  With it on, the
/// mask structurisation numbers its terms in reverse so the newest term sits at
/// the root, runs the table under node, apply-step and cache-entry caps, and
/// re-runs the same walk in the historical order when a cap is reached; the
/// lift report carries the table's node count and the fallback count.  The
/// switch is folded into the lift key because it changes what a lift runs and
/// reports, even though both orders must decide the same masks.
inline constexpr const char* kMaskBddNewestAtRootEnvVar = "BLACKWALL_BDD_NEWEST_AT_ROOT";
bool MaskBddNewestAtRootEnabled() noexcept;

// Issue #564: the prefix the refusal message carries when a lift runs under
// `LiftOptions::UnsupportedOpcode::kReject` and the program uses forms the
// lifter has no DXIL lowering for. The sorted, deduplicated form names follow
// the prefix, comma separated, so a caller that wants the names in its own
// result can read them out of the message without lifting the program again.
inline constexpr const char* kUnsupportedOpcodeRefusalPrefix =
    "a program uses instructions this lifter has no DXIL lowering for: ";

// What a lift found out about the module it emitted, for a caller that has to
// wire the module up at run time (Tier 3, issue #96).
struct LiftReport {
    // The module names the per-draw spill arena: the UAV at register 1 that the
    // `scratch_*` lowering reads and writes.  A module that spills nothing names
    // no UAV there, so a caller binds the arena only where it is read.
    bool uses_spill_arena = false;
    // How many times the program's flow graph had to be split into reducible
    // copies before it could be structured (stage F25): zero for a program whose
    // control flow was already reducible.
    uint32_t irreducible_splits = 0;
    // The lift answered with a wave size other than the one the caller asked
    // for, because the asked-for one had no exact lowering (stage F25, see
    // `LiftRdna2ToDxilWithWaveFallback`): a 64-lane program emulated on 32-lane
    // host waves, or a program's own 64-lane module when the emulation the
    // caller asked for could not serve it.
    bool wave_size_fallback = false;
    // Stage F26: how many `image_bvh_intersect_ray` instructions the lift lowered
    // onto DXIL's inline ray query, and how many of those the console program
    // called inside a loop of its own.  A traversal loop is the shape the
    // console used to step the BVH one candidate per iteration; the lift replaces
    // it with DXIL's own candidate loop, so a caller sees how many it replaced
    // (`ray_query_console_loops`) out of every traversal it lowered.
    uint32_t ray_query_traversals = 0;
    uint32_t ray_query_console_loops = 0;
    // Issue #995: how many derived traversal sites the opt-in site gate
    // refused, and the first named refusal reason with its block/offset.
    uint32_t ray_query_site_refusals = 0;
    std::string ray_query_site_refusal_reason;
    // Stage F26: the export a DXR shader library container describes.  A
    // `lib_6_6` container carries no `PSV0` part - dxil.dll refuses one there -
    // so the export's kind and the payload and attribute byte sizes its
    // signature carries are stated by the module's own `dx.entryPoints`
    // properties, and this is the same declaration the lift worked out: a caller
    // that has to bind the export into a state object reads it here instead of
    // re-deriving it.  `is_dxr_library` is false for every other stage.
    bool is_dxr_library = false;
    DxrExportKind dxr_export_kind = DxrExportKind::kRayGeneration;
    std::string dxr_export_name;
    uint32_t dxr_payload_bytes = 0;
    uint32_t dxr_attribute_bytes = 0;
    // Stage F45: what the lift decided about the program's lane predicates and
    // its loops before any wave ran them.
    //
    // `mask_branches_proven` is how many `s_cbranch_execz`/`s_cbranch_execnz`
    // instructions the canonical mask table decided: the tested mask was proved
    // to be the whole wave or to be no lane at all, so no per-lane mask test was
    // emitted for one.  `mask_writes_elided` is how many mask writes set the
    // mask they found, which is a write and a branch the console did not need.
    // Both are facts about the program's own statements, not about a device.
    uint32_t mask_branches_proven = 0;
    uint32_t mask_writes_elided = 0;
    // Issue #945: how many nodes the mask decision diagram table held and how
    // many times a bounded newest-at-root build reached one of its caps and was
    // re-run in the historical order.  The fallback count is zero with the
    // switch off and for a build that stayed inside its caps.
    uint32_t mask_bdd_nodes = 0;
    uint32_t mask_bdd_fallbacks = 0;
    // Issue #993: what the opt-in DXIL register-pressure relief and wave-uniform
    // promotion passes did to this module, behind the class B switch
    // `BLACKWALL_DXIL_REG_PRESSURE`. All four are zero with the switch off.
    uint32_t dxil_stage_inputs_sunk = 0;
    uint32_t dxil_cbv_rows_fused = 0;
    uint32_t dxil_integers_rematerialized = 0;
    uint32_t dxil_wave_uniform_promoted = 0;
    // Issue #1075: what the opt-in DXIL store-provenance and finite
    // legacy-multiply passes did, behind `BLACKWALL_DXIL_STORE_PROVENANCE` and
    // `BLACKWALL_DXIL_FINITE_LEGACY_MUL`. All three are zero with the switches
    // off.
    uint32_t dxil_stores_elided = 0;
    uint32_t dxil_uav_barriers_elided = 0;
    uint32_t dxil_legacy_muls_simplified = 0;
    // Issue #1008: whether the compute wave-plan analysis selected the uniform
    // 32-lane split and what it found when it kept the paired mapping.
    bool compute_wave_plan_uniform_split = false;
    uint32_t compute_wave_plan_cross_half_ops = 0;
    uint32_t compute_wave_plan_lds_ops = 0;
    uint32_t compute_wave_plan_scalar_writes = 0;
    // Issue #1008: how many inline BVH traversals were lowered to software
    // RayNodes box/triangle buffer reads instead of DXIL RayQuery.
    uint32_t ray_nodes_lowered = 0;
    // How many `s_barrier` instructions sat in a loop whose lanes are independent
    // of each other and were therefore not emitted: a wave64 program emulated as
    // two 32-lane host waves orders nothing with them, and a loop that touches
    // neither local memory nor another lane's value has nothing for a barrier to
    // separate.
    uint32_t barriers_elided = 0;
    // Stage F65: how many LDS wave fences the lift emitted after a plain
    // group-shared store because `LiftOptions::lds_wave_fences` asked for
    // them.  Zero for a program that stores nothing, or one lifted with the
    // option off.
    uint32_t lds_fences_emitted = 0;
    // Issue #403: whether the lift declared early depth testing
    // (`earlydepthstencil`) on an eligible pixel program that neither writes
    // depth nor discards, and how many consecutive scalar `s_buffer_load`
    // reads were folded into wider loads (and the number of wider load
    // operations that emitted).
    bool early_depth_stencil = false;
    uint32_t coalesced_buffer_loads = 0;
    uint32_t coalesced_buffer_load_ops = 0;
    // How many loops the lift lowered onto `dx.op.waveActiveOp`/
    // `waveActiveBit` instead of iterating: the console's whole-wave reduction
    // loops.  A loop the recovery left alone - a prefix scan, or a wave reduced
    // by something other than one of those operations - is not counted.
    uint32_t wave_reductions = 0;
    // How many of those loops had their latch back edge emitted as the
    // constant false, one per collapsed whole-wave reduction: the header's
    // intrinsic answered what the loop would have accumulated, so the edge that
    // would come back for the next iteration is never taken and the exit block
    // carries the intrinsic's answer on both of its edges.  Issue #573: the
    // header emitted the intrinsic but the latch kept its back edge, so the
    // loop still ran every iteration and the value that left it was the
    // intrinsic of the last iteration's accumulator, not the reduction of the
    // value the loop entered with.  This field counts the edges that are gone,
    // so a device-free test can pin the rule.
    uint32_t wave_reduction_back_edges_elided = 0;
    // Issue #1157: how many bounded loops of a pixel program had a loop-exit
    // test that is a wave reduction (`s_cbranch_vccz`/`s_cbranch_vccnz` on a
    // compare the loop body updates from a cross-lane read) and for which the
    // lift emitted a helper-lane-private reduction: the active lanes take the
    // wave reduction and lanes outside the active mask test their own value (the
    // idempotent reduction of a single lane) so they can leave through the
    // loop's normal exit.  Zero for a program without the pattern; the
    // loop-limit guard's abort exit (`loop_guards`) is separate and does not
    // count here.
    uint32_t helper_lane_exit_tests = 0;
    // Stage i354: how many natural loops the structuring named were bounded with
    // an iteration counter and a guard edge, and the cap they were bounded at.  A
    // loop whose carried value the optimizer folds away - the header phi's
    // back-edge incoming resolving to the phi itself - lowers to a control flow
    // graph with nothing but a back edge, and `dxil.dll` refuses that shape
    // ("Loop must have break").  The guard is the exit edge that exists whatever
    // the program's data does, so a caller that reads a count here knows the
    // module leaves a runaway loop at that many iterations instead of hanging the
    // GPU.  Zero guards is a program with no natural loop, or one whose loops the
    // structuring never named.
    //
    // Only a reader of this report sees it.  Neither field is carried into
    // `ShaderTranslationResult`, and `ReportFromLiftedModule` cannot recover them
    // from the module bytes (a container's `PSV0` part states bindings, not lift
    // statistics), so a run that only looks at the shader the device is given has
    // no count to read: a shader truncated at the cap is diagnosable from this
    // report and from nowhere else.  Carrying it further needs the lift cache's
    // on-disk entry to state it too, since a cache hit answers the report of a
    // cold lift no longer; that is a cache format change, not this stage's.
    uint32_t loop_guards = 0;
    uint32_t loop_counter_cap = 0;
    // Issue #644: what the RDNA 2 driver hazard gates did to this module.
    // `pixel_discard_exits` counts the pixel discard calls moved into the one
    // exit block (gate 2), `count_test_edges_folded` the join edges the
    // repeated-count fold bypassed (gate 3) and `wave_lane_reads_masked` the
    // wave-lane read indices the mask rule covered (gate 4). Each is zero when
    // its gate is off or the program has nothing for the gate to act on.
    uint32_t pixel_discard_exits = 0;
    uint32_t count_test_edges_folded = 0;
    uint32_t wave_lane_reads_masked = 0;
    // Issue #527: how many natural loops the exemption above took off the cap
    // because the loop is literal-counted (the program states a finite count
    // through its own scalar counter, compare and add).  A loop named here has
    // no guard edge and no counter phi in the module; every loop not counted
    // here and not bounded by `loop_guards` was never a natural loop the
    // structuring named.
    uint32_t loop_literal_exempt = 0;
    // Issue #531: how many computed view indices the lift clamped, one per
    // emitted clamp.  A heap index (`dx.op.createHandleFromHeap`) clamps to the
    // probed view heap's null slot, so a read past the heap returns a null view;
    // a run-time table index (`dx.op.createHandleFromBinding`) clamps to the
    // binding range's last descriptor.  Zero for a module whose descriptor
    // indices are all constants: the clamp is neutral there and the module is
    // byte for byte the one the lift emitted before.  This is a lift-time
    // counter only: a lift cache hit reports 0, because the counter is not
    // stored in the cached module.
    uint32_t view_index_clamps = 0;
    // Issue #639: the mid-block wave-ending forms (`s_sethalt`, `s_setkill`,
    // `s_trap`, and the halt variant of `s_sendmsg`) that ended their block
    // before the block's last instruction because `BLACKWALL_SHADER_MODE_TRAPS`
    // was armed.  Zero with the switch off or for a program with no such form.
    uint32_t mid_block_traps = 0;
    // Issue #639: how many writes of the mode register's rounding or denormal
    // field were flagged because a float operation can follow the write and the
    // written value differs from the register's reset state (or is run-time
    // unknown).  Each flagged write's form name is also in
    // `unsupported_opcodes`, so `kReject` refuses the program and `kDiagnose`
    // reports it while keeping the old module.  Zero with the switch off.
    uint32_t float_mode_writes = 0;
    // The instructions of the program whose lowering has no DXIL form, by name,
    // sorted and deduplicated.  An empty list is a module that lowered whole;
    // a name here is an instruction that fell through to the conservative
    // fallback, which `LiftOptions::unsupported_opcode` turns into a refusal
    // when a caller cannot accept one.
    std::vector<std::string> unsupported_opcodes;
};

// What a lifted module says about its own run-time needs, read from the module
// rather than remembered beside it. The `PSV0` part of a container a lift emitted
// is the binding table of the module, so a module read back out of the lift cache
// is described exactly as a module a cold lift produced.
LiftReport ReportFromLiftedModule(const std::vector<uint8_t>& dxbc);

// Lifts a decoded RDNA2/GFX10 NativeProgram into a PC-compatible DXBC/DXIL container.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc);

// The same, for a caller that names the host's wave size.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options);

// The same, for a caller that wants to know what the module needs at run time.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options,
    LiftReport* report);

// Lifts `program`, walking a cascade of wave models when the one asked for has
// no exact lowering for a 64-lane program (stage F25).
//
// The asks cascade, and the first answer that exists is the one returned:
//   * a caller that asked for the program's own wave size gets it tried first,
//     then the 32-lane host emulation with the split mapping, then with the
//     paired one;
//   * a caller that asked for 32-lane host waves gets its own pairing first,
//     then the other pairing, then the program's own 64-lane module.
// Only a refusal the wave model can answer is retried: a program that fails for
// any other reason keeps the status its own wave size produced, so a real error
// is never masked by a later attempt.  A lift that succeeded as written is never
// re-lifted, and a report this call fills says whether the answer came from a
// later ask (`LiftReport::wave_size_fallback`).
Status LiftRdna2ToDxilWithWaveFallback(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options,
    LiftReport* report = nullptr);

// The DXIL predicate the lowering of `s_absdiff_i32` compares its two operands
// with, as the `icmp` predicate code (38 is `sgt`, 34 `ugt`).  The ISA's
// instruction is the distance between two signed operands - it answers 2 for
// (1, -1) and 3 for (-1, 2) - so this has to stay the signed predicate: with
// the unsigned one the two readings agree only while both operands share a
// sign, which is the defect the form was reviewed for.
uint8_t AbsDiffI32Predicate();

// The DXIL predicate the compare-form table gives the `v_cmp_*`/`v_cmpx_*`
// compare form `name`, as the `icmp`/`fcmp` predicate code the emitted module
// carries: 6 (`one`, ordered-not-equal) for `v_cmp_lg_f32`, 9 (`ueq`) for
// `v_cmp_nlg_f32`, 40 (`slt`) for `v_cmp_lt_i16`.  Nothing for a name the table
// does not name, and nothing for the always-false and always-true forms, which
// emit no compare at all (their mask is a constant select).
//
// Diagnostics for the compare-form tests (i360): the emitted bitcode is the
// authority, and this is the decision it carries, not a second copy of it.
std::optional<uint8_t> CompareFormPredicate(std::string_view name);

// The number of dwords of local memory the lowering declares for a program that
// asks for `lds_bytes` of it, and the bound every `ds_*` access is clamped
// against (stage F5).  A program that declares none still needs one dword, so an
// access of a program that writes LDS anyway has an array to land in; a byte
// count that is not a whole number of dwords is rounded up.
uint32_t LiftLdsDwords(uint32_t lds_bytes);

// ---------------------------------------------------------------------------
// FSSM root layout and resource bindings (stage F23)
// ---------------------------------------------------------------------------
//
// An FSSM stage record carries the root layout the program was compiled
// against (`NativeProgram::layout`, one entry per root parameter) and the
// resources it actually names (`NativeProgram::used`, one entry per descriptor
// range the program reads or writes).  The lowering resolves what a program's
// descriptor operands mean from those two tables instead of assuming that a
// descriptor's binding is `register >> 2` of its scalar register in space 0.
//
// A descriptor operand reaches its resource along one of four routes, and the
// resolver follows all four:
//
//   * a root descriptor: the two user-data dwords of a root CBV/SRV/UAV are
//     the resource's GPU virtual address, so a program that loads through them
//     reads that root parameter's one view;
//   * a descriptor table: the user data holds the table's base address and an
//     `s_load_dwordx4`/`x8` fetches a descriptor out of it.  That fetch is a
//     descriptor read, not a constant-buffer read, and the register it writes
//     names the table's range, not a constant buffer;
//   * root constants: a 32-bit-constant root's dwords are plain data, and a
//     descriptor that resolves into one is not accounted for by the metadata;
//   * the spilled user-SGPR table: a compute program spills its user data to
//     its own scratch space and reloads it, so a reload of a spilled dword is
//     resolved back to the user-data dword it holds.
//
// The chains are followed through SSA values: register copies, phis and the
// offsets a load combines with its base.  Nothing here assumes the console's
// own numbering: the tables state the register space, class, register, kind,
// element type and component count, and the lowering passes them through.

// The class of a bound resource, in the order `dx.resources` lists its four
// class lists.
enum class ResourceClass : uint8_t { kSrv = 0, kUav = 1, kCbv = 2, kSampler = 3 };

// One descriptor range the FSSM used-resource table accounts for, resolved
// into everything a DXIL handle needs.
struct ResourceBinding {
    ResourceClass cls = ResourceClass::kSrv;
    // The DXIL `ResourceKind` of the view (0 when the table states none).
    uint32_t dxil_kind = 0;
    // The register space the range lives in.
    uint32_t space = 0;
    // The t/b/u/s register the range starts at, and how many descriptors the
    // program's own table says the range covers.
    uint32_t lower_bound = 0;
    uint32_t range = 1;
    // A typed view's element type (a `blackwall::rdna2::ComponentType`) and
    // component count; a structured buffer's stride in bytes; a constant
    // buffer's size in bytes.  Each is 0 when the table states none and the
    // lowering keeps its own shape.
    uint32_t element_type = 0;
    uint32_t components = 0;
    uint32_t stride = 0;
    uint32_t cbv_size = 0;
    // The root parameter the range came from, or -1 for a binding the layout
    // table does not account for.
    int32_t root_slot = -1;
};

// A register a program names as a descriptor, and which binding it resolves to.
struct DescriptorUse {
    ResourceClass cls = ResourceClass::kSrv;
    // The SGPR the descriptor operand names (its base register).
    uint32_t descriptor_register = 0;
    // The binding's place in `ResourceBindings::bindings`.
    uint32_t binding = 0;
    // The constant part of the index `dx.op.createHandleFromBinding` is given
    // against the binding's `lower_bound`.  For a binding the i355 split left as
    // one record this is the resolver's own figure, which addresses the range
    // base; for a split record it is the register this access names minus that
    // record's own `lower_bound`, so a narrow record serves the register its
    // instruction named.  The register a handle names is always
    // `BindingOf(use)->lower_bound + constant_index`.
    //
    // An access whose index is computed at run time (`dynamic_index`) names no
    // single register at lift time, so `LiftResourceBindings` refuses one whose
    // range was split rather than emitting a handle against a narrowed record.
    uint32_t constant_index = 0;
    // The fetch adds a scalar offset register, so the index is a run-time one.
    bool dynamic_index = false;
    // The descriptor was reached through a spilled user-SGPR dword.
    bool spilled = false;
    // The instruction that used this descriptor is a sample-class image op
    // (`image_sample*` / `image_gather4*` / `image_get_lod`): DXIL refuses a
    // module whose sampled resource is not declared to return a float-family
    // component type, so the declaration path needs to know which resources a
    // sample reads.
    bool sampled = false;
    // i355: the instruction that used this descriptor is an image op of any
    // kind (`image_sample*`, `image_load*`, `image_store*`, `image_atomic_*`).
    // Every one of them needs a texture-shaped declaration, so the declaration
    // path treats them as one family.
    bool image = false;
    // i355: the instruction that used this descriptor reads or writes it as a
    // raw, typed or structured buffer (`buffer_load_*`, `buffer_store_*`,
    // `buffer_atomic_*`).  Those are the op family a texture declaration
    // cannot serve, and a texture declaration is what a `buffer_load` on a
    // view the title created as a texture used to get.
    bool buffered = false;
    // i355: the t/b/u/s register the descriptor operand names - what the
    // shader's own instruction names, which is the register a declaration is
    // per.  A binding covers a range of registers, so two uses of one binding
    // are two resources unless they name the same register.
    uint32_t register_index = 0;
};

// A descriptor fetched out of a descriptor table: the `s_load_dwordx4`/`x8`
// the program used and the table it read from.
struct DescriptorFetch {
    // The SGPR the fetch's first destination dword is written to.
    uint32_t descriptor_register = 0;
    // The root slot of the descriptor table that was read.
    uint32_t root_slot = 0;
    // The class the fetched descriptor belongs to, which is what a load
    // through the fetched descriptor resolves against.
    ResourceClass cls = ResourceClass::kSrv;
    // The constant part of the fetch, in descriptors: the immediate offset and
    // any constant scalar offset divided by the descriptor's dword width.
    uint32_t constant_index = 0;
    // How many dwords one descriptor of the table occupies (4 or 8).
    uint32_t descriptor_dwords = 4;
    // The fetch's offset comes from a scalar register, so the descriptor's
    // index within the table is a run-time value.
    bool dynamic_index = false;
    // The binding this fetch's table offset lands on, as an index into
    // `ResourceBindings::bindings`.  Split bindings for one root slot and
    // class are distinguished by width/kind/space, so a fetch must resolve to
    // the binding whose table region covers its offset instead of the first
    // binding of its class.
    uint32_t binding = 0;
    // The bytes the fetch's descriptor index covers, which is what the index
    // expression is divided by for a dynamic fetch.
    uint32_t index_scale_bytes = 16;
    // A fetch no layout entry accounts for, in a vertex program: the console
    // hands the vertex streams to the program outside its root signature, so
    // the loads through this descriptor are the program's vertex inputs and
    // the host input layout names them instead of a binding.
    bool vertex_stream = false;
    // i355: the register of the range this fetch's table offset lands on, which
    // is what the instruction that loads through it names.
    uint32_t register_index = 0;
};

// What the FSSM tables say about a program, resolved once per lift.
struct ResourceBindings {
    std::vector<ResourceBinding> bindings;
    std::vector<DescriptorUse> uses;
    std::vector<DescriptorFetch> fetches;
    // The program declared a root layout and a used-resource table, so the
    // lowering drives its handles from them.  A program with neither keeps the
    // register-quadratic lowering of the stages before this one.
    bool metadata_driven = false;

    // The use of `cls` at `descriptor_register`, or nullptr.
    const DescriptorUse* FindUse(ResourceClass cls, uint32_t descriptor_register) const;
    // The binding `use` names.
    const ResourceBinding* BindingOf(const DescriptorUse& use) const;
    // The fetch that wrote `descriptor_register`, or nullptr.
    const DescriptorFetch* FindFetch(uint32_t descriptor_register) const;
    // The binding a descriptor table's range has in `cls` under `root_slot`.
    const ResourceBinding* FindRootRange(uint32_t root_slot, ResourceClass cls) const;
};

// Resolves `program.layout` and `program.used` into the bindings the program's
// descriptor operands name.  This builds the program's SSA IR to follow the
// operands through copies, phis, table fetches and spill reloads, and is the
// same resolution `LiftRdna2ToDxil` uses, exposed so a test can check a
// program's bindings without reading the module it becomes.
Status LiftResourceBindings(const NativeProgram& program, ResourceBindings& out);

// The same, for a caller that already holds the program's SSA IR.
Status LiftResourceBindings(
    const NativeProgram& program,
    const IrProgram& ir,
    ResourceBindings& out);

// One arbitrary-semantics input the module's own runtime info declares.
struct ModuleInputElement {
    std::string name;
    uint32_t index = 0;
};

// Reads the arbitrary-semantics input elements a lifted module's `PSV0`
// runtime info declares.  A vertex program that reads its vertex data through
// the input assembler declares them, and a host pipeline description has to
// name the same elements in its input layout, so this is what the description
// is built from.  Refuses a container without a readable `PSV0` part.
Status ModuleInputElements(const std::vector<uint8_t>& dxbc,
                           std::vector<ModuleInputElement>& out);

// ---------------------------------------------------------------------------
// F57 (issue #204): the optional passes of a lift, and the cache key that
// names only the ones a program invokes
// ---------------------------------------------------------------------------
//
// A lift's module depends on the optional passes it runs - the RayQuery
// lowering, the wave64-on-wave32 loop lowering, the optimization fixpoint - and
// on the code of those passes.  Until this stage the key folded one global ABI
// version, so a change to any one pass retired every entry in the cache,
// including the ones whose program never invoked the pass that changed: during
// lifter development, every edit emptied the cache whole.
//
// The key now folds each invoked pass's own ABI version and nothing else.  A
// change to one pass retires only the entries whose programs invoke it; a
// program that invokes none of the passes that changed keeps its entry, which
// is what "scoped" means here.  Which passes a program invokes is read from
// the program itself (the one `image_bvh_intersect_ray` names, the wave64
// program lowered onto 32-lane host waves, the one asked to optimize), so the
// key is still computable before the cache is asked - that is what makes the
// lookup possible at all.

// The optional passes a lift may run, named once so a caller and a test spell
// them the same way.
enum class LiftPass : uint8_t {
    kRayQueryLowering = 0,  // `image_bvh_intersect_ray` -> `dx.op.rayQuery_*`
    kWave64LightLoop = 1,   // the wave64-on-wave32 loop and barrier lowering
    kOptimizer = 2,         // the module optimization fixpoint (`optimize`)
};

inline constexpr size_t kLiftPassCount = 3;

// One bit per pass, in `LiftPass` order.
inline constexpr uint32_t LiftPassBit(LiftPass pass) {
    return uint32_t{1} << static_cast<size_t>(pass);
}

// The ABI version of each optional pass, in `LiftPass` order.  A change to one
// pass's lowering bumps its own version and retires only the keys of the
// programs that invoke it; the versions of the passes it does not invoke
// cannot touch its key.
inline constexpr std::array<uint64_t, kLiftPassCount> kLiftPassAbiVersion = {
    1,  // kRayQueryLowering
    1,  // kWave64LightLoop
    1,  // kOptimizer
};

// Which optional passes a lift of `program` under `options` invokes, one bit
// per `LiftPass`.  The RayQuery answer is read from the program's own
// instructions, so this costs one decode of the program; the decode is
// memoized per program, so a title that lifts the same program twice pays for
// it once.  A program whose instructions cannot be decoded names every
// instruction-dependent pass, because a key that is too new is a cache miss
// and never a wrong hit.
uint32_t InvokedLiftPasses(const NativeProgram& program, const LiftOptions& options);

// The options digest of a lift, over the pass ABI versions `pass_versions`
// names, folded in for the invoked passes only.  Published so a test can prove
// the scoping - that a pass's version changing moves only the keys of the
// programs that invoke it - without a runtime table a release build would
// never read.  `MakeLiftKey` passes `kLiftPassAbiVersion`.
uint64_t LiftOptionsDigest(
    const NativeProgram& program,
    const LiftOptions& options,
    const std::array<uint64_t, kLiftPassCount>& pass_versions);

// ---------------------------------------------------------------------------
// Lifted DXIL disk cache (stage C3)
// ---------------------------------------------------------------------------
//
// A lift is a pure function of what it reads: the program's own bytecode, the
// options that change the module it emits, and the shader contract a caller
// signs on top of both (the root layout a program is compiled against).  The
// same three inputs always produce the same DXIL container, so the container is
// worth keeping and reading back instead of lifting it again.
//
// Nothing else is assumed.  The key is a digest of all three inputs, and the
// entry that is written beside it repeats all three, so an entry written for one
// option set, one contract or one program can never be answered for another: a
// disagreement is a corrupt entry, not a hit.

// FNV-1a over a byte range, the checksum the cache's headers and payloads are
// validated with.  Published because an entry's checksums are, so a tool can
// read or repair one without guessing how they are computed.
constexpr uint64_t kLiftCacheFnvOffsetBasis = 1469598103934665603ull;
constexpr uint64_t kLiftCacheFnvPrime = 1099511628211ull;

uint64_t LiftCacheChecksum(const void* data, size_t size);

// The on-disk entry, in the order it sits in the file: this fixed header,
// then exactly `payload_bytes` of module, then a compact report section of
// `report_bytes`.  Every field is validated on read.  An entry that fails any
// of the checks is deleted and rebuilt, never parsed.
//
// `checksum` covers the header with its own field taken as zero, so a flipped
// bit anywhere in the header is caught before any of it is believed.
// `report_checksum` covers the report section with its own field taken as zero.
struct LiftCacheEntryHeader {
    // "BWLIFTL1", and the only file name prefix the reader accepts.
    uint8_t magic[8];
    // The format version.  A file carrying another one is refused outright; the
    // layout is not guessed at across versions.
    uint32_t format_version;
    // sizeof(LiftCacheEntryHeader), so a header written by another build of
    // this format is refused rather than read at the wrong offsets.
    uint32_t header_bytes;
    uint64_t key;
    uint64_t code_digest;
    uint64_t options_digest;
    uint64_t contract_digest;
    // Issue #585: the digest of the translator identity that lifted the
    // module. An entry carrying another identity is stale and retired, never
    // served for a lift of the current translator.
    uint64_t translator_digest;
    uint64_t payload_bytes;
    uint64_t payload_checksum;
    // Issue #651: size and checksum of the appended report section.
    uint64_t report_bytes;
    uint64_t report_checksum;
    uint64_t header_checksum;
};
static_assert(sizeof(LiftCacheEntryHeader) == 96, "the on-disk header is a fixed 96 bytes");

// Issue #651: compact report section appended after the module payload.
// The section layout: fixed-size scalar fields, then the unsupported opcode
// name list (count + length-prefixed strings).  All integers little-endian.
// A separate checksum covers the section for tamper detection.
constexpr size_t kLiftReportSectionMagic = 0x42574C52;  // "BWLR"
constexpr uint8_t kLiftReportSectionVersion = 2;

bool SerializeLiftReport(const LiftReport& report, std::vector<uint8_t>& out_section);
bool DeserializeLiftReport(const uint8_t* data, size_t size, LiftReport& out_report);

// What one lift is identified by.  `combined` is the digest the entry file is
// named and indexed by; the parts are repeated in the entry so a collision or a
// hand-edited file is refused rather than served.  Issue #585 adds the
// translator identity digest to the parts, so a module lifted by another
// translator identity is a different key and never an answer for this one.
struct LiftKey {
    uint64_t code_digest = 0;
    uint64_t options_digest = 0;
    uint64_t contract_digest = 0;
    uint64_t translator_digest = 0;
    uint64_t combined = 0;

    bool operator==(const LiftKey& other) const noexcept {
        return combined == other.combined && code_digest == other.code_digest &&
               options_digest == other.options_digest && contract_digest == other.contract_digest &&
               translator_digest == other.translator_digest;
    }
};

// The translator identity this build lifts under: its fixed name and the core
// lowering ABI version (the per-pass versions stay scoped inside the options
// digest, so a pass bump still retires only the programs that invoke it).
gpu::TranslatorIdentity CurrentTranslatorIdentity();

// The key a lift of `program` under `options` and `contract_digest` is stored
// under.  `contract_digest` is whatever the caller's own contract signs (a root
// layout, a binding model); passing 0 means the caller has none.  The
// translator identity is folded into the key; the two-argument overload uses
// the current build's identity.
LiftKey MakeLiftKeyForIdentity(const NativeProgram& program, const LiftOptions& options,
                               uint64_t contract_digest, const gpu::TranslatorIdentity& identity);
LiftKey MakeLiftKey(const NativeProgram& program, const LiftOptions& options,
                    uint64_t contract_digest = 0);

// What the cache did.  `hits` counts every answer that came from a memory or a
// disk entry, `misses` every lift the translator was asked for, `writes` every
// entry that reached the disk, and `corrupt_rejections` every entry that failed
// validation and was deleted.  `retired_entries` counts everything a retirement
// dropped: in-memory entries retired by a device teardown, a translator
// identity change or an explicit clear, plus stale entry files deleted from the
// cache directory by an identity sweep (warm-up, reload or an explicit sweep).
// `retired_disk_entries` counts the disk part alone, and the two event counters
// say why the retirements ran.
//
// Issue #930 adds the memory accounting of the in-memory table: `memory_bytes`
// is the total payload size of the entries resident now, `evictions` counts the
// entries the byte cap evicted (least recently used first), and `disk_reloads`
// counts the lookups answered from a disk entry after a memory miss, which is
// how an evicted entry is served again.
struct LiftCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t corrupt_rejections = 0;
    uint64_t writes = 0;
    uint64_t retired_entries = 0;
    uint64_t retired_disk_entries = 0;
    uint64_t identity_retirements = 0;
    uint64_t device_teardowns = 0;
    uint64_t memory_bytes = 0;
    uint64_t evictions = 0;
    uint64_t disk_reloads = 0;
};

// Issue #930: the class B runtime-only switch that caps the bytes of the
// in-memory lifted-module table.  It is off by default: a plain positive
// decimal is the cap in bytes, and absent, empty, zero, signed, padded,
// non-decimal or out-of-range text answers 0, which leaves the cache unbounded
// as before.  The disk entry format and the translation metadata lookup are
// unchanged.
inline constexpr const char* kLiftCacheMemoryCapEnvVar = "BLACKWALL_LIFT_CACHE_MAX_BYTES";
uint64_t LiftCacheMemoryCapFromValue(const char* value);

// The lifted-DXIL cache of one directory: an in-memory table in front of a
// directory of entry files.  Thread safe.  A cache with no directory keeps its
// entries in memory only, which is what a caller that has no writable place to
// put them gets.
class LiftCache {
public:
    // The on-disk format this build reads and writes.  Format 2 was the F57
    // key (the options digest folds the invoked passes' own ABI versions instead
    // of one global one); format 3 is the issue #530 key, which folds the host
    // device class tag and the device-class-gated defaults, and issue #531 adds
    // the probed view-heap limit to the same options digest.  Format 4 is the
    // issue #585 entry, which carries the translator identity digest in the key
    // and the header, and issue #651 adds a compact report section appended
    // after the module payload carrying scalar LiftReport fields and the
    // sorted unsupported-form name list.  An entry of an earlier format is a
    // key this build would never compute again and is refused and deleted
    // rather than served.
    static constexpr uint32_t kFormatVersion = 4;
    // The largest module one entry may hold.  A length word past this is refused
    // before anything is sized from it.
    static constexpr uint64_t kMaxEntryBytes = 64ull * 1024ull * 1024ull;
    // The file name suffix of an entry.
    static constexpr const char* kEntrySuffix = ".dxilcache";

    LiftCache();
    explicit LiftCache(std::string directory);
    // A cache that lifts under an explicit translator identity.  The owner or a
    // test uses this to present another identity; the default constructors use
    // `CurrentTranslatorIdentity()`.
    LiftCache(std::string directory, gpu::TranslatorIdentity identity);

    // The translator identity this cache keys its entries under.
    gpu::TranslatorIdentity Identity() const;

    // Issue #585: translator reload.  When `identity` differs from the one the
    // cache holds, every in-memory entry is retired and counted, the identity
    // is replaced, and the cache directory is swept of entries carrying another
    // translator identity (each deleted and counted).  Reloading the same
    // identity retires nothing and returns zero.
    uint64_t ReloadTranslator(const gpu::TranslatorIdentity& identity);

    // Issue #585: device ownership.  `BindDevice` binds the cache to an opaque
    // device token (never a pointer).  `RetireForDeviceTeardown` is called by
    // the device owner before the device is released: it retires every
    // in-memory entry, counts them, drops the binding and detaches the cache,
    // so it answers no lookup and accepts no lift until bound again.  A second
    // teardown call is a no-op.
    bool BindDevice(uint64_t device_token);
    void RetireForDeviceTeardown();
    bool IsDetached() const;
    bool HasBoundDevice() const;
    uint64_t BoundDeviceToken() const;

    // Deletes entry files in the cache directory whose translator digest is not
    // this cache's identity and returns how many were deleted.  Foreign files
    // are never touched; only names carrying the cache's own entry suffix are
    // inspected.
    uint64_t RetireStaleDiskEntries();

    // Issue #565: single flight per lift key.  A caller that asks for a key
    // whose lift is already running waits for that lift and then answers from
    // the memory entry it stored, instead of lifting the same program beside
    // it.  The two-state preload on two pool workers needs this: a host whose
    // wave range lets the lifted container compile preloads both states and
    // they share one shader.

    // Point the cache at a directory.  Entries already in memory are kept, so a
    // caller can set the directory after constructing the cache.  An empty
    // directory makes the cache memory-only and stops every write.
    void SetDirectory(std::string directory);
    std::string Directory() const;

    // Lifts `program` under `options`, answering from memory first, from the
    // disk entry second and from the translator last.  A miss, a rejected entry
    // or a failed write is not an error: the module is lifted and the entry is
    // healed.  The status is the translator's, so a program that cannot be
    // lifted still reports why.
    //
    // `report` (optional) is filled either way: a cold lift from the translator's
    // own report, a cached one from the stored summary in the entry, so a caller
    // cannot tell a hit from a miss by what the module says about itself.
    // `out_hit` (optional) is set to true when the module came from the cache
    // (memory or disk), false when it was a cold lift or a healed entry.
    Status Lift(const NativeProgram& program, const LiftOptions& options,
                std::vector<uint8_t>& out_dxbc, uint64_t contract_digest = 0,
                LiftReport* report = nullptr, bool* out_hit = nullptr);

    // The read half on its own: true when a validated entry was copied into
    // `out_dxbc`, false on a miss or on an entry that failed validation (which
    // is deleted).  If `out_report` is non-null and the entry was found, it is
    // filled from the stored report section; on a miss it is zeroed.
    bool Lookup(const LiftKey& key, std::vector<uint8_t>& out_dxbc,
                LiftReport* out_report = nullptr);

    // Warm-up.  `WarmUpFromDisk` reads every entry in the directory into the
    // memory table and answers how many were accepted.  `WarmUp` pre-lifts each
    // listed program (and so writes what it lifts), which is what a runner does
    // at boot for the shaders it knows it will need.
    uint32_t WarmUpFromDisk();
    uint32_t WarmUp(const std::vector<NativeProgram>& programs, const LiftOptions& options,
                    uint64_t contract_digest = 0);

    // Where an entry for `key` is read from and written to.
    std::string EntryPath(const LiftKey& key) const;

    LiftCacheStats Stats() const;
    size_t MemoryEntries() const;
    // Issue #1018: the report table kept beside the resident modules.
    size_t MemoryReportEntries() const;
    // Drops every memory entry.  The directory is left alone.
    void Clear();

    // Issue #930: the byte cap on the in-memory table.  `SetMemoryCapBytes`
    // replaces the cap (0 turns it off) and enforces it at once; the
    // constructors read `BLACKWALL_LIFT_CACHE_MAX_BYTES` as the initial cap.
    // An entry is only evicted when the cache can re-read it from its directory,
    // so a cache with no directory refuses to evict and keeps every entry.
    void SetMemoryCapBytes(uint64_t bytes);
    uint64_t MemoryCapBytes() const;

private:
    // Reads one entry file and validates all of it.  `expected` is null for a
    // warm-up read, where the key comes from the file itself, and the key to
    // match otherwise.  If `out_report` is non-null and the entry has a valid
    // report section, it is filled from the stored summary.
    bool ReadEntry(const std::string& path, const LiftKey* expected, LiftKey* out_key,
                   std::vector<uint8_t>& out_dxbc, LiftReport* out_report = nullptr);
    // Writes one entry atomically: a temporary file in the same directory first,
    // then a replace under a single call.  A crash leaves the old entry or none,
    // never half an entry.  If `report` is non-null, a report section is appended
    // after the module payload carrying the diagnostic summary.
    bool WriteEntry(const LiftKey& key, const std::vector<uint8_t>& dxbc,
                    const LiftReport* report = nullptr);

    // Deletes entry files whose header parses as this format and whose
    // translator digest differs from `identity_.digest`.  Caller holds mutex_.
    uint64_t SweepStaleDiskEntriesLocked();

    // Issue #930: the in-memory table as an LRU list.  `memory_` maps a key to
    // its bytes and its node in `lru_`, which holds the most recently used key
    // at the front and the least recently used at the back.  `memory_bytes_`
    // is the sum of the resident payload sizes.  Caller holds mutex_.
    struct MemoryEntry {
        std::vector<uint8_t> bytes;
        std::list<uint64_t>::iterator lru_position;
    };
    // Inserts or updates one entry, moves it to the front of the LRU list and
    // enforces the byte cap. Answers whether the entry is still resident.
    bool StoreMemoryEntryLocked(uint64_t combined_key, const std::vector<uint8_t>& bytes);
    // Copies the entry into `out_dxbc` and moves it to the front of the LRU
    // list; false on a memory miss.
    bool TakeMemoryEntryLocked(uint64_t combined_key, std::vector<uint8_t>& out_dxbc);
    // Evicts least-recently-used entries until the table fits the cap or no
    // remaining entry can be re-read from disk.  No-op while the cap is 0.
    void EnforceMemoryCapLocked();
    // True when the entry file exists in the cache directory, so an eviction
    // loses nothing: the next lookup reads the bytes back from disk.
    bool MemoryEntryCanBeRereadLocked(uint64_t combined_key) const;
    // Drops every resident entry and resets the byte count.  Caller holds mutex_.
    void ClearMemoryLocked();

    // One lift in flight, keyed by LiftKey::combined: waiters block on its
    // condition variable until the leader sets `done`.
    struct InFlightLift {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
    };
    // Removes the in-flight entry for `combined_key` when it is still `mine`
    // and wakes every waiter.  Safe to call after a teardown or a failed lift.
    void FinishInFlightLift(uint64_t combined_key, const std::shared_ptr<InFlightLift>& mine);

    mutable std::mutex mutex_;
    std::string directory_;
    std::unordered_map<uint64_t, MemoryEntry> memory_;
    std::list<uint64_t> lru_;
    uint64_t memory_bytes_ = 0;
    uint64_t memory_cap_bytes_ = 0;
    std::unordered_map<uint64_t, std::shared_ptr<InFlightLift>> in_flight_;
    std::unordered_map<uint64_t, LiftReport> memory_reports_;
    LiftCacheStats stats_;
    gpu::TranslatorIdentity identity_;
    gpu::LiftDeviceBinding device_;
    bool detached_ = false;
};

}  // namespace blackwall::rdna2
