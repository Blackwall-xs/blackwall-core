// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/descriptor_mirror.h"
#include "blackwall/gpu/device_class.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_fallback_learn.h"
#include "blackwall/gpu/structural_validators.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#include <d3dcompiler.h>
#endif

namespace blackwall {

namespace {

constexpr uint64_t kFnvOffset = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void WriteU32(uint8_t* p, uint32_t v) {
    std::memcpy(p, &v, sizeof(v));
}

bool IsXboxPrivateFourCC(const std::string& fourcc) {
    return fourcc == "XBOX" || fourcc == "XS2M" || fourcc == "XDBG" || fourcc == "XBIN";
}

// The hardware stage a container's own stage is a program of. A domain shader is
// the console's export shader (ES) record; a ray-tracing library holds mesh (MS)
// and amplification (AS) programs.
bool HwStageMatches(rdna2::HwStage hw, ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex: return hw == rdna2::HwStage::Vs;
        case ShaderStage::Pixel: return hw == rdna2::HwStage::Ps;
        case ShaderStage::Compute: return hw == rdna2::HwStage::Cs;
        case ShaderStage::Geometry: return hw == rdna2::HwStage::Gs;
        case ShaderStage::Hull: return hw == rdna2::HwStage::Hs;
        case ShaderStage::Domain: return hw == rdna2::HwStage::Es;
        case ShaderStage::Library: return hw == rdna2::HwStage::Ms || hw == rdna2::HwStage::As;
        case ShaderStage::Unknown: return false;
    }
    return false;
}

ShaderStage DecodeDxbcProgramType(uint16_t program_type) {
    switch (program_type) {
        case 0: return ShaderStage::Pixel;
        case 1: return ShaderStage::Vertex;
        case 2: return ShaderStage::Geometry;
        case 3: return ShaderStage::Hull;
        case 4: return ShaderStage::Domain;
        case 5: return ShaderStage::Compute;
        case 6: return ShaderStage::Library;
        default: return ShaderStage::Unknown;
    }
}

// The stage a container's PSV0 runtime info names.  The runtime info block
// begins after the chunk's own size word, and its stage byte sits at offset 24
// (`info[24] = p.stage` in the builder); 0xFF means the container names no
// stage this can read.
uint8_t ReadPsv0StageByte(const std::vector<uint8_t>& container) {
    if (container.size() < 32u ||
        std::memcmp(container.data(), "DXBC", 4) != 0) {
        return 0xFFu;
    }
    const uint32_t count = ReadU32(container.data() + 28);
    if (count > 512u || 32ull + 4ull * count > container.size()) {
        return 0xFFu;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(container.data() + 32 + 4 * i);
        if (off + 8 > container.size() || off + 8 + 28 > container.size()) continue;
        if (std::memcmp(container.data() + off, "PSV0", 4) != 0) continue;
        return container[off + 8 + 4 + 24];
    }
    return 0xFFu;
}

// The largest bare instruction stream the cache-record probe reads. The
// records the boot hands the slot carry stage programs of a few hundred bytes;
// anything larger was never one of those, and refusing to walk it keeps a
// malformed block from paying for a full decode. i316 raised the ceiling from
// 0x800: the shadow-filter record class' pixel stages are small, but a real
// stage program is not bounded by that, and the probe only runs after every
// container magic has failed, so a malformed block pays one bounded decode.
constexpr size_t kMaxBareProgramBytes = 0x8000u;

// Whether a block with no container magic is one of the pipeline cache's bare
// GFX10 stage programs (issue #301), and which stage it runs on. The block
// decodes as RDNA2 reachable from its first instruction, and the exports name
// the stage: a target in the colour range is a pixel program, one in the
// position range a vertex program. A hull program exports nothing (its patch
// constants go through LDS), so this read does not name one yet.
bool DecodeBareRdna2Stage(const uint8_t* code, size_t size, ShaderStage& out_stage) {
    out_stage = ShaderStage::Unknown;
    if (code == nullptr || size < 0x40u || (size & 3u) != 0u || size > kMaxBareProgramBytes) {
        return false;
    }
    std::vector<rdna2::Instruction> insts;
    if (!rdna2::DecodeProgram(code, size, insts).ok() || insts.empty()) {
        return false;
    }
    bool exports_colour = false;
    bool exports_position = false;
    bool exports_null = false;
    for (const auto& inst : insts) {
        if (inst.encoding != rdna2::Encoding::Exp || inst.words.empty()) continue;
        const uint32_t target = (inst.words[0] >> 4) & 0x3Fu;
        if (target <= 7u) {
            exports_colour = true;
        } else if (target >= 12u && target <= 15u) {
            exports_position = true;
        } else if (target == 8u) {
            exports_null = true;
        }
    }
    // A colour export is a pixel program's alone. A position export without one
    // is a vertex program's; a domain program exports position too, and the two
    // are not told apart by their exports (a gap the issue tracks).
    //
    // i316: an export through target 8 (NULL) with no colour and no position
    // is a pixel program too - the depth-only stages the boot's shadow-filter
    // records carry interpolate their inputs (v_interp_p1/p2_f32), gather from
    // the shadow map (image_gather4_lz) and write no colour target, so their
    // only export goes through NULL. Measured on the refused record blocks the
    // boot dumps; a program whose exports name nothing here stays refused.
    if (exports_colour) {
        out_stage = ShaderStage::Pixel;
        return true;
    }
    if (exports_position) {
        out_stage = ShaderStage::Vertex;
        return true;
    }
    if (exports_null) {
        out_stage = ShaderStage::Pixel;
        return true;
    }
    return false;
}

// The hardware stage a bare cache-record program runs on, from the stage the
// block's exports named above.
rdna2::HwStage HwStageOfBareProgram(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex: return rdna2::HwStage::Vs;
        case ShaderStage::Pixel: return rdna2::HwStage::Ps;
        case ShaderStage::Geometry: return rdna2::HwStage::Gs;
        case ShaderStage::Hull: return rdna2::HwStage::Hs;
        case ShaderStage::Domain: return rdna2::HwStage::Es;
        default: return rdna2::HwStage::Cs;
    }
}

// The PSV0 stage byte the override loader compares against the program it
// would replace: the six stages the ShaderStage enum spells.  A container
// naming one of the stages the enum does not carry (mesh, amplification) is
// not an override this loader accepts, which the error says.
bool Psv0StageMatches(uint8_t psv_stage, ShaderStage stage) {
    switch (psv_stage) {
        case 0u: return stage == ShaderStage::Pixel;
        case 1u: return stage == ShaderStage::Vertex;
        case 2u: return stage == ShaderStage::Geometry;
        case 3u: return stage == ShaderStage::Hull;
        case 4u: return stage == ShaderStage::Domain;
        case 5u: return stage == ShaderStage::Compute;
        case 6u: return stage == ShaderStage::Library;
        default: return false;
    }
}

// Issue #564: what the process's translations have done with programs that used
// a form the RDNA2 lifter has no DXIL lowering for.
std::atomic<uint64_t> g_unsupported_diagnosed{0};
std::atomic<uint64_t> g_unsupported_refused{0};

// Issue #622: what the process's structural checks have diagnosed or refused.
std::atomic<uint64_t> g_structural_diagnosed{0};
std::atomic<uint64_t> g_structural_refused{0};

// The digest the lifter's own loop-cap report names a program by: FNV-1a over
// the program's code with the lift cache's constants. The unsupported-opcode
// log line names the same digest, so one program is recognisable in both.
uint64_t ProgramCodeDigest(const rdna2::NativeProgram& program) {
    uint64_t h = rdna2::kLiftCacheFnvOffsetBasis;
    for (uint8_t byte : program.code) {
        h ^= static_cast<uint64_t>(byte);
        h *= rdna2::kLiftCacheFnvPrime;
    }
    return h;
}

// Sorts and deduplicates a form list, so two lifts of one program agree and a
// program that repeats a form names it once.
void NormaliseUnsupportedForms(std::vector<std::string>& forms) {
    std::sort(forms.begin(), forms.end());
    forms.erase(std::unique(forms.begin(), forms.end()), forms.end());
}

std::string JoinUnsupportedForms(const std::vector<std::string>& forms) {
    std::string joined;
    for (const std::string& form : forms) {
        if (!joined.empty()) joined += ",";
        joined += form;
    }
    return joined;
}

// Splits the comma-separated form list a reject refusal carries after
// `rdna2::kUnsupportedOpcodeRefusalPrefix`.
std::vector<std::string> FormsFromRefusalMessage(const std::string& message) {
    std::vector<std::string> forms;
    const std::string prefix(rdna2::kUnsupportedOpcodeRefusalPrefix);
    if (message.rfind(prefix, 0) != 0) return forms;
    const std::string tail = message.substr(prefix.size());
    size_t start = 0;
    while (start < tail.size()) {
        const size_t comma = tail.find(", ", start);
        const std::string name = comma == std::string::npos
                                     ? tail.substr(start)
                                     : tail.substr(start, comma - start);
        if (!name.empty()) forms.push_back(name);
        if (comma == std::string::npos) break;
        start = comma + 2;
    }
    NormaliseUnsupportedForms(forms);
    return forms;
}

// One line per program whose translation named an unlowered form: the program
// digest, the stage, the policy in force and the forms, so a wrong frame can be
// traced to the instruction that fell back instead of being a mystery.
void LogUnsupportedOpcodeProgram(uint64_t program_digest, ShaderStage stage,
                                 const std::vector<std::string>& forms,
                                 UnsupportedOpcodePolicy policy) {
    std::fprintf(stderr,
                 "[Blackwall][shader] unsupported opcodes: program=%016llx stage=%u "
                 "forms=%zu policy=%s names=%s\n",
                 static_cast<unsigned long long>(program_digest),
                 static_cast<unsigned>(stage), forms.size(),
                 UnsupportedOpcodePolicyName(policy), JoinUnsupportedForms(forms).c_str());
    std::fflush(stderr);
}

// Issue #622: one line per failed rule, naming the rule id and the digest of
// the container or record that failed it. A clean report writes nothing and
// moves no counter; a failed report counts once for the check, and under
// kReject the first rule id and digest travel in the refusal message too.
Status EnforceStructuralPolicy(const gpu::StructuralReport& report, uint64_t digest,
                               const char* container_kind, StructuralPolicy policy) {
    if (report.ok()) return Status::Ok();
    for (const gpu::StructuralFinding& finding : report.findings) {
        std::fprintf(stderr,
                     "[Blackwall][structural] container=%s rule=%s digest=%016llx "
                     "policy=%s detail=%s\n",
                     container_kind, finding.rule.c_str(),
                     static_cast<unsigned long long>(digest),
                     StructuralPolicyName(policy), finding.detail.c_str());
    }
    std::fflush(stderr);
    if (policy == StructuralPolicy::kReject) {
        g_structural_refused.fetch_add(1, std::memory_order_relaxed);
        std::string message = "structural validation refused container=";
        message += container_kind;
        char digest_text[24];
        std::snprintf(digest_text, sizeof(digest_text), "%016llx",
                      static_cast<unsigned long long>(digest));
        message += " digest=";
        message += digest_text;
        message += " rule=";
        message += report.findings.front().rule;
        if (report.findings.size() > 1u) {
            message += " findings=" + std::to_string(report.findings.size());
        }
        return Status::Error(StatusCode::ShaderError, std::move(message));
    }
    g_structural_diagnosed.fetch_add(1, std::memory_order_relaxed);
    return Status::Ok();
}

