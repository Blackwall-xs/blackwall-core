// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_native.h"

namespace blackwall {

namespace rdna2 {
class LiftCache;
struct ExtraOutputRow;
}

namespace gpu {
class LearnedShaderFallback;
}

enum class ShaderContainerKind : uint32_t {
    Unknown = 0,
    Dxbc = 1,
    Dxil = 2,
    ScarlettRdna2 = 3,
    // A bare GFX10/RDNA2 instruction stream with no container magic at all: the
    // form the pipeline cache's own stage records carry (issue #301). The whole
    // block is the program, and the stage comes from the program's own exports.
    RawRdna2Program = 4,
};

enum class ShaderStage : uint32_t {
    Unknown = 0,
    Vertex = 1,
    Pixel = 2,
    Compute = 3,
    Geometry = 4,
    Hull = 5,
    Domain = 6,
    Library = 7,  // DXR raytracing library (lib_6_3+)
};

struct ShaderModuleInfo {
    ShaderContainerKind kind = ShaderContainerKind::Unknown;
    ShaderStage stage = ShaderStage::Unknown;
    uint32_t byte_size = 0;
    uint32_t chunk_count = 0;
    uint32_t input_param_count = 0;
    uint32_t output_param_count = 0;
    uint32_t shader_model_major = 0;
    uint32_t shader_model_minor = 0;
    // Issue #565: the wave lane range the container's PSV0 runtime info
    // declares: the width the module asks the host to run it at. The defaults
    // are the unconstrained range a module that declares no wave width
    // carries (0 and UINT32_MAX), which is what the lifted lowering writes
    // for a compute module with no wave operation.
    uint32_t wave_lane_count_min = 0;
    uint32_t wave_lane_count_max = 0xFFFFFFFFu;
    uint64_t content_hash = 0;
    bool has_raytracing_exports = false;
    bool has_embedded_root_signature = false;
    bool has_xbox_private_chunks = false;
    bool has_xdat = false;
    uint32_t xdat_entry_count = 0;
    // Where the DXIL part carrying that table sits inside the container: the
    // DXBC chunk the table's program offsets are relative to, which is the range
    // the table's programs are extracted from.
    uint32_t xdat_part_offset = 0;
    uint32_t xdat_part_size = 0;
    uint32_t native_code_offset = 0;
    uint32_t native_code_size = 0;
    std::vector<std::string> chunk_fourccs;
};

struct ShaderTranslationResult {
    ShaderModuleInfo source_info;
    std::vector<uint8_t> pc_bytecode;
    uint64_t translated_hash = 0;
    // Issue #1078: the translation certificate the lifted shader was produced
    // under. `lift_options_digest` is the lifter's LiftOptionsDigest over the
    // program's options and pass ABI versions; `shader_ir_digest` is the
    // identity of the program whose IR was lowered (the console container's
    // content hash for a pass-through module). Zero for a module no lift ran on.
    uint64_t lift_options_digest = 0;
    uint64_t shader_ir_digest = 0;
    uint32_t stripped_xbox_chunks = 0;
    // A module the RDNA2 lifter produced from a console program, whose
    // `scratch_*` spills name the per-draw spill arena at UAV register 1: the
    // caller has to allocate and bind that arena for the spills to reach memory.
    bool uses_spill_arena = false;
    // Stage F49: this pixel shader was lifted with the `kImmediateExit` quad
    // helper fallback because the learned-fallback table named it, so a run can
    // say why a shader was lifted the way it was instead of leaving it a mystery
    // in a driver that stopped hanging.
    bool learned_quad_fallback = false;
    // Issue #564: the program's unlowered instructions, by name, sorted and
    // deduplicated, copied from `rdna2::LiftReport::unsupported_opcodes`. A name
    // here is an instruction that fell through to the lifter's conservative
    // fallback; an empty list is a module that lowered whole, or a translation
    // the lift cache answered: the cache stores the module bytes and not the
    // report, the same limit `LiftReport::loop_guards` and
    // `LiftReport::view_index_clamps` state. Under
    // `BLACKWALL_UNSUPPORTED_OPCODE_POLICY=reject` the translation is refused
    // with the same names in the status message and this list is still filled,
    // so a caller learns which forms caused the refusal from the result as well
    // as from the error.
    std::vector<std::string> unsupported_opcodes;
};

// Issue #564: what a translation does with a program that uses an RDNA2 form
// the lifter has no DXIL lowering for. `kDiagnose` (the default) keeps the
// conservative zero fallback, names the forms in
// `ShaderTranslationResult::unsupported_opcodes`, logs one line and counts the
// program; `kReject` refuses the translation with the forms named in the
// error, so a frame is never drawn from a partial module.
inline constexpr const char* kUnsupportedOpcodePolicyEnv =
    "BLACKWALL_UNSUPPORTED_OPCODE_POLICY";

enum class UnsupportedOpcodePolicy : uint8_t {
    kDiagnose = 0,
    kReject = 1,
};

// The policy as the docs, the log line and the tests spell it:
// "diagnose" or "reject".
const char* UnsupportedOpcodePolicyName(UnsupportedOpcodePolicy policy) noexcept;

// Parses one spelling of `BLACKWALL_UNSUPPORTED_OPCODE_POLICY`. `reject`
// (case-insensitive) selects kReject; unset, empty, `diagnose` or any other
// value keeps kDiagnose. A value that is neither word reports itself through
// `out_unparseable` when the caller passes one, so a typo cannot pass for a
// deliberate spelling.
UnsupportedOpcodePolicy ResolveUnsupportedOpcodePolicy(const char* env_value,
                                                        bool* out_unparseable = nullptr) noexcept;

// Issue #564: what the process's translations have done with programs that use
// an unlowered form since the counters were last reset. `diagnosed` counts
// translations that kept the fallback and named their forms, `refused` counts
// translations the reject policy refused. Read by the shim's `[STATS]` line and
// by tests; process-wide and atomic, so any translation call site's work is
// counted once per translation.
struct ShaderUnsupportedOpcodeCounters {
    uint64_t diagnosed = 0;
    uint64_t refused = 0;
};

ShaderUnsupportedOpcodeCounters GetShaderUnsupportedOpcodeCounters();
void ResetShaderUnsupportedOpcodeCounters();

// Issue #622: structural validation ahead of the driver pipeline compile.
// The table-driven validators in structural_validators.h used to be library
// code with no runtime caller, so a malformed container or pipeline-cache
// record reached the driver compiler and came back as a driver fault or a bare
// refusal naming no rule. A translated module, a DXBC container entering the
// translator and the pipeline-cache metadata and input-signature blocks are
// now walked by those validators before any driver work: every failed rule
// writes one `[Blackwall][structural]` line naming the rule id and the
// container digest, and the check is counted once in the shim's `[STATS]` line
// (`structural=`, `structural_refused=`). `kDiagnose` (the default) logs and
// keeps the previous bytes byte-identical; `kReject` refuses the translation or
// decode with StatusCode::ShaderError and the first rule id in the message. The
// policy is read fresh on every translation and every cache-record decode, so
// changing the switch takes effect without a restart. The checks run at state
// creation and record decode only, never on a draw.
inline constexpr const char* kStructuralPolicyEnv = "BLACKWALL_STRUCTURAL_POLICY";

enum class StructuralPolicy : uint8_t {
    kDiagnose = 0,
    kReject = 1,
};

// The policy as the docs, the log line and the tests spell it:
// "diagnose" or "reject".
const char* StructuralPolicyName(StructuralPolicy policy) noexcept;

// Parses one spelling of `BLACKWALL_STRUCTURAL_POLICY`. `reject`
// (case-insensitive) selects kReject; unset, empty, `diagnose` or any other
// value keeps kDiagnose. A value that is neither word reports itself through
// `out_unparseable` when the caller passes one, so a typo cannot pass for a
// deliberate spelling.
StructuralPolicy ResolveStructuralPolicy(const char* env_value,
                                         bool* out_unparseable = nullptr) noexcept;

// What the process's translations and pipeline-cache decodes have done with
// containers that broke a structural rule since the counters were last reset.
// `diagnosed` counts checks that found at least one rule under kDiagnose;
// `refused` counts checks refused under kReject. Process-wide and atomic, read
// by the shim's `[STATS]` line and by tests.
struct StructuralValidationCounters {
    uint64_t diagnosed = 0;
    uint64_t refused = 0;
};

StructuralValidationCounters GetStructuralValidationCounters();
void ResetStructuralValidationCounters();

// Issue #644: the RDNA 2 driver hazard gates.
//
// The RX 6000 class is the reference target. Four small gates each close a
// named failure class on that class, and each is off by default until a run
// measures it. The bits are collected in one mask (`HazardGate`), carried on
// `rdna2::LiftOptions::hazard_gates` and folded into the lift key, so a changed
// gate set invalidates cached translations and every gate off reproduces the
// module bytes the tree emitted before the gates existed.
//
//  - `kCompareListSeparate`: a submitted list whose compare set meets the
//    write set of an earlier list of the same `ExecuteCommandLists` batch is
//    executed in a call of its own (`execute_hazards.h`, the shim's execute
//    call site).
//  - `kDiscardExitBlock`: a pixel program's discard calls are unified into one
//    exit block, so killed lanes stay alive through the quad and derivative
//    work of the program instead of leaving early.
//  - `kCountTestFold`: a repeated count test behind a join is folded on an
//    AMD host only, where the join's joined constant decides the branch. It
//    never fires on another vendor's class.
//  - `kWaveReadMask`: every wave-lane read index the lowering emits is masked
//    to the guest wave's lane mask (the RDNA 2 rule that `v_readlane_b32`
//    masks its lane source to the wave's width).
inline constexpr const char* kHazardGatesEnv = "BLACKWALL_RDNA2_HAZARD_GATES";

enum class HazardGate : uint32_t {
    kNone = 0u,
    kCompareListSeparate = 1u << 0,
    kDiscardExitBlock = 1u << 1,
    kCountTestFold = 1u << 2,
    kWaveReadMask = 1u << 3,
};

inline constexpr uint32_t kAllHazardGates = 0x0Fu;

// The word the docs, the log line and the tests spell one gate with:
// "compare-list", "discards", "count-fold" and "read-mask".
const char* HazardGateName(HazardGate gate) noexcept;

// Parses one spelling of `BLACKWALL_RDNA2_HAZARD_GATES`. The accepted values
// are `all` (every gate), `off`, `0`, `false`, `no` or empty (no gate, the
// default), or a comma- or plus-separated list of gate words, each of which
// accepts the short and the long spelling (`compare`/`compare-list`,
// `discard`/`discards`, `count`/`count-fold`, `mask`/`read-mask`). A token that
// names no gate is skipped and reported through `out_unparseable` when the
// caller passes one, so a typo cannot pass for a deliberate spelling.
uint32_t ResolveHazardGates(const char* env_value, bool* out_unparseable = nullptr) noexcept;

// The gate mask the process environment holds, read fresh on every call so a
// test can flip it in-process.
uint32_t ActiveHazardGates() noexcept;

// What the process's gates have done since the counters were last reset.
// `compare_lists_separated` counts the lists given an execute call of their
// own, `discard_exits_unified` the pixel discard calls moved into the one exit
// block, `count_tests_folded` the join edges bypassed by the count-test fold
// and `wave_reads_masked` the wave-lane read indices the mask rule covered.
// Process-wide and atomic, printed on the shim's `[STATS]` line while a gate
// is armed and read by tests.
struct HazardGateCounters {
    uint64_t compare_lists_separated = 0;
    uint64_t discard_exits_unified = 0;
    uint64_t count_tests_folded = 0;
    uint64_t wave_reads_masked = 0;
};

HazardGateCounters GetHazardGateCounters();
void ResetHazardGateCounters();

// Adds `count` to one gate's counter. A null count adds nothing.
void AddHazardGateCount(HazardGate gate, uint64_t count) noexcept;

uint64_t HashShaderBytes(const uint8_t* data, size_t size);

Status InspectShaderContainer(const std::vector<uint8_t>& bytecode, ShaderModuleInfo& out_info);

// Translates a Scarlett/Xbox DXBC or DXIL container into a PC-compatible DXBC/DXIL
// container.
//
// A container that carries a native RDNA2 program is lifted, not passed through:
// an `XS2\0`/`FSPX` Scarlett blob, and a DXBC container whose DXIL part carries an
// Xbox `XDAT` table, both name the program the console would run, and the program
// the table holds for the container's own stage is extracted and lifted to PC
// DXIL. A container that carries no native program but does carry Xbox-private
// chunks (XBOX, XS2M, XDBG) has them stripped and the chunk offset table rebuilt.
//
// `lift_cache` (optional) is where a lift that has to run is kept and where a
// later translation of the same program is answered from, so a title that asks
// for the same state twice - or a later run of it - pays for one lift. The module
// a cache answers with is the module this translation emits; `contract_digest` is
// whatever contract of the caller's the lift is signed against (a root layout),
// and 0 for a caller that has none.
//
// `learned_fallback` (optional, stage F49) is the table of pixel-shader hashes an
// earlier removal blamed. A container whose own hash the table names is lifted as
// a pixel program with the `kImmediateExit` quad-helper fallback, and the lift
// options are part of the cache's contract digest, so a cached module from before
// the shader was learned is never answered for a learned one.
//
// Issue #564: a program that uses an instruction the lift has no DXIL lowering
// for is answered by `BLACKWALL_UNSUPPORTED_OPCODE_POLICY`. Under `diagnose`
// (unset, empty or any other value) the lift keeps the conservative fallback,
// the result names the forms and one line is logged with the program digest;
// under `reject` the translation fails with `StatusCode::UnsupportedFormat` and
// the forms in the message. The switch is read fresh on every translation and
// the policy is part of the lift key, so a cached module from one policy is
// never answered for the other.
Status TranslateXboxShaderToPc(
    const std::vector<uint8_t>& xbox_bytecode,
    ShaderTranslationResult& out_result,
    rdna2::LiftCache* lift_cache = nullptr,
    uint64_t contract_digest = 0,
    const gpu::LearnedShaderFallback* learned_fallback = nullptr,
    const struct ShaderStageMetadata* stage_metadata = nullptr,
    const std::vector<rdna2::ExtraOutputRow>* extra_outputs = nullptr);

// The root-layout metadata a pipeline-cache record's stage slot carries
// (issue #301).  The slot's metadata rows state, in the console's own form,
// which root parameters the stage's user data holds and which resources the
// stage declares; decoded, they are the `RootLayoutEntry` and
// `UsedResourceEntry` tables the RDNA2 lifter's binding resolution reads, so
// the lifted module names the bindings the record's root signature actually
// covers instead of the fallback guesses.
struct ShaderStageMetadata {
    std::vector<rdna2::RootLayoutEntry> layout;
    std::vector<rdna2::UsedResourceEntry> used;
    // The input-signature blob's elements, when the caller decoded one for
    // this stage.  Empty means the blob was absent or refused.
    std::vector<rdna2::CacheInputElement> inputs;
    // The stage's own root signature, the DXBC container the console compiled
    // the program against, which the metadata rows carry after their digest.
    // Empty when the block states none.
    std::vector<uint8_t> signature;
};

// Decodes a pipeline-cache record's input-signature blob into `out`.  The blob
// opens with a fixed eighty-byte header whose last word is the element count
// and whose size word states how far the count field sits from the blob's end;
// each element is a length-prefixed name followed by a fixed tail that states
// the blob's format word and the byte offset the element starts at.  Refuses
// a truncated header, a size word that does not match the blob, an element
// list that runs past the blob, a name that runs past the blob, an empty name
// or a tail that runs past the blob.
Status DecodePipelineCacheInputSignature(const uint8_t* data, size_t bytes,
                                         std::vector<rdna2::CacheInputElement>& out);

// Decodes a stage slot's metadata rows into `out`.  The rows are 16-byte
// records `{tag, w1, w2, w3}` opening with the tag-2 header row and carrying
// 32-byte binding entries (tag 0x41 paired with tag 0x42 kind rows) and a
// trailing tag-0x43 code digest.  A block that does not match this grammar
// returns the argument error and leaves `out` empty: the caller keeps the
// fallback it had rather than lifting against half of a layout it cannot
// read.
Status DecodePipelineCacheStageMetadata(const uint8_t* rows, size_t bytes,
                                        ShaderStageMetadata& out);

// Issue #831: the fixed-function state a pipeline-cache record's
// fixed-function block carries, in the host's own numeric enum values (the
// D3D12_* enum numbers).  Boolean fields use three states: 0 not stated, 1 on,
// 2 off.  A zero field is one the record did not carry or whose word the host's
// enum table refuses, so the caller keeps its documented default for it.  When
// a record states an enable (blend, depth test, stencil) but leaves a dependent
// factor or function unstated or refused, the decoder fills the host-valid
// fallback documented in docs/D3D12X_TRANSLATION.md and counts it in
// `defaulted_fields`.
struct CacheFixedFunctionBlendTarget {
    uint32_t blend_enable = 0;
    uint32_t src_blend = 0;
    uint32_t dest_blend = 0;
    uint32_t blend_op = 0;
    uint32_t src_blend_alpha = 0;
    uint32_t dest_blend_alpha = 0;
    uint32_t blend_op_alpha = 0;
    uint32_t write_mask = 0;
};

struct CacheFixedFunctionState {
    // Rasterizer group.
    uint32_t fill_mode = 0;
    uint32_t cull_mode = 0;
    uint32_t front_counter_clockwise = 0;
    uint32_t depth_clip_enable = 0;
    uint32_t multisample_enable = 0;
    uint32_t antialiased_line_enable = 0;
    uint32_t forced_sample_count = 0;
    uint32_t conservative_raster = 0;
    // Depth-stencil group.
    uint32_t depth_enable = 0;
    uint32_t depth_write_mask = 0;
    uint32_t depth_func = 0;
    uint32_t stencil_enable = 0;
    uint32_t stencil_read_mask = 0;
    uint32_t stencil_write_mask = 0;
    uint32_t front_stencil_fail_op = 0;
    uint32_t front_stencil_depth_fail_op = 0;
    uint32_t front_stencil_pass_op = 0;
    uint32_t front_stencil_func = 0;
    uint32_t back_stencil_fail_op = 0;
    uint32_t back_stencil_depth_fail_op = 0;
    uint32_t back_stencil_pass_op = 0;
    uint32_t back_stencil_func = 0;
    // Blend group.
    uint32_t independent_blend_enable = 0;
    CacheFixedFunctionBlendTarget blend_targets[8];
    // Render-target group.
    uint32_t num_render_targets = 0;
    uint32_t rtv_formats[8] = {};
    uint32_t dsv_format = 0;
    // Sample-description group.
    uint32_t sample_count = 0;
    uint32_t sample_quality = 0;
    // Topology group.
    uint32_t primitive_topology_type = 0;
    // Decode accounting: words the block stated with a host-valid value, and
    // words it stated that were refused plus the host-valid fallbacks filled.
    uint32_t decoded_fields = 0;
    uint32_t defaulted_fields = 0;
};

// Decodes a pipeline-cache record's fixed-function block into `out`.  The
// block's grammar lives in docs/D3D12X_TRANSLATION.md and beside
// ValidatePipelineCacheFixedFunctionStructure.  A block that fails the header
// shape, tag, size, version, group mask or group bounds returns ShaderError
// with a named reason and leaves `out` cleared, so the caller keeps the
// documented defaults.  A field word the host's enum table refuses leaves that
// field at zero, counts it in `defaulted_fields` and does not fail the block.
Status DecodePipelineCacheFixedFunction(const uint8_t* data, size_t bytes,
                                        CacheFixedFunctionState& out);

// Issue #1261: stable digests of the decoded pipeline-cache state inputs. The
// early COM cache-desc reuse key folds these instead of the raw record bytes:
// the raw leading structure blocks and copied metadata vary between repeated
// requests for one record, while the decoded fixed-function state, vertex
// input signature and stage metadata are what the host state is actually built
// from. Two records that decode to different states therefore never share a
// key, and a repeated record with the same decoded state always does.
// HashCacheFixedFunctionShape excludes the decode accounting fields
// (decoded_fields, defaulted_fields); the effective state values carry the
// host-valid defaults the decoder filled.
uint64_t HashCacheFixedFunctionShape(const CacheFixedFunctionState& state);
uint64_t HashCacheInputSignatureShape(const std::vector<rdna2::CacheInputElement>& elements);
uint64_t HashCacheStageMetadataShape(const ShaderStageMetadata& metadata);

// F46, issue #176: the opt-in per-hash shader override loader.
//
// `BLACKWALL_SHADER_OVERRIDE_DIR` names a directory of replacement modules, one
// file per shader, named by the console container's own hash as sixteen lower
// case hex digits with the `.dxil` suffix (`3fa1c2d4b5e60718.dxil`).  It is a
// debugging and A/B path: the override replaces the module the translation
// would have produced, so a shader can be swapped without rebuilding the title
// that carries it.  The directory is read fresh on every translation, so a file
// can be dropped in and taken out while a run is up.
//
// The override is validated, not trusted: it has to be a DXBC container whose
// `PSV0` runtime info names the same stage as the program it replaces, so an
// override written for another stage is refused rather than loaded into a state
// that cannot run it.  It is not checked against the console signature or the
// bindings the replaced module carried - that is the loader's stated limit, and
// the refusals are the loud kind: a file that exists and fails the checks fails
// the translation, while a hash with no file translates normally.

// The directory the environment names, or an empty string when the variable is
// unset or blank.  Read on every call, never cached, so a test or a run can
// change it underneath the translations.
std::string ShaderOverrideDirectory();

// Reads, checks and returns the override for `shader_hash` out of `directory`.
// `out_found` says whether an override was in play at all: false with an Ok
// status when the directory is empty or no file names the hash, true with the
// container in `out_container` when one was read and accepted.  A file that
// exists and fails a check is an Error that names the file and the reason - the
// caller placed that file on purpose, so a silent skip would hide its own
// mistake.
Status TryLoadShaderOverride(uint64_t shader_hash, ShaderStage stage,
                             const std::string& directory,
                             std::vector<uint8_t>& out_container, bool& out_found);

// Compiles HLSL source to DXBC bytecode using d3dcompiler (Windows).
// target examples: "vs_5_0", "ps_5_0", "cs_5_0".
Status CompileHlslToDxbc(
    const std::string& hlsl_source,
    const std::string& entry_point,
    const std::string& target,
    std::vector<uint8_t>& out_bytecode);

// Thread-safe in-memory shader/PSO blob cache keyed by 64-bit hash.
class ShaderCache {
public:
    bool Lookup(uint64_t key, std::vector<uint8_t>& out_blob);
    void Store(uint64_t key, std::vector<uint8_t> blob);
    void Clear();

    uint64_t hits() const;
    uint64_t misses() const;
    size_t entry_count() const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, std::vector<uint8_t>> entries_;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
};

}  // namespace blackwall
