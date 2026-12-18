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