// Issue #622: reads the DXIL part out of a DXBC container and runs the
// bitcode/metadata validator over its bitcode. A container without a readable
// DXIL part contributes nothing here; the container validator reports its own
// shape faults instead.
void AppendDxilModuleFindings(const std::vector<uint8_t>& container,
                              gpu::StructuralReport* report) {
    if (report == nullptr || container.size() < 32u ||
        std::memcmp(container.data(), "DXBC", 4) != 0) {
        return;
    }
    const uint32_t count = ReadU32(container.data() + 28);
    if (count == 0u || count > 256u ||
        32ull + static_cast<size_t>(count) * 4ull > container.size()) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(container.data() + 32u + i * 4u);
        if (static_cast<uint64_t>(off) + 8ull > container.size()) continue;
        if (std::memcmp(container.data() + off, "DXIL", 4) != 0) continue;
        const uint32_t payload_size = ReadU32(container.data() + off + 4u);
        const size_t payload = static_cast<size_t>(off) + 8u;
        if (static_cast<uint64_t>(payload) + payload_size > container.size()) return;
        if (payload_size < 24u ||
            std::memcmp(container.data() + payload + 8u, "DXIL", 4) != 0) {
            return;
        }
        const uint32_t bitcode_offset = ReadU32(container.data() + payload + 16u);
        const uint32_t bitcode_size = ReadU32(container.data() + payload + 20u);
        if (bitcode_offset != 16u || bitcode_size == 0u ||
            static_cast<uint64_t>(bitcode_offset) + bitcode_size !=
                static_cast<uint64_t>(payload_size) - 8ull ||
            24ull + static_cast<uint64_t>(bitcode_size) > payload_size) {
            return;
        }
        const uint8_t* bitcode = container.data() + payload + 24u;
        const std::vector<uint8_t> module(bitcode, bitcode + bitcode_size);
        const gpu::StructuralReport sub = gpu::ValidateDxilModuleStructure(module);
        for (const gpu::StructuralFinding& finding : sub.findings) {
            report->Add(finding.rule.c_str(), finding.detail);
        }
        return;
    }
}

gpu::StructuralReport ValidateTranslatedModuleStructure(
    const std::vector<uint8_t>& container) {
    gpu::StructuralReport report = gpu::ValidateDxbcContainerStructure(container);
    AppendDxilModuleFindings(container, &report);
    return report;
}

}  // namespace

uint64_t HashShaderBytes(const uint8_t* data, size_t size) {
    uint64_t h = kFnvOffset;
    if (!data) {
        return h;
    }
    for (size_t i = 0; i < size; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= kFnvPrime;
    }
    return h;
}

namespace {

uint64_t ShapeFoldWord(uint64_t h, uint64_t value) {
    h ^= value;
    h *= kFnvPrime;
    return h;
}

uint64_t ShapeFoldBytes(uint64_t h, const void* data, size_t size) {
    if (data == nullptr) return h;
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= kFnvPrime;
    }
    return h;
}

uint64_t ShapeFoldString(uint64_t h, const std::string& text) {
    h = ShapeFoldWord(h, text.size());
    return ShapeFoldBytes(h, text.data(), text.size());
}

}  // namespace

// Issue #1261: stable digests of the decoded pipeline-cache state inputs, so
// the early COM cache-desc reuse key distinguishes every state-visible field
// while ignoring the volatile raw record bytes.
uint64_t HashCacheFixedFunctionShape(const CacheFixedFunctionState& state) {
    uint64_t h = kFnvOffset;
    h = ShapeFoldWord(h, state.fill_mode);
    h = ShapeFoldWord(h, state.cull_mode);
    h = ShapeFoldWord(h, state.front_counter_clockwise);
    h = ShapeFoldWord(h, state.depth_clip_enable);
    h = ShapeFoldWord(h, state.multisample_enable);
    h = ShapeFoldWord(h, state.antialiased_line_enable);
    h = ShapeFoldWord(h, state.forced_sample_count);
    h = ShapeFoldWord(h, state.conservative_raster);
    h = ShapeFoldWord(h, state.depth_enable);
    h = ShapeFoldWord(h, state.depth_write_mask);
    h = ShapeFoldWord(h, state.depth_func);
    h = ShapeFoldWord(h, state.stencil_enable);
    h = ShapeFoldWord(h, state.stencil_read_mask);
    h = ShapeFoldWord(h, state.stencil_write_mask);
    h = ShapeFoldWord(h, state.front_stencil_fail_op);
    h = ShapeFoldWord(h, state.front_stencil_depth_fail_op);
    h = ShapeFoldWord(h, state.front_stencil_pass_op);
    h = ShapeFoldWord(h, state.front_stencil_func);
    h = ShapeFoldWord(h, state.back_stencil_fail_op);
    h = ShapeFoldWord(h, state.back_stencil_depth_fail_op);
    h = ShapeFoldWord(h, state.back_stencil_pass_op);
    h = ShapeFoldWord(h, state.back_stencil_func);
    h = ShapeFoldWord(h, state.independent_blend_enable);
    for (uint32_t i = 0; i < 8u; ++i) {
        const CacheFixedFunctionBlendTarget& target = state.blend_targets[i];
        h = ShapeFoldWord(h, target.blend_enable);
        h = ShapeFoldWord(h, target.src_blend);
        h = ShapeFoldWord(h, target.dest_blend);
        h = ShapeFoldWord(h, target.blend_op);
        h = ShapeFoldWord(h, target.src_blend_alpha);
        h = ShapeFoldWord(h, target.dest_blend_alpha);
        h = ShapeFoldWord(h, target.blend_op_alpha);
        h = ShapeFoldWord(h, target.write_mask);
    }
    h = ShapeFoldWord(h, state.num_render_targets);
    for (uint32_t i = 0; i < 8u; ++i) h = ShapeFoldWord(h, state.rtv_formats[i]);
    h = ShapeFoldWord(h, state.dsv_format);
    h = ShapeFoldWord(h, state.sample_count);
    h = ShapeFoldWord(h, state.sample_quality);
    h = ShapeFoldWord(h, state.primitive_topology_type);
    return h;
}

uint64_t HashCacheInputSignatureShape(
    const std::vector<rdna2::CacheInputElement>& elements) {
    uint64_t h = kFnvOffset;
    h = ShapeFoldWord(h, elements.size());
    for (const rdna2::CacheInputElement& element : elements) {
        h = ShapeFoldString(h, element.name);
        h = ShapeFoldWord(h, element.index);
        h = ShapeFoldWord(h, element.format);
        h = ShapeFoldWord(h, element.offset);
    }
    return h;
}

uint64_t HashCacheStageMetadataShape(const ShaderStageMetadata& metadata) {
    uint64_t h = kFnvOffset;
    h = ShapeFoldWord(h, metadata.layout.size());
    for (const rdna2::RootLayoutEntry& entry : metadata.layout) {
        h = ShapeFoldWord(h, entry.root_type);
        h = ShapeFoldWord(h, entry.table_offset);
        h = ShapeFoldWord(h, entry.user_sgprs);
        h = ShapeFoldWord(h, entry.base_register);
        h = ShapeFoldWord(h, entry.first_user_data_dword);
        h = ShapeFoldWord(h, entry.root_slot);
        h = ShapeFoldWord(h, entry.register_space);
    }
    h = ShapeFoldWord(h, metadata.used.size());
    for (const rdna2::UsedResourceEntry& entry : metadata.used) {
        h = ShapeFoldWord(h, entry.resource_type);
        h = ShapeFoldWord(h, entry.root_type);
        h = ShapeFoldWord(h, entry.table_offset);
        h = ShapeFoldWord(h, entry.lower_bound);
        h = ShapeFoldWord(h, entry.stride);
        h = ShapeFoldWord(h, entry.descriptor_dwords);
        h = ShapeFoldWord(h, entry.first_user_data_dword);
        h = ShapeFoldWord(h, entry.root_slot);
        h = ShapeFoldWord(h, entry.value_type);
        h = ShapeFoldWord(h, entry.components);
        h = ShapeFoldWord(h, entry.register_space);
    }
    h = ShapeFoldWord(h, metadata.signature.size());
    h = ShapeFoldBytes(h, metadata.signature.data(), metadata.signature.size());
    return h;
}

const char* UnsupportedOpcodePolicyName(UnsupportedOpcodePolicy policy) noexcept {
    return policy == UnsupportedOpcodePolicy::kReject ? "reject" : "diagnose";
}

UnsupportedOpcodePolicy ResolveUnsupportedOpcodePolicy(const char* env_value,
                                                        bool* out_unparseable) noexcept {
    if (out_unparseable != nullptr) *out_unparseable = false;
    if (env_value == nullptr || env_value[0] == '\0') {
        return UnsupportedOpcodePolicy::kDiagnose;
    }
    auto equals_ci = [](const char* a, const char* b) {
        while (*a != '\0' && *b != '\0') {
            const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
            const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
            if (ca != cb) return false;
            ++a;
            ++b;
        }
        return *a == '\0' && *b == '\0';
    };
    if (equals_ci(env_value, "reject")) return UnsupportedOpcodePolicy::kReject;
    if (equals_ci(env_value, "diagnose")) return UnsupportedOpcodePolicy::kDiagnose;
    if (out_unparseable != nullptr) *out_unparseable = true;
    return UnsupportedOpcodePolicy::kDiagnose;
}

ShaderUnsupportedOpcodeCounters GetShaderUnsupportedOpcodeCounters() {
    ShaderUnsupportedOpcodeCounters counters;
    counters.diagnosed = g_unsupported_diagnosed.load(std::memory_order_relaxed);
    counters.refused = g_unsupported_refused.load(std::memory_order_relaxed);
    return counters;
}

void ResetShaderUnsupportedOpcodeCounters() {
    g_unsupported_diagnosed.store(0, std::memory_order_relaxed);
    g_unsupported_refused.store(0, std::memory_order_relaxed);
}

const char* StructuralPolicyName(StructuralPolicy policy) noexcept {
    return policy == StructuralPolicy::kReject ? "reject" : "diagnose";
}

StructuralPolicy ResolveStructuralPolicy(const char* env_value,
                                         bool* out_unparseable) noexcept {
    if (out_unparseable != nullptr) *out_unparseable = false;
    if (env_value == nullptr || env_value[0] == '\0') {
        return StructuralPolicy::kDiagnose;
    }
    auto equals_ci = [](const char* a, const char* b) {
        while (*a != '\0' && *b != '\0') {
            const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
            const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
            if (ca != cb) return false;
            ++a;
            ++b;
        }
        return *a == '\0' && *b == '\0';
    };
    if (equals_ci(env_value, "reject")) return StructuralPolicy::kReject;
    if (equals_ci(env_value, "diagnose")) return StructuralPolicy::kDiagnose;
    if (out_unparseable != nullptr) *out_unparseable = true;
    return StructuralPolicy::kDiagnose;
}

StructuralValidationCounters GetStructuralValidationCounters() {
    StructuralValidationCounters counters;
    counters.diagnosed = g_structural_diagnosed.load(std::memory_order_relaxed);
    counters.refused = g_structural_refused.load(std::memory_order_relaxed);
    return counters;
}

void ResetStructuralValidationCounters() {
    g_structural_diagnosed.store(0, std::memory_order_relaxed);
    g_structural_refused.store(0, std::memory_order_relaxed);
}

// Issue #644: what the process's RDNA 2 driver hazard gates have done.
std::atomic<uint64_t> g_hazard_compare_lists{0};
std::atomic<uint64_t> g_hazard_discard_exits{0};
std::atomic<uint64_t> g_hazard_count_tests{0};
std::atomic<uint64_t> g_hazard_wave_reads{0};

const char* HazardGateName(HazardGate gate) noexcept {
    switch (gate) {
        case HazardGate::kCompareListSeparate: return "compare-list";
        case HazardGate::kDiscardExitBlock: return "discards";
        case HazardGate::kCountTestFold: return "count-fold";
        case HazardGate::kWaveReadMask: return "read-mask";
        case HazardGate::kNone: return "none";
    }
    return "none";
}

namespace {

bool HazardGateTokenEquals(const std::string& token, const char* word) {
    size_t i = 0;
    for (; i < token.size() && word[i] != '\0'; ++i) {
        char a = token[i];
        char b = word[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return i == token.size() && word[i] == '\0';
}

}  // namespace

uint32_t ResolveHazardGates(const char* env_value, bool* out_unparseable) noexcept {
    if (out_unparseable != nullptr) *out_unparseable = false;
    if (env_value == nullptr) return 0u;
    const std::string value(env_value);
    if (value.empty()) return 0u;
    if (HazardGateTokenEquals(value, "off") || value == "0" ||
        HazardGateTokenEquals(value, "false") || HazardGateTokenEquals(value, "no")) {
        return 0u;
    }
    if (HazardGateTokenEquals(value, "all")) return kAllHazardGates;
    uint32_t gates = 0u;
    size_t start = 0;
    while (start <= value.size()) {
        size_t end = value.find_first_of(",+", start);
        if (end == std::string::npos) end = value.size();
        std::string token = value.substr(start, end - start);
        while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) {
            token.erase(token.begin());
        }
        while (!token.empty() && (token.back() == ' ' || token.back() == '\t')) {
            token.pop_back();
        }
        if (token.empty()) {
            if (out_unparseable != nullptr) *out_unparseable = true;
        } else if (HazardGateTokenEquals(token, "compare") ||
                   HazardGateTokenEquals(token, "compare-list")) {
            gates |= static_cast<uint32_t>(HazardGate::kCompareListSeparate);
        } else if (HazardGateTokenEquals(token, "discard") ||
                   HazardGateTokenEquals(token, "discards")) {
            gates |= static_cast<uint32_t>(HazardGate::kDiscardExitBlock);
        } else if (HazardGateTokenEquals(token, "count") ||
                   HazardGateTokenEquals(token, "count-fold")) {
            gates |= static_cast<uint32_t>(HazardGate::kCountTestFold);
        } else if (HazardGateTokenEquals(token, "mask") ||
                   HazardGateTokenEquals(token, "read-mask")) {
            gates |= static_cast<uint32_t>(HazardGate::kWaveReadMask);
        } else {
            if (out_unparseable != nullptr) *out_unparseable = true;
        }
        if (end == value.size()) break;
        start = end + 1;
    }
    return gates;
}

uint32_t ActiveHazardGates() noexcept {
    return ResolveHazardGates(std::getenv(kHazardGatesEnv));
}

HazardGateCounters GetHazardGateCounters() {
    HazardGateCounters counters;
    counters.compare_lists_separated = g_hazard_compare_lists.load(std::memory_order_relaxed);
    counters.discard_exits_unified = g_hazard_discard_exits.load(std::memory_order_relaxed);
    counters.count_tests_folded = g_hazard_count_tests.load(std::memory_order_relaxed);
    counters.wave_reads_masked = g_hazard_wave_reads.load(std::memory_order_relaxed);
    return counters;
}

void ResetHazardGateCounters() {
    g_hazard_compare_lists.store(0, std::memory_order_relaxed);
    g_hazard_discard_exits.store(0, std::memory_order_relaxed);
    g_hazard_count_tests.store(0, std::memory_order_relaxed);
    g_hazard_wave_reads.store(0, std::memory_order_relaxed);
}

void AddHazardGateCount(HazardGate gate, uint64_t count) noexcept {
    if (count == 0) return;
    switch (gate) {
        case HazardGate::kCompareListSeparate:
            g_hazard_compare_lists.fetch_add(count, std::memory_order_relaxed);
            break;
        case HazardGate::kDiscardExitBlock:
            g_hazard_discard_exits.fetch_add(count, std::memory_order_relaxed);
            break;
        case HazardGate::kCountTestFold:
            g_hazard_count_tests.fetch_add(count, std::memory_order_relaxed);
            break;
        case HazardGate::kWaveReadMask:
            g_hazard_wave_reads.fetch_add(count, std::memory_order_relaxed);
            break;
        case HazardGate::kNone:
            break;
    }
}

Status InspectShaderContainer(const std::vector<uint8_t>& bytecode, ShaderModuleInfo& out_info) {
    out_info = ShaderModuleInfo{};
    out_info.byte_size = static_cast<uint32_t>(bytecode.size());
    out_info.content_hash = HashShaderBytes(bytecode.data(), bytecode.size());

    if (bytecode.size() >= 4 && std::memcmp(bytecode.data(), "XS2\0", 4) == 0) {
        out_info.kind = ShaderContainerKind::ScarlettRdna2;
        if (bytecode.size() >= 20 && std::memcmp(bytecode.data() + 4, "FSPX", 4) == 0) {
            const uint32_t entry_count = ReadU32(bytecode.data() + 12);
            if (entry_count > 64u) {
                return Status::Error(StatusCode::ShaderError, "Implausible FSPX entry count");
            }
            for (uint32_t i = 0; i < entry_count; ++i) {
                const size_t at = 20ull + static_cast<size_t>(i) * 16ull;
                if (at + 16ull > bytecode.size()) {
                    return Status::Error(StatusCode::ShaderError, "FSPX entry table truncated");
                }
                const uint32_t kind = ReadU32(bytecode.data() + at);
                const uint32_t off = ReadU32(bytecode.data() + at + 4);
                const uint32_t sz = ReadU32(bytecode.data() + at + 8);
                if (4ull + off + sz > bytecode.size()) {
                    return Status::Error(StatusCode::ShaderError, "FSPX entry out of bounds");
                }
                if (kind == 0u) {
                    out_info.stage = ShaderStage::Compute;
                } else if (kind == 6u) {
                    out_info.native_code_offset = 4u + off;
                    out_info.native_code_size = sz;
                }
            }
        } else if (bytecode.size() > 4) {
            out_info.native_code_offset = 4u;
            out_info.native_code_size = static_cast<uint32_t>(bytecode.size() - 4u);
        }
        return Status::Ok();
    }

    if (bytecode.size() >= 16 && std::memcmp(bytecode.data(), "FSPX", 4) == 0) {
        out_info.kind = ShaderContainerKind::ScarlettRdna2;
        const uint32_t entry_count = ReadU32(bytecode.data() + 8);
        if (entry_count > 64u) {
            return Status::Error(StatusCode::ShaderError, "Implausible FSPX entry count");
        }
        for (uint32_t i = 0; i < entry_count; ++i) {
            const size_t at = 16ull + static_cast<size_t>(i) * 16ull;
            if (at + 16ull > bytecode.size()) {
                return Status::Error(StatusCode::ShaderError, "FSPX entry table truncated");
            }
            const uint32_t kind = ReadU32(bytecode.data() + at);
            const uint32_t off = ReadU32(bytecode.data() + at + 4);
            const uint32_t sz = ReadU32(bytecode.data() + at + 8);
            if (static_cast<uint64_t>(off) + sz > bytecode.size()) {
                return Status::Error(StatusCode::ShaderError, "FSPX entry out of bounds");
            }
            if (kind == 0u) {
                out_info.stage = ShaderStage::Compute;
            } else if (kind == 6u) {
                out_info.native_code_offset = off;
                out_info.native_code_size = sz;
            }
        }
        return Status::Ok();
    }

    if (bytecode.size() < 32) {
        return Status::Error(StatusCode::ShaderError, "Shader container too small (< 32 bytes)");
    }

    if (std::memcmp(bytecode.data(), "DXBC", 4) == 0) {
        const uint32_t chunk_count = ReadU32(bytecode.data() + 28);
        out_info.chunk_count = chunk_count;
        out_info.kind = ShaderContainerKind::Dxbc;

        const size_t offsets_pos = 32;
        if (offsets_pos + static_cast<size_t>(chunk_count) * 4 > bytecode.size()) {
            return Status::Error(StatusCode::ShaderError, "DXBC chunk offset table truncated");
        }

        for (uint32_t i = 0; i < chunk_count; ++i) {
            const uint32_t chunk_off = ReadU32(bytecode.data() + offsets_pos + i * 4);
            if (static_cast<size_t>(chunk_off) + 8 > bytecode.size()) {
                continue;
            }
            std::string fourcc(reinterpret_cast<const char*>(bytecode.data() + chunk_off), 4);
            const uint32_t chunk_size = ReadU32(bytecode.data() + chunk_off + 4);
            const size_t data_off = static_cast<size_t>(chunk_off) + 8;

            if (fourcc == "DXIL" || fourcc == "ILDB") {
                out_info.kind = ShaderContainerKind::Dxil;
                if (data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                    const uint32_t ver_token = ReadU32(bytecode.data() + data_off);
                    const uint16_t prog_type = static_cast<uint16_t>((ver_token >> 16) & 0xFFFFu);
                    out_info.stage = DecodeDxbcProgramType(prog_type);
                    out_info.shader_model_major = (ver_token >> 4) & 0xFu;
                    out_info.shader_model_minor = ver_token & 0xFu;
                }
                // Check for Xbox XDAT table at +0x18 inside the DXIL part.
                if (chunk_size >= 36u && data_off + 36ull <= bytecode.size() &&
                    std::memcmp(bytecode.data() + data_off + 24, "XDAT", 4) == 0) {
                    out_info.has_xdat = true;
                    out_info.has_xbox_private_chunks = true;
                    // The table's program offsets are relative to this part, so
                    // this is the range a lift reads them out of.
                    out_info.xdat_part_offset = static_cast<uint32_t>(data_off);
                    out_info.xdat_part_size = chunk_size;
                    const uint32_t xdat_count = ReadU32(bytecode.data() + data_off + 28);
                    if (xdat_count > 64u) {
                        return Status::Error(StatusCode::ShaderError, "Implausible XDAT entry count");
                    }
                    out_info.xdat_entry_count = xdat_count;
                    for (uint32_t xi = 0; xi < xdat_count; ++xi) {
                        const size_t xat = data_off + 36ull + static_cast<size_t>(xi) * 12ull;
                        if (xat + 12ull > data_off + chunk_size || xat + 12ull > bytecode.size()) {
                            return Status::Error(StatusCode::ShaderError, "XDAT entry table truncated");
                        }
                        const uint32_t xoff = ReadU32(bytecode.data() + xat + 4);
                        const uint32_t xsz = ReadU32(bytecode.data() + xat + 8);
                        if (static_cast<uint64_t>(xoff) + xsz > chunk_size) {
                            return Status::Error(StatusCode::ShaderError, "XDAT entry out of bounds");
                        }
                    }
                }
            } else if ((fourcc == "SHEX" || fourcc == "SHDR") &&
                       data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                const uint32_t ver_token = ReadU32(bytecode.data() + data_off);
                const uint16_t prog_type = static_cast<uint16_t>((ver_token >> 16) & 0xFFFFu);
                out_info.stage = DecodeDxbcProgramType(prog_type);
                out_info.shader_model_major = (ver_token >> 4) & 0xFu;
                out_info.shader_model_minor = ver_token & 0xFu;
            } else if ((fourcc == "ISGN" || fourcc == "ISG1") &&
                       data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                out_info.input_param_count = ReadU32(bytecode.data() + data_off);
            } else if ((fourcc == "OSGN" || fourcc == "OSG1") &&
                       data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                out_info.output_param_count = ReadU32(bytecode.data() + data_off);
            } else if (fourcc == "PSV0") {
                // Issue #565: the runtime info block begins after its own size
                // word, and the declared wave lane range is the two dwords at
                // offsets 16 and 20 of that block. A module with no wave
                // operation leaves them 0 and UINT32_MAX, the unconstrained
                // range the DXIL metadata omits for it.
                if (chunk_size >= 28u && data_off + 28ull <= bytecode.size()) {
                    out_info.wave_lane_count_min =
                        ReadU32(bytecode.data() + data_off + 4u + 16u);
                    out_info.wave_lane_count_max =
                        ReadU32(bytecode.data() + data_off + 4u + 20u);
                }
            } else if (fourcc == "RDAT") {
                out_info.has_raytracing_exports = true;
                if (out_info.stage == ShaderStage::Unknown) {
                    out_info.stage = ShaderStage::Library;
                }
            } else if (fourcc == "RTS0") {
                out_info.has_embedded_root_signature = true;
            }

            if (IsXboxPrivateFourCC(fourcc)) {
                out_info.has_xbox_private_chunks = true;
            }

            out_info.chunk_fourccs.push_back(std::move(fourcc));
        }
        return Status::Ok();
    }

    if (std::memcmp(bytecode.data(), "XS2\0", 4) == 0) {
        out_info.kind = ShaderContainerKind::ScarlettRdna2;
        return Status::Ok();
    }

    // The pipeline cache's stage records carry their programs as bare GFX10
    // instruction streams, no container magic at the front (issue #301). A block
    // that decodes as RDNA2 and exports to a graphics target is one of those:
    // its whole span is the program, and the exports name its stage.
    ShaderStage bare_stage = ShaderStage::Unknown;
    if (bytecode.size() >= 0x40u && DecodeBareRdna2Stage(bytecode.data(), bytecode.size(), bare_stage)) {
        out_info.kind = ShaderContainerKind::RawRdna2Program;
        out_info.stage = bare_stage;
        out_info.native_code_offset = 0u;
        out_info.native_code_size = static_cast<uint32_t>(bytecode.size());
        return Status::Ok();
    }

    return Status::Error(StatusCode::UnsupportedFormat, "Unrecognized shader container magic");
}

std::string ShaderOverrideDirectory() {
    const char* value = std::getenv("BLACKWALL_SHADER_OVERRIDE_DIR");
    if (value == nullptr) return {};
    return std::string(value);
}

Status TryLoadShaderOverride(uint64_t shader_hash, ShaderStage stage,
                             const std::string& directory,
                             std::vector<uint8_t>& out_container, bool& out_found) {
    out_container.clear();
    out_found = false;
    if (directory.empty()) return Status::Ok();
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.dxil",
                  static_cast<unsigned long long>(shader_hash));
    const std::string path = directory + "/" + name;
    std::ifstream file(path, std::ios::binary);
    if (!file.good()) return Status::Ok();  // no override names this hash
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
    if (bytes.empty()) {
        return Status::Error(StatusCode::ShaderError,
                             "shader override " + path + " is empty");
    }
    if (bytes.size() < 32u || std::memcmp(bytes.data(), "DXBC", 4) != 0) {
        return Status::Error(StatusCode::ShaderError,
                             "shader override " + path + " is not a DXBC container");
    }
    // The container's own length word has to name the file's whole size: a
    // torn or appended file is refused here rather than served to a state that
    // would read past its end.
    const uint32_t declared_size = ReadU32(bytes.data() + 24);
    if (declared_size != bytes.size()) {
        return Status::Error(
            StatusCode::ShaderError,
            "shader override " + path + " is torn: the container names " +
                std::to_string(declared_size) + " bytes, the file holds " +
                std::to_string(bytes.size()));
    }
    const uint8_t psv_stage = ReadPsv0StageByte(bytes);
    if (psv_stage == 0xFFu) {
        return Status::Error(StatusCode::ShaderError,
                             "shader override " + path + " names no readable PSV0 stage");
    }
    if (!Psv0StageMatches(psv_stage, stage)) {
        return Status::Error(
            StatusCode::ShaderError,
            "shader override " + path + " is stage " + std::to_string(psv_stage) +
                ", the program it replaces is stage " +
                std::to_string(static_cast<uint32_t>(stage)));
    }
    out_container = std::move(bytes);
    out_found = true;
    return Status::Ok();
}

// The root-layout rows a pipeline-cache record's stage slot carries (issue
// #301).  The grammar is measured on the discrete-host boot's records: a
// tag-2 header row whose w1 is the block's own size minus twelve, then
// 32-byte entries - tag 0x41 binding rows (w1 names the kind, w2 the
// descriptor's dword offset in the record's descriptor table and w3 the
// register it binds) and tag 0x42 kind rows that state the DXIL resource
// kind of the binding whose register they repeat - closing with one
// tag-0x43 code digest entry.  A block that does not match this grammar is
// refused rather than half-read, so the caller keeps the fallback it had.
// The element list a record's input-signature blob carries: a length-prefixed
// name, then a fixed tail whose second word is the blob's format word and
// whose later words state the byte offset the element starts at.  The offsets
// sit at inconsistent tail places across elements (the first element starts at
// zero and states none), so the tail is scanned for the first plausible
// non-zero byte offset word instead of trusting one fixed place.
constexpr uint32_t kInputSignatureHeaderBytes = 80u;
constexpr uint32_t kInputElementTailBytes = 24u;
constexpr uint32_t kInputSignatureCountAt = 0x4Cu;
constexpr uint32_t kInputSignatureEntriesAt = 0x50u;
constexpr uint32_t kInputSignatureCountFromEnd = 76u;

Status DecodePipelineCacheInputSignature(const uint8_t* data, size_t bytes,
                                         std::vector<rdna2::CacheInputElement>& out) {
    out.clear();
    // Issue #622: the structural validator runs where the record enters the
    // translation path, before the decoder reads a field. Under reject a
    // malformed record is refused with the rule id named; under diagnose the
    // decoder continues exactly as it did before.
    const StructuralPolicy structural_policy =
        ResolveStructuralPolicy(std::getenv(kStructuralPolicyEnv));
    const Status structural_st = EnforceStructuralPolicy(
        gpu::ValidatePipelineCacheInputSignatureStructure(data, bytes),
        HashShaderBytes(data, bytes), "cache-input", structural_policy);
    if (!structural_st.ok()) return structural_st;
    if (data == nullptr || bytes < kInputSignatureHeaderBytes) {
        return Status::Error(StatusCode::ShaderError,
                             "an input-signature blob shorter than its header");
    }
    const auto word_at = [&](uint32_t at) -> uint32_t {
        uint32_t w = 0;
        std::memcpy(&w, data + at, sizeof(w));
        return w;
    };
    const uint32_t count_from_end = word_at(0x38u);
    const uint32_t count = word_at(kInputSignatureCountAt);
    // The size word names how far the element walk runs past the count field,
    // not the blob's own size: on the record class the i316 boot carries, the
    // walk ends one byte short of a 152-byte blob whose size word reads 75
    // (75 + 76 = 151). The #301 class ends its walk at the blob's own end, so
    // the old check held there and holds here; a walk that names neither its
    // size word nor its blob is a blob this decode has not measured.
    size_t at = kInputSignatureEntriesAt;
    const auto refuse = [&](const char* what) {
        out.clear();
        return Status::Error(StatusCode::ShaderError, what);
    };
    // The count is the blob's own word, so it is bounded before it is used as
    // a stride multiplier: one element cannot be smaller than its count word,
    // and a count past the byte size would overflow the check below instead
    // of failing it (#301's leftover hardening).
    if (count > bytes) {
        return refuse("an input-signature blob whose element count names more elements "
                      "than the blob has bytes");
    }
    if (kInputSignatureEntriesAt + 8u * count > bytes) {
        return refuse("an input-signature blob whose element list runs past it");
    }
    out.reserve(count);
    for (uint32_t e = 0; e < count; ++e) {
        if (at + 4u > bytes) {
            return refuse("an input-signature element past the blob");
        }
        const uint32_t name_len = word_at(static_cast<uint32_t>(at));
        if (name_len == 0u || name_len > 64u ||
            at + 4u + name_len + kInputElementTailBytes > bytes) {
            return refuse("an input-signature name that does not fit its blob");
        }
        rdna2::CacheInputElement element;
        element.name.assign(reinterpret_cast<const char*>(data + at + 4u), name_len);
        while (!element.name.empty() && element.name.back() == '\0') element.name.pop_back();
        if (element.name.empty()) {
            return refuse("an input-signature element with an empty name");
        }
        const uint8_t* tail = data + at + 4u + name_len;
        const auto tail_word = [&](uint32_t o) -> uint32_t {
            uint32_t w = 0;
            std::memcpy(&w, tail + o, sizeof(w));
            return w;
        };
        element.format = tail_word(4u);
        uint32_t offset = 0;
        for (uint32_t o = 8u; o + 4u <= kInputElementTailBytes; o += 2u) {
            const uint32_t w = tail_word(o);
            // A byte offset word is small and four-aligned by construction;
            // format words and bit fields are not treated as offsets.
            if (w != 0u && w <= 1024u && (w % 4u) == 0u) {
                offset = w;
                break;
            }
        }
        element.offset = offset;
        out.push_back(std::move(element));
        at += 4u + name_len + kInputElementTailBytes;
    }
    if (count_from_end + kInputSignatureCountFromEnd != at) {
        out.clear();
        return Status::Error(
            StatusCode::ShaderError,
            "an input-signature blob whose size word does not match its element list");
    }
    return Status::Ok();
}

Status DecodePipelineCacheStageMetadata(const uint8_t* rows, size_t bytes,
                                        ShaderStageMetadata& out) {
    out = ShaderStageMetadata{};
    // Issue #622: same entry-point check as the input signature. A block that
    // breaks a structural rule is reported with its rule id and digest, and
    // under reject refused with StatusCode::ShaderError before any decode.
    const StructuralPolicy structural_policy =
        ResolveStructuralPolicy(std::getenv(kStructuralPolicyEnv));
    const Status structural_st = EnforceStructuralPolicy(
        gpu::ValidatePipelineCacheStageMetadataStructure(rows, bytes),
        HashShaderBytes(rows, bytes), "cache-meta", structural_policy);
    if (!structural_st.ok()) return structural_st;
    if (rows == nullptr || bytes < 48u || (bytes % 16u) != 0u) {
        return Status::Error(StatusCode::ShaderError,
                             "pipeline-cache stage metadata is not a whole number of rows");
    }
    const uint32_t header_tag = ReadU32(rows);
    const uint32_t header_w1 = ReadU32(rows + 4);
    if (header_tag != 2u || header_w1 != bytes - 12u) {
        return Status::Error(StatusCode::ShaderError,
                             "pipeline-cache stage metadata header does not match its size");
    }
    // The kind each tag-0x41 row states, as the boot's own words: an SRV, a
    // CBV or a sampler.  A kind outside these is not something this decode
    // has measured, so the block is refused rather than guessed at.
    constexpr uint32_t kKindSrv = 0x0300u;
    constexpr uint32_t kKindCbv = 0x0302u;
    constexpr uint32_t kKindSampler = 0x0401u;

    struct DeclaredBinding {
        uint32_t kind = 0u;
        uint32_t table_offset = 0u;
        uint32_t register_base = 0u;
        uint32_t descriptor_dwords = 4u;
        bool kinded = false;  // a tag-0x42 row stated this binding's kind
        uint8_t resource_type = 0u;
        uint8_t register_space = 1u;
    };
    std::vector<DeclaredBinding> declared;
    declared.reserve((bytes - 16u) / 32u);
    bool digest_seen = false;
    for (size_t at = 16u; at < bytes; at += 32u) {
        if (at + 32u > bytes) {
            return Status::Error(StatusCode::ShaderError,
                                 "pipeline-cache stage metadata ends inside an entry");
        }
        const uint32_t tag = ReadU32(rows + at);
        const uint32_t w1 = ReadU32(rows + at + 4);
        const uint32_t w2 = ReadU32(rows + at + 8);
        const uint32_t w3 = ReadU32(rows + at + 12);
        if (digest_seen) {
            return Status::Error(StatusCode::ShaderError,
                                 "pipeline-cache stage metadata carries entries after its digest");
        }
        if (tag == 0x43u) {
            // The code digest closes the block.  What follows it is either
            // padding the console leaves zeroed, or the stage's own root
            // signature: a whole DXBC container the program was compiled
            // against, which the rows' bindings answer to.  A container that
            // starts but does not fit is refused rather than half-read.
            if (at + 32u + 4u <= bytes &&
                std::memcmp(rows + at + 32u, "DXBC", 4) == 0) {
                if (at + 32u + 28u > bytes) {
                    return Status::Error(StatusCode::ShaderError,
                                         "pipeline-cache stage metadata carries a truncated signature");
                }
                uint32_t dxbc_size = 0;
                std::memcpy(&dxbc_size, rows + at + 32u + 24u, sizeof(dxbc_size));
                if (dxbc_size < 32u || at + 32u + dxbc_size > bytes) {
                    return Status::Error(StatusCode::ShaderError,
                                         "pipeline-cache stage metadata carries a signature past its block");
                }
                out.signature.assign(rows + at + 32u, rows + at + 32u + dxbc_size);
                digest_seen = true;
                break;
            }
            for (size_t rest = at + 32u; rest < bytes; ++rest) {
                if (rows[rest] != 0u) {
                    return Status::Error(StatusCode::ShaderError,
                                         "pipeline-cache stage metadata carries bytes after its digest");
                }
            }
            digest_seen = true;
            break;
        }
        if (tag == 0x41u) {
            // 0x0002 rows name the stage's 32-bit root constants: the register
            // the stage's own signature gives them, which the program reads as
            // its scalar inputs rather than through the descriptor table.  The
            // row states no table binding, so the decode carries it no further
            // than noting the kind it saw.
            if (w1 == 0x0002u) {
                continue;
            }
            if (w1 != kKindSrv && w1 != kKindCbv && w1 != kKindSampler) {
                return Status::Error(StatusCode::ShaderError,
                                     "pipeline-cache stage metadata states an unknown binding kind");
            }
            DeclaredBinding binding{};
            binding.kind = w1;
            binding.table_offset = w2;
            binding.register_base = w3;
            // The descriptor's own size rides in the tail row's first byte:
            // four dwords for a buffer, sampler or constant buffer, eight for
            // a texture.  The boot's sampler rows carry the sampler's heap
            // place there instead, so a sampler's size stays the four-dword
            // form samplers have.
            if (w1 != kKindSampler) {
                const uint32_t tail_size = ReadU32(rows + at + 20) & 0xFFu;
                if (tail_size != 4u && tail_size != 8u) {
                    return Status::Error(StatusCode::ShaderError,
                                         "pipeline-cache stage metadata states an unknown descriptor size");
                }
                binding.descriptor_dwords = tail_size;
            }
            for (const DeclaredBinding& seen : declared) {
                // Sampler registers are their own namespace, the way the
                // host's own signature classes are, so a sampler and a buffer
                // may share the number without naming one resource twice.
                if (seen.register_base == binding.register_base &&
                    seen.kind == binding.kind) {
                    return Status::Error(StatusCode::ShaderError,
                                         "pipeline-cache stage metadata binds one register twice");
                }
            }
            declared.push_back(binding);
            continue;
        }
        if (tag == 0x42u) {
            // The kind row of the binding whose register it repeats: the DXIL
            // resource kind in w2's third byte, the register space in the
            // tail row's first dword.
            //
            // i316: the row names its binding by register AND by class - the
            // kind word it carries says which class the register names (a
            // cbuffer kind names the CBV binding, any other kind the buffer or
            // texture binding). The shadow-filter class' records give a
            // sampler and a CBV the same register number, and a kind row that
            // means the CBV must not be read as naming the sampler just
            // because the sampler was declared first; the first decode refused
            // exactly those rows and took the record's stages down with it.
            // A sampler is never what a kind row names: its kind rides the
            // binding row's own kind word.
            const uint8_t kind_type = static_cast<uint8_t>((w2 >> 16) & 0xFFu);
            const bool names_cbv = kind_type == static_cast<uint8_t>(rdna2::ResourceKind::kCbuffer);
            DeclaredBinding* match = nullptr;
            for (DeclaredBinding& seen : declared) {
                if (seen.register_base != w3 || seen.kind == kKindSampler) continue;
                if (names_cbv != (seen.kind == kKindCbv)) continue;
                match = &seen;
                break;
            }
            if (match == nullptr) {
                // i316: a kind row naming a sampler the block's own rows do
                // not declare - the shadow-filter class' records state the
                // sampler's kind in a row whose binding row sits in the
                // record's signature, not in this block. The sampler's shape
                // rides its binding row's kind word anyway, so the row is
                // skipped and counted rather than taking the whole table
                // down. Every other unmatched kind row stays a refusal.
                if (kind_type == static_cast<uint8_t>(rdna2::ResourceKind::kSampler)) {
                    static std::atomic<uint32_t> s_sampler_rows_skipped{0};
                    if (s_sampler_rows_skipped.fetch_add(1, std::memory_order_relaxed) < 8u) {
                        std::fprintf(stderr,
                                     "[Blackwall][shader_ir] stage metadata kind row names a "
                                     "sampler no binding row declares; row skipped\n");
                        std::fflush(stderr);
                    }
                    continue;
                }
                return Status::Error(StatusCode::ShaderError,
                                     "pipeline-cache stage metadata kind row names no declared binding");
            }
            match->kinded = true;
            match->resource_type = kind_type;
            const uint32_t space = ReadU32(rows + at + 16);
            match->register_space = static_cast<uint8_t>(space != 0u ? space : 1u);
            continue;
        }
        return Status::Error(StatusCode::ShaderError,
                             "pipeline-cache stage metadata states an unknown row tag");
    }
    if (!digest_seen) {
        return Status::Error(StatusCode::ShaderError,
                             "pipeline-cache stage metadata carries no code digest");
    }
    // The descriptor table the record's bindings live in.  The console hands
    // the stage one table pointer in its user data and the entries name their
    // places in it, so one descriptor-table root covering the user data is
    // what the entries' offsets resolve against.
    rdna2::RootLayoutEntry table{};
    table.root_type = static_cast<uint32_t>(rdna2::RootKind::kDescriptorTable);
    table.root_slot = 0u;
    table.base_register = 0u;
    table.user_sgprs = 64u;
    table.register_space = 1u;
    out.layout.push_back(table);
    for (const DeclaredBinding& binding : declared) {
        rdna2::UsedResourceEntry used{};
        used.table_offset = binding.table_offset;
        used.lower_bound = binding.register_base;
        used.descriptor_dwords = static_cast<uint8_t>(binding.descriptor_dwords);
        used.register_space = binding.register_space;
        if (binding.kind == kKindSampler) {
            used.resource_type = static_cast<uint8_t>(rdna2::ResourceKind::kSampler);
            used.root_type = 0u;
        } else {
            used.root_type = static_cast<uint32_t>(binding.kind == kKindCbv
                                                       ? rdna2::RootKind::kCbv
                                                       : rdna2::RootKind::kSrv);
            if (binding.kind == kKindCbv) {
                used.resource_type = static_cast<uint8_t>(rdna2::ResourceKind::kCbuffer);
            } else if (binding.kinded) {
                used.resource_type = binding.resource_type;
            }
        }
        out.used.push_back(used);
    }
    return Status::Ok();
}

// Issue #831: decodes the pipeline-cache fixed-function block into the host's
// own numeric enum values.  The grammar is this tree's reading of the record's
// lead structure block and lives in docs/D3D12X_TRANSLATION.md; the shape
// validator and the offset constants live in structural_validators.h.  Every
// field word is checked against the host's enum table: a zero word is not
// stated and keeps the caller's default, a valid word is applied and counted,
// and a refused word keeps the default and is counted.  A stated enable whose
// dependent factor or function is unstated or refused receives the documented
// host-valid fallback so the state the caller builds is one the host accepts.
Status DecodePipelineCacheFixedFunction(const uint8_t* data, size_t bytes,
                                        CacheFixedFunctionState& out) {
    out = CacheFixedFunctionState{};
    const StructuralPolicy structural_policy =
        ResolveStructuralPolicy(std::getenv(kStructuralPolicyEnv));
    const Status structural_st = EnforceStructuralPolicy(
        gpu::ValidatePipelineCacheFixedFunctionStructure(data, bytes),
        HashShaderBytes(data, bytes), "cache-fx", structural_policy);
    if (!structural_st.ok()) return structural_st;
    if (data == nullptr || bytes < gpu::kCacheFixedFunctionHeaderBytes ||
        bytes > gpu::kCacheFixedFunctionMaxBytes || (bytes % 4u) != 0u) {
        return Status::Error(StatusCode::ShaderError,
                             "a fixed-function block that is not a whole number of words "
                             "between its header size and the block ceiling");
    }
    if (ReadU32(data) != gpu::kCacheFixedFunctionTag) {
        return Status::Error(StatusCode::ShaderError,
                             "a fixed-function block whose header tag is not the block tag");
    }
    if (ReadU32(data + 4u) != bytes) {
        return Status::Error(
            StatusCode::ShaderError,
            "a fixed-function block whose header size word does not name its bytes");
    }
    if (ReadU32(data + 8u) != gpu::kCacheFixedFunctionVersion) {
        return Status::Error(StatusCode::ShaderError,
                             "a fixed-function block whose header version is not 1");
    }
    const uint32_t group_mask = ReadU32(data + 12u);
    if ((group_mask & ~gpu::kCacheFixedFunctionGroupMask) != 0u) {
        return Status::Error(StatusCode::ShaderError,
                             "a fixed-function block whose group mask sets a reserved bit");
    }
    struct GroupBound {
        uint32_t bit;
        const char* name;
        size_t end;
    };
    const GroupBound bounds[] = {
        {gpu::kCacheFixedFunctionGroupRasterizer, "rasterizer",
         gpu::kCacheFixedFunctionDepthStencilOffset},
        {gpu::kCacheFixedFunctionGroupDepthStencil, "depth-stencil",
         gpu::kCacheFixedFunctionBlendOffset},
        {gpu::kCacheFixedFunctionGroupBlend, "blend",
         gpu::kCacheFixedFunctionRenderTargetsOffset},
        {gpu::kCacheFixedFunctionGroupRenderTargets, "render-targets",
         gpu::kCacheFixedFunctionSampleOffset},
        {gpu::kCacheFixedFunctionGroupSample, "sample",
         gpu::kCacheFixedFunctionTopologyOffset},
        {gpu::kCacheFixedFunctionGroupTopology, "topology", gpu::kCacheFixedFunctionBytes},
    };
    for (const GroupBound& group : bounds) {
        if ((group_mask & group.bit) != 0u && bytes < group.end) {
            return Status::Error(StatusCode::ShaderError,
                                 std::string("a fixed-function block whose ") + group.name +
                                     " group extends past the block");
        }
    }

    constexpr uint32_t kBlendOne = 2u;          // D3D12_BLEND_ONE
    constexpr uint32_t kBlendOpAdd = 1u;        // D3D12_BLEND_OP_ADD
    constexpr uint32_t kComparisonAlways = 8u;  // D3D12_COMPARISON_FUNC_ALWAYS
    constexpr uint32_t kStencilKeep = 1u;       // D3D12_STENCIL_OP_KEEP
    const auto valid_bool = [](uint32_t v) { return v == 1u || v == 2u; };
    const auto valid_fill = [](uint32_t v) { return v == 2u || v == 3u; };
    const auto valid_cull = [](uint32_t v) { return v >= 1u && v <= 3u; };
    const auto valid_forced_samples = [](uint32_t v) {
        return v == 1u || v == 2u || v == 4u || v == 8u || v == 16u;
    };
    const auto valid_depth_write = [](uint32_t v) { return v == 1u; };
    const auto valid_compare = [](uint32_t v) { return v >= 1u && v <= 8u; };
    const auto valid_stencil_op = [](uint32_t v) { return v >= 1u && v <= 8u; };
    const auto valid_mask8 = [](uint32_t v) { return v >= 1u && v <= 255u; };
    const auto valid_blend = [](uint32_t v) {
        return (v >= 1u && v <= 11u) || (v >= 14u && v <= 19u);
    };
    const auto valid_blend_op = [](uint32_t v) { return v >= 1u && v <= 5u; };
    const auto valid_write_mask = [](uint32_t v) { return v >= 1u && v <= 15u; };
    const auto valid_rt_count = [](uint32_t v) { return v >= 1u && v <= 8u; };
    const auto valid_rt_format = [](uint32_t v) { return v >= 1u && v <= 190u; };
    const auto valid_dsv_format = [](uint32_t v) {
        return v == 20u || v == 40u || v == 45u || v == 55u;
    };
    const auto valid_sample_count = [](uint32_t v) {
        return v == 1u || v == 2u || v == 4u || v == 8u || v == 16u || v == 32u;
    };
    const auto valid_never = [](uint32_t) { return false; };
    const auto valid_topology = [](uint32_t v) { return v >= 1u && v <= 4u; };

    // A word of zero is not stated; a stated valid word is applied and counted;
    // a refused word keeps the default (or the host-valid fallback when a
    // stated enable needs one) and is counted.
    const auto take = [&](size_t at, auto valid, uint32_t* dst, uint32_t fill_when_absent) {
        const uint32_t word = ReadU32(data + at);
        if (word == 0u) {
            if (fill_when_absent != 0u) {
                *dst = fill_when_absent;
                ++out.defaulted_fields;
            } else {
                *dst = 0u;
            }
            return;
        }
        if (valid(word)) {
            *dst = word;
            ++out.decoded_fields;
            return;
        }
        *dst = fill_when_absent;
        ++out.defaulted_fields;
    };

    if ((group_mask & gpu::kCacheFixedFunctionGroupRasterizer) != 0u) {
        const size_t base = gpu::kCacheFixedFunctionRasterizerOffset;
        take(base + 0x00u, valid_fill, &out.fill_mode, 0u);
        take(base + 0x04u, valid_cull, &out.cull_mode, 0u);
        take(base + 0x08u, valid_bool, &out.front_counter_clockwise, 0u);
        take(base + 0x0Cu, valid_bool, &out.depth_clip_enable, 0u);
        take(base + 0x10u, valid_bool, &out.multisample_enable, 0u);
        take(base + 0x14u, valid_bool, &out.antialiased_line_enable, 0u);
        take(base + 0x18u, valid_forced_samples, &out.forced_sample_count, 0u);
        take(base + 0x1Cu, valid_bool, &out.conservative_raster, 0u);
    }
    if ((group_mask & gpu::kCacheFixedFunctionGroupDepthStencil) != 0u) {
        const size_t base = gpu::kCacheFixedFunctionDepthStencilOffset;
        take(base + 0x00u, valid_bool, &out.depth_enable, 0u);
        take(base + 0x04u, valid_depth_write, &out.depth_write_mask, 0u);
        take(base + 0x08u, valid_compare, &out.depth_func,
             out.depth_enable == 1u ? kComparisonAlways : 0u);
        take(base + 0x0Cu, valid_bool, &out.stencil_enable, 0u);
        take(base + 0x10u, valid_mask8, &out.stencil_read_mask, 0u);
        take(base + 0x14u, valid_mask8, &out.stencil_write_mask, 0u);
        const uint32_t face_fill = out.stencil_enable == 1u ? kStencilKeep : 0u;
        const uint32_t func_fill = out.stencil_enable == 1u ? kComparisonAlways : 0u;
        take(base + 0x18u, valid_stencil_op, &out.front_stencil_fail_op, face_fill);
        take(base + 0x1Cu, valid_stencil_op, &out.front_stencil_depth_fail_op, face_fill);
        take(base + 0x20u, valid_stencil_op, &out.front_stencil_pass_op, face_fill);
        take(base + 0x24u, valid_compare, &out.front_stencil_func, func_fill);
        take(base + 0x28u, valid_stencil_op, &out.back_stencil_fail_op, face_fill);
        take(base + 0x2Cu, valid_stencil_op, &out.back_stencil_depth_fail_op, face_fill);
        take(base + 0x30u, valid_stencil_op, &out.back_stencil_pass_op, face_fill);
        take(base + 0x34u, valid_compare, &out.back_stencil_func, func_fill);
    }
    if ((group_mask & gpu::kCacheFixedFunctionGroupBlend) != 0u) {
        const size_t base = gpu::kCacheFixedFunctionBlendOffset;
        take(base + 0x00u, valid_bool, &out.independent_blend_enable, 0u);
        for (uint32_t i = 0; i < gpu::kCacheFixedFunctionRenderTargetCount; ++i) {
            const size_t entry = base + 0x04u + static_cast<size_t>(i) * 0x20u;
            CacheFixedFunctionBlendTarget& target = out.blend_targets[i];
            take(entry + 0x00u, valid_bool, &target.blend_enable, 0u);
            const uint32_t factor_fill = target.blend_enable == 1u ? kBlendOne : 0u;
            const uint32_t op_fill = target.blend_enable == 1u ? kBlendOpAdd : 0u;
            take(entry + 0x04u, valid_blend, &target.src_blend, factor_fill);
            take(entry + 0x08u, valid_blend, &target.dest_blend, factor_fill);
            take(entry + 0x0Cu, valid_blend_op, &target.blend_op, op_fill);
            take(entry + 0x10u, valid_blend, &target.src_blend_alpha, factor_fill);
            take(entry + 0x14u, valid_blend, &target.dest_blend_alpha, factor_fill);
            take(entry + 0x18u, valid_blend_op, &target.blend_op_alpha, op_fill);
            take(entry + 0x1Cu, valid_write_mask, &target.write_mask, 0u);
        }
    }
    if ((group_mask & gpu::kCacheFixedFunctionGroupRenderTargets) != 0u) {
        const size_t base = gpu::kCacheFixedFunctionRenderTargetsOffset;
        take(base + 0x00u, valid_rt_count, &out.num_render_targets, 0u);
        for (uint32_t i = 0; i < gpu::kCacheFixedFunctionRenderTargetCount; ++i) {
            take(base + 0x04u + static_cast<size_t>(i) * 4u, valid_rt_format,
                 &out.rtv_formats[i], 0u);
        }
        take(base + 0x24u, valid_dsv_format, &out.dsv_format, 0u);
        // A stated count above one needs every one of its render-target formats
        // to be host-valid; a format the record leaves unstated keeps the
        // current default form (R8G8B8A8_UNORM, 28) and is counted.
        if (out.num_render_targets > 1u) {
            for (uint32_t i = 0; i < out.num_render_targets &&
                                 i < gpu::kCacheFixedFunctionRenderTargetCount;
                 ++i) {
                if (out.rtv_formats[i] == 0u) {
                    out.rtv_formats[i] = 28u;
                    ++out.defaulted_fields;
                }
            }
        }
    }
    if ((group_mask & gpu::kCacheFixedFunctionGroupSample) != 0u) {
        const size_t base = gpu::kCacheFixedFunctionSampleOffset;
        take(base + 0x00u, valid_sample_count, &out.sample_count, 0u);
        // A stated quality word is refused unless it is the standard zero the
        // absent word keeps; the host requires quality 0 for the standard
        // sample counts, so any stated word is counted as defaulted.
        take(base + 0x04u, valid_never, &out.sample_quality, 0u);
    }
    if ((group_mask & gpu::kCacheFixedFunctionGroupTopology) != 0u) {
        take(gpu::kCacheFixedFunctionTopologyOffset, valid_topology,
             &out.primitive_topology_type, 0u);
    }
    return Status::Ok();
}

Status TranslateXboxShaderToPc(
    const std::vector<uint8_t>& xbox_bytecode,
    ShaderTranslationResult& out_result,
    rdna2::LiftCache* lift_cache,
    uint64_t contract_digest,
    const gpu::LearnedShaderFallback* learned_fallback,
    const ShaderStageMetadata* stage_metadata,
    const std::vector<rdna2::ExtraOutputRow>* extra_outputs) {
    out_result = ShaderTranslationResult{};
    // Issue #531: the host view-heap limit is probed before the first pipeline
    // is translated, because a lifted module carries the clamp it was built
    // with. The probe resolves once per process and logs one line naming the
    // effective limit; every later translation reads the recorded answer.
    (void)gpu::ProbedDescriptorViewHeapLimit();
    Status st = InspectShaderContainer(xbox_bytecode, out_result.source_info);
    if (!st.ok()) {
        return st;
    }
    // Issue #1078: the pass-through identity is the source container's content
    // hash; a lifted program replaces it with its own IR digest below.
    out_result.shader_ir_digest = out_result.source_info.content_hash;

    // Issue #622: the structural validators run where the bytes enter the
    // translation path, once per state and never on a draw. A console DXBC
    // container is checked here (an XDAT container is skipped because its DXIL
    // part carries the console's native table rather than a PC module), and
    // every translated module is checked again before it is returned to the
    // caller that hands it to the driver.
    const StructuralPolicy structural_policy =
        ResolveStructuralPolicy(std::getenv(kStructuralPolicyEnv));
    if ((out_result.source_info.kind == ShaderContainerKind::Dxbc ||
         out_result.source_info.kind == ShaderContainerKind::Dxil) &&
        !out_result.source_info.has_xdat) {
        const Status input_st = EnforceStructuralPolicy(
            gpu::ValidateDxbcContainerStructure(xbox_bytecode),
            HashShaderBytes(xbox_bytecode.data(), xbox_bytecode.size()), "dxbc-input",
            structural_policy);
        if (!input_st.ok()) return input_st;
    }
    const auto validate_translated_module = [&]() -> Status {
        const Status module_st = EnforceStructuralPolicy(
            ValidateTranslatedModuleStructure(out_result.pc_bytecode),
            HashShaderBytes(out_result.pc_bytecode.data(), out_result.pc_bytecode.size()),
            "dxbc-module", structural_policy);
        if (!module_st.ok()) {
            out_result.pc_bytecode.clear();
            out_result.translated_hash = 0;
        }
        return module_st;
    };

    // F46, issue #176: the opt-in per-hash override.  When the environment
    // names a directory and a file in it names this container's own hash, that
    // file is the module the translation answers, lifted or not - it is what
    // the caller put there on purpose.  A file that exists and fails a check
    // fails the translation, so a broken override is never silently skipped;
    // a hash with no file translates exactly as before.
    const std::string override_dir = ShaderOverrideDirectory();
    if (!override_dir.empty()) {
        std::vector<uint8_t> overridden;
        bool override_found = false;
        const Status override_st =
            TryLoadShaderOverride(out_result.source_info.content_hash,
                                  out_result.source_info.stage, override_dir,
                                  overridden, override_found);
        if (!override_st.ok()) return override_st;
        if (override_found) {
            out_result.pc_bytecode = std::move(overridden);
            out_result.translated_hash = HashShaderBytes(
                out_result.pc_bytecode.data(), out_result.pc_bytecode.size());
            return validate_translated_module();
        }
    }

    // A container that names native RDNA2 programs - an XS2/FSPX scarlett blob, or
    // a DXBC container whose DXIL part carries an XDAT table - is translated by
    // lifting the program its table holds for the container's own stage. The DXIL
    // beside an XDAT table is the console's build of the module, not a PC one, so
    // passing it through would hand the host a container it refuses.
    if (out_result.source_info.kind == ShaderContainerKind::ScarlettRdna2 ||
        out_result.source_info.kind == ShaderContainerKind::RawRdna2Program ||
        out_result.source_info.has_xdat) {
        std::vector<rdna2::NativeProgram> progs;
        if (out_result.source_info.kind == ShaderContainerKind::ScarlettRdna2) {
            if (xbox_bytecode.size() >= 16 && std::memcmp(xbox_bytecode.data(), "FSPX", 4) == 0) {
                st = rdna2::ExtractNativePrograms(xbox_bytecode.data(), xbox_bytecode.size(), progs);
                if (!st.ok()) return st;
            } else if (xbox_bytecode.size() >= 20 && std::memcmp(xbox_bytecode.data() + 4, "FSPX", 4) == 0) {
                st = rdna2::ExtractNativePrograms(xbox_bytecode.data() + 4, xbox_bytecode.size() - 4, progs);
                if (!st.ok()) return st;
            }
        }
        if (progs.empty() && out_result.source_info.has_xdat) {
            const ShaderModuleInfo& info = out_result.source_info;
            if (static_cast<size_t>(info.xdat_part_offset) + info.xdat_part_size >
                xbox_bytecode.size()) {
                return Status::Error(StatusCode::ShaderError, "XDAT part out of bounds");
            }
            st = rdna2::ExtractNativePrograms(xbox_bytecode.data() + info.xdat_part_offset,
                                              info.xdat_part_size, progs);
            if (!st.ok()) return st;
        }
        const size_t bare_code_end =
            static_cast<size_t>(out_result.source_info.native_code_offset) +
            out_result.source_info.native_code_size;
        if (progs.empty() && out_result.source_info.native_code_size > 0 &&
            bare_code_end <= xbox_bytecode.size()) {
            rdna2::NativeProgram prog{};
            if (out_result.source_info.kind == ShaderContainerKind::RawRdna2Program) {
                // A bare cache-record program: the inspection already named its
                // stage from the program's own exports, so the block is the
                // program as it stands.  The record's stage slot also carries
                // the root-layout rows the console compiled the program
                // against (issue #301); decoded, they are what the lift's
                // binding resolution reads instead of the fallback guesses.
                prog.stage = HwStageOfBareProgram(out_result.source_info.stage);
                if (stage_metadata != nullptr) {
                    prog.layout = stage_metadata->layout;
                    prog.used = stage_metadata->used;
                    prog.inputs = stage_metadata->inputs;
                    prog.layout_declared = true;
                }
            } else {
                // Infer stage from code content: exp with MRT targets (0-7) implies
                // pixel shader; exp with position targets (12-15) implies vertex
                // shader; otherwise default to compute.
                prog.stage = rdna2::HwStage::Cs;
                const uint8_t* code_start =
                    xbox_bytecode.data() + out_result.source_info.native_code_offset;
                const size_t code_len = out_result.source_info.native_code_size;
                for (size_t i = 0; i + 3 < code_len; i += 4) {
                    const uint32_t word = static_cast<uint32_t>(code_start[i]) |
                                          (static_cast<uint32_t>(code_start[i + 1]) << 8) |
                                          (static_cast<uint32_t>(code_start[i + 2]) << 16) |
                                          (static_cast<uint32_t>(code_start[i + 3]) << 24);
                    if ((word >> 26) == 0x3Eu) {  // exp instruction
                        const uint32_t target = word & 0x3Fu;
                        if (target < 8u) {
                            prog.stage = rdna2::HwStage::Ps;
                            break;
                        } else if (target >= 12u && target <= 15u) {
                            prog.stage = rdna2::HwStage::Vs;
                            break;
                        }
                    }
                }
            }
            prog.wave64 = true;
            prog.vgprs = 64;
            prog.sgprs = 64;
            prog.code.assign(xbox_bytecode.begin() + out_result.source_info.native_code_offset,
                             xbox_bytecode.begin() + bare_code_end);
            progs.push_back(std::move(prog));
        }
        if (progs.empty()) {
            return Status::Error(
                StatusCode::ShaderError,
                out_result.source_info.has_xdat
                    ? "The container's XDAT table names no native RDNA2 program"
                    : "No RDNA2 program found in Scarlett container");
        }
        // The stage the container declares is the program to lift. A table that
        // holds one program is that program whatever its record says, which is how
        // a container whose stage this build cannot decode is still translated.
        const rdna2::NativeProgram* chosen = nullptr;
        for (const auto& prog : progs) {
            if (HwStageMatches(prog.stage, out_result.source_info.stage)) {
                chosen = &prog;
                break;
            }
        }
        if (chosen == nullptr && progs.size() == 1) chosen = &progs[0];
        if (chosen == nullptr) {
            return Status::Error(StatusCode::ShaderError,
                                 "The container's native table holds no program for its stage");
        }
        // Console vertex shaders built for an external fetch shader open with
        // NOP padding, `s_swappc_b64 s[4:5], s[4:5]`, and an `s_branch` jumping
        // over the inline descriptor fetch directly into `s_waitcnt`.  When the
        // container carries an ISG1/ISGN input signature, neutralize those two
        // control transfers so the inline descriptor fetch runs and pass the
        // signature elements to the lifter to seed v4+ via `dx.op.loadInput`.
        rdna2::NativeProgram fetch_patched_prog;
        if (chosen->stage == rdna2::HwStage::Vs && chosen->code.size() >= 0x30u &&
            xbox_bytecode.size() >= 32u &&
            std::memcmp(xbox_bytecode.data(), "DXBC", 4) == 0) {
            const uint8_t* code = chosen->code.data();
            const size_t code_sz = chosen->code.size();
            size_t at = 0;
            size_t stub_off = SIZE_MAX;
            size_t stub_words = 0;
            while (at + 8u <= code_sz && at <= 0x40u) {
                const uint32_t w0 = ReadU32(code + at);
                if (w0 == 0x00000000u || (w0 & 0xFFFF0000u) == 0xbf800000u) {
                    at += 4u;
                } else if ((w0 & 0xFFFF0000u) == 0xd5800000u && at + 12u <= code_sz &&
                           ((ReadU32(code + at + 4u) >> 18) & 0x1FFu) == 0xFFu) {
                    at += 12u;
                } else if (w0 == 0xbe842104u) {
                    // The fetch-shader stub itself: `s_swappc_b64 s[4:5], s[4:5]`.
                    // It is followed either by `s_inst_prefetch` (the call has
                    // no inline fetch to skip) or by an `s_branch` jumping over
                    // the inline descriptor fetch to an `s_waitcnt`.  Either
                    // way the call and a skip branch cannot be honoured without
                    // the console fetch shader beside the program.
                    const uint32_t w1 = ReadU32(code + at + 4u);
                    if ((w1 & 0xFFFF0000u) == 0xbfa00000u) {
                        stub_off = at;
                        stub_words = 1u;
                    } else if ((w1 & 0xFFFF0000u) == 0xbf820000u) {
                        const int32_t rel = static_cast<int16_t>(w1 & 0xFFFFu);
                        const int64_t target =
                            static_cast<int64_t>(at) + 8 + static_cast<int64_t>(rel) * 4;
                        if (target > static_cast<int64_t>(at + 8u) &&
                            target + 4 <= static_cast<int64_t>(code_sz) &&
                            (ReadU32(code + static_cast<size_t>(target)) & 0xFFFF0000u) ==
                                0xbf8c0000u) {
                            stub_off = at;
                            stub_words = 2u;
                        }
                    }
                    break;
                } else {
                    break;
                }
            }
            if (stub_off != SIZE_MAX) {
                std::vector<rdna2::VsFetchInput> fetch_inputs;
                const uint32_t part_count = ReadU32(xbox_bytecode.data() + 28u);
                if (part_count <= 64u &&
                    32ull + static_cast<uint64_t>(part_count) * 4ull <= xbox_bytecode.size()) {
                    for (uint32_t pi = 0; pi < part_count; ++pi) {
                        const uint32_t poff = ReadU32(xbox_bytecode.data() + 32u + pi * 4u);
                        if (static_cast<uint64_t>(poff) + 8ull > xbox_bytecode.size()) continue;
                        const bool is_isg1 =
                            std::memcmp(xbox_bytecode.data() + poff, "ISG1", 4) == 0;
                        const bool is_isgn =
                            std::memcmp(xbox_bytecode.data() + poff, "ISGN", 4) == 0;
                        if (!is_isg1 && !is_isgn) continue;
                        const uint32_t psz = ReadU32(xbox_bytecode.data() + poff + 4u);
                        if (static_cast<uint64_t>(poff) + 8ull + psz > xbox_bytecode.size() ||
                            psz < 8u) {
                            break;
                        }
                        const uint8_t* body = xbox_bytecode.data() + poff + 8u;
                        const uint32_t cnt = ReadU32(body);
                        const uint32_t tbl = ReadU32(body + 4u);
                        const uint32_t stride = is_isg1 ? 32u : 24u;
                        if (cnt > 64u ||
                            static_cast<uint64_t>(tbl) + static_cast<uint64_t>(cnt) * stride >
                                psz) {
                            break;
                        }
                        struct RawSig {
                            uint32_t reg = 0;
                            rdna2::VsFetchInput input{};
                        };
                        std::vector<RawSig> raw;
                        raw.reserve(cnt);
                        bool valid = true;
                        for (uint32_t ei = 0; ei < cnt; ++ei) {
                            const uint8_t* e = body + tbl + ei * stride + (is_isg1 ? 4u : 0u);
                            const uint32_t name_off = ReadU32(e + 0u);
                            if (name_off >= psz) {
                                valid = false;
                                break;
                            }
                            size_t nend = name_off;
                            while (nend < psz && body[nend] != 0) ++nend;
                            if (nend == psz) {
                                valid = false;
                                break;
                            }
                            RawSig rs{};
                            rs.input.name.assign(
                                reinterpret_cast<const char*>(body + name_off), nend - name_off);
                            rs.input.index = ReadU32(e + 4u);
                            rs.input.sys_value = static_cast<uint8_t>(ReadU32(e + 8u) & 0xFFu);
                            const uint32_t ct = ReadU32(e + 12u);
                            rs.input.component_type =
                                ct == 3u ? 9u : (ct == 2u ? 4u : (ct == 1u ? 5u : 9u));
                            rs.reg = ReadU32(e + 16u);
                            rs.input.mask = static_cast<uint8_t>(e[20] & 0xFu);
                            raw.push_back(std::move(rs));
                        }
                        if (valid && !raw.empty()) {
                            std::sort(raw.begin(), raw.end(),
                                      [](const RawSig& a, const RawSig& b) {
                                          return a.reg < b.reg;
                                      });
                            uint32_t vgpr = 4u;
                            for (auto& rs : raw) {
                                rs.input.vgpr_base = static_cast<uint8_t>(vgpr);
                                uint32_t comps = 0u;
                                for (uint32_t c = 0; c < 4u; ++c) {
                                    if ((rs.input.mask & (1u << c)) != 0u) ++comps;
                                }
                                vgpr += comps;
                                fetch_inputs.push_back(std::move(rs.input));
                            }
                        }
                        break;
                    }
                }
                if (!fetch_inputs.empty()) {
                    fetch_patched_prog = *chosen;
                    const uint32_t s_nop = 0xbf800000u;
                    std::memcpy(fetch_patched_prog.code.data() + stub_off, &s_nop, 4u);
                    if (stub_words >= 2u) {
                        std::memcpy(fetch_patched_prog.code.data() + stub_off + 4u, &s_nop, 4u);
                    }
                    fetch_patched_prog.vs_fetch_inputs = std::move(fetch_inputs);
                    chosen = &fetch_patched_prog;
                }
            }
        }
        // A console vertex shader with no external fetch shader receives its
        // inputs directly in VGPRs: each ISG1/ISGN row names a semantic, its
        // DXBC system value and the register column, the VGPR the value arrives
        // in (`SV_VertexID` at register 0 is a full-screen triangle's vertex
        // index).  Decode the rows for the lifter so it declares them on the
        // host input signature and seeds the VGPRs through `dx.op.loadInput`,
        // instead of leaving every input VGPR a constant 0.
        rdna2::NativeProgram direct_patched_prog;
        if (chosen->stage == rdna2::HwStage::Vs && chosen->vs_fetch_inputs.empty() &&
            xbox_bytecode.size() >= 32u &&
            std::memcmp(xbox_bytecode.data(), "DXBC", 4) == 0) {
            std::vector<rdna2::VsDirectInput> direct_inputs;
            const uint32_t part_count = ReadU32(xbox_bytecode.data() + 28u);
            if (part_count <= 64u &&
                32ull + static_cast<uint64_t>(part_count) * 4ull <= xbox_bytecode.size()) {
                for (uint32_t pi = 0; pi < part_count; ++pi) {
                    const uint32_t poff = ReadU32(xbox_bytecode.data() + 32u + pi * 4u);
                    if (static_cast<uint64_t>(poff) + 8ull > xbox_bytecode.size()) continue;
                    const bool is_isg1 =
                        std::memcmp(xbox_bytecode.data() + poff, "ISG1", 4) == 0;
                    const bool is_isgn =
                        std::memcmp(xbox_bytecode.data() + poff, "ISGN", 4) == 0;
                    if (!is_isg1 && !is_isgn) continue;
                    const uint32_t psz = ReadU32(xbox_bytecode.data() + poff + 4u);
                    if (static_cast<uint64_t>(poff) + 8ull + psz > xbox_bytecode.size() ||
                        psz < 8u) {
                        break;
                    }
                    const uint8_t* body = xbox_bytecode.data() + poff + 8u;
                    const uint32_t cnt = ReadU32(body);
                    const uint32_t tbl = ReadU32(body + 4u);
                    const uint32_t stride = is_isg1 ? 32u : 24u;
                    if (cnt == 0u || cnt > 64u ||
                        static_cast<uint64_t>(tbl) + static_cast<uint64_t>(cnt) * stride >
                            psz) {
                        break;
                    }
                    bool valid = true;
                    std::vector<rdna2::VsDirectInput> rows;
                    for (uint32_t ei = 0; ei < cnt; ++ei) {
                        const uint8_t* e = body + tbl + ei * stride + (is_isg1 ? 4u : 0u);
                        const uint32_t name_off = ReadU32(e + 0u);
                        if (name_off >= psz) {
                            valid = false;
                            break;
                        }
                        size_t nend = name_off;
                        while (nend < psz && body[nend] != 0) ++nend;
                        if (nend == psz) {
                            valid = false;
                            break;
                        }
                        rdna2::VsDirectInput row{};
                        row.name.assign(reinterpret_cast<const char*>(body + name_off),
                                        nend - name_off);
                        row.index = ReadU32(e + 4u);
                        row.sys_value = ReadU32(e + 8u);
                        row.component_type = ReadU32(e + 12u);
                        row.vgpr_base = static_cast<uint8_t>(
                            std::min<uint32_t>(ReadU32(e + 16u), 255u));
                        row.mask = static_cast<uint8_t>(e[20] & 0xFu);
                        if (row.mask == 0u) continue;
                        rows.push_back(std::move(row));
                    }
                    if (valid) direct_inputs = std::move(rows);
                    break;
                }
            }
            if (!direct_inputs.empty()) {
                direct_patched_prog = *chosen;
                direct_patched_prog.vs_direct_inputs = std::move(direct_inputs);
                chosen = &direct_patched_prog;
            }
        }
        rdna2::LiftReport report{};
        // Stage F49: a pixel shader this machine has already seen stop a device is
        // lifted with the quad-helper fallback the learned table asks for. The hash
        // is the console container's own, so an entry that named this shader names
        // it again on the next boot.
        rdna2::LiftOptions options{};
        // Issue #564: the unsupported-opcode policy switch, read fresh on every
        // translation. Under `diagnose` (unset, empty, `diagnose` or any other
        // value) the lift keeps the conservative zero fallback and reports the
        // forms; under `reject` the lifter refuses the program with the forms in
        // the error, so a frame is never drawn from a partial module. The policy
        // is folded into the lift key through the option, so a cached module
        // lifted under one policy is never answered for the other.
        const UnsupportedOpcodePolicy opcode_policy =
            ResolveUnsupportedOpcodePolicy(std::getenv(kUnsupportedOpcodePolicyEnv));
        options.unsupported_opcode = opcode_policy == UnsupportedOpcodePolicy::kReject
                                         ? rdna2::LiftOptions::UnsupportedOpcode::kReject
                                         : rdna2::LiftOptions::UnsupportedOpcode::kDiagnose;
        // Issue #530: the translator defaults the host's device class gates,
        // from the facts resolved once at device creation. Before a device
        // exists (or on an unprobed host) they derive the choices the tree had
        // before this stage: the program's own wave, the first-lane pixel form
        // and class tag 0. All three are option fields the lift key folds, so
        // a module lifted under one device class is never served for another.
        static_assert(static_cast<uint8_t>(gpu::PixelLaneForm::kFirstLane) ==
                          static_cast<uint8_t>(rdna2::LiftOptions::PixelHeapIndex::kFirstLane),
                      "the pixel lane forms share their numbering with the lift options");
        static_assert(static_cast<uint8_t>(gpu::PixelLaneForm::kPerLane) ==
                          static_cast<uint8_t>(rdna2::LiftOptions::PixelHeapIndex::kPerLane),
                      "the pixel lane forms share their numbering with the lift options");
        {
            const gpu::HostLiftDefaults host_defaults =
                gpu::DeriveHostLiftDefaults(gpu::ActiveHostDeviceFacts());
            options.host_wave_size = host_defaults.host_wave_size;
            options.pixel_heap_index =
                static_cast<rdna2::LiftOptions::PixelHeapIndex>(host_defaults.pixel_lane);
            options.host_device_class_tag = host_defaults.device_class_tag;
        }
        // Issue #644: the RDNA 2 driver hazard gates, read fresh on every
        // translation. Each gate is off by default until a run measures it, and
        // the mask is folded into the lift key, so a cached module lifted under
        // one gate set is never answered for another.
        options.hazard_gates = ActiveHazardGates();
        // Stage F65: an Intel Xe-HPG or Xe2 driver reads a group-shared store
        // another wave wrote only after the module orders the group-shared
        // memory itself, so the lifted modules of a run on an Arc board fence
        // after their plain stores. `BLACKWALL_LDS_WAVE_FENCES` overrides the
        // probe: `1` fences on every host, `0` fences nowhere, and an unset
        // variable follows the adapter. The options are part of the lift
        // cache's contract digest, so a module cached before the probe named
        // an Arc board is never answered for one that needs the fence.
        {
            const char* override_value = std::getenv("BLACKWALL_LDS_WAVE_FENCES");
            const bool forced_on = override_value != nullptr && override_value[0] == '1';
            const bool forced_off = override_value != nullptr && override_value[0] == '0';
            if (forced_on) {
                options.lds_wave_fences = true;
            } else if (!forced_off) {
                options.lds_wave_fences =
                    HasProbedD3D12Capabilities() &&
                    D3D12NeedsLdsWaveFences(LastProbedD3D12Capabilities());
            }
        }
        // i322: the extra output rows a pairing's consumer asks the lift to
        // declare. Only a vertex program of a graphics state takes them; a
        // container the lift does not produce (a pass-through module) never
        // sees them, so a caller that asks for them on one keeps its own
        // bytes and its linkage decision stands.
        if (extra_outputs != nullptr && chosen->stage == rdna2::HwStage::Vs) {
            options.extra_outputs = *extra_outputs;
        }
        const uint64_t container_hash = HashShaderBytes(xbox_bytecode.data(), xbox_bytecode.size());
        const rdna2::LiftOptions learned_options =
            gpu::ApplyLearnedQuadFallback(learned_fallback, container_hash, chosen->stage, options);
        out_result.learned_quad_fallback =
            learned_options.quad_helper_lanes != options.quad_helper_lanes;
        options = learned_options;
        // Issue #1078: the translation certificate this lift is produced under.
        out_result.lift_options_digest =
            rdna2::LiftOptionsDigest(*chosen, options, rdna2::kLiftPassAbiVersion);
        out_result.shader_ir_digest = ProgramCodeDigest(*chosen);
        bool hit = false;
        if (lift_cache != nullptr) {
            // A cache hit answers the module an earlier lift emitted, so a title
            // that asks for the same state twice does not pay for the lift twice.
            // The cache walks the wave cascade itself when the options ask for
            // 32-lane host waves.  A hit reports the stored summary instead of
            // re-running the translator, so the diagnose line and the counters
            // move only on the cold lift that named them.
            st = lift_cache->Lift(*chosen, options, out_result.pc_bytecode, contract_digest,
                                   &report, &hit);
        } else if (options.host_wave_size == 32u) {
            // Issue #530: a 32-lane host default walks the wave cascade, so a
            // program the emulation cannot place keeps its own wave instead of
            // turning the host's default into a new refusal.
            st = rdna2::LiftRdna2ToDxilWithWaveFallback(*chosen, out_result.pc_bytecode, options,
                                                        &report);
        } else {
            st = rdna2::LiftRdna2ToDxil(*chosen, out_result.pc_bytecode, options, &report);
        }
        if (!hit && !out_result.unsupported_opcodes.empty()) {
            g_unsupported_diagnosed.fetch_add(1, std::memory_order_relaxed);
            LogUnsupportedOpcodeProgram(ProgramCodeDigest(*chosen), out_result.source_info.stage,
                                        out_result.unsupported_opcodes, opcode_policy);
        }
        if (!st.ok()) {
            // A reject refusal names the forms it refused, so the caller's result
            // still carries them and the refusal is logged and counted like a
            // diagnosed program instead of disappearing into a bare error code.
            if (opcode_policy == UnsupportedOpcodePolicy::kReject &&
                st.code == StatusCode::UnsupportedFormat) {
                std::vector<std::string> forms = FormsFromRefusalMessage(st.message);
                if (!forms.empty()) {
                    out_result.unsupported_opcodes = forms;
                    g_unsupported_refused.fetch_add(1, std::memory_order_relaxed);
                    LogUnsupportedOpcodeProgram(ProgramCodeDigest(*chosen),
                                                out_result.source_info.stage, forms,
                                                opcode_policy);
                }
            }
            return st;
        }
        out_result.unsupported_opcodes = report.unsupported_opcodes;
        NormaliseUnsupportedForms(out_result.unsupported_opcodes);
        if (!out_result.unsupported_opcodes.empty()) {
            g_unsupported_diagnosed.fetch_add(1, std::memory_order_relaxed);
            LogUnsupportedOpcodeProgram(ProgramCodeDigest(*chosen), out_result.source_info.stage,
                                        out_result.unsupported_opcodes, opcode_policy);
        }
        out_result.uses_spill_arena = report.uses_spill_arena;
        // Issue #644: what the RDNA 2 driver hazard gates did to this module,
        // counted once per cold translation beside the other shader counters.
        // The compare-list gate counts at the shim's execute call site instead.
        AddHazardGateCount(HazardGate::kDiscardExitBlock, report.pixel_discard_exits);
        AddHazardGateCount(HazardGate::kCountTestFold, report.count_test_edges_folded);
        AddHazardGateCount(HazardGate::kWaveReadMask, report.wave_lane_reads_masked);
        out_result.translated_hash =
            HashShaderBytes(out_result.pc_bytecode.data(), out_result.pc_bytecode.size());
        return validate_translated_module();
    }

    if (!out_result.source_info.has_xbox_private_chunks) {
        out_result.pc_bytecode = xbox_bytecode;
        out_result.translated_hash = out_result.source_info.content_hash;
        out_result.stripped_xbox_chunks = 0;
        return validate_translated_module();
    }

    // Rebuild DXBC container without Xbox-private chunks while preserving all standard chunks.
    const uint32_t orig_count = ReadU32(xbox_bytecode.data() + 28);
    struct ChunkSlice {
        const uint8_t* ptr;
        size_t total_len;
    };
    std::vector<ChunkSlice> kept;
    kept.reserve(orig_count);

    for (uint32_t i = 0; i < orig_count; ++i) {
        const uint32_t off = ReadU32(xbox_bytecode.data() + 32 + i * 4);
        if (static_cast<size_t>(off) + 8 > xbox_bytecode.size()) {
            continue;
        }
        std::string fourcc(reinterpret_cast<const char*>(xbox_bytecode.data() + off), 4);
        const uint32_t sz = ReadU32(xbox_bytecode.data() + off + 4);
        const size_t total_len = 8ull + static_cast<size_t>(sz);
        if (static_cast<size_t>(off) + total_len > xbox_bytecode.size()) {
            return Status::Error(StatusCode::ShaderError, "DXBC chunk extends past end of buffer");
        }
        if (IsXboxPrivateFourCC(fourcc)) {
            ++out_result.stripped_xbox_chunks;
            continue;
        }
        kept.push_back({xbox_bytecode.data() + off, total_len});
    }

    const size_t header_and_table = 32ull + kept.size() * 4ull;
    size_t total_size = header_and_table;
    for (const auto& c : kept) {
        total_size += c.total_len;
    }

    out_result.pc_bytecode.resize(total_size, 0);
    // Copy DXBC magic + version fields (bytes 0..23), then write updated size + chunk count.
    std::memcpy(out_result.pc_bytecode.data(), xbox_bytecode.data(), 24);
    WriteU32(out_result.pc_bytecode.data() + 24, static_cast<uint32_t>(total_size));
    WriteU32(out_result.pc_bytecode.data() + 28, static_cast<uint32_t>(kept.size()));

    size_t cursor = header_and_table;
    for (size_t i = 0; i < kept.size(); ++i) {
        WriteU32(out_result.pc_bytecode.data() + 32 + i * 4, static_cast<uint32_t>(cursor));
        std::memcpy(out_result.pc_bytecode.data() + cursor, kept[i].ptr, kept[i].total_len);
        cursor += kept[i].total_len;
    }

    out_result.translated_hash =
        HashShaderBytes(out_result.pc_bytecode.data(), out_result.pc_bytecode.size());
    return validate_translated_module();
}

Status CompileHlslToDxbc(
    const std::string& hlsl_source,
    const std::string& entry_point,
    const std::string& target,
    std::vector<uint8_t>& out_bytecode) {
    out_bytecode.clear();
#if defined(_WIN32)
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(
        hlsl_source.data(),
        hlsl_source.size(),
        "blackwall_inline.hlsl",
        nullptr,
        nullptr,
        entry_point.c_str(),
        target.c_str(),
        D3DCOMPILE_OPTIMIZATION_LEVEL1,
        0,
        &code,
        &errors);
    if (FAILED(hr) || !code) {
        std::string msg = "D3DCompile failed";
        if (errors && errors->GetBufferPointer() && errors->GetBufferSize() > 0) {
            msg += ": ";
            msg.append(
                static_cast<const char*>(errors->GetBufferPointer()),
                errors->GetBufferSize());
        }
        if (errors) errors->Release();
        if (code) code->Release();
        return Status::Error(StatusCode::ShaderError, msg);
    }
    const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
    out_bytecode.assign(bytes, bytes + code->GetBufferSize());
    code->Release();
    if (errors) errors->Release();
    return Status::Ok();
#else
    (void)hlsl_source;
    (void)entry_point;
    (void)target;
    return Status::Error(StatusCode::NotImplemented, "D3DCompile requires Windows");
#endif
}

bool ShaderCache::Lookup(uint64_t key, std::vector<uint8_t>& out_blob) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        ++misses_;
        return false;
    }
    ++hits_;
    out_blob = it->second;
    return true;
}

void ShaderCache::Store(uint64_t key, std::vector<uint8_t> blob) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[key] = std::move(blob);
}

void ShaderCache::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    hits_ = 0;
    misses_ = 0;
}

uint64_t ShaderCache::hits() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hits_;
}

uint64_t ShaderCache::misses() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return misses_;
}

size_t ShaderCache::entry_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

}  // namespace blackwall
