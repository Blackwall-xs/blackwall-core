// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_lifter.h"

#include "blackwall/core/atomic_write.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "blackwall/gpu/descriptor_mirror.h"
#include "blackwall/gpu/device_class.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_lifted_dump.h"
#include "blackwall/gpu/rdna2_dxil_opt.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/rdna2_bdd.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_wave.h"
#include "blackwall/gpu/rdna2_waterfall.h"
#include "blackwall/gpu/shader_ir.h"

namespace blackwall::rdna2 {

namespace {

uint16_t DxbcProgramTypeForStage(HwStage stage) {
    switch (stage) {
        case HwStage::Ps: return 0;
        case HwStage::Vs: return 1;
        case HwStage::Gs: return 2;
        case HwStage::Hs: return 3;
        case HwStage::Es: return 4;  // the export shader of a tessellated draw is the domain shader
        case HwStage::Cs: return 5;
        case HwStage::Ms: return 13;
        case HwStage::As: return 14;
        case HwStage::Ls: return 1;
        // Stage F26: a DXR shader library is container program type 6, which is
        // `lib_6_6` when the module's `dx.shaderModel` says so as well.
        case HwStage::Library: return 6;
    }
    return 5;
}

const char* ShaderModelTag(HwStage stage) {
    switch (stage) {
        case HwStage::Ps: return "ps";
        case HwStage::Vs: return "vs";
        case HwStage::Gs: return "gs";
        case HwStage::Hs: return "hs";
        case HwStage::Es: return "ds";
        case HwStage::Cs: return "cs";
        case HwStage::Ms: return "ms";
        case HwStage::As: return "as";
        case HwStage::Ls: return "vs";
        // Stage F26: `dx.shaderModel`'s tag for a DXR shader library.
        case HwStage::Library: return "lib";
    }
    return "cs";
}

// The stages this lowering emits at shader model 6.6 (Tier 3, issue #96): a 6.6
// module names every handle with `dx.op.createHandleFromBinding` and states what
// the handle is with `dx.op.annotateHandle`, because the legacy
// `dx.op.createHandle` is refused there.  Compute has always been 6.6; the
// tessellation and geometry stages are new here, so they join it rather than
// pinning a second, lower model for the same handle path.
bool IsSm66Stage(HwStage stage) {
    switch (stage) {
        case HwStage::Hs:
        case HwStage::Es:
        case HwStage::Gs:
        case HwStage::Cs:
        // A DXR library is `lib_6_6` (stage F26): its exports name their
        // handles the 6.6 way, and the module states `lib` rather than a stage.
        case HwStage::Library: return true;
        default: return false;
    }
}

constexpr float kTwoPi = 6.283185307179586476925286766559f;

uint32_t F32BitsOf(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// The f16 bits of the inline float constants 240..248 (0.5, -0.5, 1.0, -1.0,
// 2.0, -2.0, 4.0, -4.0 and 1 / (2 pi)): a 16-bit operation reads its inline
// constant from the low half of the operand.
uint32_t InlineF16Bits(uint8_t code) {
    static constexpr std::array<uint32_t, 9> kHalf = {
        0x3800u, 0xB800u, 0x3C00u, 0xBC00u, 0x4000u, 0xC000u, 0x4400u, 0xC400u, 0x3118u,
    };
    if (code >= 240u && code <= 248u) return kHalf[code - 240u];
    return 0u;
}

uint32_t InlineConstBits(uint8_t code) {
    if (code >= 128u && code <= 192u) {
        return static_cast<uint32_t>(code - 128u);
    }
    if (code >= 193u && code <= 208u) {
        return static_cast<uint32_t>(-static_cast<int32_t>(code - 192u));
    }
    switch (code) {
        case 240u: return 0x3F000000u;  // 0.5f
        case 241u: return 0xBF000000u;  // -0.5f
        case 242u: return 0x3F800000u;  // 1.0f
        case 243u: return 0xBF800000u;  // -1.0f
        case 244u: return 0x40000000u;  // 2.0f
        case 245u: return 0xC0000000u;  // -2.0f
        case 246u: return 0x40800000u;  // 4.0f
        case 247u: return 0xC0800000u;  // -4.0f
        case 248u: return 0x3E22F983u;  // 1 / (2*pi)
        default: return 0u;
    }
}

uint8_t PsvStageForHwStage(HwStage stage) {
    switch (stage) {
        case HwStage::Ps: return 0;
        case HwStage::Vs:
        case HwStage::Ls: return 1;
        case HwStage::Gs: return 2;
        case HwStage::Hs: return 3;
        case HwStage::Es: return 4;
        case HwStage::Cs: return 5;
        case HwStage::Ms: return 13;
        case HwStage::As: return 14;
        // A library's runtime info describes its one export, so the kind the
        // export states is the stage number it carries (stage F26).
        case HwStage::Library: return 6;
    }
    return 5;
}

// Stage F26: the `PSVShaderKind` number of a DXR export.  The kinds are the
// same `ShaderKind` values DXIL's entry properties carry, so a library's
// runtime info states the export's own kind rather than a pipeline stage's.
uint8_t PsvStageForDxrExport(DxrExportKind kind) {
    return static_cast<uint8_t>(kind);
}

// The container's name for a tessellation factor, which the stage's
// tessellator domain decides: the module's metadata only says `TessFactor`
// (kind 25) while the signature part names the domain's own value
// (`D3D_NAME_FINAL_TRI_EDGE_TESSFACTOR` and friends).
uint32_t TessFactorSysValue(uint32_t domain, bool inside) {
    switch (domain) {
        case 1u: return inside ? 16u : 15u;  // isoline: density (inside), detail (edge)
        case 3u: return inside ? 12u : 11u;  // quad
        default: return inside ? 14u : 13u;  // triangle
    }
}

// ---------------------------------------------------------------------------
// GFX10 buffer formats (Batch 1E)
//
// A GFX10 buffer format (the unified format of typed buffer loads): the
// channel widths from the lowest bits up, and how the channels convert.
// Formats are numbered in families (`8`, `16`, `8_8`, ...: AMD names list
// channels from the highest bits), each with its numeric formats in the order
// unorm, snorm, uscaled, sscaled, uint, sint, float — the order the RDNA 2
// ISA reference lists them in.
// ---------------------------------------------------------------------------

enum class FormatNumeric : uint8_t {
    kUnorm = 0,
    kSnorm = 1,
    kUscaled = 2,
    kSscaled = 3,
    kUint = 4,
    kSint = 5,
    kFloat = 6,
};

struct BufferFormatInfo {
    std::array<uint32_t, 4> bits{};
    uint32_t channels = 0;
    FormatNumeric numeric = FormatNumeric::kUint;
};

struct FormatFamily {
    std::array<uint32_t, 4> bits{};
    uint32_t numeric_count = 0;
    FormatNumeric first = FormatNumeric::kUnorm;
    bool has_float = false;
};

// The fourteen families, in LLVM's `UfmtGFX10` order.  The numbers and the
// order are from `SIDefines.h`; the channel order is from Mesa's
// `ac_formats.c`: R11G11B10_FLOAT is 10_11_11, and 10_10_10_2 has its
// 2-bit channel in the lowest bits.
constexpr std::array<FormatFamily, 14> kFormatFamilies = {{
    {{8, 0, 0, 0}, 6, FormatNumeric::kUnorm, false},        // 8
    {{16, 0, 0, 0}, 7, FormatNumeric::kUnorm, true},        // 16
    {{8, 8, 0, 0}, 6, FormatNumeric::kUnorm, false},        // 8_8
    {{32, 0, 0, 0}, 3, FormatNumeric::kUint, true},          // 32
    {{16, 16, 0, 0}, 7, FormatNumeric::kUnorm, true},        // 16_16
    {{11, 11, 10, 0}, 7, FormatNumeric::kUnorm, true},      // 10_11_11
    {{10, 11, 11, 0}, 7, FormatNumeric::kUnorm, true},      // 11_11_10
    {{2, 10, 10, 10}, 6, FormatNumeric::kUnorm, false},    // 10_10_10_2
    {{10, 10, 10, 2}, 6, FormatNumeric::kUnorm, false},    // 2_10_10_10
    {{8, 8, 8, 8}, 6, FormatNumeric::kUnorm, false},        // 8_8_8_8
    {{32, 32, 0, 0}, 3, FormatNumeric::kUint, true},        // 32_32
    {{16, 16, 16, 16}, 7, FormatNumeric::kUnorm, true},    // 16_16_16_16
    {{32, 32, 32, 0}, 3, FormatNumeric::kUint, true},      // 32_32_32
    {{32, 32, 32, 32}, 3, FormatNumeric::kUint, true},     // 32_32_32_32
}};

// The format `format` names, or nothing when it names none (the GFX10
// buffer formats are numbered from 1).
std::optional<BufferFormatInfo> LookupBufferFormat(uint8_t format) {
    if (format == 0) return std::nullopt;
    uint32_t n = static_cast<uint32_t>(format) - 1u;
    for (const FormatFamily& family : kFormatFamilies) {
        if (n < family.numeric_count) {
            BufferFormatInfo info{};
            info.bits = family.bits;
            info.numeric = static_cast<FormatNumeric>(static_cast<uint32_t>(family.first) + n);
            uint32_t channels = 0;
            for (uint32_t i = 0; i < 4u; ++i) {
                if (family.bits[i] != 0u) ++channels;
            }
            info.channels = channels;
            return info;
        }
        n -= family.numeric_count;
    }
    return std::nullopt;
}

// How far a float channel of `width` bits (16, or the unsigned 11- and
// 10-bit floats of the packed formats) shifts up to be a half: the small
// floats are a half's exponent (5 bits, biased 15) and the top of its
// mantissa, without the sign, so `legacyF16ToF32` widens them exactly,
// denormals, infinities and NaNs included.
uint32_t HalfShift(uint32_t width) {
    if (width == 16u) return 0u;
    return 15u - width;
}

// The DXIL atomic operation codes of `dx.op.atomicBinOp.i32`: add 0, and 1,
// or 2, xor 3, signed minimum 4 and maximum 5, unsigned 6 and 7, exchange 8.
bool AtomicBinOpCode(std::string_view name, uint32_t& out_code) {
    if (name == "add" || name == "sub" || name == "csub" || name == "inc" || name == "dec") {
        out_code = 0u;
        return true;
    }
    if (name == "and") { out_code = 1u; return true; }
    if (name == "or") { out_code = 2u; return true; }
    if (name == "xor") { out_code = 3u; return true; }
    if (name == "smin") { out_code = 4u; return true; }
    if (name == "smax") { out_code = 5u; return true; }
    if (name == "umin") { out_code = 6u; return true; }
    if (name == "umax") { out_code = 7u; return true; }
    if (name == "swap") { out_code = 8u; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// FSSM root layout and resource-binding resolution (stage F23)
// ---------------------------------------------------------------------------
//
// The resolver behind `LiftResourceBindings`: it follows a descriptor operand
// back to the root parameter it came from, through the SSA copies, phis and
// spill reloads the program put between the two, and through the
// `s_load_dwordx4`/`x8` that fetched it out of a descriptor table.  A program
// whose FSSM record declares neither a layout nor a used table resolves to
// nothing, and the lifter keeps the register-quadratic lowering it had.

// The value a caller passes when it states no register of its own, so a use
// takes the binding's lower bound.
constexpr uint32_t kNoRegister = 0xFFFFFFFFu;

// Whether the scalar operand `op` names a real register rather than one of the
// ISA's sentinels.
bool NamesScalarRegister(const Operand& op) {
    return op.kind == Operand::Kind::Scalar && op.code != kOperandNull && op.code != 0x7Fu;
}

ResourceClass ClassOfUsedEntry(const UsedResourceEntry& ur) {
    switch (static_cast<RootKind>(ur.root_type)) {
        case RootKind::kCbv: return ResourceClass::kCbv;
        case RootKind::kSrv: return ResourceClass::kSrv;
        case RootKind::kUav: return ResourceClass::kUav;
        default: break;
    }
    switch (static_cast<ResourceKind>(ur.resource_type)) {
        case ResourceKind::kCbuffer: return ResourceClass::kCbv;
        case ResourceKind::kSampler: return ResourceClass::kSampler;
        default: break;
    }
    return ResourceClass::kSrv;
}

// The stride a metadata-driven structured view accesses its elements with, or
// 0 for a raw view, whose byte address is its own coordinate.
uint32_t StructuredStride(const ResourceBinding* meta) {
    if (meta == nullptr) return 0u;
    if (meta->dxil_kind != static_cast<uint32_t>(ResourceKind::kStructuredBuffer)) return 0u;
    return meta->stride;
}

// The dwords one descriptor of a range occupies: what the used-resource table
// states, or the four dwords of a buffer descriptor when it states none.
uint32_t DescriptorDwordsOf(const UsedResourceEntry& ur) {
    if (ur.descriptor_dwords == 4u || ur.descriptor_dwords == 8u) {
        return ur.descriptor_dwords;
    }
    return 4u;
}

// What a value the resolver follows ultimately came from.
struct TracedSource {
    enum class Kind : uint8_t {
        kUnknown = 0,
        kUserData,  // a dword of the program's user data
        kFetch,     // a descriptor fetched out of a descriptor table
    } kind = Kind::kUnknown;
    // kUserData: the user-data dword the value holds.
    uint32_t dword = 0;
    // kFetch: the SGPR the fetching instruction's first destination dword is.
    uint32_t fetch_register = 0;
    // The value was reloaded from the per-thread spilled user-SGPR table.
    bool spilled = false;
};

// Where one SSA value was defined.
struct ValueDef {
    enum class Kind : uint8_t { kNone = 0, kInput, kInst, kPhi } kind = Kind::kNone;
    uint32_t input_register = 0;
    uint32_t block = 0;
    uint32_t inst = 0;
    const Phi* phi = nullptr;
};

class BindingResolver {
public:
    BindingResolver(const NativeProgram& program, const IrProgram& ir)
        : program_(program), ir_(ir) {}

    ResourceBindings Run() {
        ResourceBindings out;
        out.metadata_driven =
            program_.layout_declared || !program_.layout.empty() || !program_.used.empty();
        IndexValues();
        CollectBindings(out);
        FollowProgram(out);
        return out;
    }

private:
    // The value each register read names, as the instruction itself recorded it.
    static std::optional<Value> ReadOf(const IrInst& inst, uint8_t reg) {
        for (const auto& [r, v] : inst.reads) {
            if (r.kind == Reg::Kind::S && r.index == reg) return v;
        }
        return std::nullopt;
    }

    // Every SSA value's definition site and every phi, so a trace can walk back
    // from a value to the register or instruction it came from.
    void IndexValues() {
        for (const auto& [reg, value] : ir_.inputs) {
            // A descriptor operand is a scalar register pair; a vector or SCC
            // input names no user-data dword and stays unresolved.
            if (reg.kind != Reg::Kind::S) continue;
            ValueDef def{};
            def.kind = ValueDef::Kind::kInput;
            def.input_register = reg.index;
            defs_.emplace(value, def);
        }
        for (uint32_t b = 0; b < ir_.blocks.size(); ++b) {
            const IrBlock& block = ir_.blocks[b];
            for (uint32_t p = 0; p < block.phis.size(); ++p) {
                ValueDef def{};
                def.kind = ValueDef::Kind::kPhi;
                def.block = b;
                def.inst = p;
                def.phi = &block.phis[p];
                defs_[block.phis[p].value] = def;
            }
            for (uint32_t i = 0; i < block.insts.size(); ++i) {
                for (const auto& [reg, value] : block.insts[i].writes) {
                    ValueDef def{};
                    def.kind = ValueDef::Kind::kInst;
                    def.block = b;
                    def.inst = i;
                    defs_[value] = def;
                }
            }
        }
    }

    // The root parameter whose user-data dwords cover `dword`.
    const RootLayoutEntry* RootCovering(uint32_t dword) const {
        for (const RootLayoutEntry& e : program_.layout) {
            const uint32_t base = e.base_register != 0u ? e.base_register : e.first_user_data_dword;
            const uint32_t count = std::max<uint32_t>(1u, e.user_sgprs);
            if (dword >= base && dword < base + count) return &e;
        }
        return nullptr;
    }

    // The byte address of the scratch (spill) table an access names, or nothing
    // when the access has a run-time address (which this resolver does not
    // follow) or no spill base of its own.
    static std::optional<uint64_t> ScratchKey(const IrInst& inst) {
        const auto* smem = std::get_if<SmemFields>(&inst.fields);
        if (smem == nullptr) return std::nullopt;
        if (smem->soffset.kind == Operand::Kind::Scalar &&
            smem->soffset.code != kOperandNull && smem->soffset.code != 0x7Fu) {
            return std::nullopt;
        }
        const uint32_t base = NamesScalarRegister(smem->base) ? smem->base.code : 0u;
        const uint32_t offset = static_cast<uint32_t>(smem->offset);
        return (static_cast<uint64_t>(base) << 32) | offset;
    }

    // What the value `value` holds, following copies, phis, table fetches and
    // reloads of the spilled user-SGPR table.
    TracedSource Trace(Value value, int depth = 0) {
        if (depth > 12) return {};
        if (const auto memo = traced_.find(value); memo != traced_.end()) return memo->second;
        TracedSource result{};
        const auto def = defs_.find(value);
        if (def == defs_.end()) return traced_[value] = result;
        switch (def->second.kind) {
            case ValueDef::Kind::kInput:
                result.kind = TracedSource::Kind::kUserData;
                result.dword = def->second.input_register;
                break;
            case ValueDef::Kind::kPhi: {
                // A phi holds whatever its predecessors handed it; it names a
                // user-data dword only when every one of them does.
                const Phi& phi = *def->second.phi;
                bool first = true;
                for (const Value arg : phi.args) {
                    const TracedSource arg_source = Trace(arg, depth + 1);
                    if (arg_source.kind == TracedSource::Kind::kUnknown) {
                        result = {};
                        first = false;
                        break;
                    }
                    if (first) {
                        result = arg_source;
                        first = false;
                    } else if (result.kind != arg_source.kind ||
                               result.dword != arg_source.dword ||
                               result.fetch_register != arg_source.fetch_register) {
                        result = {};
                        break;
                    }
                }
                break;
            }
            case ValueDef::Kind::kInst: {
                const IrBlock& block = ir_.blocks[def->second.block];
                const IrInst& inst = block.insts[def->second.inst];
                const std::string_view name =
                    inst.machine.name != nullptr ? std::string_view(inst.machine.name)
                                                : std::string_view{};
                if (name == "s_mov_b32" || name == "s_mov_b64") {
                    if (!inst.reads.empty()) result = Trace(inst.reads[0].second, depth + 1);
                } else if (name.rfind("s_scratch_load_", 0) == 0) {
                    if (const auto key = ScratchKey(inst); key.has_value()) {
                        if (const auto stored = spill_shadow_.find(*key);
                            stored != spill_shadow_.end()) {
                            result = stored->second;
                            result.spilled = true;
                        }
                    }
                } else if (name.rfind("s_load_", 0) == 0 ||
                           name.rfind("s_buffer_load_", 0) == 0) {
                    // A descriptor the program fetched out of a descriptor
                    // table: the fetch's own destination register names it.
                    for (const auto& entry : inst.writes) {
                        if (entry.first.kind == Reg::Kind::S) {
                            result.kind = TracedSource::Kind::kFetch;
                            result.fetch_register = entry.first.index;
                            break;
                        }
                    }
                }
                break;
            }
            case ValueDef::Kind::kNone:
                break;
        }
        traced_[value] = result;
        return result;
    }

    // The binding a used entry belongs to, grouping the entries of one root
    // parameter and class into one range.  A range starts where its first
    // entry's register does and covers as many descriptors as the program's
    // own entries span.
    void CollectBindings(ResourceBindings& out) {
        for (const UsedResourceEntry& ur : program_.used) {
            const ResourceClass cls = ClassOfUsedEntry(ur);
            const uint32_t root_slot = ur.root_slot;
            size_t index = 0u;
            bool found = false;
            for (size_t i = 0; i < out.bindings.size(); ++i) {
                if (out.bindings[i].root_slot == static_cast<int32_t>(root_slot) &&
                    out.bindings[i].cls == cls &&
                    out.bindings[i].dxil_kind == static_cast<uint32_t>(ur.resource_type) &&
                    out.bindings[i].space == static_cast<uint32_t>(ur.register_space) &&
                    out.bindings[i].stride == ur.stride) {
                    index = i;
                    found = true;
                    break;
                }
            }
            if (!found) {
                ResourceBinding binding{};
                binding.cls = cls;
                binding.dxil_kind = ur.resource_type;
                binding.space = ur.register_space;
                binding.lower_bound = ur.lower_bound;
                binding.range = 1u;
                binding.root_slot = static_cast<int32_t>(root_slot);
                binding.stride = ur.stride;
                binding.element_type = ur.value_type;
                binding.components = ur.components;
                if (cls == ResourceClass::kCbv) binding.cbv_size = ur.stride;
                out.bindings.push_back(binding);
                index = out.bindings.size() - 1u;
            } else {
                ResourceBinding& binding = out.bindings[index];
                // Merge only into a contiguous span: a gap between entries
                // means the table's regions belong to different bindings, so
                // the root signature never claims a range it does not bind.
                const uint32_t next = binding.lower_bound + binding.range;
                if (ur.lower_bound == next) {
                    binding.range += 1u;
                } else if (ur.lower_bound < next) {
                    const uint32_t low = std::min(binding.lower_bound, ur.lower_bound);
                    const uint32_t high = std::max(binding.lower_bound + binding.range - 1u,
                                                   ur.lower_bound);
                    binding.lower_bound = low;
                    binding.range = high - low + 1u;
                } else {
                    ResourceBinding nbinding{};
                    nbinding.cls = cls;
                    nbinding.dxil_kind = ur.resource_type;
                    nbinding.space = ur.register_space;
                    nbinding.lower_bound = ur.lower_bound;
                    nbinding.range = 1u;
                    nbinding.root_slot = static_cast<int32_t>(root_slot);
                    nbinding.stride = ur.stride;
                    nbinding.element_type = ur.value_type;
                    nbinding.components = ur.components;
                    if (cls == ResourceClass::kCbv) nbinding.cbv_size = ur.stride;
                    out.bindings.push_back(nbinding);
                    continue;
                }
                if (binding.dxil_kind == 0u) binding.dxil_kind = ur.resource_type;
                if (binding.stride == 0u) binding.stride = ur.stride;
                if (binding.element_type == 0u) binding.element_type = ur.value_type;
                if (binding.components == 0u) binding.components = ur.components;
                if (binding.space == 0u) binding.space = ur.register_space;
                if (cls == ResourceClass::kCbv && binding.cbv_size == 0u) {
                    binding.cbv_size = std::max(binding.cbv_size, ur.stride);
                }
            }
        }
    }

    void PushUse(ResourceBindings& out, ResourceClass cls, uint32_t descriptor_register,
                 uint32_t binding, uint32_t constant_index, bool dynamic_index,
                 bool spilled, bool sampled = false, bool image = false,
                 bool buffered = false, uint32_t register_index = kNoRegister) {
        for (DescriptorUse& existing : out.uses) {
            if (existing.cls == cls && existing.descriptor_register == descriptor_register) {
                // i355: a register two op families name keeps both facts, which
                // is what the declaration path reads to decide the kind.
                if (sampled) existing.sampled = true;
                if (image) existing.image = true;
                if (buffered) existing.buffered = true;
                return;
            }
        }
        DescriptorUse use{};
        use.cls = cls;
        use.descriptor_register = descriptor_register;
        use.binding = binding;
        use.constant_index = constant_index;
        use.dynamic_index = dynamic_index;
        use.spilled = spilled;
        use.sampled = sampled;
        use.image = image;
        use.buffered = buffered;
        use.register_index = register_index != kNoRegister
                                 ? register_index
                                 : out.bindings[binding].lower_bound;
        out.uses.push_back(use);
    }

    // The binding index of a root parameter's range in `cls`, or nothing.
    std::optional<uint32_t> RootRangeIndex(const ResourceBindings& out, uint32_t root_slot,
                                          ResourceClass cls) const {
        for (size_t i = 0; i < out.bindings.size(); ++i) {
            if (out.bindings[i].root_slot == static_cast<int32_t>(root_slot) &&
                out.bindings[i].cls == cls) {
                return static_cast<uint32_t>(i);
            }
        }
        return std::nullopt;
    }

    // The `s_load_dword*` that fetched the descriptor `register` names: what
    // the program's root layout says about its base and its used table about
    // the range it belongs to.
    bool ResolveFetch(const IrInst& fetch, ResourceBindings& out) {
        const auto* smem = std::get_if<SmemFields>(&fetch.fields);
        if (smem == nullptr) return false;
        const std::optional<Value> base_value = ReadOf(fetch, smem->base.code);
        if (!base_value.has_value()) return false;
        const TracedSource base = Trace(*base_value);
        if (base.kind != TracedSource::Kind::kUserData) return false;
        const RootLayoutEntry* root = RootCovering(base.dword);
        if (root == nullptr || static_cast<RootKind>(root->root_type) != RootKind::kDescriptorTable) {
            return false;
        }
        uint32_t descriptor_register = 0u;
        for (const auto& [reg, value] : fetch.writes) {
            if (reg.kind == Reg::Kind::S) {
                descriptor_register = reg.index;
                break;
            }
        }
        // What the program's own used table says about the descriptor this
        // fetch reads: the entry whose table offset names it.
        const uint32_t offset_dwords = static_cast<uint32_t>(smem->offset) / 4u;
        const UsedResourceEntry* matched = nullptr;
        uint32_t descriptor_dwords = 4u;
        for (const UsedResourceEntry& ur : program_.used) {
            if (ur.root_slot != root->root_slot) continue;
            if (matched == nullptr) {
                matched = &ur;
                descriptor_dwords = DescriptorDwordsOf(ur);
            }
            if (ur.table_offset == offset_dwords) {
                matched = &ur;
                descriptor_dwords = DescriptorDwordsOf(ur);
                break;
            }
        }
        const bool dynamic_index = NamesScalarRegister(smem->soffset);
        DescriptorFetch fetch_info{};
        fetch_info.descriptor_register = descriptor_register;
        fetch_info.root_slot = root->root_slot;
        // The class the fetched descriptor belongs to, which is what a load
        // through the fetched descriptor resolves against.  The entry the
        // fetch's table offset matched states it; a table with no entry for
        // the offset keeps the SRV default.
        fetch_info.cls = matched != nullptr ? ClassOfUsedEntry(*matched) : ResourceClass::kSrv;
        // A vertex program whose layout the record's metadata states and whose
        // used table names no entry for this fetch's offset reads a vertex
        // stream: the console hands those to the program outside the root
        // signature, so the loads through it are the program's vertex inputs
        // and no binding can describe them.
        fetch_info.vertex_stream = program_.layout_declared && matched == nullptr &&
                                   program_.stage == HwStage::Vs;
        fetch_info.descriptor_dwords = descriptor_dwords;
        fetch_info.index_scale_bytes = descriptor_dwords * 4u;
        fetch_info.dynamic_index = dynamic_index;
        const uint32_t descriptor_index = offset_dwords / descriptor_dwords;
        // i355: the register of the range this fetch lands on, which is what the
        // instruction loading through the descriptor names.
        fetch_info.register_index =
            matched != nullptr ? matched->lower_bound : descriptor_index;
        fetch_info.constant_index =
            matched != nullptr && matched->lower_bound >= descriptor_index
                ? matched->lower_bound - descriptor_index
                : descriptor_index;
        // With split bindings for one root slot and class, the fetch must land
        // on the binding whose table region covers its offset - not merely the
        // first binding of its class - so a 4-dword view at t13 and an
        // 8-dword texture at t0 never resolve against one another's range.
        const uint32_t root_slot = root->root_slot;
        const ResourceClass cls = fetch_info.cls;
        bool found_binding = false;
        // The used-table entry that matched the fetch's table offset states the
        // descriptor's register.  Match the binding whose register range covers
        // it, not the table offset divided by the descriptor width - those only
        // agree when table_offset == lower_bound * descriptor_dwords.
        for (size_t i = 0; i < out.bindings.size(); ++i) {
            const ResourceBinding& b = out.bindings[i];
            if (b.root_slot != static_cast<int32_t>(root_slot) || b.cls != cls) continue;
            if (matched != nullptr &&
                matched->lower_bound >= b.lower_bound &&
                matched->lower_bound < b.lower_bound + b.range) {
                fetch_info.binding = static_cast<uint32_t>(i);
                found_binding = true;
                break;
            }
            if (descriptor_index >= b.lower_bound &&
                descriptor_index < b.lower_bound + b.range) {
                fetch_info.binding = static_cast<uint32_t>(i);
                found_binding = true;
                break;
            }
        }
        // Fall back to the first binding of the class when no split binding
        // covers the fetch's offset - e.g. a sampler's root register is not a
        // table offset, so no table region covers it and the fetch must still
        // land on the sampler binding rather than binding[0].
        if (!found_binding) {
            const std::optional<uint32_t> index =
                RootRangeIndex(out, root_slot, cls);
            if (index.has_value()) fetch_info.binding = *index;
        }
        for (const DescriptorFetch& existing : out.fetches) {
            if (existing.descriptor_register == descriptor_register &&
                existing.root_slot == fetch_info.root_slot) {
                return true;
            }
        }
        out.fetches.push_back(fetch_info);
        return true;
    }

    // The binding a descriptor operand of `cls` at `register` resolves to.
    // `sampled` says the instruction that names the operand is a sample-class
    // image op, which the declaration path must know (the DXIL validator
    // refuses a sampled resource that does not declare a float-family return
    // type).
    void ResolveDescriptorUse(const IrInst& inst, ResourceClass cls,
                              uint8_t register_code, ResourceBindings& out,
                              bool sampled = false, bool image = false,
                              bool buffered = false) {
        const std::optional<Value> value = ReadOf(inst, register_code);
        if (!value.has_value()) return;
        const TracedSource source = Trace(*value);
        if (source.kind == TracedSource::Kind::kFetch) {
            const DescriptorFetch* fetch = nullptr;
            for (const DescriptorFetch& f : out.fetches) {
                if (f.descriptor_register == source.fetch_register) {
                    fetch = &f;
                    break;
                }
            }
            if (fetch == nullptr) return;
            // A fetch's binding only applies when it belongs to the use's own
            // root slot and class; otherwise fall back to the root slot's
            // range in `cls` (which yields nothing when the table has no
            // binding of that class, e.g. a sampler loaded from an SRV table).
            std::optional<uint32_t> binding_index;
            if (fetch->cls == cls &&
                fetch->binding < out.bindings.size() &&
                out.bindings[fetch->binding].root_slot == static_cast<int32_t>(fetch->root_slot) &&
                out.bindings[fetch->binding].cls == cls) {
                binding_index = fetch->binding;
            } else {
                binding_index = RootRangeIndex(out, fetch->root_slot, cls);
            }
            if (!binding_index.has_value()) return;
            PushUse(out, cls, register_code, *binding_index, fetch->constant_index,
                    fetch->dynamic_index, false, sampled, image, buffered,
                    fetch->register_index);
            return;
        }
        if (source.kind != TracedSource::Kind::kUserData) return;
        const RootLayoutEntry* root = RootCovering(source.dword);
        if (root == nullptr) return;
        const RootKind kind = static_cast<RootKind>(root->root_type);
        const ResourceClass root_cls =
            kind == RootKind::kCbv ? ResourceClass::kCbv
            : kind == RootKind::kSrv ? ResourceClass::kSrv
            : kind == RootKind::kUav ? ResourceClass::kUav
                                     : cls;
        if (root_cls != cls) return;
        const std::optional<uint32_t> index = RootRangeIndex(out, root->root_slot, cls);
        if (!index.has_value()) return;
        PushUse(out, cls, register_code, *index, 0u, false, source.spilled, sampled, image,
                buffered);
    }

    // The class a buffer/texture instruction's descriptor belongs to.
    static ResourceClass ClassOfAccess(std::string_view name) {
        if (name.rfind("buffer_atomic_", 0) == 0 || name.rfind("image_atomic_", 0) == 0) {
            return ResourceClass::kUav;
        }
        if (name.find("_store_") != std::string_view::npos ||
            name.find("image_store") != std::string_view::npos) {
            return ResourceClass::kUav;
        }
        return ResourceClass::kSrv;
    }

    void FollowProgram(ResourceBindings& out) {
        for (uint32_t b = 0; b < ir_.blocks.size(); ++b) {
            const IrBlock& block = ir_.blocks[b];
            for (const IrInst& inst : block.insts) {
                const std::string_view name =
                    inst.machine.name != nullptr ? std::string_view(inst.machine.name)
                                                : std::string_view{};
                if (const auto* smem = std::get_if<SmemFields>(&inst.fields); smem != nullptr) {
                    if (name.rfind("s_scratch_store_", 0) == 0) {
                        // A store into the spilled user-SGPR table: remember
                        // what it holds, so the reload of that dword resolves
                        // back to the user-data dword it came from.
                        if (const auto key = ScratchKey(inst); key.has_value() &&
                            smem->data.has_value()) {
                            const std::optional<Value> stored = ReadOf(inst, smem->data->code);
                            if (stored.has_value()) {
                                const TracedSource source = Trace(*stored);
                                if (source.kind == TracedSource::Kind::kUserData) {
                                    spill_shadow_[*key] = source;
                                }
                            }
                        }
                        continue;
                    }
                    if (name.rfind("s_scratch_", 0) == 0) continue;
                    if (name.rfind("s_load_", 0) != 0 &&
                        name.rfind("s_buffer_load_", 0) != 0) {
                        continue;
                    }
                    if (!NamesScalarRegister(smem->base)) continue;
                    if (ResolveFetch(inst, out)) continue;
                    // A constant-buffer or root-buffer load: the base names a
                    // root descriptor the layout accounts for.
                    const std::optional<Value> base_value = ReadOf(inst, smem->base.code);
                    if (!base_value.has_value()) continue;
                    const TracedSource base = Trace(*base_value);
                    if (base.kind == TracedSource::Kind::kFetch) {
                        // A load through a descriptor a table fetch produced:
                        // the read belongs to the range the fetched descriptor
                        // came from, in the class the fetch's own entry
                        // states, so the lowering names that range when it
                        // lowers the load instead of guessing a register.
                        for (const DescriptorFetch& f : out.fetches) {
                            if (f.descriptor_register != base.fetch_register) continue;
                            const std::optional<uint32_t> index =
                                RootRangeIndex(out, f.root_slot, f.cls);
                            if (index.has_value()) {
                                // A scalar load over a root descriptor is lowered
                                // through rawBufferLoad, so the register is a buffer
                                // (see the matching use below).
                                PushUse(out, f.cls, smem->base.code, *index, f.constant_index,
                                        f.dynamic_index, false, false, false, true);
                            }
                            break;
                        }
                        continue;
                    }
                    if (base.kind != TracedSource::Kind::kUserData) continue;
                    const RootLayoutEntry* root = RootCovering(base.dword);
                    if (root == nullptr) continue;
                    const RootKind kind = static_cast<RootKind>(root->root_type);
                    const ResourceClass cls =
                        kind == RootKind::kCbv ? ResourceClass::kCbv
                        : kind == RootKind::kSrv ? ResourceClass::kSrv
                        : kind == RootKind::kUav ? ResourceClass::kUav
                                                 : ResourceClass::kSrv;
                    if (kind == RootKind::kConstants || kind == RootKind::kDescriptorTable) continue;
                    const std::optional<uint32_t> index = RootRangeIndex(out, root->root_slot, cls);
                    if (!index.has_value()) continue;
                    // An s_load/s_buffer_load over a root SRV/UAV reads the view
                    // as a raw or structured buffer (rawBufferLoad), so the
                    // declaration follows that use like a buffer op does.
                    PushUse(out, cls, smem->base.code, *index, 0u, false, base.spilled,
                            false, false, true);
                } else if (const auto* buf = std::get_if<BufferFields>(&inst.fields); buf != nullptr) {
                    if (!NamesScalarRegister(buf->rsrc)) continue;
                    // i355: a `buffer_*` instruction is the buffer op family:
                    // its lowering is a raw buffer load or store, which no
                    // texture declaration serves.
                    ResolveDescriptorUse(inst, ClassOfAccess(name), buf->rsrc.code, out, false,
                                         false, true);
                } else if (const auto* img = std::get_if<ImageFields>(&inst.fields); img != nullptr) {
                    // The sample-class image ops are the ones whose resource
                    // DXIL requires a float-family return type of; the ISA
                    // layer's own notion of `sampled` is the same set.  Every
                    // image op, sampled or not, needs a texture declaration,
                    // which is the family the declaration path reads.
                    const bool sampled = name.starts_with("image_sample") ||
                                         name.starts_with("image_gather4") ||
                                         name.starts_with("image_gather8h") ||
                                         name.starts_with("image_get_lod");
                    if (NamesScalarRegister(img->rsrc)) {
                        ResolveDescriptorUse(inst, ClassOfAccess(name), img->rsrc.code, out,
                                             sampled, true, false);
                    }
                    if (img->sampler.has_value() && NamesScalarRegister(*img->sampler)) {
                        ResolveDescriptorUse(inst, ResourceClass::kSampler,
                                             img->sampler->code, out);
                    }
                }
            }
        }
    }

    const NativeProgram& program_;
    const IrProgram& ir_;
    std::unordered_map<uint32_t, ValueDef> defs_;
    std::unordered_map<uint32_t, TracedSource> traced_;
    std::unordered_map<uint64_t, TracedSource> spill_shadow_;
};

// The compare form a `v_cmp_*`/`v_cmpx_*` name states, positive and negated:
// the ISA spells the negated six beside the plain six (`v_cmp_nge_f32` is
// not-greater-or-equal), and the always-false and always-true forms name no
// comparison of their operands at all.
enum class CmpForm {
    kEq,
    kNe,
    kLg,
    kLt,
    kLe,
    kGt,
    kGe,
    kNlt,
    kNle,
    kNgt,
    kNge,
    kNlg,
    kOrd,
    kUno,
    kAlwaysFalse,
    kAlwaysTrue,
};

// The form `n` names, or nothing when the table does not name it.
std::optional<CmpForm> CompareFormOf(std::string_view n) {
    // The negated and positive spellings are distinct substrings (`_nlt_` does
    // not hold `_lt_`), so the order is free; the negated ones are listed first
    // to read in ISA order.  `_tru_` sits beside `_t_` because the float
    // always-true spelling (`v_cmp_tru_f32`) holds no `_t_`.  `_lg_` is its own
    // form and not a spelling of `_ne_`: "less or greater" is ordered, and the
    // two differ on a NaN operand alone (see `CompareFormPredicateOf`).
    if (n.find("_eq_") != std::string_view::npos) return CmpForm::kEq;
    if (n.find("_neq_") != std::string_view::npos ||
        n.find("_ne_") != std::string_view::npos) {
        return CmpForm::kNe;
    }
    if (n.find("_lg_") != std::string_view::npos) return CmpForm::kLg;
    if (n.find("_nlt_") != std::string_view::npos) return CmpForm::kNlt;
    if (n.find("_nle_") != std::string_view::npos) return CmpForm::kNle;
    if (n.find("_ngt_") != std::string_view::npos) return CmpForm::kNgt;
    if (n.find("_nge_") != std::string_view::npos) return CmpForm::kNge;
    if (n.find("_nlg_") != std::string_view::npos) return CmpForm::kNlg;
    if (n.find("_lt_") != std::string_view::npos) return CmpForm::kLt;
    if (n.find("_le_") != std::string_view::npos) return CmpForm::kLe;
    if (n.find("_gt_") != std::string_view::npos) return CmpForm::kGt;
    if (n.find("_ge_") != std::string_view::npos) return CmpForm::kGe;
    if (n.find("_o_") != std::string_view::npos) return CmpForm::kOrd;
    if (n.find("_u_") != std::string_view::npos) return CmpForm::kUno;
    if (n.find("_f_") != std::string_view::npos) return CmpForm::kAlwaysFalse;
    if (n.find("_tru_") != std::string_view::npos) return CmpForm::kAlwaysTrue;
    if (n.find("_t_") != std::string_view::npos) return CmpForm::kAlwaysTrue;
    return std::nullopt;
}

// Whether the compare's operands are floats: the `_f16`, `_f32` and `_f64`
// families.  `_f16` is a float family like the other two - a half compare
// answers float semantics (ordered and unordered predicates, NaN rules), not
// the integer equality the operand width would suggest.
bool CompareNameIsFloat(std::string_view n) {
    return n.find("_f32") != std::string_view::npos ||
           n.find("_f64") != std::string_view::npos ||
           n.find("_f16") != std::string_view::npos;
}

// Whether an integer compare family orders its operands signed: `_i16`, `_i32`
// and `_i64` do, and their `_u16`/`_u32`/`_u64` counterparts do not.  Every
// `_i` family needs this: the width does not change the ordering rule, so a
// `v_cmp_lt_i16` that took the unsigned predicate reads -1 above 1.
bool CompareNameIsSignedInt(std::string_view n) {
    return n.find("_i32") != std::string_view::npos ||
           n.find("_i64") != std::string_view::npos ||
           n.find("_i16") != std::string_view::npos;
}

// The predicate the form takes, as the `icmp`/`fcmp` code the module carries.
// `is_float` selects the float predicate set (an integer predicate on a float
// compare is a module dxil.dll refuses outright, "Invalid predicate in FCmp
// instruction!"), and `is_signed_int` the signed integer one.
uint8_t CompareFormPredicateOf(CmpForm form, bool is_float, bool is_signed_int) {
    switch (form) {
        case CmpForm::kEq:
            return is_float ? dxil::pred::kOeq : dxil::pred::kEq;
        case CmpForm::kNe:
            return is_float ? dxil::pred::kUne : dxil::pred::kNe;
        case CmpForm::kLg:
            // "Less or greater" is true only when the operands are ordered and
            // unequal: ordered-not-equal.  `kUne` is its negation and differs on
            // one input alone, a NaN operand, where `lg` answers false and the
            // `_ne_`/`_neq_` spellings answer true.  The pair below it, `kUeq`
            // for `_nlg_`, is the same rule read the other way.
            return is_float ? dxil::pred::kOne : dxil::pred::kNe;
        case CmpForm::kLt:
            return is_float ? dxil::pred::kOlt : (is_signed_int ? dxil::pred::kSlt : dxil::pred::kUltI);
        case CmpForm::kLe:
            return is_float ? dxil::pred::kOle : (is_signed_int ? dxil::pred::kSle : dxil::pred::kUleI);
        case CmpForm::kGt:
            return is_float ? dxil::pred::kOgt : (is_signed_int ? dxil::pred::kSgt : dxil::pred::kUgtI);
        case CmpForm::kGe:
            return is_float ? dxil::pred::kOge : (is_signed_int ? dxil::pred::kSge : dxil::pred::kUgeI);
        case CmpForm::kNlt:
            return is_float ? dxil::pred::kUge : (is_signed_int ? dxil::pred::kSge : dxil::pred::kUgeI);
        case CmpForm::kNle:
            return is_float ? dxil::pred::kUgt : (is_signed_int ? dxil::pred::kSgt : dxil::pred::kUgtI);
        case CmpForm::kNgt:
            return is_float ? dxil::pred::kUle : (is_signed_int ? dxil::pred::kSle : dxil::pred::kUleI);
        case CmpForm::kNge:
            return is_float ? dxil::pred::kUlt : (is_signed_int ? dxil::pred::kSlt : dxil::pred::kUltI);
        case CmpForm::kNlg:
            // Not-less and not-greater is unordered-or-equal: the integer
            // families spell no nlg form, so only the float side reaches here.
            return is_float ? dxil::pred::kUeq : dxil::pred::kEq;
        case CmpForm::kOrd:
        case CmpForm::kUno:
            // The integer families spell no ordered or unordered form either;
            // the float predicates are the ones that exist.
            return is_float ? (form == CmpForm::kOrd ? dxil::pred::kOrd : dxil::pred::kUno)
                            : dxil::pred::kEq;
        case CmpForm::kAlwaysFalse:
        case CmpForm::kAlwaysTrue:
            // No compare is emitted for these two: the mask they write is the
            // all-clear or all-set one.  The answer here is for completeness.
            return form == CmpForm::kAlwaysFalse ? dxil::pred::kFalse : dxil::pred::kTrue;
    }
    return dxil::pred::kEq;
}

}  // namespace

const DescriptorUse* ResourceBindings::FindUse(ResourceClass cls,
                                               uint32_t descriptor_register) const {
    for (const DescriptorUse& use : uses) {
        if (use.cls == cls && use.descriptor_register == descriptor_register) return &use;
    }
    return nullptr;
}

const ResourceBinding* ResourceBindings::BindingOf(const DescriptorUse& use) const {
    if (use.binding >= bindings.size()) return nullptr;
    return &bindings[use.binding];
}

const DescriptorFetch* ResourceBindings::FindFetch(uint32_t descriptor_register) const {
    for (const DescriptorFetch& fetch : fetches) {
        if (fetch.descriptor_register == descriptor_register) return &fetch;
    }
    return nullptr;
}

const ResourceBinding* ResourceBindings::FindRootRange(uint32_t root_slot,
                                                       ResourceClass cls) const {
    for (const ResourceBinding& binding : bindings) {
        if (binding.root_slot == static_cast<int32_t>(root_slot) && binding.cls == cls) {
            return &binding;
        }
    }
    return nullptr;
}

Status LiftResourceBindings(
    const NativeProgram& program,
    const IrProgram& ir,
    ResourceBindings& out) {
    out = ResourceBindings{};
    BindingResolver resolver(program, ir);
    out = resolver.Run();
    // i339/i355: the declaration follows how the program uses the resource,
    // not what the view description recorded.
    //
    // The console's used-resource table states the kind the title created each
    // view with, and DXIL validates every access against the kind the module
    // declares.  A register the table typed as a texture whose every op site is
    // a `buffer_load`/`buffer_store` therefore used to be declared a texture,
    // and dxil.dll refused the whole module ("buffer load/store only works on
    // Raw/Typed/StructuredBuffer").  Two op families answer the declaration
    // question in opposite directions, so the kind is decided per register from
    // the uses that name it, and the records are split to follow:
    //
    //   * an image op of any kind (`image_sample*`, `image_load*`,
    //     `image_store*`) needs a texture declaration.  A sampled one also needs
    //     a float-family return type dxil.dll checks by name ("sample_*
    //     instructions require resource to be declared to return UNORM, SNORM
    //     or FLOAT"), which is the i339 rule and still holds;
    //   * a buffer op (`buffer_load*`, `buffer_store*`) needs a raw or
    //     structured declaration.  The lowering reads and writes those as
    //     `dx.op.rawBufferLoad`/`rawBufferStore`, which take no typed view, so
    //     the record states a raw view, or a structured one when the view
    //     description states a stride;
    //   * a register BOTH families name cannot be declared at all: DXIL has no
    //     single kind a sample and a raw buffer load both accept, and two
    //     records at one (class, space, register) are refused as overlapping
    //     (measured on this host: dxc answers "resource b0 at register 0
    //     overlaps with resource t0 at register 0, space 0").  The lift refuses
    //     it with the register, its space and both op families named, so the
    //     record is refused at the op site with a reason instead of being
    //     dropped with a validator message that names neither.
    //
    // A binding collects contiguous registers of one kind into one record, so a
    // range whose registers need different kinds is split here: one record per
    // contiguous run of registers that want the same declaration.  Nothing
    // overlaps, and every record states the kind its own accesses need.
    const auto texture_kind = [](uint32_t kind) {
        return kind == 1u || kind == 2u || kind == 4u || kind == 5u || kind == 6u ||
               kind == 7u || kind == 8u || kind == 9u;
    };
    const auto kind_of_flags = [&](const ResourceBinding& binding, bool image, bool buffered) {
        if (buffered) {
            return binding.stride != 0u
                       ? static_cast<uint32_t>(ResourceKind::kStructuredBuffer)
                       : static_cast<uint32_t>(ResourceKind::kRawBuffer);
        }
        if (image) {
            // A view the title created as a texture keeps its texture shape; one
            // it typed as a buffer is declared the Texture2D the image op reads.
            return texture_kind(binding.dxil_kind)
                       ? binding.dxil_kind
                       : static_cast<uint32_t>(ResourceKind::kTexture2D);
        }
        return binding.dxil_kind;
    };
    // The family of the op sites that name each register of each binding.
    struct RegisterUse {
        bool image = false;
        bool sampled = false;
        bool buffered = false;
    };
    std::vector<std::vector<RegisterUse>> family_of(out.bindings.size());
    for (size_t i = 0; i < out.bindings.size(); ++i) {
        family_of[i].resize(std::max<uint32_t>(1u, out.bindings[i].range));
    }
    for (const DescriptorUse& use : out.uses) {
        if (use.binding >= out.bindings.size() || family_of[use.binding].empty()) continue;
        // The binding the resolver landed on is the one this use names; its
        // register only says which record of that binding's range it is.  A
        // register the range does not cover (a fetch whose table offset matched
        // no row, for one) keeps the binding's own first record, which is what
        // the handle named before the records were split.
        const ResourceBinding& named = out.bindings[use.binding];
        const uint32_t offset =
            use.register_index > named.lower_bound
                ? std::min<uint32_t>(use.register_index - named.lower_bound,
                                     static_cast<uint32_t>(family_of[use.binding].size() - 1u))
                : 0u;
        RegisterUse& seen = family_of[use.binding][offset];
        if (use.image) seen.image = true;
        if (use.sampled) seen.sampled = true;
        if (use.buffered) seen.buffered = true;
    }
    const auto class_letter = [](ResourceClass cls) -> char {
        switch (cls) {
            case ResourceClass::kUav: return 'u';
            case ResourceClass::kCbv: return 'b';
            case ResourceClass::kSampler: return 's';
            default: return 't';
        }
    };
    // A register both op families name: the refusal every caller sees.
    const auto mixed_use = [&](const ResourceBinding& binding, uint32_t reg) {
        std::string msg = "descriptor ";
        msg.push_back(class_letter(binding.cls));
        msg += std::to_string(reg);
        msg += " (space " + std::to_string(binding.space) +
               ") is read as both an image (image_sample/image_load/image_store) and a buffer "
               "(buffer_load/buffer_store): DXIL has no one declaration that serves either use, "
               "and two records at one register overlap";
        return Status::Error(StatusCode::ShaderError, std::move(msg));
    };
    std::vector<ResourceBinding> resolved;
    // Whether a binding became more than one record, which is what makes its
    // accesses carry the per-register index below.
    std::vector<uint8_t> split_binding(out.bindings.size(), 0u);
    // The record each (old binding, register offset) landed on, so the uses and
    // the fetches keep naming the range that covers their own register.
    std::vector<std::vector<uint32_t>> record_of(out.bindings.size());
    for (size_t i = 0; i < out.bindings.size(); ++i) {
        const ResourceBinding& binding = out.bindings[i];
        record_of[i].assign(family_of[i].size(), 0u);
        if (binding.cls != ResourceClass::kSrv && binding.cls != ResourceClass::kUav) {
            // A constant buffer or a sampler is declared by the view
            // description alone; no op family decides its kind.
            const uint32_t index = static_cast<uint32_t>(resolved.size());
            for (uint32_t& slot : record_of[i]) slot = index;
            resolved.push_back(binding);
            continue;
        }
        const size_t first_record = resolved.size();
        size_t at = 0;
        while (at < family_of[i].size()) {
            const RegisterUse& first = family_of[i][at];
            const uint32_t first_kind = kind_of_flags(binding, first.image, first.buffered);
            if (first.image && first.buffered) {
                return mixed_use(binding, binding.lower_bound + static_cast<uint32_t>(at));
            }
            size_t end = at + 1u;
            bool sampled = first.sampled;
            while (end < family_of[i].size()) {
                const RegisterUse& next = family_of[i][end];
                if (next.image && next.buffered) {
                    return mixed_use(binding, binding.lower_bound + static_cast<uint32_t>(end));
                }
                if (kind_of_flags(binding, next.image, next.buffered) != first_kind) break;
                sampled = sampled || next.sampled;
                ++end;
            }
            ResourceBinding record = binding;
            record.lower_bound = binding.lower_bound + static_cast<uint32_t>(at);
            record.range = static_cast<uint32_t>(end - at);
            record.dxil_kind = first_kind;
            // A sampled view's return type the sample can read: the recorded
            // component types 1..5 are the integer family (and none), which a
            // sample cannot return.  The sample's own lowering reads the view as
            // f32, and both the declaration and the handle's resource-properties
            // annotation name the element type from this binding, so the
            // recorded one is carried only when it is already float-family.
            if (sampled && record.element_type <= 5u) record.element_type = 9u;
            for (size_t slot = at; slot < end; ++slot) {
                record_of[i][slot] = static_cast<uint32_t>(resolved.size());
            }
            resolved.push_back(record);
            at = end;
        }
        split_binding[i] = resolved.size() - first_record > 1u ? 1u : 0u;
    }
    // A use and a fetch keep naming the record that covers the register they
    // name, so a split never sends an access to another register's kind.  The
    // old lower bound is read before the bindings are replaced with the split
    // ones; the old range is what the register is read against.
    const auto record_for = [&](uint32_t binding, uint32_t register_index) -> uint32_t {
        if (binding >= record_of.size() || record_of[binding].empty()) return binding;
        const uint32_t lower = out.bindings[binding].lower_bound;
        const size_t slot = register_index >= lower
                                ? std::min<size_t>(register_index - lower,
                                                   record_of[binding].size() - 1u)
                                : 0u;
        return record_of[binding][slot];
    };
    std::vector<uint32_t> use_record(out.uses.size(), 0u);
    for (size_t i = 0; i < out.uses.size(); ++i) {
        use_record[i] = record_for(out.uses[i].binding, out.uses[i].register_index);
    }
    std::vector<uint32_t> fetch_record(out.fetches.size(), 0u);
    for (size_t i = 0; i < out.fetches.size(); ++i) {
        fetch_record[i] = record_for(out.fetches[i].binding, out.fetches[i].register_index);
    }
    out.bindings = std::move(resolved);
    // i355: the index convention of a split range, decided here once.
    //
    // `dx.op.createHandleFromBinding` names `ResBind.RangeId + index`, and a
    // split record's `RangeId` is its own first register, so the index that
    // names the register a static access uses is `register_index -
    // record.lower_bound`.  `constant_index` is not that number and cannot be
    // corrected into it: it carries the resolver's table-position correction
    // (`lower_bound - table_position`, which is zero for a dense table), so
    // adding a register offset to it would count the register twice.  For a
    // split record it is replaced, not patched.  A binding the split left as one
    // record keeps the resolver's index: that is the pre-existing convention for
    // an unsplit range, it names the range base exactly as before, and moving it
    // here would change modules this fix does not otherwise touch.  The decision
    // and why it stops at the split are in the i355 report.
    //
    // A register the covering record does not span - a fetch whose table offset
    // matched no used-table row, resolved to the first binding of its class -
    // keeps the resolver's index: the split has no register of its own to name
    // for it, and refusing it here would turn a pre-existing approximation into
    // a new failure class.
    const auto per_register_index = [&](uint32_t record,
                                        uint32_t register_index) -> std::optional<uint32_t> {
        if (record >= out.bindings.size()) return std::nullopt;
        const ResourceBinding& covering = out.bindings[record];
        if (register_index < covering.lower_bound ||
            register_index >= covering.lower_bound + covering.range) {
            return std::nullopt;
        }
        return register_index - covering.lower_bound;
    };
    // A run-time index names no single register at lift time, and the split has
    // narrowed the range that index is applied to, so the handle cannot be
    // reconciled with the register the instruction will name at run time.  The
    // pre-split range served that index; a split record cannot.  The program is
    // refused by name rather than emitted with a handle that names the wrong
    // register, which is the same refusal class `mixed_use` states one register
    // over.
    const auto dynamic_split = [&](const ResourceBinding& binding, uint32_t reg) {
        std::string msg = "descriptor ";
        msg.push_back(class_letter(binding.cls));
        msg += std::to_string(reg);
        msg += " (space " + std::to_string(binding.space) +
               ") is read through a run-time index while its range splits into records of "
               "different kinds: the split narrows the record, and a run-time index cannot be "
               "reconciled with the register it names at lift time";
        return Status::Error(StatusCode::ShaderError, std::move(msg));
    };
    for (size_t i = 0; i < out.uses.size(); ++i) {
        DescriptorUse& use = out.uses[i];
        const uint32_t record = use_record[i];
        const bool split =
            use.binding < split_binding.size() && split_binding[use.binding] != 0u;
        if (split && use.dynamic_index) {
            return dynamic_split(out.bindings[record], use.register_index);
        }
        use.binding = record;
        if (!split) continue;
        const std::optional<uint32_t> index = per_register_index(record, use.register_index);
        if (index.has_value()) use.constant_index = *index;
    }
    for (size_t i = 0; i < out.fetches.size(); ++i) {
        DescriptorFetch& fetch = out.fetches[i];
        const uint32_t record = fetch_record[i];
        const bool split =
            fetch.binding < split_binding.size() && split_binding[fetch.binding] != 0u;
        if (split && fetch.dynamic_index) {
            return dynamic_split(out.bindings[record], fetch.register_index);
        }
        fetch.binding = record;
        if (!split) continue;
        const std::optional<uint32_t> index = per_register_index(record, fetch.register_index);
        if (index.has_value()) fetch.constant_index = *index;
    }
    return Status::Ok();
}

Status LiftResourceBindings(const NativeProgram& program, ResourceBindings& out) {
    IrProgram ir;
    const Status st = BuildSsaIr(
        program.code.data(),
        program.code.size(),
        program.wave64,
        program.vgprs,
        ir,
        program.sgprs);
    if (!st.ok()) {
        out = ResourceBindings{};
        return st;
    }
    return LiftResourceBindings(program, ir, out);
}

Status ModuleInputElements(const std::vector<uint8_t>& dxbc,
                           std::vector<ModuleInputElement>& out) {
    out.clear();
    if (dxbc.size() < 32u || std::memcmp(dxbc.data(), "DXBC", 4) != 0) {
        return Status::Error(StatusCode::ShaderError, "a module that is not a DXBC container");
    }
    const auto read_u32 = [&dxbc](size_t at) -> uint32_t {
        uint32_t v = 0;
        if (at + 4u > dxbc.size()) return 0;
        std::memcpy(&v, dxbc.data() + at, sizeof(v));
        return v;
    };
    const uint32_t chunk_count = read_u32(28);
    for (uint32_t i = 0; i != chunk_count; ++i) {
        const size_t chunk_off = read_u32(32u + static_cast<size_t>(i) * 4u);
        if (chunk_off + 8u > dxbc.size() ||
            std::memcmp(dxbc.data() + chunk_off, "PSV0", 4) != 0) {
            continue;
        }
        const uint32_t chunk_size = read_u32(chunk_off + 4);
        if (chunk_off + 8u + chunk_size > dxbc.size() || chunk_size < 4u) {
            return Status::Error(StatusCode::ShaderError, "a runtime info part that does not fit");
        }
        const uint8_t* psv = dxbc.data() + chunk_off + 8u;
        const auto psv_u32 = [&](size_t at) -> uint32_t {
            uint32_t v = 0;
            if (4u + at + 4u > chunk_size) return 0;
            std::memcpy(&v, psv + at, sizeof(v));
            return v;
        };
        const uint32_t info_size = psv_u32(0);
        if (info_size < 32u || 4u + info_size > chunk_size) {
            return Status::Error(StatusCode::ShaderError, "a runtime info header that does not fit");
        }
        const uint32_t input_count = psv[4u + 28u];
        if (input_count == 0u) return Status::Ok();
        // After the runtime info: the binding table, then the string table, the
        // semantic-index table and the element records, which the part writes
        // in that order.  The first element records are the inputs.
        size_t at = 4u + static_cast<size_t>(info_size);
        const uint32_t binding_count = psv_u32(at);
        at += 4u;
        if (binding_count > 0u) {
            const uint32_t binding_stride = psv_u32(at);
            at += 4u + static_cast<size_t>(binding_count) * binding_stride;
        }
        const uint32_t strings_size = psv_u32(at);
        const size_t strings = at + 4u;
        at += 4u + strings_size;
        const uint32_t index_count = psv_u32(at);
        const size_t indices = at + 4u;
        at += 4u + 4u * static_cast<size_t>(index_count);
        const uint32_t elem_stride = psv_u32(at);
        at += 4u;
        if (elem_stride < 16u || at + static_cast<size_t>(input_count) * elem_stride > chunk_size) {
            return Status::Error(StatusCode::ShaderError,
                                 "a runtime info element table that does not fit");
        }
        out.reserve(input_count);
        for (uint32_t e = 0; e < input_count; ++e) {
            const size_t rec = at + static_cast<size_t>(e) * elem_stride;
            const uint32_t name_off = psv_u32(rec);
            const uint32_t index_idx = psv_u32(rec + 4u);
            const uint8_t kind = psv[rec + 11u];
            if (kind != 0u) continue;  // a system value is not an input layout entry
            ModuleInputElement element;
            element.index = index_idx < index_count ? psv_u32(indices + 4u * static_cast<size_t>(index_idx)) : 0u;
            if (name_off < strings_size) {
                const char* name = reinterpret_cast<const char*>(psv + strings + name_off);
                const size_t room = strings_size - name_off;
                element.name.assign(name, strnlen(name, room));
            }
            if (element.name.empty()) {
                return Status::Error(StatusCode::ShaderError,
                                     "a runtime info input element without a name");
            }
            out.push_back(std::move(element));
        }
        return Status::Ok();
    }
    return Status::Error(StatusCode::ShaderError, "a module without a runtime info part");
}

uint8_t AbsDiffI32Predicate() {
    // The signed integer comparison, `icmp sgt`, which is the one the ISA's
    // absolute difference needs; `dxil::pred::kUgtI` is the near miss.
    return dxil::pred::kSgt;
}

std::optional<uint8_t> CompareFormPredicate(std::string_view name) {
    const std::optional<CmpForm> form = CompareFormOf(name);
    if (!form.has_value()) return std::nullopt;
    // The always-false and always-true forms emit no compare: their mask is a
    // constant select, so there is no predicate to report.
    if (*form == CmpForm::kAlwaysFalse || *form == CmpForm::kAlwaysTrue) return std::nullopt;
    return CompareFormPredicateOf(*form, CompareNameIsFloat(name), CompareNameIsSignedInt(name));
}

uint32_t LiftLdsDwords(uint32_t lds_bytes) {
    return std::max<uint32_t>(1u, (lds_bytes + 3u) / 4u);
}

namespace {

// The most a guarded loop's counter may be set to: 2^24 iterations is already
// far past anything a real program counts, and a bound four times larger than
// the largest default is still a bound.  An override above it is capped rather
// than obeyed, because the point of the counter is that a runaway loop leaves.
constexpr uint32_t kLoopCounterCapCeiling = 1u << 24;

}  // namespace

uint32_t DefaultLoopCounterCap(HwStage stage) {
    // One table, one entry per stage, in the order `HwStage` declares them.
    switch (stage) {
        case HwStage::Ps:
            // Per pixel, so the runs multiply by the frame's pixel count.
            return 1u << 18;  // 262144
        case HwStage::Cs:
            // Per thread: the largest count of the table.
            return 1u << 20;  // 1048576
        case HwStage::Ms:
        case HwStage::As:
            // Per mesh or amplification thread, beside a group-wide dispatch.
            return 1u << 18;  // 262144
        case HwStage::Vs:
        case HwStage::Hs:  // hull and domain: the tessellated stages
        case HwStage::Gs:
        case HwStage::Es:
        case HwStage::Ls:
            // Per vertex, per patch or per primitive.
            return 1u << 16;  // 65536
        case HwStage::Library:
        default:
            // A library's export runs as whichever kind it declares, and the
            // kind is not a stage here: the compute bound is the safe one.
            return 1u << 20;  // 1048576
    }
}

uint32_t LoopCounterCapOverrideFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return 0u;
    // A plain decimal number only: `strtoll` would take leading whitespace and a
    // sign, and neither is a loop bound anyone wrote down on purpose.
    if (value[0] < '0' || value[0] > '9') return 0u;
    char* end = nullptr;
    errno = 0;
    const long long parsed = std::strtoll(value, &end, 10);
    if (errno == ERANGE) return 0u;
    if (end == value || *end != '\0' || parsed <= 0) return 0u;
    if (parsed > static_cast<long long>(kLoopCounterCapCeiling)) {
        return kLoopCounterCapCeiling;
    }
    return static_cast<uint32_t>(parsed);
}

uint32_t LoopCounterCap(HwStage stage) {
    // Read fresh on every call: a diagnostics run can change the cap in
    // process, and the lift key must see the cap the lift actually uses.
    const uint32_t override_cap =
        LoopCounterCapOverrideFromValue(std::getenv("BLACKWALL_LOOP_COUNTER_CAP"));
    return override_cap != 0u ? override_cap : DefaultLoopCounterCap(stage);
}

namespace {
bool ExactOneEnv(const char* name) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}
}  // namespace

bool LoopReportEnabled() noexcept { return ExactOneEnv(kLoopReportEnvVar); }

bool LoopShapeEnabled() noexcept { return ExactOneEnv(kLoopShapeEnvVar); }

bool ShaderModeTrapsEnabled() noexcept { return ExactOneEnv(kShaderModeTrapsEnvVar); }

bool MaskBddNewestAtRootEnabled() noexcept {
    return ExactOneEnv(kMaskBddNewestAtRootEnvVar);
}

bool HazardCountTestFoldEnabled(const LiftOptions& options) noexcept {
    // Issue #644: the repeated-count test fold is an AMD-class gate. The gate
    // bit must be set and the device class tag must carry the AMD vendor bit,
    // so another vendor's class (tag 0) and the RDNA 2 bit on its own answer
    // false and the fold never fires there.
    return (options.hazard_gates & static_cast<uint32_t>(HazardGate::kCountTestFold)) != 0u &&
           (options.host_device_class_tag & blackwall::gpu::kDeviceClassAmdBit) != 0u;
}

LiftReport ReportFromLiftedModule(const std::vector<uint8_t>& dxbc) {
    LiftReport report{};
    // The container is a DXBC one, so its chunk offset table is at a fixed place:
    // the magic, the digest, the version, the total size and the chunk count, then
    // one offset per chunk.
    if (dxbc.size() < 32u || std::memcmp(dxbc.data(), "DXBC", 4) != 0) return report;
    const auto read_u32 = [&dxbc](size_t at) -> uint32_t {
        uint32_t v = 0;
        if (at + 4u > dxbc.size()) return 0;
        std::memcpy(&v, dxbc.data() + at, sizeof(v));
        return v;
    };
    const uint32_t chunk_count = read_u32(28);
    for (uint32_t i = 0; i != chunk_count; ++i) {
        const size_t chunk_off = read_u32(32u + static_cast<size_t>(i) * 4u);
        if (chunk_off + 8u > dxbc.size()) continue;
        if (std::memcmp(dxbc.data() + chunk_off, "PSV0", 4) != 0) continue;
        const uint32_t chunk_size = read_u32(chunk_off + 4);
        if (chunk_off + 8u + chunk_size > dxbc.size()) return report;
        const uint8_t* psv = dxbc.data() + chunk_off + 8u;
        // The runtime-info block comes first and states its own size, then the
        // resource-binding count and the stride of one binding, then one entry
        // per binding whose first dword is the resource class and whose third is
        // its register.
        if (chunk_size < 4u) return report;
        const uint32_t info_size = read_u32(chunk_off + 8u);
        const size_t table = 4u + static_cast<size_t>(info_size);
        if (table + 8u > chunk_size) return report;
        const auto read_psv_u32 = [psv](size_t at) -> uint32_t {
            uint32_t v = 0;
            std::memcpy(&v, psv + at, sizeof(v));
            return v;
        };
        const uint32_t binding_count = read_psv_u32(table);
        uint32_t stride = read_psv_u32(table + 4u);
        if (binding_count > 4096u) return report;
        if (stride < 12u) stride = 24u;
        for (uint32_t b = 0; b != binding_count; ++b) {
            const size_t at = table + 8u + static_cast<size_t>(b) * stride;
            if (at + 12u > chunk_size) return report;
            // 7 is the raw UAV class, and register 1 is the per-draw spill arena.
            if (read_psv_u32(at) == 7u && read_psv_u32(at + 8u) == 1u) {
                report.uses_spill_arena = true;
                return report;
            }
        }
        return report;
    }
    return report;
}

// Issue #651: bounds on the unsupported-form name list carried in a cache
// report section, so one pathological entry cannot size the reader into
// oblivion.  A name is a form the opcode table names, so it is short; the list
// is deduplicated and sorted by the lifter before it is stored.
constexpr size_t kLiftReportMaxUnsupportedForms = 64;
constexpr size_t kLiftReportMaxUnsupportedFormBytes = 64;

// The report section layout, all little-endian:
//   u32  magic          == kLiftReportSectionMagic ("BWLR")
//   u8   version        == kLiftReportSectionVersion
//   u8   uses_spill_arena
//   u32  irreducible_splits
//   u8   wave_size_fallback
//   u32  ray_query_traversals
//   u32  ray_query_console_loops
//   u8   mask_branches_proven...  (packed below as a series of u32/u8)
//   u32  mask_branches_proven
//   u32  mask_writes_elided
//   u32  barriers_elided
//   u32  lds_fences_emitted
//   u8   early_depth_stencil
//   u32  coalesced_buffer_loads
//   u32  coalesced_buffer_load_ops
//   u32  wave_reductions
//   u32  loop_guards
//   u32  loop_counter_cap
//   u32  loop_literal_exempt
//   u32  view_index_clamps
//   u32  helper_lane_exit_tests
//   u32  unsupported_opcodes count
//   per name: u32 length, then length bytes (capped; longer names are refused)
//   u64  checksum over everything above with this field taken as zero
bool SerializeLiftReport(const LiftReport& report, std::vector<uint8_t>& out_section) {
    out_section.clear();
    const auto put_u8 = [&out_section](uint8_t v) {
        out_section.push_back(v);
    };
    const auto put_u32 = [&out_section](uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            out_section.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    };
    const auto put_u64 = [&out_section](uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            out_section.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    };
    put_u32(static_cast<uint32_t>(kLiftReportSectionMagic));
    put_u8(kLiftReportSectionVersion);
    put_u8(report.uses_spill_arena ? 1u : 0u);
    put_u32(report.irreducible_splits);
    put_u8(report.wave_size_fallback ? 1u : 0u);
    put_u32(report.ray_query_traversals);
    put_u32(report.ray_query_console_loops);
    put_u32(report.mask_branches_proven);
    put_u32(report.mask_writes_elided);
    put_u32(report.barriers_elided);
    put_u32(report.lds_fences_emitted);
    put_u8(report.early_depth_stencil ? 1u : 0u);
    put_u32(report.coalesced_buffer_loads);
    put_u32(report.coalesced_buffer_load_ops);
    put_u32(report.wave_reductions);
    put_u32(report.loop_guards);
    put_u32(report.loop_counter_cap);
    put_u32(report.loop_literal_exempt);
    put_u32(report.view_index_clamps);
    put_u32(report.helper_lane_exit_tests);
    const uint32_t name_count =
        static_cast<uint32_t>(std::min(report.unsupported_opcodes.size(),
                                       static_cast<size_t>(kLiftReportMaxUnsupportedForms)));
    put_u32(name_count);
    for (uint32_t n = 0; n != name_count; ++n) {
        const std::string& name = report.unsupported_opcodes[n];
        const uint32_t length = static_cast<uint32_t>(
            std::min(name.size(), static_cast<size_t>(kLiftReportMaxUnsupportedFormBytes)));
        put_u32(length);
        out_section.insert(out_section.end(), name.begin(), name.begin() + length);
    }
    const size_t checksum_at = out_section.size();
    put_u64(0);
    uint64_t checksum = LiftCacheChecksum(out_section.data(), out_section.size());
    for (int i = 0; i < 8; ++i) {
        out_section[checksum_at + i] = static_cast<uint8_t>((checksum >> (8 * i)) & 0xFFu);
    }
    return true;
}

bool DeserializeLiftReport(const uint8_t* data, size_t size, LiftReport& out_report) {
    out_report = LiftReport{};
    if (size < 8) return false;
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    const auto take = [&cursor, &end](size_t bytes) -> bool {
        if (static_cast<size_t>(end - cursor) < bytes) return false;
        cursor += bytes;
        return true;
    };
    const auto read_u32 = [&cursor, &take](uint32_t& out) -> bool {
        if (!take(4)) return false;
        std::memcpy(&out, cursor - 4, sizeof(out));
        return true;
    };
    const auto read_u8 = [&cursor, &take](uint8_t& out) -> bool {
        if (!take(1)) return false;
        out = cursor[-1];
        return true;
    };
    uint32_t magic = 0;
    uint8_t version = 0;
    if (!read_u32(magic) || magic != kLiftReportSectionMagic) return false;
    if (!read_u8(version) || version != kLiftReportSectionVersion) return false;
    uint8_t v8 = 0;
    uint32_t v32 = 0;
    if (!read_u8(v8)) return false;
    out_report.uses_spill_arena = v8 != 0;
    if (!read_u32(v32)) return false;
    out_report.irreducible_splits = v32;
    if (!read_u8(v8)) return false;
    out_report.wave_size_fallback = v8 != 0;
    if (!read_u32(v32)) return false;
    out_report.ray_query_traversals = v32;
    if (!read_u32(v32)) return false;
    out_report.ray_query_console_loops = v32;
    if (!read_u32(v32)) return false;
    out_report.mask_branches_proven = v32;
    if (!read_u32(v32)) return false;
    out_report.mask_writes_elided = v32;
    if (!read_u32(v32)) return false;
    out_report.barriers_elided = v32;
    if (!read_u32(v32)) return false;
    out_report.lds_fences_emitted = v32;
    if (!read_u8(v8)) return false;
    out_report.early_depth_stencil = v8 != 0;
    if (!read_u32(v32)) return false;
    out_report.coalesced_buffer_loads = v32;
    if (!read_u32(v32)) return false;
    out_report.coalesced_buffer_load_ops = v32;
    if (!read_u32(v32)) return false;
    out_report.wave_reductions = v32;
    if (!read_u32(v32)) return false;
    out_report.loop_guards = v32;
    if (!read_u32(v32)) return false;
    out_report.loop_counter_cap = v32;
    if (!read_u32(v32)) return false;
    out_report.loop_literal_exempt = v32;
    if (!read_u32(v32)) return false;
    out_report.view_index_clamps = v32;
    if (!read_u32(v32)) return false;
    out_report.helper_lane_exit_tests = v32;
    if (!read_u32(v32)) return false;
    const uint32_t name_count = v32;
    if (name_count > kLiftReportMaxUnsupportedForms) return false;
    for (uint32_t n = 0; n != name_count; ++n) {
        if (!read_u32(v32)) return false;
        const uint32_t length = v32;
        if (length > kLiftReportMaxUnsupportedFormBytes) return false;
        if (!take(length)) return false;
        out_report.unsupported_opcodes.emplace_back(
            reinterpret_cast<const char*>(cursor - length), length);
    }
    // After all fields and names, cursor sits at the 8-byte trailing checksum.
    if (size < 8 || cursor != end - 8) return false;
    uint64_t stored = 0;
    std::memcpy(&stored, end - 8, sizeof(stored));
    // The writer checksums the whole section with its trailing checksum field
    // taken as zero, so the reader folds the eight zero bytes of that field
    // into the same running hash before comparing.
    uint64_t checksum = LiftCacheChecksum(data, size - 8);
    for (int i = 0; i < 8; ++i) checksum *= kLiftCacheFnvPrime;
    if (checksum != stored) return false;
    return true;
}

Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc) {
    return LiftRdna2ToDxil(program, out_dxbc, LiftOptions{});
}

Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options) {
    return LiftRdna2ToDxil(program, out_dxbc, options, nullptr);
}

Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options,
    LiftReport* report) {
    // Issue #403: the per-shader compiler state is local to this call, and the
    // caller-visible output and report are cleared on entry and again on any
    // failed translation.  A worker that reuses its result buffer or report
    // across shaders therefore never inherits the previous shader's state
    // when the next one is refused.
    struct LiftResetGuard {
        std::vector<uint8_t>& out;
        LiftReport* report;
        bool ok = false;
        ~LiftResetGuard() {
            if (!ok) {
                out.clear();
                if (report != nullptr) *report = LiftReport{};
            }
        }
    };
    LiftResetGuard reset_guard{out_dxbc, report, false};
    out_dxbc.clear();
    if (report != nullptr) *report = LiftReport{};

    // The wave the emitted DXIL declares, and whether a 64-lane program is
    // emulated on 32-lane host waves.  The emulation splits every guest wave in
    // two: guest lanes 0-31 are one host wave and 32-63 the other, so a
    // thread's half follows from its place in its group and its guest lane is
    // its host lane plus 32 for the upper half.  That needs a group holding
    // whole 64-lane waves and a stage whose threads have a group-wide index.
    //
    // Stage F5 adds the paired mapping to the same wave size: one host wave per
    // guest wave, each thread executing the two guest lanes 32 apart, so a
    // cross-half read has both halves' values in the thread it runs in.
    IrProgram ir;
    Status st = BuildSsaIr(
        program.code.data(),
        program.code.size(),
        program.wave64,
        program.vgprs,
        ir,
        program.sgprs);
    if (!st.ok()) return st;

    // Issue #1008: with the class B switch armed, a 64-lane compute program
    // whose halves are independent (no cross-half operation, no LDS use and no
    // scalar write) runs as two native 32-lane waves instead of the paired
    // mapping.  A program that uses any of the three keeps the pairing the
    // caller selected so the cascade can fall back to paired Wave64.
    blackwall::gpu::ComputeWavePlan compute_wave_plan{};
    bool compute_wave_plan_selected = false;
    if (program.wave64 && options.host_wave_size == 32u &&
        program.stage == HwStage::Cs &&
        blackwall::gpu::ComputeWavePlanSplitEnabled()) {
        compute_wave_plan = blackwall::gpu::AnalyzeComputeWavePlan(ir, true);
        compute_wave_plan_selected = compute_wave_plan.UniformSplit();
    }

    const uint8_t guest_wave = program.wave64 ? 64u : 32u;
    uint8_t host_wave = guest_wave;
    bool emulate_wave64 = false;
    bool paired_wave64 = false;
    const Wave64Pairing effective_pairing =
        compute_wave_plan_selected ? Wave64Pairing::kSplit : options.wave64_pairing;
    if (options.host_wave_size != 0 && options.host_wave_size != guest_wave) {
        if (options.host_wave_size != 32u || !program.wave64) {
            return Status::Error(
                StatusCode::UnsupportedFormat,
                "only a 64-lane program on 32-lane host waves is emulated");
        }
        if (program.stage != HwStage::Cs && program.stage != HwStage::Ms) {
            return Status::Error(
                StatusCode::UnsupportedFormat,
                "a wave64 program of this stage has no group-wide thread index to take its half from");
        }
        const uint64_t group_threads = static_cast<uint64_t>(program.threads[0]) *
                                       static_cast<uint64_t>(program.threads[1]) *
                                       static_cast<uint64_t>(program.threads[2]);
        if (group_threads % kWave64Lanes != 0u) {
            return Status::Error(
                StatusCode::UnsupportedFormat,
                "a thread group that does not hold whole 64-lane waves cannot place both halves");
        }
        if (effective_pairing == Wave64Pairing::kPaired) {
            // A paired thread runs two guest lanes of the same guest wave, so
            // the group has to be one row of whole 32-thread host waves: the
            // flat thread index is what pairs the lanes, and a second or third
            // dimension would break the arithmetic that recovers the guest's
            // flat id from the host's.
            if (program.stage != HwStage::Cs) {
                return Status::Error(
                    StatusCode::UnsupportedFormat,
                    "a paired wave64 program is a compute program: no other stage pairs whole waves");
            }
            if (program.threads[1] != 1u || program.threads[2] != 1u ||
                program.threads[0] % kWave32Lanes != 0u) {
                return Status::Error(
                    StatusCode::UnsupportedFormat,
                    "a paired wave64 program needs one row of whole 32-thread host waves in its group");
            }
            paired_wave64 = true;
        }
        emulate_wave64 = true;
        host_wave = 32u;
    }

    // The thread group the emitted module declares, which is also the group a
    // caller has to dispatch.  A paired thread runs two guest lanes of one
    // guest wave, so the host's group holds one thread per pair; every other
    // mapping dispatches the guest's own group.
    std::array<uint32_t, 3> host_threads = program.threads;
    if (paired_wave64) host_threads[0] = program.threads[0] / 2u;

    // An amplification program's payload is a whole number of dwords: a size
    // the console's container could not have declared is refused here rather
    // than emitted as a module a validator would reject.
    if (program.stage == HwStage::As) {
        if (program.as_payload_bytes % 4u != 0u) {
            return Status::Error(
                StatusCode::UnsupportedFormat,
                "an amplification payload is a whole number of dwords");
        }
        if (program.as_payload_bytes > 4096u) {
            return Status::Error(StatusCode::UnsupportedFormat,
                                 "an amplification payload past 4096 bytes has no lowering");
        }
    }

    // Issue #840: a join tail inside a natural loop that a branch enters from
    // the side is copied once per entry arm before the structuring runs, so
    // every arm owns its own tail rather than sharing one merged tail.
    (void)DuplicateSideEnteredLoopTails(ir);

    // The structuring comes before any lowering: it names the order the blocks
    // are emitted in and refuses a graph the lowering could not follow, so a
    // caller sees a stated reason instead of a module the validator rejects.
    ControlFlow control_flow;
    st = AnalyzeControlFlow(ir, control_flow);
    if (!st.ok()) return st;

    // Issue #995: with the opt-in gate armed, derive every inline BVH traversal
    // site from the CFG and SSA dataflow and check its structural invariants
    // before any RayQuery substitution.  A refused site falls back to zeroed
    // destinations and its named reason is recorded in the lift report.
    std::map<std::pair<size_t, size_t>, std::pair<RtTraversalRefusal, std::string>>
        ray_query_site_results;
    if (options.ray_query_site_gate) {
        std::vector<RtTraversalSite> sites;
        st = DeriveRtTraversalSites(ir, control_flow, sites);
        if (!st.ok()) return st;
        RtTraversalChecker checker(ir, control_flow);
        for (const RtTraversalSite& site : sites) {
            std::string detail;
            const RtTraversalRefusal reason = checker.Check(site, &detail);
            ray_query_site_results[{site.intersect_block, site.intersect_inst}] = {reason, detail};
        }
    }

    // F4: the waterfall loops of the program, recognized on the same control
    // flow the structuring names and lifted as SM 6.6 non-uniform heap
    // indexing.  A graphics program keeps its shader model (below 6.6) and its
    // bindings, so it recognizes nothing.
    WaterfallReport waterfall;
    if (program.stage == HwStage::Cs) {
        st = RecognizeWaterfallLoops(ir, control_flow, waterfall);
        if (!st.ok()) return st;
    }

    // Stage F45: the program's lane-predicate masks as canonical boolean
    // functions, and the loops it wrote as whole-wave reductions.  Both are
    // decided on the IR before a block is lowered, so a mask test the table
    // proves and a reduction the recovery names are decisions the emission
    // simply follows.  Neither depends on the wave model the program is being
    // lowered for; whether a recovery is applied does, and that is decided where
    // the loop's header is emitted.
    MaskStructurisation masks;
    // Issue #945: the class B switch arms the bounded newest-at-root mask walk
    // with the historical-order fallback.  With the switch off the walk is the
    // unbounded historical-order one it always was.
    MaskStructurisationOptions mask_options;
    if (MaskBddNewestAtRootEnabled()) {
        mask_options.term_order = MaskTermOrder::kNewestAtRoot;
        mask_options.limits.max_nodes = kMaskBddNodeCap;
        mask_options.limits.max_apply_steps = kMaskBddApplyStepCap;
        mask_options.limits.max_cache_entries = kMaskBddCacheEntryCap;
        mask_options.fallback_on_overflow = true;
    }
    st = StructuriseMasks(ir, control_flow, masks, mask_options);
    if (!st.ok()) return st;
    WaveReductionReport wave_reductions;
    st = RecoverWaveReductions(ir, control_flow, masks, wave_reductions);
    if (!st.ok()) return st;
    LaneIndependenceReport lane_independence;
    st = AnalyzeLaneIndependence(ir, control_flow, lane_independence);
    if (!st.ok()) return st;

    // Issue #1157: a bounded loop whose exit test is a wave reduction.  The
    // pattern is a pixel program's natural loop that leaves on a lane-mask test
    // (`s_cbranch_vccz`/`s_cbranch_vccnz`) whose compare the loop body feeds
    // from a cross-lane read.  A pixel program runs quad helper lanes outside
    // the active mask, and folding those lanes into the wave reduction either
    // decides the exit for the active lanes or leaves the helper lanes no exit
    // of their own.  The branch lowering emits the helper-lane-private
    // reduction for each block named here: the active lanes take the wave
    // reduction and lanes outside the active mask test their own value through
    // the idempotent reduction of a single lane.  Only a program one host wave
    // runs as one guest wave is lowered here; an emulated wave64 keeps the loop
    // it wrote.
    std::vector<size_t> helper_lane_exit_blocks;
    if (program.stage == HwStage::Ps && !emulate_wave64) {
        for (const LoopRegion& loop : control_flow.loops) {
            if (loop.header == kNoBlock || loop.header >= ir.blocks.size()) continue;
            // Quad helper lanes exist only where the loop is not entered with the
            // whole wave active: a full-wave loop is the recovery's shape and
            // keeps the lowering it had.
            if (masks.StateOf(loop.header) == MaskState::kFull) continue;
            bool cross_lane = false;
            bool compares_to_mask = false;
            for (size_t b : loop.blocks) {
                if (b >= ir.blocks.size()) continue;
                for (const IrInst& inst : ir.blocks[b].insts) {
                    const std::string_view name = inst.machine.name
                                                      ? std::string_view(inst.machine.name)
                                                      : std::string_view{};
                    if (name == "v_readlane_b32" || name == "v_readfirstlane_b32") {
                        cross_lane = true;
                    }
                    if (name.rfind("v_cmp_", 0) == 0) {
                        for (const auto& [reg, ssa_val] : inst.writes) {
                            (void)ssa_val;
                            if (reg.kind == Reg::Kind::S && reg.index == kOperandVcc) {
                                compares_to_mask = true;
                            }
                        }
                    }
                }
            }
            if (!cross_lane || !compares_to_mask) continue;
            for (size_t b : loop.blocks) {
                if (b >= ir.blocks.size()) continue;
                const IrBlock& block = ir.blocks[b];
                if (block.exit.kind != Exit::Kind::Branch || block.insts.empty()) continue;
                const bool leaves_taken = !loop.Contains(block.exit.taken);
                const bool leaves_not_taken = !loop.Contains(block.exit.not_taken);
                if (!leaves_taken && !leaves_not_taken) continue;
                const std::string_view nm = block.insts.back().machine.name
                                                ? std::string_view(block.insts.back().machine.name)
                                                : std::string_view{};
                if (nm != "s_cbranch_vccz" && nm != "s_cbranch_vccnz") continue;
                helper_lane_exit_blocks.push_back(b);
            }
        }
        std::sort(helper_lane_exit_blocks.begin(), helper_lane_exit_blocks.end());
        helper_lane_exit_blocks.erase(
            std::unique(helper_lane_exit_blocks.begin(), helper_lane_exit_blocks.end()),
            helper_lane_exit_blocks.end());
    }

    // Stage F23: what the program's own FSSM root layout and used-resource
    // table say about the descriptors it names.  The resolution follows the
    // operands through the same IR the lowering walks, so the handles the
    // module makes carry the console's register space, range, kind and shape
    // instead of the register-quadratic guess of the stages before this one.
    ResourceBindings resource_plan;
    if (!program.layout.empty() || !program.used.empty() || program.layout_declared) {
        st = LiftResourceBindings(program, ir, resource_plan);
        if (!st.ok()) return st;
    }
    const bool metadata_driven = resource_plan.metadata_driven;

    // Issue #644: the RDNA 2 driver hazard gates this lift runs, one flag per
    // gate. Every one of them is off unless `LiftOptions::hazard_gates` names
    // it; the count-test fold also needs the AMD device class bit, so it can
    // never fire on another vendor's class. The counters are what `LiftReport`
    // and the process-wide hazard counter table report.
    const bool hazard_discards =
        (options.hazard_gates & static_cast<uint32_t>(HazardGate::kDiscardExitBlock)) != 0u;
    const bool hazard_count_fold = HazardCountTestFoldEnabled(options);
    const bool hazard_read_mask =
        (options.hazard_gates & static_cast<uint32_t>(HazardGate::kWaveReadMask)) != 0u;
    uint32_t pixel_discard_exits = 0;
    uint32_t count_test_edges_folded = 0;
    uint32_t wave_lane_reads_masked = 0;
    // Issue #993: the opt-in DXIL register-pressure and wave-uniform pass counters.
    dxil::RegisterPressureReport reg_pressure{};
    // Issue #1075: the opt-in DXIL store-provenance and finite legacy-multiply
    // pass reports.
    blackwall::gpu::DxilStoreProvenanceReport store_provenance{};
    blackwall::gpu::DxilFiniteLegacyMulReport finite_legacy_mul{};
    // Issue #1008: software-lowered BVH traversal count and whether the host
    // path is unavailable or disabled for this lift.  Read once per lift.
    uint32_t ray_nodes_lowered = 0;
    const bool software_ray_nodes =
        blackwall::gpu::RayNodes::UsesSoftwareLowering(
            options.host_ray_query_available,
            blackwall::gpu::BvhSoftwareRayNodesEnabled());

    dxil::BitcodeModule mod;
    const dxil::Ty void_t = mod.Void();
    const dxil::Ty i1_t = mod.Int(1);
    const dxil::Ty i8_t = mod.Int(8);
    const dxil::Ty i32_t = mod.Int(32);
    const dxil::Ty f32_t = mod.Float();
    // Stage F26: a DXR shader library.  Its module states `lib` at shader model
    // 6.6, has no pipeline signature of its own, and carries one export whose
    // kind it declares instead.
    const bool is_library = program.stage == HwStage::Library;
    // Stage F26/F59: a DXR shader library's export carries the parameters the
    // validator requires of its kind.  dxil.dll derives an export's signature
    // from the function type `dx.entryPoints` names: a miss, any-hit or
    // closest-hit export is handed a pointer to the ray payload aggregate, and
    // the two hit kinds a pointer to the intersection attributes beside it, so
    // an entry that carries none is refused by name ("missing required payload
    // parameter").  dxc writes the same shape: `%struct.Payload*` parameters
    // on the function, with `dx.typeAnnotations` stating what the aggregates
    // hold.  The console program's code names neither aggregate, so this lift
    // states its own: a payload of `f32` fields sized exactly to the bytes the
    // program declares, named `struct.Payload` and `struct.Attributes`.  A
    // payload-carrying export with a zero-byte payload has no parameter the
    // validator accepts, and a payload or attribute size that is not a whole
    // number of dwords is not a size DXR states, so both are refused with the
    // reason rather than emitted.
    const bool export_takes_payload =
        is_library && DxrExportTakesPayload(program.dxr_export_kind);
    const bool export_takes_attributes =
        is_library && DxrExportTakesAttributes(program.dxr_export_kind);
    if (export_takes_payload && program.dxr_payload_bytes == 0u) {
        return Status::Error(
            StatusCode::UnsupportedFormat,
            "a DXR export of this kind is handed a ray payload, and a zero-byte "
            "payload has no parameter dxil.dll accepts");
    }
    if (export_takes_attributes && program.dxr_attribute_bytes == 0u) {
        return Status::Error(
            StatusCode::UnsupportedFormat,
            "a DXR export of this kind is handed intersection attributes, and a "
            "zero-byte attribute aggregate has no parameter dxil.dll accepts");
    }
    if (is_library && program.dxr_payload_bytes % 4u != 0u) {
        return Status::Error(
            StatusCode::UnsupportedFormat,
            "a DXR ray payload is a whole number of dwords, and the program "
            "declares one that is not");
    }
    if (is_library && program.dxr_attribute_bytes % 4u != 0u) {
        return Status::Error(
            StatusCode::UnsupportedFormat,
            "a DXR intersection attribute aggregate is a whole number of dwords, "
            "and the program declares one that is not");
    }
    // The aggregates the export is handed, sized to the declared bytes: whole
    // dwords as `f32` fields (the validator reads no type out of them, only the
    // layout `dx.typeAnnotations` states), which keeps the struct's size the
    // one the program declares.
    auto sized_struct = [&](const char* name, uint32_t bytes) -> dxil::Ty {
        std::vector<dxil::Ty> fields;
        fields.reserve(bytes / 4u);
        for (uint32_t d = 0; d < bytes / 4u; ++d) fields.push_back(mod.Float());
        return mod.NamedStruct(name, std::move(fields));
    };
    const dxil::Ty payload_ty = export_takes_payload
                                    ? sized_struct("struct.Payload", program.dxr_payload_bytes)
                                    : dxil::Ty{};
    const dxil::Ty attr_ty = export_takes_attributes
                                 ? sized_struct("struct.Attributes", program.dxr_attribute_bytes)
                                 : dxil::Ty{};
    std::vector<dxil::Ty> entry_params;
    if (export_takes_payload) entry_params.push_back(mod.Ptr(payload_ty));
    if (export_takes_attributes) entry_params.push_back(mod.Ptr(attr_ty));
    const dxil::Ty entry_ty = mod.FuncTy(void_t, entry_params);
    (void)mod.Ptr(entry_ty);
    const dxil::V main_fn = mod.Function(
        is_library && !program.dxr_export_name.empty() ? program.dxr_export_name
                                                      : std::string("main"),
        entry_ty, dxil::Attr::NoUnwind, true);
    // A hull entry names a patch constant function, and a module's function
    // bodies are written in the order its functions are declared, so this one is
    // declared here - before the intrinsics the lowering declares lazily - and
    // its body is filled in once the lowering has run (issue #96).
    const dxil::V patch_constant_fn =
        program.stage == HwStage::Hs
            ? mod.Function("PatchConstants", mod.FuncTy(void_t, {}), dxil::Attr::NoUnwind, true)
            : dxil::V{};

    const dxil::Ty store_out_f32_ty = mod.FuncTy(void_t, {i32_t, i32_t, i32_t, i8_t, f32_t});
    (void)mod.Ptr(store_out_f32_ty);

    // External function types (declared lazily only when actually used).
    const dxil::Ty handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
    const dxil::Ty res_ret_i32_ty = mod.NamedStruct("dx.types.ResRet.i32", {i32_t, i32_t, i32_t, i32_t, i32_t});
    const dxil::Ty res_ret_f32_ty = mod.NamedStruct("dx.types.ResRet.f32", {f32_t, f32_t, f32_t, f32_t, i32_t});
    const dxil::Ty create_handle_ty = mod.FuncTy(handle_ty, {i32_t, i8_t, i32_t, i32_t, i1_t});
    // A descriptor taken straight out of a heap shader model 6.6 lets a shader
    // index: dx.op.createHandleFromHeap(op, index, samplerHeap,
    // nonUniformIndex).  `samplerHeap` chooses SamplerDescriptorHeap over
    // ResourceDescriptorHeap, and `nonUniformIndex` states that the index may
    // differ from lane to lane — which is what a waterfall loop's peeled index
    // becomes once the loop is collapsed.
    const dxil::Ty create_handle_from_heap_ty =
        mod.FuncTy(handle_ty, {i32_t, i32_t, i1_t, i1_t});
    const dxil::Ty raw_buf_load_ty = mod.FuncTy(res_ret_i32_ty, {i32_t, handle_ty, i32_t, i32_t, i8_t, i32_t});
    const dxil::Ty raw_buf_store_ty = mod.FuncTy(
        void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i8_t, i32_t});
    const dxil::Ty tex_load_ty = mod.FuncTy(
        res_ret_f32_ty, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t});
    // A constant buffer row: dx.op.cbufferLoadLegacy.i32(op, cbuffer, row).
    const dxil::Ty cbuf_ret_i32_ty = mod.NamedStruct("dx.types.CBufRet.i32", {i32_t, i32_t, i32_t, i32_t});
    const dxil::Ty cbuf_load_ty = mod.FuncTy(cbuf_ret_i32_ty, {i32_t, handle_ty, i32_t});
    // A binding's range: dx.types.ResBind {lowerBound, size, space, class}, and
    // dx.op.createHandleFromBinding(op, range, index, nonUniformIndex).
    const dxil::Ty res_bind_ty = mod.NamedStruct("dx.types.ResBind", {i32_t, i32_t, i32_t, i8_t});
    const dxil::Ty create_handle_from_binding_ty =
        mod.FuncTy(handle_ty, {i32_t, res_bind_ty, i32_t, i1_t});
    // What a handle is, which a shader model 6.6 module states with
    // dx.op.annotateHandle: dx.types.ResourceProperties {kind and flags, shape}.
    const dxil::Ty res_props_ty = mod.NamedStruct("dx.types.ResourceProperties", {i32_t, i32_t});
    const dxil::Ty annotate_handle_ty = mod.FuncTy(handle_ty, {i32_t, handle_ty, res_props_ty});
    // DXIL's packed signed-byte dot: dx.op.dot4AddPacked.i32(acc, a, b).
    const dxil::Ty dot4_i8_ty = mod.FuncTy(i32_t, {i32_t, i32_t, i32_t, i32_t});
    // dx.op.loadInput.f32(op, inputID, rowIndex, colIndex).
    const dxil::Ty load_input_ty = mod.FuncTy(f32_t, {i32_t, i32_t, i32_t, i8_t, i32_t});
    // The integer form, which a system-value input such as SV_VertexID takes.
    const dxil::Ty load_input_i32_ty = mod.FuncTy(i32_t, {i32_t, i32_t, i32_t, i8_t, i32_t});
    const dxil::Ty rq_alloc_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const dxil::Ty rq_trace_ty = mod.FuncTy(
        void_t,
        {i32_t, i32_t, handle_ty, i32_t, i32_t, f32_t, f32_t, f32_t, f32_t, f32_t, f32_t, f32_t, f32_t});
    const dxil::Ty rq_proceed_ty = mod.FuncTy(i1_t, {i32_t, i32_t});
    // Stage F26: the candidate commit and the committed-state getters.  DXIL
    // names the committed scalar and vector state with the same two intrinsics
    // dxc emits - `dx.op.rayQuery_StateScalar.i32`/`.f32` and
    // `dx.op.rayQuery_StateVector.f32` with the component index third - and the
    // opcode argument is the state's own number (182 commits the non-opaque
    // triangle hit, 184 is `CommittedStatus`, 194 is
    // `CommittedTriangleBarycentrics`, 200 is `CommittedRayT`).
    const dxil::Ty rq_commit_ty = mod.FuncTy(void_t, {i32_t, i32_t});
    const dxil::Ty rq_status_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const dxil::Ty rq_rayt_ty = mod.FuncTy(f32_t, {i32_t, i32_t});
    const dxil::Ty rq_state_vec_ty = mod.FuncTy(f32_t, {i32_t, i32_t, i8_t});
    const dxil::Ty f64_t = mod.Double();
    const dxil::Ty unary_f32_ty = mod.FuncTy(f32_t, {i32_t, f32_t});
    const dxil::Ty binary_f32_ty = mod.FuncTy(f32_t, {i32_t, f32_t, f32_t});
    const dxil::Ty unary_bits_i32_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const dxil::Ty legacy_f32_to_f16_ty = mod.FuncTy(i32_t, {i32_t, f32_t});
    const dxil::Ty legacy_f16_to_f32_ty = mod.FuncTy(f32_t, {i32_t, i32_t});
    // Batch 1F: a fused multiply-add in floats, the group's twice-paired
    // 16-bit results, and a mesh program's counts and outputs.
    const dxil::Ty tertiary_f32_ty = mod.FuncTy(f32_t, {i32_t, f32_t, f32_t, f32_t});
    // dx.op.flattenedThreadIdInGroup.i32().
    const dxil::Ty flat_thread_ty = mod.FuncTy(i32_t, {i32_t});
    // dx.op.setMeshOutputCounts(i32, i32).
    const dxil::Ty set_counts_ty = mod.FuncTy(void_t, {i32_t, i32_t, i32_t});
    // dx.op.emitIndices(i32 index, i32, i32, i32).
    const dxil::Ty emit_indices_ty = mod.FuncTy(void_t, {i32_t, i32_t, i32_t, i32_t, i32_t});
    // dx.op.storeVertexOutput.f32(i32 row, i32 colIndex, i8 col, f32 value, i32 thread).
    const dxil::Ty store_vertex_out_ty =
        mod.FuncTy(void_t, {i32_t, i32_t, i32_t, i8_t, f32_t, i32_t});
    const dxil::Ty store_primitive_out_ty =
        mod.FuncTy(void_t, {i32_t, i32_t, i32_t, i8_t, f32_t, i32_t});
    // The amplification stage (stage F6) is a group-wide program that
    // dispatches mesh work with a payload instead of writing an output of its
    // own: it has no signature, and the two things it names are the dispatch
    // counts and the payload size of the console's container.
    //
    // DXIL's `dx.op.dispatchMesh` takes a pointer to a struct of the payload's
    // dwords (the name of the intrinsic carries that type, which is why it is
    // one named struct), and the entry properties declare the byte size the
    // validator compares it against.
    const bool is_amplification = program.stage == HwStage::As;
    const uint32_t as_payload_dwords = is_amplification ? program.as_payload_bytes / 4u : 0u;
    const dxil::Ty as_payload_ty =
        mod.NamedStruct("Payload", std::vector<dxil::Ty>(as_payload_dwords, i32_t));
    const dxil::Ty dispatch_mesh_ty =
        mod.FuncTy(void_t, {i32_t, i32_t, i32_t, i32_t, mod.Ptr(as_payload_ty)});
    dxil::V as_payload_ptr{};
    const dxil::Ty barrier_ty = mod.FuncTy(void_t, {i32_t, i32_t});
    const dxil::Ty wave_lane_idx_ty = mod.FuncTy(i32_t, {i32_t});
    // dx.op.discard(i1): ends this lane's pixel shader invocation (stage F25).
    const dxil::Ty discard_ty = mod.FuncTy(void_t, {i32_t, i1_t});
    const dxil::Ty wave_read_first_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    // Stage F45: the whole-wave reductions a console program writes as loops.
    // dx.op.waveActiveOp.{i32,f32}(opcode, value, kind, sign) reduces the value
    // across the wave, dx.op.waveActiveBit.i32(opcode, value, kind) is the bit
    // family (and, or, xor) of the same statement, and dx.op.wavePrefixOp is the
    // scan.  `kind` and `sign` are the DXIL enumerations: Sum 0, Product 1,
    // Min 2, Max 3; And 0, Or 1, Xor 2; Signed 0, Unsigned 1.
    const dxil::Ty wave_active_op_ty = mod.FuncTy(i32_t, {i32_t, i32_t, i8_t, i8_t});
    const dxil::Ty wave_active_op_f32_ty = mod.FuncTy(f32_t, {i32_t, f32_t, i8_t, i8_t});
    const dxil::Ty wave_active_bit_ty = mod.FuncTy(i32_t, {i32_t, i32_t, i8_t});
    const dxil::Ty wave_read_at_ty = mod.FuncTy(i32_t, {i32_t, i32_t, i32_t});
    // dx.op.waveActiveBallot(i1) -> the wave's active lanes as four dwords,
    // which is what says whether a lane a modifier names may be read at all.
    const dxil::Ty fouri32_ty = mod.NamedStruct("dx.types.fouri32", {i32_t, i32_t, i32_t, i32_t});
    const dxil::Ty wave_ballot_ty = mod.FuncTy(fouri32_ty, {i32_t, i1_t});

    // Batch 1E: buffer, image and global memory.
    const dxil::Ty dims_ty = mod.NamedStruct("dx.types.Dimensions", {i32_t, i32_t, i32_t, i32_t});
    // dx.op.atomicBinOp.i32(handle, op, offset0, offset1, offset2, value).
    const dxil::Ty atomic_binop_ty = mod.FuncTy(
        i32_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t});
    // dx.op.atomicCompareExchange.i32(handle, offset0, offset1, offset2, comparand, value).
    const dxil::Ty atomic_cmpxchg_ty = mod.FuncTy(
        i32_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t});
    // dx.op.bufferLoad.i32(handle, index, out-of-range).
    const dxil::Ty buffer_load_ty = mod.FuncTy(res_ret_i32_ty, {i32_t, handle_ty, i32_t, i32_t});
    // dx.op.bufferStore.i32(handle, index, v0..v3).
    const dxil::Ty buffer_store_ty = mod.FuncTy(
        void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t});
    // dx.op.textureStore.f32(texture, coord0..2, val0..3, mask).
    const dxil::Ty tex_store_f32_ty = mod.FuncTy(
        void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, f32_t, f32_t, f32_t, f32_t, i8_t});
    // dx.op.textureStore.i32(texture, coord0..2, val0..3, mask).
    const dxil::Ty tex_store_i32_ty = mod.FuncTy(
        void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i8_t});
    // The DXIL sample intrinsics, as dxil.dll declares them: the SM6 names
    // (`dx.op.textureSample.f32` and its Level, Bias, Grad and Cmp forms) with
    // the texture first and the sampler second, four coordinates and four
    // texel offsets, and the clamp (or the level, the bias, the four
    // gradients or the comparison value) before the array index.
    using ty_list = std::vector<dxil::Ty>;
    const ty_list sample_head = {i32_t, handle_ty, handle_ty, f32_t, f32_t, f32_t, f32_t,
                                 i32_t, i32_t,  i32_t};
    auto sample_ty = [&](const ty_list& tail) -> dxil::Ty {
        ty_list all = sample_head;
        all.insert(all.end(), tail.begin(), tail.end());
        return mod.FuncTy(res_ret_f32_ty, all);
    };
    // dx.op.textureSample.f32 (offset0..2, clamp).
    const dxil::Ty tex_sample_ty = sample_ty({f32_t});
    // dx.op.textureSampleLevel.f32 (lod in place of the clamp).
    const dxil::Ty tex_sample_level_ty = sample_ty({f32_t});
    // dx.op.textureSampleBias.f32 (bias, then the clamp).
    const dxil::Ty tex_sample_bias_ty = sample_ty({f32_t, f32_t});
    // dx.op.textureSampleGrad.f32 (ddx0..2, ddy0..2, then the clamp).
    const dxil::Ty tex_sample_grad_ty = sample_ty({f32_t, f32_t, f32_t, f32_t, f32_t, f32_t, f32_t});
    // dx.op.textureSampleCmp.f32 (the reference value and the clamp).
    const dxil::Ty tex_sample_cmp_ty = sample_ty({f32_t, f32_t});
    // dx.op.textureSampleCmpLevelZero.f32 (the reference value, no clamp).
    const dxil::Ty tex_sample_cmp_lz_ty = sample_ty({f32_t});
    // dx.op.textureGather.f32(texture, sampler, coord0..3, offset0, offset1,
    // component) - the gather is a sample-class op: dxil.dll's TextureGather
    // table (opcode 73) takes the texture handle AND the sampler handle, the
    // way the sibling sample ops above do and the way the reference lowerings
    // emit it (larp-amd lower.rs builds `args = vec![h, sh]` and xsemu
    // images.rs `base = [handle, handle, f32 x4, i32 x3]`). i316 first shipped
    // this as a nine-parameter form with one handle, and dxil.dll refused
    // every module that named it with the same
    // "'dx.op.textureGather.f32' is not a DXILOpFunction for DXILOpcode
    // 'TextureGather'" the fourteen-parameter form drew; measured against
    // dxil.dll directly (a lifted image_gather4_lz program validates at this
    // form and is refused at the nine-parameter one).
    const dxil::Ty tex_gather_ty = mod.FuncTy(
        res_ret_f32_ty,
        {i32_t, handle_ty, handle_ty, f32_t, f32_t, f32_t, f32_t, i32_t, i32_t, i32_t});
    // dx.op.getDimensions(texture, mip).
    const dxil::Ty get_dims_ty = mod.FuncTy(dims_ty, {i32_t, handle_ty, i32_t});
    // dx.op.calculateLOD.f32(texture, sampler, coord0..2, clamped).
    const dxil::Ty calc_lod_ty = mod.FuncTy(
        f32_t, {i32_t, handle_ty, handle_ty, f32_t, f32_t, f32_t, i1_t});

    // Track which external functions are actually used so we only declare
    // those referenced by the shader (the DXIL validator rejects unused externals).
    bool use_store_out_f32 = false;
    bool use_cbuf_load = false;
    bool use_load_input = false;
    bool use_load_input_i32 = false;
    bool use_create_handle = false;
    bool use_create_handle_from_binding = false;
    bool use_create_handle_from_heap = false;
    bool use_annotate_handle = false;
    // F4: which of the two descriptor heaps a collapsed waterfall loop
    // indexes, which the module's flags and the container's SFI0 bits state.
    bool use_resource_heap = false;
    bool use_sampler_heap = false;
    bool use_dot4_i8 = false;
    bool use_raw_buf_load = false;
    bool use_raw_buf_store = false;
    bool use_tex_load = false;
    bool use_ray_query = false;
    // Stage F26: the one ray query object a program's traversals share, and what
    // the lift found about them - how many `image_bvh_intersect_ray`
    // instructions it lowered and how many of those the console program iterated
    // in a loop of its own.
    std::optional<dxil::V> ray_query_handle;
    uint32_t ray_query_traversals = 0;
    uint32_t ray_query_console_loops = 0;
    uint32_t ray_query_site_refusals = 0;
    std::string ray_query_site_refusal_reason;
    bool use_unary_f32 = false;
    bool use_binary_f32 = false;
    bool use_unary_bits = false;
    bool use_legacy_f32_to_f16 = false;
    bool use_legacy_f16_to_f32 = false;
    bool use_tertiary_f32 = false;
    bool use_flat_thread = false;
    bool use_set_counts = false;
    bool use_emit_indices = false;
    bool use_dispatch_mesh = false;
    bool use_store_vertex_out = false;
    bool use_store_primitive_out = false;
    bool use_barrier = false;
    bool use_wave_lane_idx = false;
    bool use_discard = false;
    bool use_wave_read_first = false;
    bool use_wave_read_at = false;
    bool use_wave_ballot = false;
    bool use_wave_active_op = false;
    bool use_wave_active_op_f32 = false;
    bool use_wave_active_bit = false;
    bool use_output_cp_id = false;
    bool use_store_patch_constant = false;
    bool use_lds = false;
    bool use_int64 = false;
    bool use_doubles = false;
    // The register-file state `s_setreg_b32`/`s_setreg_imm32_b32` write and
    // `s_getreg_b32` reads, one entry per hardware register the form's own id
    // names.  A form that was never set reads as zero.  The table is the
    // lowering's, so a set made along one arm of a branch is not merged back
    // at the join: the console's own register file is program-wide state this
    // SSA lowering does not carry across blocks, which the tracker states.
    std::map<uint32_t, dxil::V> hw_registers;
    bool use_atomic_binop = false;
    bool use_atomic_cmpxchg = false;
    bool use_buffer_load = false;
    bool use_buffer_store = false;
    bool use_tex_store_f32 = false;
    bool use_tex_store_i32 = false;
    bool use_tex_sample = false;
    bool use_tex_sample_level = false;
    bool use_tex_sample_bias = false;
    bool use_tex_sample_grad = false;
    bool use_tex_sample_cmp = false;
    bool use_tex_sample_cmp_lz = false;
    bool use_tex_gather = false;
    bool use_get_dims = false;
    bool use_calc_lod = false;
    dxil::V store_out_f32_fn{};
    dxil::V cbuf_load_fn{};
    dxil::V load_input_fn{};
    dxil::V load_input_i32_fn{};
    dxil::V create_handle_fn{};
    dxil::V create_handle_from_binding_fn{};
    dxil::V create_handle_from_heap_fn{};
    dxil::V annotate_handle_fn{};
    dxil::V dot4_i8_fn{};
    dxil::V raw_buf_load_fn{};
    dxil::V raw_buf_store_fn{};
    dxil::V tex_load_fn{};
    dxil::V rq_alloc_fn{};
    dxil::V rq_trace_fn{};
    dxil::V rq_proceed_fn{};
    dxil::V rq_status_fn{};
    dxil::V rq_rayt_fn{};
    dxil::V rq_commit_fn{};
    dxil::V rq_state_vec_fn{};
    dxil::V unary_f32_fn{};
    dxil::V binary_f32_fn{};
    dxil::V unary_bits_fn{};
    dxil::V legacy_f32_to_f16_fn{};
    dxil::V legacy_f16_to_f32_fn{};
    dxil::V tertiary_f32_fn{};
    dxil::V flat_thread_fn{};
    dxil::V set_counts_fn{};
    dxil::V emit_indices_fn{};
    dxil::V dispatch_mesh_fn{};
    dxil::V store_vertex_out_fn{};
    dxil::V store_primitive_out_fn{};
    // Issue #96: the output control point a hull invocation writes, and the
    // patch constants its patch constant function writes.
    dxil::V output_cp_id_fn{};
    dxil::V store_patch_constant_fn{};
    dxil::V barrier_fn{};
    dxil::V wave_lane_idx_fn{};
    dxil::V discard_fn{};
    dxil::V wave_read_first_fn{};
    dxil::V wave_read_at_fn{};
    dxil::V wave_ballot_fn{};
    dxil::V wave_active_op_fn{};
    dxil::V wave_active_op_f32_fn{};
    dxil::V wave_active_bit_fn{};
    dxil::V lds_global{};
    dxil::V atomic_binop_fn{};
    dxil::V atomic_cmpxchg_fn{};
    dxil::V buffer_load_fn{};
    dxil::V buffer_store_fn{};
    dxil::V tex_store_f32_fn{};
    dxil::V tex_store_i32_fn{};
    dxil::V tex_sample_fn{};
    dxil::V tex_sample_level_fn{};
    dxil::V tex_sample_bias_fn{};
    dxil::V tex_sample_grad_fn{};
    dxil::V tex_sample_cmp_fn{};
    dxil::V tex_sample_cmp_lz_fn{};
    dxil::V tex_gather_fn{};
    dxil::V get_dims_fn{};
    dxil::V calc_lod_fn{};

    auto ensure_store_out_f32 = [&]() -> dxil::V {
        if (!use_store_out_f32) {
            use_store_out_f32 = true;
            store_out_f32_fn = mod.Function(
                "dx.op.storeOutput.f32", store_out_f32_ty, dxil::Attr::NoUnwind, false);
        }
        return store_out_f32_fn;
    };
    // A hull invocation computes one output control point and says which with
    // this intrinsic, so the control points its exports write are spread over
    // the output signature's rows instead of all landing in row 0.
    auto ensure_output_cp_id = [&]() -> dxil::V {
        if (!use_output_cp_id) {
            use_output_cp_id = true;
            output_cp_id_fn = mod.Function("dx.op.outputControlPointID.i32",
                                           mod.FuncTy(i32_t, {i32_t}), dxil::Attr::ReadOnly,
                                           false);
        }
        return output_cp_id_fn;
    };
    // The patch constant function writes the patch's factors through the second
    // signature of the hull entry (`dx.op.storePatchConstant.f32`).
    auto ensure_store_patch_constant = [&]() -> dxil::V {
        if (!use_store_patch_constant) {
            use_store_patch_constant = true;
            store_patch_constant_fn = mod.Function(
                "dx.op.storePatchConstant.f32", store_out_f32_ty, dxil::Attr::NoUnwind, false);
        }
        return store_patch_constant_fn;
    };
    auto ensure_cbuf_load = [&]() -> dxil::V {
        if (!use_cbuf_load) {
            use_cbuf_load = true;
            cbuf_load_fn = mod.Function(
                "dx.op.cbufferLoadLegacy.i32", cbuf_load_ty, dxil::Attr::ReadOnly, false);
        }
        return cbuf_load_fn;
    };
    auto ensure_load_input = [&]() -> dxil::V {
        if (!use_load_input) {
            use_load_input = true;
            load_input_fn = mod.Function(
                "dx.op.loadInput.f32", load_input_ty, dxil::Attr::ReadOnly, false);
        }
        return load_input_fn;
    };
    auto ensure_load_input_i32 = [&]() -> dxil::V {
        if (!use_load_input_i32) {
            use_load_input_i32 = true;
            load_input_i32_fn = mod.Function(
                "dx.op.loadInput.i32", load_input_i32_ty, dxil::Attr::ReadOnly, false);
        }
        return load_input_i32_fn;
    };

    auto ensure_create_handle = [&]() -> dxil::V {
        if (!use_create_handle) {
            use_create_handle = true;
            create_handle_fn = mod.Function(
                "dx.op.createHandle", create_handle_ty, dxil::Attr::ReadOnly, false);
        }
        return create_handle_fn;
    };
    auto ensure_create_handle_from_binding = [&]() -> dxil::V {
        if (!use_create_handle_from_binding) {
            use_create_handle_from_binding = true;
            create_handle_from_binding_fn = mod.Function(
                "dx.op.createHandleFromBinding", create_handle_from_binding_ty,
                dxil::Attr::ReadOnly, false);
        }
        return create_handle_from_binding_fn;
    };
    // Stage F59: a library export reaches its resources the way dxc's shader
    // libraries do.  Each reached resource is a global the body loads, and the
    // handle comes from `dx.op.createHandleForLib` - the load is the use the
    // runtime data's per-export reach record is derived from, which is why the
    // module carries the globals instead of bare undef variables.
    dxil::V create_handle_for_lib_fn{};
    bool use_create_handle_for_lib = false;
    auto ensure_create_handle_for_lib = [&]() -> dxil::V {
        if (!use_create_handle_for_lib) {
            use_create_handle_for_lib = true;
            create_handle_for_lib_fn = mod.Function(
                "dx.op.createHandleForLib.dx.types.Handle",
                mod.FuncTy(handle_ty, {i32_t, handle_ty}),
                dxil::Attr::ReadOnly, false);
        }
        return create_handle_for_lib_fn;
    };
    auto ensure_create_handle_from_heap = [&]() -> dxil::V {
        if (!use_create_handle_from_heap) {
            use_create_handle_from_heap = true;
            create_handle_from_heap_fn = mod.Function(
                "dx.op.createHandleFromHeap", create_handle_from_heap_ty,
                dxil::Attr::ReadOnly, false);
        }
        return create_handle_from_heap_fn;
    };
    auto ensure_dot4_i8 = [&]() -> dxil::V {
        if (!use_dot4_i8) {
            use_dot4_i8 = true;
            dot4_i8_fn = mod.Function(
                "dx.op.dot4AddPacked.i32", dot4_i8_ty, dxil::Attr::ReadNone, false);
        }
        return dot4_i8_fn;
    };
    auto ensure_annotate_handle = [&]() -> dxil::V {
        if (!use_annotate_handle) {
            use_annotate_handle = true;
            annotate_handle_fn = mod.Function(
                "dx.op.annotateHandle", annotate_handle_ty, dxil::Attr::ReadOnly, false);
        }
        return annotate_handle_fn;
    };
    auto ensure_raw_buf_load = [&]() -> dxil::V {
        if (!use_raw_buf_load) {
            use_raw_buf_load = true;
            raw_buf_load_fn = mod.Function(
                "dx.op.rawBufferLoad.i32", raw_buf_load_ty, dxil::Attr::ReadOnly, false);
        }
        return raw_buf_load_fn;
    };
    auto ensure_raw_buf_store = [&]() -> dxil::V {
        if (!use_raw_buf_store) {
            use_raw_buf_store = true;
            raw_buf_store_fn = mod.Function(
                "dx.op.rawBufferStore.i32", raw_buf_store_ty, dxil::Attr::NoUnwind, false);
        }
        return raw_buf_store_fn;
    };
    auto ensure_tex_load = [&]() -> dxil::V {
        if (!use_tex_load) {
            use_tex_load = true;
            tex_load_fn = mod.Function(
                "dx.op.textureLoad.f32", tex_load_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_load_fn;
    };
    auto ensure_ray_query = [&]() {
        if (!use_ray_query) {
            use_ray_query = true;
            rq_alloc_fn = mod.Function(
                "dx.op.allocateRayQuery", rq_alloc_ty, dxil::Attr::NoUnwind, false);
            rq_trace_fn = mod.Function(
                "dx.op.rayQuery_TraceRayInline", rq_trace_ty, dxil::Attr::NoUnwind, false);
            rq_proceed_fn = mod.Function(
                "dx.op.rayQuery_Proceed.i1", rq_proceed_ty, dxil::Attr::NoUnwind, false);
            rq_status_fn = mod.Function(
                "dx.op.rayQuery_StateScalar.i32", rq_status_ty, dxil::Attr::ReadOnly, false);
            rq_rayt_fn = mod.Function(
                "dx.op.rayQuery_StateScalar.f32", rq_rayt_ty, dxil::Attr::ReadOnly, false);
            rq_commit_fn = mod.Function(
                "dx.op.rayQuery_CommitNonOpaqueTriangleHit", rq_commit_ty,
                dxil::Attr::NoUnwind, false);
            rq_state_vec_fn = mod.Function(
                "dx.op.rayQuery_StateVector.f32", rq_state_vec_ty, dxil::Attr::ReadOnly, false);
        }
    };
    auto ensure_unary_f32 = [&]() -> dxil::V {
        if (!use_unary_f32) {
            use_unary_f32 = true;
            unary_f32_fn = mod.Function("dx.op.unary.f32", unary_f32_ty, dxil::Attr::ReadNone, false);
        }
        return unary_f32_fn;
    };
    auto ensure_binary_f32 = [&]() -> dxil::V {
        if (!use_binary_f32) {
            use_binary_f32 = true;
            binary_f32_fn = mod.Function("dx.op.binary.f32", binary_f32_ty, dxil::Attr::ReadNone, false);
        }
        return binary_f32_fn;
    };
    auto ensure_unary_bits = [&]() -> dxil::V {
        if (!use_unary_bits) {
            use_unary_bits = true;
            unary_bits_fn = mod.Function("dx.op.unaryBits.i32", unary_bits_i32_ty, dxil::Attr::ReadNone, false);
        }
        return unary_bits_fn;
    };
    auto ensure_legacy_f32_to_f16 = [&]() -> dxil::V {
        if (!use_legacy_f32_to_f16) {
            use_legacy_f32_to_f16 = true;
            legacy_f32_to_f16_fn = mod.Function("dx.op.legacyF32ToF16", legacy_f32_to_f16_ty, dxil::Attr::ReadNone, false);
        }
        return legacy_f32_to_f16_fn;
    };
    auto ensure_legacy_f16_to_f32 = [&]() -> dxil::V {
        if (!use_legacy_f16_to_f32) {
            use_legacy_f16_to_f32 = true;
            legacy_f16_to_f32_fn = mod.Function("dx.op.legacyF16ToF32", legacy_f16_to_f32_ty, dxil::Attr::ReadNone, false);
        }
        return legacy_f16_to_f32_fn;
    };
    auto ensure_tertiary_f32 = [&]() -> dxil::V {
        if (!use_tertiary_f32) {
            use_tertiary_f32 = true;
            tertiary_f32_fn = mod.Function(
                "dx.op.tertiary.f32", tertiary_f32_ty, dxil::Attr::ReadNone, false);
        }
        return tertiary_f32_fn;
    };
    auto ensure_flat_thread = [&]() -> dxil::V {
        if (!use_flat_thread) {
            use_flat_thread = true;
            flat_thread_fn = mod.Function(
                "dx.op.flattenedThreadIdInGroup.i32", flat_thread_ty, dxil::Attr::ReadNone, false);
        }
        return flat_thread_fn;
    };
    auto ensure_set_counts = [&]() -> dxil::V {
        if (!use_set_counts) {
            use_set_counts = true;
            set_counts_fn = mod.Function(
                "dx.op.setMeshOutputCounts", set_counts_ty, dxil::Attr::NoUnwind, false);
        }
        return set_counts_fn;
    };
    auto ensure_emit_indices = [&]() -> dxil::V {
        if (!use_emit_indices) {
            use_emit_indices = true;
            emit_indices_fn = mod.Function(
                "dx.op.emitIndices", emit_indices_ty, dxil::Attr::NoUnwind, false);
        }
        return emit_indices_fn;
    };
    auto ensure_dispatch_mesh = [&]() -> dxil::V {
        if (!use_dispatch_mesh) {
            use_dispatch_mesh = true;
            dispatch_mesh_fn = mod.Function(
                "dx.op.dispatchMesh.struct.Payload", dispatch_mesh_ty, dxil::Attr::NoUnwind, false);
        }
        return dispatch_mesh_fn;
    };
    auto ensure_store_vertex_out = [&]() -> dxil::V {
        if (!use_store_vertex_out) {
            use_store_vertex_out = true;
            store_vertex_out_fn = mod.Function(
                "dx.op.storeVertexOutput.f32", store_vertex_out_ty, dxil::Attr::NoUnwind, false);
        }
        return store_vertex_out_fn;
    };
    auto ensure_store_primitive_out = [&]() -> dxil::V {
        if (!use_store_primitive_out) {
            use_store_primitive_out = true;
            store_primitive_out_fn = mod.Function(
                "dx.op.storePrimitiveOutput.f32", store_primitive_out_ty, dxil::Attr::NoUnwind, false);
        }
        return store_primitive_out_fn;
    };
    auto ensure_barrier = [&]() -> dxil::V {
        if (!use_barrier) {
            use_barrier = true;
            barrier_fn = mod.Function("dx.op.barrier", barrier_ty, dxil::Attr::NoUnwind, false);
        }
        return barrier_fn;
    };
    auto ensure_wave_lane_idx = [&]() -> dxil::V {
        if (!use_wave_lane_idx) {
            use_wave_lane_idx = true;
            wave_lane_idx_fn = mod.Function("dx.op.waveGetLaneIndex", wave_lane_idx_ty, dxil::Attr::ReadNone, false);
        }
        return wave_lane_idx_fn;
    };
    auto ensure_discard = [&]() -> dxil::V {
        if (!use_discard) {
            use_discard = true;
            discard_fn = mod.Function("dx.op.discard", discard_ty, dxil::Attr::NoUnwind, false);
        }
        return discard_fn;
    };
    auto ensure_wave_read_first = [&]() -> dxil::V {
        if (!use_wave_read_first) {
            use_wave_read_first = true;
            wave_read_first_fn = mod.Function("dx.op.waveReadLaneFirst.i32", wave_read_first_ty, dxil::Attr::ReadNone, false);
        }
        return wave_read_first_fn;
    };
    auto ensure_wave_read_at = [&]() -> dxil::V {
        if (!use_wave_read_at) {
            use_wave_read_at = true;
            wave_read_at_fn = mod.Function("dx.op.waveReadLaneAt.i32", wave_read_at_ty, dxil::Attr::ReadNone, false);
        }
        return wave_read_at_fn;
    };
    auto ensure_wave_ballot = [&]() -> dxil::V {
        if (!use_wave_ballot) {
            use_wave_ballot = true;
            wave_ballot_fn = mod.Function("dx.op.waveActiveBallot", wave_ballot_ty, dxil::Attr::ReadNone, false);
        }
        return wave_ballot_fn;
    };
    auto ensure_wave_active_op = [&]() -> dxil::V {
        if (!use_wave_active_op) {
            use_wave_active_op = true;
            wave_active_op_fn = mod.Function("dx.op.waveActiveOp.i32", wave_active_op_ty,
                                             dxil::Attr::ReadNone, false);
        }
        return wave_active_op_fn;
    };
    auto ensure_wave_active_op_f32 = [&]() -> dxil::V {
        if (!use_wave_active_op_f32) {
            use_wave_active_op_f32 = true;
            wave_active_op_f32_fn = mod.Function("dx.op.waveActiveOp.f32",
                                                 wave_active_op_f32_ty, dxil::Attr::ReadNone,
                                                 false);
        }
        return wave_active_op_f32_fn;
    };
    auto ensure_wave_active_bit = [&]() -> dxil::V {
        if (!use_wave_active_bit) {
            use_wave_active_bit = true;
            wave_active_bit_fn = mod.Function("dx.op.waveActiveBit.i32", wave_active_bit_ty,
                                              dxil::Attr::ReadNone, false);
        }
        return wave_active_bit_fn;
    };
    auto ensure_atomic_binop = [&]() -> dxil::V {
        if (!use_atomic_binop) {
            use_atomic_binop = true;
            atomic_binop_fn = mod.Function(
                "dx.op.atomicBinOp.i32", atomic_binop_ty, dxil::Attr::NoUnwind, false);
        }
        return atomic_binop_fn;
    };
    auto ensure_atomic_cmpxchg = [&]() -> dxil::V {
        if (!use_atomic_cmpxchg) {
            use_atomic_cmpxchg = true;
            atomic_cmpxchg_fn = mod.Function(
                "dx.op.atomicCompareExchange.i32", atomic_cmpxchg_ty, dxil::Attr::NoUnwind, false);
        }
        return atomic_cmpxchg_fn;
    };
    [[maybe_unused]] auto ensure_buffer_load = [&]() -> dxil::V {
        if (!use_buffer_load) {
            use_buffer_load = true;
            buffer_load_fn = mod.Function(
                "dx.op.bufferLoad.i32", buffer_load_ty, dxil::Attr::ReadOnly, false);
        }
        return buffer_load_fn;
    };
    [[maybe_unused]] auto ensure_buffer_store = [&]() -> dxil::V {
        if (!use_buffer_store) {
            use_buffer_store = true;
            buffer_store_fn = mod.Function(
                "dx.op.bufferStore.i32", buffer_store_ty, dxil::Attr::NoUnwind, false);
        }
        return buffer_store_fn;
    };
    auto ensure_tex_store_f32 = [&]() -> dxil::V {
        if (!use_tex_store_f32) {
            use_tex_store_f32 = true;
            tex_store_f32_fn = mod.Function(
                "dx.op.textureStore.f32", tex_store_f32_ty, dxil::Attr::NoUnwind, false);
        }
        return tex_store_f32_fn;
    };
    [[maybe_unused]] auto ensure_tex_store_i32 = [&]() -> dxil::V {
        if (!use_tex_store_i32) {
            use_tex_store_i32 = true;
            tex_store_i32_fn = mod.Function(
                "dx.op.textureStore.i32", tex_store_i32_ty, dxil::Attr::NoUnwind, false);
        }
        return tex_store_i32_fn;
    };
    auto ensure_tex_sample = [&]() -> dxil::V {
        if (!use_tex_sample) {
            use_tex_sample = true;
            tex_sample_fn = mod.Function(
                "dx.op.sample.f32", tex_sample_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_sample_fn;
    };
    auto ensure_tex_sample_level = [&]() -> dxil::V {
        if (!use_tex_sample_level) {
            use_tex_sample_level = true;
            tex_sample_level_fn = mod.Function(
                "dx.op.sampleLevel.f32", tex_sample_level_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_sample_level_fn;
    };
    auto ensure_tex_sample_bias = [&]() -> dxil::V {
        if (!use_tex_sample_bias) {
            use_tex_sample_bias = true;
            tex_sample_bias_fn = mod.Function(
                "dx.op.sampleBias.f32", tex_sample_bias_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_sample_bias_fn;
    };
    auto ensure_tex_sample_grad = [&]() -> dxil::V {
        if (!use_tex_sample_grad) {
            use_tex_sample_grad = true;
            tex_sample_grad_fn = mod.Function(
                "dx.op.sampleGrad.f32", tex_sample_grad_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_sample_grad_fn;
    };
    auto ensure_tex_sample_cmp = [&]() -> dxil::V {
        if (!use_tex_sample_cmp) {
            use_tex_sample_cmp = true;
            tex_sample_cmp_fn = mod.Function(
                "dx.op.sampleCmp.f32", tex_sample_cmp_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_sample_cmp_fn;
    };
    auto ensure_tex_sample_cmp_lz = [&]() -> dxil::V {
        if (!use_tex_sample_cmp_lz) {
            use_tex_sample_cmp_lz = true;
            tex_sample_cmp_lz_fn = mod.Function(
                "dx.op.sampleCmpLevelZero.f32", tex_sample_cmp_lz_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_sample_cmp_lz_fn;
    };
    auto ensure_tex_gather = [&]() -> dxil::V {
        if (!use_tex_gather) {
            use_tex_gather = true;
            tex_gather_fn = mod.Function(
                "dx.op.textureGather.f32", tex_gather_ty, dxil::Attr::ReadOnly, false);
        }
        return tex_gather_fn;
    };
    auto ensure_get_dims = [&]() -> dxil::V {
        if (!use_get_dims) {
            use_get_dims = true;
            get_dims_fn = mod.Function(
                "dx.op.getDimensions", get_dims_ty, dxil::Attr::ReadOnly, false);
        }
        return get_dims_fn;
    };
    auto ensure_calc_lod = [&]() -> dxil::V {
        if (!use_calc_lod) {
            use_calc_lod = true;
            calc_lod_fn = mod.Function(
                "dx.op.calculateLOD.f32", calc_lod_ty, dxil::Attr::ReadOnly, false);
        }
        return calc_lod_fn;
    };
    // The LDS the program declares, as the dwords the lowering's array holds
    // and every access is bounded by (stage F5).  An access past the declared
    // size is clamped to the array's first dword instead of indexing memory the
    // program never asked for.
    const uint32_t lds_dwords = LiftLdsDwords(program.lds_bytes);
    const bool lds_shared_stage =
        program.stage == HwStage::Cs || program.stage == HwStage::Gs ||
        program.stage == HwStage::Ms || program.stage == HwStage::As;
    auto ensure_lds = [&]() -> dxil::V {
        if (!use_lds) {
            use_lds = true;
            if (lds_shared_stage) {
                lds_global = mod.Global("lds", mod.Array(lds_dwords, i32_t), 3u);
            } else {
                // Vertex, pixel, tessellation and library stages cannot
                // declare thread-group shared memory; their LDS is private
                // per-invocation scratch, so allocate it in the entry block.
                const dxil::Ty storage_ty = mod.NamedStruct(
                    "LdsStorage", {mod.Array(lds_dwords, i32_t)});
                const dxil::V storage = mod.EmitAlloca(0u, storage_ty);
                lds_global = mod.EmitField(0u, storage, 0u);
            }
        }
        return lds_global;
    };

    std::vector<dxil::SigElement> outputs;
    // A pixel shader's inputs: one element per attribute a `v_interp_*` reads
    // (its `v_interp_mov_f32` values constant, the interp ones linear), in the
    // order they are first met.  The element's index is the attribute.
    std::vector<dxil::SigElement> inputs;
    std::vector<dxil::PsvBinding> bindings;
    // The FSSM binding each entry of `bindings` was resolved from, or nullptr
    // for a resource the program's metadata does not account for.  It is what
    // makes the module state the console's own kind, space, shape and size
    // instead of the lowering's four-f32 default.
    std::vector<const ResourceBinding*> binding_meta;
    // Sampled SRV registers seen via image_sample / image_gather, plus fallback
    // non-colliding typed SRV slots when a reused register already holds a
    // buffer SRV (e.g. s[20:23] buffer beside s[20:27] texture).
    std::map<uint32_t, uint8_t> sampled_srv_regs;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> sampled_alt_slots;
    // Issue #459: the typed UAV shapes the image store lowerings resolve their
    // handle against (four f32 components, so the resource record states the
    // return type the handle annotation and dx.op.textureStore.f32 agree on).
    // They are owned here because the `dx.resources` and PSV builds read the
    // bindings after the instruction loop.
    std::vector<std::unique_ptr<ResourceBinding>> image_store_shapes;
    // Stage F59: the library-resource globals the lowering made, keyed by the
    // descriptor class and the range's lower bound.  The `dx.resources` build
    // names each record's variable with the global the body loads, which is
    // what makes the module's reach derivable the way dxc's own libraries are.
    std::map<std::pair<uint32_t, uint32_t>, dxil::V> dxr_resource_globals;
    // Tier 3, Track 1 Batch 1F: a mesh program's counts, its primitive slots
    // and its vertex outputs.  Each export target is one output element, named
    // by its place in the signature.
    //
    // Stage B6 adds the primitive's own signature.  A mesh program exports
    // three kinds of thing through the one `exp` instruction (the export
    // targets the AMDGPU ISA reference names for GFX10): `prim` (target 20)
    // is the primitive's connectivity, `pos` (12..16) is the vertex position
    // and `param0..31` (targets 32..63) are the program's attributes.  The
    // connectivity export has no DXIL signature: the index ring a DXIL mesh
    // program writes is the group's `dx.op.emitIndices` slots.  The parameter
    // block is split so a vertex attribute and a primitive attribute each have
    // a place: targets 32..47 (`param0..15`) are the lane's vertex attributes
    // and targets 48..63 (`param16..31`) are its primitive's, which is what
    // becomes the container's PSG1 part.  The split point is a stated
    // convention of this lowering, not something the console's own container
    // declares yet (see the B6 handoff note in `docs/TIER3_PROGRESS.md`).
    const bool is_mesh = program.stage == HwStage::Ms;
    constexpr uint32_t kMeshPrimExportTarget = 20u;
    // A `prim` export names up to four primitives' connectivity words, one per
    // enabled column, which is what the export instruction carries.
    constexpr uint32_t kMeshPrimExportColumns = 4u;
    // A pixel shader's export to no render target: the null MRT of the console's
    // export table, which is how a compiled `discard` reaches the hardware
    // (stage F25).
    constexpr uint32_t kExpNullTarget = 9u;
    // i316: the null target the shadow-filter record class' depth-only pixel
    // stages export through. The GFX10 export table names target 8 NULL - no
    // render target, no position - and the console's depth-only stages (which
    // interpolate their inputs, gather from the shadow map and write no colour)
    // end on exactly that export. The discard reading below is the target 9
    // export's own; an export that is neither keeps its element in the
    // signature, which is what a real parameter export is.
    constexpr uint32_t kExpNullTargetGfx10 = 8u;
    // Where this program's per-primitive export targets begin.  The console's
    // container does not declare the split, so the program does (`param16` by
    // default, which leaves the first sixteen parameter targets to the
    // vertex).
    const uint32_t mesh_prim_param_base =
        std::min<uint32_t>(program.mesh_prim_param_base, 64u);
    // Shader model 6.6 (dx.version 1.6) refuses the legacy `dx.op.createHandle`,
    // so the module such a program becomes names each resource with
    // `dx.op.createHandleFromBinding` (and states what the handle is with
    // `dx.op.annotateHandle`) instead.  It is the shader model the metadata
    // below asks for: compute, and the tessellation and geometry stages this
    // lowering emits at 6.6 (issue #96).
    // Stage F25: a caller that asked for a pixel program's descriptors to be
    // named the 6.6 way gets the same handle form the compute stages use, which
    // is what gives a pixel program a run-time table index to scalarize.
    const bool binding_handles =
        IsSm66Stage(program.stage) ||
        (program.stage == HwStage::Ps && options.pixel_binding_handles);
    // Issue #96: the tessellation and geometry stages.  A hull program's
    // exported control points are its output signature and the parent patch's
    // constants are a signature of their own (the third slot of the entry, and
    // the container's PSG1 part); a domain program reads the hull's outputs and
    // is handed the same patch constants; a geometry program's exported
    // vertices are its one output signature.
    const bool is_hull = program.stage == HwStage::Hs;
    const bool is_domain = program.stage == HwStage::Es;
    const bool is_geom = program.stage == HwStage::Gs;
    const bool is_tess_stage = is_hull || is_domain;
    const uint32_t tess_domain =
        is_hull ? program.hs_tessellator_domain : program.ds_tessellator_domain;
    std::vector<std::pair<uint32_t, uint32_t>> mesh_out_ids;
    std::vector<std::pair<uint32_t, uint32_t>> mesh_prim_ids;
    std::vector<dxil::SigElement> prim_outputs;
    static const bool s_trace_kind =
        std::getenv("BLACKWALL_LIFTER_TRACE_KIND") != nullptr;
    static std::atomic<uint32_t> s_trace_conflicts{0};
    static std::atomic<uint32_t> s_trace_misses{0};
    static std::atomic<uint32_t> s_trace_rawmeta{0};
    auto record_binding = [&](uint32_t psv_kind, uint32_t dxil_kind, uint32_t reg,
                              const ResourceBinding* meta = nullptr) {
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (bindings[i].kind == psv_kind && bindings[i].reg == reg) {
                if (s_trace_kind && bindings[i].dxil_kind != dxil_kind &&
                    s_trace_conflicts.fetch_add(1u) < 5000u) {
                    std::fprintf(stderr,
                                 "[Blackwall][lifter] KIND_CONFLICT stage=%u psv=%u reg=%u "
                                 "existing_kind=%u new_kind=%u existing_meta=%d new_meta=%d\n",
                                 static_cast<uint32_t>(program.stage), psv_kind, reg,
                                 bindings[i].dxil_kind, dxil_kind,
                                 binding_meta[i] != nullptr ? 1 : 0, meta != nullptr ? 1 : 0);
                }
                // A metadata-driven use states a better kind than the
                // instruction-based guess, so it takes the entry over.
                if (meta != nullptr && binding_meta[i] == nullptr) {
                    bindings[i].dxil_kind = dxil_kind;
                    bindings[i].space = meta->space;
                    bindings[i].reg_count = std::max<uint32_t>(1u, meta->range);
                    binding_meta[i] = meta;
                }
                return;
            }
        }
        const uint32_t space = meta != nullptr ? meta->space : 0u;
        const uint32_t reg_count = meta != nullptr ? std::max<uint32_t>(1u, meta->range) : 1u;
        bindings.push_back({psv_kind, space, reg, dxil_kind, reg_count});
        binding_meta.push_back(meta);
    };
    // The run-time index a fetched descriptor adds to its range's constant
    // index, filled in when the fetching instruction is lowered.
    std::unordered_map<uint32_t, dxil::V> fetch_index_values;
    // `dx.resources` names a binding by its place in its class list, and
    // `dx.op.createHandle` takes that id as the range it indexes.  The class
    // order is SRV, UAV, CBV, Sampler.
    std::array<std::vector<uint32_t>, 4> class_regs;
    auto binding_id = [&](uint32_t cls, uint32_t reg) -> uint32_t {
        if (cls > 3u) cls = 0u;
        std::vector<uint32_t>& regs = class_regs[cls];
        for (size_t i = 0; i < regs.size(); ++i) {
            if (regs[i] == reg) return static_cast<uint32_t>(i);
        }
        regs.push_back(reg);
        return static_cast<uint32_t>(regs.size() - 1u);
    };
    // Stage i354: a program whose first block is also reached by an edge (a loop
    // whose back edge lands on the program's own first block) has an entry edge
    // that is not a predecessor edge.  The entry-edge phi wiring gives that edge
    // a value on every such phi, and the module gives it a block to name: a
    // prologue emitted ahead of every guest block, so it is the function's entry
    // block and its one edge is the entry edge.  Off by default (the switch is
    // read once per lift); with the switch off no prologue is emitted and the
    // module is byte for byte the one the lift wrote before.
    const bool entry_edge_wiring =
        EntryPhiWiringEnabled() && !ir.blocks.empty() && !ir.blocks[0].preds.empty();
    std::vector<size_t> dxil_blocks;
    dxil_blocks.reserve(ir.blocks.size());
    size_t entry_prologue = SIZE_MAX;
    if (entry_edge_wiring) entry_prologue = mod.NewBlock();
    for (size_t i = 0; i < ir.blocks.size(); ++i) {
        dxil_blocks.push_back(mod.NewBlock());
    }
    if (entry_prologue != SIZE_MAX) {
        mod.Terminate(entry_prologue, dxil::Term::Br(dxil_blocks[0]));
    }

    // The values the lowering has produced, keyed by the SSA value and by the
    // half of a paired wave they belong to.  A program on its own wave size or
    // on the split mapping has one half, so this is the plain map it always
    // was; a paired one keeps half 0's value apart from half 1's, which is what
    // lets the same instruction lowered twice write two registers and lets a
    // cross-half read name either of them.
    struct WaveValues {
        std::unordered_map<uint64_t, dxil::V> store;
        uint8_t half = 0;

        uint64_t Key(Value v) const {
            return (static_cast<uint64_t>(v) << 1u) | static_cast<uint64_t>(half);
        }
        dxil::V& operator[](Value v) { return store[Key(v)]; }
        std::unordered_map<uint64_t, dxil::V>::iterator find(Value v) {
            return store.find(Key(v));
        }
        std::unordered_map<uint64_t, dxil::V>::iterator end() { return store.end(); }
    };
    // How many guest lanes one host thread runs: one everywhere but the paired
    // Wave64-on-Wave32 mapping, which runs the two lanes 32 apart.
    const uint32_t halves = paired_wave64 ? kPairedHalves : 1u;

    WaveValues val_map;
    for (uint32_t half = 0; half < halves; ++half) {
        val_map.half = static_cast<uint8_t>(half);
        for (const auto& [reg, ssa_val] : ir.inputs) {
            if (reg.kind == Reg::Kind::Scc) {
                val_map[ssa_val] = mod.Bool(false);
            } else {
                // A wave starts with every lane of it enabled, so the execution
                // mask's own dwords start set rather than clear: the compare or
                // save form that opens an if region narrows them.
                const bool exec_dword =
                    reg.kind == Reg::Kind::S &&
                    (reg.index == kOperandExec || reg.index == kOperandExec + 1u);
                val_map[ssa_val] = mod.I32(exec_dword ? 0xFFFFFFFFu : 0u);
            }
        }
    }
    val_map.half = 0;

    // Pre-create DXIL Phis for all IR Phis
    std::vector<std::vector<std::vector<dxil::V>>> block_phis(ir.blocks.size());
    for (size_t b = 0; b < ir.blocks.size(); ++b) {
        block_phis[b].resize(halves);
        for (uint32_t half = 0; half < halves; ++half) {
            val_map.half = static_cast<uint8_t>(half);
            for (const auto& phi : ir.blocks[b].phis) {
                const dxil::Ty pty = (phi.reg.kind == Reg::Kind::Scc) ? i1_t : i32_t;
                const dxil::V dphi = mod.EmitPhi(dxil_blocks[b], pty);
                val_map[phi.value] = dphi;
                block_phis[b][half].push_back(dphi);
            }
        }
    }
    val_map.half = 0;

    auto get_val = [&](Value v, dxil::Ty expected_ty) -> dxil::V {
        auto it = val_map.find(v);
        if (it != val_map.end()) return it->second;
        return (expected_ty == i1_t) ? mod.Bool(false) : mod.I32(0);
    };

    // The lane-permuted value a DPP modifier puts in the instruction's first
    // source, once the instruction under lowering has one.  The modifier names
    // a source lane instead of the lane's own value, and it does so for source
    // 0 alone: `src1` (and `src2`, if a VOP3 form ever carried a DPP modifier)
    // always reads the thread's own lane, even when it names the same VGPR as
    // `src0`, so `v_mul_f32 v2, v0, v0` under a DPP control is
    // `perm(v0) * own(v0)` and not `perm(v0) * perm(v0)`.
    struct DppOverride {
        dxil::V value{};
    };
    std::optional<DppOverride> dpp_override;

    auto read_op = [&](size_t b, const IrInst& inst, const Operand& op) -> dxil::V {
        // Only the operand the modifier actually rewrites, which is the first
        // source and nothing else: which read this is decides it, not which
        // register the two operands happen to name.
        if (dpp_override.has_value() && DppPermutesOperand(inst.fields, op)) {
            return dpp_override->value;
        }
        if (op.kind == Operand::Kind::Literal) {
            return mod.I32(op.literal);
        }
        if (op.kind == Operand::Kind::Const) {
            if (op.code == 253u) {
                if (auto v = [&]() -> Value {
                        for (const auto& [r, sv] : inst.reads) {
                            if (r.kind == Reg::Kind::Scc) return sv;
                        }
                        return kNoValue;
                    }(); v != kNoValue) {
                    return mod.EmitCast(b, dxil::Cast::ZExt, get_val(v, i1_t), i32_t);
                }
            }
            return mod.I32(InlineConstBits(op.code));
        }
        if (op.kind == Operand::Kind::Scalar) {
            if (op.code == kOperandNull) return mod.I32(0);
            for (const auto& [r, sv] : inst.reads) {
                if (r == Reg::S(op.code)) return get_val(sv, i32_t);
            }
        }
        if (op.kind == Operand::Kind::Vector) {
            for (const auto& [r, sv] : inst.reads) {
                if (r == Reg::V(op.code)) return get_val(sv, i32_t);
            }
        }
        return mod.I32(0);
    };

    auto read_f32 = [&](size_t b, const IrInst& inst, const Operand& op) -> dxil::V {
        const dxil::V raw = read_op(b, inst, op);
        return mod.EmitCast(b, dxil::Cast::Bitcast, raw, f32_t);
    };

    // The DXIL block being lowered.  A lowering that needs a loop of its own
    // (the LDS compare-exchange ones, Batch 1F) ends this block and goes on in
    // the loop's join, so every instruction after it is emitted there.
    size_t cur = 0;
    std::vector<size_t> block_end(ir.blocks.size(), 0);
    // For an edge a block's own terminator did not write directly (the compare
    // cascade a bounded indirect branch becomes, stage F25): the last block of
    // the predecessor's lowering, which is the block the target's phi names.
    std::map<std::pair<size_t, size_t>, size_t> edge_end;
    // Which blocks a back edge makes a loop body (stage F26).  A block `p` that
    // branches to a block `h` at or before it in the program's own order is a
    // latch, and everything on a path from `p` back to `h` is the loop it closes
    // - the same natural-loop reading the structuring of stage B3 uses, computed
    // here on the block graph the lowering walks so an instruction can ask
    // whether the program iterated it.  A console program's BVH traversal is
    // exactly that shape: the ray intersection inside a loop, one candidate per
    // iteration.
    std::vector<uint8_t> block_in_loop(ir.blocks.size(), 0u);
    for (size_t h = 0; h < ir.blocks.size(); ++h) {
        for (size_t p : ir.blocks[h].preds) {
            if (p < h) continue;
            std::vector<size_t> work = {p};
            while (!work.empty()) {
                const size_t at = work.back();
                work.pop_back();
                if (at == h || block_in_loop[at] != 0u) continue;
                block_in_loop[at] = 1u;
                for (size_t q : ir.blocks[at].preds) {
                    if (q != h) work.push_back(q);
                }
            }
            // The header a latch closes over is part of the loop as well.
            block_in_loop[h] = 1u;
        }
    }

    // --- Batch 1E helpers -------------------------------------------------

    // The VGPR `reg` of `inst` (the register alone, whatever width the
    // operand declares).
    auto read_vgpr = [&](size_t b, const IrInst& inst, uint8_t reg) -> dxil::V {
        return read_op(b, inst, Operand::Vector(reg, 1));
    };

    // The `k`-th VGPR of a vector operand.
    auto read_vgpr_at = [&](size_t b, const IrInst& inst, const Operand& op, uint32_t k) -> dxil::V {
        if (op.kind != Operand::Kind::Vector) return mod.I32(0);
        return read_vgpr(b, inst, static_cast<uint8_t>(op.code + k));
    };

    // The instructions this lift found no DXIL lowering for.  A form the opcode
    // table names but no branch below lowers is recorded here by name instead of
    // leaving only a zeroed destination behind: `LiftReport::unsupported_opcodes`
    // hands the names to a caller that reports them, and
    // `LiftOptions::UnsupportedOpcode::kReject` refuses the program with them in
    // the message.  The list is kept in first-seen order and the copy the report
    // carries is sorted, so two lifts of one program agree.
    std::vector<std::string> unsupported_opcodes;
    auto record_unsupported = [&](std::string_view op) {
        if (op.empty()) return;
        // A branch and the program's own end are lowered as the exit of their
        // block, and they stay in the instruction stream the IR carries: naming
        // them would report a form the module already handles.
        if (op == "s_endpgm" || op == "s_branch" || op == "s_code_end" ||
            op == "s_endpgm_saved" || op == "s_endpgm_ordered_ps_done" ||
            op == "s_setpc_b64" ||
            op.rfind("s_cbranch_", 0) == 0) {
            return;
        }
        const std::string text(op);
        if (std::find(unsupported_opcodes.begin(), unsupported_opcodes.end(), text) ==
            unsupported_opcodes.end()) {
            unsupported_opcodes.push_back(text);
        }
    };

    // Issue #639: the switch that records the mode register's effect on the
    // float operations after a write and gives a wave-ending form in the middle
    // of a block its own exit.  With the switch off the lift is the one it was.
    const bool shader_mode_traps = ShaderModeTrapsEnabled();
    // Which IR blocks ended at a wave-ending form before their own exit, so the
    // exit edges the IR named are not edges of the module any more.  The phi and
    // loop counter wiring below drop the incoming entries these blocks would
    // have contributed, and a successor nothing else reaches is never laid out
    // because the writer emits only the blocks reachable from the entry.
    std::vector<uint8_t> trap_ended(ir.blocks.size(), 0u);
    size_t trap_block = SIZE_MAX;
    auto ensure_trap_block = [&]() -> size_t {
        if (trap_block == SIZE_MAX) {
            trap_block = mod.NewBlock();
            mod.Terminate(trap_block, dxil::Term::Ret());
        }
        return trap_block;
    };
    uint32_t mid_block_traps = 0;
    uint32_t float_mode_writes = 0;
    // A form whose name carries a float width token is a float operation for the
    // mode register's rule: every float arithmetic, conversion, compare and
    // packet form of the GFX10 table names `_f16`, `_f32` or `_f64`.
    auto is_float_form_name = [](std::string_view form) {
        if (form.empty()) return false;
        return form.find("_f16") != std::string_view::npos ||
               form.find("_f32") != std::string_view::npos ||
               form.find("_f64") != std::string_view::npos;
    };
    std::vector<uint8_t> block_has_float(ir.blocks.size(), 0u);
    bool program_has_float = false;
    for (size_t i = 0; i < ir.blocks.size(); ++i) {
        for (const IrInst& inst : ir.blocks[i].insts) {
            const std::string_view form =
                inst.machine.name ? std::string_view(inst.machine.name) : std::string_view{};
            if (!is_float_form_name(form)) continue;
            block_has_float[i] = 1u;
            program_has_float = true;
        }
    }
    auto append_block_successors = [&](size_t b, std::vector<size_t>& out) {
        if (b >= ir.blocks.size()) return;
        const IrBlock& blk = ir.blocks[b];
        switch (blk.exit.kind) {
            case Exit::Kind::Jump:
                out.push_back(blk.exit.taken);
                break;
            case Exit::Kind::Branch:
                out.push_back(blk.exit.taken);
                out.push_back(blk.exit.not_taken);
                break;
            case Exit::Kind::Indirect:
                out.insert(out.end(), blk.exit.targets.begin(), blk.exit.targets.end());
                break;
            case Exit::Kind::End:
                break;
        }
    };
    // Whether a float operation can run after the instruction at `inst_index` of
    // block `b`: later in the same block, or in a block reachable from it.  A
    // block reached again from one of its own successors runs after the write,
    // so any float operation in it counts, those ahead of the write included.
    auto float_can_follow = [&](size_t b, size_t inst_index) -> bool {
        const auto& insts = ir.blocks[b].insts;
        for (size_t k = inst_index + 1u; k < insts.size(); ++k) {
            const std::string_view form = insts[k].machine.name
                                              ? std::string_view(insts[k].machine.name)
                                              : std::string_view{};
            if (is_float_form_name(form)) return true;
        }
        std::vector<size_t> work;
        append_block_successors(b, work);
        std::vector<uint8_t> seen(ir.blocks.size(), 0u);
        while (!work.empty()) {
            const size_t at = work.back();
            work.pop_back();
            if (at >= ir.blocks.size() || seen[at] != 0u) continue;
            seen[at] = 1u;
            if (block_has_float[at] != 0u) return true;
            append_block_successors(at, work);
        }
        return false;
    };
    // The mode register's float fields: rounding in bits 0..3, denormal
    // flushing in bits 4..7.  A write to another field changes no float answer.
    auto mode_write_touches_float_fields = [](const HwRegField& field) {
        if (field.id != static_cast<uint32_t>(HwReg::kMode)) return false;
        if (field.offset >= 8u || field.size == 0u) return false;
        return true;
    };
    // Whether a write of `value` to `field` leaves the float fields in a state
    // other than the register's reset state.  A run-time value (no constant to
    // read) may be anything, so it counts as a change.
    auto mode_write_changes_float_fields = [&](const HwRegField& field, uint32_t value,
                                               bool value_is_known) {
        const uint32_t reset =
            InitialHwReg(HwReg::kMode, program.sgprs, program.vgprs, program.lds_bytes);
        if (!value_is_known) return true;
        const uint32_t after = WriteHwRegField(reset, field, value);
        return (after & 0xFFu) != (reset & 0xFFu);
    };
    // Flags one mode-register write that can change the rounding or flushing of
    // a float operation after it.  The write's form name joins the unsupported
    // list (so kReject refuses the program instead of emitting a numeric path
    // with the wrong rounding) and `float_mode_writes` counts the write.
    auto flag_float_mode_write = [&](std::string_view form, size_t b, size_t inst_index) {
        if (!shader_mode_traps || !program_has_float) return;
        if (!float_can_follow(b, inst_index)) return;
        record_unsupported(form);
        ++float_mode_writes;
    };

    // Stage F45: what the lift decided about the program's lane predicates and
    // its loops, counted as it emits them.
    uint32_t mask_branches_proven = 0;
    uint32_t mask_writes_elided = static_cast<uint32_t>(masks.writes_elided);
    // Issue #945: the mask table's node count and the bounded build's fallback
    // count, reported so a caller can see what the walk cost and whether it
    // fell back to the historical order.
    const uint32_t mask_bdd_nodes = static_cast<uint32_t>(masks.mask_functions);
    const uint32_t mask_bdd_fallbacks = static_cast<uint32_t>(masks.fallbacks);
    uint32_t barriers_elided = 0;
    uint32_t wave_reductions_applied = 0;
    // Issue #573: how many recovered whole-wave reductions had their latch back
    // edge emitted as the constant false, so the loop runs its body at most
    // once and the exit carries the header's intrinsic answer.
    uint32_t wave_reduction_back_edges_elided = 0;
    // Issue #1157: how many bounded loops of a pixel program exit on a wave
    // reduction and took the helper-lane-private reduction emitted below.
    uint32_t helper_lane_exit_tests = 0;
    // Stage F65: the LDS wave fences emitted after a plain group-shared store,
    // counted only when the caller asked for them.
    uint32_t lds_fences_emitted = 0;
    // Issue #531: the host view-heap limit and its reserved null slot, probed
    // before the first translation. A view index the shader computes is
    // clamped so an index past the heap reads a null view instead of a handle
    // outside the heap; an index statically known to be inside the heap is
    // left untouched, so a module whose descriptor indices are all constants
    // stays byte for byte what it was.
    const blackwall::gpu::DescriptorViewHeapLimit view_heap =
        blackwall::gpu::ProbedDescriptorViewHeapLimit();
    uint32_t view_index_clamps = 0;
    // Issue #403: the scalar buffer reads folded into wider loads, and the
    // wider load operations that emitted for them.
    uint32_t coalesced_buffer_loads = 0;
    uint32_t coalesced_buffer_load_ops = 0;
    // Stage F65: the fence an Intel Xe-HPG or Xe2 driver needs after a plain
    // group-shared store, so a wave that reads the store through afterwards
    // sees it instead of the dword that was there before.  It is the same
    // barrier pair the GDS semaphore lowering emits - the group's own sync and
    // the group-shared memory fence - which dxil.dll validates on every
    // compute program this tree lifts, and it costs nothing on the vendors
    // whose drivers need no fence because the caller never turns the option
    // on for them.
    auto emit_lds_wave_fence = [&]() {
        if (!options.lds_wave_fences || !lds_shared_stage) return;
        ++lds_fences_emitted;
        mod.EmitCall(cur, ensure_barrier(), {mod.I32(80u), mod.I32(0x09u)});
    };
    // The value a recovered reduction computes, by the block its header ends, so
    // the exit block's phi can be wired to it once every block is lowered.
    std::map<size_t, std::pair<dxil::V, size_t>> reduction_results;
    // A whole-wave reduction is a statement about the guest wave the loop runs.
    // DXIL's `waveActiveOp` reduces over the host wave's own lanes, so the
    // recovery is applied only where one host wave is one guest wave and the
    // loop runs every lane: a Wave64 program emulated as two 32-lane host waves
    // would reduce each half on its own and answer half of the wave, which is a
    // wrong program rather than an optimisation.  Such a program keeps the loop
    // it wrote.
    const bool collapse_reductions = !emulate_wave64;

    // The values the instruction writes, in order.
    auto write_results = [&](const IrInst& inst, const std::vector<dxil::V>& vals) {
        for (size_t k = 0; k < inst.writes.size() && k < vals.size(); ++k) {
            val_map[inst.writes[k].second] = vals[k];
        }
    };

    // Issue #403: whether two scalar SMEM loads read the same descriptor and
    // scalar offset.  The SSA values are compared as well as the register
    // codes, so a load that overwrites the base or the offset between them
    // cannot be coalesced with the next.
    auto smem_read_ssa = [](const IrInst& in, Reg r) -> Value {
        for (const auto& [rr, sv] : in.reads) {
            if (rr == r) return sv;
        }
        return kNoValue;
    };
    auto same_smem_source = [&](const IrInst& a, const IrInst& b, const SmemFields& sa,
                                const SmemFields& sb) -> bool {
        if (sa.base.kind != sb.base.kind || sa.base.code != sb.base.code ||
            sa.base.dwords != sb.base.dwords) {
            return false;
        }
        for (uint8_t k = 0; k < sa.base.dwords; ++k) {
            const Reg r = Reg::S(static_cast<uint8_t>(sa.base.code + k));
            if (smem_read_ssa(a, r) != smem_read_ssa(b, r)) return false;
        }
        const auto no_soffset = [](const Operand& op) {
            return op.kind != Operand::Kind::Scalar || op.code == 0x7Fu ||
                   op.code == kOperandNull;
        };
        if (no_soffset(sa.soffset) != no_soffset(sb.soffset)) return false;
        if (no_soffset(sa.soffset)) return true;
        if (sa.soffset.kind != sb.soffset.kind || sa.soffset.code != sb.soffset.code) {
            return false;
        }
        return smem_read_ssa(a, Reg::S(sa.soffset.code)) ==
               smem_read_ssa(b, Reg::S(sb.soffset.code));
    };

    // A 6.6 module states what a handle is: its resource kind, whether it is a
    // UAV, and the shape an access may ask of it (a constant buffer's size, a
    // structured buffer's stride, a typed view's element type and component
    // count).  An access that needs the properties — a buffer read or write, a
    // ray traversal — only takes an annotated handle.
    //
    // Stage F23: a resource the program's FSSM used table accounts for states
    // the shape that table records, which is what the console compiled
    // against.  A resource it does not account for keeps the class-based shape
    // the lowering declared before (four f32 components, and the 64 KiB
    // constant-buffer bound).
    auto annotate = [&](size_t b, uint8_t kind, uint32_t slot, dxil::V h,
                        const ResourceBinding* meta) -> dxil::V {
        uint32_t dxil_kind = 0;
        for (const auto& bn : bindings) {
            const uint32_t cls = (bn.kind == 4u) ? 0u
                                : (bn.kind == 7u) ? 1u
                                : (bn.kind == 2u) ? 2u
                                                  : 3u;
            if (cls == kind && bn.reg == slot) {
                dxil_kind = bn.dxil_kind;
                break;
            }
        }
        const uint32_t props0 = dxil_kind | (kind == 1u ? 0x1000u : 0u);
        uint32_t props1 = 0u;
        if (meta != nullptr) {
            const uint32_t meta_kind = meta->dxil_kind != 0u ? meta->dxil_kind : dxil_kind;
            if (meta->cls == ResourceClass::kCbv) {
                props1 = meta->cbv_size != 0u ? meta->cbv_size : 65536u;
            } else if (meta_kind == static_cast<uint32_t>(ResourceKind::kStructuredBuffer)) {
                // A structured view's properties word is its stride in bytes.
                props1 = meta->stride;
            } else if (meta->element_type != 0u) {
                // A typed view: the component type, then the count.
                uint32_t elem_type = meta->element_type;
                if (kind == 0u && sampled_srv_regs.count(slot) != 0u) {
                    const bool float_family =
                        elem_type == 8u || elem_type == 9u ||
                        (elem_type >= 11u && elem_type <= 14u);
                    if (!float_family) elem_type = 9u;
                }
                const uint32_t components = meta->components != 0u ? meta->components : 4u;
                props1 = (components << 8) | elem_type;
            }
        } else if (dxil_kind == 13u) {
            props1 = 65536u;  // the constant buffer size the metadata declares
        } else if (dxil_kind >= 1u && dxil_kind <= 10u) {
            props1 = 0x409u;  // four f32 components (component type 9)
        }
        const dxil::V props = mod.Aggregate(res_props_ty, {mod.I32(props0), mod.I32(props1)});
        return mod.EmitCall(b, ensure_annotate_handle(), {mod.I32(216), h, props});
    };

    // The waterfall loop the block being lowered belongs to, or null.  Its
    // accesses take the lane's own descriptor out of a heap instead of a
    // uniform binding, and its back edge does not iterate.
    const WaterfallLoop* ring = nullptr;

    // What the program's FSSM tables say about the descriptor at `reg` of class
    // `kind`: the use and the binding it resolves to, or null when the program
    // states no layout for it (which keeps the register-quadratic lowering).
    struct ResolvedBinding {
        const DescriptorUse* use = nullptr;
        const ResourceBinding* meta = nullptr;
    };
    auto resolve_binding = [&](uint8_t kind, uint32_t reg) -> ResolvedBinding {
        ResolvedBinding resolved{};
        if (!metadata_driven) return resolved;
        resolved.use = resource_plan.FindUse(static_cast<ResourceClass>(kind), reg);
        if (resolved.use != nullptr) resolved.meta = resource_plan.BindingOf(*resolved.use);
        return resolved;
    };
    // The register a descriptor's range starts at: the metadata's lower bound,
    // or the register's place in its class (one quarter of it, since a
    // descriptor is four dwords) where the program states none.
    auto bound_slot = [](const ResolvedBinding& resolved, uint32_t reg) -> uint32_t {
        return resolved.meta != nullptr ? resolved.meta->lower_bound : (reg >> 2);
    };

    // The handle of the range at `slot` of class `kind` (0 SRV, 1 UAV, 2 CBV,
    // 3 sampler), with `use` naming the range index the program's metadata
    // resolved and `meta` the shape it states.
    auto make_handle = [&](size_t b, uint8_t kind, uint32_t slot,
                           const DescriptorUse* use,
                           const ResourceBinding* meta) -> dxil::V {
        if (is_library) {
            // Stage F59: a library export reaches each resource the way dxc's
            // shader libraries do - the resource is a global the body loads,
            // the handle comes from `dx.op.createHandleForLib`, and the
            // `dx.op.annotateHandle` beside it states the shape.  The load is
            // the use the runtime data's reach record derives from, so it
            // cannot come from a bare undef variable: dxil.dll rebuilds the
            // runtime data from the module and refuses a record the module
            // cannot account for ("Runtime Data (RDAT)' does not match
            // expected for module").
            {
            const auto key = std::make_pair(static_cast<uint32_t>(kind), slot);
            auto found = dxr_resource_globals.find(key);
            if (found == dxr_resource_globals.end()) {
                const std::string name =
                    "dx.r" + std::to_string(dxr_resource_globals.size());
                found = dxr_resource_globals
                            .emplace(key, mod.Global(name, handle_ty, 0u))
                            .first;
            }
            const dxil::V raw = mod.EmitLoad(b, found->second);
            const dxil::V h = mod.EmitCall(
                b, ensure_create_handle_for_lib(), {mod.I32(160), raw});
            return annotate(b, kind, slot, h, meta);
            }
        }
        if (ring != nullptr && ring->References(kind, slot * 4u)) {
            // A descriptor the waterfall loop's peeled index selected is one
            // every lane has its own of, so the access indexes the heap itself:
            // shader model 6.6's `dx.op.createHandleFromHeap` with
            // `nonUniformIndex` set gives the lane its own descriptor, which is
            // the single pass the loop's iterations were spelling out.
            const bool sampler = (kind == 3u);
            if (sampler) {
                use_sampler_heap = true;
            } else {
                use_resource_heap = true;
            }
            const dxil::V lane_index = get_val(ring->lane_index, i32_t);
            // AMD D3D12 safety (stage F25): a pixel shader's heap index is taken
            // from the wave's first active lane unless the caller asks for the
            // lane's own, because the runtime wants a uniform index there.  The
            // handle is marked uniform only when the index really is.
            const bool scalarize =
                program.stage == HwStage::Ps &&
                options.pixel_heap_index == LiftOptions::PixelHeapIndex::kFirstLane;
            dxil::V index =
                scalarize
                    ? mod.EmitCall(b, ensure_wave_read_first(), {mod.I32(118u), lane_index})
                    : lane_index;
            // Issue #531: the lane's heap index is computed at run time, so it
            // is clamped to the heap's null bank: an index past the pool reads
            // a null view instead of an out-of-bounds handle. Issue #583: the
            // bank holds one null slot per descriptor kind, and the clamp
            // selects the slot of the kind this access declares (a null SRV, a
            // typed UAV null, a null CBV or a null sampler), so the read
            // returns a null view of the right type. A UAV the program states
            // no metadata for answers Unknown, which is issue #531's generic
            // null slot. The effective limit is a ceiling the shim holds every
            // shader-visible heap to, and `view_heap.limit` floors at 64, so
            // the clamp is unconditional here.
            blackwall::gpu::DescriptorAccessShape access{};
            access.resource_class = kind;
            if (meta != nullptr) {
                access.has_metadata = true;
                access.element_type = meta->element_type;
                access.dxil_kind = meta->dxil_kind;
                access.stride = meta->stride;
            }
            const blackwall::gpu::DescriptorSlotKind null_kind =
                blackwall::gpu::DescriptorSlotKindForAccess(access);
            const dxil::V inside =
                mod.EmitCmp(b, dxil::pred::kUltI, index,
                            mod.I32(blackwall::gpu::DescriptorFirstNullSlot(view_heap.limit)));
            index = mod.EmitSelect(
                b, inside, index,
                mod.I32(blackwall::gpu::DescriptorNullSlotForKind(view_heap.limit, null_kind)));
            ++view_index_clamps;
            const dxil::V h = mod.EmitCall(b, ensure_create_handle_from_heap(),
                                           {mod.I32(218), index, mod.Bool(sampler),
                                            mod.Bool(!scalarize)});
            return annotate(b, kind, slot, h, meta);
        }
        const uint32_t id = binding_id(kind, slot);
        if (!binding_handles) {
            // The legacy form names a constant register, so a run-time table
            // index has nowhere to go here: it is the 6.6 form below (which a
            // pixel program reaches through `pixel_binding_handles`) that
            // carries one.
            return mod.EmitCall(
                b, ensure_create_handle(),
                {mod.I32(57), mod.I8(kind), mod.I32(id), mod.I32(slot), mod.Bool(false)});
        }
        // The range the descriptor belongs to.  A program whose FSSM tables
        // state it names the console's own space and range; one that states
        // none keeps this lowering's own one-register range in space 0.
        const uint32_t range_size = meta != nullptr ? std::max<uint32_t>(1u, meta->range) : 1u;
        const uint32_t space = meta != nullptr ? meta->space : 0u;
        dxil::V index = mod.I32(use != nullptr ? use->constant_index : 0u);
        bool non_uniform = use != nullptr && use->dynamic_index;
        if (use != nullptr && use->dynamic_index) {
            // A descriptor fetched at a run-time offset of its table: the
            // index the fetch computed is added to its constant part.
            const auto fetched = fetch_index_values.find(use->descriptor_register);
            if (fetched != fetch_index_values.end()) {
                index = mod.EmitBin(b, dxil::Bin::Add, index, fetched->second);
            }
            // A pixel shader's dynamic table index is scalarized to the wave's
            // first active lane (stage F25): AMD's D3D12 runtime wants the
            // index uniform there, and a wave that agrees on it loses nothing.
            if (program.stage == HwStage::Ps &&
                options.pixel_heap_index == LiftOptions::PixelHeapIndex::kFirstLane) {
                index = mod.EmitCall(b, ensure_wave_read_first(), {mod.I32(118u), index});
                non_uniform = false;
            }
            // Issue #531: the range index is computed at run time, so it is
            // clamped to the range's last descriptor. The index is a
            // range-relative offset, not a heap slot, so the range's own size
            // is the bound that keeps the handle inside the table (and is not
            // a function of the heap limit); a static index inside the range
            // never reaches this branch and no clamp is emitted for it.
            const uint32_t last = range_size - 1u;
            const dxil::V inside =
                mod.EmitCmp(b, dxil::pred::kUltI, index, mod.I32(last));
            index = mod.EmitSelect(b, inside, index, mod.I32(last));
            ++view_index_clamps;
        }
        const dxil::V range = mod.Aggregate(
            res_bind_ty, {mod.I32(slot), mod.I32(range_size), mod.I32(space), mod.I8(kind)});
        const dxil::V h = mod.EmitCall(
            b, ensure_create_handle_from_binding(),
            {mod.I32(217), range, index, mod.Bool(non_uniform)});
        return annotate(b, kind, slot, h, meta);
    };
    // The handle of the range a descriptor operand names, resolved through the
    // program's FSSM tables.
    auto make_descriptor_handle = [&](size_t b, uint8_t kind, uint32_t reg) -> dxil::V {
        const ResolvedBinding resolved = resolve_binding(kind, reg);
        return make_handle(b, kind, bound_slot(resolved, reg), resolved.use, resolved.meta);
    };
    // Records the binding a descriptor operand names, and returns the shape the
    // program's metadata states for it (or null).
    auto record_descriptor_binding = [&](uint32_t psv_kind, uint32_t fallback_kind,
                                         uint8_t kind, uint32_t reg,
                                         uint32_t* out_dxil_kind = nullptr)
        -> const ResourceBinding* {
        const ResolvedBinding resolved = resolve_binding(kind, reg);
        const uint32_t slot = bound_slot(resolved, reg);
        if (s_trace_kind && resolved.meta == nullptr &&
            (program.stage == HwStage::Vs || program.stage == HwStage::Ps) &&
            (fallback_kind == 10u || fallback_kind == 11u || fallback_kind == 12u) &&
            s_trace_misses.fetch_add(1u) < 2000u) {
            std::fprintf(stderr,
                         "[Blackwall][lifter] RAW_MISS stage=%u cls=%u reg=%u fallback=%u "
                         "slot=%u metadata_driven=%d uses=%zu fetches=%zu bindings=%zu\n",
                         static_cast<uint32_t>(program.stage), static_cast<uint32_t>(kind), reg,
                         fallback_kind, slot, metadata_driven ? 1 : 0,
                         resource_plan.uses.size(), resource_plan.fetches.size(),
                         resource_plan.bindings.size());
        }
        if (s_trace_kind && resolved.meta != nullptr &&
            (fallback_kind == 11u || fallback_kind == 12u) &&
            resolved.meta->dxil_kind != 11u && resolved.meta->dxil_kind != 12u &&
            s_trace_rawmeta.fetch_add(1u) < 2000u) {
            std::fprintf(stderr,
                         "[Blackwall][lifter] RAW_META_MISMATCH stage=%u cls=%u reg=%u fallback=%u "
                         "meta_kind=%u bind_lower=%u use_descreg=%u use_img=%d use_samp=%d "
                         "use_buf=%d use_dyn=%d use_regidx=%u\n",
                         static_cast<uint32_t>(program.stage), static_cast<uint32_t>(kind), reg,
                         fallback_kind, resolved.meta->dxil_kind, resolved.meta->lower_bound,
                         resolved.use != nullptr ? resolved.use->descriptor_register : 0xFFFFFFFFu,
                         resolved.use != nullptr && resolved.use->image ? 1 : 0,
                         resolved.use != nullptr && resolved.use->sampled ? 1 : 0,
                         resolved.use != nullptr && resolved.use->buffered ? 1 : 0,
                         resolved.use != nullptr && resolved.use->dynamic_index ? 1 : 0,
                         resolved.use != nullptr ? resolved.use->register_index : 0u);
        }
        const uint32_t dxil_kind =
            resolved.meta != nullptr && resolved.meta->dxil_kind != 0u
                ? resolved.meta->dxil_kind
                : fallback_kind;
        record_binding(psv_kind, dxil_kind, slot, resolved.meta);
        if (out_dxil_kind != nullptr) {
            *out_dxil_kind = dxil_kind;
            for (size_t i = 0; i < bindings.size(); ++i) {
                if (bindings[i].kind == psv_kind && bindings[i].reg == slot) {
                    *out_dxil_kind = bindings[i].dxil_kind;
                    break;
                }
            }
        }
        return resolved.meta;
    };

    auto bind_sampled_texture_handle = [&](size_t b, uint32_t fallback_kind, uint32_t reg,
                                           uint32_t* out_dxil_kind,
                                           bool gather_shape = false) -> dxil::V {
        const ResolvedBinding resolved = resolve_binding(0u, reg);
        uint32_t slot = bound_slot(resolved, reg);
        const uint32_t dxil_kind =
            resolved.meta != nullptr && resolved.meta->dxil_kind != 0u
                ? resolved.meta->dxil_kind
                : fallback_kind;
        record_binding(4u, dxil_kind, slot, resolved.meta);
        uint32_t effective_kind = dxil_kind;
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (bindings[i].kind == 4u && bindings[i].reg == slot) {
                effective_kind = bindings[i].dxil_kind;
                break;
            }
        }
        const bool is_tex_kind =
            effective_kind == 1u || effective_kind == 2u || effective_kind == 4u ||
            effective_kind == 5u || effective_kind == 6u || effective_kind == 7u ||
            effective_kind == 9u;
        const bool is_gather_kind =
            effective_kind == 2u || effective_kind == 5u || effective_kind == 7u ||
            effective_kind == 9u;
        if (!is_tex_kind || (gather_shape && !is_gather_kind)) {
            uint32_t alt_kind = fallback_kind;
            if (gather_shape && !(alt_kind == 2u || alt_kind == 5u || alt_kind == 7u ||
                                  alt_kind == 9u)) {
                alt_kind = 2u;
            }
            const auto key = std::make_pair(reg, alt_kind);
            auto it = sampled_alt_slots.find(key);
            if (it == sampled_alt_slots.end()) {
                uint32_t alt = 128u;
                for (const auto& bn : bindings) {
                    if (bn.kind == 4u) {
                        const uint32_t end = bn.reg + std::max<uint32_t>(1u, bn.reg_count);
                        if (end > alt) alt = end;
                    }
                }
                while (true) {
                    bool clash = false;
                    for (const auto& bn : bindings) {
                        if (bn.kind == 4u && alt >= bn.reg &&
                            alt < bn.reg + std::max<uint32_t>(1u, bn.reg_count)) {
                            clash = true;
                            alt = bn.reg + std::max<uint32_t>(1u, bn.reg_count);
                            break;
                        }
                    }
                    if (!clash) break;
                }
                it = sampled_alt_slots.emplace(key, alt).first;
                record_binding(4u, alt_kind, alt, nullptr);
            }
            slot = it->second;
            effective_kind = alt_kind;
            sampled_srv_regs[slot] = 1u;
            if (out_dxil_kind != nullptr) *out_dxil_kind = effective_kind;
            return make_handle(b, 0u, slot, nullptr, nullptr);
        }
        sampled_srv_regs[slot] = 1u;
        if (out_dxil_kind != nullptr) *out_dxil_kind = effective_kind;
        return make_handle(b, 0u, slot, resolved.use, resolved.meta);
    };

    // The bits of the float `v`.
    auto f32_bits = [](float v) -> uint32_t {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        return bits;
    };

    // --- Batch 1F helpers -------------------------------------------------

    auto unary_f32 = [&](dxil::V x, uint32_t op) -> dxil::V {
        return mod.EmitCall(cur, ensure_unary_f32(), {mod.I32(op), x});
    };
    auto binary_f32 = [&](uint32_t op, dxil::V a, dxil::V b) -> dxil::V {
        return mod.EmitCall(cur, ensure_binary_f32(), {mod.I32(op), a, b});
    };
    auto tertiary_f32 = [&](uint32_t op, dxil::V a, dxil::V b, dxil::V c) -> dxil::V {
        return mod.EmitCall(cur, ensure_tertiary_f32(), {mod.I32(op), a, b, c});
    };
    auto as_f32 = [&](dxil::V bits) -> dxil::V {
        return mod.EmitCast(cur, dxil::Cast::Bitcast, bits, f32_t);
    };
    auto as_i32 = [&](dxil::V f) -> dxil::V {
        return mod.EmitCast(cur, dxil::Cast::Bitcast, f, i32_t);
    };
    // The raw register bits of a value the ISA reads as a bit pattern. A value
    // the builder holds as an f32 (an interpolated input, a sampled lane) is
    // bitcast to the i32 its bits live in, so the 16-bit extractions below read
    // the same register bytes the hardware reads. A value already held as an
    // i32 passes through unchanged, so every module whose sources were
    // integer-typed lifts exactly as it did before.
    auto reg_bits = [&](dxil::V v) -> dxil::V {
        return mod.TypeOf(v) == f32_t ? as_i32(v) : v;
    };
    auto float_const = [&](float f) -> dxil::V { return mod.F32Bits(F32BitsOf(f)); };

    // Whether the float `f` is a NaN, by its bits: an unordered compare may be
    // folded away where nothing reads its result.
    auto is_nan_f32 = [&](dxil::V f) -> dxil::V {
        const dxil::V abs = mod.EmitBin(cur, dxil::Bin::And, as_i32(f), mod.I32(0x7FFFFFFFu));
        return mod.EmitCmp(cur, dxil::pred::kUgtI, abs, mod.I32(0x7F800000u));
    };

    // The result of a float operation on its way out: the output modifiers of
    // the ISA (VOP3 `omod` multiplies by 1, 2, 4 or a half; `clamp` saturates
    // to [0, 1], NaN giving 0), then the bits the IR keeps.
    auto f32_result = [&](const IrInst& inst, dxil::V f) -> dxil::V {
        if (const auto* v = std::get_if<ValuFields>(&inst.fields)) {
            if (v->omod != 0u) {
                static constexpr std::array<float, 4> kFactor = {1.0f, 2.0f, 4.0f, 0.5f};
                const float k = kFactor[(v->omod > 3u) ? 3u : v->omod];
                f = mod.EmitBin(cur, dxil::Bin::Mul, f, float_const(k));
            }
            if (v->clamp) {
                // `dx.op.unary.f32` op 7 is the saturate: 0 below, 1 above, and
                // 0 for a NaN.
                f = unary_f32(f, 7u);
            }
        }
        return as_i32(f);
    };

    // The hardware's maximum (`max`) or minimum of two floats: DXIL's FMax and
    // FMin, but -0 orders below +0 (RDNA2's `v_max_f32`), where the compare and
    // select DXIL specifies gives either zero.
    auto max_min = [&](dxil::V a, dxil::V b, bool max) -> dxil::V {
        const dxil::V r = binary_f32(max ? 35u : 36u, a, b);
        const dxil::V ia = as_i32(a);
        const dxil::V ib = as_i32(b);
        const dxil::V either = mod.EmitBin(cur, dxil::Bin::Or, ia, ib);
        const dxil::V magnitude = mod.EmitBin(cur, dxil::Bin::And, either, mod.I32(0x7FFFFFFFu));
        const dxil::V zeros = mod.EmitCmp(cur, dxil::pred::kEq, magnitude, mod.I32(0));
        // Of two zeros, +0 unless both are -0 (max), -0 unless neither (min).
        const dxil::V sign = mod.EmitBin(cur, max ? dxil::Bin::And : dxil::Bin::Or, ia, ib);
        return mod.EmitSelect(cur, zeros, as_f32(sign), r);
    };

    // `x` (a float) as the nearest f16 in the low half of an i32.
    auto to_f16 = [&](dxil::V f) -> dxil::V {
        return mod.EmitCall(cur, ensure_legacy_f32_to_f16(), {mod.I32(130), f});
    };
    auto from_f16 = [&](dxil::V h) -> dxil::V {
        return mod.EmitCall(cur, ensure_legacy_f16_to_f32(), {mod.I32(131), h});
    };

    // Sine, or cosine, of an angle in turns, as the hardware takes it: the
    // whole turns come off first (`x - round_even(x)`, exact), so a large angle
    // keeps its fraction.  A zero passes unreduced (the sine of -0 is -0), and
    // the sine of a half turn and the cosine of a quarter turn are exactly +0,
    // where the host's function of the rounded angle gives about 1e-7.
    auto trig_turns = [&](dxil::V x, bool cosine) -> dxil::V {
        const dxil::V whole = unary_f32(x, 26u);
        const dxil::V part0 = mod.EmitBin(cur, dxil::Bin::Sub, x, whole);
        const dxil::V is_zero = mod.EmitCmp(cur, dxil::pred::kOeq, x, float_const(0.0f));
        const dxil::V part = mod.EmitSelect(cur, is_zero, x, part0);
        const dxil::V angle = mod.EmitBin(cur, dxil::Bin::Mul, part, float_const(kTwoPi));
        const dxil::V r = unary_f32(angle, cosine ? 12u : 13u);
        const dxil::V size = unary_f32(part, 6u);
        const dxil::V exact =
            mod.EmitCmp(cur, dxil::pred::kOeq, size, float_const(cosine ? 0.25f : 0.5f));
        return mod.EmitSelect(cur, exact, float_const(0.0f), r);
    };

    // `fract` as the hardware gives it: any value in (threshold, 1) comes back
    // as `below_one`, one step of the last place lower than 1.
    auto fract_f32 = [&](dxil::V a, float threshold, float below_one) -> dxil::V {
        const dxil::V r = unary_f32(a, 22u);
        const dxil::V over = mod.EmitCmp(cur, dxil::pred::kOge, r, float_const(threshold));
        return mod.EmitSelect(cur, over, float_const(below_one), r);
    };

    // The median of three, as the hardware gives it: with a NaN among them the
    // minimum of the three (the host's minimum skips NaNs).
    auto med3 = [&](dxil::V a, dxil::V b, dxil::V third) -> dxil::V {
        const dxil::V lo = max_min(a, b, false);
        const dxil::V hi = max_min(a, b, true);
        const dxil::V t = max_min(third, lo, true);
        const dxil::V m = max_min(t, hi, false);
        const dxil::V bad = mod.EmitBin(
            cur, dxil::Bin::Or, is_nan_f32(a),
            mod.EmitBin(cur, dxil::Bin::Or, is_nan_f32(b), is_nan_f32(third)));
        const dxil::V least = max_min(max_min(a, b, false), third, false);
        return mod.EmitSelect(cur, bad, least, m);
    };

    // The bits of the 16-bit source `k` of a 16-bit operation, in the low half
    // of an i32: `op_sel` picks the high half of the register, and an inline
    // float constant is an f16 value there.
    auto half_src = [&](const IrInst& inst, const ValuFields& v, uint32_t k) -> dxil::V {
        if (k >= v.src.size()) return mod.I32(0);
        const Operand& op = v.src[k];
        if (op.kind == Operand::Kind::Const && op.code >= 240u && op.code <= 248u) {
            return mod.I32(InlineF16Bits(op.code));
        }
        dxil::V x = reg_bits(read_op(cur, inst, op));
        if (((v.opsel >> k) & 1u) != 0u) {
            x = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(16));
        }
        return mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu));
    };

    // A 16-bit float source as an f32 (exact), with its abs and neg modifiers.
    auto half_fsrc = [&](const IrInst& inst, const ValuFields& v, uint32_t k) -> dxil::V {
        dxil::V f = from_f16(half_src(inst, v, k));
        if (((v.abs >> k) & 1u) != 0u) f = unary_f32(f, 6u);
        if (((v.neg >> k) & 1u) != 0u) {
            f = mod.EmitBin(cur, dxil::Bin::Sub, mod.F32Bits(0x80000000u), f);
        }
        return f;
    };

    // A 16-bit integer source, zero- or sign-extended to an i32.
    auto half_src_u32 = [&](const IrInst& inst, const ValuFields& v, uint32_t k) -> dxil::V {
        return half_src(inst, v, k);
    };
    auto half_src_i32 = [&](const IrInst& inst, const ValuFields& v, uint32_t k) -> dxil::V {
        const dxil::V x = half_src(inst, v, k);
        const dxil::V k16 = mod.I32(16);
        return mod.EmitBin(cur, dxil::Bin::AShr, mod.EmitBin(cur, dxil::Bin::Shl, x, k16), k16);
    };

    // Writes a 16-bit result (`x`, bits 0-15) into one half of the destination
    // and keeps the other half.
    auto write_half = [&](const IrInst& inst, const ValuFields& v, dxil::V x, bool high) {
        if (!v.dst.has_value()) return;
        const dxil::V old = reg_bits(read_op(cur, inst, *v.dst));
        const dxil::V bits = mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu));
        dxil::V placed = bits;
        dxil::V keep = mod.I32(0xFFFF0000u);
        if (high) {
            placed = mod.EmitBin(cur, dxil::Bin::Shl, bits, mod.I32(16));
            keep = mod.I32(0x0000FFFFu);
        }
        const dxil::V kept = mod.EmitBin(cur, dxil::Bin::And, old, keep);
        if (!inst.writes.empty()) {
            val_map[inst.writes[0].second] = mod.EmitBin(cur, dxil::Bin::Or, kept, placed);
        }
    };

    // --- Batch 1F: 64-bit scalars -----------------------------------------

    const dxil::Ty i64_t = mod.Int(64);

    // The `h`-th dword of the 64-bit scalar operand `op` names.
    auto read_sop_half = [&](const IrInst& inst, const Operand& op, uint32_t h) -> dxil::V {
        if (op.kind == Operand::Kind::Scalar && op.code != kOperandNull && op.dwords > h) {
            for (const auto& [r, sv] : inst.reads) {
                if (r == Reg::S(static_cast<uint8_t>(op.code + h))) return get_val(sv, i32_t);
            }
            return mod.I32(0);
        }
        return read_op(cur, inst, op);
    };

    // The 64-bit value of the pair (low dword, high dword).
    auto join_u64 = [&](dxil::V lo, dxil::V hi) -> dxil::V {
        const dxil::V a = mod.EmitCast(cur, dxil::Cast::ZExt, lo, i64_t);
        const dxil::V b = mod.EmitCast(cur, dxil::Cast::ZExt, hi, i64_t);
        const dxil::V sh = mod.IntConst(i64_t, 32);
        return mod.EmitBin(cur, dxil::Bin::Or, a, mod.EmitBin(cur, dxil::Bin::Shl, b, sh));
    };
    auto split_u64 = [&](dxil::V x, dxil::V& lo, dxil::V& hi) {
        const dxil::V sh = mod.IntConst(i64_t, 32);
        lo = mod.EmitCast(cur, dxil::Cast::Trunc, x, i32_t);
        hi = mod.EmitCast(cur, dxil::Cast::Trunc, mod.EmitBin(cur, dxil::Bin::LShr, x, sh), i32_t);
    };

    // The two dwords a 64-bit scalar instruction writes, in the order its
    // destination operand names them.
    auto write_sop_pair = [&](const IrInst& inst, dxil::V lo, dxil::V hi) {
        if (inst.writes.size() >= 2) {
            val_map[inst.writes[0].second] = lo;
            val_map[inst.writes[1].second] = hi;
        } else if (!inst.writes.empty()) {
            val_map[inst.writes[0].second] = lo;
        }
    };

    // The SCC the scalar instruction reads, as an i1.
    auto scc_in = [&](const IrInst& inst) -> dxil::V {
        for (const auto& [r, sv] : inst.reads) {
            if (r.kind == Reg::Kind::Scc) return get_val(sv, i1_t);
        }
        return mod.Bool(false);
    };

    // The high dword of a 32 x 32-bit product.
    auto mul_hi = [&](dxil::V a, dxil::V b, bool is_signed) -> dxil::V {
        const dxil::Cast ext = is_signed ? dxil::Cast::SExt : dxil::Cast::ZExt;
        const dxil::V x = mod.EmitCast(cur, ext, a, i64_t);
        const dxil::V y = mod.EmitCast(cur, ext, b, i64_t);
        const dxil::V m = mod.EmitBin(cur, dxil::Bin::Mul, x, y);
        const dxil::V sh = mod.IntConst(i64_t, 32);
        return mod.EmitCast(cur, dxil::Cast::Trunc, mod.EmitBin(cur, dxil::Bin::LShr, m, sh), i32_t);
    };

    // `a + b + carry` or `a - b - borrow`, and whether it carried on.
    auto add_sub_carry = [&](bool add, dxil::V a, dxil::V b, dxil::V cin, dxil::V& out_carry) {        const dxil::Bin op = add ? dxil::Bin::Add : dxil::Bin::Sub;
        const dxil::V t = mod.EmitBin(cur, op, a, b);
        // Without a carry in: `a + b` wraps below `a`; `a - b` borrows when
        // `a < b`.
        dxil::V carry = add ? mod.EmitCmp(cur, dxil::pred::kUltI, t, a)
                            : mod.EmitCmp(cur, dxil::pred::kUltI, a, b);
        const dxil::V cin32 = mod.EmitCast(cur, dxil::Cast::ZExt, cin, i32_t);
        const dxil::V r = mod.EmitBin(cur, op, t, cin32);
        // The carry in carries on when the partial result is all ones (add)
        // or zero (sub).
        const dxil::V edge = mod.I32(add ? 0xFFFFFFFFu : 0u);
        const dxil::V at_edge = mod.EmitCmp(cur, dxil::pred::kEq, t, edge);
        const dxil::V more = mod.EmitBin(cur, dxil::Bin::And, cin, at_edge);
        out_carry = mod.EmitBin(cur, dxil::Bin::Or, carry, more);
        return r;
    };

    // --- Stage B5: the `_d16` half-word forms ------------------------------

    // The dword a `_d16` load writes: the 16 bits of the value in the half the
    // suffix names, and the half it does not name kept from the value the
    // destination register already held.  `high` is the `_d16_hi` suffix.
    auto d16_merge = [&](dxil::V old_dword, dxil::V value, bool high) -> dxil::V {
        const dxil::V bits =
            mod.EmitBin(cur, dxil::Bin::And, reg_bits(value), mod.I32(0xFFFFu));
        const dxil::V keep = mod.I32(high ? 0x0000FFFFu : 0xFFFF0000u);
        const dxil::V kept =
            mod.EmitBin(cur, dxil::Bin::And, reg_bits(old_dword), keep);
        if (!high) return mod.EmitBin(cur, dxil::Bin::Or, kept, bits);
        return mod.EmitBin(cur, dxil::Bin::Or, kept,
                           mod.EmitBin(cur, dxil::Bin::Shl, bits, mod.I32(16u)));
    };

    // The 16 bits a `_d16` load merges into the destination half, taken from
    // the dword `word` that holds the byte address `at`: the byte or short at
    // byte offset `at & 3`, truncated to its own width.  A signed byte form
    // sign-extends the 8 bits it read to the 16 it writes, which is what
    // `VDATA |= (INT8)mem` does, so 0x80 lands as 0xFF80 and not as 0x0080.
    auto d16_load_field = [&](dxil::V word, dxil::V at, bool is_short,
                              bool is_sbyte) -> dxil::V {
        const dxil::V sh = mod.EmitBin(
            cur, dxil::Bin::Shl,
            mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u)), mod.I32(3u));
        dxil::V field = mod.EmitBin(cur, dxil::Bin::LShr, word, sh);
        field = mod.EmitBin(cur, dxil::Bin::And, field,
                            mod.I32(is_short ? 0xFFFFu : 0xFFu));
        if (!is_short && is_sbyte) {
            const dxil::V k = mod.I32(24u);
            field = mod.EmitBin(cur, dxil::Bin::AShr,
                                mod.EmitBin(cur, dxil::Bin::Shl, field, k), k);
        }
        return field;
    };

    // The value a `store_*_d16_hi` form writes: the high half of the source
    // register, truncated to the store's width.  A store without the suffix
    // takes the low half, which is the plain form's own source operand.
    auto d16_store_value = [&](dxil::V source, bool is_short, bool high) -> dxil::V {
        dxil::V v = source;
        if (high) v = mod.EmitBin(cur, dxil::Bin::LShr, v, mod.I32(16u));
        return mod.EmitBin(cur, dxil::Bin::And, v, mod.I32(is_short ? 0xFFFFu : 0xFFu));
    };

    // The bits of the float nearest to `a / d`, `d = 2^w - 1`, for codes
    // `0 <= a < d` and `w <= 16`: what the console's buffer unit gives for a
    // normalized code.  `Q = floor(a * 2^32 / d) = a * K + floor(a * r / d)`
    // with `K = floor(2^32 / d)` and `r = 2^32 mod d`.
    auto norm_quotient = [&](size_t b, dxil::V a, uint32_t w) -> dxil::V {
        const uint64_t d = (1ull << w) - 1ull;
        const uint64_t kk = (1ull << 32) / d;
        const uint64_t r = (1ull << 32) % d;
        dxil::V q = mod.EmitBin(b, dxil::Bin::Mul, a, mod.I32(static_cast<uint32_t>(kk)));
        if (r != 1ull) {
            const dxil::V t = mod.EmitBin(b, dxil::Bin::Mul, a, mod.I32(static_cast<uint32_t>(r)));
            const dxil::V more =
                mod.EmitBin(b, dxil::Bin::UDiv, t, mod.I32(static_cast<uint32_t>(d)));
            q = mod.EmitBin(b, dxil::Bin::Add, q, more);
        }
        // The exponent of `q >> 8` gives the bits to drop (1 to 8); none
        // when `q` fits in 24 bits.
        const dxil::V k8 = mod.I32(8);
        dxil::V top = mod.EmitBin(b, dxil::Bin::LShr, q, k8);
        top = mod.EmitCast(b, dxil::Cast::UiToFp, top, f32_t);
        top = mod.EmitCast(b, dxil::Cast::Bitcast, top, i32_t);
        const dxil::V k23 = mod.I32(23);
        const dxil::V e = mod.EmitBin(b, dxil::Bin::LShr, top, k23);
        const dxil::V bias = mod.I32(127 + 15);
        dxil::V shift = mod.EmitBin(b, dxil::Bin::Sub, e, bias);
        const dxil::V zero = mod.I32(0);
        const dxil::V b24 = mod.I32(1u << 24);
        const dxil::V fits = mod.EmitCmp(b, dxil::pred::kUltI, q, b24);
        shift = mod.EmitSelect(b, fits, zero, shift);
        // Rounded up when the highest dropped bit is set: `a / d` is never
        // exact, so a dropped half is more than half, never a tie.
        const dxil::V one = mod.I32(1);
        const dxil::V up =
            mod.EmitBin(b, dxil::Bin::LShr, mod.EmitBin(b, dxil::Bin::Shl, q, one), shift);
        const dxil::V up1 = mod.EmitBin(b, dxil::Bin::And, up, one);
        const dxil::V m =
            mod.EmitBin(b, dxil::Bin::Add, mod.EmitBin(b, dxil::Bin::LShr, q, shift), up1);
        const dxil::V f = mod.EmitCast(b, dxil::Cast::UiToFp, m, f32_t);
        const dxil::V b95 = mod.I32(127 - 32);
        dxil::V scale = mod.EmitBin(b, dxil::Bin::Add, shift, b95);
        scale = mod.EmitBin(b, dxil::Bin::Shl, scale, k23);
        scale = mod.EmitCast(b, dxil::Cast::Bitcast, scale, f32_t);
        const dxil::V fs = mod.EmitBin(b, dxil::Bin::Mul, f, scale);
        return mod.EmitCast(b, dxil::Cast::Bitcast, fs, i32_t);
    };

    // `n` dwords read from the raw buffer `h` at the byte `off`.
    // The two coordinates a raw access hands dxil.dll: a raw view's byte
    // address and no element offset (which must be undefined), or - for a
    // structured view, whose handle states its stride - the element index and
    // the byte offset within that element.
    auto buffer_coords = [&](size_t b, const dxil::V& off, uint32_t stride,
                             dxil::V& index, dxil::V& element_offset) {
        if (stride == 0u) {
            index = off;
            element_offset = mod.Undef(i32_t);
            return;
        }
        index = mod.EmitBin(b, dxil::Bin::UDiv, off, mod.I32(stride));
        element_offset = mod.EmitBin(b, dxil::Bin::URem, off, mod.I32(stride));
    };
    auto load_raw_dwords = [&](size_t b, const dxil::V& h, const dxil::V& off, uint32_t n,
                               uint32_t stride = 0u) {
        std::vector<dxil::V> out;
        for (uint32_t k = 0; k < n; ++k) {
            const dxil::V at = (k == 0u)
                                   ? off
                                   : mod.EmitBin(b, dxil::Bin::Add, off, mod.I32(4u * k));
            dxil::V index{};
            dxil::V element_offset{};
            buffer_coords(b, at, stride, index, element_offset);
            // The mask is the channel mask: bit 0 selects value0, so one
            // dword is `1`, not the four-byte mask the console instruction
            // carries.  A mask of `0xF` reads four dwords and extracts the
            // first.
            const dxil::V r = mod.EmitCall(
                b, ensure_raw_buf_load(),
                {mod.I32(139), h, index, element_offset, mod.I8(0x1), mod.I32(4)});
            // `dx.types.ResRet.i32` holds the dword as it is.
            out.push_back(mod.EmitExtract(b, r, 0));
        }
        return out;
    };

    // A raw-buffer dword store into the buffer `h` at byte `off`.  The mask
    // names the value channels the store writes, one bit per dword, so a
    // single-dword store is `0x1` (a mask of `0xF` writes value0 plus the three
    // zero channels, which lands three extra dwords after the access) and
    // `align` is the least the console aligns the access to.  dxil.dll is exact
    // about the middle operands: a raw access carries no element offset (it
    // must be undefined) and the value channels the mask does not select must
    // be undefined too, because dxil.dll checks that the defined value mask
    // equals the write mask.
    auto store_raw_dword = [&](size_t b, const dxil::V& h, const dxil::V& off,
                               const dxil::V& val, uint32_t align, uint32_t stride = 0u) {
        dxil::V index{};
        dxil::V element_offset{};
        buffer_coords(b, off, stride, index, element_offset);
        const dxil::V unused = mod.Undef(i32_t);
        mod.EmitCall(b, ensure_raw_buf_store(),
                     {mod.I32(140), h, index, element_offset, val, unused, unused, unused,
                      mod.I8(0x1), mod.I32(align)});
    };

    // A narrow raw store: the mask names exactly the components the store has,
    // and dxil.dll checks the mask against the channels that are defined, so a
    // store of one byte or one short hands over one component per masked byte and
    // leaves the rest undefined.  To be exact we do a read-modify-write: read the
    // enclosing dword, splice the new bytes into it, and write the whole dword
    // back so adjacent bytes are preserved.
    auto store_raw_narrow = [&](size_t b, const dxil::V& h, const dxil::V& off,
                                const dxil::V& val, uint32_t bytes, uint32_t align,
                                uint32_t stride = 0u) {
        // Base dword address (byte address rounded down to a dword).
        const dxil::V base = mod.EmitBin(b, dxil::Bin::And, off, mod.I32(0xFFFFFFCu));
        if (bytes >= 4u) {
            // A full dword names every byte, so there is no field to keep and no
            // shift to make: the value is the merged dword.  (The field mask of a
            // four-byte field is 1 << 32, which a dword cannot hold and a shift
            // by 32 does not mean.)
            store_raw_dword(b, h, base, val, align, stride);
            return;
        }
        const dxil::V old_dword = load_raw_dwords(b, h, base, 1u, stride)[0];
        // Byte lane within the dword (0-3) and the bit shift for the field.
        const dxil::V lane = mod.EmitBin(b, dxil::Bin::And, off, mod.I32(3));
        const dxil::V shift = mod.EmitBin(b, dxil::Bin::Shl, lane, mod.I32(3));
        // Mask of the field the store writes: (1 << (bytes*8)) - 1, which for the
        // widths this path can name (one to three bytes) is a dword constant.
        const uint32_t field_bits = bytes * 8u;
        const uint32_t field = (field_bits >= 32u) ? UINT32_MAX : ((1u << field_bits) - 1u);
        const dxil::V field_mask = mod.I32(field);
        const dxil::V keep_mask = mod.EmitBin(
            b, dxil::Bin::Xor, mod.I32(UINT32_MAX),
            mod.EmitBin(b, dxil::Bin::Shl, field_mask, shift));
        const dxil::V new_field = mod.EmitBin(b, dxil::Bin::And, val, field_mask);
        const dxil::V new_field_shifted = mod.EmitBin(b, dxil::Bin::Shl, new_field, shift);
        const dxil::V merged = mod.EmitBin(
            b, dxil::Bin::Or,
            mod.EmitBin(b, dxil::Bin::And, old_dword, keep_mask),
            new_field_shifted);
        store_raw_dword(b, h, base, merged, align, stride);
    };

    // The byte count of a store's write mask, for the masks a console store
    // names: one byte, two bytes or the whole dword.  A packed 24- or 64-bit
    // format can produce a mask that is none of the three, and the store paths
    // refuse it rather than writing some of the bytes it names.
    auto store_mask_bytes = [](uint8_t mask) -> std::optional<uint32_t> {
        if (mask == 0x1u) return 1u;
        if (mask == 0x3u) return 2u;
        if (mask == 0xFu) return 4u;
        return std::nullopt;
    };

    // The shape of a scratch (spill) access: the element it moves and how many
    // dwords the access spans.
    enum class ScratchShape { Dword, Ubyte, Sbyte, Ushort, Sshort };
    auto scratch_shape = [](std::string_view op) {
        ScratchShape shape = ScratchShape::Dword;
        if (op.find("_ubyte") != std::string_view::npos) shape = ScratchShape::Ubyte;
        else if (op.find("_sbyte") != std::string_view::npos) shape = ScratchShape::Sbyte;
        else if (op.find("_ushort") != std::string_view::npos) shape = ScratchShape::Ushort;
        else if (op.find("_sshort") != std::string_view::npos) shape = ScratchShape::Sshort;
        uint32_t count = 1;
        if (op.find("dwordx4") != std::string_view::npos) count = 4;
        else if (op.find("dwordx3") != std::string_view::npos) count = 3;
        else if (op.find("dwordx2") != std::string_view::npos) count = 2;
        return std::pair{shape, count};
    };

    // Scratch (spill) memory is per-thread private space.  The lifted module
    // reaches it through a UAV raw buffer, the spill arena, which the runtime
    // binds at this register; the console's global memory takes register 0 of
    // the same class.  A scratch access is the spill base the scalar address
    // names plus the per-thread byte offset the vector address holds plus the
    // immediate offset, and the console's pointers are 32 bits wide, so the
    // low half of the base is the byte the access is at.
    constexpr uint32_t kScratchSlot = 1u;
    auto scratch_load = [&](const IrInst&, std::string_view op,
                            const dxil::V& at) -> std::vector<dxil::V> {
        record_binding(7u, 11u, kScratchSlot);  // UAV
        const dxil::V h = make_handle(cur, 1u, kScratchSlot, nullptr, nullptr);
        const auto [shape, count] = scratch_shape(op);
        std::vector<dxil::V> vals = load_raw_dwords(cur, h, at, count);
        const dxil::V byte = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
        const dxil::V shift = mod.EmitBin(cur, dxil::Bin::Shl, byte, mod.I32(3u));
        switch (shape) {
            case ScratchShape::Ubyte:
                vals = {mod.EmitBin(cur, dxil::Bin::LShr, vals[0], shift)};
                break;
            case ScratchShape::Sbyte: {
                const dxil::V x = mod.EmitBin(cur, dxil::Bin::LShr, vals[0], shift);
                const dxil::V t = mod.EmitBin(cur, dxil::Bin::Shl, x, mod.I32(24));
                vals = {mod.EmitBin(cur, dxil::Bin::AShr, t, mod.I32(24))};
                break;
            }
            case ScratchShape::Ushort: {
                const dxil::V t = mod.EmitBin(cur, dxil::Bin::LShr, vals[0], shift);
                vals = {mod.EmitBin(cur, dxil::Bin::And, t, mod.I32(0xFFFFu))};
                break;
            }
            case ScratchShape::Sshort: {
                const dxil::V t = mod.EmitBin(cur, dxil::Bin::LShr, vals[0], shift);
                const dxil::V m = mod.EmitBin(cur, dxil::Bin::And, t, mod.I32(0xFFFFu));
                const dxil::V s = mod.EmitBin(cur, dxil::Bin::Shl, m, mod.I32(16));
                vals = {mod.EmitBin(cur, dxil::Bin::AShr, s, mod.I32(16))};
                break;
            }
            case ScratchShape::Dword:
                break;
        }
        return vals;
    };
    auto scratch_store = [&](std::string_view op, const dxil::V& at,
                             const std::vector<dxil::V>& data) {
        if (data.empty()) return;
        record_binding(7u, 11u, kScratchSlot);  // UAV
        const dxil::V h = make_handle(cur, 1u, kScratchSlot, nullptr, nullptr);
        const auto [shape, count] = scratch_shape(op);
        const uint8_t mask = (shape == ScratchShape::Dword) ? 0xFu
                           : (shape == ScratchShape::Ubyte || shape == ScratchShape::Sbyte)
                                 ? 0x1u
                                 : 0x3u;
        const uint32_t align = (shape == ScratchShape::Dword) ? 4u
                             : (shape == ScratchShape::Ubyte || shape == ScratchShape::Sbyte)
                                   ? 1u
                                   : 2u;
        for (uint32_t k = 0; k < count; ++k) {
            dxil::V off = at;
            if (k != 0u) off = mod.EmitBin(cur, dxil::Bin::Add, at, mod.I32(4u * k));
            const dxil::V val = data[k < data.size() ? k : data.size() - 1u];
            if (mask == 0xFu) {
                store_raw_dword(cur, h, off, val, align);
            } else {
                // A scratch access's shape only ever names one byte, two bytes
                // or a whole dword, so the mask is one of the three.
                store_raw_narrow(cur, h, off, val, *store_mask_bytes(mask), align);
            }
        }
    };

    // The input signature element a vertex input reads, added on first use.
    // The record's input-signature blob names one element per stream offset,
    // and the element's place in the list is what `dx.op.loadInput`'s id
    // names.  A vertex program's inputs take one row each.
    auto vertex_input_element = [&](const rdna2::CacheInputElement& element) -> uint32_t {
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (inputs[i].name == element.name && inputs[i].index == element.index) {
                return static_cast<uint32_t>(i);
            }
        }
        dxil::SigElement se{};
        se.name = element.name;
        se.index = element.index;
        se.kind = 0u;  // arbitrary
        se.comp = 9u;  // f32
        se.interp = 0u;
        se.row = static_cast<uint32_t>(inputs.size());
        se.col = 0u;
        se.cols = 4u;
        se.usage = 0xFu;
        inputs.push_back(std::move(se));
        return static_cast<uint32_t>(inputs.size() - 1u);
    };

    // The input signature element of attribute `attr`, added on first use.
    // Its place in the list is what `dx.op.loadInput`'s id names, and a pixel
    // shader's inputs take one 16-byte row each.
    auto input_element = [&](uint32_t attr, uint8_t interp) -> uint32_t {
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (inputs[i].index == attr) return static_cast<uint32_t>(i);
        }
        dxil::SigElement se{};
        se.name = "TEXCOORD";
        se.index = attr;
        se.kind = 0u;  // arbitrary
        se.comp = 9u;  // f32
        se.interp = interp;
        se.row = static_cast<uint32_t>(inputs.size());
        se.col = 0u;
        se.cols = 4u;
        se.usage = 0xFu;
        inputs.push_back(std::move(se));
        return static_cast<uint32_t>(inputs.size() - 1u);
    };

    // The dword at byte `byte` of the constant buffer `h`.
    auto cbuffer_dword_at = [&](size_t b, const dxil::V& h, uint32_t byte) -> dxil::V {
        const dxil::V r = mod.EmitCall(
            b, ensure_cbuf_load(), {mod.I32(59), h, mod.I32(byte >> 4)});
        return mod.EmitExtract(b, r, (byte >> 2) & 3u);
    };

    // One dword of a loaded constant-buffer row, selected by the run-time
    // component the byte address names.
    auto select_cbuf_component = [&](size_t b, const dxil::V& r,
                                     const dxil::V& comp) -> dxil::V {
        dxil::V x = mod.EmitExtract(b, r, 0);
        for (uint32_t j = 1; j < 4; ++j) {
            const dxil::V same = mod.EmitCmp(b, dxil::pred::kEq, comp, mod.I32(j));
            x = mod.EmitSelect(b, same, mod.EmitExtract(b, r, j), x);
        }
        return x;
    };

    // The dword at the byte address `at` of the constant buffer `h`: the row
    // is the address over sixteen, the dword the two bits after it.
    auto cbuffer_dword_v = [&](size_t b, const dxil::V& h, const dxil::V& at) -> dxil::V {
        const dxil::V row = mod.EmitBin(b, dxil::Bin::LShr, at, mod.I32(4));
        const dxil::V r = mod.EmitCall(b, ensure_cbuf_load(), {mod.I32(59), h, row});
        const dxil::V comp = mod.EmitBin(
            b, dxil::Bin::And, mod.EmitBin(b, dxil::Bin::LShr, at, mod.I32(2)), mod.I32(3));
        return select_cbuf_component(b, r, comp);
    };

    // The value of a buffer store in the format `info` says: the bits of
    // the dwords the store writes.
    auto format_store = [&](size_t b,
                            const IrInst& inst,
                            const Operand& data,
                            const BufferFormatInfo& info,
                            uint32_t channels) -> std::vector<dxil::V> {
        std::vector<dxil::V> out;
        for (uint32_t k = 0; k < channels; ++k) {
            // The store's data register may hold an f32 (an interpolated
            // input, a float ALU result); bitcast it to the i32 its bits live
            // in so the format conversion reads the same register bytes the
            // hardware reads.  An i32-held value passes through unchanged.
            const dxil::V v = reg_bits(read_vgpr_at(b, inst, data, k));
            const uint32_t width = info.bits[k];
            dxil::V bits = v;
            switch (info.numeric) {
                case FormatNumeric::kUnorm: {
                    // The value in [0, 1] scaled by the code's top.
                    const uint32_t top = (1u << width) - 1u;
                    const dxil::V f = mod.EmitCast(b, dxil::Cast::Bitcast, v, f32_t);
                    const dxil::V zero = mod.F32Bits(f32_bits(0.0f));
                    const dxil::V one = mod.F32Bits(f32_bits(1.0f));
                    const dxil::V c = mod.EmitSelect(
                        b, mod.EmitCmp(b, dxil::pred::kSlt, f, zero), zero, f);
                    const dxil::V cc = mod.EmitSelect(
                        b, mod.EmitCmp(b, dxil::pred::kOgt, c, one), one, c);
                    const dxil::V scaled =
                        mod.EmitBin(b, dxil::Bin::Mul, cc, mod.F32Bits(f32_bits(static_cast<float>(top))));
                    const dxil::V r = mod.EmitCast(b, dxil::Cast::FpToUi, scaled, i32_t);
                    bits = mod.EmitBin(b, dxil::Bin::And, r, mod.I32(top));
                    break;
                }
                case FormatNumeric::kSnorm: {
                    const uint32_t top = (1u << (width - 1u)) - 1u;
                    const dxil::V f = mod.EmitCast(b, dxil::Cast::Bitcast, v, f32_t);
                    const dxil::V neg_one = mod.F32Bits(f32_bits(-1.0f));
                    const dxil::V one = mod.F32Bits(f32_bits(1.0f));
                    const dxil::V lo = mod.EmitSelect(
                        b, mod.EmitCmp(b, dxil::pred::kSlt, f, neg_one), neg_one, f);
                    const dxil::V hi = mod.EmitSelect(
                        b, mod.EmitCmp(b, dxil::pred::kOgt, lo, one), one, lo);
                    const dxil::V scaled =
                        mod.EmitBin(b, dxil::Bin::Mul, hi, mod.F32Bits(f32_bits(static_cast<float>(top))));
                    const dxil::V r = mod.EmitCast(b, dxil::Cast::FpToSi, scaled, i32_t);
                    bits = mod.EmitBin(b, dxil::Bin::And, r, mod.I32(top));
                    break;
                }
                case FormatNumeric::kFloat: {
                    const dxil::V f = mod.EmitCast(b, dxil::Cast::Bitcast, v, f32_t);
                    const dxil::V h = mod.EmitCall(b, ensure_legacy_f32_to_f16(), {mod.I32(130), f});
                    bits = h;
                    break;
                }
                case FormatNumeric::kUscaled:
                case FormatNumeric::kSscaled:
                case FormatNumeric::kUint:
                case FormatNumeric::kSint: {
                    bits = v;
                    break;
                }
            }
            out.push_back(bits);
        }
        return out;
    };

    // The channels of the buffer format `format` read from the raw buffer
    // `h` at the byte `off`, converted as the format says.  `channels` is
    // how many the instruction wants.
    auto format_load = [&](size_t b,
                           const dxil::V& h,
                           const dxil::V& off,
                           uint8_t format,
                           uint32_t channels) -> std::vector<dxil::V> {
        std::vector<dxil::V> out;
        const auto info = LookupBufferFormat(format);
        if (!info) return out;
        uint32_t total = 0;
        for (uint32_t i = 0; i < info->channels; ++i) total += info->bits[i];
        std::vector<dxil::V> words;
        if (total < 32u) {
            // A byte or half inside the dword that holds it.
            const dxil::V at = mod.EmitBin(b, dxil::Bin::And, off, mod.I32(~3u));
            const dxil::V w = load_raw_dwords(b, h, at, 1u)[0];
            const dxil::V byte = mod.EmitBin(b, dxil::Bin::And, off, mod.I32(3u));
            const dxil::V sh = mod.EmitBin(b, dxil::Bin::Shl, byte, mod.I32(3u));
            words.push_back(mod.EmitBin(b, dxil::Bin::LShr, w, sh));
        } else {
            words = load_raw_dwords(b, h, off, total / 32u);
        }
        uint32_t at_bit = 0;
        for (uint32_t i = 0; i < info->channels; ++i) {
            const uint32_t w = info->bits[i];
            const dxil::V word = words.at(at_bit / 32u);
            dxil::V field = word;
            if (w != 32u) {
                const dxil::V sh = mod.I32(at_bit % 32u);
                const dxil::V t = mod.EmitBin(b, dxil::Bin::LShr, word, sh);
                const dxil::V m = mod.I32((1u << w) - 1u);
                field = mod.EmitBin(b, dxil::Bin::And, t, m);
            }
            at_bit += w;
            // Sign-extended from the field's top bit.
            const auto signed_value = [&]() -> dxil::V {
                if (w == 32u) return field;
                const dxil::V k = mod.I32(32u - w);
                const dxil::V t = mod.EmitBin(b, dxil::Bin::Shl, field, k);
                return mod.EmitBin(b, dxil::Bin::AShr, t, k);
            };
            const auto to_float = [&](dxil::V bits) -> dxil::V {
                return mod.EmitCast(b, dxil::Cast::Bitcast, bits, f32_t);
            };
            dxil::V x = field;
            switch (info->numeric) {
                case FormatNumeric::kUnorm: {
                    const uint32_t top = (1u << w) - 1u;
                    dxil::V q;
                    if (w <= 16u) {
                        q = to_float(norm_quotient(b, field, w));
                    } else {
                        const dxil::V f = mod.EmitCast(b, dxil::Cast::UiToFp, field, f32_t);
                        const dxil::V max = mod.F32Bits(f32_bits(static_cast<float>(top)));
                        q = mod.EmitBin(b, dxil::Bin::SDiv, f, max);
                    }
                    // A normalized format's ends are exactly 1.0 and -1.0.
                    const dxil::V at_top =
                        mod.EmitCmp(b, dxil::pred::kEq, field, mod.I32(top));
                    q = mod.EmitSelect(b, at_top, mod.F32Bits(0x3F800000u), q);
                    x = mod.EmitCast(b, dxil::Cast::Bitcast, q, i32_t);
                    break;
                }
                case FormatNumeric::kSnorm: {
                    const dxil::V s = signed_value();
                    const uint32_t top = (1u << (w - 1u)) - 1u;
                    dxil::V q;
                    if (w <= 17u) {
                        // The magnitude's quotient, signed.
                        const dxil::V zero = mod.I32(0);
                        const dxil::V sign = mod.I32(0x80000000u);
                        const dxil::V neg = mod.EmitCmp(b, dxil::pred::kSlt, s, zero);
                        const dxil::V minus = mod.EmitBin(b, dxil::Bin::Sub, zero, s);
                        const dxil::V m = mod.EmitSelect(b, neg, minus, s);
                        q = to_float(norm_quotient(b, m, w - 1u));
                        const dxil::V sgn = mod.EmitSelect(b, neg, sign, zero);
                        const dxil::V q_bits =
                            mod.EmitCast(b, dxil::Cast::Bitcast, q, i32_t);
                        q = mod.EmitCast(
                            b, dxil::Cast::Bitcast,
                            mod.EmitBin(b, dxil::Bin::Or, q_bits, sgn), f32_t);
                    } else {
                        const dxil::V f = mod.EmitCast(b, dxil::Cast::SiToFp, s, f32_t);
                        const dxil::V max = mod.F32Bits(f32_bits(static_cast<float>(top)));
                        q = mod.EmitBin(b, dxil::Bin::SDiv, f, max);
                    }
                    // The lowest value is -1.0 too, as is the one above it.
                    const dxil::V at_top = mod.EmitCmp(b, dxil::pred::kSge, s, mod.I32(top));
                    q = mod.EmitSelect(b, at_top, mod.F32Bits(0x3F800000u), q);
                    const dxil::V at_bottom =
                        mod.EmitCmp(b, dxil::pred::kSle, s, mod.I32(static_cast<uint32_t>(-top)));
                    q = mod.EmitSelect(b, at_bottom, mod.F32Bits(0xBF800000u), q);
                    x = mod.EmitCast(b, dxil::Cast::Bitcast, q, i32_t);
                    break;
                }
                case FormatNumeric::kUscaled: {
                    x = mod.EmitCast(b, dxil::Cast::Bitcast,
                                     mod.EmitCast(b, dxil::Cast::UiToFp, field, f32_t), i32_t);
                    break;
                }
                case FormatNumeric::kSscaled: {
                    x = mod.EmitCast(b, dxil::Cast::Bitcast,
                                     mod.EmitCast(b, dxil::Cast::SiToFp, signed_value(), f32_t),
                                     i32_t);
                    break;
                }
                case FormatNumeric::kUint: {
                    x = field;
                    break;
                }
                case FormatNumeric::kSint: {
                    x = signed_value();
                    break;
                }
                case FormatNumeric::kFloat: {
                    if (w == 32u) {
                        x = field;
                    } else {
                        // The unsigned 10- and 11-bit floats widen as a half.
                        const uint32_t k = HalfShift(w);
                        const dxil::V h = (k == 0u)
                                              ? field
                                              : mod.EmitBin(b, dxil::Bin::Shl, field, mod.I32(k));
                        const dxil::V f = mod.EmitCall(
                            b, ensure_legacy_f16_to_f32(), {mod.I32(131), h});
                        x = mod.EmitCast(b, dxil::Cast::Bitcast, f, i32_t);
                    }
                    break;
                }
            }
            out.push_back(x);
        }
        // The channels the instruction does not name are zero (the alpha one
        // is one for a float format).
        const bool is_float = info->numeric == FormatNumeric::kFloat;
        for (uint32_t k = static_cast<uint32_t>(out.size()); k < channels; ++k) {
            if (k == 3u && is_float) {
                out.push_back(mod.I32(0x3F800000u));
            } else {
                out.push_back(mod.I32(0));
            }
        }
        out.resize(std::min<uint32_t>(channels, static_cast<uint32_t>(out.size())));
        return out;
    };

    auto assign_first_write = [&](const IrInst& inst, dxil::V v) {
        if (!inst.writes.empty()) {
            val_map[inst.writes[0].second] = v;
        }
    };

    auto assign_scc_write = [&](const IrInst& inst, dxil::V cond_i1) {
        for (const auto& [r, sv] : inst.writes) {
            if (r.kind == Reg::Kind::Scc) {
                val_map[sv] = cond_i1;
            }
        }
    };

    // The carry a 32-bit add, subtract or multiply leaves behind.  A VOP3b form
    // names it as its own scalar destination and the VOP2 form writes VCC; the
    // bit is the carry's low bit and the register's other dwords are zero, which
    // is the all-ones-or-zero mask the compares write there.
    auto assign_carry_write = [&](const IrInst& inst, const Operand& carry,
                                  dxil::V cond_i1) {
        if (carry.kind != Operand::Kind::Scalar) return;
        const dxil::V mask = mod.EmitSelect(cur, cond_i1, mod.I32(UINT32_MAX), mod.I32(0));
        for (uint8_t h = 0; h < std::max<uint8_t>(1u, carry.dwords); ++h) {
            const Reg r = Reg::S(static_cast<uint8_t>(carry.code + h));
            for (const auto& [wr, sv] : inst.writes) {
                if (wr == r) val_map[sv] = h == 0u ? mask : mod.I32(0);
            }
        }
    };

    // --- Execution-mask data flow ------------------------------------------

    // How a `saveexec` or `wrexec` form combines the mask it found with the
    // mask it was given: the ISA's
    // `s_<and|or|xor>[_n1|_n2|n]_(save|wr)exec_b32/64` family, where `n1`
    // complements the source, `n2` complements the saved mask and a leading
    // `n` complements the result.  Both families share that predicate; a
    // `saveexec` form leaves the mask it found in its destination, while a
    // `wrexec` form leaves the mask it computed in EXEC and in the destination
    // alike.
    struct SaveMaskForm {
        dxil::Bin op = dxil::Bin::And;
        bool not_source = false;
        bool not_saved = false;
        bool not_result = false;
    };
    auto save_mask_form = [](std::string_view name) -> SaveMaskForm {
        static constexpr struct {
            const char* stem;
            SaveMaskForm form;
        } kForms[] = {
            {"and", {dxil::Bin::And, false, false, false}},
            {"andn1", {dxil::Bin::And, true, false, false}},
            {"andn2", {dxil::Bin::And, false, true, false}},
            {"or", {dxil::Bin::Or, false, false, false}},
            {"orn1", {dxil::Bin::Or, true, false, false}},
            {"orn2", {dxil::Bin::Or, false, true, false}},
            {"xor", {dxil::Bin::Xor, false, false, false}},
            {"nand", {dxil::Bin::And, false, false, true}},
            {"nor", {dxil::Bin::Or, false, false, true}},
            {"xnor", {dxil::Bin::Xor, false, false, true}},
        };
        const size_t save_at = name.find("saveexec");
        const size_t wre_at = name.find("wrexec");
        const size_t end = save_at != std::string_view::npos ? save_at : wre_at;
        if (end == std::string_view::npos || end < 3u) return SaveMaskForm{};
        const std::string_view stem = name.substr(2, end - 3u);
        for (const auto& form : kForms) {
            if (stem == form.stem) return form.form;
        }
        return SaveMaskForm{};
    };

    auto not_bits = [&](size_t b, dxil::V v) -> dxil::V {
        return mod.EmitBin(b, dxil::Bin::Xor, v, mod.I32(0xFFFFFFFFu));
    };

    // A mask register's dwords as one predicate: true while a bit of them is
    // set, i.e. while a lane is active somewhere in the wave.  The value is the
    // one the instruction reads, so the mask a branch tests is the one that
    // reaches it — through a saved copy, a restore and a loop's back edge
    // alike — rather than one mask kept for the whole program.
    auto mask_active = [&](size_t b, const IrInst& inst, uint8_t first, uint8_t dwords)
        -> std::optional<dxil::V> {
        std::optional<dxil::V> any;
        for (uint8_t k = 0; k < dwords; ++k) {
            const Reg reg = Reg::S(static_cast<uint8_t>(first + k));
            for (const auto& [read_reg, read_value] : inst.reads) {
                if (read_reg != reg) continue;
                const dxil::V set =
                    mod.EmitCmp(b, dxil::pred::kNe, get_val(read_value, i32_t), mod.I32(0));
                any = any.has_value() ? mod.EmitBin(b, dxil::Bin::Or, *any, set) : set;
                break;
            }
        }
        return any;
    };
    const uint8_t mask_dwords = program.wave64 ? 2u : 1u;
    // Whether any lane of the wave is enabled where `inst` stands.
    auto exec_active = [&](size_t b, const IrInst& inst) -> dxil::V {
        return mask_active(b, inst, kOperandExec, mask_dwords).value_or(mod.Bool(true));
    };
    // Issue #1157: the console execution mask dword `k` (0 or 1) that reaches
    // `block`, as the dxil value that holds it.  The walk reads the block's own
    // phi for the mask, then the nearest dominating block that writes it, and
    // falls back to the program's entry value (every lane enabled).  A program
    // that never writes the mask therefore reads it as the whole wave.
    auto exec_dword_at = [&](size_t block, uint32_t k) -> dxil::V {
        const Reg exec_reg = Reg::S(static_cast<uint8_t>(kOperandExec + k));
        dxil::V entry = mod.I32(0xFFFFFFFFu);
        for (const auto& [reg, ssa_val] : ir.inputs) {
            if (reg != exec_reg) continue;
            auto it = val_map.find(ssa_val);
            if (it != val_map.end()) entry = it->second;
        }
        for (size_t b = block; b != kNoBlock && b < ir.blocks.size();) {
            for (const auto& phi : ir.blocks[b].phis) {
                if (phi.reg != exec_reg) continue;
                auto it = val_map.find(phi.value);
                if (it != val_map.end()) return it->second;
            }
            for (auto inst = ir.blocks[b].insts.rbegin();
                 inst != ir.blocks[b].insts.rend(); ++inst) {
                for (const auto& [reg, ssa_val] : inst->writes) {
                    if (reg != exec_reg) continue;
                    auto it = val_map.find(ssa_val);
                    if (it != val_map.end()) return it->second;
                }
            }
            const size_t idom = control_flow.dominator[b];
            if (idom == b || idom == kNoBlock) break;
            b = idom;
        }
        return entry;
    };
    // The mask one dword of a save or wrexec form computes from the dword the
    // instruction found in EXEC and the source dword it names.
    auto combine_exec_dword = [&](size_t b, dxil::V saved, dxil::V source,
                                  const SaveMaskForm& form) -> dxil::V {
        const dxil::V left = form.not_saved ? not_bits(b, saved) : saved;
        const dxil::V right = form.not_source ? not_bits(b, source) : source;
        dxil::V next = mod.EmitBin(b, form.op, left, right);
        if (form.not_result) next = not_bits(b, next);
        return next;
    };
    // Narrows the execution mask into the mask dwords the instruction writes,
    // taking each dword's source from the matching dword of `source`, and
    // answers whether a lane is left enabled, which is what the branch a
    // compiler puts after a save or wrexec form tests.  `out_next`, when given,
    // receives the computed mask dwords so a wrexec form can put them in its
    // destination.  A mask a compare writes is the same all-ones or zero word
    // its scalar form would put in a register.
    auto write_exec_mask = [&](size_t b, const IrInst& inst,
                               const std::array<dxil::V, 2>& source,
                               const SaveMaskForm& form,
                               std::array<dxil::V, 2>* out_next = nullptr) -> dxil::V {
        std::optional<dxil::V> any;
        if (out_next != nullptr) *out_next = {mod.I32(0), mod.I32(0)};
        for (const auto& [reg, value] : inst.writes) {
            if (reg.kind != Reg::Kind::S) continue;
            if (reg.index != kOperandExec && reg.index != kOperandExec + 1u) continue;
            const uint8_t half = static_cast<uint8_t>(reg.index - kOperandExec);
            dxil::V saved = mod.I32(0xFFFFFFFFu);  // no recorded read: every lane was on
            for (const auto& [read_reg, read_value] : inst.reads) {
                if (read_reg != reg) continue;
                saved = get_val(read_value, i32_t);
                break;
            }
            const dxil::V next = combine_exec_dword(b, saved, source[half & 1u], form);
            val_map[value] = next;
            if (out_next != nullptr) (*out_next)[half & 1u] = next;
            const dxil::V set = mod.EmitCmp(b, dxil::pred::kNe, next, mod.I32(0));
            any = any.has_value() ? mod.EmitBin(b, dxil::Bin::Or, *any, set) : set;
        }
        return any.value_or(mod.Bool(true));
    };
    // The execution mask as the instruction found it, before a save form
    // changes it: the dwords a `saveexec` puts in its destination, which is
    // what a restore (`s_mov_b64 exec, sdst`) puts back.
    auto read_exec_dwords = [&](const IrInst& inst) {
        std::array<dxil::V, 2> out{mod.I32(0xFFFFFFFFu), mod.I32(0xFFFFFFFFu)};
        for (uint8_t k = 0; k < mask_dwords; ++k) {
            const Reg reg = Reg::S(static_cast<uint8_t>(kOperandExec + k));
            for (const auto& [read_reg, read_value] : inst.reads) {
                if (read_reg != reg) continue;
                out[k] = get_val(read_value, i32_t);
                break;
            }
        }
        return out;
    };
    // Stores those dwords in the scalar destination a save form keeps them in:
    // as many as the destination names, so a `_b64` form takes both halves of
    // the mask and a `_b32` form the low one.
    auto assign_saved_exec = [&](const IrInst& inst, const Operand& dst,
                                 const std::array<dxil::V, 2>& exec) {
        if (dst.kind != Operand::Kind::Scalar || dst.code == kOperandNull) return;
        for (uint32_t k = 0; k < dst.dwords && k < 2u; ++k) {
            const Reg reg = Reg::S(static_cast<uint8_t>(dst.code + k));
            for (const auto& [write_reg, write_value] : inst.writes) {
                if (write_reg != reg) continue;
                val_map[write_value] = exec[k];
                break;
            }
        }
    };

    // --- Cross-lane lane numbering -----------------------------------------

    // The lane the host wave gives this invocation.
    auto host_lane_at = [&](size_t b) -> dxil::V {
        return mod.EmitCall(b, ensure_wave_lane_idx(), {mod.I32(111u)});
    };
    // The half of a paired wave the lowering is emitting for: a constant of the
    // emission, because the two halves are lowered one after the other into the
    // same block and the lane arithmetic only differs by 32.
    auto current_half = [&]() -> uint32_t { return val_map.half; };
    // The guest wave's lane number of the same invocation.  A wave32 host wave
    // in front of a wave64 program holds one half of the guest wave, and the
    // half is where the thread sits in its group, so the guest lane is the host
    // lane plus 32 when that bit is set.  The paired mapping knows the half it
    // is lowering instead of deriving it from the group, and its guest lane is
    // the host lane plus the half it runs.
    auto guest_lane_at = [&](size_t b) -> dxil::V {
        const dxil::V lane = host_lane_at(b);
        if (!emulate_wave64) return lane;
        if (paired_wave64) {
            // The host lane is the guest lane's low five bits, and the half
            // being lowered is the bit above them.
            return mod.EmitBin(b, dxil::Bin::Add, lane,
                               mod.I32(current_half() * kWave64HalfLanes));
        }
        const dxil::V flat = mod.EmitCall(b, ensure_flat_thread(), {mod.I32(96u)});
        const dxil::V half = mod.EmitBin(b, dxil::Bin::And,
                                        mod.EmitBin(b, dxil::Bin::LShr, flat, mod.I32(5u)),
                                        mod.I32(1u));
        return mod.EmitBin(b, dxil::Bin::Add, lane,
                           mod.EmitBin(b, dxil::Bin::Shl, half, mod.I32(5u)));
    };
    const uint32_t guest_lane_mask = WaveLaneMask(guest_wave);

    // Whether `idx` names a lane the host wave can read at all.  A read from an
    // invocation that is not active is not defined, so the wave's ballot is what
    // decides it; the console's own lane mask says the same about the lanes its
    // program left enabled.
    auto lane_is_active = [&](size_t b, dxil::V idx) -> dxil::V {
        const dxil::V ballot = mod.EmitCall(b, ensure_wave_ballot(), {mod.I32(116u), mod.Bool(true)});
        const dxil::V lo = mod.EmitExtract(b, ballot, 0u);
        const dxil::V hi = mod.EmitExtract(b, ballot, 1u);
        const dxil::V below = mod.EmitCmp(b, dxil::pred::kUltI, idx, mod.I32(32u));
        const dxil::V word = mod.EmitSelect(b, below, lo, hi);
        const dxil::V bit = mod.EmitBin(b, dxil::Bin::And, idx, mod.I32(31u));
        const dxil::V shifted = mod.EmitBin(b, dxil::Bin::LShr, word, bit);
        return mod.EmitCmp(b, dxil::pred::kNe,
                           mod.EmitBin(b, dxil::Bin::And, shifted, mod.I32(1u)), mod.I32(0u));
    };

    // The value an operand has in the other half of a paired wave.  Reading it
    // emits nothing - it is a lookup in the map the other half filled - so a
    // cross-half form can name both halves' copies in one expression.  In every
    // other mapping the two halves are the same map and this is the value the
    // thread already had.
    auto read_op_in_half = [&](size_t b, const IrInst& inst, const Operand& op,
                              uint32_t half) -> dxil::V {
        const uint8_t saved = val_map.half;
        val_map.half = static_cast<uint8_t>(half & 1u);
        const dxil::V v = read_op(b, inst, op);
        val_map.half = saved;
        return v;
    };
    // Whether a lane of the 64-lane guest wave satisfies a condition, over both
    // halves: what a branch condition and a mask test ask.  The two halves are
    // one wave, so a test that any lane matches is the two halves' tests or'ed
    // - a branch taken for the upper half alone would otherwise be taken for
    // the lower one too on the hardware, and never here.
    auto any_half = [&](size_t b, const auto& make) -> dxil::V {
        std::optional<dxil::V> out;
        for (uint32_t half = 0; half < halves; ++half) {
            val_map.half = static_cast<uint8_t>(half);
            const dxil::V v = make();
            out = out.has_value() ? mod.EmitBin(b, dxil::Bin::Or, *out, v) : v;
        }
        val_map.half = 0;
        return *out;
    };
    // The value of guest lane `guest_lane` of a register in the paired mapping:
    // a paired thread holds both halves' copies, so the read is one lane read of
    // each copy and the bit that names which half the lane is in.  DXIL's own
    // lane read stays inside the host wave, which is one half here.
    auto cross_half_value = [&](size_t b, dxil::V guest_lane, dxil::V lo, dxil::V hi) -> dxil::V {
        const dxil::V lane =
            mod.EmitBin(b, dxil::Bin::And, guest_lane, mod.I32(kWave64HalfLanes - 1u));
        const dxil::V upper = mod.EmitCmp(b, dxil::pred::kNe,
                                          mod.EmitBin(b, dxil::Bin::And, guest_lane,
                                                      mod.I32(kWave64HalfLanes)),
                                          mod.I32(0u));
        const dxil::V from_lo =
            mod.EmitCall(b, ensure_wave_read_at(), {mod.I32(117u), lo, lane});
        const dxil::V from_hi =
            mod.EmitCall(b, ensure_wave_read_at(), {mod.I32(117u), hi, lane});
        return mod.EmitSelect(b, upper, from_hi, from_lo);
    };
    // The value of the first active lane of a 64-lane wave, which is the low
    // half's first active lane whenever the low half still runs a lane.  The
    // paired thread does hold the upper half's copy, but whether that half has
    // a lane left is the guest's `exec` data, which the lowering does not track
    // as a live mask here; a whole-wave section (`s_or_saveexec -1`) enables
    // every lane of both halves before it reads, which is the case this stage
    // answers exactly.  The comment on `PairedFirstActiveHalf` in `rdna2_isa.h`
    // states the same rule over lane numbers.
    auto first_active_value = [&](size_t b, dxil::V lo) -> dxil::V {
        return mod.EmitCall(b, ensure_wave_read_first(), {mod.I32(118u), lo});
    };

    // What a lane modifier writes into the instruction's destination: the
    // source lane's value where the control reaches it and the lane is active
    // (always, when `fi` asks for an inactive lane to be fetched), a zero where
    // `bound_ctrl` asks for one and the destination's own value everywhere
    // else.
    //
    // The two ways a fetch can find nothing are separate rules of the ISA and
    // are kept apart here.  `bound_ctrl` speaks only about a source lane the
    // control does not reach - one past the end of a row a shift moved it
    // beyond - and asks for a zero there.  A source lane the control does reach
    // but that is not active is the `fi` bit's business alone: with `fi` clear
    // the destination keeps its own value whatever `bound_ctrl` says.
    auto permuted_value = [&](size_t b, dxil::V value, dxil::V src, dxil::V written,
                              dxil::V in_bounds, bool fi, bool bound_ctrl, dxil::V own) -> dxil::V {
        // A lane the control reaches, and that is active when the fetch is not
        // allowed to look at an inactive one.
        const dxil::V reachable =
            fi ? in_bounds
               : mod.EmitBin(b, dxil::Bin::And, in_bounds, lane_is_active(b, src));
        // The shuffle is only defined for a lane of the wave, so an index the
        // control does not reach reads lane zero and its result is discarded.
        const dxil::V read_at = mod.EmitSelect(b, reachable, src, mod.I32(0u));
        const dxil::V fetched =
            mod.EmitCall(b, ensure_wave_read_at(), {mod.I32(117u), value, read_at});
        // The destination's own value, except for a source lane outside the
        // control's reach under `bound_ctrl`, which is a zero.
        dxil::V miss = own;
        if (bound_ctrl) {
            const dxil::V out_of_bounds =
                mod.EmitBin(b, dxil::Bin::Xor, in_bounds, mod.Bool(true));
            miss = mod.EmitSelect(b, out_of_bounds, mod.I32(0u), own);
        }
        const dxil::V picked = mod.EmitSelect(b, reachable, fetched, miss);
        if (written == mod.Bool(true)) return picked;
        return mod.EmitSelect(b, written, picked, own);
    };

    // The wave's lanes as one select chain over the positions of a control's
    // group: the ISA module's table is the single description of what a control
    // selects, and this turns it into lane arithmetic.
    auto table_index = [&](size_t b, dxil::V lane, const DppLaneMap& map) -> dxil::V {
        const dxil::V pos = mod.EmitBin(b, dxil::Bin::And, lane, mod.I32(map.group - 1u));
        const dxil::V base = mod.EmitBin(
            b, dxil::Bin::And, lane,
            mod.I32(~static_cast<uint32_t>(map.group - 1u)));
        dxil::V off = mod.I32(map.offset[0]);
        for (uint8_t k = 1; k < map.group; ++k) {
            off = mod.EmitSelect(b, mod.EmitCmp(b, dxil::pred::kEq, pos, mod.I32(k)),
                                 mod.I32(map.offset[k]), off);
        }
        return mod.EmitBin(b, dxil::Bin::Or, base, off);
    };
    auto table_in_bounds = [&](size_t b, dxil::V lane, const DppLaneMap& map) -> dxil::V {
        bool all = true;
        for (uint8_t k = 0; k < map.group; ++k) all = all && map.in_bounds[k];
        if (all) return mod.Bool(true);
        const dxil::V pos = mod.EmitBin(b, dxil::Bin::And, lane, mod.I32(map.group - 1u));
        dxil::V ok = mod.Bool(map.in_bounds[0]);
        for (uint8_t k = 1; k < map.group; ++k) {
            ok = mod.EmitSelect(b, mod.EmitCmp(b, dxil::pred::kEq, pos, mod.I32(k)),
                                mod.Bool(map.in_bounds[k]), ok);
        }
        return ok;
    };

    // The first source of a data parallel primitive, permuted per lane, and the
    // refusals a control or an emulated wave deserves instead of a guess.
    auto prepare_dpp = [&](size_t b, const IrInst& inst, const ValuFields& v) -> Status {
        if (!v.dpp.has_value()) return Status::Ok();
        if (v.src.empty()) return Status::Ok();
        if (!v.dst.has_value() || v.dst->kind != Operand::Kind::Vector) {
            return Status::Error(
                StatusCode::UnsupportedFormat,
                "a DPP source on a form that writes a wave mask, which keeps no per-lane value");
        }
        DppLaneMap map{};
        bool fi = false;
        bool bound_ctrl = false;
        dxil::V written = mod.Bool(true);
        if (const auto* row = std::get_if<DppRow>(&*v.dpp)) {
            const std::optional<DppLaneMap> table = Dpp16LaneMap(row->ctrl);
            if (!table.has_value()) {
                return Status::Error(
                    StatusCode::UnsupportedFormat,
                    "a DPP control RDNA2 does not define (a wave shift, a row broadcast, "
                    "or a gfx11-only row_share/row_xmask)");
            }
            if (Dpp16IsIdentity(*row, guest_wave)) return Status::Ok();
            if (emulate_wave64 && !paired_wave64) {
                // The row mask names the guest wave's four rows.  In the split
                // emulation the upper two are the other host wave's rows, so a
                // mask that treats the halves differently would need a half the
                // destination lane does not know at compile time.  A paired
                // thread holds both halves, so its own lane number decides the
                // row and the mask is applied as written.
                if ((row->row_mask & 0x3u) != ((row->row_mask >> 2) & 0x3u)) {
                    return Status::Error(
                        StatusCode::UnsupportedFormat,
                        "a DPP row mask that differs between the halves of an emulated wave");
                }
            }
            map = *table;
            fi = row->fi;
            bound_ctrl = row->bound_ctrl;
            const dxil::V lane = guest_lane_at(b);
            auto mask_bit = [&](dxil::V index, uint32_t bits) -> dxil::V {
                return mod.EmitCmp(
                    b, dxil::pred::kNe,
                    mod.EmitBin(b, dxil::Bin::And,
                                mod.EmitBin(b, dxil::Bin::LShr, mod.I32(bits), index),
                                mod.I32(1u)),
                    mod.I32(0u));
            };
            const dxil::V row_bit = (row->row_mask == 0xFu)
                                        ? mod.Bool(true)
                                        : mask_bit(mod.EmitBin(b, dxil::Bin::LShr, lane, mod.I32(4u)),
                                                   row->row_mask);
            const dxil::V bank_bit =
                (row->bank_mask == 0xFu)
                    ? mod.Bool(true)
                    : mask_bit(mod.EmitBin(b, dxil::Bin::And,
                                           mod.EmitBin(b, dxil::Bin::LShr, lane, mod.I32(2u)),
                                           mod.I32(3u)),
                               row->bank_mask);
            written = (row->row_mask == 0xFu && row->bank_mask == 0xFu)
                          ? mod.Bool(true)
                          : mod.EmitBin(b, dxil::Bin::And, row_bit, bank_bit);
        } else {
            const auto& eight = std::get<DppLanes>(*v.dpp);
            if (Dpp8IsIdentity(eight, guest_wave)) return Status::Ok();
            // A DPP8 control carries no row, bank or bound control: it permutes
            // within the eight-lane group of every lane, so each destination
            // lane is written.
            map = Dpp8LaneMap(eight.sel);
            fi = eight.fi;
        }
        const dxil::V lane = guest_lane_at(b);
        dxil::V src = table_index(b, lane, map);
        const dxil::V in_bounds = table_in_bounds(b, lane, map);
        if (emulate_wave64) {
            // The source stays inside its 16-lane row, which is inside the host
            // wave the destination lane is in, so the host's own lane number is
            // the low five bits.
            src = mod.EmitBin(b, dxil::Bin::And, src, mod.I32(kWave64HalfLanes - 1u));
            if (hazard_read_mask) ++wave_lane_reads_masked;
        } else if (hazard_read_mask) {
            // Issue #644: the RDNA 2 wave-lane read mask rule. The read index is
            // masked to the guest wave's lane mask before `dx.op.waveReadLaneAt`,
            // the rule the ISA states for `v_readlane_b32`; the other read sites
            // already carry the mask. Off by default, so the module is the one
            // the tree emitted before the gate existed.
            src = mod.EmitBin(b, dxil::Bin::And, src, mod.I32(guest_lane_mask));
            ++wave_lane_reads_masked;
        }
        const dxil::V value = read_op(b, inst, v.src[0]);
        const dxil::V own = read_op(b, inst, *v.dst);
        dpp_override = DppOverride{permuted_value(b, value, src, written, in_bounds, fi,
                                                 bound_ctrl, own)};
        return Status::Ok();
    };

    // --- Batch 1F: LDS float minimum and maximum ---------------------------

    // What `ds_max_f32` (`max`) or `ds_min_f32` writes over the LDS dword
    // `mem` with the float bits `data`, as the hardware gives it (measured on
    // gfx1036): an sNaN, data first then memory, is written quieted;
    // otherwise a NaN loses to a number (two quiet NaNs give the data);
    // numbers compare as floats with -0 below +0.
    auto lds_float_pick = [&](dxil::V mem, dxil::V data, bool max) -> dxil::V {
        const dxil::V abs_mask = mod.I32(0x7FFFFFFFu);
        const dxil::V inf = mod.I32(0x7F800000u);
        const dxil::V quiet = mod.I32(0x00400000u);
        auto nan_of = [&](dxil::V x) -> dxil::V {
            const dxil::V m = mod.EmitBin(cur, dxil::Bin::And, x, abs_mask);
            return mod.EmitCmp(cur, dxil::pred::kUgtI, m, inf);
        };
        auto snan_of = [&](dxil::V x) -> dxil::V {
            const dxil::V n = nan_of(x);
            const dxil::V q = mod.EmitBin(cur, dxil::Bin::And, x, quiet);
            const dxil::V sig = mod.EmitCmp(cur, dxil::pred::kEq, q, mod.I32(0));
            return mod.EmitBin(cur, dxil::Bin::And, n, sig);
        };
        // A total order of the numbers as signed integers, -0 below +0:
        // the magnitude bits of a negative float reversed.
        auto key = [&](dxil::V x) -> dxil::V {
            const dxil::V sign = mod.EmitBin(cur, dxil::Bin::AShr, x, mod.I32(31));
            const dxil::V flip = mod.EmitBin(cur, dxil::Bin::And, sign, abs_mask);
            return mod.EmitBin(cur, dxil::Bin::Xor, x, flip);
        };
        const dxil::V dk = key(data);
        const dxil::V mk = key(mem);
        const dxil::V take = mod.EmitCmp(
            cur, max ? dxil::pred::kSgt : dxil::pred::kSlt, dk, mk);
        dxil::V r = mod.EmitSelect(cur, take, data, mem);
        const dxil::V dn = nan_of(data);
        const dxil::V mn = nan_of(mem);
        // One NaN: the number; two quiet NaNs: the data.
        r = mod.EmitSelect(cur, mn, data, r);
        const dxil::V both = mod.EmitBin(cur, dxil::Bin::And, dn, mn);
        const dxil::V only_data = mod.EmitBin(
            cur, dxil::Bin::And, dn,
            mod.EmitBin(cur, dxil::Bin::Xor, both, mod.Bool(true)));
        r = mod.EmitSelect(cur, only_data, mem, r);
        // Signalling NaNs win, quieted: the data's first.
        const dxil::V qm = mod.EmitBin(cur, dxil::Bin::Or, mem, quiet);
        r = mod.EmitSelect(cur, snan_of(mem), qm, r);
        const dxil::V qd = mod.EmitBin(cur, dxil::Bin::Or, data, quiet);
        return mod.EmitSelect(cur, snan_of(data), qd, r);
    };

    // A read-modify-write of the LDS dword at `ptr` as a compare-exchange
    // loop, which DXIL can express where it has no atomic: the dword less
    // `data` (`ds_sub_u32`), and the float minimum or maximum
    // (`ds_max_f32` / `ds_min_f32`).  The old dword comes back; the lowering
    // goes on in the loop's join block (`cur`).
    auto lds_rmw_loop = [&](dxil::V ptr, dxil::V data, bool is_sub, bool is_float, bool max) -> dxil::V {
        const size_t pre = cur;
        const dxil::V init = mod.EmitLoad(pre, ptr);
        const size_t loop_b = mod.NewBlock();
        const size_t exit_b = mod.NewBlock();
        mod.Terminate(pre, dxil::Term::Br(loop_b));
        const dxil::V phi = mod.EmitPhi(loop_b, i32_t);
        cur = loop_b;
        dxil::V next{};
        if (is_float) {
            next = lds_float_pick(phi, data, max);
        } else if (is_sub) {
            next = mod.EmitBin(loop_b, dxil::Bin::Sub, phi, data);
        } else {
            next = phi;
        }
        const dxil::V prev = mod.EmitCmpXchg(loop_b, ptr, phi, next);
        const dxil::V done = mod.EmitCmp(loop_b, dxil::pred::kEq, prev, phi);
        mod.SetPhi(phi, {{init, pre}, {prev, loop_b}});
        mod.Terminate(loop_b, dxil::Term::CondBr(done, exit_b, loop_b));
        cur = exit_b;
        return phi;
    };

    // The rest of the `ds_*` read-modify-writes, as the same compare-exchange
    // loop: the dword the data is taken off (`ds_rsub_u32`), the saturating
    // increment and decrement, the masked store-or (`ds_mskor_b32`: the dword
    // with the first source's bits replaced by the second's) and the float add.
    // The old dword comes back and the lowering goes on in the loop's join
    // block (`cur`).
    auto lds_rmw_other = [&](dxil::V ptr, dxil::V data, dxil::V operand,
                             std::string_view op) -> dxil::V {
        const size_t pre = cur;
        const dxil::V init = mod.EmitLoad(pre, ptr);
        const size_t loop_b = mod.NewBlock();
        const size_t exit_b = mod.NewBlock();
        mod.Terminate(pre, dxil::Term::Br(loop_b));
        const dxil::V phi = mod.EmitPhi(loop_b, i32_t);
        cur = loop_b;
        dxil::V next{};
        if (op == "rsub") {
            next = mod.EmitBin(loop_b, dxil::Bin::Sub, data, phi);
        } else if (op == "inc") {
            // The increment stops at the top of the range instead of wrapping.
            const dxil::V top = mod.EmitCmp(loop_b, dxil::pred::kEq, phi,
                                            mod.I32(UINT32_MAX));
            next = mod.EmitSelect(loop_b, top, phi,
                                  mod.EmitBin(loop_b, dxil::Bin::Add, phi, mod.I32(1u)));
        } else if (op == "dec") {
            const dxil::V bottom = mod.EmitCmp(loop_b, dxil::pred::kEq, phi, mod.I32(0u));
            next = mod.EmitSelect(loop_b, bottom, phi,
                                  mod.EmitBin(loop_b, dxil::Bin::Sub, phi, mod.I32(1u)));
        } else if (op == "mskor") {
            const dxil::V cleared =
                mod.EmitBin(loop_b, dxil::Bin::And, phi,
                            mod.EmitBin(loop_b, dxil::Bin::Xor, data, mod.I32(UINT32_MAX)));
            next = mod.EmitBin(
                loop_b, dxil::Bin::Or, cleared,
                mod.EmitBin(loop_b, dxil::Bin::And, operand, data));
        } else {
            // The float add: the loop carries the dword's bits, so the operand
            // and the destination are read and written as floats.
            const dxil::V sum =
                mod.EmitBin(loop_b, dxil::Bin::Add, as_f32(phi), as_f32(data));
            next = as_i32(sum);
        }
        const dxil::V prev = mod.EmitCmpXchg(loop_b, ptr, phi, next);
        const dxil::V done = mod.EmitCmp(loop_b, dxil::pred::kEq, prev, phi);
        mod.SetPhi(phi, {{init, pre}, {prev, loop_b}});
        mod.Terminate(loop_b, dxil::Term::CondBr(done, exit_b, loop_b));
        cur = exit_b;
        return phi;
    };

    // --- Batch 1F: 16-bit and paired (packed) results -----------------------

    // The 16-bit float result of `f`: the output modifiers, then the f16 the
    // console rounds to.
    auto f16_result = [&](const IrInst& inst, dxil::V f) -> dxil::V {
        if (const auto* v = std::get_if<ValuFields>(&inst.fields)) {
            if (v->omod != 0u) {
                static constexpr std::array<float, 4> kFactor = {1.0f, 2.0f, 4.0f, 0.5f};
                f = mod.EmitBin(cur, dxil::Bin::Mul, f,
                                float_const(kFactor[(v->omod > 3u) ? 3u : v->omod]));
            }
            if (v->clamp) f = unary_f32(f, 7u);
        }
        return to_f16(f);
    };

    // One half of a packed (VOP3P) 16-bit source: `op_sel` picks the half for
    // the low result and `op_sel_hi` for the high one.
    auto packed_src = [&](const IrInst& inst, const ValuFields& v, uint32_t k, bool high,
                          bool is_float) -> dxil::V {
        if (k >= v.src.size()) return mod.I32(0);
        const Operand& op = v.src[k];
        dxil::V x = mod.I32(0);
        if (is_float && op.kind == Operand::Kind::Const && op.code >= 240u && op.code <= 248u) {
            x = mod.I32(InlineF16Bits(op.code));
        } else {
            x = reg_bits(read_op(cur, inst, op));
        }
        const uint32_t sel = (high ? v.opsel_hi : v.opsel) >> (k & 1u);
        if ((sel & 1u) != 0u) x = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(16));
        return mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu));
    };

    // The low 16 bits of a signed 16-bit value in an i32.
    auto sext16 = [&](dxil::V x) -> dxil::V {
        const dxil::V k16 = mod.I32(16);
        return mod.EmitBin(cur, dxil::Bin::AShr, mod.EmitBin(cur, dxil::Bin::Shl, x, k16), k16);
    };

    // The single-half 16-bit operations (`v_*_f16`, `v_*_u16`, `v_*_i16`): the
    // result keeps the destination half it does not write.  Returns whether
    // `name` is one of them.
    auto valu16_op = [&](const IrInst& inst, const ValuFields& v, std::string_view name) -> bool {
        const auto one_of = [&](std::initializer_list<std::string_view> names) {
            for (std::string_view n : names) {
                if (name == n) return true;
            }
            return false;
        };
        const bool high = ((v.opsel >> 3) & 1u) != 0u;
        if (one_of({"v_add_f16", "v_sub_f16", "v_subrev_f16", "v_mul_f16", "v_max_f16",
                    "v_min_f16"})) {
            if (v.src.size() < 2) return true;
            const dxil::V a = half_fsrc(inst, v, 0);
            const dxil::V b = half_fsrc(inst, v, 1);
            dxil::V r{};
            if (name == "v_add_f16") r = mod.EmitBin(cur, dxil::Bin::Add, a, b);
            else if (name == "v_sub_f16") r = mod.EmitBin(cur, dxil::Bin::Sub, a, b);
            else if (name == "v_subrev_f16") r = mod.EmitBin(cur, dxil::Bin::Sub, b, a);
            else if (name == "v_mul_f16") r = mod.EmitBin(cur, dxil::Bin::Mul, a, b);
            else r = max_min(a, b, name == "v_max_f16");
            write_half(inst, v, f16_result(inst, r), high);
            return true;
        }
        if (one_of({"v_fma_f16", "v_mad_f16", "v_fmac_f16", "v_mac_f16", "v_max3_f16",
                    "v_min3_f16", "v_med3_f16"})) {
            if (v.src.size() < 2) return true;
            const dxil::V a = half_fsrc(inst, v, 0);
            const dxil::V b = half_fsrc(inst, v, 1);
            dxil::V acc{};
            if (name == "v_fmac_f16" || name == "v_mac_f16") {
                // The accumulator is the destination's half that is written.
                dxil::V x =
                    v.dst.has_value() ? reg_bits(read_op(cur, inst, *v.dst)) : mod.I32(0);
                if (high) x = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(16));
                acc = from_f16(mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu)));
            } else {
                acc = half_fsrc(inst, v, 2);
            }
            dxil::V r{};
            if (name == "v_max3_f16") r = max_min(max_min(a, b, true), acc, true);
            else if (name == "v_min3_f16") r = max_min(max_min(a, b, false), acc, false);
            else if (name == "v_med3_f16") r = med3(a, b, acc);
            else r = tertiary_f32(46u, a, b, acc);
            write_half(inst, v, f16_result(inst, r), high);
            return true;
        }
        if (one_of({"v_cvt_f16_u16", "v_cvt_f16_i16"})) {
            if (v.src.empty()) return true;
            const dxil::V x = (name == "v_cvt_f16_i16") ? half_src_i32(inst, v, 0)
                                                        : half_src_u32(inst, v, 0);
            const dxil::Cast cop =
                (name == "v_cvt_f16_i16") ? dxil::Cast::SiToFp : dxil::Cast::UiToFp;
            const dxil::V f = mod.EmitCast(cur, cop, x, f32_t);
            write_half(inst, v, f16_result(inst, f), high);
            return true;
        }
        if (one_of({"v_rcp_f16", "v_sqrt_f16", "v_rsq_f16", "v_log_f16", "v_exp_f16",
                    "v_fract_f16", "v_trunc_f16", "v_floor_f16", "v_ceil_f16", "v_rndne_f16",
                    "v_sin_f16", "v_cos_f16"})) {
            if (v.src.empty()) return true;
            const dxil::V a = half_fsrc(inst, v, 0);
            dxil::V r{};
            if (name == "v_rcp_f16") {
                r = mod.EmitBin(cur, dxil::Bin::SDiv, float_const(1.0f), a);
            } else if (name == "v_sin_f16" || name == "v_cos_f16") {
                r = trig_turns(a, name == "v_cos_f16");
            } else if (name == "v_fract_f16") {
                // Any f16 in (-2^-11, 0) has a fract of 1 - 2^-12 or more.
                r = fract_f32(a, 1.0f - 1.0f / 4096.0f, 1.0f - 1.0f / 2048.0f);
            } else {
                uint32_t op = 24u;
                if (name == "v_rsq_f16") op = 25u;
                else if (name == "v_log_f16") op = 23u;
                else if (name == "v_exp_f16") op = 21u;
                else if (name == "v_trunc_f16") op = 29u;
                else if (name == "v_floor_f16") op = 27u;
                else if (name == "v_ceil_f16") op = 28u;
                else if (name == "v_rndne_f16") op = 26u;
                r = unary_f32(a, op);
            }
            write_half(inst, v, f16_result(inst, r), high);
            return true;
        }
        if (one_of({"v_cvt_u16_f16", "v_cvt_i16_f16"})) {
            // Toward zero, saturating at the 16-bit range, NaN giving 0.
            if (v.src.empty()) return true;
            const dxil::V a = half_fsrc(inst, v, 0);
            const bool is_u = name == "v_cvt_u16_f16";
            dxil::V t = max_min(a, float_const(is_u ? 0.0f : -32768.0f), true);
            t = max_min(t, float_const(is_u ? 65535.0f : 32767.0f), false);
            const dxil::V x = mod.EmitSelect(cur, is_nan_f32(a), float_const(0.0f), t);
            const dxil::V r =
                mod.EmitCast(cur, is_u ? dxil::Cast::FpToUi : dxil::Cast::FpToSi, x, i32_t);
            write_half(inst, v, r, high);
            return true;
        }
        if (one_of({"v_cvt_norm_i16_f16", "v_cvt_norm_u16_f16"})) {
            // A value in [-1, 1] (signed) or [0, 1] (unsigned) as the 16-bit
            // normalized code, to nearest.
            if (v.src.empty()) return true;
            const bool is_signed = name == "v_cvt_norm_i16_f16";
            dxil::V f = half_fsrc(inst, v, 0);
            f = max_min(f, float_const(is_signed ? -1.0f : 0.0f), true);
            f = max_min(f, float_const(1.0f), false);
            const dxil::V scaled =
                mod.EmitBin(cur, dxil::Bin::Mul, f, float_const(is_signed ? 32767.0f : 65535.0f));
            const dxil::V rounded = unary_f32(scaled, 26u);
            write_half(inst, v, mod.EmitCast(cur, dxil::Cast::FpToSi, rounded, i32_t), high);
            return true;
        }
        if (one_of({"v_add_nc_u16", "v_sub_nc_u16", "v_mul_lo_u16", "v_lshlrev_b16",
                    "v_lshrrev_b16", "v_ashrrev_i16", "v_max_u16", "v_max_i16", "v_min_u16",
                    "v_min_i16", "v_add_nc_i16", "v_sub_nc_i16", "v_mad_u16", "v_mad_i16"})) {
            if (v.src.size() < 2) return true;
            const bool is_signed =
                name.size() >= 4 && name.substr(name.size() - 4) == "_i16";
            dxil::V a = half_src(inst, v, 0);
            dxil::V b = half_src(inst, v, 1);
            if (is_signed) {
                a = sext16(a);
                b = sext16(b);
            }
            dxil::V r{};
            if (name == "v_add_nc_u16" || name == "v_add_nc_i16") {
                r = mod.EmitBin(cur, dxil::Bin::Add, a, b);
            } else if (name == "v_sub_nc_u16" || name == "v_sub_nc_i16") {
                r = mod.EmitBin(cur, dxil::Bin::Sub, a, b);
            } else if (name == "v_mul_lo_u16") {
                r = mod.EmitBin(cur, dxil::Bin::Mul, a, b);
            } else if (name == "v_mad_u16" || name == "v_mad_i16") {
                const dxil::V c = (v.src.size() >= 3) ? half_src(inst, v, 2) : mod.I32(0);
                r = mod.EmitBin(cur, dxil::Bin::Add, mod.EmitBin(cur, dxil::Bin::Mul, a, b),
                                is_signed ? sext16(c) : c);
            } else if (name == "v_lshlrev_b16" || name == "v_lshrrev_b16" ||
                       name == "v_ashrrev_i16") {
                const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, a, mod.I32(15u));
                const dxil::Bin bop = (name == "v_lshlrev_b16")
                                          ? dxil::Bin::Shl
                                          : (name == "v_lshrrev_b16" ? dxil::Bin::LShr
                                                                     : dxil::Bin::AShr);
                r = mod.EmitBin(cur, bop, name == "v_ashrrev_i16" ? sext16(b) : b, sh);
            } else {
                const uint8_t p =
                    (name == "v_max_u16") ? dxil::pred::kUgtI
                    : (name == "v_min_u16") ? dxil::pred::kUltI
                    : (name == "v_max_i16") ? dxil::pred::kSgt
                                            : dxil::pred::kSlt;
                r = mod.EmitSelect(cur, mod.EmitCmp(cur, p, a, b), a, b);
            }
            write_half(inst, v, r, high);
            return true;
        }
        if (one_of({"v_min3_i16", "v_min3_u16", "v_max3_i16", "v_max3_u16"})) {
            if (v.src.size() < 2) return true;
            // The three-way extreme of the sources' low halves, signed or
            // unsigned, written back into its own half of the destination.
            const bool is_max = name.rfind("v_max3_", 0) == 0;
            const bool is_signed = name.find("_i16") != std::string_view::npos;
            const auto value_of = [&](uint32_t k) -> dxil::V {
                const dxil::V raw = (k == 2u) ? half_src_u32(inst, v, 2)
                                              : half_src_u32(inst, v, k);
                const dxil::V half_bits =
                    mod.EmitBin(cur, dxil::Bin::And, raw, mod.I32(0xFFFFu));
                if (!is_signed) return half_bits;
                return mod.EmitBin(
                    cur, dxil::Bin::AShr,
                    mod.EmitBin(cur, dxil::Bin::Shl, half_bits, mod.I32(16)),
                    mod.I32(16));
            };
            const dxil::V a = value_of(0);
            const dxil::V b = value_of(1);
            const dxil::V c = value_of(2);
            const auto pick = [&](dxil::V x, dxil::V y) -> dxil::V {
                const uint8_t pred =
                    is_signed ? (is_max ? dxil::pred::kSgt : dxil::pred::kSlt)
                              : (is_max ? dxil::pred::kUgtI : dxil::pred::kUltI);
                return mod.EmitSelect(cur, mod.EmitCmp(cur, pred, x, y), x, y);
            };
            write_half(inst, v, pick(pick(a, b), c), high);
            return true;
        }
        return false;
    };

    // The paired 16-bit operations (`v_pk_*`, VOP3P): both halves of the result
    // at once, each from its own half of the sources.
    auto packed16_op = [&](const IrInst& inst, const ValuFields& v, std::string_view name) -> bool {
        if (name.size() < 6 || name.substr(0, 5) != "v_pk_") return false;
        const std::string_view op = name.substr(5);
        const bool is_float = op.size() >= 4 && op.substr(op.size() - 4) == "_f16";
        uint32_t n = 0;
        if (op == "fma_f16" || op == "fmac_f16" || op == "mad_u16" || op == "mad_i16") {
            n = 3;
        } else if (op == "add_f16" || op == "mul_f16" || op == "min_f16" || op == "max_f16" ||
                   op == "add_u16" || op == "sub_u16" || op == "add_i16" || op == "sub_i16" ||
                   op == "mul_lo_u16" || op == "lshlrev_b16" || op == "lshrrev_b16" ||
                   op == "ashrrev_i16" || op == "max_u16" || op == "min_u16" ||
                   op == "max_i16" || op == "min_i16") {
            n = 2;
        } else {
            return false;
        }
        std::array<dxil::V, 2> halves{};
        for (uint32_t h = 0; h < 2u; ++h) {
            const bool high = h == 1u;
            std::array<dxil::V, 3> xs{};
            for (uint32_t k = 0; k < n; ++k) {
                dxil::V x{};
                if (op == "fmac_f16" && k == 2u) {
                    // A VOP2 operation (no op_sel) whose third source is its
                    // destination.
                    dxil::V raw =
                        v.dst.has_value() ? reg_bits(read_op(cur, inst, *v.dst)) : mod.I32(0);
                    if (high) raw = mod.EmitBin(cur, dxil::Bin::LShr, raw, mod.I32(16));
                    x = mod.EmitBin(cur, dxil::Bin::And, raw, mod.I32(0xFFFFu));
                } else {
                    x = packed_src(inst, v, k, high, is_float);
                }
                xs[k] = x;
            }
            dxil::V r{};
            if (is_float) {
                std::array<dxil::V, 3> fs{};
                for (uint32_t k = 0; k < n; ++k) {
                    fs[k] = from_f16(xs[k]);
                    const uint8_t neg = high ? v.neg_hi : v.neg;
                    if (((neg >> k) & 1u) != 0u) {
                        fs[k] = mod.EmitBin(cur, dxil::Bin::Sub, mod.F32Bits(0x80000000u), fs[k]);
                    }
                }
                dxil::V f{};
                if (op == "add_f16") f = mod.EmitBin(cur, dxil::Bin::Add, fs[0], fs[1]);
                else if (op == "mul_f16") f = mod.EmitBin(cur, dxil::Bin::Mul, fs[0], fs[1]);
                else if (op == "min_f16") f = max_min(fs[0], fs[1], false);
                else if (op == "max_f16") f = max_min(fs[0], fs[1], true);
                else f = tertiary_f32(46u, fs[0], fs[1], fs[2]);
                if (v.clamp) f = unary_f32(f, 7u);
                r = to_f16(f);
            } else {
                dxil::V a = xs[0];
                dxil::V b = xs[1];
                if (op.size() >= 4 && op.substr(op.size() - 4) == "_i16") {
                    a = sext16(a);
                    b = sext16(b);
                }
                if (op == "add_u16" || op == "add_i16") {
                    r = mod.EmitBin(cur, dxil::Bin::Add, a, b);
                } else if (op == "sub_u16" || op == "sub_i16") {
                    r = mod.EmitBin(cur, dxil::Bin::Sub, a, b);
                } else if (op == "mul_lo_u16") {
                    r = mod.EmitBin(cur, dxil::Bin::Mul, a, b);
                } else if (op == "mad_u16" || op == "mad_i16") {
                    dxil::V c = xs[2];
                    if (op == "mad_i16") c = sext16(c);
                    r = mod.EmitBin(cur, dxil::Bin::Add, mod.EmitBin(cur, dxil::Bin::Mul, a, b), c);
                } else if (op == "lshlrev_b16" || op == "lshrrev_b16" || op == "ashrrev_i16") {
                    const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, a, mod.I32(15u));
                    const dxil::Bin bop = (op == "lshlrev_b16")
                                              ? dxil::Bin::Shl
                                              : (op == "lshrrev_b16" ? dxil::Bin::LShr
                                                                     : dxil::Bin::AShr);
                    r = mod.EmitBin(cur, bop, op == "ashrrev_i16" ? sext16(b) : b, sh);
                } else {
                    const uint8_t p =
                        (op == "max_u16") ? dxil::pred::kUgtI
                        : (op == "min_u16") ? dxil::pred::kUltI
                        : (op == "max_i16") ? dxil::pred::kSgt
                                            : dxil::pred::kSlt;
                    r = mod.EmitSelect(cur, mod.EmitCmp(cur, p, a, b), a, b);
                }
            }
            halves[h] = mod.EmitBin(cur, dxil::Bin::And, r, mod.I32(0xFFFFu));
        }
        const dxil::V result =
            mod.EmitBin(cur, dxil::Bin::Or, halves[0],
                        mod.EmitBin(cur, dxil::Bin::Shl, halves[1], mod.I32(16)));
        if (!inst.writes.empty()) val_map[inst.writes[0].second] = result;
        return true;
    };

    // --- Batch 1G: the integer three-input forms, the sum-of-absolute-
    //     differences family, the byte permute, the dot products and the
    //     packed conversions -------------------------------------------

    // The dword `x` with its low `bits` bits sign-extended.
    auto sext_bits = [&](dxil::V x, uint32_t bits) -> dxil::V {
        const uint32_t sh = 32u - bits;
        return mod.EmitBin(cur, dxil::Bin::AShr,
                           mod.EmitBin(cur, dxil::Bin::Shl, x, mod.I32(sh)), mod.I32(sh));
    };
    // Part `n` of `x` in `bits`-wide lanes, masked to that width.
    auto part_of = [&](dxil::V x, uint32_t n, uint32_t bits) -> dxil::V {
        const uint32_t mask = (bits >= 32u) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
        dxil::V t = x;
        if (n != 0u) t = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(bits * n));
        return (bits >= 32u) ? t : mod.EmitBin(cur, dxil::Bin::And, t, mod.I32(mask));
    };
    // |a - b| of two unsigned values.
    auto abs_diff = [&](dxil::V a, dxil::V b) -> dxil::V {
        const dxil::V gt = mod.EmitCmp(cur, dxil::pred::kUgtI, a, b);
        return mod.EmitSelect(cur, gt, mod.EmitBin(cur, dxil::Bin::Sub, a, b),
                              mod.EmitBin(cur, dxil::Bin::Sub, b, a));
    };
    // A value clamped into [lo, hi] and masked to the low half of a dword.
    auto clamp16 = [&](dxil::V x, int32_t lo, int32_t hi) -> dxil::V {
        const dxil::V a = mod.EmitSelect(cur, mod.EmitCmp(cur, dxil::pred::kSlt, x, mod.I32(lo)),
                                         mod.I32(lo), x);
        const dxil::V b = mod.EmitSelect(cur, mod.EmitCmp(cur, dxil::pred::kSgt, a, mod.I32(hi)),
                                         mod.I32(hi), a);
        return mod.EmitBin(cur, dxil::Bin::And, b, mod.I32(0xFFFFu));
    };
    // The two halves of a packed 32-bit result, joined.
    auto pack16 = [&](dxil::V lo, dxil::V hi) -> dxil::V {
        return mod.EmitBin(cur, dxil::Bin::Or,
                           mod.EmitBin(cur, dxil::Bin::And, lo, mod.I32(0xFFFFu)),
                           mod.EmitBin(cur, dxil::Bin::Shl,
                                       mod.EmitBin(cur, dxil::Bin::And, hi, mod.I32(0xFFFFu)),
                                       mod.I32(16u)));
    };
    // The dot product of `parts` lanes of `bits` bits, sign- or zero-extended,
    // as an i32 that wraps.
    auto dot_parts = [&](dxil::V a, dxil::V b, uint32_t parts, uint32_t bits,
                         bool sign) -> dxil::V {
        dxil::V sum = mod.I32(0);
        for (uint32_t i = 0; i < parts; ++i) {
            dxil::V x = part_of(a, i, bits);
            dxil::V y = part_of(b, i, bits);
            if (sign) {
                x = sext_bits(x, bits);
                y = sext_bits(y, bits);
            }
            sum = mod.EmitBin(cur, dxil::Bin::Add, sum, mod.EmitBin(cur, dxil::Bin::Mul, x, y));
        }
        return sum;
    };

    // The integer three-input forms, the SAD family, the byte permute and the
    // integer three-way min/max/median (VOP3, three sources).
    auto three_input_op = [&](const IrInst& inst, const ValuFields& v,
                              std::string_view name) -> bool {
        if (v.src.size() < 3u) return false;
        const dxil::V a = read_op(cur, inst, v.src[0]);
        const dxil::V b = read_op(cur, inst, v.src[1]);
        const dxil::V c = read_op(cur, inst, v.src[2]);
        dxil::V r{};
        if (name == "v_lshl_add_u32" || name == "v_lshl_or_b32") {
            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, b, mod.I32(31u));
            const dxil::V t = mod.EmitBin(cur, dxil::Bin::Shl, a, sh);
            r = mod.EmitBin(cur,
                            (name == "v_lshl_add_u32") ? dxil::Bin::Add : dxil::Bin::Or, t, c);
        } else if (name == "v_add_lshl_u32") {
            const dxil::V sum = mod.EmitBin(cur, dxil::Bin::Add, a, b);
            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, c, mod.I32(31u));
            r = mod.EmitBin(cur, dxil::Bin::Shl, sum, sh);
        } else if (name == "v_and_or_b32") {
            r = mod.EmitBin(cur, dxil::Bin::Or, mod.EmitBin(cur, dxil::Bin::And, a, b), c);
        } else if (name == "v_or3_b32") {
            r = mod.EmitBin(cur, dxil::Bin::Or, mod.EmitBin(cur, dxil::Bin::Or, a, b), c);
        } else if (name == "v_xor3_b32") {
            r = mod.EmitBin(cur, dxil::Bin::Xor, mod.EmitBin(cur, dxil::Bin::Xor, a, b), c);
        } else if (name == "v_xad_u32") {
            r = mod.EmitBin(cur, dxil::Bin::Add, mod.EmitBin(cur, dxil::Bin::Xor, a, b), c);
        } else if (name == "v_add3_u32") {
            r = mod.EmitBin(cur, dxil::Bin::Add, mod.EmitBin(cur, dxil::Bin::Add, a, b), c);
        } else if (name == "v_sad_u8" || name == "v_sad_hi_u8") {
            // src2 plus the sum of the unsigned byte differences; the `hi` form
            // shifts that sum into the high half first.
            dxil::V sum = mod.I32(0);
            for (uint32_t i = 0; i < 4u; ++i) {
                sum = mod.EmitBin(cur, dxil::Bin::Add, sum,
                                  abs_diff(part_of(a, i, 8u), part_of(b, i, 8u)));
            }
            if (name == "v_sad_hi_u8") {
                sum = mod.EmitBin(cur, dxil::Bin::Shl, sum, mod.I32(16u));
            }
            r = mod.EmitBin(cur, dxil::Bin::Add, sum, c);
        } else if (name == "v_sad_u16") {
            dxil::V sum = mod.I32(0);
            for (uint32_t i = 0; i < 2u; ++i) {
                sum = mod.EmitBin(cur, dxil::Bin::Add, sum,
                                  abs_diff(part_of(a, i, 16u), part_of(b, i, 16u)));
            }
            r = mod.EmitBin(cur, dxil::Bin::Add, sum, c);
        } else if (name == "v_sad_u32") {
            r = mod.EmitBin(cur, dxil::Bin::Add, abs_diff(a, b), c);
        } else if (name == "v_perm_b32") {
            // Byte i of the result is byte S of {src0, src1}, where src1 holds
            // the low dword; 8-11 are the sign of bytes 1 and 3 of src1 and then
            // of src0, 12 is 0x00 and anything higher is 0xFF.
            dxil::V result = mod.I32(0);
            for (uint32_t i = 0; i < 4u; ++i) {
                const dxil::V shifted = mod.EmitBin(cur, dxil::Bin::LShr, c, mod.I32(8u * i));
                const dxil::V sel = mod.EmitBin(cur, dxil::Bin::And, shifted, mod.I32(0xFFu));
                // Bytes 0-3 come from src1 and 4-7 from src0.
                const dxil::V from_high =
                    mod.EmitCmp(cur, dxil::pred::kNe,
                                mod.EmitBin(cur, dxil::Bin::And, sel, mod.I32(4u)), mod.I32(0u));
                const dxil::V word = mod.EmitSelect(cur, from_high, a, b);
                const dxil::V index = mod.EmitBin(cur, dxil::Bin::And, sel, mod.I32(3u));
                const dxil::V at = mod.EmitBin(cur, dxil::Bin::Shl, index, mod.I32(3u));
                dxil::V byte = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::LShr, word, at), mod.I32(0xFFu));
                // 8-11 mirror the sign of bytes 1 and 3 of src1, then of src0.
                for (uint32_t n = 0; n < 4u; ++n) {
                    const uint32_t bit = (n < 2u) ? 15u : 31u;
                    const dxil::V src = (n < 2u) ? b : a;
                    const dxil::V sign = mod.EmitBin(
                        cur, dxil::Bin::And,
                        mod.EmitBin(cur, dxil::Bin::AShr, src, mod.I32(31u - bit)),
                        mod.I32(0xFFu));
                    const dxil::V is = mod.EmitCmp(cur, dxil::pred::kEq, sel, mod.I32(8u + n));
                    byte = mod.EmitSelect(cur, is, sign, byte);
                }
                const dxil::V is_zero = mod.EmitCmp(cur, dxil::pred::kEq, sel, mod.I32(12u));
                byte = mod.EmitSelect(cur, is_zero, mod.I32(0u), byte);
                const dxil::V above = mod.EmitCmp(cur, dxil::pred::kUgtI, sel, mod.I32(12u));
                byte = mod.EmitSelect(cur, above, mod.I32(0xFFu), byte);
                result = mod.EmitBin(cur, dxil::Bin::Or, result,
                                     mod.EmitBin(cur, dxil::Bin::Shl, byte, mod.I32(8u * i)));
            }
            r = result;
        } else if (name == "v_min3_i32" || name == "v_max3_i32" || name == "v_med3_i32" ||
                   name == "v_min3_u32" || name == "v_max3_u32" || name == "v_med3_u32") {
            const bool sign = name.substr(name.size() - 3u) == "i32";
            const bool is_min = name.rfind("v_min3", 0) == 0;
            const bool is_max = name.rfind("v_max3", 0) == 0;
            const uint8_t lt = sign ? dxil::pred::kSlt : dxil::pred::kUltI;
            const uint8_t gt = sign ? dxil::pred::kSgt : dxil::pred::kUgtI;
            auto pick = [&](uint8_t p, dxil::V x, dxil::V y) -> dxil::V {
                return mod.EmitSelect(cur, mod.EmitCmp(cur, p, x, y), x, y);
            };
            if (is_min || is_max) {
                const uint8_t p = is_min ? lt : gt;
                r = pick(p, pick(p, a, b), c);
            } else {
                // The median: strictly between the other two.
                const dxil::V lo = pick(lt, a, b);
                const dxil::V hi = pick(gt, a, b);
                r = pick(lt, pick(gt, c, lo), hi);
            }
        } else {
            return false;
        }
        assign_first_write(inst, r);
        return true;
    };

    // The high half of a product (`v_mul_hi_*`) and the bit-field mask
    // (`v_bfm_b32`), which VOP3 encodes with two sources.
    auto mul_hi_op = [&](const IrInst& inst, const ValuFields& v,
                         std::string_view name) -> bool {
        if (name == "v_mul_hi_u32" || name == "v_mul_hi_i32" || name == "v_mul_hi_u32_u24" ||
            name == "v_mul_hi_i32_i24") {
            if (v.src.size() < 2u) return false;
            const bool sign = name == "v_mul_hi_i32" || name == "v_mul_hi_i32_i24";
            const bool narrow = name == "v_mul_hi_u32_u24" || name == "v_mul_hi_i32_i24";
            dxil::V a = read_op(cur, inst, v.src[0]);
            dxil::V b = read_op(cur, inst, v.src[1]);
            if (narrow) {
                // Only the low 24 bits of each operand take part.
                if (sign) {
                    a = sext_bits(a, 24u);
                    b = sext_bits(b, 24u);
                } else {
                    a = mod.EmitBin(cur, dxil::Bin::And, a, mod.I32(0xFFFFFFu));
                    b = mod.EmitBin(cur, dxil::Bin::And, b, mod.I32(0xFFFFFFu));
                }
            }
            // The product is wider than a dword, so the module uses 64-bit
            // integer operations (which its shader flags have to say).
            use_int64 = true;
            const dxil::V wide_a = mod.EmitCast(
                cur, sign ? dxil::Cast::SExt : dxil::Cast::ZExt, a, i64_t);
            const dxil::V wide_b = mod.EmitCast(
                cur, sign ? dxil::Cast::SExt : dxil::Cast::ZExt, b, i64_t);
            const dxil::V product = mod.EmitBin(cur, dxil::Bin::Mul, wide_a, wide_b);
            dxil::V lo{};
            dxil::V hi{};
            split_u64(product, lo, hi);
            assign_first_write(inst, hi);
            return true;
        }
        if (name == "v_bfm_b32" && v.src.size() >= 2u) {
            // A mask of the low `src0` bits (up to 32) shifted up by `src1`.
            const dxil::V width =
                mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, v.src[0]), mod.I32(31u));
            const dxil::V one = mod.I32(1u);
            const dxil::V mask = mod.EmitBin(
                cur, dxil::Bin::Sub, mod.EmitBin(cur, dxil::Bin::Shl, one, width), one);
            const dxil::V at =
                mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, v.src[1]), mod.I32(31u));
            assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Shl, mask, at));
            return true;
        }
        return false;
    };

    // The 64-bit float forms.  A `_f64` value is a register pair, so it is read
    // as an i64 of its bits and carried through an f64.
    auto read64_bits = [&](const IrInst& inst, const Operand& op) -> dxil::V {
        // A 64-bit value is carried as an i64 between its two halves, so the
        // module uses 64-bit integer operations as well as doubles.
        use_int64 = true;
        dxil::V lo{};
        dxil::V hi{};
        if (op.kind == Operand::Kind::Vector) {
            lo = read_vgpr_at(cur, inst, op, 0u);
            hi = read_vgpr_at(cur, inst, op, 1u);
        } else {
            Operand second = op;
            second.code = static_cast<uint16_t>(op.code + 1u);
            lo = read_op(cur, inst, op);
            hi = read_op(cur, inst, second);
        }
        return join_u64(lo, hi);
    };
    auto write64_bits = [&](const IrInst& inst, dxil::V bits) {
        dxil::V lo{};
        dxil::V hi{};
        split_u64(bits, lo, hi);
        const std::vector<dxil::V> vals = {lo, hi};
        write_results(inst, vals);
    };
    auto f64_op = [&](const IrInst& inst, const ValuFields& v, std::string_view name) -> bool {
        auto as_f64 = [&](dxil::V bits) -> dxil::V {
            return mod.EmitCast(cur, dxil::Cast::Bitcast, bits, f64_t);
        };
        auto as_bits = [&](dxil::V f) -> dxil::V {
            return mod.EmitCast(cur, dxil::Cast::Bitcast, f, i64_t);
        };
        // The 32-bit and 16-bit class compares (VOPC/VOP3). The second source
        // is the class mask, not a value, so the generic compare branch below
        // never reads them. The class bits are the same ten the f64 form
        // numbers: sNaN, qNaN, -inf, -normal, -denormal, -0, +0, +denormal,
        // +normal, +inf.
        if (name == "v_cmp_class_f32" || name == "v_cmpx_class_f32" ||
            name == "v_cmp_class_f16" || name == "v_cmpx_class_f16") {
            if (v.src.size() < 2u) return false;
            const bool is_16 = name.find("_f16") != std::string_view::npos;
            const dxil::V bits = is_16
                ? half_src(inst, v, 0u)
                : reg_bits(read_op(cur, inst, v.src[0]));
            const dxil::V cls_mask = reg_bits(read_op(cur, inst, v.src[1]));
            const dxil::V zero = mod.I32(0);
            dxil::V sign{};
            dxil::V exp_field{};
            dxil::V mantissa{};
            dxil::V exp_max{};
            if (is_16) {
                sign = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x8000u));
                exp_field = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::LShr, bits, mod.I32(10)), mod.I32(0x1Fu));
                mantissa = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x3FFu));
                exp_max = mod.I32(0x1Fu);
            } else {
                sign = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x80000000u));
                exp_field = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::LShr, bits, mod.I32(23)), mod.I32(0xFFu));
                mantissa = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x7FFFFFu));
                exp_max = mod.I32(0xFFu);
            }
            const dxil::V zero_exp = mod.EmitCmp(cur, dxil::pred::kEq, exp_field, zero);
            const dxil::V zero_man = mod.EmitCmp(cur, dxil::pred::kEq, mantissa, zero);
            const dxil::V inf_exp = mod.EmitCmp(cur, dxil::pred::kEq, exp_field, exp_max);
            const dxil::V is_neg = mod.EmitCmp(cur, dxil::pred::kNe, sign, zero);
            const dxil::V is_pos = mod.EmitCmp(cur, dxil::pred::kEq, sign, zero);
            const dxil::V is_neg_zero = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::And, zero_exp, zero_man), is_neg);
            const dxil::V is_pos_zero = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::And, zero_exp, zero_man), is_pos);
            const dxil::V is_denormal = mod.EmitBin(
                cur, dxil::Bin::And, zero_exp,
                mod.EmitCmp(cur, dxil::pred::kNe, mantissa, zero));
            const dxil::V is_normal = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitCmp(cur, dxil::pred::kUgtI, exp_field, zero),
                mod.EmitCmp(cur, dxil::pred::kUltI, exp_field, exp_max));
            const dxil::V is_inf = mod.EmitBin(cur, dxil::Bin::And, inf_exp, zero_man);
            const dxil::V is_nan = mod.EmitBin(
                cur, dxil::Bin::And, inf_exp,
                mod.EmitCmp(cur, dxil::pred::kNe, mantissa, zero));
            const uint32_t quiet_bit = is_16 ? (1u << 9) : (1u << 22);
            const dxil::V quiet = mod.EmitCmp(
                cur, dxil::pred::kNe,
                mod.EmitBin(cur, dxil::Bin::And, mantissa, mod.I32(quiet_bit)), zero);
            const dxil::V is_snan = mod.EmitBin(
                cur, dxil::Bin::And, is_nan,
                mod.EmitBin(cur, dxil::Bin::Xor, quiet, mod.Bool(true)));
            const dxil::V is_qnan = mod.EmitBin(cur, dxil::Bin::And, is_nan, quiet);
            auto class_match = [&](dxil::V cond, FpClass cls) -> dxil::V {
                const dxil::V bit = mod.I32(FpClassBit(cls));
                return mod.EmitBin(
                    cur, dxil::Bin::And, cond,
                    mod.EmitCmp(cur, dxil::pred::kNe,
                                mod.EmitBin(cur, dxil::Bin::And, cls_mask, bit), zero));
            };
            auto with_class = [&](dxil::V acc, dxil::V cond, FpClass cls) -> dxil::V {
                return mod.EmitBin(cur, dxil::Bin::Or, acc, class_match(cond, cls));
            };
            dxil::V any_match = class_match(is_snan, FpClass::kSnan);
            any_match = with_class(any_match, is_qnan, FpClass::kQnan);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_inf, is_neg),
                                   FpClass::kNegInf);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_normal, is_neg),
                                   FpClass::kNegNormal);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_denormal, is_neg),
                                   FpClass::kNegDenormal);
            any_match = with_class(any_match, is_neg_zero, FpClass::kNegZero);
            any_match = with_class(any_match, is_pos_zero, FpClass::kPosZero);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_denormal, is_pos),
                                   FpClass::kPosDenormal);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_normal, is_pos),
                                   FpClass::kPosNormal);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_inf, is_pos),
                                   FpClass::kPosInf);
            const dxil::V result =
                mod.EmitSelect(cur, any_match, mod.I32(UINT32_MAX), zero);
            if (name.rfind("v_cmpx_", 0) == 0) {
                write_exec_mask(cur, inst, {result, result}, SaveMaskForm{});
            } else {
                assign_first_write(inst, result);
            }
            return true;
        }
        if (name == "v_add_f64" || name == "v_mul_f64" || name == "v_fma_f64" ||
            name == "v_min_f64" || name == "v_max_f64") {
            if (v.src.size() < 2u) return false;
            if (name == "v_fma_f64" && v.src.size() < 3u) return false;
            use_doubles = true;
            const dxil::V a = as_f64(read64_bits(inst, v.src[0]));
            const dxil::V b = as_f64(read64_bits(inst, v.src[1]));
            dxil::V r{};
            if (name == "v_add_f64") {
                r = mod.EmitBin(cur, dxil::Bin::Add, a, b);
            } else if (name == "v_mul_f64") {
                r = mod.EmitBin(cur, dxil::Bin::Mul, a, b);
            } else if (name == "v_fma_f64") {
                // DXIL has no fused f64 multiply-add; the pair of operations is
                // what the f32 path does for the same reason.
                const dxil::V c = as_f64(read64_bits(inst, v.src[2]));
                r = mod.EmitBin(cur, dxil::Bin::Add, mod.EmitBin(cur, dxil::Bin::Mul, a, b), c);
            } else {
                const bool want_max = name == "v_max_f64";
                const dxil::V cmp =
                    mod.EmitCmp(cur, want_max ? dxil::pred::kOgt : dxil::pred::kOlt, a, b);
                const dxil::V pick = mod.EmitSelect(cur, cmp, a, b);
                // A NaN in the second operand makes the first one the result.
                const dxil::V b_nan = mod.EmitCmp(cur, dxil::pred::kUne, b, b);
                r = mod.EmitSelect(cur, b_nan, a, pick);
            }
            write64_bits(inst, as_bits(r));
            return true;
        }
        if (name == "v_trig_preop_f64") {
            if (v.src.size() < 2u) return false;
            // The 53-bit segment of 2/pi that the second source's low five bits
            // and the first source's exponent select, scaled by 2^(-53-shift)
            // (`TrigPreopF64Bits`).  The constant is read from its own table one
            // word per select, because the window's word index is a run-time
            // value, and the window's bit offset is a run-time shift.
            use_doubles = true;
            use_int64 = true;
            const dxil::V s0_bits = read64_bits(inst, v.src[0]);
            const dxil::V s1 = read_op(cur, inst, v.src[1]);
            const dxil::V exponent = mod.EmitCast(
                cur, dxil::Cast::Trunc,
                mod.EmitBin(cur, dxil::Bin::And,
                            mod.EmitBin(cur, dxil::Bin::LShr, s0_bits,
                                        mod.IntConst(i64_t, 52)),
                            mod.IntConst(i64_t, 0x7FF)),
                i32_t);
            dxil::V shift = mod.EmitBin(
                cur, dxil::Bin::Mul,
                mod.EmitBin(cur, dxil::Bin::And, s1, mod.I32(0x1Fu)), mod.I32(53u));
            shift = mod.EmitBin(
                cur, dxil::Bin::Add, shift,
                mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kUgtI, exponent, mod.I32(1077u)),
                    mod.EmitBin(cur, dxil::Bin::Sub, exponent, mod.I32(1077u)),
                    mod.I32(0)));
            static constexpr std::array<uint64_t, 19> kTwoOverPi = {
                0xA2F9836E4E441529ull, 0xFC2757D1F534DDC0ull, 0xDB6295993C439041ull,
                0xFE5163ABDEBBC561ull, 0xB7246E3A424DD2E0ull, 0x06492EEA09D1921Cull,
                0xFE1DEB1CB129A73Eull, 0xE88235F52EBB4484ull, 0xE99C7026B45F7E41ull,
                0x3991D639835339F4ull, 0x9C845F8BBDF9283Bull, 0x1FF897FFDE05980Full,
                0xEF2F118B5A0A6D1Full, 0x6D367ECF27CB09B7ull, 0x4F463F669E5FEA2Dull,
                0x7527BAC7EBE5F17Bull, 0x3D0739F78A5292EAull, 0x6BFB5FB11F8D5D08ull,
                0x5603304600000000ull,
            };
            const dxil::V word = mod.EmitBin(cur, dxil::Bin::LShr, shift, mod.I32(6u));
            dxil::V low_word = mod.IntConst(i64_t, 0);
            dxil::V next_word = mod.IntConst(i64_t, 0);
            for (uint32_t i = 0; i < 19u; ++i) {
                const dxil::V bits = mod.IntConst(i64_t, static_cast<int64_t>(kTwoOverPi[i]));
                low_word = mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kEq, word, mod.I32(i)), bits, low_word);
                if (i != 0u) {
                    next_word = mod.EmitSelect(
                        cur, mod.EmitCmp(cur, dxil::pred::kEq, word, mod.I32(i - 1u)), bits,
                        next_word);
                }
            }
            const dxil::V offset = mod.EmitBin(cur, dxil::Bin::And, shift, mod.I32(63u));
            const dxil::V low = mod.EmitBin(
                cur, dxil::Bin::LShr, low_word,
                mod.EmitCast(cur, dxil::Cast::ZExt, offset, i64_t));
            // A zero remainder would name a 64-bit shift, which has no value, so
            // the complement is taken modulo 64 and the low word carries that
            // case.
            const dxil::V complement = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(64u), offset), mod.I32(63u));
            const dxil::V high = mod.EmitBin(
                cur, dxil::Bin::Shl, next_word,
                mod.EmitCast(cur, dxil::Cast::ZExt, complement, i64_t));
            const dxil::V window = mod.EmitBin(
                cur, dxil::Bin::And, mod.EmitBin(cur, dxil::Bin::Or, low, high),
                mod.IntConst(i64_t, 0x1FFFFFFFFFFFFFull));
            const dxil::V window_f =
                mod.EmitCast(cur, dxil::Cast::UiToFp, window, f64_t);
            dxil::V scale = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(-53), shift);
            scale = mod.EmitBin(
                cur, dxil::Bin::Add, scale,
                mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kUgeI, exponent, mod.I32(1968u)),
                    mod.I32(128u), mod.I32(0)));
            // 2^scale as two factors, so neither leaves the normal range and
            // the product can underflow to the zero it would be anyway.
            const dxil::V e1 = mod.EmitSelect(
                cur,
                mod.EmitCmp(cur, dxil::pred::kSlt, scale,
                            mod.I32(static_cast<uint32_t>(static_cast<int32_t>(-1000)))),
                mod.I32(static_cast<uint32_t>(static_cast<int32_t>(-1000))),
                mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kSgt, scale, mod.I32(1000u)),
                    mod.I32(1000u), scale));
            const dxil::V e2 = mod.EmitBin(cur, dxil::Bin::Sub, scale, e1);
            const auto pow2 = [&](dxil::V k) -> dxil::V {
                const dxil::V bits = mod.EmitBin(
                    cur, dxil::Bin::Shl,
                    mod.EmitCast(cur, dxil::Cast::ZExt,
                                 mod.EmitBin(cur, dxil::Bin::Add, k, mod.I32(1023u)), i64_t),
                    mod.IntConst(i64_t, 52));
                return mod.EmitCast(cur, dxil::Cast::Bitcast, bits, f64_t);
            };
            const dxil::V value = mod.EmitBin(
                cur, dxil::Bin::Mul,
                mod.EmitBin(cur, dxil::Bin::Mul, window_f, pow2(e1)), pow2(e2));
            write64_bits(inst, as_bits(value));
            return true;
        }
        if (name == "v_cvt_f64_f32" || name == "v_cvt_f64_i32" || name == "v_cvt_f64_u32") {
            if (v.src.empty()) return false;
            use_doubles = true;
            dxil::Cast cast = dxil::Cast::FpExt;
            if (name == "v_cvt_f64_i32") cast = dxil::Cast::SiToFp;
            else if (name == "v_cvt_f64_u32") cast = dxil::Cast::UiToFp;
            write64_bits(inst, as_bits(mod.EmitCast(cur, cast, read_op(cur, inst, v.src[0]), f64_t)));
            return true;
        }
        // DXIL's unary maths (round, truncate, square and reciprocal root) is
        // declared for half and float only, so the `_f64` versions of those
        // instructions have no intrinsic to lower onto and are lowered in
        // software over IEEE-754 bits instead.
        if (name == "v_cvt_f32_f64" || name == "v_cvt_i32_f64" || name == "v_cvt_u32_f64") {
            if (v.src.empty()) return false;
            use_doubles = true;
            const dxil::V x = as_f64(read64_bits(inst, v.src[0]));
            if (name == "v_cvt_f32_f64") {
                const dxil::V f = mod.EmitCast(cur, dxil::Cast::FpTrunc, x, f32_t);
                // A dword write of an f32 value is a bit pattern, so the register
                // keeps the bits (the lifter's values are per-register).
                assign_first_write(inst, mod.EmitCast(cur, dxil::Cast::Bitcast, f, i32_t));
            } else {
                assign_first_write(inst, mod.EmitCast(
                    cur, name == "v_cvt_i32_f64" ? dxil::Cast::FpToSi : dxil::Cast::FpToUi,
                    x, i32_t));
            }
            return true;
        }
        if (name == "v_trunc_f64" || name == "v_floor_f64" || name == "v_ceil_f64" ||
            name == "v_rndne_f64") {
            if (v.src.empty()) return false;
            use_doubles = true;
            use_int64 = true;
            const dxil::V x = as_f64(read64_bits(inst, v.src[0]));
            // Truncate toward zero: f64 -> i64 -> f64.  The integer form is kept
            // as well: it is the value floor, ceil and rndne step away from, and
            // its low bit is the parity rndne's tie rule asks about.
            const dxil::V trunc_i = mod.EmitCast(cur, dxil::Cast::FpToSi, x, i64_t);
            const dxil::V truncated = mod.EmitCast(cur, dxil::Cast::SiToFp, trunc_i, f64_t);
            dxil::V r = truncated;
            if (name == "v_floor_f64" || name == "v_ceil_f64" || name == "v_rndne_f64") {
                const dxil::V zero = mod.EmitCast(cur, dxil::Cast::Bitcast,
                                                  mod.IntConst(i64_t, 0), f64_t);
                const dxil::V is_int = mod.EmitCmp(cur, dxil::pred::kOeq, x, truncated);
                const dxil::V neg = mod.EmitCmp(cur, dxil::pred::kOlt, x, zero);
                const dxil::V pos = mod.EmitCmp(cur, dxil::pred::kOgt, x, zero);
                const dxil::V one = mod.EmitCast(cur, dxil::Cast::Bitcast,
                                                 mod.IntConst(i64_t, 0x3FF0000000000000ull), f64_t);
                if (name == "v_floor_f64") {
                    // floor(x) = trunc(x) - (x < 0 && x != trunc(x) ? 1 : 0)
                    const dxil::V adjust = mod.EmitBin(
                        cur, dxil::Bin::And, neg,
                        mod.EmitBin(cur, dxil::Bin::Xor, is_int, mod.Bool(true)));
                    r = mod.EmitSelect(cur, adjust,
                                       mod.EmitBin(cur, dxil::Bin::Sub, truncated, one), truncated);
                } else if (name == "v_ceil_f64") {
                    // ceil(x) = trunc(x) + (x > 0 && x != trunc(x) ? 1 : 0)
                    const dxil::V adjust = mod.EmitBin(
                        cur, dxil::Bin::And, pos,
                        mod.EmitBin(cur, dxil::Bin::Xor, is_int, mod.Bool(true)));
                    r = mod.EmitSelect(cur, adjust,
                                       mod.EmitBin(cur, dxil::Bin::Add, truncated, one), truncated);
                } else {
                    // rndne(x): round to nearest, a tie going to the even one.
                    const dxil::V half = mod.EmitCast(cur, dxil::Cast::Bitcast,
                                                      mod.IntConst(i64_t, 0x3FE0000000000000ull), f64_t);
                    const dxil::V frac = mod.EmitBin(cur, dxil::Bin::Sub, x, truncated);
                    const dxil::V abs_frac = mod.EmitBin(
                        cur, dxil::Bin::And, as_bits(frac),
                        mod.IntConst(i64_t, static_cast<int64_t>(0x7FFFFFFFFFFFFFFFull)));
                    const dxil::V abs_frac_f = mod.EmitCast(cur, dxil::Cast::Bitcast, abs_frac, f64_t);
                    const dxil::V frac_gt_half = mod.EmitCmp(cur, dxil::pred::kOgt, abs_frac_f, half);
                    const dxil::V frac_eq_half = mod.EmitCmp(cur, dxil::pred::kOeq, abs_frac_f, half);
                    // The tie goes up when the integer it moves away from is odd,
                    // and `trunc_i` is that integer: the truncated double's bit
                    // pattern is not its parity (-1.0's low bit is zero).
                    const dxil::V low_bit = mod.EmitBin(
                        cur, dxil::Bin::And, trunc_i, mod.IntConst(i64_t, 1));
                    const dxil::V truncated_odd = mod.EmitCmp(cur, dxil::pred::kNe, low_bit,
                                                              mod.IntConst(i64_t, 0));
                    const dxil::V round_up =
                        mod.EmitBin(cur, dxil::Bin::Or, frac_gt_half,
                                    mod.EmitBin(cur, dxil::Bin::And, frac_eq_half, truncated_odd));
                    // One step off the grid, away from zero: +1.0 or -1.0.  The
                    // minus one is the double 0xBFF0000000000000, not the i64 -1
                    // bitcast, which is a NaN.
                    const dxil::V minus_one = mod.EmitCast(
                        cur, dxil::Cast::Bitcast,
                        mod.IntConst(i64_t, static_cast<int64_t>(0xBFF0000000000000ull)), f64_t);
                    const dxil::V step = mod.EmitSelect(cur, neg, minus_one, one);
                    r = mod.EmitSelect(cur, round_up,
                                       mod.EmitBin(cur, dxil::Bin::Add, truncated, step), truncated);
                }
            }
            write64_bits(inst, as_bits(r));
            return true;
        }
        if (name == "v_fract_f64") {
            if (v.src.empty()) return false;
            use_doubles = true;
            use_int64 = true;
            // `x - floor(x)`: the fractional part the form answers, in [0, 1)
            // for every input a negative one included, over the same software
            // floor the rounding family below uses.
            const dxil::V x = as_f64(read64_bits(inst, v.src[0]));
            const dxil::V trunc_i = mod.EmitCast(cur, dxil::Cast::FpToSi, x, i64_t);
            const dxil::V truncated = mod.EmitCast(cur, dxil::Cast::SiToFp, trunc_i, f64_t);
            const dxil::V zero = mod.EmitCast(cur, dxil::Cast::Bitcast,
                                              mod.IntConst(i64_t, 0), f64_t);
            const dxil::V one = mod.EmitCast(cur, dxil::Cast::Bitcast,
                                             mod.IntConst(i64_t, 0x3FF0000000000000ull), f64_t);
            const dxil::V neg = mod.EmitCmp(cur, dxil::pred::kOlt, x, zero);
            const dxil::V exact = mod.EmitCmp(cur, dxil::pred::kOeq, x, truncated);
            const dxil::V adjust = mod.EmitBin(
                cur, dxil::Bin::And, neg,
                mod.EmitBin(cur, dxil::Bin::Xor, exact, mod.Bool(true)));
            const dxil::V floored =
                mod.EmitSelect(cur, adjust,
                               mod.EmitBin(cur, dxil::Bin::Sub, truncated, one), truncated);
            write64_bits(inst, as_bits(mod.EmitBin(cur, dxil::Bin::Sub, x, floored)));
            return true;
        }
        if (name == "v_frexp_exp_i32_f64" || name == "v_frexp_mant_f64") {
            if (v.src.empty()) return false;
            use_doubles = true;
            use_int64 = true;
            // The exponent the odd one out of the pair carries and the mantissa
            // the even one carries, the `_f64` sibling of the `v_frexp_*_f32`
            // pair above: the mantissa's exponent field is the format's one, and
            // a denormal is lifted by 2^600 first so its exponent can be counted
            // from the field it then has.
            const dxil::V bits = read64_bits(inst, v.src[0]);
            const dxil::V sign = mod.EmitBin(cur, dxil::Bin::And, bits,
                                             mod.IntConst(i64_t,
                                                          static_cast<int64_t>(1ull << 63)));
            const dxil::V man = mod.EmitBin(cur, dxil::Bin::And, bits,
                                            mod.IntConst(i64_t, 0x000FFFFFFFFFFFFFull));
            const dxil::V exp = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, bits, mod.IntConst(i64_t, 52)),
                mod.IntConst(i64_t, 0x7FF));
            const dxil::V zero_field =
                mod.EmitCmp(cur, dxil::pred::kEq, exp, mod.IntConst(i64_t, 0));
            const dxil::V man_zero =
                mod.EmitCmp(cur, dxil::pred::kEq, man, mod.IntConst(i64_t, 0));
            // 2^600, whose exponent field is the bias plus six hundred.
            const dxil::V lift = mod.EmitCast(
                cur, dxil::Cast::Bitcast,
                mod.IntConst(i64_t, static_cast<int64_t>(1623ull << 52)), f64_t);
            const dxil::V lifted = mod.EmitCast(
                cur, dxil::Cast::Bitcast,
                mod.EmitBin(cur, dxil::Bin::Mul,
                            mod.EmitCast(cur, dxil::Cast::Bitcast, bits, f64_t), lift),
                i64_t);
            const dxil::V lifted_exp = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, lifted, mod.IntConst(i64_t, 52)),
                mod.IntConst(i64_t, 0x7FF));
            if (name == "v_frexp_exp_i32_f64") {
                const dxil::V normal = mod.EmitBin(cur, dxil::Bin::Sub, exp,
                                                   mod.IntConst(i64_t, 1023));
                const dxil::V denormal = mod.EmitBin(cur, dxil::Bin::Sub, lifted_exp,
                                                     mod.IntConst(i64_t, 1023 + 600));
                const dxil::V r = mod.EmitSelect(cur, zero_field, denormal, normal);
                const dxil::V zeroed = mod.EmitSelect(
                    cur, man_zero, mod.IntConst(i64_t, 0), r);
                assign_first_write(
                    inst, mod.EmitCast(cur, dxil::Cast::Trunc, zeroed, i32_t));
            } else {
                const dxil::V normal_bits = mod.EmitBin(
                    cur, dxil::Bin::Or, sign,
                    mod.EmitBin(cur, dxil::Bin::Or, man,
                                mod.IntConst(i64_t, 0x3FF0000000000000ull)));
                const dxil::V lifted_man = mod.EmitBin(
                    cur, dxil::Bin::And, lifted, mod.IntConst(i64_t, 0x000FFFFFFFFFFFFFull));
                const dxil::V denormal_bits = mod.EmitBin(
                    cur, dxil::Bin::Or, sign,
                    mod.EmitBin(cur, dxil::Bin::Or, lifted_man,
                                mod.IntConst(i64_t, 0x3FF0000000000000ull)));
                const dxil::V r =
                    mod.EmitSelect(cur, zero_field, denormal_bits, normal_bits);
                write64_bits(inst, mod.EmitSelect(cur, man_zero, sign, r));
            }
            return true;
        }
        if (name == "v_sqrt_f64" || name == "v_rcp_f64" || name == "v_rsq_f64") {
            if (v.src.empty()) return false;
            use_doubles = true;
            const dxil::V x = as_f64(read64_bits(inst, v.src[0]));
            const dxil::V one = mod.EmitCast(cur, dxil::Cast::Bitcast,
                                             mod.IntConst(i64_t, 0x3FF0000000000000ull), f64_t);
            // A division on doubles is LLVM's `fdiv` in this module's encoding
            // (the float and integer division share one binary arity).
            auto fdiv = [&](dxil::V a, dxil::V b) { return mod.EmitBin(cur, dxil::Bin::SDiv, a, b); };
            auto double_bits = [&](uint64_t bits) -> dxil::V {
                return mod.EmitCast(cur, dxil::Cast::Bitcast,
                                    mod.IntConst(i64_t, static_cast<int64_t>(bits)), f64_t);
            };
            // The seed comes from the f32 unary the same instruction lowers to on
            // floats: 24 is the square root, 25 the reciprocal square root.
            auto seed = [&](uint32_t unary_op, dxil::V operand) -> dxil::V {
                return mod.EmitCast(
                    cur, dxil::Cast::FpExt,
                    mod.EmitCall(cur, ensure_unary_f32(),
                                 {mod.I32(unary_op),
                                  mod.EmitCast(cur, dxil::Cast::FpTrunc, operand, f32_t)}),
                    f64_t);
            };
            dxil::V r{};
            if (name == "v_rcp_f64") {
                // A reciprocal is an IEEE division, which the module's fdiv is
                // over the whole double range.
                r = fdiv(one, x);
            } else {
                const dxil::V x_bits = as_bits(x);
                const dxil::V x_exp = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::LShr, x_bits, mod.IntConst(i64_t, 52)),
                    mod.IntConst(i64_t, 0x7FF));
                const dxil::V x_sign = mod.EmitBin(
                    cur, dxil::Bin::And, x_bits,
                    mod.IntConst(i64_t, static_cast<int64_t>(1ull << 63)));
                const dxil::V x_neg = mod.EmitCmp(cur, dxil::pred::kNe, x_sign,
                                                  mod.IntConst(i64_t, 0));
                // The seed is a single-precision unary, so an operand outside
                // single precision's range would seed it with inf or zero and the
                // step would answer inf or NaN - and the f64 roots are used
                // precisely on magnitudes an f32 cannot hold.  The operand is
                // renormalized into [1, 4): a normal has its exponent field
                // replaced by the bias (giving 1.f, in [1, 2)) and a denormal is
                // scaled up by 2^600 instead, since its field carries no exponent.
                // The power of two that was stripped is kept even, by doubling
                // the significand when it is odd, so the scale put back is a whole
                // power of two.
                const dxil::V denormal = mod.EmitCmp(cur, dxil::pred::kEq, x_exp,
                                                     mod.IntConst(i64_t, 0));
                // A denormal is first lifted into the normal range by 2^600 (the
                // smallest denormal times 2^600 is still a normal double), and
                // the lift is taken back off its exponent below, so one strip
                // serves both cases.
                const dxil::V lifted = mod.EmitBin(
                    cur, dxil::Bin::Mul, x,
                    double_bits(static_cast<uint64_t>(1023 + 600) << 52));
                const dxil::V operand = mod.EmitSelect(cur, denormal, lifted, x);
                const dxil::V operand_bits = as_bits(operand);
                const dxil::V operand_exp = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::LShr, operand_bits, mod.IntConst(i64_t, 52)),
                    mod.IntConst(i64_t, 0x7FF));
                const dxil::V stripped_bits = mod.EmitBin(
                    cur, dxil::Bin::Or,
                    mod.EmitBin(cur, dxil::Bin::And, operand_bits,
                                mod.IntConst(i64_t, static_cast<int64_t>(0x800FFFFFFFFFFFFFull))),
                    mod.IntConst(i64_t, static_cast<int64_t>(1023ull << 52)));
                const dxil::V significand = mod.EmitCast(
                    cur, dxil::Cast::Bitcast, stripped_bits, f64_t);
                // The exponent `e` with x = significand * 2^e: the stripped field
                // less the bias, less the 2^600 a denormal was lifted by.
                const dxil::V stripped_exp = mod.EmitBin(
                    cur, dxil::Bin::Sub,
                    mod.EmitBin(cur, dxil::Bin::Sub, operand_exp,
                                mod.IntConst(i64_t, 1023)),
                    mod.EmitSelect(cur, denormal, mod.IntConst(i64_t, 600),
                                   mod.IntConst(i64_t, 0)));
                const dxil::V odd = mod.EmitCmp(
                    cur, dxil::pred::kNe,
                    mod.EmitBin(cur, dxil::Bin::And, stripped_exp, mod.IntConst(i64_t, 1)),
                    mod.IntConst(i64_t, 0));
                const dxil::V adjusted = mod.EmitSelect(
                    cur, odd,
                    mod.EmitBin(cur, dxil::Bin::Mul, significand, double_bits(0x4000000000000000ull)),
                    significand);
                const dxil::V even_exp = mod.EmitSelect(
                    cur, odd,
                    mod.EmitBin(cur, dxil::Bin::Sub, stripped_exp, mod.IntConst(i64_t, 1)),
                    stripped_exp);
                const dxil::V half_exp = mod.EmitBin(cur, dxil::Bin::AShr, even_exp,
                                                     mod.IntConst(i64_t, 1));
                // The scale goes back on through the result's exponent field,
                // which is the exact power of two the renormalization took off.
                auto scale_result = [&](dxil::V value, dxil::V half) -> dxil::V {
                    const dxil::V bits = as_bits(value);
                    const dxil::V field = mod.EmitBin(
                        cur, dxil::Bin::And,
                        mod.EmitBin(cur, dxil::Bin::LShr, bits, mod.IntConst(i64_t, 52)),
                        mod.IntConst(i64_t, 0x7FF));
                    const dxil::V scaled_bits = mod.EmitBin(
                        cur, dxil::Bin::Or,
                        mod.EmitBin(cur, dxil::Bin::And, bits,
                                    mod.IntConst(i64_t, static_cast<int64_t>(0x800FFFFFFFFFFFFFull))),
                        mod.EmitBin(cur, dxil::Bin::Shl,
                                    mod.EmitBin(cur, dxil::Bin::Add, field, half),
                                    mod.IntConst(i64_t, 52)));
                    return mod.EmitCast(cur, dxil::Cast::Bitcast, scaled_bits, f64_t);
                };
                const dxil::V is_zero = mod.EmitCmp(cur, dxil::pred::kOeq, x, double_bits(0));
                const dxil::V negative = mod.EmitCmp(cur, dxil::pred::kOlt, x, double_bits(0));
                const dxil::V special = mod.EmitCmp(cur, dxil::pred::kEq, x_exp,
                                                    mod.IntConst(i64_t, 0x7FF));
                // A NaN is an infinity's exponent field with a mantissa: the
                // reciprocal square root of one is not zero, only +inf's is.
                const dxil::V nan = mod.EmitBin(
                    cur, dxil::Bin::And, special,
                    mod.EmitCmp(cur, dxil::pred::kNe,
                                mod.EmitBin(cur, dxil::Bin::And, x_bits,
                                            mod.IntConst(i64_t,
                                                         static_cast<int64_t>(0x000FFFFFFFFFFFFFull))),
                                mod.IntConst(i64_t, 0)));
                if (name == "v_sqrt_f64") {
                    // f64 sqrt has no DXIL intrinsic; one Newton step from the f32
                    // square root, y1 = 0.5 * (y0 + m / y0), over the
                    // renormalized significand.  One step from a 24-bit seed
                    // leaves about 24 ulp of a double, so this is an
                    // approximation and not the correctly rounded answer the
                    // hardware form gives.
                    const dxil::V y0 = seed(24u, adjusted);
                    const dxil::V step = mod.EmitBin(
                        cur, dxil::Bin::Mul, double_bits(0x3FE0000000000000ull),
                        mod.EmitBin(cur, dxil::Bin::Add, y0, fdiv(adjusted, y0)));
                    r = scale_result(step, half_exp);
                    // A zero's square root is that zero (either sign), an
                    // infinity's is itself and a NaN's is that NaN, and a
                    // negative value - the negative infinity included - answers
                    // the NaN it has no root for.  The negative select comes
                    // before the others so the seed's own NaN cannot have its
                    // exponent field scaled into a value.
                    r = mod.EmitSelect(cur, negative, double_bits(0x7FF8000000000000ull), r);
                    r = mod.EmitSelect(cur, is_zero, x, r);
                    r = mod.EmitSelect(cur, special, x, r);
                    r = mod.EmitSelect(
                        cur,
                        mod.EmitBin(cur, dxil::Bin::And, special, x_neg),
                        double_bits(0x7FF8000000000000ull), r);
                } else {
                    // v_rsq_f64 = 1 / sqrt(x): the same step for the reciprocal,
                    // y1 = y0 * (1.5 - 0.5 * m * y0 * y0), and the scale goes
                    // back on the other way round.  A zero has no reciprocal
                    // root (the answer is the signed infinity), +inf answers +0
                    // and -inf or a NaN the quiet NaN.
                    const dxil::V y0 = seed(25u, adjusted);
                    const dxil::V y0_sq = mod.EmitBin(cur, dxil::Bin::Mul, y0, y0);
                    const dxil::V correction =
                        mod.EmitBin(cur, dxil::Bin::Sub, double_bits(0x3FF8000000000000ull),
                                    mod.EmitBin(cur, dxil::Bin::Mul, double_bits(0x3FE0000000000000ull),
                                                mod.EmitBin(cur, dxil::Bin::Mul, adjusted, y0_sq)));
                    const dxil::V step = mod.EmitBin(cur, dxil::Bin::Mul, y0, correction);
                    r = scale_result(step, mod.EmitBin(cur, dxil::Bin::Sub,
                                                       mod.IntConst(i64_t, 0), half_exp));
                    r = mod.EmitSelect(cur, negative, double_bits(0x7FF8000000000000ull), r);
                    const dxil::V inf_bits = mod.EmitBin(
                        cur, dxil::Bin::Or, x_sign,
                        mod.IntConst(i64_t, static_cast<int64_t>(0x7FF0000000000000ull)));
                    r = mod.EmitSelect(cur, is_zero, as_f64(inf_bits), r);
                    r = mod.EmitSelect(
                        cur, special,
                        mod.EmitSelect(cur,
                                       mod.EmitBin(cur, dxil::Bin::Or, nan, x_neg),
                                       double_bits(0x7FF8000000000000ull), double_bits(0)),
                        r);
                }
            }
            write64_bits(inst, as_bits(r));
            return true;
        }
        if (name == "v_cmp_class_f64" || name == "v_cmpx_class_f64") {
            if (v.src.size() < 2u) return false;
            use_doubles = true;
            use_int64 = true;
            const dxil::V x = as_f64(read64_bits(inst, v.src[0]));
            const dxil::V cls_mask = read_op(cur, inst, v.src[1]);
            // The class mask is a dword, the bits the compare asks about, while
            // the value it is tested against is an i64: the mask is widened once
            // so the two sides of every AND are the same type.
            const dxil::V cls_bits =
                mod.EmitCast(cur, dxil::Cast::ZExt, cls_mask, i64_t);
            const dxil::V bits = as_bits(x);
            const dxil::V sign = mod.EmitBin(cur, dxil::Bin::And, bits,
                                             mod.IntConst(i64_t, static_cast<int64_t>(1ull << 63)));
            const dxil::V exp_field = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, bits, mod.IntConst(i64_t, 52)),
                mod.IntConst(i64_t, 0x7FF));
            const dxil::V mantissa = mod.EmitBin(
                cur, dxil::Bin::And, bits, mod.IntConst(i64_t, 0x000FFFFFFFFFFFFFull));
            const dxil::V zero_exp = mod.EmitCmp(cur, dxil::pred::kEq, exp_field, mod.IntConst(i64_t, 0));
            const dxil::V zero_man = mod.EmitCmp(cur, dxil::pred::kEq, mantissa, mod.IntConst(i64_t, 0));
            const dxil::V inf_exp = mod.EmitCmp(cur, dxil::pred::kEq, exp_field, mod.IntConst(i64_t, 0x7FF));
            const dxil::V is_neg = mod.EmitCmp(cur, dxil::pred::kNe, sign, mod.IntConst(i64_t, 0));
            const dxil::V is_pos = mod.EmitCmp(cur, dxil::pred::kEq, sign, mod.IntConst(i64_t, 0));
            const dxil::V is_neg_zero = mod.EmitBin(cur, dxil::Bin::And,
                                                    mod.EmitBin(cur, dxil::Bin::And, zero_exp, zero_man), is_neg);
            const dxil::V is_pos_zero = mod.EmitBin(cur, dxil::Bin::And,
                                                    mod.EmitBin(cur, dxil::Bin::And, zero_exp, zero_man), is_pos);
            const dxil::V is_denormal = mod.EmitBin(cur, dxil::Bin::And, zero_exp,
                                                    mod.EmitCmp(cur, dxil::pred::kNe, mantissa, mod.IntConst(i64_t, 0)));
            const dxil::V is_normal = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitCmp(cur, dxil::pred::kUgtI, exp_field, mod.IntConst(i64_t, 0)),
                mod.EmitCmp(cur, dxil::pred::kUltI, exp_field, mod.IntConst(i64_t, 0x7FF)));
            const dxil::V is_inf = mod.EmitBin(cur, dxil::Bin::And, inf_exp, zero_man);
            const dxil::V is_nan = mod.EmitBin(cur, dxil::Bin::And, inf_exp,
                                               mod.EmitCmp(cur, dxil::pred::kNe, mantissa, mod.IntConst(i64_t, 0)));
            // The quiet bit of the mantissa (bit 51) is what separates a quiet
            // NaN from a signalling one: both NaN classes are sign-agnostic, so
            // the mask's two lowest bits are not a sign split.
            const dxil::V quiet = mod.EmitCmp(
                cur, dxil::pred::kNe,
                mod.EmitBin(cur, dxil::Bin::And, mantissa,
                            mod.IntConst(i64_t, static_cast<int64_t>(1ull << 51))),
                mod.IntConst(i64_t, 0));
            const dxil::V is_snan = mod.EmitBin(cur, dxil::Bin::And, is_nan,
                                                mod.EmitBin(cur, dxil::Bin::Xor, quiet, mod.Bool(true)));
            const dxil::V is_qnan = mod.EmitBin(cur, dxil::Bin::And, is_nan, quiet);
            auto class_match = [&](dxil::V cond, FpClass cls) -> dxil::V {
                const dxil::V bit = mod.IntConst(
                    i64_t, static_cast<int64_t>(FpClassBit(cls)));
                return mod.EmitBin(cur, dxil::Bin::And, cond,
                                   mod.EmitCmp(cur, dxil::pred::kNe,
                                               mod.EmitBin(cur, dxil::Bin::And, cls_bits, bit),
                                               mod.IntConst(i64_t, 0)));
            };
            auto with_class = [&](dxil::V acc, dxil::V cond, FpClass cls) -> dxil::V {
                return mod.EmitBin(cur, dxil::Bin::Or, acc, class_match(cond, cls));
            };
            // OR together the class-bit matches in the order the ISA numbers the
            // mask: bit 0 is sNaN, then qNaN, -inf, -normal, -denormal, -0, +0,
            // +denormal, +normal, +inf.  `FpClassBit` in rdna2_isa.h is the one
            // place that numbering is written down, and the reference rule
            // `ClassMaskMatchesF64` next to it is what the tests pin.
            dxil::V any_match = class_match(is_snan, FpClass::kSnan);
            any_match = with_class(any_match, is_qnan, FpClass::kQnan);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_inf, is_neg), FpClass::kNegInf);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_normal, is_neg),
                                   FpClass::kNegNormal);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_denormal, is_neg),
                                   FpClass::kNegDenormal);
            any_match = with_class(any_match, is_neg_zero, FpClass::kNegZero);
            any_match = with_class(any_match, is_pos_zero, FpClass::kPosZero);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_denormal, is_pos),
                                   FpClass::kPosDenormal);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_normal, is_pos),
                                   FpClass::kPosNormal);
            any_match = with_class(any_match,
                                   mod.EmitBin(cur, dxil::Bin::And, is_inf, is_pos), FpClass::kPosInf);
            const dxil::V result = mod.EmitSelect(cur, any_match, mod.I32(UINT32_MAX), mod.I32(0));
            if (name.rfind("v_cmpx_", 0) == 0) {
                write_exec_mask(cur, inst, {result, result}, SaveMaskForm{});
            } else {
                assign_first_write(inst, result);
            }
            return true;
        }
        if (name == "v_ldexp_f64") {
            if (v.src.size() < 2u) return false;
            use_doubles = true;
            use_int64 = true;
            const dxil::V x = as_f64(read64_bits(inst, v.src[0]));
            const dxil::V exp = read_op(cur, inst, v.src[1]);
            // ldexp(x, exp) = x * 2^exp, done by adjusting the exponent field.
            const dxil::V x_bits = as_bits(x);
            const dxil::V x_sign = mod.EmitBin(cur, dxil::Bin::And, x_bits,
                                               mod.IntConst(i64_t, static_cast<int64_t>(1ull << 63)));
            const dxil::V x_exp = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, x_bits, mod.IntConst(i64_t, 52)),
                mod.IntConst(i64_t, 0x7FF));
            const dxil::V x_man = mod.EmitBin(
                cur, dxil::Bin::And, x_bits, mod.IntConst(i64_t, 0x000FFFFFFFFFFFFFull));
            const dxil::V new_exp = mod.EmitBin(cur, dxil::Bin::Add, x_exp,
                                                mod.EmitCast(cur, dxil::Cast::SExt, exp, i64_t));
            // Adjusting the exponent field is only the right answer for a finite
            // non-zero operand: a zero's field is zero and adding the scale to it
            // would make a non-zero value out of nothing, and an infinity's 0x7FF
            // field wraps into the normal range.  Both are selected back to the
            // operand, as the reference rule `LdexpF64` answers them.
            const dxil::V zero_exp_field = mod.EmitCmp(cur, dxil::pred::kEq, x_exp,
                                                       mod.IntConst(i64_t, 0));
            const dxil::V special_exp_field = mod.EmitCmp(cur, dxil::pred::kEq, x_exp,
                                                          mod.IntConst(i64_t, 0x7FF));
            const dxil::V overflow = mod.EmitCmp(cur, dxil::pred::kSge, new_exp,
                                                 mod.IntConst(i64_t, 0x7FF));
            const dxil::V underflow = mod.EmitCmp(cur, dxil::pred::kSle, new_exp,
                                                  mod.IntConst(i64_t, 0));
            const dxil::V in_range_bits = mod.EmitBin(
                cur, dxil::Bin::Or,
                mod.EmitBin(cur, dxil::Bin::Or, x_sign,
                            mod.EmitBin(cur, dxil::Bin::Shl,
                                        mod.EmitBin(cur, dxil::Bin::And, new_exp,
                                                    mod.IntConst(i64_t, 0x7FF)),
                                        mod.IntConst(i64_t, 52))),
                x_man);
            const dxil::V inf_bits = mod.EmitBin(
                cur, dxil::Bin::Or, x_sign,
                mod.IntConst(i64_t, static_cast<int64_t>(0x7FF0000000000000ull)));
            // A result that runs off the top of the range is the infinity it
            // overflowed to and one that runs off the bottom is the zero it
            // underflowed to (a denormal result is flushed, which is the gap the
            // reference rule names).  The special operands win over both.
            dxil::V new_bits = mod.EmitSelect(cur, overflow, inf_bits, in_range_bits);
            new_bits = mod.EmitSelect(cur, underflow, x_sign, new_bits);
            new_bits = mod.EmitSelect(cur, zero_exp_field, x_bits, new_bits);
            new_bits = mod.EmitSelect(cur, special_exp_field, x_bits, new_bits);
            // The exponent field is adjusted directly; the bits are the value
            // written back (a double handed to the pair splitter would be the
            // module's own type error).
            write64_bits(inst, new_bits);
            return true;
        }
        // `v_trig_preop_f64` stays unimplemented.  It reduces a sine or cosine
        // argument into the quarter-wave the sine hardware works over, and DXIL
        // has no f64 argument reduction to lower it onto: handing the value
        // through unchanged would answer the wrong question silently, so the
        // instruction keeps the conservative fallback that names it as a gap
        // (docs/TIER3_PROGRESS.md) instead of a lower that looks like one.
        return false;
    };

    // The dot products and the packed conversions (VOP3P and VOP3 forms).
    auto dot_convert_op = [&](const IrInst& inst, const ValuFields& v,
                              std::string_view name) -> bool {
        if (name.rfind("v_dot", 0) == 0) {
            if (v.src.size() < 2u) return false;
            // The packed-halves extractions below read the sources' bits, so
            // an f32-typed register (an interpolated input) is bitcast to the
            // i32 its bits live in; an i32 passes through unchanged.
            const dxil::V a = reg_bits(read_op(cur, inst, v.src[0]));
            const dxil::V b = reg_bits(read_op(cur, inst, v.src[1]));
            // The `c` forms accumulate into the destination register.
            const bool accumulate = name == "v_dot2c_f32_f16" || name == "v_dot4c_i32_i8";
            const dxil::V old =
                (accumulate && !inst.writes.empty()) ? get_val(inst.writes[0].second, i32_t)
                                                     : mod.I32(0);
            dxil::V r{};
            if (name == "v_dot2_f32_f16" || name == "v_dot2c_f32_f16") {
                // Each source's two halves multiplied as floats and added.
                const dxil::V p0 = mod.EmitBin(cur, dxil::Bin::Mul, from_f16(part_of(a, 0, 16u)),
                                               from_f16(part_of(b, 0, 16u)));
                const dxil::V p1 = mod.EmitBin(cur, dxil::Bin::Mul, from_f16(part_of(a, 1, 16u)),
                                               from_f16(part_of(b, 1, 16u)));
                dxil::V sum = mod.EmitBin(cur, dxil::Bin::Add, p0, p1);
                if (accumulate) sum = mod.EmitBin(cur, dxil::Bin::Add, sum, as_f32(old));
                r = as_i32(sum);
            } else if (name == "v_dot2_i32_i16" || name == "v_dot2_u32_u16") {
                r = dot_parts(a, b, 2u, 16u, name == "v_dot2_i32_i16");
            } else if (name == "v_dot4_i32_i8" || name == "v_dot4c_i32_i8") {
                // DXIL's packed signed-byte dot with its accumulator.
                r = mod.EmitCall(cur, ensure_dot4_i8(),
                                 {mod.I32(163u), reg_bits(old), a, b});
            } else if (name == "v_dot4_u32_u8") {
                r = dot_parts(a, b, 4u, 8u, false);
            } else if (name == "v_dot8_u32_u4") {
                r = dot_parts(a, b, 8u, 4u, false);
            } else if (name == "v_dot8_i32_i4") {
                r = dot_parts(a, b, 8u, 4u, true);
            } else {
                return false;
            }
            assign_first_write(inst, r);
            return true;
        }
        // The packed conversions: two values into the two halves of a dword.
        if (name == "v_cvt_pkrtz_f16_f32" && v.src.size() >= 2u) {
            // The two floats as f16 (the host's conversion rounds to nearest
            // even, which is the console's default mode).
            assign_first_write(inst, pack16(to_f16(read_f32(cur, inst, v.src[0])),
                                            to_f16(read_f32(cur, inst, v.src[1]))));
            return true;
        }
        if ((name == "v_cvt_pknorm_i16_f32" || name == "v_cvt_pknorm_u16_f32") &&
            v.src.size() >= 2u) {
            // Both floats scaled into the normalised range: -1 maps to the low
            // end of the range and +1 to the high one.
            const bool sign = name == "v_cvt_pknorm_i16_f32";
            auto conv = [&](dxil::V f) -> dxil::V {
                const dxil::V neg = mod.EmitCmp(cur, dxil::pred::kOlt, f, float_const(0.0f));
                const dxil::V scale = mod.EmitSelect(cur, neg, float_const(32768.0f),
                                                     float_const(sign ? 32767.0f : 65535.0f));
                const dxil::V scaled =
                    unary_f32(mod.EmitBin(cur, dxil::Bin::Mul, f, scale), 26u);
                if (sign) {
                    return clamp16(mod.EmitCast(cur, dxil::Cast::FpToSi, scaled, i32_t),
                                   -32768, 32767);
                }
                const dxil::V lo = mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kOlt, scaled, float_const(0.0f)),
                    float_const(0.0f), scaled);
                return clamp16(mod.EmitCast(cur, dxil::Cast::FpToUi, lo, i32_t), 0, 65535);
            };
            assign_first_write(inst, pack16(conv(read_f32(cur, inst, v.src[0])),
                                            conv(read_f32(cur, inst, v.src[1]))));
            return true;
        }
        if ((name == "v_cvt_pk_u16_u32" || name == "v_cvt_pk_i16_i32" ||
             name == "v_cvt_pk_u8_f32") &&
            v.src.size() >= 2u) {
            const bool sign = name == "v_cvt_pk_i16_i32";
            auto clamp_i = [&](dxil::V x) -> dxil::V {
                if (sign) return clamp16(x, -32768, 32767);
                const dxil::V lo = mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kSlt, x, mod.I32(0)), mod.I32(0), x);
                return clamp16(lo, 0, 65535);
            };
            assign_first_write(inst, pack16(clamp_i(read_op(cur, inst, v.src[0])),
                                            clamp_i(read_op(cur, inst, v.src[1]))));
            return true;
        }
        if (name == "v_cvt_pk_u8_f32" && v.src.size() >= 3u) {
            // src0 rounded to nearest even and saturated to a byte, placed in
            // the byte src1 selects of src2.
            const dxil::V f = unary_f32(read_f32(cur, inst, v.src[0]), 26u);
            const dxil::V above = mod.EmitCmp(cur, dxil::pred::kOlt, f, float_const(0.0f));
            const dxil::V clamped = mod.EmitSelect(cur, above, float_const(0.0f),
                                                   max_min(f, float_const(255.0f), false));
            const dxil::V x = mod.EmitCast(cur, dxil::Cast::FpToUi, clamped, i32_t);
            const dxil::V which = mod.EmitBin(
                cur, dxil::Bin::And, read_op(cur, inst, v.src[1]), mod.I32(3u));
            const dxil::V at = mod.EmitBin(cur, dxil::Bin::Shl, which, mod.I32(3u));
            const dxil::V hole = mod.EmitBin(
                cur, dxil::Bin::Xor, mod.EmitBin(cur, dxil::Bin::Shl, mod.I32(0xFFu), at),
                mod.I32(UINT32_MAX));
            const dxil::V kept =
                mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, v.src[2]), hole);
            assign_first_write(inst, mod.EmitBin(
                cur, dxil::Bin::Or, kept, mod.EmitBin(cur, dxil::Bin::Shl, x, at)));
            return true;
        }
        return false;
    };

    // An amplification program's dispatch (stage F6): the group asks for the
    // counts the console's container declares and hands the mesh stages the
    // payload it was given.  An amplification program dispatches once, at the
    // exit it reaches, so the call sits beside the return of every block that
    // ends the program.
    auto as_payload_dword = [&](uint32_t k) -> dxil::V {
        const uint32_t reg = static_cast<uint32_t>(program.as_payload_sgpr) + k;
        for (const auto& [r, sv] : ir.inputs) {
            if (r.kind == Reg::Kind::S && r.index == reg) return get_val(sv, i32_t);
        }
        return mod.I32(0);
    };
    auto emit_dispatch_mesh = [&](size_t b) {
        std::vector<dxil::V> args = {mod.I32(173), mod.I32(program.as_dispatch[0]),
                                     mod.I32(program.as_dispatch[1]),
                                     mod.I32(program.as_dispatch[2])};
        if (as_payload_dwords > 0u) {
            // The payload the program was handed: the dwords of the user data
            // from the base scalar register up, copied into the slot DXIL's
            // intrinsic names.  Group shared memory is not something an
            // amplification stage has, which is why the payload does not come
            // from an LDS block.
            for (uint32_t k = 0; k < as_payload_dwords; ++k) {
                mod.EmitStore(b, mod.EmitField(b, as_payload_ptr, k),
                              as_payload_dword(k));
            }
            args.push_back(as_payload_ptr);
        }
        mod.EmitCall(b, ensure_dispatch_mesh(), args);
    };

    // A mesh program's flat thread id inside its group: the group's first
    // lane (which the host reports per wave) rounded down, plus the lane.
    auto mesh_thread = [&]() -> dxil::V {
        const size_t e = dxil_blocks.empty() ? 0u : dxil_blocks[0];
        const dxil::V flat = mod.EmitCall(e, ensure_flat_thread(), {mod.I32(96)});
        const dxil::V first = mod.EmitCall(e, ensure_wave_read_first(), {mod.I32(118), flat});
        const uint32_t wave = host_wave;
        const dxil::V base =
            mod.EmitBin(e, dxil::Bin::And, first, mod.I32(~(wave - 1u)));
        const dxil::V lane = mod.EmitCall(e, ensure_wave_lane_idx(), {mod.I32(111)});
        return mod.EmitBin(e, dxil::Bin::Add, base, lane);
    };

    // --- The ALU forms the earlier batches left open (issue #141) ------------
    //
    // One lambda for the vector forms no earlier batch lowered: the bit
    // reversals and the logics, the round-to-integer conversions, the `frexp`
    // split, the accumulate-into-the-destination products, the multiply-add
    // against a literal, the mantissa scalings, the masked and quad sums of
    // absolute differences, the eight-bit lerp, the 16-bit three-way medians,
    // the packed normalised conversions and the mixed-precision FMA.  Where a
    // form has a bit pattern to get right, the rule is also stated over plain
    // integers in `rdna2_isa.cpp` (`BitReverse32`, `FrexpSplitF32`,
    // `FrexpSplitF16`, `MsadU8`, `QsadPkU16U8`, `LerpU8`, `SatPkU8I16`) and
    // `test_rdna2_alu_parity` checks both sides, because a lowering that
    // answers the wrong question emits a module a validator accepts.
    auto alu_parity_op = [&](const IrInst& inst, const ValuFields& v,
                             std::string_view name) -> bool {
        const auto is = [&](std::string_view n) { return name == n; };
        const bool high_half = ((v.opsel >> 3) & 1u) != 0u;

        // The bits of `x` in the opposite order: the five halving swaps the
        // ISA's own rule for `s_brev_b32`/`v_bfrev_b32` describes.
        const auto reverse32 = [&](dxil::V x) -> dxil::V {
            static constexpr uint32_t kLo[5] = {0x55555555u, 0x33333333u, 0x0F0F0F0Fu,
                                                0x00FF00FFu, 0x0000FFFFu};
            for (uint32_t r = 0; r < 5u; ++r) {
                const uint32_t w = 1u << r;
                const dxil::V lo = mod.I32(kLo[r]);
                const dxil::V left = mod.EmitBin(cur, dxil::Bin::Shl,
                                                 mod.EmitBin(cur, dxil::Bin::And, x, lo),
                                                 mod.I32(w));
                const dxil::V right = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(w)), lo);
                x = mod.EmitBin(cur, dxil::Bin::Or, left, right);
            }
            return x;
        };

        // `x * 2^n` by adding `n` to the exponent field of a float: the right
        // answer only for a finite non-zero operand, so a zero's field and an
        // infinity's are selected back to the operand, an exponent that runs
        // off the top becomes an infinity and one that runs off the bottom the
        // signed zero it underflowed to (the reference rule `LdexpF32`).
        const auto ldexp32 = [&](dxil::V x, dxil::V n) -> dxil::V {
            const dxil::V bits = as_i32(x);
            const dxil::V sign = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x80000000u));
            const dxil::V man = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x007FFFFFu));
            const dxil::V exp = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, bits, mod.I32(23u)), mod.I32(0xFFu));
            const dxil::V nex = mod.EmitBin(cur, dxil::Bin::Add, exp, n);
            const dxil::V zero_field = mod.EmitCmp(cur, dxil::pred::kEq, exp, mod.I32(0u));
            const dxil::V max_field = mod.EmitCmp(cur, dxil::pred::kUgeI, exp, mod.I32(0xFFu));
            const dxil::V over = mod.EmitCmp(cur, dxil::pred::kUgeI, nex, mod.I32(0xFFu));
            const dxil::V under = mod.EmitCmp(cur, dxil::pred::kUleI, nex, mod.I32(0u));
            const dxil::V in_range = mod.EmitBin(
                cur, dxil::Bin::Or, sign,
                mod.EmitBin(cur, dxil::Bin::Or,
                            mod.EmitBin(cur, dxil::Bin::Shl,
                                        mod.EmitBin(cur, dxil::Bin::And, nex, mod.I32(0xFFu)),
                                        mod.I32(23u)),
                            man));
            const dxil::V inf =
                mod.EmitBin(cur, dxil::Bin::Or, sign, mod.I32(0x7F800000u));
            dxil::V r = mod.EmitSelect(cur, over, inf, in_range);
            r = mod.EmitSelect(cur, under, sign, r);
            r = mod.EmitSelect(cur, zero_field, bits, r);
            r = mod.EmitSelect(cur, max_field, bits, r);
            return as_f32(r);
        };
        // The same for a half: a five-bit exponent field biased by 15.
        const auto ldexp16 = [&](dxil::V half, dxil::V n) -> dxil::V {
            const dxil::V sign = mod.EmitBin(cur, dxil::Bin::And, half, mod.I32(0x8000u));
            const dxil::V man = mod.EmitBin(cur, dxil::Bin::And, half, mod.I32(0x03FFu));
            const dxil::V exp = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, half, mod.I32(10u)), mod.I32(0x1Fu));
            const dxil::V nex = mod.EmitBin(cur, dxil::Bin::Add, exp, n);
            const dxil::V zero_field = mod.EmitCmp(cur, dxil::pred::kEq, exp, mod.I32(0u));
            const dxil::V max_field = mod.EmitCmp(cur, dxil::pred::kUgeI, exp, mod.I32(0x1Fu));
            const dxil::V over = mod.EmitCmp(cur, dxil::pred::kUgeI, nex, mod.I32(0x1Fu));
            const dxil::V under = mod.EmitCmp(cur, dxil::pred::kUleI, nex, mod.I32(0u));
            const dxil::V in_range = mod.EmitBin(
                cur, dxil::Bin::Or, sign,
                mod.EmitBin(cur, dxil::Bin::Or,
                            mod.EmitBin(cur, dxil::Bin::Shl,
                                        mod.EmitBin(cur, dxil::Bin::And, nex, mod.I32(0x1Fu)),
                                        mod.I32(10u)),
                            man));
            const dxil::V inf = mod.EmitBin(cur, dxil::Bin::Or, sign, mod.I32(0x7C00u));
            dxil::V r = mod.EmitSelect(cur, over, inf, in_range);
            r = mod.EmitSelect(cur, under, sign, r);
            r = mod.EmitSelect(cur, zero_field, half, r);
            r = mod.EmitSelect(cur, max_field, half, r);
            return r;
        };

        if (is("v_not_b32") && !v.src.empty()) {
            assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Xor,
                                                 read_op(cur, inst, v.src[0]),
                                                 mod.I32(UINT32_MAX)));
            return true;
        }
        if (is("v_bfrev_b32") && !v.src.empty()) {
            assign_first_write(inst, reverse32(read_op(cur, inst, v.src[0])));
            return true;
        }
        if (is("v_xnor_b32") && v.src.size() >= 2u) {
            const dxil::V x = mod.EmitBin(cur, dxil::Bin::Xor, read_op(cur, inst, v.src[0]),
                                          read_op(cur, inst, v.src[1]));
            assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Xor, x, mod.I32(UINT32_MAX)));
            return true;
        }
        if ((is("v_cvt_rpi_i32_f32") || is("v_cvt_flr_i32_f32")) && !v.src.empty()) {
            // Round to the nearest even integer (26) or to the one below (27),
            // then convert: the same rule `ctest` reads back from the module.
            const dxil::V whole = unary_f32(read_f32(cur, inst, v.src[0]),
                                            is("v_cvt_rpi_i32_f32") ? 26u : 27u);
            assign_first_write(inst, mod.EmitCast(cur, dxil::Cast::FpToSi, whole, i32_t));
            return true;
        }
        if ((is("v_frexp_exp_i32_f32") || is("v_frexp_mant_f32")) && !v.src.empty()) {
            // The exponent the odd one out of the pair carries, and the
            // mantissa the even one carries: the same split `FrexpSplitF32`
            // states over plain bits, a denormal normalized by the leading-zero
            // count of its mantissa.
            const dxil::V bits = as_i32(read_f32(cur, inst, v.src[0]));
            const dxil::V sign = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x80000000u));
            const dxil::V man = mod.EmitBin(cur, dxil::Bin::And, bits, mod.I32(0x007FFFFFu));
            const dxil::V exp = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, bits, mod.I32(23u)), mod.I32(0xFFu));
            const dxil::V zero_field = mod.EmitCmp(cur, dxil::pred::kEq, exp, mod.I32(0u));
            const dxil::V man_zero = mod.EmitCmp(cur, dxil::pred::kEq, man, mod.I32(0u));
            const dxil::V leading = mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(33u), man});
            const dxil::V shift =
                mod.EmitBin(cur, dxil::Bin::Sub, leading, mod.I32(8u));
            if (is("v_frexp_exp_i32_f32")) {
                const dxil::V normal = mod.EmitBin(cur, dxil::Bin::Sub, exp, mod.I32(127u));
                const dxil::V denormal =
                    mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(-126), shift);
                const dxil::V r = mod.EmitSelect(cur, zero_field, denormal, normal);
                assign_first_write(inst, mod.EmitSelect(cur, man_zero, mod.I32(0u), r));
            } else {
                const dxil::V normalized = mod.EmitBin(
                    cur, dxil::Bin::Or,
                    mod.EmitBin(cur, dxil::Bin::Shl, man, shift), mod.I32(0x3F800000u));
                const dxil::V normal = mod.EmitBin(cur, dxil::Bin::Or, sign, man);
                const dxil::V denormal_bits = mod.EmitBin(cur, dxil::Bin::Or, sign, normalized);
                const dxil::V r = mod.EmitSelect(cur, zero_field, denormal_bits, normal);
                assign_first_write(inst, mod.EmitSelect(cur, man_zero, sign, r));
            }
            return true;
        }
        if ((is("v_frexp_exp_i16_f16") || is("v_frexp_mant_f16")) && !v.src.empty()) {
            const dxil::V half = half_src(inst, v, 0);
            const dxil::V sign = mod.EmitBin(cur, dxil::Bin::And, half, mod.I32(0x8000u));
            const dxil::V man = mod.EmitBin(cur, dxil::Bin::And, half, mod.I32(0x03FFu));
            const dxil::V exp = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, half, mod.I32(10u)), mod.I32(0x1Fu));
            const dxil::V zero_field = mod.EmitCmp(cur, dxil::pred::kEq, exp, mod.I32(0u));
            const dxil::V man_zero = mod.EmitCmp(cur, dxil::pred::kEq, man, mod.I32(0u));
            const dxil::V leading = mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(33u), man});
            // A half's mantissa is ten bits wide, so a denormal normalizes onto
            // bit 10 and the exponent it takes is -14 less the shift.
            const dxil::V shift =
                mod.EmitBin(cur, dxil::Bin::Sub, leading, mod.I32(22u));
            if (is("v_frexp_exp_i16_f16")) {
                const dxil::V normal = mod.EmitBin(cur, dxil::Bin::Sub, exp, mod.I32(15u));
                const dxil::V denormal =
                    mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(-14), shift);
                const dxil::V r = mod.EmitSelect(cur, zero_field, denormal, normal);
                write_half(inst, v, mod.EmitSelect(cur, man_zero, mod.I32(0u), r), false);
            } else {
                const dxil::V normalized = mod.EmitBin(
                    cur, dxil::Bin::Or,
                    mod.EmitBin(cur, dxil::Bin::Shl, man, shift), mod.I32(0x3C00u));
                const dxil::V normal = mod.EmitBin(cur, dxil::Bin::Or, sign, man);
                const dxil::V denormal_bits = mod.EmitBin(cur, dxil::Bin::Or, sign, normalized);
                const dxil::V r = mod.EmitSelect(cur, zero_field, denormal_bits, normal);
                write_half(inst, v, mod.EmitSelect(cur, man_zero, sign, r), high_half);
            }
            return true;
        }
        if (is("v_swap_b32")) {
            // The two registers trade their values, which the IR records as a
            // read of the destination and a write of the source operand.
            if (v.src.empty() || !v.dst.has_value()) return false;
            const dxil::V a = read_op(cur, inst, v.src[0]);
            const dxil::V b = read_op(cur, inst, *v.dst);
            for (const auto& [r, sv] : inst.writes) {
                if (r.kind != Reg::Kind::V) continue;
                if (r.index == v.dst->code) {
                    val_map[sv] = a;
                } else if (r.index == v.src[0].code) {
                    val_map[sv] = b;
                }
            }
            return true;
        }
        if (is("v_sat_pk_u8_i16") && !v.src.empty()) {
            // The two signed halves of the source, each saturated to the range a
            // byte holds and packed low half first (`SatPkU8I16`).
            const dxil::V x = reg_bits(read_op(cur, inst, v.src[0]));
            const auto sat = [&](dxil::V word) -> dxil::V {
                const dxil::V below = mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kSlt, word, mod.I32(0)), mod.I32(0),
                    word);
                return mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kSgt, below, mod.I32(255)),
                    mod.I32(255), below);
            };
            assign_first_write(inst, pack16(sat(sext_bits(part_of(x, 0u, 16u), 16u)),
                                            sat(sext_bits(part_of(x, 1u, 16u), 16u))));
            return true;
        }
        if ((is("v_mac_f32") || is("v_fmac_f32") || is("v_mac_legacy_f32") ||
             is("v_fmac_legacy_f32")) &&
            v.src.size() >= 2u && v.dst.has_value()) {
            // `D = S0 * S1 + D`: the destination is the accumulator, which is
            // why the IR records it as a read.
            const dxil::V prod = mod.EmitBin(cur, dxil::Bin::Mul,
                                             read_f32(cur, inst, v.src[0]),
                                             read_f32(cur, inst, v.src[1]));
            const dxil::V acc = read_f32(cur, inst, *v.dst);
            assign_first_write(inst, f32_result(inst, mod.EmitBin(cur, dxil::Bin::Add, prod, acc)));
            return true;
        }
        if ((is("v_mul_legacy_f32") || is("v_mad_legacy_f32")) && v.src.size() >= 2u) {
            // The legacy products are the float multiply and multiply-add of
            // this ISA, so they lower onto the same operations.  Issue #1075:
            // with the finite_legacy_mul switch armed the legacy multiply is
            // guarded for its 0 * Inf = 0 rule; the finite pass folds the
            // guard back to the plain fmul when both operands are proven
            // finite, so a finite multiply carries no scaffolding.
            const dxil::V a = read_f32(cur, inst, v.src[0]);
            const dxil::V b = read_f32(cur, inst, v.src[1]);
            dxil::V prod{};
            if (is("v_mul_legacy_f32") && blackwall::gpu::DxilFiniteLegacyMulEnabled()) {
                prod = blackwall::gpu::EmitLegacyMulGuard(mod, cur, a, b);
            } else {
                prod = mod.EmitBin(cur, dxil::Bin::Mul, a, b);
            }
            dxil::V r = prod;
            if (is("v_mad_legacy_f32") && v.src.size() >= 3u) {
                r = mod.EmitBin(cur, dxil::Bin::Add, prod, read_f32(cur, inst, v.src[2]));
            }
            assign_first_write(inst, f32_result(inst, r));
            return true;
        }
        if ((is("v_fmamk_f32") || is("v_fmaak_f32")) && v.src.size() >= 3u) {
            // The two-source forms whose extra operand is a 32-bit literal the
            // decoder hands over as a constant operand: `D = S0 * K + S1` for
            // the `mk` form and `D = S0 * S1 + K` for the `ak` form, and both
            // read as the three-source multiply-add.
            const dxil::V prod = mod.EmitBin(cur, dxil::Bin::Mul,
                                             read_f32(cur, inst, v.src[0]),
                                             read_f32(cur, inst, v.src[1]));
            const dxil::V sum = mod.EmitBin(cur, dxil::Bin::Add, prod,
                                            read_f32(cur, inst, v.src[2]));
            assign_first_write(inst, f32_result(inst, sum));
            return true;
        }
        if ((is("v_fmamk_f16") || is("v_fmaak_f16")) && v.src.size() >= 3u) {
            const dxil::V prod = mod.EmitBin(cur, dxil::Bin::Mul, half_fsrc(inst, v, 0u),
                                            half_fsrc(inst, v, 1u));
            const dxil::V sum =
                mod.EmitBin(cur, dxil::Bin::Add, prod, half_fsrc(inst, v, 2u));
            write_half(inst, v, f16_result(inst, sum), high_half);
            return true;
        }
        if (is("v_ldexp_f32") && v.src.size() >= 2u) {
            assign_first_write(inst, f32_result(inst, ldexp32(read_f32(cur, inst, v.src[0]),
                                                             read_op(cur, inst, v.src[1]))));
            return true;
        }
        if (is("v_ldexp_f16") && v.src.size() >= 2u) {
            write_half(inst, v, ldexp16(half_src(inst, v, 0u), read_op(cur, inst, v.src[1])),
                       high_half);
            return true;
        }
        if (is("v_msad_u8") && v.src.size() >= 3u) {
            // The third source plus the sum of the four byte distances the
            // second source counts: a byte of it that is zero leaves its
            // distance out of the sum (`MsadU8`).
            const dxil::V a = read_op(cur, inst, v.src[0]);
            const dxil::V b = read_op(cur, inst, v.src[1]);
            const dxil::V addend = read_op(cur, inst, v.src[2]);
            dxil::V sum = mod.I32(0);
            for (uint32_t i = 0; i < 4u; ++i) {
                const dxil::V distance = abs_diff(part_of(a, i, 8u), part_of(b, i, 8u));
                const dxil::V counted = mod.EmitSelect(
                    cur,
                    mod.EmitCmp(cur, dxil::pred::kNe, part_of(b, i, 8u), mod.I32(0)),
                    distance, mod.I32(0));
                sum = mod.EmitBin(cur, dxil::Bin::Add, sum, counted);
            }
            assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Add, addend, sum));
            return true;
        }
        if ((is("v_qsad_pk_u16_u8") || is("v_mqsad_pk_u16_u8")) && v.src.size() >= 3u) {
            // Four windows of the eight-byte first source slide one byte at a
            // time, and each is summed against the same four bytes of the
            // second one; each sum is its own 16-bit field of the 64-bit
            // accumulator, masked where the form is the `m` one
            // (`QsadPkU16U8`, `MqsadPkU16U8`).
            const bool masked = is("v_mqsad_pk_u16_u8");
            const dxil::V a_low = read_vgpr_at(cur, inst, v.src[0], 0u);
            const dxil::V a_high = read_vgpr_at(cur, inst, v.src[0], 1u);
            const dxil::V b = read_op(cur, inst, v.src[1]);
            const auto window = [&](uint32_t k) -> dxil::V {
                if (k == 0u) return a_low;
                if (k == 4u) return a_high;
                const dxil::V down =
                    mod.EmitBin(cur, dxil::Bin::LShr, a_low, mod.I32(8u * k));
                const dxil::V up =
                    mod.EmitBin(cur, dxil::Bin::Shl, a_high, mod.I32(32u - 8u * k));
                return mod.EmitBin(cur, dxil::Bin::Or, down, up);
            };
            const auto sum_of = [&](dxil::V w) -> dxil::V {
                dxil::V sum = mod.I32(0);
                for (uint32_t i = 0; i < 4u; ++i) {
                    const dxil::V distance = abs_diff(part_of(w, i, 8u), part_of(b, i, 8u));
                    const dxil::V counted =
                        masked ? mod.EmitSelect(
                                     cur,
                                     mod.EmitCmp(cur, dxil::pred::kNe, part_of(b, i, 8u),
                                                 mod.I32(0)),
                                     distance, mod.I32(0))
                               : distance;
                    sum = mod.EmitBin(cur, dxil::Bin::Add, sum, counted);
                }
                return sum;
            };
            const dxil::V addend = read64_bits(inst, v.src[2]);
            dxil::V result = mod.IntConst(i64_t, 0);
            for (uint32_t k = 0; k < 4u; ++k) {
                // The field's own addend, its sum, and the 16-bit truncation
                // the form states - a carry never reaches the next field.
                const dxil::V field_addend = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::LShr, addend, mod.IntConst(i64_t, 16u * k)),
                    mod.IntConst(i64_t, 0xFFFF));
                const dxil::V field = mod.EmitBin(
                    cur, dxil::Bin::And,
                    mod.EmitBin(cur, dxil::Bin::Add, field_addend,
                                mod.EmitCast(cur, dxil::Cast::ZExt, sum_of(window(k)), i64_t)),
                    mod.IntConst(i64_t, 0xFFFF));
                result = mod.EmitBin(
                    cur, dxil::Bin::Or, result,
                    mod.EmitBin(cur, dxil::Bin::Shl, field, mod.IntConst(i64_t, 16u * k)));
            }
            write64_bits(inst, result);
            use_int64 = true;
            return true;
        }
        if (is("v_mqsad_u32_u8") && v.src.size() >= 3u) {
            // The same four windows and the same masking, one whole 32-bit
            // field per window added to its own dword of the 128-bit
            // accumulator (`MqsadU32U8`).
            const dxil::V a_low = read_vgpr_at(cur, inst, v.src[0], 0u);
            const dxil::V a_high = read_vgpr_at(cur, inst, v.src[0], 1u);
            const dxil::V b = read_op(cur, inst, v.src[1]);
            std::vector<dxil::V> fields;
            for (uint32_t k = 0; k < 4u; ++k) {
                dxil::V w = a_low;
                if (k == 1u) {
                    w = mod.EmitBin(cur, dxil::Bin::Or,
                                    mod.EmitBin(cur, dxil::Bin::LShr, a_low, mod.I32(8u)),
                                    mod.EmitBin(cur, dxil::Bin::Shl, a_high, mod.I32(24u)));
                } else if (k == 2u) {
                    w = mod.EmitBin(cur, dxil::Bin::Or,
                                    mod.EmitBin(cur, dxil::Bin::LShr, a_low, mod.I32(16u)),
                                    mod.EmitBin(cur, dxil::Bin::Shl, a_high, mod.I32(16u)));
                } else if (k == 3u) {
                    w = mod.EmitBin(cur, dxil::Bin::Or,
                                    mod.EmitBin(cur, dxil::Bin::LShr, a_low, mod.I32(24u)),
                                    mod.EmitBin(cur, dxil::Bin::Shl, a_high, mod.I32(8u)));
                }
                dxil::V sum = mod.I32(0);
                for (uint32_t i = 0; i < 4u; ++i) {
                    const dxil::V distance = abs_diff(part_of(w, i, 8u), part_of(b, i, 8u));
                    const dxil::V counted = mod.EmitSelect(
                        cur,
                        mod.EmitCmp(cur, dxil::pred::kNe, part_of(b, i, 8u), mod.I32(0)),
                        distance, mod.I32(0));
                    sum = mod.EmitBin(cur, dxil::Bin::Add, sum, counted);
                }
                fields.push_back(mod.EmitBin(
                    cur, dxil::Bin::Add, read_vgpr_at(cur, inst, v.src[2], k), sum));
            }
            write_results(inst, fields);
            return true;
        }
        if (is("v_lerp_u8") && v.src.size() >= 3u) {
            // `D = (s0.u8 * s1.u8 + (s2.u8 << 8) + 0x80) >> 8` (`LerpU8`).
            const dxil::V a = part_of(read_op(cur, inst, v.src[0]), 0u, 8u);
            const dxil::V b = part_of(read_op(cur, inst, v.src[1]), 0u, 8u);
            const dxil::V c = part_of(read_op(cur, inst, v.src[2]), 0u, 8u);
            const dxil::V up = mod.EmitBin(
                cur, dxil::Bin::Add, mod.EmitBin(cur, dxil::Bin::Mul, a, b),
                mod.EmitBin(cur, dxil::Bin::Add,
                            mod.EmitBin(cur, dxil::Bin::Shl, c, mod.I32(8u)),
                            mod.I32(0x80u)));
            assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::LShr, up, mod.I32(8u)));
            return true;
        }
        if ((is("v_mad_u32_u16") || is("v_mad_i32_i16")) && v.src.size() >= 3u) {
            // A 16-bit multiply widened into the 32-bit accumulator, signed for
            // the `_i16` form and zero-extended otherwise.
            const bool signed_form = is("v_mad_i32_i16");
            const auto read16 = [&](uint32_t k) -> dxil::V {
                const dxil::V word = part_of(read_op(cur, inst, v.src[k]), 0u, 16u);
                return signed_form ? sext_bits(word, 16u) : word;
            };
            const dxil::V prod = mod.EmitBin(cur, dxil::Bin::Mul, read16(0u), read16(1u));
            assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Add, prod,
                                                 read_op(cur, inst, v.src[2])));
            return true;
        }
        if ((is("v_cvt_pknorm_i16_f16") || is("v_cvt_pknorm_u16_f16")) &&
            v.src.size() >= 2u) {
            // Two halves normalised into the 16-bit integer range and packed:
            // the same scaling the `_f32` form of the pair uses.
            const bool signed_form = is("v_cvt_pknorm_i16_f16");
            const auto conv = [&](dxil::V half) -> dxil::V {
                const dxil::V f = from_f16(half);
                const dxil::V neg = mod.EmitCmp(cur, dxil::pred::kOlt, f, float_const(0.0f));
                const dxil::V scale = mod.EmitSelect(
                    cur, neg, float_const(32768.0f),
                    float_const(signed_form ? 32767.0f : 65535.0f));
                const dxil::V scaled =
                    unary_f32(mod.EmitBin(cur, dxil::Bin::Mul, f, scale), 26u);
                if (signed_form) {
                    return clamp16(mod.EmitCast(cur, dxil::Cast::FpToSi, scaled, i32_t),
                                   -32768, 32767);
                }
                const dxil::V floor0 = mod.EmitSelect(
                    cur, mod.EmitCmp(cur, dxil::pred::kOlt, scaled, float_const(0.0f)),
                    float_const(0.0f), scaled);
                return clamp16(mod.EmitCast(cur, dxil::Cast::FpToUi, floor0, i32_t), 0, 65535);
            };
            assign_first_write(inst, pack16(conv(half_src(inst, v, 0u)),
                                            conv(half_src(inst, v, 1u))));
            return true;
        }
        if ((is("v_med3_i16") || is("v_med3_u16")) && v.src.size() >= 3u) {
            // The middle of three 16-bit integers: `max(min(a, b), min(max(a,
            // b), c))`, which is the median of three in either order.
            const bool signed_form = is("v_med3_i16");
            const uint8_t below =
                signed_form ? dxil::pred::kSlt : dxil::pred::kUltI;
            const uint8_t above =
                signed_form ? dxil::pred::kSgt : dxil::pred::kUgtI;
            const auto read16 = [&](uint32_t k) -> dxil::V {
                return signed_form ? half_src_i32(inst, v, k) : half_src_u32(inst, v, k);
            };
            const auto less = [&](dxil::V x, dxil::V y) -> dxil::V {
                return mod.EmitSelect(cur, mod.EmitCmp(cur, below, x, y), x, y);
            };
            const auto more = [&](dxil::V x, dxil::V y) -> dxil::V {
                return mod.EmitSelect(cur, mod.EmitCmp(cur, above, x, y), x, y);
            };
            const dxil::V a = read16(0u);
            const dxil::V b = read16(1u);
            const dxil::V c = read16(2u);
            write_half(inst, v, more(less(a, b), less(more(a, b), c)), high_half);
            return true;
        }
        if (is("v_div_fixup_f16") && v.src.size() >= 2u) {
            // The fixup step of the division sequence, which restores what the
            // scale and multiply-add steps moved: the quotient itself, with the
            // IEEE division's own answer for a zero, infinite or NaN operand.
            const dxil::V quotient =
                mod.EmitBin(cur, dxil::Bin::SDiv, half_fsrc(inst, v, 0u),
                            half_fsrc(inst, v, 1u));
            write_half(inst, v, f16_result(inst, quotient), high_half);
            return true;
        }
        if (is("v_fma_mix_f32") || is("v_fma_mixlo_f16") || is("v_fma_mixhi_f16")) {
            // The mixed-precision multiply-add: each source is either the float
            // in its register or the half `op_sel` names, widened before the
            // product, and the result is a float for the `_f32` form and a half
            // in the named half for the other two.
            if (v.src.size() < 3u) return false;
            const auto mix_src = [&](uint32_t k) -> dxil::V {
                const dxil::V raw = reg_bits(read_op(cur, inst, v.src[k]));
                dxil::V f = as_f32(raw);
                if (((v.opsel >> k) & 1u) != 0u) {
                    f = from_f16(mod.EmitBin(cur, dxil::Bin::And, raw, mod.I32(0xFFFFu)));
                }
                if (((v.abs >> k) & 1u) != 0u) f = unary_f32(f, 6u);
                if (((v.neg >> k) & 1u) != 0u) {
                    f = mod.EmitBin(cur, dxil::Bin::Sub, mod.F32Bits(0x80000000u), f);
                }
                return f;
            };
            const dxil::V prod =
                mod.EmitBin(cur, dxil::Bin::Mul, mix_src(0u), mix_src(1u));
            const dxil::V sum = mod.EmitBin(cur, dxil::Bin::Add, prod, mix_src(2u));
            if (is("v_fma_mix_f32")) {
                assign_first_write(inst, f32_result(inst, sum));
            } else {
                write_half(inst, v, f16_result(inst, sum), is("v_fma_mixhi_f16"));
            }
            return true;
        }
        if (is("v_cubeid_f32") || is("v_cubesc_f32") || is("v_cubetc_f32") ||
            is("v_cubema_f32")) {
            if (v.src.size() < 3u) return false;
            // The cube-map face a three-component vector points at, and the
            // three numbers the lookup is built from: the major axis's
            // magnitude, the face index, and the two coordinates divided by it.
            // The rule is the one the box the hardware walks states: |x| against
            // |y| and |z| picks the major axis, its sign picks the face, and the
            // other two components pick the coordinate signs.
            const dxil::V x = as_f32(read_op(cur, inst, v.src[0]));
            const dxil::V y = as_f32(read_op(cur, inst, v.src[1]));
            const dxil::V z = as_f32(read_op(cur, inst, v.src[2]));
            const auto absf = [&](dxil::V f) -> dxil::V {
                return mod.EmitBin(cur, dxil::Bin::And, as_i32(f), mod.I32(0x7FFFFFFFu));
            };
            const auto sign_bit = [&](dxil::V f) -> dxil::V {
                return mod.EmitBin(cur, dxil::Bin::And, as_i32(f), mod.I32(0x80000000u));
            };
            // The magnitude about the sign, which is the order the major axis
            // is chosen by.
            const auto magnitude = [&](dxil::V f) -> dxil::V {
                return as_f32(absf(f));
            };
            const dxil::V ax = magnitude(x);
            const dxil::V ay = magnitude(y);
            const dxil::V az = magnitude(z);
            const dxil::V x_major =
                mod.EmitCmp(cur, dxil::pred::kOge, ax, ay);
            const dxil::V y_major =
                mod.EmitCmp(cur, dxil::pred::kOge, ay, az);
            const dxil::V major = mod.EmitSelect(
                cur, mod.EmitBin(cur, dxil::Bin::And, x_major,
                                 mod.EmitCmp(cur, dxil::pred::kOge, ax, az)),
                ax, mod.EmitSelect(cur, y_major, ay, az));
            const dxil::V neg_x = mod.EmitCmp(cur, dxil::pred::kNe, sign_bit(x), mod.I32(0));
            const dxil::V neg_y = mod.EmitCmp(cur, dxil::pred::kNe, sign_bit(y), mod.I32(0));
            const dxil::V neg_z = mod.EmitCmp(cur, dxil::pred::kNe, sign_bit(z), mod.I32(0));
            if (is("v_cubema_f32")) {
                assign_first_write(
                    inst, as_i32(mod.EmitBin(cur, dxil::Bin::Add, major, major)));
                return true;
            }
            // The face index: 0/1 for x, 2/3 for y and 4/5 for z.
            const dxil::V id = mod.EmitSelect(
                cur,
                mod.EmitBin(cur, dxil::Bin::And, x_major,
                            mod.EmitCmp(cur, dxil::pred::kOge, ax, az)),
                mod.EmitCast(cur, dxil::Cast::ZExt, neg_x, i32_t),
                mod.EmitSelect(
                    cur, y_major,
                    mod.EmitBin(cur, dxil::Bin::Add,
                                mod.EmitCast(cur, dxil::Cast::ZExt, neg_y, i32_t),
                                mod.I32(2u)),
                    mod.EmitBin(cur, dxil::Bin::Add,
                                mod.EmitCast(cur, dxil::Cast::ZExt, neg_z, i32_t),
                                mod.I32(4u))));
            if (is("v_cubeid_f32")) {
                assign_first_write(inst, id);
                return true;
            }
            // sc and tc: the two remaining components, given the sign the major
            // one carries, and divided by the major magnitude.
            const dxil::V sc = mod.EmitSelect(
                cur,
                mod.EmitBin(cur, dxil::Bin::And, x_major,
                            mod.EmitCmp(cur, dxil::pred::kOge, ax, az)),
                as_f32(mod.EmitBin(cur, dxil::Bin::Xor, as_i32(z), sign_bit(x))),
                mod.EmitSelect(cur, y_major, x,
                               as_f32(mod.EmitBin(cur, dxil::Bin::Xor, as_i32(x),
                                                  sign_bit(z)))));
            const dxil::V tc = mod.EmitSelect(
                cur,
                mod.EmitBin(cur, dxil::Bin::And, x_major,
                            mod.EmitCmp(cur, dxil::pred::kOge, ax, az)),
                as_f32(mod.EmitBin(cur, dxil::Bin::Xor, as_i32(y),
                                   mod.I32(0x80000000u))),
                mod.EmitSelect(cur, y_major, z,
                               as_f32(mod.EmitBin(cur, dxil::Bin::Xor, as_i32(y),
                                                  mod.I32(0x80000000u)))));
            const dxil::V chosen = is("v_cubesc_f32") ? sc : tc;
            assign_first_write(inst, as_i32(mod.EmitBin(cur, dxil::Bin::SDiv, chosen, major)));
            return true;
        }
        if (is("v_mullit_f32")) {
            if (v.src.size() < 3u) return false;
            // The product of the three sources, which is what the lit form adds
            // to the multiply-add family.
            const dxil::V product = mod.EmitBin(
                cur, dxil::Bin::Mul, read_f32(cur, inst, v.src[0]),
                read_f32(cur, inst, v.src[1]));
            assign_first_write(
                inst, as_i32(f32_result(inst,
                                        mod.EmitBin(cur, dxil::Bin::Mul, product,
                                                    read_f32(cur, inst, v.src[2])))));
            return true;
        }
        if (is("v_cvt_off_f32_i4")) {
            if (v.src.empty()) return false;
            // The four-bit signed offset the source names, as a float.
            const dxil::V raw = read_op(cur, inst, v.src[0]);
            const dxil::V four = mod.EmitBin(cur, dxil::Bin::Shl, raw, mod.I32(28u));
            const dxil::V signed_value =
                mod.EmitBin(cur, dxil::Bin::AShr, four, mod.I32(28u));
            assign_first_write(inst, as_i32(mod.EmitCast(cur, dxil::Cast::SiToFp,
                                                         signed_value, f32_t)));
            return true;
        }
        return false;
    };

    // --- Stage F39: wave mode, relative indexing and the hardware registers --

    // `s_quadmask_b32`: one bit per quad, set when any of the four bits the quad
    // holds is set.  `QuadMask32` in `rdna2_isa.cpp` is the same rule over a
    // plain integer, so the two have to be changed together.
    auto quadmask32 = [&](dxil::V word) -> dxil::V {
        dxil::V out = mod.I32(0);
        for (uint32_t quad = 0; quad < 8u; ++quad) {
            const dxil::V four = mod.EmitBin(
                cur, dxil::Bin::And,
                mod.EmitBin(cur, dxil::Bin::LShr, word, mod.I32(4u * quad)),
                mod.I32(0xFu));
            const dxil::V set = mod.EmitCmp(cur, dxil::pred::kNe, four, mod.I32(0u));
            out = mod.EmitBin(cur, dxil::Bin::Or, out,
                              mod.EmitSelect(cur, set, mod.I32(1u << quad), mod.I32(0u)));
        }
        return out;
    };

    // `s_bitreplicate_b64_b32` over one half: sixteen bits of the source, each
    // one written as the pair of bits the form repeats it into.
    auto replicate16 = [&](dxil::V half) -> dxil::V {
        dxil::V out = mod.I32(0u);
        for (uint32_t bit = 0; bit < 16u; ++bit) {
            const dxil::V one = mod.EmitCmp(
                cur, dxil::pred::kNe,
                mod.EmitBin(cur, dxil::Bin::And,
                            mod.EmitBin(cur, dxil::Bin::LShr, half, mod.I32(bit)),
                            mod.I32(1u)),
                mod.I32(0u));
            out = mod.EmitBin(cur, dxil::Bin::Or, out,
                              mod.EmitSelect(cur, one, mod.I32(3u << (2u * bit)), mod.I32(0u)));
        }
        return out;
    };

    // The hardware registers a `s_getreg_b32`/`s_setreg_b32` reads and writes.
    // The model is a value per register id, and the block that value was written
    // in: `InitialHwReg` in `rdna2_isa.cpp` is where each one starts, and a
    // register the program has not written in the block that reads it answers
    // that starting value.  A value a write left in another block is not one this
    // block is dominated by - DXIL refuses a module that reads it - so the pair
    // of a `s_setreg_b32` and the `s_getreg_b32` of the same field in one block
    // is the shape this models exactly, and the mem2reg shape a later stage can
    // widen is not needed to lower these forms at all.
    std::array<dxil::V, 16> hwreg_value{};
    std::array<size_t, 16> hwreg_written_in{};
    const auto initial_hwreg = [&](uint32_t id) -> dxil::V {
        return mod.I32(InitialHwReg(static_cast<HwReg>(id & 0xFu), program.sgprs,
                                    program.vgprs, program.lds_bytes));
    };
    for (uint32_t id = 0; id < 16u; ++id) {
        hwreg_value[id] = initial_hwreg(id);
        hwreg_written_in[id] = SIZE_MAX;
    }
    auto hwreg_read = [&](uint32_t id, size_t in_block) -> dxil::V {
        const uint32_t slot = id & 0xFu;
        if (hwreg_written_in[slot] != in_block) return initial_hwreg(slot);
        return hwreg_value[slot];
    };
    auto hwreg_write = [&](uint32_t id, size_t in_block, dxil::V value) {
        const uint32_t slot = id & 0xFu;
        hwreg_value[slot] = value;
        hwreg_written_in[slot] = in_block;
    };
    // The field the encoding names, shifted down and sign-extended when it asks
    // for it: `ReadHwRegField`'s rule over DXIL values.
    auto hwreg_field_read = [&](dxil::V reg, const HwRegField& field) -> dxil::V {
        if (field.offset >= 32u) return mod.I32(0u);
        const uint32_t width = std::min<uint32_t>(field.size, 32u - field.offset);
        if (width == 0u) return mod.I32(0u);
        const uint32_t mask = (width == 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u);
        dxil::V value = mod.EmitBin(cur, dxil::Bin::And,
                                    mod.EmitBin(cur, dxil::Bin::LShr, reg, mod.I32(field.offset)),
                                    mod.I32(mask));
        if (field.sign_extend && width < 32u) value = sext_bits(value, width);
        return value;
    };
    // The same field written into the register, the bits around it kept.
    auto hwreg_field_write = [&](dxil::V reg, const HwRegField& field,
                                 dxil::V value) -> dxil::V {
        if (field.offset >= 32u) return reg;
        const uint32_t width = std::min<uint32_t>(field.size, 32u - field.offset);
        if (width == 0u) return reg;
        const uint32_t bits = (width == 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u);
        const uint32_t mask = bits << field.offset;
        const dxil::V placed = mod.EmitBin(
            cur, dxil::Bin::And,
            mod.EmitBin(cur, dxil::Bin::Shl, value, mod.I32(field.offset)), mod.I32(mask));
        return mod.EmitBin(cur, dxil::Bin::Or,
                           mod.EmitBin(cur, dxil::Bin::And, reg, mod.I32(~mask)), placed);
    };

    // The index a relative move carries out of M0, scaled by the form's stride,
    // and the value register `base + index` holds.  The IR records the whole
    // range from the operand's own register to the end of the file as reads of
    // the instruction, because M0 is only known at run time, so the answer is a
    // chain of selects over those values; an index that names nothing in the
    // file (a move past its last register) answers zero.
    auto rel_index_of = [&](const IrInst& inst, uint32_t stride) -> dxil::V {
        dxil::V m0 = mod.I32(0u);
        for (const auto& [r, sv] : inst.reads) {
            if (r.kind == Reg::Kind::S && r.index == kRegM0) m0 = get_val(sv, i32_t);
        }
        if (stride == 1u) return m0;
        return mod.EmitBin(cur, dxil::Bin::Mul, m0, mod.I32(stride));
    };
    auto rel_read = [&](const IrInst& inst, Reg::Kind kind, uint32_t base, uint32_t stride,
                        uint32_t extra) -> dxil::V {
        const dxil::V index = rel_index_of(inst, stride);
        dxil::V sel = mod.I32(0u);
        for (const auto& [r, sv] : inst.reads) {
            if (r.kind != kind || r.index < base + extra) continue;
            const dxil::V hit = mod.EmitCmp(cur, dxil::pred::kEq, index,
                                            mod.I32(r.index - base - extra));
            sel = mod.EmitSelect(cur, hit, get_val(sv, i32_t), sel);
        }
        return sel;
    };
    // The same walk for a relative destination: every register of the range the
    // instruction does not reach keeps the value it already held.
    auto rel_write = [&](const IrInst& inst, Reg::Kind kind, uint32_t base, uint32_t stride,
                         uint32_t extra, dxil::V value) {
        const dxil::V index = rel_index_of(inst, stride);
        std::map<uint8_t, dxil::V> before;
        for (const auto& [r, sv] : inst.reads) {
            if (r.kind == kind) before[r.index] = get_val(sv, i32_t);
        }
        for (const auto& [r, sv] : inst.writes) {
            if (r.kind != kind || r.index < base + extra) continue;
            const dxil::V hit = mod.EmitCmp(cur, dxil::pred::kEq, index,
                                            mod.I32(r.index - base - extra));
            const auto old = before.find(r.index);
            const dxil::V held = (old == before.end()) ? mod.I32(0u) : old->second;
            val_map[sv] = mod.EmitSelect(cur, hit, value, held);
        }
    };

    // Every block once, in the structuring's order: a block follows the blocks
    // that dominate it, so each one is lowered after the values its
    // predecessors leave behind.
    for (size_t b : control_flow.order) {
        const size_t db = dxil_blocks[b];
        cur = db;
        const auto& block = ir.blocks[b];
        // F4: a block of a collapsed waterfall loop takes its descriptors out
        // of a heap, per lane, instead of out of a binding.
        ring = binding_handles ? waterfall.LoopOfBlock(b) : nullptr;
        if (is_amplification && as_payload_dwords > 0u && b == 0u) {
            // A static slot in the entry block, which is where DXIL's validator
            // wants an alloca: the prologue when there is one, since that is the
            // function's entry block then.
            as_payload_ptr = mod.EmitAlloca(
                entry_prologue != SIZE_MAX ? entry_prologue : cur, as_payload_ty);
        }
        if (is_mesh && b == 0u) {
            // The mesh prologue: the declared maxima as the group's counts,
            // then every primitive slot of the count culled.  A mesh lane
            // writes its own vertex and its own primitive.
            const dxil::V flat = mesh_thread();
            mod.EmitCall(cur, ensure_set_counts(),
                         {mod.I32(168), mod.I32(program.mesh_max_vertices),
                          mod.I32(program.mesh_max_primitives)});
            const uint32_t lanes = std::max<uint32_t>(1u, program.threads[0]);
            const uint32_t passes =
                (program.mesh_max_primitives + lanes - 1u) / lanes;
            for (uint32_t pass = 0; pass < passes; ++pass) {
                dxil::V index = flat;
                if (pass != 0u) {
                    index = mod.EmitBin(cur, dxil::Bin::Add, flat, mod.I32(pass * lanes));
                }
                mod.EmitCall(cur, ensure_emit_indices(),
                             {mod.I32(169), index, mod.I32(0), mod.I32(0), mod.I32(0)});
            }
        }
        if (program.stage == HwStage::Vs && b == 0u && !program.vs_fetch_inputs.empty()) {
            // Seed VGPRs populated by a console vertex fetch shader directly
            // from the host input signature via `dx.op.loadInput.f32`.
            for (const rdna2::VsFetchInput& fi : program.vs_fetch_inputs) {
                uint8_t kind = 0u;
                switch (fi.sys_value) {
                    case 0u: kind = 0u; break;    // arbitrary semantic
                    case 1u: kind = 3u; break;    // SV_Position
                    case 2u: kind = 11u; break;   // SV_ClipDistance
                    case 3u: kind = 12u; break;   // SV_CullDistance
                    case 4u: kind = 13u; break;   // SV_RenderTargetArrayIndex
                    case 5u: kind = 14u; break;   // SV_ViewportArrayIndex
                    case 6u: kind = 1u; break;    // SV_VertexID
                    case 7u: kind = 6u; break;    // SV_PrimitiveID
                    case 8u: kind = 2u; break;    // SV_InstanceID
                    case 9u: kind = 9u; break;    // SV_IsFrontFace
                    case 10u: kind = 8u; break;   // SV_SampleIndex
                    default: continue;            // an unmodelled system value
                }
                uint8_t max_col = 0;
                for (uint32_t col = 0; col < 4u; ++col) {
                    if ((fi.mask & (1u << col)) != 0u) {
                        max_col = static_cast<uint8_t>(col + 1u);
                    }
                }
                dxil::SigElement se{};
                se.name = fi.name;
                se.index = fi.index;
                se.kind = kind;
                se.comp = fi.component_type;
                se.interp = 0u;
                se.row = static_cast<uint32_t>(inputs.size());
                se.col = 0u;
                se.cols = max_col == 0u ? 4u : max_col;
                se.usage = static_cast<uint8_t>(fi.mask & 0xFu);
                const uint32_t sig_id = static_cast<uint32_t>(inputs.size());
                inputs.push_back(std::move(se));
                uint32_t vgpr = fi.vgpr_base;
                for (uint32_t col = 0; col < 4u; ++col) {
                    if ((fi.mask & (1u << col)) == 0u) continue;
                    const dxil::V fval = mod.EmitCall(
                        cur, ensure_load_input(),
                        {mod.I32(4), mod.I32(sig_id), mod.I32(0),
                         mod.I8(static_cast<uint8_t>(col)), mod.Undef(i32_t)});
                    const dxil::V bits = mod.EmitCast(cur, dxil::Cast::Bitcast, fval, i32_t);
                    for (uint32_t h = 0; h < halves; ++h) {
                        val_map.half = static_cast<uint8_t>(h);
                        for (const auto& [reg, ssa_val] : ir.inputs) {
                            if (reg == Reg::V(vgpr)) {
                                val_map[ssa_val] = bits;
                            }
                        }
                    }
                    ++vgpr;
                }
            }
            val_map.half = 0;
        }
        if (program.stage == HwStage::Vs && b == 0u && !program.vs_direct_inputs.empty()) {
            // Seed VGPRs a console vertex program reads directly (with no fetch
            // shader in front of it) from the host input signature through
            // `dx.op.loadInput`.  The container's ISG1/ISGN row names the
            // semantic, its system value (converted here to the DXIL semantic
            // kind), its component type and the VGPR it arrives in.
            for (const rdna2::VsDirectInput& di : program.vs_direct_inputs) {
                uint8_t kind = 0u;
                switch (di.sys_value) {
                    case 0u: kind = 0u; break;    // arbitrary semantic
                    case 1u: kind = 3u; break;    // SV_Position
                    case 2u: kind = 11u; break;   // SV_ClipDistance
                    case 3u: kind = 12u; break;   // SV_CullDistance
                    case 4u: kind = 13u; break;   // SV_RenderTargetArrayIndex
                    case 5u: kind = 14u; break;   // SV_ViewportArrayIndex
                    case 6u: kind = 1u; break;    // SV_VertexID
                    case 7u: kind = 6u; break;    // SV_PrimitiveID
                    case 8u: kind = 2u; break;    // SV_InstanceID
                    case 9u: kind = 9u; break;    // SV_IsFrontFace
                    case 10u: kind = 8u; break;   // SV_SampleIndex
                    default: continue;            // an unmodelled system value
                }
                uint8_t max_col = 0u;
                for (uint32_t col = 0; col < 4u; ++col) {
                    if ((di.mask & (1u << col)) != 0u) {
                        max_col = static_cast<uint8_t>(col + 1u);
                    }
                }
                if (max_col == 0u) continue;
                const uint8_t comp = di.component_type == 1u ? 5u
                                   : di.component_type == 2u ? 4u
                                   : 9u;
                dxil::SigElement se{};
                se.name = di.name;
                se.index = di.index;
                se.kind = kind;
                se.comp = comp;
                se.interp = 0u;
                se.row = static_cast<uint32_t>(inputs.size());
                se.col = 0u;
                se.cols = max_col;
                se.usage = static_cast<uint8_t>(di.mask & 0xFu);
                const uint32_t sig_id = static_cast<uint32_t>(inputs.size());
                inputs.push_back(std::move(se));
                uint32_t vgpr = di.vgpr_base;
                for (uint32_t col = 0; col < 4u; ++col) {
                    if ((di.mask & (1u << col)) == 0u) continue;
                    const dxil::V bits = (comp == 5u || comp == 4u)
                        ? mod.EmitCall(cur, ensure_load_input_i32(),
                                       {mod.I32(4), mod.I32(sig_id), mod.I32(0),
                                        mod.I8(static_cast<uint8_t>(col)),
                                        mod.Undef(i32_t)})
                        : mod.EmitCast(cur, dxil::Cast::Bitcast,
                                       mod.EmitCall(cur, ensure_load_input(),
                                                    {mod.I32(4), mod.I32(sig_id), mod.I32(0),
                                                     mod.I8(static_cast<uint8_t>(col)),
                                                     mod.Undef(i32_t)}),
                                       i32_t);
                    for (uint32_t h = 0; h < halves; ++h) {
                        val_map.half = static_cast<uint8_t>(h);
                        for (const auto& [reg, ssa_val] : ir.inputs) {
                            if (reg == Reg::V(vgpr)) {
                                val_map[ssa_val] = bits;
                            }
                        }
                    }
                    ++vgpr;
                }
            }
            val_map.half = 0;
        }
        // The guest lanes one host thread runs, one after the other.  A
        // program on its own wave size, or on the split mapping, has one of
        // them; the paired mapping has the two halves of a 64-lane guest wave,
        // and each instruction is lowered once for each, so both halves' values
        // are live at every point and a cross-half read can name either.
        // An instruction that ends the block on its own (a `done` discard, stage
        // F25) leaves nothing after it to emit.
        bool block_ended = false;
        for (uint32_t half = 0; half < halves; ++half) {
            val_map.half = static_cast<uint8_t>(half);
            cur = db;
            for (size_t inst_index = 0; inst_index < block.insts.size(); ++inst_index) {
            const IrInst& inst = block.insts[inst_index];
            if (block_ended) break;
            const std::string_view name =
                inst.machine.name ? std::string_view(inst.machine.name) : std::string_view{};

            if (const auto* sop = std::get_if<SopFields>(&inst.fields)) {
                if ((name == "s_mov_b32" || name == "s_movk_i32") && sop->dst.has_value()) {
                    const dxil::V v = (name == "s_movk_i32" && sop->imm.has_value())
                                          ? mod.I32(static_cast<uint32_t>(static_cast<int32_t>(
                                                static_cast<int16_t>(*sop->imm))))
                                          : read_op(cur, inst, sop->src[0]);
                    assign_first_write(inst, v);
                } else if (name == "s_getpc_b64") {
                    // The address of the instruction after this one, which is
                    // what the ISA's `s_getpc_b64` answers.  A pair of dwords:
                    // the program is far smaller than 4 GiB, so the high half
                    // is zero (stage F25).
                    const uint32_t pc = static_cast<uint32_t>(
                        inst.machine.offset + 4u * inst.machine.words.size());
                    write_results(inst, {mod.I32(pc), mod.I32(0)});
                } else if (name == "s_call_b64" && sop->dst.has_value()) {
                    // A direct call: the destination pair holds the address it
                    // returns to, and the edge into the callee is the one the
                    // structuring already added to the caller's block.  The
                    // return address is a compile-time constant, which is what
                    // makes a callee's `s_setpc_b64` a bounded indirect branch
                    // (stage F25).
                    const uint32_t pc = static_cast<uint32_t>(
                        inst.machine.offset + 4u * inst.machine.words.size());
                    write_results(inst, {mod.I32(pc), mod.I32(0)});
                } else if (name == "s_swappc_b64") {
                    // An indirect call: the destination pair takes the address
                    // of the instruction after the call, the same constant
                    // return address `s_call_b64` writes (issue #571).  The
                    // transfer to the callee is the block's bounded indirect
                    // exit in the IR, and the callee's `s_setpc_b64` returns
                    // through the pair this write leaves behind.
                    const uint32_t pc = static_cast<uint32_t>(
                        inst.machine.offset + 4u * inst.machine.words.size());
                    write_results(inst, {mod.I32(pc), mod.I32(0)});
                } else if (name == "s_setpc_b64" || name == "s_rfe_b64") {
                    // Control transfers only: the block's exit path lowers the
                    // jump, and the instruction itself writes nothing.
                } else if (name == "s_wqm_b32" || name == "s_wqm_b64") {
                    // Quad helper-lane liveness.  The console widens EXEC to
                    // every quad a live lane belongs to so the block runs for a
                    // lane's neighbours too; DXIL's own helper lanes are what
                    // keep that neighbour live for derivatives, so the mask the
                    // program found is kept as it is.  The immediate-exit
                    // fallback for a driver that keeps no helper lanes leaves a
                    // wave with nothing live at once, and the rest of the block
                    // is emitted for a wave that still has a lane (stage F25).
                    if (options.quad_helper_lanes ==
                        LiftOptions::QuadHelperLanes::kImmediateExit) {
                        const dxil::V any = any_half(cur, [&]() {
                            return exec_active(cur, inst);
                        });
                        const size_t halt = mod.NewBlock();
                        const size_t keep = mod.NewBlock();
                        mod.Terminate(cur, dxil::Term::CondBr(any, keep, halt));
                        mod.Terminate(halt, dxil::Term::Ret());
                        cur = keep;
                    }
                } else if ((name == "s_quadmask_b32" || name == "s_quadmask_b64") &&
                           !sop->src.empty()) {
                    // The quad mask of the wave: one bit per four lanes, set when
                    // any of the four is set.  `QuadMask32` is the same rule over
                    // a plain integer (stage F39).
                    if (name == "s_quadmask_b32") {
                        assign_first_write(inst, quadmask32(read_op(cur, inst, sop->src[0])));
                    } else {
                        const dxil::V lo = quadmask32(read_sop_half(inst, sop->src[0], 0));
                        const dxil::V hi = quadmask32(read_sop_half(inst, sop->src[0], 1));
                        write_sop_pair(inst, lo, hi);
                    }
                } else if ((name == "s_movrels_b32" || name == "s_movrels_b64" ||
                            name == "s_movreld_b32" || name == "s_movreld_b64" ||
                            name == "s_movrelsd_2_b32") &&
                           sop->dst.has_value() && !sop->src.empty()) {
                    // The relative moves: the register the operand names plus the
                    // index in M0, in the stride the form's own name states - the
                    // `_b64` and `_2` forms' index counts register pairs, so it is
                    // scaled by two.  A `movrels` reads through it, a `movreld`
                    // writes through it, and the `movrelsd` form does both (stage
                    // F39).
                    const bool reads = name.rfind("s_movrels", 0) == 0 ||
                                       name == "s_movrelsd_2_b32";
                    const bool writes = name.rfind("s_movreld", 0) == 0 ||
                                        name == "s_movrelsd_2_b32";
                    const bool pair = name == "s_movrels_b64" || name == "s_movreld_b64";
                    const uint32_t stride = pair || name == "s_movrelsd_2_b32" ? 2u : 1u;
                    const uint32_t src_base = static_cast<uint32_t>(sop->src[0].code);
                    const uint32_t dst_base = static_cast<uint32_t>(sop->dst->code);
                    dxil::V moved = reads ? rel_read(inst, Reg::Kind::S, src_base, stride, 0u)
                                          : read_op(cur, inst, sop->src[0]);
                    if (writes) {
                        if (pair) {
                            // A pair written through the index: the second dword
                            // lands in the register above the one it names.
                            const dxil::V hi = reads
                                                   ? rel_read(inst, Reg::Kind::S, src_base,
                                                              stride, 1u)
                                                   : read_sop_half(inst, sop->src[0], 1);
                            const dxil::V lo = moved;
                            rel_write(inst, Reg::Kind::S, dst_base, stride, 0u, lo);
                            rel_write(inst, Reg::Kind::S, dst_base, stride, 1u, hi);
                        } else {
                            rel_write(inst, Reg::Kind::S, dst_base, stride, 0u, moved);
                        }
                    } else if (pair) {
                        const dxil::V lo = moved;
                        const dxil::V hi = rel_read(inst, Reg::Kind::S, src_base, stride, 1u);
                        write_sop_pair(inst, lo, hi);
                    } else {
                        assign_first_write(inst, moved);
                    }
                } else if (name == "s_bitreplicate_b64_b32" && !sop->src.empty()) {
                    // Every one of the source's 32 bits repeated into a pair of
                    // bits, which is what the wave's lane masks are built out of
                    // (stage F39).
                    const dxil::V src = read_op(cur, inst, sop->src[0]);
                    const dxil::V lo = replicate16(
                        mod.EmitBin(cur, dxil::Bin::And, src, mod.I32(0xFFFFu)));
                    const dxil::V hi = replicate16(
                        mod.EmitBin(cur, dxil::Bin::LShr, src, mod.I32(16u)));
                    write_sop_pair(inst, lo, hi);
                } else if (name == "s_mov_fed_b32" && sop->dst.has_value()) {
                    // A move that asks the hardware to raise its float exception
                    // detection wires.  The move itself is the whole semantic a
                    // DXIL module can carry: the detection is a debug facility of
                    // the console's own registers (stage F39).
                    assign_first_write(inst,
                                       sop->src.empty() ? mod.I32(0u)
                                                        : read_op(cur, inst, sop->src[0]));
                } else if (name == "s_flbit_i32" && !sop->src.empty()) {
                    // The leading bits that hold the sign bit's value, which the
                    // signed form of the bit scan answers, with SCC saying whether
                    // the source's sign bit is set (stage F39).
                    const dxil::V src = read_op(cur, inst, sop->src[0]);
                    const dxil::V res = mod.EmitCall(cur, ensure_unary_bits(),
                                                     {mod.I32(34u), src});
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kSlt, src, mod.I32(0u)));
                } else if (name == "s_getreg_b32" && sop->dst.has_value() &&
                           sop->imm.has_value()) {
                    // The hardware register's field, shifted down and
                    // sign-extended when the encoding asks for it.  The model
                    // holds the allocation the program was launched with and the
                    // mode its float operations run in; the rest start at zero
                    // (stage F39).
                    const HwRegField field = DecodeHwRegField(*sop->imm);
                    assign_first_write(inst,
                                       hwreg_field_read(hwreg_read(field.id, b), field));
                } else if ((name == "s_setreg_b32" || name == "s_setreg_imm32_b32") &&
                           !sop->src.empty() && sop->imm.has_value()) {
                    // The same field written back.  What the write does to the
                    // modelled value is exact; a mode change that would alter the
                    // rounding of the float operations after it is not carried
                    // into the DXIL those operations are lowered to (stage F39),
                    // and issue #639's switch records that write in the report
                    // (and refuses it under kReject) where a float operation can
                    // follow it.
                    const HwRegField field = DecodeHwRegField(*sop->imm);
                    if (shader_mode_traps && mode_write_touches_float_fields(field)) {
                        const std::optional<uint32_t> constant =
                            ConstantOperandValue(inst.machine, sop->src[0]);
                        if (mode_write_changes_float_fields(field, constant.value_or(0u),
                                                            constant.has_value())) {
                            flag_float_mode_write(name, b, inst_index);
                        }
                    }
                    hwreg_write(field.id, b,
                                hwreg_field_write(hwreg_read(field.id, b), field,
                                                  read_op(cur, inst, sop->src[0])));
                } else if (name == "s_version" || name == "s_subvector_loop_begin" ||
                           name == "s_subvector_loop_end") {
                    // Forms with no state: `s_version` carries the assembler's
                    // version as its immediate and writes nothing, and the two
                    // subvector loop markers tell the console's scheduler where a
                    // loop over subvectors is, which the structuring of the block
                    // graph already states (stage F39).
                } else if (name == "s_mov_fed_b32" && sop->dst.has_value() &&
                           !sop->src.empty()) {
                    // A move that also raises the floating-point exception flag
                    // for the value it moves.  The flag is not part of the state
                    // this lowering models, so the move is the whole answer.
                    assign_first_write(inst, read_op(cur, inst, sop->src[0]));
                } else if (name == "s_bitreplicate_b64_b32" && sop->dst.has_value() &&
                           !sop->src.empty()) {
                    // The dword written into both halves of the pair, which is
                    // how a 32-lane mask becomes a 64-lane one.
                    const dxil::V x = read_op(cur, inst, sop->src[0]);
                    write_sop_pair(inst, x, x);
                } else if (name == "s_cmovk_i32" && sop->dst.has_value() &&
                           sop->imm.has_value()) {
                    // The sign-extended 16-bit immediate when SCC is set, and
                    // the destination's own value when it is not.
                    const dxil::V imm = mod.I32(static_cast<uint32_t>(static_cast<int32_t>(
                        static_cast<int16_t>(*sop->imm))));
                    const dxil::V keep = read_op(cur, inst, *sop->dst);
                    assign_first_write(inst, mod.EmitSelect(cur, scc_in(inst), imm, keep));
                } else if (name == "s_addk_i32" && sop->dst.has_value() &&
                           sop->imm.has_value()) {
                    // `SDST = SDST + sext(SIMM16)`, the carry out in SCC.
                    const dxil::V imm = mod.I32(static_cast<uint32_t>(static_cast<int32_t>(
                        static_cast<int16_t>(*sop->imm))));
                    dxil::V carry{};
                    const dxil::V sum = add_sub_carry(true, read_op(cur, inst, *sop->dst), imm,
                                                      mod.Bool(false), carry);
                    assign_first_write(inst, sum);
                    assign_scc_write(inst, carry);
                } else if (name == "s_mulk_i32" && sop->dst.has_value() &&
                           sop->imm.has_value()) {
                    const dxil::V imm = mod.I32(static_cast<uint32_t>(static_cast<int32_t>(
                        static_cast<int16_t>(*sop->imm))));
                    assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Mul,
                                                         read_op(cur, inst, *sop->dst), imm));
                } else if (name.rfind("s_cmpk_", 0) == 0 && !sop->src.empty() &&
                           sop->imm.has_value()) {
                    // The twelve immediate compares: `SDST` (a register, not a
                    // destination here) against the sign-extended 16-bit
                    // immediate for the `_i32` forms and against the
                    // zero-extended one for the `_u32` forms, with the answer
                    // in SCC.
                    const bool signed_form = name.find("_i32") != std::string_view::npos;
                    const uint32_t bits = signed_form
                                              ? static_cast<uint32_t>(static_cast<int32_t>(
                                                    static_cast<int16_t>(*sop->imm)))
                                              : static_cast<uint32_t>(*sop->imm);
                    const std::string_view tail = name.substr(7u);
                    uint8_t code = dxil::pred::kEq;
                    if (tail.rfind("eq_", 0) == 0) {
                        code = dxil::pred::kEq;
                    } else if (tail.rfind("lg_", 0) == 0) {
                        code = dxil::pred::kNe;
                    } else if (tail.rfind("gt_", 0) == 0) {
                        code = signed_form ? dxil::pred::kSgt : dxil::pred::kUgtI;
                    } else if (tail.rfind("ge_", 0) == 0) {
                        code = signed_form ? dxil::pred::kSge : dxil::pred::kUgeI;
                    } else if (tail.rfind("lt_", 0) == 0) {
                        code = signed_form ? dxil::pred::kSlt : dxil::pred::kUltI;
                    } else if (tail.rfind("le_", 0) == 0) {
                        code = signed_form ? dxil::pred::kSle : dxil::pred::kUleI;
                    } else {
                        code = dxil::pred::kEq;
                        record_unsupported(name);
                    }
                    assign_scc_write(inst, mod.EmitCmp(cur, code, read_op(cur, inst, sop->src[0]),
                                                      mod.I32(bits)));
                } else if ((name == "s_cmov_b32" || name == "s_cmov_b64") &&
                           sop->dst.has_value() && !sop->src.empty()) {
                    // `SDST = SCC ? SSRC0 : SDST`: the destination is one of the
                    // form's inputs, which is why the IR records it as a read.
                    if (name == "s_cmov_b32") {
                        const dxil::V keep = read_op(cur, inst, *sop->dst);
                        assign_first_write(inst, mod.EmitSelect(
                            cur, scc_in(inst), read_op(cur, inst, sop->src[0]), keep));
                    } else {
                        const dxil::V cond = scc_in(inst);
                        write_sop_pair(
                            inst,
                            mod.EmitSelect(cur, cond, read_sop_half(inst, sop->src[0], 0),
                                           read_sop_half(inst, *sop->dst, 0)),
                            mod.EmitSelect(cur, cond, read_sop_half(inst, sop->src[0], 1),
                                           read_sop_half(inst, *sop->dst, 1)));
                    }
                } else if ((name == "s_brev_b32" || name == "s_brev_b64") && !sop->src.empty()) {
                    // The bits of the source in the opposite order, as the five
                    // halving swaps the ISA's own rule describes: each round
                    // trades every run of `w` bits with the run `w` bits above
                    // it, from single bits up to the two halves.
                    static constexpr uint32_t kLo[5] = {0x55555555u, 0x33333333u, 0x0F0F0F0Fu,
                                                        0x00FF00FFu, 0x0000FFFFu};
                    const auto reverse32 = [&](dxil::V x) -> dxil::V {
                        for (uint32_t r = 0; r < 5u; ++r) {
                            const uint32_t w = 1u << r;
                            const dxil::V lo = mod.I32(kLo[r]);
                            const dxil::V left = mod.EmitBin(
                                cur, dxil::Bin::Shl,
                                mod.EmitBin(cur, dxil::Bin::And, x, lo), mod.I32(w));
                            const dxil::V right = mod.EmitBin(
                                cur, dxil::Bin::And,
                                mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(w)), lo);
                            x = mod.EmitBin(cur, dxil::Bin::Or, left, right);
                        }
                        return x;
                    };
                    if (name == "s_brev_b32") {
                        assign_first_write(inst, reverse32(read_op(cur, inst, sop->src[0])));
                    } else {
                        // The halves swap as well: the reverse of the pair is
                        // the two reversed dwords in the other order.
                        const dxil::V lo = reverse32(read_sop_half(inst, sop->src[0], 0));
                        const dxil::V hi = reverse32(read_sop_half(inst, sop->src[0], 1));
                        write_sop_pair(inst, hi, lo);
                    }
                } else if (name == "s_bcnt0_i32_b32" && !sop->src.empty()) {
                    // The zero bits of the source, which is the width less its
                    // set bits.
                    const dxil::V ones = mod.EmitCall(cur, ensure_unary_bits(),
                                                      {mod.I32(31u), read_op(cur, inst, sop->src[0])});
                    const dxil::V r = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(32u), ones);
                    assign_first_write(inst, r);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, r, mod.I32(0)));
                } else if ((name == "s_sext_i32_i8" || name == "s_sext_i32_i16") &&
                           !sop->src.empty()) {
                    assign_first_write(inst, sext_bits(read_op(cur, inst, sop->src[0]),
                                                       name == "s_sext_i32_i8" ? 8u : 16u));
                } else if ((name == "s_bitset0_b32" || name == "s_bitset1_b32") &&
                           sop->dst.has_value() && !sop->src.empty()) {
                    // One bit of the destination is cleared (0) or set (1) and
                    // SCC answers what that bit held: the dword sibling of
                    // `s_bitset0_b64`.
                    const dxil::V index =
                        mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, sop->src[0]),
                                    mod.I32(31u));
                    const dxil::V word = read_op(cur, inst, *sop->dst);
                    const dxil::V mask = mod.EmitBin(cur, dxil::Bin::Shl, mod.I32(1u), index);
                    const dxil::V before = mod.EmitCmp(
                        cur, dxil::pred::kNe, mod.EmitBin(cur, dxil::Bin::And, word, mask),
                        mod.I32(0));
                    const dxil::V result =
                        (name == "s_bitset1_b32")
                            ? mod.EmitBin(cur, dxil::Bin::Or, word, mask)
                            : mod.EmitBin(cur, dxil::Bin::And, word,
                                          mod.EmitBin(cur, dxil::Bin::Xor, mask,
                                                      mod.I32(UINT32_MAX)));
                    assign_first_write(inst, result);
                    assign_scc_write(inst, before);
                } else if ((name == "s_flbit_i32_b64" || name == "s_flbit_i32_i64") &&
                           !sop->src.empty()) {
                    // The leading bits of the 64-bit source that are all the
                    // sign bit's value: for the `_b64` form they are the zeros
                    // above the highest set bit, and for the `_i64` form the
                    // copies of the sign bit.  -1 reports none found.
                    const dxil::V hi_word = read_sop_half(inst, sop->src[0], 1);
                    const dxil::V lo_word = read_sop_half(inst, sop->src[0], 0);
                    const dxil::V scan_op = mod.I32(31u);
                    const bool signed_form = name == "s_flbit_i32_i64";
                    const dxil::V high_scan = mod.EmitCall(cur, ensure_unary_bits(),
                                                           {scan_op, hi_word});
                    const dxil::V low_scan = mod.EmitCall(cur, ensure_unary_bits(),
                                                          {scan_op, lo_word});
                    dxil::V r = high_scan;
                    if (signed_form) {
                        // A negative source leads with copies of the sign bit, so
                        // what is counted is the ones a scan of the inverted pair
                        // finds; the wide count is that scan with 32 added when
                        // the whole high dword is ones.
                        const dxil::V high_ones = mod.EmitCall(
                            cur, ensure_unary_bits(),
                            {scan_op, mod.EmitBin(cur, dxil::Bin::Xor, hi_word,
                                                  mod.I32(UINT32_MAX))});
                        const dxil::V low_ones = mod.EmitCall(
                            cur, ensure_unary_bits(),
                            {scan_op, mod.EmitBin(cur, dxil::Bin::Xor, lo_word,
                                                  mod.I32(UINT32_MAX))});
                        const dxil::V all_ones =
                            mod.EmitCmp(cur, dxil::pred::kEq, high_ones, mod.I32(0xFFFFFFFFu));
                        const dxil::V count = mod.EmitSelect(
                            cur, all_ones,
                            mod.EmitBin(cur, dxil::Bin::Add, low_ones, mod.I32(32u)), high_ones);
                        const dxil::V negative = mod.EmitCmp(
                            cur, dxil::pred::kSlt, hi_word, mod.I32(0));
                        r = mod.EmitSelect(cur, negative, count, high_scan);
                    } else {
                        const dxil::V high_zero =
                            mod.EmitCmp(cur, dxil::pred::kEq, hi_word, mod.I32(0));
                        r = mod.EmitSelect(
                            cur, high_zero,
                            mod.EmitBin(cur, dxil::Bin::Add, low_scan, mod.I32(32u)), high_scan);
                    }
                    assign_first_write(inst, r);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, r, mod.I32(UINT32_MAX)));
                } else if ((name == "s_bfe_u64" || name == "s_bfe_i64") &&
                           sop->src.size() >= 2) {
                    // A 64-bit bitfield extract: the offset in bits 4..0 of the
                    // control dword and the field width less one in bits
                    // 22..16, the field sign-extended for the `_i64` form.
                    const dxil::V ctrl = read_op(cur, inst, sop->src[1]);
                    const dxil::V offset =
                        mod.EmitBin(cur, dxil::Bin::And, ctrl, mod.I32(63u));
                    const dxil::V width =
                        mod.EmitBin(cur, dxil::Bin::And,
                                    mod.EmitBin(cur, dxil::Bin::LShr, ctrl, mod.I32(16u)),
                                    mod.I32(0x7Fu));
                    const dxil::V wide = join_u64(read_sop_half(inst, sop->src[0], 0),
                                                  read_sop_half(inst, sop->src[0], 1));
                    const dxil::V shifted = mod.EmitBin(
                        cur, dxil::Bin::LShr, wide,
                        mod.EmitCast(cur, dxil::Cast::ZExt, offset, i64_t));
                    // A shift amount a 64-bit value cannot take is poison, so
                    // the width is capped at 63 for the shifts themselves and
                    // a width of 64 or more is handled by its own select.
                    const dxil::V wcap = mod.EmitSelect(
                        cur, mod.EmitCmp(cur, dxil::pred::kUgtI, width, mod.I32(63u)),
                        mod.I32(63u), width);
                    const dxil::V one = mod.IntConst(i64_t, 1);
                    const dxil::V all = mod.IntConst(i64_t, -1);
                    const dxil::V mask = mod.EmitSelect(
                        cur, mod.EmitCmp(cur, dxil::pred::kUgeI, width, mod.I32(64u)), all,
                        mod.EmitBin(cur, dxil::Bin::Sub,
                                    mod.EmitBin(cur, dxil::Bin::Shl, one,
                                                mod.EmitCast(cur, dxil::Cast::ZExt, wcap, i64_t)),
                                    one));
                    dxil::V field = mod.EmitBin(cur, dxil::Bin::And, shifted, mask);
                    if (name == "s_bfe_i64") {
                        // The field's own top bit is its sign: it is shifted up to
                        // the top of the word and back down arithmetically.  A
                        // zero-width field is zero already, so its shift amount
                        // is capped rather than allowed to reach 64.
                        const dxil::V room = mod.EmitSelect(
                            cur, mod.EmitCmp(cur, dxil::pred::kEq, wcap, mod.I32(0u)),
                            mod.IntConst(i64_t, 63),
                            mod.EmitBin(cur, dxil::Bin::Sub, mod.IntConst(i64_t, 64),
                                        mod.EmitCast(cur, dxil::Cast::ZExt, wcap, i64_t)));
                        field = mod.EmitBin(
                            cur, dxil::Bin::AShr,
                            mod.EmitBin(cur, dxil::Bin::Shl, field, room), room);
                    }
                    dxil::V lo{};
                    dxil::V hi{};
                    split_u64(field, lo, hi);
                    write_sop_pair(inst, lo, hi);
                    use_int64 = true;
                } else if ((name == "s_bitcmp0_b64" || name == "s_bitcmp1_b64") &&
                           sop->src.size() >= 2) {
                    // SCC is the bit of the 64-bit source the second operand
                    // names, inverted for the `_0` form.
                    const dxil::V index =
                        mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, sop->src[1]),
                                    mod.I32(63u));
                    const dxil::V word = join_u64(read_sop_half(inst, sop->src[0], 0),
                                                  read_sop_half(inst, sop->src[0], 1));
                    const dxil::V mask = mod.EmitBin(
                        cur, dxil::Bin::Shl, mod.IntConst(i64_t, 1),
                        mod.EmitCast(cur, dxil::Cast::ZExt, index, i64_t));
                    dxil::V bit = mod.EmitCmp(
                        cur, dxil::pred::kNe,
                        mod.EmitBin(cur, dxil::Bin::And, word, mask), mod.IntConst(i64_t, 0));
                    if (name == "s_bitcmp0_b64") {
                        bit = mod.EmitBin(cur, dxil::Bin::Xor, bit, mod.Bool(true));
                    }
                    assign_scc_write(inst, bit);
                    use_int64 = true;
                } else if ((name == "s_add_u32" || name == "s_add_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V c = read_op(cur, inst, sop->src[1]);
                    const dxil::V res = mod.EmitBin(cur, dxil::Bin::Add, a, c);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_sub_u32" || name == "s_sub_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V c = read_op(cur, inst, sop->src[1]);
                    const dxil::V res = mod.EmitBin(cur, dxil::Bin::Sub, a, c);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_and_b32" && sop->src.size() >= 2) {
                    const dxil::V res = mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_or_b32" && sop->src.size() >= 2) {
                    const dxil::V res = mod.EmitBin(
                        cur, dxil::Bin::Or, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_xor_b32" && sop->src.size() >= 2) {
                    const dxil::V res = mod.EmitBin(
                        cur, dxil::Bin::Xor, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_cmp_eq_u32" || name == "s_cmp_eq_i32") {
                    const dxil::V c = mod.EmitCmp(
                        cur, dxil::pred::kEq, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1]));
                    assign_scc_write(inst, c);
                } else if (name == "s_cmp_lg_u32" || name == "s_cmp_lg_i32") {
                    const dxil::V c = mod.EmitCmp(
                        cur, dxil::pred::kNe, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1]));
                    assign_scc_write(inst, c);
                } else if (name == "s_cmp_lt_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kUltI, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_cmp_lt_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kSlt, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_cmp_gt_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kUgtI, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_cmp_gt_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kSgt, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_cmp_le_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kUleI, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_cmp_le_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kSle, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_cmp_ge_u32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kUgeI, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_cmp_ge_i32") {
                    assign_scc_write(inst, mod.EmitCmp(
                        cur, dxil::pred::kSge, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if (name == "s_mul_i32" && sop->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Mul, read_op(cur, inst, sop->src[0]), read_op(cur, inst, sop->src[1])));
                } else if ((name == "s_andn2_b32" || name == "s_orn2_b32" || name == "s_nand_b32" ||
                            name == "s_nor_b32" || name == "s_xnor_b32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    dxil::V bval = read_op(cur, inst, sop->src[1]);
                    if (name == "s_andn2_b32" || name == "s_orn2_b32") {
                        bval = mod.EmitBin(cur, dxil::Bin::Xor, bval, mod.I32(UINT32_MAX));
                    }
                    const dxil::Bin bop = (name == "s_andn2_b32" || name == "s_nand_b32")
                                              ? dxil::Bin::And
                                              : ((name == "s_orn2_b32" || name == "s_nor_b32") ? dxil::Bin::Or : dxil::Bin::Xor);
                    dxil::V res = mod.EmitBin(cur, bop, a, bval);
                    if (name == "s_nand_b32" || name == "s_nor_b32" || name == "s_xnor_b32") {
                        res = mod.EmitBin(cur, dxil::Bin::Xor, res, mod.I32(UINT32_MAX));
                    }
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_lshl_b32" || name == "s_lshr_b32" || name == "s_ashr_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, sop->src[1]), mod.I32(31u));
                    const dxil::Bin bop = (name == "s_lshl_b32")
                                              ? dxil::Bin::Shl
                                              : (name == "s_lshr_b32" ? dxil::Bin::LShr : dxil::Bin::AShr);
                    const dxil::V res = mod.EmitBin(cur, bop, a, sh);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_lshl1_add_u32" || name == "s_lshl2_add_u32" ||
                            name == "s_lshl3_add_u32" || name == "s_lshl4_add_u32") && sop->src.size() >= 2) {
                    const uint32_t shift = static_cast<uint32_t>(name[6] - '0');
                    const dxil::V t = mod.EmitBin(cur, dxil::Bin::Shl, read_op(cur, inst, sop->src[0]), mod.I32(shift));
                    const dxil::V res = mod.EmitBin(cur, dxil::Bin::Add, t, read_op(cur, inst, sop->src[1]));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kUltI, res, t));
                } else if ((name == "s_min_u32" || name == "s_max_u32" || name == "s_min_i32" || name == "s_max_i32") &&
                           sop->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V c = read_op(cur, inst, sop->src[1]);
                    const uint8_t p = (name == "s_min_u32") ? dxil::pred::kUltI
                                      : (name == "s_max_u32" ? dxil::pred::kUgtI
                                                             : (name == "s_min_i32" ? dxil::pred::kSlt : dxil::pred::kSgt));
                    const dxil::V cond = mod.EmitCmp(cur, p, a, c);
                    assign_first_write(inst, mod.EmitSelect(cur, cond, a, c));
                    assign_scc_write(inst, cond);
                } else if (name == "s_abs_i32" && !sop->src.empty()) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V neg = mod.EmitCmp(cur, dxil::pred::kSlt, a, mod.I32(0));
                    const dxil::V na = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(0), a);
                    assign_first_write(inst, mod.EmitSelect(cur, neg, na, a));
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, a, mod.I32(0)));
                } else if (name == "s_cselect_b32" && sop->src.size() >= 2) {
                    dxil::V scc_val = mod.Bool(false);
                    for (const auto& [r, sv] : inst.reads) {
                        if (r.kind == Reg::Kind::Scc) { scc_val = get_val(sv, i1_t); break; }
                    }
                    assign_first_write(inst, mod.EmitSelect(cur, scc_val, reg_bits(read_op(cur, inst, sop->src[0])), reg_bits(read_op(cur, inst, sop->src[1]))));
                } else if ((name == "s_bitcmp0_b32" || name == "s_bitcmp1_b32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, sop->src[1]), mod.I32(31u));
                    const dxil::V bit = mod.EmitBin(cur, dxil::Bin::And, mod.EmitBin(cur, dxil::Bin::LShr, a, sh), mod.I32(1u));
                    const uint8_t p = (name == "s_bitcmp0_b32") ? dxil::pred::kEq : dxil::pred::kNe;
                    assign_scc_write(inst, mod.EmitCmp(cur, p, bit, mod.I32(0)));
                } else if ((name == "s_bfe_u32" || name == "s_bfe_i32") && sop->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V ctrl = read_op(cur, inst, sop->src[1]);
                    const dxil::V off = mod.EmitBin(cur, dxil::Bin::And, ctrl, mod.I32(31u));
                    const dxil::V w = mod.EmitBin(cur, dxil::Bin::And, mod.EmitBin(cur, dxil::Bin::LShr, ctrl, mod.I32(16u)), mod.I32(0x7Fu));
                    const dxil::V w_clamped = mod.EmitSelect(cur, mod.EmitCmp(cur, dxil::pred::kUgtI, w, mod.I32(32u)), mod.I32(32u), w);
                    const dxil::V w_zero = mod.EmitCmp(cur, dxil::pred::kEq, w_clamped, mod.I32(0));
                    const dxil::V sh_left = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(32u), w_clamped);
                    const dxil::V shifted = mod.EmitBin(cur, dxil::Bin::LShr, a, off);
                    const dxil::V up = mod.EmitBin(cur, dxil::Bin::Shl, shifted, sh_left);
                    const dxil::V down = mod.EmitBin(cur, (name == "s_bfe_i32") ? dxil::Bin::AShr : dxil::Bin::LShr, up, sh_left);
                    const dxil::V res = mod.EmitSelect(cur, w_zero, mod.I32(0), down);
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if (name == "s_bfm_b32" && sop->src.size() >= 2) {
                    const dxil::V w = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, sop->src[0]), mod.I32(31u));
                    const dxil::V off = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, sop->src[1]), mod.I32(31u));
                    const dxil::V mask = mod.EmitBin(cur, dxil::Bin::Sub, mod.EmitBin(cur, dxil::Bin::Shl, mod.I32(1u), w), mod.I32(1u));
                    assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Shl, mask, off));
                } else if (name == "s_not_b32" && !sop->src.empty()) {
                    const dxil::V res = mod.EmitBin(
                        cur, dxil::Bin::Xor, read_op(cur, inst, sop->src[0]), mod.I32(UINT32_MAX));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_ff0_i32_b32" || name == "s_flbit_i32_b32" ||
                            name == "s_flbit_i32") &&
                           !sop->src.empty()) {
                    // `S_FF0_I32_B32` finds the first zero bit and counts up
                    // from bit 0, so `BitScanLoweringOf` has it scan the
                    // inverted source; the `l` form is `S_FLBIT_I32_B32`, which
                    // counts the leading zero bits of the source as it stands.
                    // Both tables come from `rdna2_isa.cpp`, where the same
                    // entry serves `V_FFBH_U32` below and `V_FFBL_B32`.
                    // `s_flbit_i32` is the same scan as its `_b32` spelling.
                    const BitScanLowering scan =
                        BitScanLoweringOf(name == "s_flbit_i32" ? "s_flbit_i32_b32" : name)
                            .value();
                    const dxil::V scanned =
                        scan.invert
                            ? mod.EmitBin(cur, dxil::Bin::Xor,
                                          read_op(cur, inst, sop->src[0]),
                                          mod.I32(UINT32_MAX))
                            : read_op(cur, inst, sop->src[0]);
                    const dxil::V res =
                        mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(scan.op), scanned});
                    assign_first_write(inst, res);
                    // SCC is set when a bit was found, which -1 reports it was
                    // not: the source was all ones for the `ff0` form and zero
                    // for the `flbit` form.
                    assign_scc_write(
                        inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(UINT32_MAX)));
                } else if (name == "s_absdiff_i32" && sop->src.size() >= 2) {
                    // `SDST = ABS(SSRC0 - SSRC1)` over signed operands, so the
                    // larger of the two is the signed one; an unsigned compare
                    // answers the distance between the same bits read as
                    // magnitudes instead.  `AbsDiffI32Predicate` is the
                    // predicate the ISA's rule needs, and it is the only one
                    // this can name.
                    const dxil::V a = read_op(cur, inst, sop->src[0]);
                    const dxil::V b = read_op(cur, inst, sop->src[1]);
                    const dxil::V a_above = mod.EmitCmp(cur, AbsDiffI32Predicate(), a, b);
                    const dxil::V res = mod.EmitSelect(
                        cur, a_above, mod.EmitBin(cur, dxil::Bin::Sub, a, b),
                        mod.EmitBin(cur, dxil::Bin::Sub, b, a));
                    assign_first_write(inst, res);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, res, mod.I32(0)));
                } else if ((name == "s_pack_ll_b32_b16" || name == "s_pack_lh_b32_b16" ||
                            name == "s_pack_hh_b32_b16") &&
                           sop->src.size() >= 2) {
                    // The first suffix letter names the half of the first source
                    // the result's low 16 bits come from and the second the half
                    // of the second source its high 16 bits come from.
                    const bool low_from_high = name[7] == 'h';
                    const bool high_from_high = name[8] == 'h';
                    const dxil::V first = read_op(cur, inst, sop->src[0]);
                    const dxil::V second = read_op(cur, inst, sop->src[1]);
                    const dxil::V low_half = mod.EmitBin(
                        cur, dxil::Bin::And,
                        low_from_high ? mod.EmitBin(cur, dxil::Bin::LShr, first, mod.I32(16u))
                                      : first,
                        mod.I32(0xFFFFu));
                    const dxil::V high_half = mod.EmitBin(
                        cur, dxil::Bin::And,
                        high_from_high
                            ? mod.EmitBin(cur, dxil::Bin::LShr, second, mod.I32(16u))
                            : second,
                        mod.I32(0xFFFFu));
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Or, low_half,
                        mod.EmitBin(cur, dxil::Bin::Shl, high_half, mod.I32(16u))));
                } else if ((name == "s_bitset0_b64" || name == "s_bitset1_b64") &&
                           !sop->src.empty() && sop->dst.has_value()) {
                    // One bit of the destination pair is cleared (0) or set (1),
                    // and SCC answers what the bit held before.  The value the
                    // form works on is that pair itself, which the IR records as
                    // a read as well as a write.
                    const dxil::V index = mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, sop->src[0]), mod.I32(63u));
                    const dxil::V word = join_u64(read_sop_half(inst, *sop->dst, 0),
                                                  read_sop_half(inst, *sop->dst, 1));
                    const dxil::V one = mod.IntConst(i64_t, 1);
                    const dxil::V mask = mod.EmitBin(
                        cur, dxil::Bin::Shl, one,
                        mod.EmitCast(cur, dxil::Cast::ZExt, index, i64_t));
                    const dxil::V before = mod.EmitCmp(
                        cur, dxil::pred::kNe,
                        mod.EmitBin(cur, dxil::Bin::And, word, mask), mod.IntConst(i64_t, 0));
                    const dxil::V result =
                        (name == "s_bitset1_b64")
                            ? mod.EmitBin(cur, dxil::Bin::Or, word, mask)
                            : mod.EmitBin(cur, dxil::Bin::And, word,
                                          mod.EmitBin(cur, dxil::Bin::Xor, mask,
                                                      mod.IntConst(i64_t, -1)));
                    dxil::V lo{};
                    dxil::V hi{};
                    split_u64(result, lo, hi);
                    write_sop_pair(inst, lo, hi);
                    assign_scc_write(inst, before);
                    use_int64 = true;
                } else if (name == "s_bfm_b64" && sop->src.size() >= 2) {
                    const dxil::V width = mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, sop->src[0]), mod.I32(63u));
                    const dxil::V offset = mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, sop->src[1]), mod.I32(63u));
                    const dxil::V low = mod.EmitBin(
                        cur, dxil::Bin::Sub,
                        mod.EmitBin(cur, dxil::Bin::Shl, mod.IntConst(i64_t, 1),
                                    mod.EmitCast(cur, dxil::Cast::ZExt, width, i64_t)),
                        mod.IntConst(i64_t, 1));
                    const dxil::V mask = mod.EmitBin(
                        cur, dxil::Bin::Shl, low,
                        mod.EmitCast(cur, dxil::Cast::ZExt, offset, i64_t));
                    dxil::V lo{};
                    dxil::V hi{};
                    split_u64(mask, lo, hi);
                    write_sop_pair(inst, lo, hi);
                    use_int64 = true;
                } else if ((name == "s_cmp_eq_u64" || name == "s_cmp_lg_u64") &&
                           sop->src.size() >= 2) {
                    // The two pairs compared as one 64-bit value.
                    const dxil::V a = join_u64(read_sop_half(inst, sop->src[0], 0),
                                              read_sop_half(inst, sop->src[0], 1));
                    const dxil::V b = join_u64(read_sop_half(inst, sop->src[1], 0),
                                              read_sop_half(inst, sop->src[1], 1));
                    assign_scc_write(
                        inst, mod.EmitCmp(cur,
                                          name == "s_cmp_eq_u64" ? dxil::pred::kEq
                                                                 : dxil::pred::kNe,
                                          a, b));
                    use_int64 = true;
                } else if (name == "s_ff1_i32_b32" || name == "s_bcnt1_i32_b32") {
                    // The two counts of the same family share the entry in the
                    // bit-scan table with `V_FFBL_B32` and `V_BCNT_U32_B32`.
                    if (!sop->src.empty()) {
                        const BitScanLowering scan = BitScanLoweringOf(name).value();
                        const dxil::V res = mod.EmitCall(cur, ensure_unary_bits(),
                                                         {mod.I32(scan.op), read_op(cur, inst, sop->src[0])});
                        assign_first_write(inst, res);
                        // A count of the set bits reports whether there were
                        // any; a scan reports whether a bit was found.
                        assign_scc_write(inst, mod.EmitCmp(
                            cur, dxil::pred::kNe, res,
                            mod.I32(scan.op == 32u ? UINT32_MAX : 0u)));
                    }
                } else if (name == "s_addc_u32" || name == "s_subb_u32") {
                    // `src0 + src1 + SCC` / `src0 - src1 - SCC`, the carry out
                    // in SCC (Batch 1F).
                    if (sop->src.size() >= 2) {
                        dxil::V carry = mod.Bool(false);
                        const dxil::V r = add_sub_carry(
                            name == "s_addc_u32", read_op(cur, inst, sop->src[0]),
                            read_op(cur, inst, sop->src[1]), scc_in(inst), carry);
                        assign_first_write(inst, r);
                        assign_scc_write(inst, carry);
                    }
                } else if (name == "s_mul_hi_u32" || name == "s_mul_hi_i32") {
                    if (sop->src.size() >= 2) {
                        assign_first_write(
                            inst, mul_hi(read_op(cur, inst, sop->src[0]),
                                         read_op(cur, inst, sop->src[1]), name == "s_mul_hi_i32"));
                        use_int64 = true;
                    }
                } else if ((name == "s_and_b64" || name == "s_or_b64" || name == "s_xor_b64" || name == "s_andn2_b64" ||
                            name == "s_orn2_b64" || name == "s_nand_b64" || name == "s_nor_b64" ||
                            name == "s_xnor_b64" || name == "s_not_b64") && sop->dst.has_value()) {
                    // The two dwords of the pair, half by half.
                    std::array<dxil::V, 2> r{};
                    for (uint32_t h = 0; h < 2u; ++h) {
                        const dxil::V a = read_sop_half(inst, sop->src[0], h);
                        dxil::V x = a;
                        if (name != "s_not_b64") {
                            dxil::V b = read_sop_half(inst, sop->src[1], h);
                            const bool invert_b = name == "s_andn2_b64" || name == "s_orn2_b64";
                            if (invert_b) b = mod.EmitBin(cur, dxil::Bin::Xor, b, mod.I32(UINT32_MAX));
                            const dxil::Bin bop = (name == "s_and_b64" || name == "s_andn2_b64" ||
                                                   name == "s_nand_b64")
                                                      ? dxil::Bin::And
                                                      : ((name == "s_or_b64" || name == "s_orn2_b64" ||
                                                          name == "s_nor_b64")
                                                             ? dxil::Bin::Or
                                                             : dxil::Bin::Xor);
                            x = mod.EmitBin(cur, bop, a, b);
                            if (name == "s_nand_b64" || name == "s_nor_b64" || name == "s_xnor_b64") {
                                x = mod.EmitBin(cur, dxil::Bin::Xor, x, mod.I32(UINT32_MAX));
                            }
                        } else {
                            x = mod.EmitBin(cur, dxil::Bin::Xor, a, mod.I32(UINT32_MAX));
                        }
                        r[h] = x;
                    }
                    write_sop_pair(inst, r[0], r[1]);
                    const dxil::V nz = mod.EmitBin(cur, dxil::Bin::Or, r[0], r[1]);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, nz, mod.I32(0)));
                } else if ((name == "s_lshl_b64" || name == "s_lshr_b64" || name == "s_ashr_i64") &&
                           sop->dst.has_value()) {
                    const dxil::V x = join_u64(read_sop_half(inst, sop->src[0], 0),
                                               read_sop_half(inst, sop->src[0], 1));
                    const dxil::V n = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, sop->src[1]),
                                                  mod.I32(63u));
                    const dxil::V n64 = mod.EmitCast(cur, dxil::Cast::ZExt, n, i64_t);
                    const dxil::Bin bop = (name == "s_lshl_b64")
                                              ? dxil::Bin::Shl
                                              : (name == "s_lshr_b64" ? dxil::Bin::LShr : dxil::Bin::AShr);
                    dxil::V lo{};
                    dxil::V hi{};
                    split_u64(mod.EmitBin(cur, bop, x, n64), lo, hi);
                    write_sop_pair(inst, lo, hi);
                    use_int64 = true;
                } else if (name == "s_mov_b64" && sop->dst.has_value()) {
                    write_sop_pair(inst, read_sop_half(inst, sop->src[0], 0),
                                   read_sop_half(inst, sop->src[0], 1));
                } else if (name == "s_cselect_b64" && sop->dst.has_value()) {
                    const dxil::V cond = scc_in(inst);
                    write_sop_pair(
                        inst,
                        mod.EmitSelect(cur, cond, read_sop_half(inst, sop->src[0], 0),
                                       read_sop_half(inst, sop->src[1], 0)),
                        mod.EmitSelect(cur, cond, read_sop_half(inst, sop->src[0], 1),
                                       read_sop_half(inst, sop->src[1], 1)));
                } else if ((name == "s_bcnt1_i32_b64" || name == "s_bcnt0_i32_b64") &&
                           sop->dst.has_value()) {
                    const dxil::V a = read_sop_half(inst, sop->src[0], 0);
                    const dxil::V b = read_sop_half(inst, sop->src[0], 1);
                    const dxil::V na = mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(31u), a});
                    const dxil::V nb = mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(31u), b});
                    dxil::V r = mod.EmitBin(cur, dxil::Bin::Add, na, nb);
                    if (name == "s_bcnt0_i32_b64") {
                        r = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(64u), r);
                    }
                    assign_first_write(inst, r);
                    assign_scc_write(inst, mod.EmitCmp(cur, dxil::pred::kNe, r, mod.I32(0)));
                } else if ((name == "s_ff1_i32_b64" || name == "s_ff0_i32_b64") &&
                           sop->dst.has_value()) {
                    // The lowest set bit; -1 for none (DXIL's first bit low).
                    const dxil::V a = read_sop_half(inst, sop->src[0], 0);
                    const dxil::V b = read_sop_half(inst, sop->src[0], 1);
                    const dxil::V fa = mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(32u), a});
                    const dxil::V fb = mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(32u), b});
                    const dxil::V fb32 = mod.EmitBin(cur, dxil::Bin::Add, fb, mod.I32(32u));
                    const dxil::V none = mod.EmitCmp(cur, dxil::pred::kEq, b, mod.I32(0));
                    const dxil::V hi = mod.EmitSelect(cur, none, fb, fb32);
                    const dxil::V low = mod.EmitCmp(cur, dxil::pred::kNe, a, mod.I32(0));
                    assign_first_write(inst, mod.EmitSelect(cur, low, fa, hi));
                } else if ((name.find("saveexec") != std::string_view::npos ||
                            name.find("wrexec") != std::string_view::npos) &&
                           !sop->src.empty()) {
                    // The form combines the mask it found in EXEC with its
                    // source and leaves the result in EXEC, so a branch after
                    // it tests that narrowed mask and a restore puts the outer
                    // one back.  A saveexec form leaves the mask it found in
                    // its destination; a wrexec form leaves the computed mask
                    // there (issue #571).  The saved copy is the mask as it
                    // stood before this instruction, so it is read before the
                    // combine overwrites EXEC.
                    const bool wrexec = name.find("wrexec") != std::string_view::npos;
                    const SaveMaskForm form = save_mask_form(name);
                    const std::array<dxil::V, 2> saved_exec = read_exec_dwords(inst);
                    const std::array<dxil::V, 2> source = {
                        read_sop_half(inst, sop->src[0], 0),
                        sop->src[0].dwords > 1
                            ? read_sop_half(inst, sop->src[0], 1)
                            : read_sop_half(inst, sop->src[0], 0)};
                    const bool dst_written = sop->dst.has_value() &&
                                             sop->dst->kind == Operand::Kind::Scalar &&
                                             sop->dst->code != kOperandNull;
                    if (!wrexec && dst_written) {
                        // A saveexec destination holds the mask found before
                        // the combine; written first so EXEC keeps the new
                        // value when the destination names EXEC itself.
                        assign_saved_exec(inst, *sop->dst, saved_exec);
                    }
                    std::array<dxil::V, 2> computed{mod.I32(0), mod.I32(0)};
                    const dxil::V active =
                        write_exec_mask(cur, inst, source, form, &computed);
                    if (wrexec && dst_written) {
                        std::array<dxil::V, 2> result{mod.I32(0), mod.I32(0)};
                        const uint8_t dwords = std::min<uint8_t>(sop->dst->dwords, 2u);
                        for (uint8_t h = 0; h < dwords; ++h) {
                            if (h < mask_dwords) {
                                result[h] = computed[h];
                            } else {
                                // A wave with one mask dword has no lanes in
                                // the upper dword, so that half of the
                                // computed mask meets an empty saved mask.
                                result[h] = combine_exec_dword(
                                    cur, mod.I32(0), source[h & 1u], form);
                            }
                        }
                        assign_saved_exec(inst, *sop->dst, result);
                    }
                    assign_scc_write(inst, active);
                } else {
                    record_unsupported(name);
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* smem = std::get_if<SmemFields>(&inst.fields)) {
                // A descriptor load (`s_load_dword*`/`s_buffer_load_dword*`):
                // the dwords of the constant buffer the base SGPR pair names,
                // at the immediate offset plus the scalar offset.  The
                // console's spill/reload forms reach its scratch space instead,
                // which is one uniform access of the spill arena.
                const bool is_load = name.find("_load_") != std::string_view::npos;
                const bool is_scratch = name.rfind("s_scratch_", 0) == 0;
                const bool has_soffset =
                    smem->soffset.kind == Operand::Kind::Scalar && smem->soffset.code != 0x7Fu &&
                    smem->soffset.code != kOperandNull;
                if (is_scratch) {
                    dxil::V at = mod.I32(static_cast<uint32_t>(smem->offset));
                    if (smem->base.kind == Operand::Kind::Scalar &&
                        smem->base.code != kOperandNull) {
                        at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                         read_op(cur, inst, smem->base));
                    }
                    if (has_soffset) {
                        at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                         read_op(cur, inst, smem->soffset));
                    }
                    if (is_load) {
                        write_results(inst, scratch_load(inst, name, at));
                    } else if (smem->data.has_value()) {
                        const uint32_t count = static_cast<uint32_t>(smem->data->dwords);
                        std::vector<dxil::V> vals;
                        vals.reserve(count);
                        for (uint32_t k = 0; k < count; ++k) {
                            vals.push_back(read_op(cur, inst, Operand::Scalar(
                                static_cast<uint8_t>(smem->data->code + k), 1)));
                        }
                        scratch_store(name, at, vals);
                    }
                } else if (is_load && smem->data.has_value() && !inst.writes.empty()) {
                    // Stage F23: an `s_load_dword*` reads one of three things,
                    // and the program's own FSSM tables say which.  Over a
                    // descriptor table's base address it fetches a descriptor
                    // (which DXIL names as a handle, not as data); over a root
                    // CBV's address it reads the constant buffer; over a root
                    // SRV/UAV's address it reads that buffer through its
                    // handle.
                    const uint32_t descriptor_register = [&]() -> uint32_t {
                        for (const auto& [r, sv] : inst.writes) {
                            if (r.kind == Reg::Kind::S) return r.index;
                        }
                        return 0u;
                    }();
                    const DescriptorFetch* fetch =
                        metadata_driven ? resource_plan.FindFetch(descriptor_register) : nullptr;
                    // A use is a root SRV/UAV descriptor load only when the
                    // resolver found it over a root descriptor (and marked it
                    // buffered).  A plain image use at the same register code
                    // is not that: lowering the load as a raw buffer would put
                    // rawBufferLoad on a texture-declared handle, which dxil.dll
                    // refuses.
                    const auto root_buffer_use = [&](ResourceClass cls,
                                                     uint32_t reg) -> const DescriptorUse* {
                        if (!metadata_driven) return nullptr;
                        const DescriptorUse* use = resource_plan.FindUse(cls, reg);
                        return (use != nullptr && use->buffered) ? use : nullptr;
                    };
                    const DescriptorUse* root_srv =
                        root_buffer_use(ResourceClass::kSrv, smem->base.code);
                    const DescriptorUse* root_uav =
                        root_buffer_use(ResourceClass::kUav, smem->base.code);
                    // Issue #403: collect a run of up to four consecutive scalar
                    // `s_buffer_load_dword` reads over the same descriptor and
                    // scalar offset at contiguous byte offsets.  The run is
                    // lowered through wider constant-buffer or raw-buffer loads
                    // below; a single read keeps the old path unchanged.
                    size_t coalesce_run = 1;
                    if (fetch == nullptr && name == "s_buffer_load_dword" &&
                        smem->data.has_value() &&
                        smem->data->kind == Operand::Kind::Scalar &&
                        smem->data->dwords == 1u && inst.writes.size() == 1u &&
                        inst.writes[0].first.kind == Reg::Kind::S) {
                        const bool first_srv = root_srv != nullptr;
                        const bool first_uav = root_srv == nullptr && root_uav != nullptr;
                        const bool first_cbv = root_srv == nullptr && root_uav == nullptr;
                        for (size_t r = 1; r < 4u; ++r) {
                            if (inst_index + r >= block.insts.size()) break;
                            const IrInst& next = block.insts[inst_index + r];
                            const std::string_view next_name =
                                next.machine.name ? std::string_view(next.machine.name)
                                                  : std::string_view{};
                            if (next_name != "s_buffer_load_dword") break;
                            const auto* next_smem = std::get_if<SmemFields>(&next.fields);
                            if (next_smem == nullptr || !next_smem->data.has_value() ||
                                next_smem->data->kind != Operand::Kind::Scalar ||
                                next_smem->data->dwords != 1u || next.writes.size() != 1u ||
                                next.writes[0].first.kind != Reg::Kind::S) {
                                break;
                            }
                            if (next_smem->offset !=
                                smem->offset + static_cast<int32_t>(4u * r)) {
                                break;
                            }
                            if (!same_smem_source(inst, next, *smem, *next_smem)) break;
                            const DescriptorFetch* next_fetch =
                                metadata_driven
                                    ? resource_plan.FindFetch(next.writes[0].first.index)
                                    : nullptr;
                            if (next_fetch != nullptr) break;
                            const DescriptorUse* next_srv =
                                root_buffer_use(ResourceClass::kSrv, next_smem->base.code);
                            const DescriptorUse* next_uav =
                                root_buffer_use(ResourceClass::kUav, next_smem->base.code);
                            const bool next_srv_flag = next_srv != nullptr;
                            const bool next_uav_flag =
                                next_srv == nullptr && next_uav != nullptr;
                            const bool next_cbv_flag =
                                next_srv == nullptr && next_uav == nullptr;
                            if (next_cbv_flag != first_cbv || next_srv_flag != first_srv ||
                                next_uav_flag != first_uav) {
                                break;
                            }
                            ++coalesce_run;
                        }
                    }
                    if (fetch != nullptr) {
                        // The fetched dwords are the descriptor itself, so the
                        // registers they land in hold nothing a DXIL module
                        // reads as data; the access that uses the descriptor
                        // names its range.  A run-time index is computed here,
                        // where the fetch's scalar offset is still in hand.
                        if (fetch->dynamic_index && has_soffset) {
                            const dxil::V so = read_op(cur, inst, smem->soffset);
                            fetch_index_values[descriptor_register] = mod.EmitBin(
                                cur, dxil::Bin::UDiv, so, mod.I32(fetch->index_scale_bytes));
                        }
                        for (const auto& [r, sv] : inst.writes) {
                            val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                        }
                    } else if (root_srv != nullptr || root_uav != nullptr) {
                        const bool uav = root_srv == nullptr;
                        const ResourceBinding* meta = record_descriptor_binding(
                            uav ? 7u : 4u, 2u, uav ? 1u : 0u, smem->base.code);
                        const uint32_t stride = StructuredStride(meta);
                        const dxil::V h =
                            make_descriptor_handle(cur, uav ? 1u : 0u, smem->base.code);
                        // A wide raw-buffer load covers four consecutive dwords
                        // without wrapping; a run whose static addresses cross
                        // the 32-bit boundary, or one with a run-time offset,
                        // keeps its per-dword loads so every wrapped address is
                        // still computed on its own.
                        bool raw_coalesce = coalesce_run >= 2u && !has_soffset && stride == 0u;
                        if (raw_coalesce) {
                            const uint64_t last =
                                static_cast<uint64_t>(static_cast<uint32_t>(smem->offset)) +
                                4ull * static_cast<uint64_t>(coalesce_run - 1u);
                            if (last > 0xFFFFFFFFull) raw_coalesce = false;
                        }
                        if (raw_coalesce) {
                            const uint32_t addr = static_cast<uint32_t>(smem->offset);
                            const dxil::V index = mod.I32(addr);
                            const dxil::V element_offset = mod.Undef(i32_t);
                            const uint8_t mask =
                                static_cast<uint8_t>((1u << coalesce_run) - 1u);
                            const dxil::V r = mod.EmitCall(
                                cur, ensure_raw_buf_load(),
                                {mod.I32(139), h, index, element_offset, mod.I8(mask),
                                 mod.I32(4)});
                            for (size_t k = 0; k < coalesce_run; ++k) {
                                const IrInst& item = block.insts[inst_index + k];
                                val_map[item.writes[0].second] =
                                    mod.EmitExtract(cur, r, static_cast<uint32_t>(k));
                            }
                            coalesced_buffer_loads += static_cast<uint32_t>(coalesce_run);
                            coalesced_buffer_load_ops += 1u;
                            inst_index += coalesce_run - 1u;
                        } else {
                            dxil::V at = mod.I32(static_cast<uint32_t>(smem->offset));
                            if (has_soffset) {
                                at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                                 read_op(cur, inst, smem->soffset));
                            }
                            const uint32_t count = static_cast<uint32_t>(inst.writes.size());
                            write_results(inst, load_raw_dwords(cur, h, at, count, stride));
                        }
                    } else {
                        record_descriptor_binding(2u, 13u, 2u, smem->base.code);  // CBV
                        const dxil::V h = make_descriptor_handle(cur, 2u, smem->base.code);
                        const uint32_t count = static_cast<uint32_t>(inst.writes.size());
                        if (coalesce_run >= 2u) {
                            const dxil::V base = mod.I32(static_cast<uint32_t>(smem->offset));
                            if (!has_soffset) {
                                // Each byte address is computed with 32-bit
                                // wrapping; the distinct 16-byte rows the run
                                // touches are loaded once each, up to four
                                // dwords from one row.
                                std::vector<std::pair<uint32_t, dxil::V>> rows;
                                for (size_t k = 0; k < coalesce_run; ++k) {
                                    const IrInst& item = block.insts[inst_index + k];
                                    const uint32_t addr =
                                        static_cast<uint32_t>(smem->offset) +
                                        static_cast<uint32_t>(4u * k);
                                    const uint32_t row = addr >> 4;
                                    dxil::V ret{};
                                    bool found = false;
                                    for (const auto& entry : rows) {
                                        if (entry.first == row) {
                                            ret = entry.second;
                                            found = true;
                                            break;
                                        }
                                    }
                                    if (!found) {
                                        ret = mod.EmitCall(cur, ensure_cbuf_load(),
                                                           {mod.I32(59), h, mod.I32(row)});
                                        rows.emplace_back(row, ret);
                                    }
                                    const uint32_t comp = (addr >> 2) & 3u;
                                    val_map[item.writes[0].second] =
                                        mod.EmitExtract(cur, ret, comp);
                                }
                                coalesced_buffer_load_ops +=
                                    static_cast<uint32_t>(rows.size());
                            } else {
                                // A run-time base address can sit anywhere in
                                // the 32-bit space.  The first row is the
                                // address over sixteen and the second is the
                                // next row with the 28-bit row index wrapping
                                // like the byte address does, so a run that
                                // crosses 0xFFFFFFFF still reads the wrapped
                                // row instead of one past the end.
                                const dxil::V so = read_op(cur, inst, smem->soffset);
                                const dxil::V at0 =
                                    mod.EmitBin(cur, dxil::Bin::Add, base, so);
                                const dxil::V row0 =
                                    mod.EmitBin(cur, dxil::Bin::LShr, at0, mod.I32(4));
                                const dxil::V row1 = mod.EmitBin(
                                    cur, dxil::Bin::And,
                                    mod.EmitBin(cur, dxil::Bin::Add, row0, mod.I32(1)),
                                    mod.I32(0x0FFFFFFFu));
                                const dxil::V r0 = mod.EmitCall(
                                    cur, ensure_cbuf_load(),
                                    {mod.I32(59), h, row0});
                                const dxil::V r1 = mod.EmitCall(
                                    cur, ensure_cbuf_load(),
                                    {mod.I32(59), h, row1});
                                const dxil::V comp0 = mod.EmitBin(
                                    cur, dxil::Bin::And,
                                    mod.EmitBin(cur, dxil::Bin::LShr, at0, mod.I32(2)),
                                    mod.I32(3));
                                for (size_t k = 0; k < coalesce_run; ++k) {
                                    const IrInst& item = block.insts[inst_index + k];
                                    const dxil::V index = mod.EmitBin(
                                        cur, dxil::Bin::Add, comp0, mod.I32(static_cast<uint32_t>(k)));
                                    const dxil::V comp = mod.EmitBin(
                                        cur, dxil::Bin::And, index, mod.I32(3));
                                    const dxil::V next_row = mod.EmitCmp(
                                        cur, dxil::pred::kUgeI, index, mod.I32(4));
                                    const dxil::V x0 =
                                        select_cbuf_component(cur, r0, comp);
                                    const dxil::V x1 =
                                        select_cbuf_component(cur, r1, comp);
                                    val_map[item.writes[0].second] =
                                        mod.EmitSelect(cur, next_row, x1, x0);
                                }
                                coalesced_buffer_load_ops += 2u;
                            }
                            coalesced_buffer_loads += static_cast<uint32_t>(coalesce_run);
                            inst_index += coalesce_run - 1u;
                        } else if (!has_soffset) {
                            const uint32_t base_off = static_cast<uint32_t>(smem->offset);
                            for (uint32_t k = 0; k < count; ++k) {
                                val_map[inst.writes[k].second] =
                                    cbuffer_dword_at(cur, h, base_off + 4u * k);
                            }
                        } else {
                            const dxil::V so = read_op(cur, inst, smem->soffset);
                            const dxil::V at = mod.EmitBin(
                                cur, dxil::Bin::Add, mod.I32(static_cast<uint32_t>(smem->offset)), so);
                            for (uint32_t k = 0; k < count; ++k) {
                                dxil::V a = at;
                                if (k != 0u) a = mod.EmitBin(cur, dxil::Bin::Add, at, mod.I32(4u * k));
                                val_map[inst.writes[k].second] = cbuffer_dword_v(cur, h, a);
                            }
                        }
                    }
                } else {
                    record_unsupported(name);
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* vintrp = std::get_if<VintrpFields>(&inst.fields)) {
                // Pixel-shader interpolation: the rasterizer interpolates the
                // input the attribute names and `dx.op.loadInput` reads it at
                // the pixel, so each half reads the attribute itself.  A
                // `v_interp_mov_f32` takes the provoking vertex's value, which
                // is a constant-interpolated input; the barycentric operands
                // the console passes in are the console's own bookkeeping.
                if (program.stage == HwStage::Ps && vintrp->attr.kind == Operand::Kind::Attr) {
                    const uint32_t attr = vintrp->attr.code;
                    const uint32_t id = input_element(
                        attr, name == "v_interp_mov_f32" ? 1u : 2u);
                    dxil::V val = mod.EmitCall(
                        cur, ensure_load_input(),
                        {mod.I32(4), mod.I32(id), mod.I32(0), mod.I8(vintrp->attr.chan),
                         mod.Undef(i32_t)});
                    // The 16-bit forms take the same interpolated attribute and
                    // write one half of the destination dword, keeping the other
                    // (`v_interp_p1ll_f16`, `v_interp_p1lv_f16`,
                    // `v_interp_p2_f16`), with the attribute's `high` bit naming
                    // the half.
                    if (name == "v_interp_p1ll_f16" || name == "v_interp_p1lv_f16" ||
                        name == "v_interp_p2_f16") {
                        const dxil::V bits = mod.EmitBin(
                            cur, dxil::Bin::And, to_f16(val), mod.I32(0xFFFFu));
                        const dxil::V old = read_op(cur, inst,
                                                   inst.writes.empty()
                                                       ? Operand::Vector(0u, 1)
                                                       : Operand::Vector(
                                                             static_cast<uint8_t>(
                                                                 inst.writes[0].first.index),
                                                             1));
                        const dxil::V placed = vintrp->attr.high
                                                   ? mod.EmitBin(cur, dxil::Bin::Shl, bits,
                                                                 mod.I32(16))
                                                   : bits;
                        const dxil::V keep = mod.I32(vintrp->attr.high ? 0x0000FFFFu
                                                                       : 0xFFFF0000u);
                        val = mod.EmitBin(cur, dxil::Bin::Or, placed,
                                          mod.EmitBin(cur, dxil::Bin::And, old, keep));
                    }
                    assign_first_write(inst, reg_bits(val));
                } else {
                    record_unsupported(name);
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* buf = std::get_if<BufferFields>(&inst.fields)) {
                // The byte the access is at: the constant offset, the scalar
                // offset register, the offset VGPR and the index.
                const auto byte_offset = [&]() -> dxil::V {
                    dxil::V at = mod.I32(buf->offset);
                    if (buf->soffset.kind == Operand::Kind::Scalar &&
                        buf->soffset.code != kOperandNull) {
                        at = mod.EmitBin(cur, dxil::Bin::Add, at, read_op(cur, inst, buf->soffset));
                    }
                    if (buf->addr.kind == Operand::Kind::Vector) {
                        // The address register(s): with both index and offset
                        // enabled the index is VGPR[vaddr] and the byte offset
                        // VGPR[vaddr+1]; with only one of the two enabled it is
                        // the single VGPR[vaddr] (a byte offset for offen, an
                        // element index for idxen).
                        if (buf->offen && buf->idxen && buf->addr.dwords >= 2u) {
                            at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                             read_vgpr_at(cur, inst, buf->addr, 1));
                        } else if (buf->offen && !buf->idxen) {
                            at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                             read_vgpr_at(cur, inst, buf->addr, 0));
                        }
                        if (buf->idxen) {
                            at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                             read_vgpr_at(cur, inst, buf->addr, 0));
                        }
                    }
                    return at;
                };
                // A vertex program's load through a descriptor the record's
                // own layout does not account for is its vertex fetch: the
                // console hands the streams to the program outside the root
                // signature, so the load reads an input the host input
                // layout names instead of a binding any signature holds.
                const bool vertex_input = [&]() -> bool {
                    if (program.stage != HwStage::Vs || !buf->idxen ||
                        !buf->data.has_value() || !metadata_driven) {
                        return false;
                    }
                    const DescriptorFetch* f = resource_plan.FindFetch(buf->rsrc.code);
                    return f != nullptr && f->vertex_stream;
                }();
                const bool is_atomic = name.starts_with("buffer_atomic_");
                const bool is_store = name.find("_store_") != std::string_view::npos;
                if ((is_atomic || is_store) && !buf->data.has_value()) {
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = mod.I32(0);
                    }
                } else if (is_atomic) {
                    const std::string_view op =
                        name.substr(std::string_view("buffer_atomic_").size());
                    uint32_t code = 0;
                    const bool cmpswap = op.starts_with("cmpswap");
                    if (!cmpswap && !AtomicBinOpCode(op, code)) {
                        for (const auto& [r, sv] : inst.writes) {
                            val_map[sv] = mod.I32(0);
                        }
                    } else {
                        record_descriptor_binding(7u, 11u, 1u, buf->rsrc.code);  // UAV
                        const dxil::V h = make_descriptor_handle(cur, 1, buf->rsrc.code);
                        const dxil::V at = byte_offset();
                        const dxil::V undef_i = mod.Undef(i32_t);
                        if (cmpswap) {
                            // The data is the comparand and the new value.
                            // The atomic's data operands may be held as f32;
                            // read their bits so the atomic call's i32
                            // parameters name the same register bytes.
                            const dxil::V comparand = reg_bits(read_vgpr_at(cur, inst, *buf->data, 0));
                            const dxil::V value = reg_bits(read_vgpr_at(cur, inst, *buf->data, 1));
                            const dxil::V old = mod.EmitCall(
                                cur, ensure_atomic_cmpxchg(),
                                {mod.I32(79), h, at, undef_i, undef_i, comparand, value});
                            write_results(inst, {old});
                        } else {
                            // The atomic's data operand may be held as f32;
                            // read its bits so the atomic call's i32 parameter
                            // names the same register bytes.
                            dxil::V value = reg_bits(read_vgpr_at(cur, inst, *buf->data, 0));
                            if (op == "sub" || op == "csub") {
                                // DXIL has no subtraction: the two's
                                // complement of the operand is added.
                                value = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(0), value);
                            } else if (op == "inc") {
                                value = mod.EmitBin(cur, dxil::Bin::Add, value, mod.I32(1));
                            } else if (op == "dec") {
                                value = mod.EmitBin(cur, dxil::Bin::Sub, value, mod.I32(1));
                            }
                            const dxil::V old = mod.EmitCall(
                                cur, ensure_atomic_binop(),
                                {mod.I32(78), h, mod.I32(code), at, undef_i, undef_i, value});
                            write_results(inst, {old});
                        }
                    }
                } else if (is_store) {
                    const ResourceBinding* meta =
                        record_descriptor_binding(7u, 11u, 1u, buf->rsrc.code);  // UAV
                    const uint32_t stride = StructuredStride(meta);
                    const dxil::V h = make_descriptor_handle(cur, 1, buf->rsrc.code);
                    const dxil::V at = byte_offset();
                    // A raw store writes up to four dwords; the mask says how
                    // many bytes of the access are written.
                    uint32_t count = 1;
                    uint32_t align = 4;
                    uint8_t mask = 0xF;
                    std::vector<dxil::V> vals;
                    if (name.find("_format_") != std::string_view::npos) {
                        const uint8_t format = buf->format.value_or(0);
                        const auto info = LookupBufferFormat(format);
                        if (!info) {
                            return Status::Error(
                                StatusCode::ShaderError,
                                "the buffer format of " + std::string(name) + " is unknown");
                        }
                        uint32_t want = 1;
                        if (name.ends_with("_xy")) want = 2;
                        else if (name.ends_with("_xyz")) want = 3;
                        else if (name.ends_with("_xyzw")) want = 4;
                        const uint32_t channels = std::min(want, info->channels);
                        vals = format_store(cur, inst, *buf->data, *info, channels);
                        uint32_t bits = 0;
                        for (uint32_t i = 0; i < channels; ++i) bits += info->bits[i];
                        const uint32_t bytes = (bits + 7u) / 8u;
                        mask = static_cast<uint8_t>((1u << bytes) - 1u);
                        if (!store_mask_bytes(mask).has_value()) {
                            // A 24- or 64-bit format names a mask with no width
                            // here; writing a prefix of it would be a silent
                            // wrong store.
                            return Status::Error(
                                StatusCode::UnsupportedFormat,
                                "a buffer store writes a byte mask this lifter has no width for (" +
                                    std::string(name) + ")");
                        }
                    } else if (name.find("d16") != std::string_view::npos) {
                        // `store_{byte,short}_d16_hi`: the high half of the
                        // source register, truncated to the store's width.
                        const bool is_short = name.find("short") != std::string_view::npos;
                        const bool high = name.find("_d16_hi") != std::string_view::npos;
                        align = is_short ? 2u : 1u;
                        mask = is_short ? 0x3u : 0x1u;
                        vals.push_back(d16_store_value(
                            reg_bits(read_vgpr_at(cur, inst, *buf->data, 0)), is_short, high));
                    } else if (name.find("_byte") != std::string_view::npos) {
                        align = 1;
                        mask = 0x1;
                        vals.push_back(reg_bits(read_vgpr_at(cur, inst, *buf->data, 0)));
                    } else if (name.find("_short") != std::string_view::npos) {
                        align = 2;
                        mask = 0x3;
                        vals.push_back(reg_bits(read_vgpr_at(cur, inst, *buf->data, 0)));
                    } else {
                        if (name.find("dwordx2") != std::string_view::npos) count = 2;
                        else if (name.find("dwordx3") != std::string_view::npos) count = 3;
                        else if (name.find("dwordx4") != std::string_view::npos) count = 4;
                        // Each dword of a multi-dword store is its own raw
                        // store instruction of one component; the mask stays
                        // the four-byte width so the loop writes each dword in
                        // full rather than splicing a byte of it.
                        for (uint32_t k = 0; k < count; ++k) {
                            // The stored dword may be held as an f32; read its
                            // bits so the raw store names the i32 parameter
                            // dxil.dll expects.
                            vals.push_back(reg_bits(read_vgpr_at(cur, inst, *buf->data, k)));
                        }
                    }
                    for (uint32_t k = 0; k < count; ++k) {
                        const dxil::V where = (k == 0u)
                                                  ? at
                                                  : mod.EmitBin(cur, dxil::Bin::Add, at, mod.I32(4u * k));
                        if (*store_mask_bytes(mask) >= 4u) {
                            store_raw_dword(cur, h, where, vals[k], align, stride);
                        } else {
                            // The width names the bytes the access writes: a
                            // short's two bytes or a byte's one.
                            store_raw_narrow(cur, h, where, vals[k],
                                             *store_mask_bytes(mask), align, stride);
                        }
                    }
                } else if (vertex_input) {
                    if (buf->soffset.kind == Operand::Kind::Scalar &&
                        buf->soffset.code != kOperandNull) {
                        return Status::Error(
                            StatusCode::ShaderError,
                            "a vertex input at a run-time byte offset names no element "
                            "the record's input signature states");
                    }
                    const rdna2::CacheInputElement* element = nullptr;
                    for (const rdna2::CacheInputElement& in : program.inputs) {
                        if (in.offset == buf->offset) {
                            element = &in;
                            break;
                        }
                    }
                    if (element == nullptr) {
                        return Status::Error(
                            StatusCode::ShaderError,
                            "a vertex input reads a byte offset the record's input "
                            "signature does not name");
                    }
                    const uint32_t id = vertex_input_element(*element);
                    uint32_t count = 1;
                    if (name.find("dwordx2") != std::string_view::npos) count = 2;
                    else if (name.find("dwordx3") != std::string_view::npos) count = 3;
                    else if (name.find("dwordx4") != std::string_view::npos) count = 4;
                    else if (name.find("_format_") != std::string_view::npos) {
                        if (name.ends_with("_xy")) count = 2;
                        else if (name.ends_with("_xyz")) count = 3;
                        else if (name.ends_with("_xyzw")) count = 4;
                    }
                    // The vertex index the read names is left undefined, the
                    // way a pixel program's interpolated reads are: the module
                    // names the element and the component, and the vertex the
                    // stream serves is the draw's own business (issue #274).
                    const dxil::V vid = mod.Undef(i32_t);
                    std::vector<dxil::V> vals;
                    vals.reserve(count);
                    for (uint32_t k = 0; k < count; ++k) {
                        vals.push_back(as_i32(mod.EmitCall(
                            cur, ensure_load_input(),
                            {mod.I32(4), mod.I32(id), mod.I32(0), mod.I8(static_cast<uint8_t>(k)),
                             vid})));
                    }
                    write_results(inst, vals);
                } else if (buf->data.has_value()) {
                    const ResourceBinding* meta =
                        record_descriptor_binding(4u, 11u, 0u, buf->rsrc.code);  // SRV
                    const uint32_t stride = StructuredStride(meta);
                    const dxil::V h = make_descriptor_handle(cur, 0, buf->rsrc.code);
                    const dxil::V at = byte_offset();
                    std::vector<dxil::V> vals;
                    if (name.find("_format_") != std::string_view::npos) {
                        const uint8_t format = buf->format.value_or(0);
                        uint32_t want = 1;
                        if (name.ends_with("_xy")) want = 2;
                        else if (name.ends_with("_xyz")) want = 3;
                        else if (name.ends_with("_xyzw")) want = 4;
                        vals = format_load(cur, h, at, format, want);
                    } else {
                        uint32_t count = 1;
                        if (name.find("dwordx2") != std::string_view::npos) count = 2;
                        else if (name.find("dwordx3") != std::string_view::npos) count = 3;
                        else if (name.find("dwordx4") != std::string_view::npos) count = 4;
                        const std::vector<dxil::V> words =
                            load_raw_dwords(cur, h, at, count, stride);
                        if (name.find("d16") != std::string_view::npos) {
                            // A 16-bit-packed load reads a byte or a short at
                            // the byte address and merges it into the half of
                            // the destination the suffix names, keeping the
                            // other half the register already held.
                            const bool is_short = name.find("short") != std::string_view::npos;
                            const bool high = name.find("_d16_hi") != std::string_view::npos;
                            const bool is_sbyte =
                                name.find("_sbyte") != std::string_view::npos;
                            const dxil::V field =
                                d16_load_field(words[0], at, is_short, is_sbyte);
                            const dxil::V old = inst.writes.empty()
                                                    ? mod.I32(0)
                                                    : get_val(inst.writes[0].second, i32_t);
                            vals.push_back(d16_merge(old, field, high));
                        } else if (name.find("_ubyte") != std::string_view::npos) {
                            // The byte in the dword that holds it.
                            const dxil::V byte = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, byte, mod.I32(3u));
                            vals.push_back(mod.EmitBin(cur, dxil::Bin::LShr, words[0], sh));
                        } else if (name.find("_sbyte") != std::string_view::npos) {
                            const dxil::V byte = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, byte, mod.I32(3u));
                            const dxil::V x = mod.EmitBin(cur, dxil::Bin::LShr, words[0], sh);
                            const dxil::V k = mod.I32(24);
                            const dxil::V t = mod.EmitBin(cur, dxil::Bin::Shl, x, k);
                            vals.push_back(mod.EmitBin(cur, dxil::Bin::AShr, t, k));
                        } else if (name.find("_ushort") != std::string_view::npos) {
                            const dxil::V half = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, half, mod.I32(3u));
                            const dxil::V t = mod.EmitBin(cur, dxil::Bin::LShr, words[0], sh);
                            vals.push_back(mod.EmitBin(cur, dxil::Bin::And, t, mod.I32(0xFFFFu)));
                        } else if (name.find("_sshort") != std::string_view::npos) {
                            const dxil::V half = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, half, mod.I32(3u));
                            const dxil::V t = mod.EmitBin(cur, dxil::Bin::LShr, words[0], sh);
                            const dxil::V m = mod.EmitBin(cur, dxil::Bin::And, t, mod.I32(0xFFFFu));
                            const dxil::V k = mod.I32(16);
                            const dxil::V s = mod.EmitBin(cur, dxil::Bin::Shl, m, k);
                            vals.push_back(mod.EmitBin(cur, dxil::Bin::AShr, s, k));
                        } else {
                            vals = words;
                        }
                    }
                    write_results(inst, vals);
                }
            } else if (const auto* img = std::get_if<ImageFields>(&inst.fields)) {
                // Issue #417 named the multi-element image forms as gaps because
                // the lowering modelled one texel per image instruction.  Issue
                // #459 lifted the packed-channel `_pck2`/`_pck4` loads and stores
                // and the half-precision gathers below, and issue #630 lifts the
                // un-packed `_by2`/`_by4` load and store forms: every one of them
                // reads or writes `MimgElementCount` horizontal elements at
                // consecutive coordinates, each element carrying the DMASK-
                // selected channels at the slots `MimgElementSlot` names.
                if (name == "image_bvh_intersect_ray" || name == "image_bvh64_intersect_ray") {
                    const auto site_it = ray_query_site_results.find({b, inst_index});
                    if (options.ray_query_site_gate &&
                        site_it != ray_query_site_results.end() &&
                        site_it->second.first != RtTraversalRefusal::kNone) {
                        ++ray_query_site_refusals;
                        if (ray_query_site_refusal_reason.empty()) {
                            ray_query_site_refusal_reason = site_it->second.second;
                        }
                        std::vector<dxil::V> zeros(inst.writes.size(), mod.I32(0));
                        write_results(inst, zeros);
                    } else {
                    // Stage F26: the console's BVH traversal, lowered onto DXIL's
                    // inline ray query.
                    //
                    // On the console this instruction steps a traversal the
                    // program drives itself: the shader calls it inside a loop,
                    // one candidate per iteration, and reads the hit it reported
                    // back out of the destination registers.  DXIL owns that
                    // traversal instead, so the loop around the instruction is
                    // replaced by the intrinsic's own candidate loop - one
                    // `dx.op.allocateRayQuery`, one
                    // `dx.op.rayQuery_TraceRayInline` for the ray, then
                    // `dx.op.rayQuery_Proceed.i1` for the next candidate and
                    // `dx.op.rayQuery_CommitNonOpaqueTriangleHit` for the one the
                    // program keeps - and the committed state is read once the
                    // traversal has drained.
                    //
                    // A console loop left around the instruction sees the
                    // committed, terminal status of a traversal DXIL already
                    // finished, so it takes the one iteration its condition
                    // describes instead of stepping candidates.  How many of
                    // these instructions the program iterated is counted in
                    // `LiftReport::ray_query_console_loops`, so a caller can see
                    // the console shape the lift replaced.
                    auto f32_const = [&](float f) -> dxil::V {
                        uint32_t bits = 0;
                        std::memcpy(&bits, &f, 4);
                        return mod.F32Bits(bits);
                    };
                    auto addr_f32 = [&](size_t idx, float fallback) -> dxil::V {
                        if (idx < img->addr.size()) {
                            return mod.EmitCast(cur, dxil::Cast::Bitcast,
                                                read_op(cur, inst, img->addr[idx]), f32_t);
                        }
                        return f32_const(fallback);
                    };
                    const dxil::V ox = addr_f32(1, 0.0f);
                    const dxil::V oy = addr_f32(2, 0.0f);
                    const dxil::V oz = addr_f32(3, 0.0f);
                    const dxil::V tmax = addr_f32(4, 1e6f);
                    const dxil::V dx = addr_f32(5, 0.0f);
                    const dxil::V dy = addr_f32(6, 0.0f);
                    const dxil::V dz = addr_f32(7, 1.0f);
                    if (software_ray_nodes) {
                        // Issue #1008: software-lowered RayNodes fallback.  The
                        // TLAS descriptor is read as a raw buffer: a 32-byte
                        // header whose first dword is the node count, then
                        // fixed 96-byte box/triangle nodes.  A null or empty
                        // TLAS reads a zero count and the walk sanitizes to no
                        // iterations, reporting COMMITTED_NOTHING.  Every node
                        // read is a pure rawBufferLoad.i32 with box and
                        // triangle intersection arithmetic; no ray query
                        // intrinsic is emitted.
                        const ResolvedBinding resolved =
                            resolve_binding(0u, img->rsrc.code);
                        record_binding(4u, 11u, bound_slot(resolved, img->rsrc.code),
                                       resolved.meta);
                        const dxil::V tlas_h =
                            make_descriptor_handle(cur, 0u, img->rsrc.code);
                        auto raw_word = [&](size_t blk, dxil::V off) -> dxil::V {
                            const std::vector<dxil::V> words =
                                load_raw_dwords(blk, tlas_h, off, 1u, 0u);
                            return words[0];
                        };
                        const dxil::V header_count = raw_word(cur, mod.I32(0));
                        const dxil::V past_max = mod.EmitCmp(
                            cur, dxil::pred::kUgtI, header_count,
                            mod.I32(blackwall::gpu::RayNodes::kMaxNodes));
                        const dxil::V node_count =
                            mod.EmitSelect(cur, past_max, mod.I32(0), header_count);
                        const dxil::V zero_f = f32_const(0.0f);
                        const dxil::V one_f = f32_const(1.0f);
                        const dxil::V eps_f = f32_const(1e-8f);
                        const dxil::V tiny_f = f32_const(1e-20f);
                        const dxil::V t_min_f = f32_const(0.001f);
                        const size_t pre = cur;
                        const size_t loop_b = mod.NewBlock();
                        const size_t exit_b = mod.NewBlock();
                        // Issue #1059: an empty or null TLAS sanitizes to a zero
                        // node count and bypasses the walk entirely, so
                        // iteration 0 never reads node memory past the 32-byte
                        // header.
                        const dxil::V empty_tlas = mod.EmitCmp(
                            pre, dxil::pred::kEq, node_count, mod.I32(0));
                        mod.Terminate(pre, dxil::Term::CondBr(empty_tlas, exit_b, loop_b));
                        const dxil::V index_phi = mod.EmitPhi(loop_b, i32_t);
                        const dxil::V best_phi = mod.EmitPhi(loop_b, f32_t);
                        const dxil::V status_phi = mod.EmitPhi(loop_b, i32_t);
                        const dxil::V bary_u_phi = mod.EmitPhi(loop_b, f32_t);
                        const dxil::V bary_v_phi = mod.EmitPhi(loop_b, f32_t);
                        auto f32_of = [&](dxil::V bits) -> dxil::V {
                            return mod.EmitCast(loop_b, dxil::Cast::Bitcast, bits, f32_t);
                        };
                        auto bit_of = [&](dxil::V value) -> dxil::V {
                            return mod.EmitCast(loop_b, dxil::Cast::Bitcast, value, i32_t);
                        };
                        auto fmin = [&](dxil::V a, dxil::V b) -> dxil::V {
                            return mod.EmitSelect(
                                loop_b,
                                mod.EmitCmp(loop_b, dxil::pred::kOlt, a, b), a, b);
                        };
                        auto fmax = [&](dxil::V a, dxil::V b) -> dxil::V {
                            return mod.EmitSelect(
                                loop_b,
                                mod.EmitCmp(loop_b, dxil::pred::kOgt, a, b), a, b);
                        };
                        auto fsub = [&](dxil::V a, dxil::V b) -> dxil::V {
                            return mod.EmitBin(loop_b, dxil::Bin::Sub, a, b);
                        };
                        auto fadd = [&](dxil::V a, dxil::V b) -> dxil::V {
                            return mod.EmitBin(loop_b, dxil::Bin::Add, a, b);
                        };
                        auto fmul = [&](dxil::V a, dxil::V b) -> dxil::V {
                            return mod.EmitBin(loop_b, dxil::Bin::Mul, a, b);
                        };
                        auto fdiv = [&](dxil::V a, dxil::V b) -> dxil::V {
                            return mod.EmitBin(loop_b, dxil::Bin::SDiv, a, b);
                        };
                        auto abs_f = [&](dxil::V a) -> dxil::V {
                            const dxil::V bits = mod.EmitBin(
                                loop_b, dxil::Bin::And, bit_of(a), mod.I32(0x7FFFFFFFu));
                            return f32_of(bits);
                        };
                        const dxil::V base = mod.EmitBin(
                            loop_b, dxil::Bin::Add, mod.I32(blackwall::gpu::RayNodes::kHeaderBytes),
                            mod.EmitBin(loop_b, dxil::Bin::Mul, index_phi,
                                        mod.I32(blackwall::gpu::RayNodes::kNodeStrideBytes)));
                        auto node_word = [&](uint32_t byte_off) -> dxil::V {
                            const dxil::V at = mod.EmitBin(loop_b, dxil::Bin::Add, base,
                                                           mod.I32(byte_off));
                            return raw_word(loop_b, at);
                        };
                        dxil::V tmin = t_min_f;
                        dxil::V tmax_local = best_phi;
                        const std::array<dxil::V, 3> origin = {ox, oy, oz};
                        const std::array<dxil::V, 3> dir = {dx, dy, dz};
                        for (uint32_t axis = 0; axis < 3u; ++axis) {
                            const dxil::V bmin = f32_of(node_word(4u * axis));
                            const dxil::V bmax = f32_of(node_word(12u + 4u * axis));
                            dxil::V d = dir[axis];
                            const dxil::V near_zero =
                                mod.EmitCmp(loop_b, dxil::pred::kOlt, abs_f(d), eps_f);
                            const dxil::V negative = mod.EmitCmp(
                                loop_b, dxil::pred::kOlt, d, zero_f);
                            const dxil::V signed_tiny = mod.EmitSelect(
                                loop_b, negative,
                                mod.EmitBin(loop_b, dxil::Bin::Sub, zero_f, tiny_f), tiny_f);
                            d = mod.EmitSelect(loop_b, near_zero, signed_tiny, d);
                            const dxil::V t0 = fdiv(fsub(bmin, origin[axis]), d);
                            const dxil::V t1 = fdiv(fsub(bmax, origin[axis]), d);
                            const dxil::V swap =
                                mod.EmitCmp(loop_b, dxil::pred::kOgt, t0, t1);
                            const dxil::V lo = mod.EmitSelect(loop_b, swap, t1, t0);
                            const dxil::V hi = mod.EmitSelect(loop_b, swap, t0, t1);
                            tmin = fmax(tmin, lo);
                            tmax_local = fmin(tmax_local, hi);
                        }
                        const dxil::V box_hit = mod.EmitBin(
                            loop_b, dxil::Bin::And,
                            mod.EmitCmp(loop_b, dxil::pred::kOge, tmax_local, tmin),
                            mod.EmitCmp(loop_b, dxil::pred::kOge, tmax_local, zero_f));
                        const dxil::V kind = node_word(blackwall::gpu::RayNodes::kKindWordOffset);
                        const dxil::V is_triangle = mod.EmitCmp(
                            loop_b, dxil::pred::kEq, kind, mod.I32(1));
                        auto tri_word = [&](uint32_t k) -> dxil::V {
                            return f32_of(node_word(blackwall::gpu::RayNodes::kTriangleWordOffset +
                                                    4u * k));
                        };
                        const std::array<dxil::V, 3> v0 = {tri_word(0u), tri_word(1u),
                                                          tri_word(2u)};
                        const std::array<dxil::V, 3> v1 = {tri_word(3u), tri_word(4u),
                                                          tri_word(5u)};
                        const std::array<dxil::V, 3> v2 = {tri_word(6u), tri_word(7u),
                                                          tri_word(8u)};
                        auto cross = [&](const std::array<dxil::V, 3>& a,
                                         const std::array<dxil::V, 3>& b) {
                            return std::array<dxil::V, 3>{
                                fsub(fmul(a[1], b[2]), fmul(a[2], b[1])),
                                fsub(fmul(a[2], b[0]), fmul(a[0], b[2])),
                                fsub(fmul(a[0], b[1]), fmul(a[1], b[0])),
                            };
                        };
                        auto dot = [&](const std::array<dxil::V, 3>& a,
                                       const std::array<dxil::V, 3>& b) {
                            return fadd(fadd(fmul(a[0], b[0]), fmul(a[1], b[1])),
                                        fmul(a[2], b[2]));
                        };
                        const std::array<dxil::V, 3> e1 = {
                            fsub(v1[0], v0[0]), fsub(v1[1], v0[1]), fsub(v1[2], v0[2])};
                        const std::array<dxil::V, 3> e2 = {
                            fsub(v2[0], v0[0]), fsub(v2[1], v0[1]), fsub(v2[2], v0[2])};
                        const std::array<dxil::V, 3> pvec = cross(dir, e2);
                        const dxil::V det = dot(e1, pvec);
                        const dxil::V nonparallel = mod.EmitCmp(
                            loop_b, dxil::pred::kOgt, abs_f(det), eps_f);
                        const dxil::V det_safe =
                            mod.EmitSelect(loop_b, nonparallel, det, one_f);
                        const dxil::V inv_det = fdiv(one_f, det_safe);
                        const std::array<dxil::V, 3> tvec = {
                            fsub(origin[0], v0[0]), fsub(origin[1], v0[1]),
                            fsub(origin[2], v0[2])};
                        const dxil::V u = fmul(dot(tvec, pvec), inv_det);
                        const dxil::V u_ok = mod.EmitBin(
                            loop_b, dxil::Bin::And,
                            mod.EmitCmp(loop_b, dxil::pred::kOge, u, zero_f),
                            mod.EmitCmp(loop_b, dxil::pred::kOle, u, one_f));
                        const std::array<dxil::V, 3> qvec = cross(tvec, e1);
                        const dxil::V v = fmul(dot(dir, qvec), inv_det);
                        const dxil::V uv_ok = mod.EmitBin(
                            loop_b, dxil::Bin::And,
                            mod.EmitCmp(loop_b, dxil::pred::kOge, v, zero_f),
                            mod.EmitCmp(loop_b, dxil::pred::kOle, fadd(u, v), one_f));
                        const dxil::V t = fmul(dot(e2, qvec), inv_det);
                        const dxil::V t_ok = mod.EmitBin(
                            loop_b, dxil::Bin::And,
                            mod.EmitCmp(loop_b, dxil::pred::kOge, t, t_min_f),
                            mod.EmitCmp(loop_b, dxil::pred::kOlt, t, best_phi));
                        dxil::V hit = mod.EmitBin(loop_b, dxil::Bin::And, box_hit,
                                                  is_triangle);
                        hit = mod.EmitBin(loop_b, dxil::Bin::And, hit, nonparallel);
                        hit = mod.EmitBin(loop_b, dxil::Bin::And, hit, u_ok);
                        hit = mod.EmitBin(loop_b, dxil::Bin::And, hit, uv_ok);
                        hit = mod.EmitBin(loop_b, dxil::Bin::And, hit, t_ok);
                        const dxil::V next_status = mod.EmitSelect(
                            loop_b, hit, mod.I32(1), status_phi);
                        const dxil::V next_best =
                            mod.EmitSelect(loop_b, hit, t, best_phi);
                        const dxil::V next_u =
                            mod.EmitSelect(loop_b, hit, u, bary_u_phi);
                        const dxil::V next_v =
                            mod.EmitSelect(loop_b, hit, v, bary_v_phi);
                        const dxil::V next_index =
                            mod.EmitBin(loop_b, dxil::Bin::Add, index_phi, mod.I32(1));
                        const dxil::V done = mod.EmitCmp(
                            loop_b, dxil::pred::kUgeI, next_index, node_count);
                        mod.SetPhi(index_phi, {{mod.I32(0), pre}, {next_index, loop_b}});
                        mod.SetPhi(best_phi, {{tmax, pre}, {next_best, loop_b}});
                        mod.SetPhi(status_phi, {{mod.I32(0), pre}, {next_status, loop_b}});
                        mod.SetPhi(bary_u_phi, {{zero_f, pre}, {next_u, loop_b}});
                        mod.SetPhi(bary_v_phi, {{zero_f, pre}, {next_v, loop_b}});
                        mod.Terminate(loop_b, dxil::Term::CondBr(done, exit_b, loop_b));
                        cur = exit_b;
                        // Issue #1059: the exit block merges the empty-TLAS edge
                        // (miss defaults) with the loop-exit edge.  The
                        // loop-exit edge carries the post-iteration values
                        // (`next_*`), not the pre-iteration header phis, so a
                        // hit on the final node (and on a single-node TLAS) is
                        // reported instead of being lost on the way out.
                        const dxil::V exit_status = mod.EmitPhi(exit_b, i32_t);
                        const dxil::V exit_best = mod.EmitPhi(exit_b, f32_t);
                        const dxil::V exit_u = mod.EmitPhi(exit_b, f32_t);
                        const dxil::V exit_v = mod.EmitPhi(exit_b, f32_t);
                        mod.SetPhi(exit_status,
                                   {{mod.I32(0), pre}, {next_status, loop_b}});
                        mod.SetPhi(exit_best, {{tmax, pre}, {next_best, loop_b}});
                        mod.SetPhi(exit_u, {{zero_f, pre}, {next_u, loop_b}});
                        mod.SetPhi(exit_v, {{zero_f, pre}, {next_v, loop_b}});
                        const std::array<dxil::V, 4> results = {
                            exit_status,
                            mod.EmitCast(cur, dxil::Cast::Bitcast, exit_best, i32_t),
                            mod.EmitCast(cur, dxil::Cast::Bitcast, exit_u, i32_t),
                            mod.EmitCast(cur, dxil::Cast::Bitcast, exit_v, i32_t),
                        };
                        for (uint8_t d = 0; d < inst.writes.size() && d < 4u; ++d) {
                            val_map[inst.writes[d].second] = results[d];
                        }
                        ++ray_nodes_lowered;
                    } else {
                    ensure_ray_query();
                    record_descriptor_binding(4u, 16u, 0u, img->rsrc.code);
                    // The handle is already annotated with the view's
                    // properties (kind 16, no element shape), which the
                    // traversal requires.
                    const dxil::V tlas_h = make_descriptor_handle(cur, 0u, img->rsrc.code);
                    // One query object for the whole program, allocated in the
                    // entry block: `dx.op.allocateRayQuery` starts the object
                    // the later traversals reuse, and every one of them then
                    // belongs to the entry block's dominance.  The flags are the
                    // constant a library program declares (0 is
                    // `RAY_FLAG_NONE`), which is what the intrinsic takes.
                    if (!ray_query_handle.has_value()) {
                        const size_t entry_block = dxil_blocks.empty() ? cur : dxil_blocks.front();
                        ray_query_handle = mod.EmitCall(
                            entry_block, rq_alloc_fn,
                            {mod.I32(178), mod.I32(is_library ? program.dxr_ray_flags : 0u)});
                    }
                    const dxil::V rq = *ray_query_handle;
                    mod.EmitCall(cur, rq_trace_fn,
                                 {mod.I32(179), rq, tlas_h, mod.I32(0), mod.I32(0xFFu),
                                  ox, oy, oz, f32_const(0.001f), dx, dy, dz, tmax});
                    // The candidate loop: `Proceed` hands the next candidate to
                    // the body, which commits it as the traversal's hit and asks
                    // for the next one; the false answer is the drained traversal
                    // and the block the rest of the program goes on in.
                    const size_t pre = cur;
                    const size_t candidate = mod.NewBlock();
                    const size_t commit = mod.NewBlock();
                    const size_t drained = mod.NewBlock();
                    mod.Terminate(pre, dxil::Term::Br(candidate));
                    const dxil::V more =
                        mod.EmitCall(candidate, rq_proceed_fn, {mod.I32(180), rq});
                    mod.Terminate(candidate, dxil::Term::CondBr(more, commit, drained));
                    (void)mod.EmitCall(commit, rq_commit_fn, {mod.I32(182), rq});
                    mod.Terminate(commit, dxil::Term::Br(candidate));
                    cur = drained;
                    // What the traversal committed: the status a program tests
                    // (`COMMITTED_NOTHING` or `COMMITTED_TRIANGLE_HIT`), the ray
                    // T it stopped at and the two barycentrics of the triangle it
                    // committed.  The console's destination registers take them
                    // in that order, which is this lowering's own stated
                    // convention for the instruction's return value.
                    const dxil::V status = mod.EmitCall(cur, rq_status_fn, {mod.I32(184), rq});
                    const dxil::V hit_t = mod.EmitCall(cur, rq_rayt_fn, {mod.I32(200), rq});
                    const dxil::V bary_u =
                        mod.EmitCall(cur, rq_state_vec_fn, {mod.I32(194), rq, mod.I8(0)});
                    const dxil::V bary_v =
                        mod.EmitCall(cur, rq_state_vec_fn, {mod.I32(194), rq, mod.I8(1)});
                    const std::array<dxil::V, 4> results = {
                        status,
                        mod.EmitCast(cur, dxil::Cast::Bitcast, hit_t, i32_t),
                        mod.EmitCast(cur, dxil::Cast::Bitcast, bary_u, i32_t),
                        mod.EmitCast(cur, dxil::Cast::Bitcast, bary_v, i32_t),
                    };
                    for (uint8_t d = 0; d < inst.writes.size() && d < 4u; ++d) {
                        val_map[inst.writes[d].second] = results[d];
                    }
                    ++ray_query_traversals;
                    if (b < block_in_loop.size() && block_in_loop[b] != 0u) {
                        ++ray_query_console_loops;
                    }
                    }
                    }
                } else {
                    // The image access: a load, a store, an atomic, a
                    // gather, a level query or a sample.  The DXIL
                    // resource kind and how many coordinates the view takes.
                    const bool is_atomic = name.starts_with("image_atomic_");
                    const bool is_store = name.starts_with("image_store");
                    const bool is_resinfo = (name == "image_get_resinfo");
                    const bool is_lod = (name == "image_get_lod");
                    const bool is_gather = name.starts_with("image_gather4") ||
                                           name.starts_with("image_gather8h");
                    const bool is_sample = name.starts_with("image_sample");
                    uint32_t kind = 2u;
                    uint32_t ncoords = 2u;
                    switch (img->dim & 7u) {
                        case 0: kind = 1u; ncoords = 1u; break;  // Texture1D
                        case 1: kind = 2u; ncoords = 2u; break;  // Texture2D
                        case 2: kind = 4u; ncoords = 3u; break;  // Texture3D
                        case 3: kind = 5u; ncoords = 3u; break;  // TextureCube
                        case 4: kind = 6u; ncoords = 2u; break;  // Texture1DArray
                        case 5: kind = 7u; ncoords = 3u; break;  // Texture2DArray
                        default: kind = 7u; ncoords = 3u; break;
                    }
                    // The address registers of the access: the texel offset
                    // word, the bias, the comparison value, the gradients
                    // and the coordinates, then the level or the clamp.
                    uint32_t whole = 0u;
                    bool has_offset = false;
                    bool has_bias = false;
                    bool has_compare = false;
                    bool has_level = false;
                    bool has_lz = false;
                    bool has_clamp = false;
                    bool has_grads = false;
                    if (is_sample || is_gather) {
                        const std::string_view rest = name.substr(
                            is_gather ? std::string_view("image_gather4").size()
                                      : std::string_view("image_sample").size());
                        size_t at = 0u;
                        while (at < rest.size()) {
                            size_t end = rest.find('_', at);
                            if (end == std::string_view::npos) end = rest.size();
                            const std::string_view tok = rest.substr(at, end - at);
                            if (tok == "o") {
                                has_offset = true;
                                ++whole;
                            } else if (tok == "b") {
                                has_bias = true;
                                ++whole;
                            } else if (tok == "c") {
                                has_compare = true;
                                ++whole;
                            } else if (tok == "cd") {
                                has_compare = true;
                                has_grads = true;
                                ++whole;
                            } else if (tok == "l") {
                                has_level = true;
                            } else if (tok == "lz") {
                                has_lz = true;
                            } else if (tok == "cl") {
                                has_clamp = true;
                            } else if (tok == "d") {
                                has_grads = true;
                            }
                            at = end + 1u;
                        }
                    }
                    // The address register of the `k`-th address dword.
                    const auto addr_reg = [&](uint32_t k) -> uint8_t {
                        if (img->addr.empty()) return 0u;
                        if (img->addr.size() == 1u) {
                            return static_cast<uint8_t>(img->addr[0].code + k);
                        }
                        if (k < img->addr.size()) return img->addr[k].code;
                        return img->addr.back().code;
                    };
                    // The gradients take a register each, or half of one.
                    const uint32_t grad_regs = has_grads ? (img->a16 ? 1u : 2u) : 0u;
                    const uint32_t coord_base = whole + grad_regs;
                    // The coordinates the instruction's own dimension names: a
                    // sample on a view whose declared shape needs more than
                    // that (the game samples its array views with 2D
                    // instructions and lets the descriptor pick the slice)
                    // reads the register beyond them undefined on the console,
                    // and dxil.dll requires the coordinate defined, so the
                    // lift hands over zero, the bound view's first layer.
                    const uint32_t instr_coords =
                        img->addr.size() == 1u && img->addr[0].dwords > coord_base
                            ? (img->a16 ? 2u * (img->addr[0].dwords - coord_base)
                                        : img->addr[0].dwords - coord_base)
                            : ncoords;
                    // The `k`-th coordinate, as a float.
                    const auto coord_f32 = [&](uint32_t k) -> dxil::V {
                        if (k >= instr_coords) return mod.F32Bits(f32_bits(0.0f));
                        const uint32_t reg_index = coord_base + (img->a16 ? (k / 2u) : k);
                        dxil::V x = read_vgpr(cur, inst, addr_reg(reg_index));
                        if (img->a16) {
                            if ((k % 2u) == 1u) {
                                x = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(16));
                            }
                            x = mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu));
                            return mod.EmitCall(cur, ensure_legacy_f16_to_f32(), {mod.I32(131), x});
                        }
                        return mod.EmitCast(cur, dxil::Cast::Bitcast, x, f32_t);
                    };
                    // The address dword `k` of the access, as a float (the
                    // comparison value or the bias).
                    const auto addr_f32 = [&](uint32_t k) -> dxil::V {
                        const uint32_t reg_index = k + (img->a16 ? (k / 2u) : 0u);
                        dxil::V x = read_vgpr(cur, inst, addr_reg(reg_index));
                        if (img->a16) {
                            if ((k % 2u) == 1u) {
                                x = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(16));
                            }
                            x = mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu));
                            return mod.EmitCall(cur, ensure_legacy_f16_to_f32(), {mod.I32(131), x});
                        }
                        return mod.EmitCast(cur, dxil::Cast::Bitcast, x, f32_t);
                    };
                    // The coordinates of the access, as integers (a load or
                    // an atomic).
                    const auto coord_i32 = [&](uint32_t k) -> dxil::V {
                        if (k >= ncoords) return mod.I32(0);
                        return read_vgpr(cur, inst, addr_reg(k));
                    };
                    const dxil::V zero_f = mod.F32Bits(f32_bits(0.0f));
                    if (is_resinfo) {
                        record_descriptor_binding(4u, kind, 0u, img->rsrc.code);
                        const dxil::V h = make_descriptor_handle(cur, 0, img->rsrc.code);
                        const dxil::V mip = read_vgpr(cur, inst, addr_reg(0));
                        const dxil::V dims =
                            mod.EmitCall(cur, ensure_get_dims(), {mod.I32(72), h, mip});
                        std::vector<dxil::V> vals;
                        for (uint32_t k = 0; k < 4u; ++k) {
                            vals.push_back(mod.EmitExtract(cur, dims, k));
                        }
                        write_results(inst, vals);
                    } else if (is_lod) {
                        record_descriptor_binding(4u, kind, 0u, img->rsrc.code);
                        record_descriptor_binding(1u, 14u, 3u, img->sampler->code);  // sampler
                        const dxil::V h = make_descriptor_handle(cur, 0, img->rsrc.code);
                        const dxil::V sh =
                            make_descriptor_handle(cur, 3, img->sampler->code);
                        const dxil::V clamped = mod.EmitCall(
                            cur, ensure_calc_lod(),
                            {mod.I32(81), h, sh, coord_f32(0), coord_f32(1), coord_f32(2), mod.Bool(true)});
                        const dxil::V raw = mod.EmitCall(
                            cur, ensure_calc_lod(),
                            {mod.I32(81), h, sh, coord_f32(0), coord_f32(1), coord_f32(2), mod.Bool(false)});
                        write_results(inst,
                                      {mod.EmitCast(cur, dxil::Cast::Bitcast, clamped, i32_t),
                                       mod.EmitCast(cur, dxil::Cast::Bitcast, raw, i32_t)});
                    } else if (is_store) {
                        const ResolvedBinding store_binding =
                            resolve_binding(1u, img->rsrc.code);
                        const uint32_t uav_slot = bound_slot(store_binding, img->rsrc.code);
                        record_descriptor_binding(7u, kind, 1u, img->rsrc.code);  // UAV
                        // The typed UAV the store writes: four f32 components, the
                        // shape dx.op.textureStore.f32 writes whole and the handle
                        // annotation states.  The resource record needs the element
                        // type too, which the fallback for a binding with no table
                        // metadata does not carry, so the shape is recorded here.
                        ResourceBinding shape{};
                        shape.cls = ResourceClass::kUav;
                        shape.dxil_kind =
                            store_binding.meta != nullptr &&
                                    store_binding.meta->dxil_kind != 0u
                                ? store_binding.meta->dxil_kind
                                : kind;
                        shape.space =
                            store_binding.meta != nullptr ? store_binding.meta->space : 0u;
                        shape.lower_bound = uav_slot;
                        shape.range =
                            store_binding.meta != nullptr
                                ? std::max<uint32_t>(1u, store_binding.meta->range)
                                : 1u;
                        shape.element_type =
                            store_binding.meta != nullptr &&
                                    store_binding.meta->element_type != 0u
                                ? store_binding.meta->element_type
                                : 9u;
                        shape.components = 4u;
                        image_store_shapes.push_back(std::make_unique<ResourceBinding>(shape));
                        const ResourceBinding* view_meta = image_store_shapes.back().get();
                        for (size_t i = 0; i < bindings.size(); ++i) {
                            if (bindings[i].kind == 7u && bindings[i].reg == uav_slot) {
                                binding_meta[i] = view_meta;
                                break;
                            }
                        }
                        const dxil::V h = make_handle(cur, 1u, uav_slot, store_binding.use,
                                                      view_meta);
                        // The channels a store writes: the DMASK bits in ascending
                        // order, or channel 0 when the mask is empty.
                        uint32_t channels[4] = {0u, 0u, 0u, 0u};
                        uint32_t ncomps = 0u;
                        for (uint32_t c = 0; c < 4u; ++c) {
                            if (((img->dmask >> c) & 1u) != 0u) channels[ncomps++] = c;
                        }
                        if (ncomps == 0u) {
                            channels[0] = 0u;
                            ncomps = 1u;
                        }
                        const bool store_mip =
                            name == "image_store_mip" || name == "image_store_mip_pck2" ||
                            name == "image_store_mip_pck4" ||
                            name == "image_store_mip_by2" ||
                            name == "image_store_mip_by4";
                        // A mip store's level dword leads its address register; the
                        // coordinates follow it.  DXIL's textureStore takes a UAV
                        // handle and a coordinate with no level operand, so the
                        // level dword is read and dropped.
                        const uint32_t base = store_mip ? 1u : 0u;
                        const auto store_coord = [&](uint32_t k) -> dxil::V {
                            if (k >= ncoords) return mod.I32(0);
                            return read_vgpr(cur, inst, addr_reg(base + k));
                        };
                        // Issue #459: a multi-element store writes `N` horizontal
                        // elements (2 or 4) from VDATA, each element carrying the
                        // DMASK-selected channels in ascending order at the slot
                        // `MimgElementSlot` names: the packed-channel `_pck2`/
                        // `_pck4` forms and, since issue #630, their un-packed
                        // `_by2`/`_by4` siblings.  dxil.dll requires a typed UAV
                        // store to write all four components with mask 0xF, so when
                        // DMASK selects fewer the texel is read through textureLoad
                        // first and the selected channels are merged in, leaving the
                        // unselected channels as they were.
                        const uint32_t elements = MimgElementCount(name);
                        const dxil::V cx = store_coord(0);
                        const dxil::V cy = store_coord(1);
                        const dxil::V cz = store_coord(2);
                        for (uint32_t e = 0; e < elements; ++e) {
                            const dxil::V x =
                                e == 0u ? cx
                                        : mod.EmitBin(cur, dxil::Bin::Add, cx,
                                                      mod.I32(e));
                            std::array<dxil::V, 4> vals{mod.F32Bits(0u), mod.F32Bits(0u),
                                                        mod.F32Bits(0u), mod.F32Bits(0u)};
                            if (ncomps == 4u) {
                                for (uint32_t ci = 0; ci < 4u; ++ci) {
                                    const uint32_t slot = MimgElementSlot(img->dmask, e, ci);
                                    vals[ci] = mod.EmitCast(
                                        cur, dxil::Cast::Bitcast,
                                        read_vgpr_at(cur, inst, img->data, slot), f32_t);
                                }
                            } else {
                                // A typed UAV load carries no mip level or texel
                                // offset: dxil.dll requires both operands undef on
                                // a UAV handle.
                                const dxil::V old = mod.EmitCall(
                                    cur, ensure_tex_load(),
                                    {mod.I32(66), h, mod.Undef(i32_t), x, cy, cz,
                                     mod.Undef(i32_t), mod.Undef(i32_t),
                                     mod.Undef(i32_t)});
                                for (uint32_t c = 0; c < 4u; ++c) {
                                    vals[c] = mod.EmitExtract(cur, old, c);
                                }
                                for (uint32_t ci = 0; ci < ncomps; ++ci) {
                                    const uint32_t slot = MimgElementSlot(img->dmask, e, ci);
                                    vals[channels[ci]] = mod.EmitCast(
                                        cur, dxil::Cast::Bitcast,
                                        read_vgpr_at(cur, inst, img->data, slot), f32_t);
                                }
                            }
                            mod.EmitCall(
                                cur, ensure_tex_store_f32(),
                                {mod.I32(67), h, x, cy, cz, vals[0], vals[1], vals[2],
                                 vals[3], mod.I8(0xFu)});
                        }
                    } else if (is_atomic) {
                        record_descriptor_binding(7u, kind, 1u, img->rsrc.code);  // UAV
                        const dxil::V h = make_descriptor_handle(cur, 1, img->rsrc.code);
                        const std::string_view op =
                            name.substr(std::string_view("image_atomic_").size());
                        uint32_t code = 0u;
                        const bool cmpswap = op.starts_with("cmpswap");
                        if (cmpswap) {
                            const dxil::V comparand = read_vgpr_at(cur, inst, img->data, 0);
                            const dxil::V value = read_vgpr_at(cur, inst, img->data, 1);
                            const dxil::V old = mod.EmitCall(
                                cur, ensure_atomic_cmpxchg(),
                                {mod.I32(79), h, coord_i32(0), coord_i32(1), coord_i32(2),
                                 comparand, value});
                            write_results(inst, {old});
                        } else if (AtomicBinOpCode(op, code)) {
                            dxil::V value = read_vgpr_at(cur, inst, img->data, 0);
                            if (op == "sub" || op == "csub") {
                                value = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(0), value);
                            } else if (op == "inc") {
                                value = mod.EmitBin(cur, dxil::Bin::Add, value, mod.I32(1));
                            } else if (op == "dec") {
                                value = mod.EmitBin(cur, dxil::Bin::Sub, value, mod.I32(1));
                            }
                            const dxil::V old = mod.EmitCall(
                                cur, ensure_atomic_binop(),
                                {mod.I32(78), h, mod.I32(code), coord_i32(0), coord_i32(1),
                                 coord_i32(2), value});
                            write_results(inst, {old});
                        }
                    } else if (is_gather) {
                        uint32_t gather_dxil_kind = kind;
                        const dxil::V h = bind_sampled_texture_handle(
                            cur, kind, img->rsrc.code, &gather_dxil_kind, true);
                        // The gather is a sample-class op: its sampler rides
                        // the call beside the texture (i316 fix, see the
                        // prototype's note above).
                        record_descriptor_binding(1u, 14u, 3u, img->sampler->code);  // sampler
                        const dxil::V sh =
                            make_descriptor_handle(cur, 3, img->sampler->code);
                        const bool half_gather =
                            name == "image_gather4h" || name == "image_gather4h_pck" ||
                            name == "image_gather8h_pck";
                        if (half_gather) {
                            // Issue #459: the half-precision gathers read a 4x1 row
                            // (`gather4h`, `gather4h_pck`) or an 8x1 row
                            // (`gather8h_pck`) of texels, each component a half packed
                            // two per dword.  DXIL has no horizontal gather op, so the
                            // row is read one texel at a time through
                            // `dx.op.sampleLevel.f32`: the row starts at the same
                            // texel-pair anchor a 2x2 gather uses (`floor(coord * size
                            // - 0.5)`), is extended symmetrically to 2 or 4 texels
                            // either side of that anchor, clamped to the view's
                            // dimensions and sampled at the texel centre, level 0,
                            // with the access's own sampler.  The selected channels
                            // are converted to f16 and packed texel-major, two halves
                            // per dword, low half first.
                            const uint32_t texels = name == "image_gather8h_pck" ? 8u : 4u;
                            const uint32_t dm = img->dmask & 0xFu;
                            std::vector<uint32_t> channels;
                            if (name == "image_gather4h") {
                                channels.push_back(
                                    dm != 0u ? static_cast<uint32_t>(std::countr_zero(dm)) : 0u);
                            } else {
                                for (uint32_t c = 0; c < 4u; ++c) {
                                    if (((dm >> c) & 1u) != 0u) channels.push_back(c);
                                }
                            }
                            if (channels.empty()) channels.push_back(0u);
                            uint32_t declared_ncoords = ncoords;
                            switch (gather_dxil_kind) {
                                case 1u: declared_ncoords = 1u; break;
                                case 2u: case 6u: declared_ncoords = 2u; break;
                                case 4u: case 5u: case 7u: declared_ncoords = 3u; break;
                                case 9u: declared_ncoords = 4u; break;
                                default: break;
                            }
                            const dxil::V dims = mod.EmitCall(
                                cur, ensure_get_dims(), {mod.I32(72), h, mod.I32(0)});
                            const dxil::V width = mod.EmitExtract(cur, dims, 0);
                            const dxil::V height = mod.EmitExtract(cur, dims, 1);
                            const dxil::V wf =
                                mod.EmitCast(cur, dxil::Cast::UiToFp, width, f32_t);
                            const dxil::V hf =
                                mod.EmitCast(cur, dxil::Cast::UiToFp, height, f32_t);
                            // floor(t) as an integer: truncate toward zero, then step
                            // down when t is negative and not already integral.
                            const auto anchor = [&](dxil::V coord, dxil::V extent) -> dxil::V {
                                dxil::V t = mod.EmitBin(cur, dxil::Bin::Mul, coord, extent);
                                t = mod.EmitBin(cur, dxil::Bin::Sub, t, float_const(0.5f));
                                const dxil::V ti =
                                    mod.EmitCast(cur, dxil::Cast::FpToSi, t, i32_t);
                                const dxil::V tf =
                                    mod.EmitCast(cur, dxil::Cast::SiToFp, ti, f32_t);
                                const dxil::V frac_neg =
                                    mod.EmitCmp(cur, dxil::pred::kOlt, t, tf);
                                const dxil::V down =
                                    mod.EmitSelect(cur, frac_neg, mod.I32(1), mod.I32(0));
                                return mod.EmitBin(cur, dxil::Bin::Sub, ti, down);
                            };
                            const dxil::V x0 = anchor(coord_f32(0), wf);
                            const dxil::V y0 = anchor(
                                ncoords > 1u ? coord_f32(1) : float_const(0.0f), hf);
                            const dxil::V max_x =
                                mod.EmitBin(cur, dxil::Bin::Sub, width, mod.I32(1));
                            const dxil::V max_y =
                                mod.EmitBin(cur, dxil::Bin::Sub, height, mod.I32(1));
                            const auto clamp_axis = [&](dxil::V v, dxil::V hi) -> dxil::V {
                                const dxil::V below =
                                    mod.EmitCmp(cur, dxil::pred::kSlt, v, mod.I32(0));
                                const dxil::V lo_done = mod.EmitSelect(cur, below, mod.I32(0), v);
                                const dxil::V above =
                                    mod.EmitCmp(cur, dxil::pred::kSgt, lo_done, hi);
                                return mod.EmitSelect(cur, above, hi, lo_done);
                            };
                            const auto texel_center = [&](dxil::V ci, dxil::V extent) -> dxil::V {
                                dxil::V f = mod.EmitCast(cur, dxil::Cast::SiToFp, ci, f32_t);
                                f = mod.EmitBin(cur, dxil::Bin::Add, f, float_const(0.5f));
                                // A float division is the bitcode's division opcode
                                // over a float type, the same form the double
                                // reciprocals above use.
                                return mod.EmitBin(cur, dxil::Bin::SDiv, f, extent);
                            };
                            const dxil::V yc = clamp_axis(y0, max_y);
                            const dxil::V ycoord = texel_center(yc, hf);
                            const uint32_t spatial =
                                (img->dim & 7u) == 2u ? 3u
                                : (((img->dim & 7u) == 0u || (img->dim & 7u) == 4u) ? 1u : 2u);
                            std::vector<dxil::V> os = {mod.Undef(i32_t), mod.Undef(i32_t),
                                                       mod.Undef(i32_t)};
                            for (uint32_t k = 0; k < 2u && k < spatial; ++k) os[k] = mod.I32(0);
                            // The row is centred on the gather anchor: the first
                            // texel is `N/2 - 1` steps left of it.
                            const uint32_t left_span = texels / 2u - 1u;
                            std::vector<dxil::V> halves;
                            halves.reserve(texels * channels.size());
                            for (uint32_t t = 0; t < texels; ++t) {
                                const int32_t dx = static_cast<int32_t>(t) -
                                                   static_cast<int32_t>(left_span);
                                const dxil::V xc = clamp_axis(
                                    mod.EmitBin(cur, dxil::Bin::Add, x0,
                                                mod.I32(static_cast<uint32_t>(dx))),
                                    max_x);
                                const dxil::V ucoord = texel_center(xc, wf);
                                std::vector<dxil::V> cs = {
                                    ucoord,
                                    declared_ncoords > 1u ? ycoord : mod.Undef(f32_t),
                                    declared_ncoords > 2u ? coord_f32(2) : mod.Undef(f32_t),
                                    declared_ncoords > 3u ? coord_f32(3) : mod.Undef(f32_t)};
                                const dxil::V res = mod.EmitCall(
                                    cur, ensure_tex_sample_level(),
                                    {mod.I32(62), h, sh, cs[0], cs[1], cs[2], cs[3], os[0],
                                     os[1], os[2], float_const(0.0f)});
                                for (uint32_t ch : channels) {
                                    const dxil::V sampled = mod.EmitExtract(cur, res, ch);
                                    halves.push_back(mod.EmitBin(
                                        cur, dxil::Bin::And, to_f16(sampled),
                                        mod.I32(0xFFFFu)));
                                }
                            }
                            std::vector<dxil::V> vals;
                            for (size_t j = 0; j < halves.size(); j += 2u) {
                                dxil::V d = halves[j];
                                if (j + 1u < halves.size()) {
                                    const dxil::V hi = mod.EmitBin(
                                        cur, dxil::Bin::Shl, halves[j + 1u], mod.I32(16));
                                    d = mod.EmitBin(cur, dxil::Bin::Or, d, hi);
                                }
                                vals.push_back(d);
                            }
                            write_results(inst, vals);
                        } else {
                            uint32_t declared_ncoords = ncoords;
                            switch (gather_dxil_kind) {
                                case 1u: declared_ncoords = 1u; break;
                                case 2u: case 6u: declared_ncoords = 2u; break;
                                case 4u: case 5u: case 7u: declared_ncoords = 3u; break;
                                case 9u: declared_ncoords = 4u; break;
                                default: break;
                            }
                            std::vector<dxil::V> cs;
                            for (uint32_t k = 0; k < 4u; ++k) {
                                cs.push_back(k < declared_ncoords ? coord_f32(k) : mod.Undef(f32_t));
                            }
                            // The channel the gather reads is the one bit the
                            // dmask carries; the reference lowerings pass its
                            // index (countr_zero), which a full-mask word keeps
                            // at 0.
                            const uint32_t component =
                                img->dmask != 0u ? static_cast<uint32_t>(std::countr_zero(img->dmask & 0xFu)) : 0u;
                            const dxil::V res = mod.EmitCall(
                                cur, ensure_tex_gather(),
                                {mod.I32(73), h, sh, cs[0], cs[1], cs[2], cs[3], mod.I32(0),
                                 mod.I32(0), mod.I32(component)});
                            std::vector<dxil::V> vals;
                            for (uint32_t k = 0; k < 4u; ++k) {
                                vals.push_back(mod.EmitCast(
                                    cur, dxil::Cast::Bitcast, mod.EmitExtract(cur, res, k), i32_t));
                            }
                            write_results(inst, vals);
                        }
                    } else if (is_sample) {
                        uint32_t sample_dxil_kind = kind;
                        const dxil::V h = bind_sampled_texture_handle(
                            cur, kind, img->rsrc.code, &sample_dxil_kind);
                        record_descriptor_binding(1u, 14u, 3u, img->sampler->code);  // sampler
                        const dxil::V sh =
                            make_descriptor_handle(cur, 3, img->sampler->code);
                        // The coordinates of the view, and `undef` for the
                        // ones its dimensions do not take (dxil.dll refuses a
                        // value there).  The count follows the resource kind
                        // declared in the module (metadata when present, else
                        // the first binding recorded for the slot) so reused
                        // descriptor registers never emit extra coordinates.
                        uint32_t declared_ncoords = ncoords;
                        switch (sample_dxil_kind) {
                            case 1u: declared_ncoords = 1u; break;
                            case 2u: case 6u: declared_ncoords = 2u; break;
                            case 4u: case 5u: case 7u: declared_ncoords = 3u; break;
                            case 9u: declared_ncoords = 4u; break;
                            default: break;
                        }
                        std::vector<dxil::V> cs;
                        for (uint32_t k = 0; k < 4u; ++k) {
                            cs.push_back(k < declared_ncoords ? coord_f32(k)
                                                              : mod.Undef(f32_t));
                        }
                        // The texel offsets: x in bits 0-5 and y in 8-13
                        // of the offset word, signed.
                        // The texel offsets: as many as the view has spatial
                        // dimensions, `undef` past them (dxil.dll refuses a
                        // value there).
                        uint32_t spatial = 2u;
                        switch (sample_dxil_kind) {
                            case 1u: case 6u: spatial = 1u; break;
                            case 4u: spatial = 3u; break;
                            case 5u: case 9u: spatial = 0u; break;
                            default: spatial = 2u; break;
                        }
                        std::vector<dxil::V> os = {mod.Undef(i32_t), mod.Undef(i32_t),
                                                   mod.Undef(i32_t)};
                        if (has_offset) {
                            const dxil::V w = read_vgpr(cur, inst, addr_reg(0));
                            for (uint32_t k = 0; k < 3u && k < spatial; ++k) {
                                const uint32_t shift = (k == 0u) ? 26u : (k == 1u ? 18u : 10u);
                                const dxil::V t =
                                    mod.EmitBin(cur, dxil::Bin::Shl, w, mod.I32(shift));
                                os[k] = mod.EmitBin(cur, dxil::Bin::AShr, t, mod.I32(26));
                            }
                        } else {
                            for (uint32_t k = 0; k < 3u && k < spatial; ++k) {
                                os[k] = mod.I32(0);
                            }
                        }
                        // The level, the bias, the comparison value and the
                        // clamp, each in the register the ISA gives it.
                        const uint32_t extra = coord_base + ncoords;
                        const auto extra_f32 = [&]() -> dxil::V {
                            if (img->a16) {
                                dxil::V x = read_vgpr(cur, inst, addr_reg(extra + ncoords / 2u));
                                if ((ncoords % 2u) == 1u) {
                                    x = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(16));
                                }
                                x = mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu));
                                return mod.EmitCall(cur, ensure_legacy_f16_to_f32(), {mod.I32(131), x});
                            }
                            return mod.EmitCast(
                                cur, dxil::Cast::Bitcast, read_vgpr(cur, inst, addr_reg(extra)),
                                f32_t);
                        };
                        std::vector<dxil::V> args = {mod.I32(60), h, sh};
                        args.insert(args.end(), cs.begin(), cs.end());
                        args.insert(args.end(), os.begin(), os.end());
                        dxil::V res{};
                        if (has_compare && (has_level || has_lz)) {
                            // The reference value is the register after the
                            // texel offset word.
                            const dxil::V cmp_value = addr_f32(has_offset ? 1u : 0u);
                            args[0] = mod.I32(65);
                            args.push_back(cmp_value);
                            res = mod.EmitCall(cur, ensure_tex_sample_cmp_lz(), args);
                        } else if (has_compare) {
                            const dxil::V cmp_value = addr_f32(has_offset ? 1u : 0u);
                            args[0] = mod.I32(64);
                            args.push_back(cmp_value);
                            args.push_back(has_clamp ? extra_f32() : zero_f);
                            res = mod.EmitCall(cur, ensure_tex_sample_cmp(), args);
                        } else if (has_grads) {
                            // The gradients: dx in the first register and dy
                            // in the second (a16: half a register each).
                            const uint32_t g0 = whole;
                            const uint32_t g1 = whole + (img->a16 ? 0u : 1u);
                            const auto grad_f32 = [&](uint32_t k) -> dxil::V {
                                if (!img->a16) {
                                    return mod.EmitCast(
                                        cur, dxil::Cast::Bitcast,
                                        read_vgpr(cur, inst, addr_reg(k)), f32_t);
                                }
                                dxil::V x = read_vgpr(cur, inst, addr_reg(k));
                                if ((k % 2u) == 1u) {
                                    x = mod.EmitBin(cur, dxil::Bin::LShr, x, mod.I32(16));
                                }
                                x = mod.EmitBin(cur, dxil::Bin::And, x, mod.I32(0xFFFFu));
                                return mod.EmitCall(cur, ensure_legacy_f16_to_f32(), {mod.I32(131), x});
                            };
                            args[0] = mod.I32(63);
                            args.push_back(grad_f32(g0));
                            args.push_back(grad_f32(g0 + (img->a16 ? 1u : 0u)));
                            args.push_back(mod.Undef(f32_t));
                            args.push_back(grad_f32(g1));
                            args.push_back(grad_f32(g1 + (img->a16 ? 1u : 0u)));
                            args.push_back(mod.Undef(f32_t));
                            args.push_back(has_clamp ? extra_f32() : zero_f);
                            res = mod.EmitCall(cur, ensure_tex_sample_grad(), args);
                        } else if (has_bias) {
                            // The bias is the register the offset word is
                            // beside.
                            const uint32_t bias_reg = has_offset ? 1u : 0u;
                            dxil::V bias = mod.EmitCast(
                                cur, dxil::Cast::Bitcast,
                                read_vgpr(cur, inst, addr_reg(bias_reg)), f32_t);
                            if (img->a16) {
                                bias = mod.EmitCast(
                                    cur, dxil::Cast::Bitcast,
                                    mod.EmitCall(cur, ensure_legacy_f16_to_f32(),
                                                {mod.I32(131), bias}),
                                    f32_t);
                            }
                            args[0] = mod.I32(61);
                            args.push_back(bias);
                            args.push_back(has_clamp ? extra_f32() : zero_f);
                            res = mod.EmitCall(cur, ensure_tex_sample_bias(), args);
                        } else if (has_level || has_lz) {
                            const dxil::V lod = has_level ? extra_f32() : zero_f;
                            args[0] = mod.I32(62);
                            args.push_back(lod);
                            res = mod.EmitCall(cur, ensure_tex_sample_level(), args);
                        } else {
                            args[0] = mod.I32(60);
                            args.push_back(has_clamp ? extra_f32() : zero_f);
                            res = mod.EmitCall(cur, ensure_tex_sample(), args);
                        }
                        std::vector<dxil::V> vals;
                        for (uint32_t k = 0; k < 4u; ++k) {
                            vals.push_back(mod.EmitCast(
                                cur, dxil::Cast::Bitcast, mod.EmitExtract(cur, res, k), i32_t));
                        }
                        write_results(inst, vals);
                    } else {
                        // A load.
                        uint32_t load_dxil_kind = kind;
                        const ResourceBinding* view_meta =
                            record_descriptor_binding(4u, kind, 0u, img->rsrc.code,
                                                      &load_dxil_kind);
                        (void)view_meta;
                        const dxil::V h = make_descriptor_handle(cur, 0, img->rsrc.code);
                        // The multi-element loads: the packed-channel `_pck2`/
                        // `_pck4` forms and, since issue #630, the un-packed
                        // `_by2`/`_by4` ones, each reading its element count from
                        // the form's own name.
                        const bool load_multi = MimgElementCount(name) > 1u;
                        const bool with_mip =
                            name == "image_load_mip" || name == "image_load_mip_pck2" ||
                            name == "image_load_mip_pck4" ||
                            name == "image_load_mip_by2" ||
                            name == "image_load_mip_by4";
                        const dxil::V mip =
                            with_mip ? read_vgpr(cur, inst, addr_reg(0)) : mod.I32(0);
                        const uint32_t base = with_mip ? 1u : 0u;
                        // The texel offsets the declared shape offsets: dxil.dll
                        // requires the offset of a dimension the view does not
                        // have to be undefined (an array's layer is the
                        // coordinate, not an offset, and a cube takes no
                        // offset at all).
                        uint32_t off_dims = 3u;
                        const uint32_t declared_kind = load_dxil_kind;
                        switch (declared_kind) {
                            case 1u: case 6u: off_dims = 1u; break;
                            case 2u: case 7u: off_dims = 2u; break;
                            case 5u: case 9u: off_dims = 0u; break;
                            default: break;
                        }
                        const dxil::V off0 =
                            off_dims > 0u ? mod.I32(0) : mod.Undef(i32_t);
                        const dxil::V off1 =
                            off_dims > 1u ? mod.I32(0) : mod.Undef(i32_t);
                        const dxil::V off2 =
                            off_dims > 2u ? mod.I32(0) : mod.Undef(i32_t);
                        const dxil::V cx =
                            (0u < ncoords) ? read_vgpr(cur, inst, addr_reg(base + 0u))
                                           : mod.I32(0);
                        const dxil::V cy =
                            (1u < ncoords) ? read_vgpr(cur, inst, addr_reg(base + 1u))
                                           : mod.I32(0);
                        const dxil::V cz =
                            (2u < ncoords) ? read_vgpr(cur, inst, addr_reg(base + 2u))
                                           : mod.I32(0);
                        if (load_multi) {
                            // Issue #459: a multi-element load reads `N` horizontal
                            // elements (2 or 4) from the level, each element carrying
                            // the DMASK-selected channels in ascending order, and
                            // places every component at the slot `MimgElementSlot`
                            // names, element-major, into VDATA.  The mip forms take
                            // their level from the address register's first dword,
                            // exactly like `image_load_mip`.
                            const uint32_t elements = MimgElementCount(name);
                            std::vector<uint32_t> channels;
                            for (uint32_t c = 0; c < 4u; ++c) {
                                if (((img->dmask >> c) & 1u) != 0u) channels.push_back(c);
                            }
                            if (channels.empty()) channels.push_back(0u);
                            // One slot per element and selected component, the
                            // rule `MimgElementSlot` states, so VDATA receives the
                            // elements element-major exactly as the store path
                            // reads them.
                            std::vector<dxil::V> vals(
                                static_cast<size_t>(elements) * channels.size());
                            for (uint32_t e = 0; e < elements; ++e) {
                                const dxil::V x =
                                    e == 0u ? cx
                                            : mod.EmitBin(cur, dxil::Bin::Add, cx,
                                                          mod.I32(e));
                                const dxil::V res = mod.EmitCall(
                                    cur, ensure_tex_load(),
                                    {mod.I32(66), h, mip, x, cy, cz, off0, off1, off2});
                                for (uint32_t ci = 0; ci < channels.size(); ++ci) {
                                    const uint32_t slot = MimgElementSlot(img->dmask, e, ci);
                                    vals[slot] = mod.EmitCast(
                                        cur, dxil::Cast::Bitcast,
                                        mod.EmitExtract(cur, res, channels[ci]), i32_t);
                                }
                            }
                            write_results(inst, vals);
                        } else {
                            const dxil::V res = mod.EmitCall(
                                cur, ensure_tex_load(),
                                {mod.I32(66), h, mip, cx, cy, cz, off0, off1, off2});
                            std::vector<dxil::V> vals;
                            for (uint32_t k = 0; k < 4u; ++k) {
                                vals.push_back(mod.EmitCast(
                                    cur, dxil::Cast::Bitcast, mod.EmitExtract(cur, res, k), i32_t));
                            }
                            write_results(inst, vals);
                        }
                    }
                }
            } else if (const auto* flat = std::get_if<FlatFields>(&inst.fields)) {
                // A memory access of the global, the scratch or the flat
                // family: the address is the scalar address, the vector
                // address and the constant offset.  The console's pointers are
                // 32 bits wide, so the low half of the address is the byte
                // offset of the access.
                //
                // The `flat_*` family (stage F6) names the same address
                // spaces behind one 64-bit address, and the instruction's
                // `lds` bit is what routes it: set, the access is the group's
                // shared memory and the address is a byte offset into it;
                // clear, it is the global memory buffer the root signature's
                // register 0 names, exactly as a `global_*` access is.  The
                // aperture decides the space and the address the offset within
                // it.
                const bool flat_space = name.starts_with("flat_");
                const bool is_atomic = name.find("_atomic_") != std::string_view::npos;
                const bool is_store = name.find("_store_") != std::string_view::npos;
                const bool d16 = name.find("d16") != std::string_view::npos;
                const bool is_short = name.find("short") != std::string_view::npos;
                const bool is_sbyte = name.find("_sbyte") != std::string_view::npos;
                const bool high = name.find("_d16_hi") != std::string_view::npos;
                uint32_t width_count = 1u;
                if (name.find("dwordx2") != std::string_view::npos) width_count = 2u;
                else if (name.find("dwordx3") != std::string_view::npos) width_count = 3u;
                else if (name.find("dwordx4") != std::string_view::npos) width_count = 4u;
                if (flat_space && flat->lds) {
                    // The group's shared memory, addressed the way the `ds_*`
                    // forms address it: the dword the byte offset names, kept
                    // inside the block the program declares.
                    dxil::V byte_at = mod.I32(static_cast<uint32_t>(flat->offset));
                    if (flat->addr.has_value()) {
                        byte_at = mod.EmitBin(cur, dxil::Bin::Add, byte_at,
                                              read_op(cur, inst, *flat->addr));
                    }
                    auto lds_dword_at = [&](const dxil::V& at) -> dxil::V {
                        const dxil::V dw = mod.EmitBin(cur, dxil::Bin::LShr, at, mod.I32(2u));
                        const dxil::V in_range = mod.EmitCmp(
                            cur, dxil::pred::kUltI, dw, mod.I32(lds_dwords));
                        return mod.EmitElement(
                            cur, ensure_lds(),
                            mod.EmitSelect(cur, in_range, dw, mod.I32(0u)));
                    };
                    // The byte, short or half the access narrows to, in bits.
                    const uint32_t narrow_bits = is_short ? 16u : 8u;
                    const dxil::V narrow_sh = mod.EmitBin(
                        cur, dxil::Bin::Shl,
                        mod.EmitBin(cur, dxil::Bin::And, byte_at, mod.I32(3u)),
                        mod.I32(3u));
                    if (is_atomic) {
                        const std::string_view op = name.substr(name.find("_atomic_") + 8u);
                        uint32_t code = 0u;
                        if (op.starts_with("cmpswap")) {
                            const dxil::V comparand = read_vgpr_at(cur, inst, *flat->data, 0u);
                            const dxil::V value = read_vgpr_at(cur, inst, *flat->data, 1u);
                            write_results(inst, {mod.EmitCmpXchg(cur, lds_dword_at(byte_at),
                                                                 comparand, value)});
                        } else if (AtomicBinOpCode(op, code)) {
                            // The same eight forms `ds_*` offers, on the dword
                            // the flat address names.
                            static constexpr dxil::Rmw kLdsRmw[9] = {
                                dxil::Rmw::Add, dxil::Rmw::And, dxil::Rmw::Or,
                                dxil::Rmw::Xor, dxil::Rmw::Min, dxil::Rmw::Max,
                                dxil::Rmw::UMin, dxil::Rmw::UMax, dxil::Rmw::Xchg,
                            };
                            dxil::V value = read_vgpr_at(cur, inst, *flat->data, 0u);
                            if (op == "sub" || op == "csub") {
                                value = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(0u), value);
                            } else if (op == "inc") {
                                value = mod.EmitBin(cur, dxil::Bin::Add, value, mod.I32(1u));
                            } else if (op == "dec") {
                                value = mod.EmitBin(cur, dxil::Bin::Sub, value, mod.I32(1u));
                            }
                            write_results(inst, {mod.EmitAtomic(cur, kLdsRmw[code],
                                                                lds_dword_at(byte_at), value)});
                        }
                    } else if (is_store) {
                        const dxil::V src = flat->data.has_value()
                                                ? read_vgpr_at(cur, inst, *flat->data, 0u)
                                                : mod.I32(0u);
                        if (d16 || name.find("_byte") != std::string_view::npos ||
                            name.find("_short") != std::string_view::npos) {
                            // One byte or one short of the dword the address
                            // names, merged into the place it lands in.
                            const dxil::V field = d16 ? d16_store_value(src, is_short, high) : src;
                            const dxil::V mask = mod.EmitBin(
                                cur, dxil::Bin::Shl, mod.I32((1u << narrow_bits) - 1u), narrow_sh);
                            const dxil::V hole = mod.EmitBin(
                                cur, dxil::Bin::Xor, mask, mod.I32(UINT32_MAX));
                            const dxil::V ptr = lds_dword_at(byte_at);
                            const dxil::V kept = mod.EmitBin(
                                cur, dxil::Bin::And, mod.EmitLoad(cur, ptr), hole);
                            const dxil::V moved = mod.EmitBin(
                                cur, dxil::Bin::Shl,
                                mod.EmitBin(cur, dxil::Bin::And, field,
                                            mod.I32((1u << narrow_bits) - 1u)),
                                narrow_sh);
                            mod.EmitStore(cur, ptr, mod.EmitBin(cur, dxil::Bin::Or, kept, moved));
                        } else {
                            for (uint32_t k = 0; k < width_count; ++k) {
                                const dxil::V at = (k == 0u)
                                    ? byte_at
                                    : mod.EmitBin(cur, dxil::Bin::Add, byte_at, mod.I32(4u * k));
                                mod.EmitStore(cur, lds_dword_at(at),
                                              read_vgpr_at(cur, inst, *flat->data, k));
                            }
                        }
                    } else if (flat->dst.has_value()) {
                        if (d16 || name.find("_ubyte") != std::string_view::npos ||
                            name.find("_sbyte") != std::string_view::npos ||
                            name.find("_ushort") != std::string_view::npos ||
                            name.find("_sshort") != std::string_view::npos) {
                            // One byte or one short out of the dword the address
                            // names, widened or merged into the half the suffix
                            // asks for.
                            dxil::V field = mod.EmitBin(
                                cur, dxil::Bin::LShr, mod.EmitLoad(cur, lds_dword_at(byte_at)),
                                narrow_sh);
                            if (is_sbyte) {
                                const dxil::V k = mod.I32(24u);
                                field = mod.EmitBin(cur, dxil::Bin::AShr,
                                                    mod.EmitBin(cur, dxil::Bin::Shl, field, k), k);
                            } else {
                                field = mod.EmitBin(cur, dxil::Bin::And, field,
                                                    mod.I32((1u << narrow_bits) - 1u));
                            }
                            if (d16) {
                                const dxil::V old = read_op(cur, inst, *flat->dst);
                                field = d16_merge(old, field, high);
                            }
                            write_results(inst, {field});
                        } else {
                            std::vector<dxil::V> vals;
                            for (uint32_t k = 0; k < width_count; ++k) {
                                const dxil::V at = (k == 0u)
                                    ? byte_at
                                    : mod.EmitBin(cur, dxil::Bin::Add, byte_at, mod.I32(4u * k));
                                vals.push_back(mod.EmitLoad(cur, lds_dword_at(at)));
                            }
                            write_results(inst, vals);
                        }
                    }
                } else if (name.starts_with("global_") || flat_space) {
                    // The global memory is one raw buffer of the root
                    // signature (a UAV for a store or an atomic, an SRV for
                    // a load); the register it sits at is the console's
                    // global memory resource.
                    constexpr uint32_t kGlobalSlot = 0u;
                    const auto address = [&]() -> dxil::V {
                        dxil::V at = mod.I32(static_cast<uint32_t>(flat->offset));
                        if (flat->saddr.has_value() &&
                            flat->saddr->kind == Operand::Kind::Scalar &&
                            flat->saddr->code != kOperandNull) {
                            at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                             read_op(cur, inst, *flat->saddr));
                        }
                        if (flat->addr.has_value()) {
                            at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                             read_op(cur, inst, *flat->addr));
                        }
                        return at;
                    };
                    if (is_atomic) {
                        // The opcode of an atomic form, which both spellings
                        // name after their own `_atomic_` prefix.
                        const std::string_view op = name.substr(name.find("_atomic_") + 8u);
                        uint32_t code = 0u;
                        const bool cmpswap = op.starts_with("cmpswap");
                        if (cmpswap) {
                            record_binding(7u, 11u, kGlobalSlot);  // UAV
                            const dxil::V h = make_handle(cur, 1, kGlobalSlot, nullptr, nullptr);
                            const dxil::V comparand = read_vgpr_at(cur, inst, *flat->data, 0);
                            const dxil::V value = read_vgpr_at(cur, inst, *flat->data, 1);
                            const dxil::V old = mod.EmitCall(
                                cur, ensure_atomic_cmpxchg(),
                                {mod.I32(79), h, address(), mod.Undef(i32_t), mod.Undef(i32_t),
                                 comparand, value});
                            write_results(inst, {old});
                        } else if (AtomicBinOpCode(op, code)) {
                            record_binding(7u, 11u, kGlobalSlot);  // UAV
                            const dxil::V h = make_handle(cur, 1, kGlobalSlot, nullptr, nullptr);
                            dxil::V value = read_vgpr_at(cur, inst, *flat->data, 0);
                            if (op == "sub" || op == "csub") {
                                value = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(0), value);
                            } else if (op == "inc") {
                                value = mod.EmitBin(cur, dxil::Bin::Add, value, mod.I32(1));
                            } else if (op == "dec") {
                                value = mod.EmitBin(cur, dxil::Bin::Sub, value, mod.I32(1));
                            }
                            const dxil::V old = mod.EmitCall(
                                cur, ensure_atomic_binop(),
                                {mod.I32(78), h, mod.I32(code), address(), mod.Undef(i32_t),
                                 mod.Undef(i32_t), value});
                            write_results(inst, {old});
                        }
                    } else if (is_store) {
                        record_binding(7u, 11u, kGlobalSlot);  // UAV
                        const dxil::V h = make_handle(cur, 1, kGlobalSlot, nullptr, nullptr);
                        uint32_t count = 1;
                        uint32_t align = 4;
                        uint8_t mask = 0xF;
                        dxil::V store_value{};
                        bool has_store_value = false;
                        if (name.find("d16") != std::string_view::npos) {
                            // `store_{byte,short}_d16_hi`: the high half of the
                            // source register, cut to the store's width.
                            const bool is_short = name.find("short") != std::string_view::npos;
                            const bool high = name.find("_d16_hi") != std::string_view::npos;
                            align = is_short ? 2u : 1u;
                            mask = is_short ? 0x3u : 0x1u;
                            store_value = d16_store_value(
                                flat->data.has_value()
                                    ? read_vgpr_at(cur, inst, *flat->data, 0)
                                    : mod.I32(0),
                                is_short, high);
                            has_store_value = true;
                        } else if (name.find("_byte") != std::string_view::npos) {
                            align = 1;
                            mask = 0x1;
                        } else if (name.find("_short") != std::string_view::npos) {
                            align = 2;
                            mask = 0x3;
                        } else {
                            if (name.find("dwordx2") != std::string_view::npos) count = 2;
                            else if (name.find("dwordx3") != std::string_view::npos) count = 3;
                            else if (name.find("dwordx4") != std::string_view::npos) count = 4;
                            // Each dword of a multi-dword store is its own
                            // one-component store; the mask stays the
                            // four-byte width so each one writes a full dword.
                        }
                        for (uint32_t k = 0; k < count; ++k) {
                            const dxil::V at = (k == 0u)
                                                  ? address()
                                                  : mod.EmitBin(cur, dxil::Bin::Add, address(),
                                                                mod.I32(4u * k));
                            if (store_mask_bytes(mask) == 4u) {
                                store_raw_dword(cur, h, at,
                                                read_vgpr_at(cur, inst, *flat->data, k), align);
                            } else {
                                // A narrow store hands over one component per
                                // masked byte, which is what dxil.dll checks
                                // the write mask against.  The widths this path
                                // can name are one byte, two bytes and the whole
                                // dword.
                                store_raw_narrow(cur, h, at,
                                                 has_store_value
                                                     ? store_value
                                                     : read_vgpr_at(cur, inst, *flat->data, 0),
                                                 *store_mask_bytes(mask), align);
                            }
                        }
                    } else if (flat->dst.has_value()) {
                        // The console's global memory is one raw buffer at
                        // register 0 of the UAV class, the same resource the
                        // global stores and atomics write: a load through the
                        // read-only view would miss a store or atomic the
                        // same program made (issue #572).
                        record_binding(7u, 11u, kGlobalSlot);  // UAV
                        const dxil::V h = make_handle(cur, 1, kGlobalSlot, nullptr, nullptr);
                        const dxil::V at = address();
                        uint32_t count = 1;
                        if (name.find("dwordx2") != std::string_view::npos) count = 2;
                        else if (name.find("dwordx3") != std::string_view::npos) count = 3;
                        else if (name.find("dwordx4") != std::string_view::npos) count = 4;
                        std::vector<dxil::V> vals = load_raw_dwords(cur, h, at, count);
                        if (name.find("d16") != std::string_view::npos) {
                            // A 16-bit-packed load reads a byte or a short at
                            // the byte address and merges it into the half of
                            // the destination the suffix names.
                            const bool is_short = name.find("short") != std::string_view::npos;
                            const bool high = name.find("_d16_hi") != std::string_view::npos;
                            const bool is_sbyte =
                                name.find("_sbyte") != std::string_view::npos;
                            const dxil::V field =
                                d16_load_field(vals[0], at, is_short, is_sbyte);
                            const dxil::V old = read_op(cur, inst, *flat->dst);
                            vals = {d16_merge(old, field, high)};
                        } else if (name.find("_ubyte") != std::string_view::npos) {
                            const dxil::V byte = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, byte, mod.I32(3u));
                            vals = {mod.EmitBin(cur, dxil::Bin::LShr, vals[0], sh)};
                        } else if (name.find("_sbyte") != std::string_view::npos) {
                            const dxil::V byte = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, byte, mod.I32(3u));
                            const dxil::V x = mod.EmitBin(cur, dxil::Bin::LShr, vals[0], sh);
                            const dxil::V k = mod.I32(24);
                            const dxil::V t = mod.EmitBin(cur, dxil::Bin::Shl, x, k);
                            vals = {mod.EmitBin(cur, dxil::Bin::AShr, t, k)};
                        } else if (name.find("_ushort") != std::string_view::npos) {
                            const dxil::V half = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, half, mod.I32(3u));
                            const dxil::V t = mod.EmitBin(cur, dxil::Bin::LShr, vals[0], sh);
                            vals = {mod.EmitBin(cur, dxil::Bin::And, t, mod.I32(0xFFFFu))};
                        } else if (name.find("_sshort") != std::string_view::npos) {
                            const dxil::V half = mod.EmitBin(cur, dxil::Bin::And, at, mod.I32(3u));
                            const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, half, mod.I32(3u));
                            const dxil::V t = mod.EmitBin(cur, dxil::Bin::LShr, vals[0], sh);
                            const dxil::V m = mod.EmitBin(cur, dxil::Bin::And, t, mod.I32(0xFFFFu));
                            const dxil::V k = mod.I32(16);
                            const dxil::V s = mod.EmitBin(cur, dxil::Bin::Shl, m, k);
                            vals = {mod.EmitBin(cur, dxil::Bin::AShr, s, k)};
                        }
                        write_results(inst, vals);
                    }
                } else if (name.starts_with("scratch_")) {
                    // The per-thread private spill space: the byte the access
                    // is at is the spill base the scalar address names, the
                    // per-thread offset the vector address holds and the
                    // immediate offset.
                    {
                        dxil::V at = mod.I32(static_cast<uint32_t>(flat->offset));
                        if (flat->saddr.has_value() &&
                            flat->saddr->kind == Operand::Kind::Scalar &&
                            flat->saddr->code != kOperandNull) {
                            at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                             read_op(cur, inst, *flat->saddr));
                        }
                        if (flat->addr.has_value()) {
                            at = mod.EmitBin(cur, dxil::Bin::Add, at,
                                             read_op(cur, inst, *flat->addr));
                        }
                        // The 16-bit-packed forms write or read one half of a
                        // dword and keep the other half, so a load reads the
                        // destination it is about to merge into.
                        if (name.find("d16") != std::string_view::npos) {
                            const bool high = name.find("_d16_hi") != std::string_view::npos;
                            const bool is_short = name.find("short") != std::string_view::npos;
                            const bool is_sbyte =
                                name.find("_sbyte") != std::string_view::npos;
                            if (name.find("_store_") != std::string_view::npos) {
                                const dxil::V src = flat->data.has_value()
                                                        ? read_vgpr_at(cur, inst, *flat->data, 0)
                                                        : mod.I32(0);
                                scratch_store(is_short ? "scratch_store_ushort"
                                                       : "scratch_store_ubyte",
                                              at, {d16_store_value(src, is_short, high)});
                            } else if (flat->dst.has_value()) {
                                const std::vector<dxil::V> raw =
                                    scratch_load(inst, "scratch_load_dword", at);
                                const dxil::V field =
                                    d16_load_field(raw[0], at, is_short, is_sbyte);
                                const dxil::V old = read_op(cur, inst, *flat->dst);
                                write_results(inst, {d16_merge(old, field, high)});
                            }
                        } else if (name.find("_store_") != std::string_view::npos) {
                            const uint32_t count = flat->data.has_value()
                                                       ? static_cast<uint32_t>(flat->data->dwords)
                                                       : 0u;
                            std::vector<dxil::V> vals;
                            vals.reserve(count);
                            for (uint32_t k = 0; k < count; ++k) {
                                vals.push_back(read_vgpr_at(cur, inst, *flat->data, k));
                            }
                            scratch_store(name, at, vals);
                        } else {
                            write_results(inst, scratch_load(inst, name, at));
                        }
                    }
                }
            } else if (const auto* valu = std::get_if<ValuFields>(&inst.fields)) {
                // A DPP modifier rewrites the first source before the operation
                // runs, so it is prepared here and taken away again once the
                // instruction has been lowered.
                dpp_override.reset();
                if (const Status dpp_status = prepare_dpp(cur, inst, *valu); !dpp_status.ok()) {
                    return dpp_status;
                }
                if (name == "v_mov_b32" && !valu->src.empty()) {
                    assign_first_write(inst, read_op(cur, inst, valu->src[0]));
                } else if ((name == "v_movrels_b32" || name == "v_movreld_b32" ||
                            name == "v_movrelsd_b32" || name == "v_movrelsd_2_b32" ||
                            name == "v_swaprel_b32") &&
                           valu->dst.has_value() && !valu->src.empty()) {
                    // The vector sibling of the relative scalar moves: the VGPR
                    // the operand names plus the index in M0, and the `sd` forms
                    // read through it and write through it.  `_2` counts its
                    // index in register pairs, and `v_swaprel_b32` trades the two
                    // registers the index reaches (stage F39).
                    const uint32_t stride = name == "v_movrelsd_2_b32" ? 2u : 1u;
                    const bool reads = name == "v_movrels_b32" || name == "v_movrelsd_b32" ||
                                       name == "v_movrelsd_2_b32" || name == "v_swaprel_b32";
                    const bool writes = name == "v_movreld_b32" || name == "v_movrelsd_b32" ||
                                        name == "v_movrelsd_2_b32" || name == "v_swaprel_b32";
                    const uint32_t src_base = static_cast<uint32_t>(valu->src[0].code);
                    const uint32_t dst_base = static_cast<uint32_t>(valu->dst->code);
                    const dxil::V moved = reads
                                              ? rel_read(inst, Reg::Kind::V, src_base, stride, 0u)
                                              : read_op(cur, inst, valu->src[0]);
                    if (name == "v_swaprel_b32") {
                        // Both registers trade their values, so every write of the
                        // instruction is decided against both indexes at once: an
                        // overlap between the two ranges would otherwise have the
                        // second walk overwrite the first.
                        const dxil::V index = rel_index_of(inst, stride);
                        const dxil::V other = rel_read(inst, Reg::Kind::V, dst_base, stride, 0u);
                        std::map<uint8_t, dxil::V> held;
                        for (const auto& [r, sv] : inst.reads) {
                            if (r.kind == Reg::Kind::V) held[r.index] = get_val(sv, i32_t);
                        }
                        for (const auto& [r, sv] : inst.writes) {
                            if (r.kind != Reg::Kind::V) continue;
                            const auto old = held.find(r.index);
                            const dxil::V was =
                                (old == held.end()) ? mod.I32(0u) : old->second;
                            dxil::V value = was;
                            if (r.index >= src_base) {
                                value = mod.EmitSelect(
                                    cur,
                                    mod.EmitCmp(cur, dxil::pred::kEq, index,
                                                mod.I32(r.index - src_base)),
                                    other, value);
                            }
                            if (r.index >= dst_base) {
                                value = mod.EmitSelect(
                                    cur,
                                    mod.EmitCmp(cur, dxil::pred::kEq, index,
                                                mod.I32(r.index - dst_base)),
                                    moved, value);
                            }
                            val_map[sv] = value;
                        }
                    } else if (writes) {
                        rel_write(inst, Reg::Kind::V, dst_base, stride, 0u, moved);
                    } else {
                        assign_first_write(inst, moved);
                    }
                } else if ((name == "v_permlane16_b32" || name == "v_permlanex16_b32") &&
                           valu->src.size() >= 3 && valu->dst.has_value()) {
                    // The two selector sources as one 64-bit selector: a 4-bit
                    // lane number per lane of the row, the low half of the pair
                    // naming the first eight lanes and the high half the rest.
                    // This is `PermLaneSource` in `rdna2_isa.cpp` over lane
                    // numbers only known at run time, so the two have to be
                    // changed together.
                    const bool cross = name == "v_permlanex16_b32";
                    const dxil::V lo = read_op(cur, inst, valu->src[1]);
                    const dxil::V hi = read_op(cur, inst, valu->src[2]);
                    const dxil::V lane = guest_lane_at(cur);
                    const dxil::V pos = mod.EmitBin(cur, dxil::Bin::And, lane, mod.I32(15u));
                    const dxil::V first_half =
                        mod.EmitCmp(cur, dxil::pred::kUltI, pos, mod.I32(8u));
                    const dxil::V packed = mod.EmitSelect(cur, first_half, lo, hi);
                    const dxil::V shift = mod.EmitBin(
                        cur, dxil::Bin::Mul,
                        mod.EmitBin(cur, dxil::Bin::And, pos, mod.I32(7u)), mod.I32(4u));
                    const dxil::V nibble = mod.EmitBin(
                        cur, dxil::Bin::And,
                        mod.EmitBin(cur, dxil::Bin::LShr, packed, shift), mod.I32(15u));
                    dxil::V row = mod.EmitBin(cur, dxil::Bin::And, lane, mod.I32(~15u));
                    if (cross) row = mod.EmitBin(cur, dxil::Bin::Xor, row, mod.I32(16u));
                    dxil::V src = mod.EmitBin(cur, dxil::Bin::Or, row, nibble);
                    if (emulate_wave64) {
                        // The row the control names is one of the two rows of
                        // the destination lane's own 32-lane half, so the host
                        // lane is the low five bits of the guest lane.
                        src = mod.EmitBin(cur, dxil::Bin::And, src,
                                          mod.I32(kWave64HalfLanes - 1u));
                    }
                    // The two selector bits of `op_sel` are the form's own: the
                    // first fetches an inactive lane and the second asks for a
                    // zero where the control reaches past the row it selects
                    // from.
                    const bool fi = (valu->opsel & 1u) != 0u;
                    const bool bound_ctrl = ((valu->opsel >> 1) & 1u) != 0u;
                    // Reads of the permuted source and of the destination the
                    // value falls back to, taken before either is handed on: the
                    // two calls emit IR, so their order in an argument list
                    // would not be the order they are written in.
                    const dxil::V source = read_op(cur, inst, valu->src[0]);
                    const dxil::V own = read_op(cur, inst, *valu->dst);
                    assign_first_write(inst, permuted_value(
                        cur, source, src, mod.Bool(true), mod.Bool(true), fi, bound_ctrl, own));
                } else if ((name == "v_add_nc_u32" || name == "v_add_nc_i32") &&
                           valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Add, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1])));
                } else if ((name == "v_sub_nc_u32" || name == "v_sub_nc_i32") &&
                           valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Sub, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1])));
                } else if (name == "v_subrev_nc_u32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Sub, read_op(cur, inst, valu->src[1]), read_op(cur, inst, valu->src[0])));
                } else if ((name == "v_mul_lo_u32" || name == "v_mul_lo_i32") &&
                           valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Mul, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1])));
                } else if (name == "v_and_b32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1])));
                } else if (name == "v_or_b32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Or, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1])));
                } else if (name == "v_xor_b32" && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Xor, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1])));
                } else if (name == "v_add_f32" && valu->src.size() >= 2) {
                    const dxil::V sum = mod.EmitBin(
                        cur, dxil::Bin::Add, read_f32(cur, inst, valu->src[0]), read_f32(cur, inst, valu->src[1]));
                    assign_first_write(inst, f32_result(inst, sum));
                } else if (name == "v_sub_f32" && valu->src.size() >= 2) {
                    const dxil::V diff = mod.EmitBin(
                        cur, dxil::Bin::Sub, read_f32(cur, inst, valu->src[0]), read_f32(cur, inst, valu->src[1]));
                    assign_first_write(inst, f32_result(inst, diff));
                } else if (name == "v_mul_f32" && valu->src.size() >= 2) {
                    const dxil::V prod = mod.EmitBin(
                        cur, dxil::Bin::Mul, read_f32(cur, inst, valu->src[0]), read_f32(cur, inst, valu->src[1]));
                    assign_first_write(inst, f32_result(inst, prod));
                } else if ((name == "v_fma_f32" || name == "v_mad_f32" || name == "v_madak_f32" || name == "v_madmk_f32") &&
                           valu->src.size() >= 3) {
                    const dxil::V prod = mod.EmitBin(
                        cur, dxil::Bin::Mul, read_f32(cur, inst, valu->src[0]), read_f32(cur, inst, valu->src[1]));
                    const dxil::V fma = mod.EmitBin(
                        cur, dxil::Bin::Add, prod, read_f32(cur, inst, valu->src[2]));
                    assign_first_write(inst, f32_result(inst, fma));
                } else if ((name == "v_add_co_u32" || name == "v_add_co_ci_u32" ||
                            name == "v_sub_co_u32" || name == "v_sub_co_ci_u32" ||
                            name == "v_subrev_co_u32" || name == "v_subrev_co_ci_u32") &&
                           valu->src.size() >= 2) {
                    // The `_co_` forms write the 32-bit result and the carry it
                    // left, which VCC (or the VOP3b form's own scalar
                    // destination) holds as a mask.  The `_co_ci_` forms take
                    // the carry the previous step left as an extra source.
                    const bool add = name.find("add") != std::string_view::npos;
                    const bool reverse = name.find("subrev") != std::string_view::npos;
                    const bool with_carry_in = name.find("_co_ci_") != std::string_view::npos;
                    dxil::V lhs = read_op(cur, inst, valu->src[0]);
                    dxil::V rhs = read_op(cur, inst, valu->src[1]);
                    if (reverse) std::swap(lhs, rhs);
                    dxil::V carry_in = mod.Bool(false);
                    if (with_carry_in && valu->src.size() >= 3) {
                        const dxil::V bit = mod.EmitBin(
                            cur, dxil::Bin::And, read_op(cur, inst, valu->src[2]), mod.I32(1u));
                        carry_in = mod.EmitCmp(cur, dxil::pred::kNe, bit, mod.I32(0));
                    }
                    dxil::V carry_out{};
                    const dxil::V result = add_sub_carry(add, lhs, rhs, carry_in, carry_out);
                    assign_first_write(inst, result);
                    if (valu->carry.has_value()) {
                        assign_carry_write(inst, *valu->carry, carry_out);
                    } else {
                        // The two-source encodings have no scalar destination
                        // field: the carry goes to VCC, which is what the ISA
                        // names for them.
                        assign_carry_write(inst, Operand::Scalar(kOperandVcc, 1u), carry_out);
                    }
                } else if (name == "v_subrev_f32" && valu->src.size() >= 2) {
                    const dxil::V diff = mod.EmitBin(
                        cur, dxil::Bin::Sub, read_f32(cur, inst, valu->src[1]), read_f32(cur, inst, valu->src[0]));
                    assign_first_write(inst, f32_result(inst, diff));
                } else if ((name == "v_mul_i32_i24" || name == "v_mul_u32_u24") && valu->src.size() >= 2) {
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Mul, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1])));
                } else if ((name == "v_mad_u32_u24" || name == "v_mad_i32_i24") && valu->src.size() >= 3) {
                    const dxil::V prod = mod.EmitBin(
                        cur, dxil::Bin::Mul, read_op(cur, inst, valu->src[0]), read_op(cur, inst, valu->src[1]));
                    assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Add, prod, read_op(cur, inst, valu->src[2])));
                } else if ((name == "v_lshlrev_b32" || name == "v_lshrrev_b32" || name == "v_ashrrev_i32") && valu->src.size() >= 2) {
                    const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, valu->src[0]), mod.I32(31u));
                    const dxil::V val = read_op(cur, inst, valu->src[1]);
                    const dxil::Bin bop = (name == "v_lshlrev_b32")
                                              ? dxil::Bin::Shl
                                              : (name == "v_lshrrev_b32" ? dxil::Bin::LShr : dxil::Bin::AShr);
                    assign_first_write(inst, mod.EmitBin(cur, bop, val, sh));
                } else if ((name == "v_lshlrev_b64" || name == "v_lshrrev_b64" ||
                            name == "v_ashrrev_i64") &&
                           valu->src.size() >= 2) {
                    // A 64-bit pair shifted by the low six bits of the count:
                    // `v_lshlrev_b64` brings zeros in from the right,
                    // `v_lshrrev_b64` shifts them in from the left, and
                    // `v_ashrrev_i64` copies the sign bit, which is the whole
                    // difference between the last two.
                    const dxil::V amount = mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, valu->src[0]), mod.I32(63u));
                    const dxil::V shift = mod.EmitCast(cur, dxil::Cast::ZExt, amount, i64_t);
                    const dxil::V value = read64_bits(inst, valu->src[1]);
                    const dxil::Bin bop = (name == "v_lshlrev_b64")
                                              ? dxil::Bin::Shl
                                              : (name == "v_lshrrev_b64" ? dxil::Bin::LShr
                                                                         : dxil::Bin::AShr);
                    write64_bits(inst, mod.EmitBin(cur, bop, value, shift));
                    use_int64 = true;
                } else if ((name == "v_bfe_u32" || name == "v_bfe_i32") && valu->src.size() >= 3) {
                    const dxil::V a = read_op(cur, inst, valu->src[0]);
                    const dxil::V off = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, valu->src[1]), mod.I32(31u));
                    const dxil::V w = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, valu->src[2]), mod.I32(31u));
                    const dxil::V w_zero = mod.EmitCmp(cur, dxil::pred::kEq, w, mod.I32(0));
                    const dxil::V sh_left = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(32u), w);
                    const dxil::V shifted = mod.EmitBin(cur, dxil::Bin::LShr, a, off);
                    const dxil::V up = mod.EmitBin(cur, dxil::Bin::Shl, shifted, sh_left);
                    const dxil::V down = mod.EmitBin(cur, (name == "v_bfe_i32") ? dxil::Bin::AShr : dxil::Bin::LShr, up, sh_left);
                    assign_first_write(inst, mod.EmitSelect(cur, w_zero, mod.I32(0), down));
                } else if (name == "v_bfi_b32" && valu->src.size() >= 3) {
                    const dxil::V m = read_op(cur, inst, valu->src[0]);
                    const dxil::V t = read_op(cur, inst, valu->src[1]);
                    const dxil::V f = read_op(cur, inst, valu->src[2]);
                    const dxil::V nm = mod.EmitBin(cur, dxil::Bin::Xor, m, mod.I32(UINT32_MAX));
                    assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Or, mod.EmitBin(cur, dxil::Bin::And, m, t), mod.EmitBin(cur, dxil::Bin::And, nm, f)));
                } else if ((name == "v_alignbit_b32" || name == "v_alignbyte_b32") && valu->src.size() >= 3) {
                    const dxil::V hi = read_op(cur, inst, valu->src[0]);
                    const dxil::V lo = read_op(cur, inst, valu->src[1]);
                    // `v_alignbyte_b32` counts bytes where `v_alignbit_b32`
                    // counts bits.
                    dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, valu->src[2]), mod.I32(31u));
                    if (name == "v_alignbyte_b32") {
                        sh = mod.EmitBin(cur, dxil::Bin::Shl,
                                         mod.EmitBin(cur, dxil::Bin::And, sh, mod.I32(3u)),
                                         mod.I32(3u));
                    }
                    const dxil::V inv = mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(32u), sh);
                    const dxil::V p1 = mod.EmitBin(cur, dxil::Bin::LShr, lo, sh);
                    const dxil::V p2 = mod.EmitSelect(cur, mod.EmitCmp(cur, dxil::pred::kEq, sh, mod.I32(0)), mod.I32(0), mod.EmitBin(cur, dxil::Bin::Shl, hi, inv));
                    assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Or, p1, p2));
                } else if ((name == "v_min_f32" || name == "v_max_f32") && valu->src.size() >= 2) {
                    const dxil::V res = max_min(read_f32(cur, inst, valu->src[0]),
                                                read_f32(cur, inst, valu->src[1]),
                                                name == "v_max_f32");
                    assign_first_write(inst, f32_result(inst, res));
                } else if ((name == "v_min3_f32" || name == "v_max3_f32" || name == "v_med3_f32") &&
                           valu->src.size() >= 3) {
                    const dxil::V a = read_f32(cur, inst, valu->src[0]);
                    const dxil::V b = read_f32(cur, inst, valu->src[1]);
                    const dxil::V c = read_f32(cur, inst, valu->src[2]);
                    dxil::V res{};
                    if (name == "v_med3_f32") {
                        res = med3(a, b, c);
                    } else {
                        const bool max = name == "v_max3_f32";
                        res = max_min(max_min(a, b, max), c, max);
                    }
                    assign_first_write(inst, f32_result(inst, res));
                } else if ((name == "v_min_i32" || name == "v_max_i32" || name == "v_min_u32" || name == "v_max_u32") && valu->src.size() >= 2) {
                    const dxil::V a = read_op(cur, inst, valu->src[0]);
                    const dxil::V c = read_op(cur, inst, valu->src[1]);
                    const uint8_t p = (name == "v_min_u32") ? dxil::pred::kUltI
                                      : (name == "v_max_u32" ? dxil::pred::kUgtI
                                                             : (name == "v_min_i32" ? dxil::pred::kSlt : dxil::pred::kSgt));
                    assign_first_write(inst, mod.EmitSelect(cur, mod.EmitCmp(cur, p, a, c), a, c));
                } else if ((name == "v_rcp_f32" || name == "v_rcp_iflag_f32") && !valu->src.empty()) {
                    const dxil::V res = mod.EmitBin(cur, dxil::Bin::SDiv, mod.F32Bits(0x3F800000u), read_f32(cur, inst, valu->src[0]));
                    assign_first_write(inst, f32_result(inst, res));
                } else if (name == "v_fract_f32" && !valu->src.empty()) {
                    assign_first_write(
                        inst, f32_result(inst, fract_f32(read_f32(cur, inst, valu->src[0]),
                                                         1.0f, 0.99999994f)));
                } else if ((name == "v_rsq_f32" || name == "v_sqrt_f32" || name == "v_log_f32" || name == "v_exp_f32" ||
                            name == "v_trunc_f32" || name == "v_floor_f32" || name == "v_ceil_f32" ||
                            name == "v_rndne_f32" || name == "v_sin_f32" || name == "v_cos_f32") && !valu->src.empty()) {
                    // The sines and cosines take their angle in turns, as the
                    // hardware does, and the host's take radians.
                    const dxil::V a = read_f32(cur, inst, valu->src[0]);
                    dxil::V res{};
                    if (name == "v_sin_f32" || name == "v_cos_f32") {
                        res = trig_turns(a, name == "v_cos_f32");
                    } else {
                        uint32_t op_id = 24u;
                        if (name == "v_rsq_f32") op_id = 25u;
                        else if (name == "v_sqrt_f32") op_id = 24u;
                        else if (name == "v_log_f32") op_id = 23u;
                        else if (name == "v_exp_f32") op_id = 21u;
                        else if (name == "v_trunc_f32") op_id = 29u;
                        else if (name == "v_floor_f32") op_id = 27u;
                        else if (name == "v_ceil_f32") op_id = 28u;
                        else if (name == "v_rndne_f32") op_id = 26u;
                        res = mod.EmitCall(cur, ensure_unary_f32(), {mod.I32(op_id), a});
                    }
                    assign_first_write(inst, f32_result(inst, res));
                } else if ((name == "v_cvt_i32_f32" || name == "v_cvt_u32_f32") && !valu->src.empty()) {
                    const dxil::Cast cop = (name == "v_cvt_u32_f32") ? dxil::Cast::FpToUi : dxil::Cast::FpToSi;
                    assign_first_write(inst, mod.EmitCast(cur, cop, read_f32(cur, inst, valu->src[0]), i32_t));
                } else if ((name == "v_cvt_f32_i32" || name == "v_cvt_f32_u32") && !valu->src.empty()) {
                    const dxil::Cast cop = (name == "v_cvt_f32_i32") ? dxil::Cast::SiToFp : dxil::Cast::UiToFp;
                    const dxil::V f = mod.EmitCast(cur, cop, read_op(cur, inst, valu->src[0]), f32_t);
                    assign_first_write(inst, f32_result(inst, f));
                } else if (name.rfind("v_cvt_f32_ubyte", 0) == 0 && !valu->src.empty()) {
                    const uint32_t byte_idx = static_cast<uint32_t>(name.back() - '0') & 3u;
                    const dxil::V shifted = mod.EmitBin(cur, dxil::Bin::LShr, read_op(cur, inst, valu->src[0]), mod.I32(byte_idx * 8u));
                    const dxil::V masked = mod.EmitBin(cur, dxil::Bin::And, shifted, mod.I32(0xFFu));
                    const dxil::V f = mod.EmitCast(cur, dxil::Cast::UiToFp, masked, f32_t);
                    assign_first_write(inst, f32_result(inst, f));
                } else if (name == "v_cvt_f16_f32" && !valu->src.empty()) {
                    assign_first_write(inst, mod.EmitCall(cur, ensure_legacy_f32_to_f16(), {mod.I32(130u), read_f32(cur, inst, valu->src[0])}));
                } else if (name == "v_cvt_f32_f16" && !valu->src.empty()) {
                    const dxil::V f = mod.EmitCall(cur, ensure_legacy_f16_to_f32(), {mod.I32(131u), read_op(cur, inst, valu->src[0])});
                    assign_first_write(inst, f32_result(inst, f));
                } else if (name == "v_pack_b32_f16" && valu->src.size() >= 2) {
                    // The low 16 bits of each source, side by side: the first
                    // source's in the low half and the second's in the high.
                    const dxil::V low = mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, valu->src[0]), mod.I32(0xFFFFu));
                    const dxil::V high = mod.EmitBin(
                        cur, dxil::Bin::And, read_op(cur, inst, valu->src[1]), mod.I32(0xFFFFu));
                    assign_first_write(inst, mod.EmitBin(
                        cur, dxil::Bin::Or, low,
                        mod.EmitBin(cur, dxil::Bin::Shl, high, mod.I32(16u))));
                } else if (name == "v_cndmask_b32" && valu->src.size() >= 3) {
                    const dxil::V m = reg_bits(read_op(cur, inst, valu->src[2]));
                    const dxil::V cond = mod.EmitCmp(cur, dxil::pred::kNe, m, mod.I32(0));
                    assign_first_write(inst, mod.EmitSelect(cur, cond, reg_bits(read_op(cur, inst, valu->src[1])), reg_bits(read_op(cur, inst, valu->src[0]))));
                } else if ((name == "v_interp_p1ll_f16" || name == "v_interp_p1lv_f16" ||
                            name == "v_interp_p2_f16") &&
                           !valu->src.empty() &&
                           valu->src[0].kind == Operand::Kind::Attr) {
                    // The half-precision interpolation forms decode as VOP3,
                    // with the attribute in the first source slot. A pixel
                    // program reads the interpolated attribute at the pixel,
                    // converts it to f16 and writes it into the low or high
                    // half of the destination, keeping the other half.
                    if (program.stage != HwStage::Ps) {
                        record_unsupported(name);
                        for (const auto& [r, sv] : inst.writes) {
                            val_map[sv] = mod.I32(0);
                        }
                    } else {
                        const Operand attr = valu->src[0];
                        const uint32_t id = input_element(attr.code, 2u);
                        const dxil::V val = mod.EmitCall(
                            cur, ensure_load_input(),
                            {mod.I32(4), mod.I32(id), mod.I32(0), mod.I8(attr.chan),
                             mod.Undef(i32_t)});
                        const dxil::V bits = mod.EmitBin(
                            cur, dxil::Bin::And, to_f16(val), mod.I32(0xFFFFu));
                        const dxil::V old = inst.writes.empty()
                                                ? mod.I32(0)
                                                : reg_bits(read_op(
                                                      cur, inst,
                                                      Operand::Vector(
                                                          static_cast<uint8_t>(
                                                              inst.writes[0].first.index),
                                                          1)));
                        const dxil::V placed = attr.high
                                                   ? mod.EmitBin(cur, dxil::Bin::Shl, bits,
                                                                 mod.I32(16))
                                                   : bits;
                        const dxil::V keep = mod.I32(attr.high ? 0x0000FFFFu
                                                               : 0xFFFF0000u);
                        assign_first_write(
                            inst, mod.EmitBin(cur, dxil::Bin::Or, placed,
                                              mod.EmitBin(cur, dxil::Bin::And, old, keep)));
                    }
                } else if ((name.rfind("v_cmp_", 0) == 0 || name.rfind("v_cmpx_", 0) == 0) &&
                           valu->src.size() >= 2 &&
                           // The class compares take a class mask in their second
                           // source, not a second value, so they belong to the
                           // 64-bit handler below: read here, `is_f64` would take
                           // the mask for the high half of a pair and compare the
                           // value against it.
                           name.find("_class_") == std::string_view::npos) {
                    const bool is_f64 = name.find("_f64") != std::string_view::npos;
                    const bool is_f32 = name.find("_f32") != std::string_view::npos;
                    const bool is_f16 = name.find("_f16") != std::string_view::npos;
                    // `_f16` is a float family: a half compare answers float
                    // semantics, not the integer equality its operand width
                    // would suggest.
                    const bool is_float = CompareNameIsFloat(name);
                    // The 16-bit integer families read one half of the source
                    // each, extended before the compare.
                    const bool is_16int = !is_float &&
                                          (name.find("_i16") != std::string_view::npos ||
                                           name.find("_u16") != std::string_view::npos);
                    // The 64-bit integer predicates compare a register pair as
                    // one value.  `_i64` orders it signed and `_u64` unsigned,
                    // which is the only difference between the two families.
                    const std::optional<I64Compare> i64_pred = I64CompareOf(name);
                    const bool is_64int = i64_pred.has_value();
                    // The compare form the name names.  A form this table did
                    // not name used to keep the integer-equality default, which
                    // on a float compare is an integer predicate dxil.dll refuses
                    // outright ("Invalid predicate in FCmp instruction!") and on
                    // an integer one a silently wrong equality test.
                    const std::optional<CmpForm> form = CompareFormOf(name);
                    const bool is_signed_int = CompareNameIsSignedInt(name);
                    uint8_t p = dxil::pred::kEq;
                    if (!form.has_value()) {
                        // An unnamed form: record it and hold the mask clear,
                        // matching how the other named-but-unlowered forms
                        // degrade (recorded, then a false scalar compare).
                        record_unsupported(name);
                        const dxil::V mask = mod.I32(0);
                        for (const auto& [r, sv] : inst.writes) {
                            val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mask;
                        }
                        continue;
                    }
                    p = CompareFormPredicateOf(*form, is_float, is_signed_int);
                    if (*form == CmpForm::kAlwaysFalse || *form == CmpForm::kAlwaysTrue) {
                        // The always-false and always-true forms name no
                        // comparison of their operands at all: the mask they
                        // write is all-clear or all-set.
                        const dxil::V cond = mod.Bool(*form == CmpForm::kAlwaysTrue);
                        const dxil::V mask =
                            mod.EmitSelect(cur, cond, mod.I32(UINT32_MAX), mod.I32(0));
                        for (const auto& [r, sv] : inst.writes) {
                            val_map[sv] = mask;
                        }
                        continue;
                    }
                    dxil::V lhs{};
                    dxil::V rhs{};
                    if (is_f64) {
                        lhs = mod.EmitCast(cur, dxil::Cast::Bitcast, read64_bits(inst, valu->src[0]), f64_t);
                        rhs = mod.EmitCast(cur, dxil::Cast::Bitcast, read64_bits(inst, valu->src[1]), f64_t);
                        use_doubles = true;
                        use_int64 = true;
                    } else if (is_64int) {
                        lhs = read64_bits(inst, valu->src[0]);
                        rhs = read64_bits(inst, valu->src[1]);
                    } else if (is_f16) {
                        // A half compare widens the half each operand names to
                        // f32 and compares there.  `legacyF16ToF32` is exact for
                        // every f16 value, a NaN included, so neither the order
                        // of two numbers nor the NaN-ness of one changes on the
                        // way in, and the f32 predicates answer for the halves.
                        lhs = from_f16(half_src(inst, *valu, 0u));
                        rhs = from_f16(half_src(inst, *valu, 1u));
                    } else if (is_16int) {
                        // A halfword integer compare extends the half it reads
                        // before the compare orders it: signed for `_i16`, zero
                        // for `_u16`, so the predicate below sees the value the
                        // hardware's own 16-bit compare sees.
                        const bool wide_signed = name.find("_i16") != std::string_view::npos;
                        lhs = wide_signed ? half_src_i32(inst, *valu, 0u)
                                          : half_src_u32(inst, *valu, 0u);
                        rhs = wide_signed ? half_src_i32(inst, *valu, 1u)
                                          : half_src_u32(inst, *valu, 1u);
                    } else {
                        lhs = is_f32 ? read_f32(cur, inst, valu->src[0]) : read_op(cur, inst, valu->src[0]);
                        rhs = is_f32 ? read_f32(cur, inst, valu->src[1]) : read_op(cur, inst, valu->src[1]);
                    }
                    dxil::V cond{};
                    if (is_64int && (*i64_pred == I64Compare::kFalse ||
                                     *i64_pred == I64Compare::kTrue)) {
                        // The always-false and always-true forms name no
                        // comparison of their operands at all.
                        cond = mod.Bool(*i64_pred == I64Compare::kTrue);
                    } else {
                        cond = mod.EmitCmp(cur, p, lhs, rhs);
                    }
                    const dxil::V mask =
                        mod.EmitSelect(cur, cond, mod.I32(UINT32_MAX), mod.I32(0));
                    if (is_f64 || is_64int) {
                        // A 64-bit compare writes a register pair, so both of its
                        // dwords take the mask.
                        if (name.rfind("v_cmpx_", 0) == 0) {
                            write_exec_mask(cur, inst, {mask, mask}, SaveMaskForm{});
                        } else {
                            for (const auto& [r, sv] : inst.writes) {
                                val_map[sv] = mask;
                            }
                        }
                    } else if (name.rfind("v_cmpx_", 0) == 0) {
                        // `v_cmpx_*` writes the execution mask: the lanes the
                        // compare passes keep running, and the branch on
                        // `exec` that follows sees that.  The compare narrows
                        // the mask that reaches it, so an if inside an if
                        // keeps the outer lanes.
                        write_exec_mask(cur, inst, {mask, mask}, SaveMaskForm{});
                    } else {
                        for (const auto& [r, sv] : inst.writes) {
                            val_map[sv] = mask;
                        }
                    }
                } else if (name == "v_readfirstlane_b32" && !valu->src.empty()) {
                    // Whether this is the read that peels the loop's index.
                    const bool peels =
                        ring != nullptr &&
                        std::any_of(inst.writes.begin(), inst.writes.end(),
                                    [&](const std::pair<Reg, Value>& write) {
                                        return write.second == ring->first_lane;
                                    });
                    if (peels) {
                        // F4: a collapsed waterfall loop runs its body once with
                        // every lane on its own descriptor, so the index it peels
                        // is the lane's own — no cross-lane read is left to do,
                        // and a wave64 program needs none either.
                        assign_first_write(inst, get_val(ring->lane_index, i32_t));
                    } else if (emulate_wave64 && !paired_wave64) {
                        return Status::Error(
                            StatusCode::UnsupportedFormat,
                            "a wave64 program reads the first active lane of both 32-lane halves (v_readfirstlane_b32)");
                    } else if (paired_wave64) {
                        // The guest wave's lane 0 is the low half's lane 0, so
                        // the value is the low half's first active lane.  A
                        // paired thread holds that copy whatever half it is
                        // lowering, which is what makes the two halves agree on
                        // one scalar.
                        assign_first_write(inst, first_active_value(
                            cur, read_op_in_half(cur, inst, valu->src[0], 0u)));
                    } else {
                        assign_first_write(inst, mod.EmitCall(cur, ensure_wave_read_first(), {mod.I32(118u), read_op(cur, inst, valu->src[0])}));
                    }
                } else if (name == "v_readlane_b32" && valu->src.size() >= 2) {
                    // The lane a scalar is read from is masked to the wave's own
                    // width, so a select past the last lane names a lane of the
                    // wave again.
                    if (emulate_wave64 && !paired_wave64) {
                        return Status::Error(
                            StatusCode::UnsupportedFormat,
                            "a wave64 program reads a lane of the other 32-lane half (v_readlane_b32)");
                    }
                    if (paired_wave64) {
                        // A paired thread holds both halves' copies, so the lane
                        // is read from the copy the lane's half bit names.  Both
                        // halves compute the same scalar and write it into their
                        // own copy of the destination.
                        const dxil::V at = mod.EmitBin(cur, dxil::Bin::And,
                                                       read_op(cur, inst, valu->src[1]),
                                                       mod.I32(guest_lane_mask));
                        assign_first_write(inst, cross_half_value(
                            cur, at, read_op_in_half(cur, inst, valu->src[0], 0u),
                            read_op_in_half(cur, inst, valu->src[0], 1u)));
                    } else {
                        const dxil::V at = mod.EmitBin(cur, dxil::Bin::And,
                                                       read_op(cur, inst, valu->src[1]),
                                                       mod.I32(guest_lane_mask));
                        assign_first_write(inst, mod.EmitCall(cur, ensure_wave_read_at(), {mod.I32(117u), read_op(cur, inst, valu->src[0]), at}));
                    }
                } else if (name == "v_writelane_b32" && valu->src.size() >= 2 && valu->dst.has_value()) {
                    // Each host wave writes its own copy of the register, so the
                    // guest lane number is what decides whether this invocation is
                    // the one the scalar is written into.  A paired thread's two
                    // halves hold two copies, and only the half the lane belongs
                    // to takes the write.
                    const dxil::V lane = guest_lane_at(cur);
                    const dxil::V at = mod.EmitBin(cur, dxil::Bin::And,
                                                   read_op(cur, inst, valu->src[1]),
                                                   mod.I32(guest_lane_mask));
                    dxil::V eq = mod.EmitCmp(cur, dxil::pred::kEq, lane, at);
                    if (paired_wave64) {
                        const dxil::V own_half = mod.EmitCmp(
                            cur, dxil::pred::kEq,
                            mod.EmitBin(cur, dxil::Bin::And,
                                        mod.EmitBin(cur, dxil::Bin::LShr, at, mod.I32(5u)),
                                        mod.I32(1u)),
                            mod.I32(current_half()));
                        eq = mod.EmitBin(cur, dxil::Bin::And, eq, own_half);
                    }
                    const dxil::V old_v = reg_bits(read_op(cur, inst, *valu->dst));
                    assign_first_write(inst, mod.EmitSelect(cur, eq, reg_bits(read_op(cur, inst, valu->src[0])), old_v));
                } else if ((name == "v_mbcnt_lo_u32_b32" || name == "v_mbcnt_hi_u32_b32") && valu->src.size() >= 2) {
                    // The count runs over the guest wave's lanes, which is what
                    // makes the high form count the upper 32 lanes even when the
                    // host wave running it holds only the low ones.  A paired
                    // thread's lane sits in one half, so the mask over its own
                    // copy of the source is the half's own: the low form counts
                    // every bit of the low half's copy from a lane of the upper
                    // one, and the high form counts none from a lane of the low
                    // one.
                    const bool upper = name == "v_mbcnt_hi_u32_b32";
                    dxil::V m{};
                    if (paired_wave64) {
                        const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, host_lane_at(cur),
                                                       mod.I32(31u));
                        const dxil::V below =
                            mod.EmitBin(cur, dxil::Bin::Sub,
                                        mod.EmitBin(cur, dxil::Bin::Shl, mod.I32(1u), sh),
                                        mod.I32(1u));
                        if (upper) {
                            m = (current_half() == 0u) ? mod.I32(0u) : below;
                        } else {
                            m = (current_half() == 0u) ? below : mod.I32(UINT32_MAX);
                        }
                    } else {
                        const dxil::V lane = guest_lane_at(cur);
                        dxil::V below = lane;
                        if (upper) {
                            const dxil::V t = mod.EmitBin(cur, dxil::Bin::Sub, lane, mod.I32(32u));
                            below = mod.EmitSelect(cur, mod.EmitCmp(cur, dxil::pred::kUltI, lane, mod.I32(32u)), mod.I32(0), t);
                        }
                        const dxil::V sh = mod.EmitBin(cur, dxil::Bin::And, below, mod.I32(31u));
                        const dxil::V raw_m = mod.EmitBin(cur, dxil::Bin::Sub, mod.EmitBin(cur, dxil::Bin::Shl, mod.I32(1u), sh), mod.I32(1u));
                        m = mod.EmitSelect(cur, mod.EmitCmp(cur, dxil::pred::kUgeI, below, mod.I32(32u)), mod.I32(UINT32_MAX), raw_m);
                    }
                    const dxil::V masked =
                        mod.EmitBin(cur, dxil::Bin::And, read_op(cur, inst, valu->src[0]), m);
                    const dxil::V cnt = mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(31u), masked});
                    assign_first_write(inst, mod.EmitBin(cur, dxil::Bin::Add, cnt, read_op(cur, inst, valu->src[1])));
                } else if ((name == "v_ffbl_b32" || name == "v_ffbh_u32" || name == "v_ffbh_i32" || name == "v_bcnt_u32_b32") && !valu->src.empty()) {
                    // The same entry of the bit-scan table the scalar family
                    // reads, so `v_ffbh_u32` and `s_flbit_i32_b32` are one
                    // operation and `v_ffbl_b32` and `s_ff1_i32_b32` another.
                    const BitScanLowering scan = BitScanLoweringOf(name).value();
                    const dxil::V source =
                        scan.invert
                            ? mod.EmitBin(cur, dxil::Bin::Xor,
                                          read_op(cur, inst, valu->src[0]),
                                          mod.I32(UINT32_MAX))
                            : read_op(cur, inst, valu->src[0]);
                    assign_first_write(inst,
                                       mod.EmitCall(cur, ensure_unary_bits(),
                                                    {mod.I32(scan.op), source}));
                } else if ((name == "v_mad_u64_u32" || name == "v_mad_i64_i32") &&
                           valu->src.size() >= 3) {
                    // A 32 x 32-bit product widened to a pair and added to the
                    // 64-bit accumulator the third source names.  This is
                    // `MadI64` in `rdna2_isa.cpp` over run-time values.
                    const bool is_signed = name == "v_mad_i64_i32";
                    const dxil::Cast extend = is_signed ? dxil::Cast::SExt : dxil::Cast::ZExt;
                    const dxil::V a = mod.EmitCast(
                        cur, extend, read_op(cur, inst, valu->src[0]), i64_t);
                    const dxil::V b = mod.EmitCast(
                        cur, extend, read_op(cur, inst, valu->src[1]), i64_t);
                    const dxil::V product = mod.EmitBin(cur, dxil::Bin::Mul, a, b);
                    const dxil::V sum =
                        mod.EmitBin(cur, dxil::Bin::Add, product, read64_bits(inst, valu->src[2]));
                    write64_bits(inst, sum);
                    use_int64 = true;
                    // The carry out is the wrap of that 64-bit addition.
                    if (valu->carry.has_value()) {
                        assign_carry_write(
                            inst, *valu->carry,
                            mod.EmitCmp(cur, dxil::pred::kUltI, sum, product));
                    }
                } else if ((name == "v_div_scale_f32" || name == "v_div_scale_f64" ||
                            name == "v_div_fmas_f32" || name == "v_div_fmas_f64" ||
                            name == "v_div_fixup_f32" || name == "v_div_fixup_f64") &&
                           valu->src.size() >= 3) {
                    // The division sequence.  `v_div_scale_*` hands back the
                    // quotient with an exponent inside the format's normal
                    // range and reports in the carry register whether it had to
                    // pull it there, `v_div_fmas_*` multiplies the reciprocal
                    // in and undoes a scale of 2^64 when the form's clamp bit
                    // carries the carry that asked for it, and `v_div_fixup_*`
                    // gives the result the numerator's less the denominator's
                    // exponent and the sign the two operands give it.  These
                    // are `DivScaleF32`, `DivFmasF32` and `DivFixupF32` (and
                    // their `_f64` twins) in `rdna2_isa.cpp` over run-time
                    // values, so the two have to be changed together.
                    const bool wide = name.ends_with("_f64");
                    const bool scale_form = name.find("_scale_") != std::string_view::npos;
                    const bool fmas_form = name.find("_fmas_") != std::string_view::npos;
                    if (wide) use_doubles = true;
                    // A float's bits and the value they name, in the width the
                    // form works in.
                    auto as_bits = [&](dxil::V f) -> dxil::V {
                        return mod.EmitCast(cur, dxil::Cast::Bitcast, f,
                                            wide ? i64_t : i32_t);
                    };
                    auto as_float = [&](dxil::V b) -> dxil::V {
                        return mod.EmitCast(cur, dxil::Cast::Bitcast, b,
                                            wide ? f64_t : f32_t);
                    };
                    // The exponent field, its all-ones value, and the two
                    // powers of two the scale step multiplies by.  The bias is
                    // 127 for float and 1023 for double, and the mantissa 23
                    // and 52 bits.
                    const uint32_t mantissa = wide ? 52u : 23u;
                    const uint32_t bias = wide ? 1023u : 127u;
                    const uint32_t max_exp = wide ? 0x7FFu : 0xFFu;
                    const uint64_t two64 = wide ? 0x43F0000000000000ull : 0x5F800000ull;
                    const uint64_t two64_neg = wide ? 0x3BF0000000000000ull : 0x1F800000ull;
                    auto power = [&](uint64_t bits) -> dxil::V {
                        return as_float(wide ? mod.IntConst(i64_t, static_cast<int64_t>(bits))
                                             : mod.I32(static_cast<uint32_t>(bits)));
                    };
                    auto exponent_of = [&](dxil::V f) -> dxil::V {
                        const dxil::V bits = as_bits(f);
                        const dxil::V field = mod.EmitBin(
                            cur, dxil::Bin::LShr, bits,
                            wide ? mod.IntConst(i64_t, mantissa) : mod.I32(mantissa));
                        return mod.EmitBin(
                            cur, dxil::Bin::And, field,
                            wide ? mod.IntConst(i64_t, max_exp) : mod.I32(max_exp));
                    };
                    auto is_exp = [&](dxil::V field, uint32_t value) -> dxil::V {
                        return mod.EmitCmp(
                            cur, dxil::pred::kEq, field,
                            wide ? mod.IntConst(i64_t, value) : mod.I32(value));
                    };
                    const dxil::V s0 = wide
                        ? as_float(read64_bits(inst, valu->src[0]))
                        : read_f32(cur, inst, valu->src[0]);
                    const dxil::V s1 = wide
                        ? as_float(read64_bits(inst, valu->src[1]))
                        : read_f32(cur, inst, valu->src[1]);
                    const dxil::V s2 = wide
                        ? as_float(read64_bits(inst, valu->src[2]))
                        : read_f32(cur, inst, valu->src[2]);
                    if (scale_form) {
                        const dxil::V quotient =
                            mod.EmitBin(cur, dxil::Bin::SDiv, s0, s1);
                        const dxil::V field = exponent_of(quotient);
                        const dxil::V tiny = mod.EmitCmp(
                            cur, dxil::pred::kUltI, field,
                            wide ? mod.IntConst(i64_t, 2u) : mod.I32(2u));
                        const dxil::V huge = mod.EmitCmp(
                            cur, dxil::pred::kUgtI, field,
                            wide ? mod.IntConst(i64_t, max_exp - 2u)
                                 : mod.I32(max_exp - 2u));
                        const dxil::V pulled_up =
                            mod.EmitBin(cur, dxil::Bin::Mul, quotient, power(two64));
                        const dxil::V pulled_down =
                            mod.EmitBin(cur, dxil::Bin::Mul, quotient, power(two64_neg));
                        const dxil::V pulled = mod.EmitSelect(
                            cur, huge, pulled_down,
                            mod.EmitSelect(cur, tiny, pulled_up, quotient));
                        // A non-zero third source asks for the special path
                        // whether or not the exponent needed pulling.
                        const dxil::V special = mod.EmitCmp(
                            cur, dxil::pred::kUne, s2,
                            wide ? as_float(mod.IntConst(i64_t, 0)) : mod.F32Bits(0u));
                        const dxil::V scaled = mod.EmitBin(
                            cur, dxil::Bin::Or, special,
                            mod.EmitBin(cur, dxil::Bin::Or, tiny, huge));
                        const dxil::V result = mod.EmitSelect(cur, scaled, pulled, quotient);
                        if (wide) {
                            write64_bits(inst, as_bits(result));
                        } else {
                            assign_first_write(inst, as_bits(result));
                        }
                        assign_carry_write(
                            inst,
                            valu->carry.has_value() ? *valu->carry
                                                    : Operand::Scalar(kOperandVcc, 1u),
                            scaled);
                    } else if (fmas_form) {
                        const dxil::V product =
                            mod.EmitBin(cur, dxil::Bin::Mul, s0, s1);
                        const dxil::V sum = mod.EmitBin(cur, dxil::Bin::Add, product, s2);
                        // The clamp bit carries the scale the first step
                        // applied, which this step takes back off.
                        const dxil::V result =
                            valu->clamp
                                ? mod.EmitBin(cur, dxil::Bin::Mul, sum, power(two64_neg))
                                : sum;
                        if (wide) {
                            write64_bits(inst, as_bits(result));
                        } else {
                            assign_first_write(inst, as_bits(result));
                        }
                    } else {
                        // The quotient the sequence refined, the denominator
                        // and the numerator.
                        const dxil::V quotient_bits = as_bits(s0);
                        const dxil::V magnitude_bits = mod.EmitBin(
                            cur, dxil::Bin::And, quotient_bits,
                            wide ? mod.IntConst(i64_t, 0x7FFFFFFFFFFFFFFFull)
                                 : mod.I32(0x7FFFFFFFu));
                        const dxil::V magnitude = as_float(magnitude_bits);
                        const dxil::V num_exp = exponent_of(s2);
                        const dxil::V den_exp = exponent_of(s1);
                        const dxil::V quotient_exp = exponent_of(s0);
                        // The exponent difference the result needs: the
                        // numerator's less the denominator's, less the one the
                        // quotient already carries, which is the scale the
                        // first step applied.  Held inside the range whose
                        // power of two is a finite normal number, so two biases
                        // come off the difference and `2 * bias` is put back.
                        dxil::V difference = mod.EmitBin(
                            cur, dxil::Bin::Sub,
                            mod.EmitBin(cur, dxil::Bin::Sub, num_exp, den_exp), quotient_exp);
                        difference = mod.EmitSelect(
                            cur,
                            mod.EmitCmp(cur, dxil::pred::kSgt, difference,
                                        wide ? mod.IntConst(i64_t, max_exp - 1u - 2u * bias)
                                             : mod.I32(max_exp - 1u - 2u * bias)),
                            wide ? mod.IntConst(i64_t, max_exp - 1u - 2u * bias)
                                 : mod.I32(max_exp - 1u - 2u * bias),
                            mod.EmitSelect(
                                cur,
                                mod.EmitCmp(cur, dxil::pred::kSlt, difference,
                                            wide ? mod.IntConst(i64_t, 1 - 2 * static_cast<int64_t>(bias))
                                                 : mod.I32(1 - 2u * bias)),
                                wide ? mod.IntConst(i64_t, 1 - 2 * static_cast<int64_t>(bias))
                                     : mod.I32(1 - 2u * bias),
                                difference));
                        const dxil::V scale_bits = mod.EmitBin(
                            cur, dxil::Bin::Shl,
                            mod.EmitBin(
                                cur, dxil::Bin::Add, difference,
                                wide ? mod.IntConst(i64_t, 2 * bias)
                                     : mod.I32(2u * bias)),
                            wide ? mod.IntConst(i64_t, mantissa) : mod.I32(mantissa));
                        const dxil::V scaled = mod.EmitBin(
                            cur, dxil::Bin::Mul, magnitude, as_float(scale_bits));
                        const dxil::V sign_bit = mod.EmitBin(
                            cur, dxil::Bin::And,
                            mod.EmitBin(cur, dxil::Bin::Xor, as_bits(s2), as_bits(s1)),
                            wide ? mod.IntConst(i64_t, static_cast<int64_t>(1ull << 63u))
                                 : mod.I32(0x80000000u));
                        const dxil::V normal_bits = mod.EmitBin(
                            cur, dxil::Bin::Or,
                            mod.EmitBin(cur, dxil::Bin::And, as_bits(scaled),
                                        wide ? mod.IntConst(i64_t, 0x7FFFFFFFFFFFFFFFull)
                                             : mod.I32(0x7FFFFFFFu)),
                            sign_bit);
                        // A zero, subnormal, infinite or NaN operand is the
                        // IEEE division's own answer.
                        const dxil::V special = mod.EmitBin(
                            cur, dxil::Bin::Or,
                            mod.EmitBin(cur, dxil::Bin::Or, is_exp(num_exp, 0u),
                                        is_exp(num_exp, max_exp)),
                            mod.EmitBin(cur, dxil::Bin::Or, is_exp(den_exp, 0u),
                                        is_exp(den_exp, max_exp)));
                        const dxil::V ratio =
                            mod.EmitBin(cur, dxil::Bin::SDiv, s2, s1);
                        const dxil::V result = mod.EmitSelect(
                            cur, special, ratio, as_float(normal_bits));
                        if (wide) {
                            write64_bits(inst, as_bits(result));
                        } else {
                            assign_first_write(inst, as_bits(result));
                        }
                    }
                } else if (three_input_op(inst, *valu, name)) {
                    // One of the integer three-input forms.
                } else if (f64_op(inst, *valu, name)) {
                    // The 64-bit float forms.
                } else if (mul_hi_op(inst, *valu, name)) {
                    // The high half of a product, or a bit-field mask.
                } else if (dot_convert_op(inst, *valu, name)) {
                    // A dot product or a packed conversion.
                } else if (valu16_op(inst, *valu, name)) {
                    // A 16-bit result, written into its half of the register.
                } else if (packed16_op(inst, *valu, name)) {
                    // A paired 16-bit result, both halves at once.
                } else if (alu_parity_op(inst, *valu, name)) {
                    // One of the ALU forms issue #141 closed: the bit reversals,
                    // the `frexp` split, the mantissa scalings, the SAD family,
                    // the literal multiply-adds, the medians and the mixed FMA.
                } else {
                    record_unsupported(name);
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
                dpp_override.reset();
            } else if (const auto* ds = std::get_if<DsFields>(&inst.fields)) {
                if (is_amplification && name != "ds_nop") {
                    // An amplification stage has no group shared memory: the
                    // payload it hands the mesh stages is its only data, and a
                    // module that declared an LDS block would be refused (the
                    // validator derives 0 bytes of it for this stage).
                    return Status::Error(
                        StatusCode::UnsupportedFormat,
                        "an amplification program reaches group shared memory");
                }
                // The console states the immediate offset in dwords, so the
                // byte an access starts at is that many four-byte units in.
                const uint32_t ds_off = static_cast<uint32_t>(ds->offset0) | (static_cast<uint32_t>(ds->offset1) << 8);
                const uint32_t ds_byte_off = ds_off * 4u;
                auto read_vgpr_n = [&](const Operand& base, uint32_t k) -> dxil::V {
                    if (base.kind != Operand::Kind::Vector) return read_op(cur, inst, base);
                    Operand elem = base;
                    elem.code = static_cast<uint8_t>(base.code + k);
                    return read_op(cur, inst, elem);
                };
                auto lds_ptr = [&](uint32_t byte_off) -> dxil::V {
                    const dxil::V a = ds->addr.has_value() ? read_op(cur, inst, *ds->addr) : mod.I32(0);
                    const dxil::V byte_at = mod.EmitBin(cur, dxil::Bin::Add, a, mod.I32(byte_off));
                    const dxil::V dw_idx = mod.EmitBin(cur, dxil::Bin::LShr, byte_at, mod.I32(2u));
                    const dxil::V bounded = mod.EmitSelect(
                        cur, mod.EmitCmp(cur, dxil::pred::kUltI, dw_idx, mod.I32(lds_dwords)), dw_idx, mod.I32(0));
                    return mod.EmitElement(cur, ensure_lds(), bounded);
                };

                // A 64-bit access reaches the same group-shared memory as two
                // dwords of the array, because the validator refuses a pointer
                // bitcast to a wider type.
                // The read-modify-write the `ds_*` forms are lowered through.
                // A dword form is one compare-exchange loop, which is the atomic
                // DXIL does have for group-shared memory.  A pair has none: the
                // validator refuses a pointer bitcast to a wider type, and the
                // hardware itself takes several passes over such a form, so the
                // pair is read as its two dwords, combined and written back.  Two
                // threads racing on the same pair are not serialized, which is
                // this lowering's stated approximation for the 64-bit forms.
                // `written` is the value the form left in memory, which the
                // `_src2` spellings hand to their destination; the return value
                // is the one that was there before.
                const auto rmw_loop = [&](uint32_t byte_off, bool wide, dxil::V data,
                                          std::string_view op, dxil::V operand, bool is_float,
                                          bool is_signed, dxil::V& written) -> dxil::V {
                    const dxil::Ty ty = wide ? i64_t : i32_t;
                    const dxil::V zero = wide ? mod.IntConst(i64_t, 0) : mod.I32(0);
                    const dxil::V all = wide ? mod.IntConst(i64_t, -1) : mod.I32(UINT32_MAX);
                    const auto combine = [&](size_t b, dxil::V old) -> dxil::V {
                        dxil::V next = old;
                        if (op == "add") {
                            next = mod.EmitBin(b, dxil::Bin::Add, old, data);
                        } else if (op == "sub") {
                            next = mod.EmitBin(b, dxil::Bin::Sub, old, data);
                        } else if (op == "rsub") {
                            next = mod.EmitBin(b, dxil::Bin::Sub, data, old);
                        } else if (op == "and") {
                            next = mod.EmitBin(b, dxil::Bin::And, old, data);
                        } else if (op == "or") {
                            next = mod.EmitBin(b, dxil::Bin::Or, old, data);
                        } else if (op == "xor") {
                            next = mod.EmitBin(b, dxil::Bin::Xor, old, data);
                        } else if (op == "write" || op == "xchg") {
                            next = data;
                        } else if (op == "inc") {
                            next = mod.EmitSelect(
                                b, mod.EmitCmp(b, dxil::pred::kEq, old, all), old,
                                mod.EmitBin(b, dxil::Bin::Add, old,
                                            wide ? mod.IntConst(i64_t, 1) : mod.I32(1u)));
                        } else if (op == "dec") {
                            next = mod.EmitSelect(
                                b, mod.EmitCmp(b, dxil::pred::kEq, old, zero), old,
                                mod.EmitBin(b, dxil::Bin::Sub, old,
                                            wide ? mod.IntConst(i64_t, 1) : mod.I32(1u)));
                        } else if (op == "mskor") {
                            const dxil::V cleared = mod.EmitBin(
                                b, dxil::Bin::And, old,
                                mod.EmitBin(b, dxil::Bin::Xor, data, all));
                            next = mod.EmitBin(
                                b, dxil::Bin::Or, cleared,
                                mod.EmitBin(b, dxil::Bin::And, operand, data));
                        } else if (op == "cmpst") {
                            // The compare-store writes the new value only where
                            // the old one equals the one it was handed, compared
                            // over the bits the dword (or the pair) holds.
                            next = mod.EmitSelect(
                                b, mod.EmitCmp(b, dxil::pred::kEq, old, data), operand, old);
                        } else if (op == "condxchg") {
                            // The comparison is on the low dword only, which is
                            // what the form's own name states.
                            const dxil::V low_old =
                                wide ? mod.EmitCast(b, dxil::Cast::Trunc, old, i32_t) : old;
                            const dxil::V low_data =
                                wide ? mod.EmitCast(b, dxil::Cast::Trunc, data, i32_t) : data;
                            next = mod.EmitSelect(
                                b,
                                mod.EmitCmp(b, dxil::pred::kEq, low_old, low_data), operand,
                                old);
                        } else if (op == "wrap") {
                            // `ds_wrap_rtn_b32`: the count comes down by the
                            // subtract operand where it is not below it and up
                            // by the add operand where it is, which is the rule
                            // `DsWrapRtnB32` states over plain integers.
                            next = mod.EmitSelect(
                                b, mod.EmitCmp(b, dxil::pred::kUgeI, old, data),
                                mod.EmitBin(b, dxil::Bin::Sub, old, data),
                                mod.EmitBin(b, dxil::Bin::Add, old, operand));
                        } else if (op == "min" || op == "max") {
                            const bool want_max = op == "max";
                            if (is_float) {
                                if (wide) use_doubles = true;
                                // The float order over the two values as floats:
                                // a NaN in the data loses the comparison and the
                                // dword keeps the value it held.
                                const dxil::Ty ft = wide ? f64_t : f32_t;
                                const dxil::V d =
                                    mod.EmitCast(b, dxil::Cast::Bitcast, data, ft);
                                const dxil::V m =
                                    mod.EmitCast(b, dxil::Cast::Bitcast, old, ft);
                                const dxil::V take = mod.EmitCmp(
                                    b, want_max ? dxil::pred::kOgt : dxil::pred::kOlt, d, m);
                                const dxil::V pick = mod.EmitSelect(b, take, data, old);
                                next = mod.EmitSelect(
                                    b, mod.EmitCmp(b, dxil::pred::kUne, d, d), old, pick);
                            } else {
                                next = mod.EmitSelect(
                                    b,
                                    mod.EmitCmp(b,
                                                is_signed ? (want_max ? dxil::pred::kSgt
                                                                      : dxil::pred::kSlt)
                                                          : (want_max ? dxil::pred::kUgtI
                                                                      : dxil::pred::kUltI),
                                                old, data),
                                    old, data);
                            }
                        }
                        return next;
                    };
                    if (wide) {
                        const dxil::V old = join_u64(mod.EmitLoad(cur, lds_ptr(byte_off)),
                                                     mod.EmitLoad(cur, lds_ptr(byte_off + 4u)));
                        const dxil::V next = combine(cur, old);
                        dxil::V lo{};
                        dxil::V hi{};
                        split_u64(next, lo, hi);
                        mod.EmitStore(cur, lds_ptr(byte_off), lo);
                        mod.EmitStore(cur, lds_ptr(byte_off + 4u), hi);
                        written = next;
                        return old;
                    }
                    const size_t pre = cur;
                    const dxil::V init = mod.EmitLoad(pre, lds_ptr(byte_off));
                    const size_t loop_b = mod.NewBlock();
                    const size_t exit_b = mod.NewBlock();
                    mod.Terminate(pre, dxil::Term::Br(loop_b));
                    const dxil::V phi = mod.EmitPhi(loop_b, ty);
                    cur = loop_b;
                    const dxil::V next = combine(loop_b, phi);
                    const dxil::V prev = mod.EmitCmpXchg(loop_b, lds_ptr(byte_off), phi, next);
                    const dxil::V done = mod.EmitCmp(loop_b, dxil::pred::kEq, prev, phi);
                    mod.SetPhi(phi, {{init, pre}, {prev, loop_b}});
                    mod.Terminate(loop_b, dxil::Term::CondBr(done, exit_b, loop_b));
                    cur = exit_b;
                    written = next;
                    return phi;
                };
                // Whether the form is one of the 64-bit or `_src2` families the
                // branch below lowers: a 64-bit read or write of the plain kind
                // is already handled with the rest of the loads and stores.
                const auto wide_or_src2 = [](std::string_view n) {
                    if (n.find("_src2_") != std::string_view::npos) return true;
                    if (n.rfind("ds_write_src2", 0) == 0) return true;
                    if (n.find("64") == std::string_view::npos) return false;
                    if (n.find("_read") != std::string_view::npos) return false;
                    if (n.find("_write_b") != std::string_view::npos) return false;
                    if (n.find("addtid") != std::string_view::npos) return false;
                    if (n.rfind("ds_gws", 0) == 0) return false;
                    if (n.find("wrxchg2") != std::string_view::npos) return false;
                    return true;
                };

                if (name == "ds_nop") {
                    // no-op
                } else if (name == "ds_bvh_stack_rtn_b32" ||
                           name == "ds_bvh_stack_push4_pop1_rtn_b32" ||
                           name == "ds_bvh_stack_push8_pop1_rtn_b32" ||
                           name == "ds_bvh_stack_push8_pop2_rtn_b64") {
                    // Issue #461: the four LDS BVH stack forms, completed by
                    // issue #640.  The model is the one `DsBvhStackStep`
                    // states over plain integers and `rdna2_isa.h` documents:
                    // decode the stack address in the layout its generation
                    // uses, wrap the ring at the short-stack size the
                    // instruction's OFFSET field carries, push the valid DATA1
                    // dwords in order, then return the last DATA1 dword when it
                    // is valid or pop the stack, rewrite the RDNA4 status
                    // fields from the updated state, and write the updated
                    // address back into the in-out ADDR VGPR.  The two-pop
                    // form makes a second pop when the next slot holds a valid
                    // entry.  A slot at or past the declared LDS block answers
                    // zero on a read and is dropped on a write, the rule
                    // `rdna2_isa.h` states: an out-of-range address never lands
                    // in dword 0.
                    if (!ds->addr.has_value() || ds->data.size() < 2u) {
                        record_unsupported(name);
                        for (const auto& [r, sv] : inst.writes) {
                            val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                        }
                    } else {
                        const bool rdna4 = name != "ds_bvh_stack_rtn_b32";
                        const bool pop2 = name == "ds_bvh_stack_push8_pop2_rtn_b64";
                        const uint32_t pushes = (name == "ds_bvh_stack_rtn_b32" ||
                                                 name == "ds_bvh_stack_push4_pop1_rtn_b32")
                                                    ? 3u
                                                    : 7u;
                        const uint32_t data1_count =
                            (name == "ds_bvh_stack_push8_pop1_rtn_b32" || pop2) ? 8u : 4u;
                        // The short-stack size the OFFSET field carries:
                        // OFFSET0[4:0] entries on RDNA4 (zero selects the full
                        // 32-slot ring), OFFSET1[5:4] on RDNA3 (0 to 3 for 8,
                        // 16, 32 and 64 dwords).
                        const uint32_t rdna4_size = static_cast<uint32_t>(ds->offset0) & 0x1Fu;
                        const uint32_t capacity =
                            rdna4 ? ((rdna4_size == 0u) ? 32u : rdna4_size)
                                  : (8u << ((static_cast<uint32_t>(ds->offset1) >> 4u) & 0x3u));
                        const uint32_t valid_limit = (capacity > 31u) ? 31u : capacity;
                        const dxil::V invalid = mod.I32(kDsBvhInvalidNode);
                        const dxil::V addr = read_op(cur, inst, *ds->addr);
                        const dxil::V data0 = read_vgpr_n(ds->data[0], 0u);
                        std::array<dxil::V, 8> d1{};
                        for (uint32_t k = 0; k < data1_count; ++k) {
                            d1[k] = read_vgpr_n(ds->data[1], k);
                        }
                        // A dword slot inside the declared block is read as
                        // it stands; a slot at or past `lds_dwords` answers
                        // zero.  The pointer itself is always kept inside the
                        // block, so the load never names an out-of-range
                        // element and the value it would have returned is
                        // selected away.
                        const auto lds_load_dw = [&](const dxil::V& dw) -> dxil::V {
                            const dxil::V in_range = mod.EmitCmp(
                                cur, dxil::pred::kUltI, dw, mod.I32(lds_dwords));
                            const dxil::V bounded =
                                mod.EmitSelect(cur, in_range, dw, mod.I32(0u));
                            const dxil::V value =
                                mod.EmitLoad(cur, mod.EmitElement(cur, ensure_lds(), bounded));
                            return mod.EmitSelect(cur, in_range, value, mod.I32(0u));
                        };
                        dxil::V base{};
                        dxil::V index{};
                        if (rdna4) {
                            base = mod.EmitBin(cur, dxil::Bin::And,
                                               mod.EmitBin(cur, dxil::Bin::LShr, addr, mod.I32(15u)),
                                               mod.I32(0x3FFFu));
                            index = mod.EmitBin(cur, dxil::Bin::And,
                                                mod.EmitBin(cur, dxil::Bin::LShr, addr, mod.I32(10u)),
                                                mod.I32(0x1Fu));
                        } else {
                            base = mod.EmitBin(cur, dxil::Bin::LShr, addr, mod.I32(18u));
                            index = mod.EmitBin(cur, dxil::Bin::And,
                                                mod.EmitBin(cur, dxil::Bin::LShr, addr, mod.I32(2u)),
                                                mod.I32(0x3FFFu));
                        }
                        // The ring keeps its index inside [0, capacity).
                        index = mod.EmitBin(cur, dxil::Bin::URem, index, mod.I32(capacity));

                        dxil::V valid_entries{};
                        dxil::V entries_to_tlas{};
                        dxil::V has_overflowed{};
                        dxil::V blas_to_tlas_pop{};
                        if (rdna4) {
                            valid_entries =
                                mod.EmitBin(cur, dxil::Bin::And, addr, mod.I32(0x1Fu));
                            entries_to_tlas = mod.EmitBin(
                                cur, dxil::Bin::And,
                                mod.EmitBin(cur, dxil::Bin::LShr, addr, mod.I32(5u)),
                                mod.I32(0x1Fu));
                            has_overflowed = mod.EmitBin(
                                cur, dxil::Bin::And,
                                mod.EmitBin(cur, dxil::Bin::LShr, addr, mod.I32(30u)),
                                mod.I32(1u));
                            blas_to_tlas_pop = mod.EmitBin(
                                cur, dxil::Bin::And,
                                mod.EmitBin(cur, dxil::Bin::LShr, addr, mod.I32(31u)),
                                mod.I32(1u));
                        }

                        const auto valid_of = [&](const dxil::V& value) -> dxil::V {
                            const dxil::V not_invalid =
                                mod.EmitCmp(cur, dxil::pred::kNe, value, invalid);
                            const dxil::V last_valid =
                                mod.EmitCmp(cur, dxil::pred::kNe, data0, invalid);
                            const dxil::V same_as_last =
                                mod.EmitCmp(cur, dxil::pred::kEq, value, data0);
                            const dxil::V blocked = mod.EmitSelect(
                                cur, last_valid, same_as_last, mod.Bool(false));
                            return mod.EmitSelect(
                                cur, not_invalid,
                                mod.EmitSelect(cur, blocked, mod.Bool(false), mod.Bool(true)),
                                mod.Bool(false));
                        };
                        const auto advance = [&](const dxil::V& slot) -> dxil::V {
                            const dxil::V next =
                                mod.EmitBin(cur, dxil::Bin::Add, slot, mod.I32(1u));
                            const dxil::V wrapped = mod.EmitCmp(
                                cur, dxil::pred::kUgeI, next, mod.I32(capacity));
                            return mod.EmitSelect(cur, wrapped, mod.I32(0u), next);
                        };
                        const auto retreat = [&](dxil::V& slot) {
                            const dxil::V at_zero =
                                mod.EmitCmp(cur, dxil::pred::kEq, slot, mod.I32(0u));
                            const dxil::V down =
                                mod.EmitBin(cur, dxil::Bin::Sub, slot, mod.I32(1u));
                            slot = mod.EmitSelect(cur, at_zero, mod.I32(capacity - 1u), down);
                        };
                        const auto note_pop_status = [&](const dxil::V& cond) {
                            if (!rdna4) return;
                            const dxil::V v_more =
                                mod.EmitCmp(cur, dxil::pred::kUgtI, valid_entries, mod.I32(0u));
                            const dxil::V v_down = mod.EmitBin(
                                cur, dxil::Bin::Sub, valid_entries, mod.I32(1u));
                            valid_entries = mod.EmitSelect(
                                cur, cond,
                                mod.EmitSelect(cur, v_more, v_down, valid_entries),
                                valid_entries);
                            const dxil::V t_more =
                                mod.EmitCmp(cur, dxil::pred::kUgtI, entries_to_tlas, mod.I32(0u));
                            const dxil::V t_was_one =
                                mod.EmitCmp(cur, dxil::pred::kEq, entries_to_tlas, mod.I32(1u));
                            const dxil::V t_down = mod.EmitBin(
                                cur, dxil::Bin::Sub, entries_to_tlas, mod.I32(1u));
                            entries_to_tlas = mod.EmitSelect(
                                cur, cond,
                                mod.EmitSelect(cur, t_more, t_down, entries_to_tlas),
                                entries_to_tlas);
                            blas_to_tlas_pop = mod.EmitSelect(
                                cur, cond,
                                mod.EmitSelect(cur, t_was_one, mod.I32(1u), mod.I32(0u)),
                                blas_to_tlas_pop);
                        };
                        const auto addr_of = [&](const dxil::V& slot) -> dxil::V {
                            return mod.EmitBin(cur, dxil::Bin::Add, base, slot);
                        };
                        // A store runs only when `cond` holds and the slot
                        // lies inside the declared block, so a write at or
                        // past `lds_dwords` is dropped instead of landing in
                        // dword 0.  Inside the guarded block the slot is known
                        // to be in range, so the element pointer names it
                        // directly.
                        const auto store_if = [&](const dxil::V& cond, const dxil::V& slot,
                                                  const dxil::V& value) {
                            const dxil::V dw = addr_of(slot);
                            const dxil::V in_range = mod.EmitCmp(
                                cur, dxil::pred::kUltI, dw, mod.I32(lds_dwords));
                            const dxil::V go =
                                mod.EmitSelect(cur, cond, in_range, mod.Bool(false));
                            const size_t then_b = mod.NewBlock();
                            const size_t join_b = mod.NewBlock();
                            mod.Terminate(cur, dxil::Term::CondBr(go, then_b, join_b));
                            cur = then_b;
                            mod.EmitStore(cur, mod.EmitElement(cur, ensure_lds(), dw), value);
                            mod.Terminate(cur, dxil::Term::Br(join_b));
                            cur = join_b;
                        };

                        dxil::V keep = mod.Bool(true);
                        for (uint32_t i = 0; i < pushes; ++i) {
                            const dxil::V value = d1[i];
                            const dxil::V valid = valid_of(value);
                            const dxil::V push =
                                mod.EmitSelect(cur, keep, valid, mod.Bool(false));
                            if (rdna4) {
                                // A push on a full ring overwrites the oldest
                                // entry and sets the sticky overflow bit; a
                                // push with room adds one valid entry.
                                const dxil::V full = mod.EmitCmp(
                                    cur, dxil::pred::kUgeI, valid_entries,
                                    mod.I32(valid_limit));
                                const dxil::V plus = mod.EmitBin(
                                    cur, dxil::Bin::Add, valid_entries, mod.I32(1u));
                                valid_entries = mod.EmitSelect(
                                    cur, push,
                                    mod.EmitSelect(cur, full, valid_entries, plus),
                                    valid_entries);
                                const dxil::V overflow_set = mod.EmitSelect(
                                    cur, full, mod.I32(1u), has_overflowed);
                                has_overflowed = mod.EmitSelect(
                                    cur, push, overflow_set, has_overflowed);
                            }
                            store_if(push, index, value);
                            index = mod.EmitSelect(cur, push, advance(index), index);
                            // An entry equal to the last visited node ends the
                            // push run (`keep = keep && value != data0`).  The
                            // test is not gated on DATA0 being valid, so a
                            // DATA0 of INVALID_NODE makes an INVALID_NODE entry
                            // end the run too; the reference rule does the
                            // same.
                            const dxil::V keep_next =
                                mod.EmitCmp(cur, dxil::pred::kNe, value, data0);
                            keep = mod.EmitSelect(cur, keep, keep_next, mod.Bool(false));
                        }

                        const dxil::V last = d1[data1_count - 1u];
                        const dxil::V last_valid = valid_of(last);
                        const dxil::V do_pop =
                            mod.EmitSelect(cur, last_valid, mod.Bool(false), mod.Bool(true));
                        dxil::V pop_slot = index;
                        retreat(pop_slot);
                        const dxil::V pop_value = lds_load_dw(addr_of(pop_slot));
                        const dxil::V returned0 =
                            mod.EmitSelect(cur, last_valid, last, pop_value);
                        index = mod.EmitSelect(cur, do_pop, pop_slot, index);
                        note_pop_status(do_pop);
                        store_if(do_pop, pop_slot, invalid);

                        dxil::V returned1 = invalid;
                        if (pop2) {
                            dxil::V candidate = index;
                            retreat(candidate);
                            const dxil::V candidate_value = lds_load_dw(addr_of(candidate));
                            const dxil::V candidate_valid = valid_of(candidate_value);
                            index = mod.EmitSelect(cur, candidate_valid, candidate, index);
                            returned1 =
                                mod.EmitSelect(cur, candidate_valid, candidate_value, invalid);
                            note_pop_status(candidate_valid);
                            store_if(candidate_valid, candidate, invalid);
                        }

                        dxil::V new_addr{};
                        if (rdna4) {
                            const dxil::V too_many = mod.EmitCmp(
                                cur, dxil::pred::kUgtI, entries_to_tlas, valid_entries);
                            entries_to_tlas = mod.EmitSelect(
                                cur, too_many, valid_entries, entries_to_tlas);
                            const dxil::V has_tlas = mod.EmitCmp(
                                cur, dxil::pred::kNe, entries_to_tlas, mod.I32(0u));
                            const dxil::V has_tlas_i = mod.EmitSelect(
                                cur, has_tlas, mod.I32(1u), mod.I32(0u));
                            // Keep the stack base at ADDR[28:15]; the ring,
                            // the TLAS countdown, the valid count and the
                            // three status bits are rewritten.
                            dxil::V fields = mod.EmitBin(
                                cur, dxil::Bin::And, addr, mod.I32(0x1FFF8000u));
                            const dxil::V ring_field = mod.EmitBin(
                                cur, dxil::Bin::Shl,
                                mod.EmitBin(cur, dxil::Bin::And, index, mod.I32(0x1Fu)),
                                mod.I32(10u));
                            fields = mod.EmitBin(cur, dxil::Bin::Or, fields, ring_field);
                            const dxil::V tlas_field = mod.EmitBin(
                                cur, dxil::Bin::Shl,
                                mod.EmitBin(cur, dxil::Bin::And, entries_to_tlas,
                                            mod.I32(0x1Fu)),
                                mod.I32(5u));
                            fields = mod.EmitBin(cur, dxil::Bin::Or, fields, tlas_field);
                            fields = mod.EmitBin(
                                cur, dxil::Bin::Or, fields,
                                mod.EmitBin(cur, dxil::Bin::And, valid_entries, mod.I32(0x1Fu)));
                            const dxil::V overflow_field = mod.EmitBin(
                                cur, dxil::Bin::Shl,
                                mod.EmitBin(cur, dxil::Bin::And, has_overflowed, mod.I32(1u)),
                                mod.I32(30u));
                            const dxil::V tlas_pop_field = mod.EmitBin(
                                cur, dxil::Bin::Shl,
                                mod.EmitBin(cur, dxil::Bin::And, blas_to_tlas_pop,
                                            mod.I32(1u)),
                                mod.I32(31u));
                            const dxil::V flags = mod.EmitBin(
                                cur, dxil::Bin::Or,
                                mod.EmitBin(
                                    cur, dxil::Bin::Or,
                                    mod.EmitBin(cur, dxil::Bin::Shl, has_tlas_i,
                                                mod.I32(29u)),
                                    overflow_field),
                                tlas_pop_field);
                            new_addr = mod.EmitBin(cur, dxil::Bin::Or, fields, flags);
                        } else {
                            const dxil::V cleared = mod.EmitBin(
                                cur, dxil::Bin::And, addr, mod.I32(0xFFFF0000u));
                            const dxil::V field = mod.EmitBin(
                                cur, dxil::Bin::Shl,
                                mod.EmitBin(cur, dxil::Bin::And, index, mod.I32(0x3FFFu)),
                                mod.I32(2u));
                            new_addr = mod.EmitBin(cur, dxil::Bin::Or, cleared, field);
                        }
                        if (pop2) {
                            write_results(inst, {returned0, returned1, new_addr});
                        } else {
                            write_results(inst, {returned0, new_addr});
                        }
                    }
                } else if (name == "ds_swizzle_b32" && ds->addr.has_value()) {
                    // A swizzle names another lane of the wave, so it reads
                    // across the halves of an emulated wave as easily as a
                    // lane-addressed read does.  The control itself never
                    // crosses a half - its patterns are 32 lanes wide - so a
                    // paired thread serves it from the half's own copy.
                    if (emulate_wave64 && !paired_wave64) {
                        return Status::Error(
                            StatusCode::UnsupportedFormat,
                            "a wave64 program swizzles a lane of the other 32-lane half (ds_swizzle_b32)");
                    }
                    const dxil::V x = read_op(cur, inst, *ds->addr);
                    const dxil::V lane = host_lane_at(cur);
                    dxil::V src_lane = lane;
                    if (ds_off & 0x8000u) {
                        const dxil::V sel = mod.EmitBin(cur, dxil::Bin::And, lane, mod.I32(3u));
                        const dxil::V pick = mod.EmitBin(
                            cur, dxil::Bin::And,
                            mod.EmitBin(cur, dxil::Bin::LShr, mod.I32(ds_off & 0xFFu), mod.EmitBin(cur, dxil::Bin::Shl, sel, mod.I32(1u))),
                            mod.I32(3u));
                        src_lane = mod.EmitBin(cur, dxil::Bin::Or, mod.EmitBin(cur, dxil::Bin::And, lane, mod.I32(~3u)), pick);
                    } else {
                        const dxil::V t = mod.EmitBin(
                            cur, dxil::Bin::Or,
                            mod.EmitBin(cur, dxil::Bin::And, lane, mod.I32((ds_off & 0x1Fu) | ~0x1Fu)),
                            mod.I32((ds_off >> 5) & 0x1Fu));
                        src_lane = mod.EmitBin(cur, dxil::Bin::Xor, t, mod.I32((ds_off >> 10) & 0x1Fu));
                    }
                    assign_first_write(inst, mod.EmitCall(cur, ensure_wave_read_at(), {mod.I32(117u), x, mod.EmitBin(cur, dxil::Bin::And, src_lane, mod.I32(guest_lane_mask))}));
                } else if ((name == "ds_bpermute_b32" || name == "ds_permute_b32") && ds->addr.has_value() && !ds->data.empty()) {
                    // The byte address's lane field is as wide as the wave, so a
                    // 64-lane program may name a lane past 31.  A paired thread
                    // holds both halves' copies of the data register, so it
                    // selects the copy the lane's half bit names instead of
                    // refusing the cross-half read.
                    if (emulate_wave64 && !paired_wave64) {
                        return Status::Error(
                            StatusCode::UnsupportedFormat,
                            "a wave64 program permutes a lane of the other 32-lane half (ds_bpermute_b32)");
                    }
                    const dxil::V at = mod.EmitBin(cur, dxil::Bin::Add, read_op(cur, inst, *ds->addr), mod.I32(ds_byte_off));
                    const dxil::V src_lane = mod.EmitBin(cur, dxil::Bin::And, mod.EmitBin(cur, dxil::Bin::LShr, at, mod.I32(2u)), mod.I32(guest_lane_mask));
                    if (paired_wave64) {
                        assign_first_write(inst, cross_half_value(
                            cur, src_lane, read_op_in_half(cur, inst, ds->data[0], 0u),
                            read_op_in_half(cur, inst, ds->data[0], 1u)));
                    } else {
                        assign_first_write(inst, mod.EmitCall(cur, ensure_wave_read_at(), {mod.I32(117u), read_op(cur, inst, ds->data[0]), src_lane}));
                    }
                } else if (name == "ds_read_u8" || name == "ds_read_i8" || name == "ds_read_u16" || name == "ds_read_i16") {
                    const uint32_t bits = (name.find("16") != std::string_view::npos) ? 16u : 8u;
                    const dxil::V a = ds->addr.has_value() ? read_op(cur, inst, *ds->addr) : mod.I32(0);
                    const dxil::V byte_at = mod.EmitBin(cur, dxil::Bin::Add, a, mod.I32(ds_byte_off));
                    const dxil::V sh = mod.EmitBin(cur, dxil::Bin::Shl, mod.EmitBin(cur, dxil::Bin::And, byte_at, mod.I32(3u)), mod.I32(3u));
                    const dxil::V w = mod.EmitLoad(cur, lds_ptr(ds_byte_off));
                    dxil::V x = mod.EmitBin(cur, dxil::Bin::LShr, w, sh);
                    if (name.find("_i") != std::string_view::npos) {
                        const dxil::V k = mod.I32(32u - bits);
                        x = mod.EmitBin(cur, dxil::Bin::AShr, mod.EmitBin(cur, dxil::Bin::Shl, x, k), k);
                    } else {
                        x = mod.EmitBin(cur, dxil::Bin::And, x, mod.I32((1u << bits) - 1u));
                    }
                    assign_first_write(inst, x);
                } else if (name.rfind("ds_read", 0) == 0) {
                    const uint32_t w = (name.find("b128") != std::string_view::npos) ? 4u
                                       : (name.find("b96") != std::string_view::npos ? 3u
                                          : (name.find("b64") != std::string_view::npos ? 2u : 1u));
                    if (name.rfind("ds_read2", 0) == 0) {
                        const uint32_t scale = 4u * w * (name.find("st64") != std::string_view::npos ? 64u : 1u);
                        const uint32_t off_a = static_cast<uint32_t>(ds->offset0) * scale;
                        const uint32_t off_b = static_cast<uint32_t>(ds->offset1) * scale;
                        uint32_t out_i = 0;
                        for (uint32_t k = 0; k < w && out_i < inst.writes.size(); ++k, ++out_i) {
                            val_map[inst.writes[out_i].second] = mod.EmitLoad(cur, lds_ptr(off_a + 4u * k));
                        }
                        for (uint32_t k = 0; k < w && out_i < inst.writes.size(); ++k, ++out_i) {
                            val_map[inst.writes[out_i].second] = mod.EmitLoad(cur, lds_ptr(off_b + 4u * k));
                        }
                    } else {
                        for (uint32_t k = 0; k < w && k < inst.writes.size(); ++k) {
                            val_map[inst.writes[k].second] = mod.EmitLoad(cur, lds_ptr(ds_byte_off + 4u * k));
                        }
                    }
                } else if (name.rfind("ds_write", 0) == 0 && !ds->data.empty()) {
                    const uint32_t w = (name.find("b128") != std::string_view::npos) ? 4u
                                       : (name.find("b96") != std::string_view::npos ? 3u
                                          : (name.find("b64") != std::string_view::npos ? 2u : 1u));
                    if (name.rfind("ds_write2", 0) == 0 && ds->data.size() >= 2) {
                        const uint32_t scale = 4u * w * (name.find("st64") != std::string_view::npos ? 64u : 1u);
                        const uint32_t off_a = static_cast<uint32_t>(ds->offset0) * scale;
                        const uint32_t off_b = static_cast<uint32_t>(ds->offset1) * scale;
                        for (uint32_t k = 0; k < w; ++k) {
                            mod.EmitStore(cur, lds_ptr(off_a + 4u * k), read_vgpr_n(ds->data[0], k));
                        }
                        for (uint32_t k = 0; k < w; ++k) {
                            mod.EmitStore(cur, lds_ptr(off_b + 4u * k), read_vgpr_n(ds->data[1], k));
                        }
                    } else {
                        for (uint32_t k = 0; k < w; ++k) {
                            mod.EmitStore(cur, lds_ptr(ds_byte_off + 4u * k), read_vgpr_n(ds->data[0], k));
                        }
                    }
                    // Stage F65: the store is out, the group-shared memory is
                    // fenced, and a wave that reads any of it afterwards sees
                    // what this one wrote.
                    emit_lds_wave_fence();
                } else if (name.rfind("ds_wrxchg2", 0) == 0 && ds->data.size() >= 2) {
                    // Two exchanges, one at each of the two offsets the form
                    // names, and the `_st64` spelling scales both by 64 dwords.
                    // Both old values come back in the destination.
                    const bool pair = name.find("64") != std::string_view::npos;
                    const uint32_t scale =
                        (pair ? 8u : 4u) *
                        (name.find("st64") != std::string_view::npos ? 64u : 1u);
                    const uint32_t off_a = static_cast<uint32_t>(ds->offset0) * scale;
                    const uint32_t off_b = static_cast<uint32_t>(ds->offset1) * scale;
                    if (pair) {
                        use_int64 = true;
                        dxil::V written_a{};
                        dxil::V written_b{};
                        const dxil::V old_a =
                            rmw_loop(off_a, true, read64_bits(inst, ds->data[0]), "xchg",
                                     mod.IntConst(i64_t, 0), false, false, written_a);
                        const dxil::V old_b =
                            rmw_loop(off_b, true, read64_bits(inst, ds->data[1]), "xchg",
                                     mod.IntConst(i64_t, 0), false, false, written_b);
                        dxil::V a_lo{};
                        dxil::V a_hi{};
                        dxil::V b_lo{};
                        dxil::V b_hi{};
                        split_u64(old_a, a_lo, a_hi);
                        split_u64(old_b, b_lo, b_hi);
                        write_results(inst, {a_lo, a_hi, b_lo, b_hi});
                    } else {
                        dxil::V written_a{};
                        dxil::V written_b{};
                        const dxil::V old_a = rmw_loop(off_a, false,
                                                       read_op(cur, inst, ds->data[0]), "xchg",
                                                       mod.I32(0), false, false, written_a);
                        const dxil::V old_b = rmw_loop(off_b, false,
                                                       read_op(cur, inst, ds->data[1]), "xchg",
                                                       mod.I32(0), false, false, written_b);
                        write_results(inst, {old_a, old_b});
                    }
                } else if (wide_or_src2(name)) {
                    // The 64-bit and the `_src2` families.  A `_src2` form takes
                    // the value it combines from its own data operand instead of
                    // from the dword, and hands the value it wrote to the
                    // destination; the `_rtn` spellings hand back the one they
                    // replaced.
                    const bool wide = name.find("64") != std::string_view::npos;
                    const bool src2_form = name.find("_src2_") != std::string_view::npos ||
                                           name.rfind("ds_write_src2", 0) == 0;
                    const bool returns = name.find("_rtn_") != std::string_view::npos ||
                                         src2_form;
                    std::string_view op = "add";
                    if (name.find("_add_") != std::string_view::npos) {
                        op = "add";
                    } else if (name.find("rsub") != std::string_view::npos) {
                        op = "rsub";
                    } else if (name.find("_sub_") != std::string_view::npos) {
                        op = "sub";
                    } else if (name.find("_inc_") != std::string_view::npos) {
                        op = "inc";
                    } else if (name.find("_dec_") != std::string_view::npos) {
                        op = "dec";
                    } else if (name.find("_and_") != std::string_view::npos) {
                        op = "and";
                    } else if (name.find("_or_") != std::string_view::npos) {
                        op = "or";
                    } else if (name.find("_xor_") != std::string_view::npos) {
                        op = "xor";
                    } else if (name.find("mskor") != std::string_view::npos) {
                        op = "mskor";
                    } else if (name.find("cmpst") != std::string_view::npos) {
                        op = "cmpst";
                    } else if (name.find("condxchg") != std::string_view::npos) {
                        op = "condxchg";
                    } else if (name.find("wrxchg") != std::string_view::npos) {
                        op = "xchg";
                    } else if (name.find("write_src2") != std::string_view::npos) {
                        op = "write";
                    } else if (name.find("_min_") != std::string_view::npos) {
                        op = "min";
                    } else if (name.find("_max_") != std::string_view::npos) {
                        op = "max";
                    }
                    const bool is_float = name.find("_f32") != std::string_view::npos ||
                                          name.find("_f64") != std::string_view::npos;
                    const bool is_signed = name.find("_i32") != std::string_view::npos ||
                                           name.find("_i64") != std::string_view::npos;
                    const bool two_values = op == "mskor" || op == "cmpst";
                    dxil::V data{};
                    // The second value the two-operand forms combine: a form that
                    // names none (the conditional exchange compares against the
                    // data itself) starts from zero.
                    dxil::V operand = wide ? mod.IntConst(i64_t, 0) : mod.I32(0);
                    if (wide) {
                        use_int64 = true;
                        data = ds->data.empty() ? mod.IntConst(i64_t, 0)
                                                : read64_bits(inst, ds->data[0]);
                        if (two_values) {
                            operand = ds->data.size() >= 2
                                          ? read64_bits(inst, ds->data[1])
                                          : mod.IntConst(i64_t, 0);
                        }
                    } else {
                        data = ds->data.empty() ? mod.I32(0)
                                                : read_op(cur, inst, ds->data[0]);
                        if (two_values) {
                            operand = ds->data.size() >= 2 ? read_op(cur, inst, ds->data[1])
                                                           : mod.I32(0);
                        }
                    }
                    dxil::V written{};
                    const dxil::V old = rmw_loop(ds_byte_off, wide, data, op, operand,
                                                 is_float, is_signed, written);
                    if (returns) {
                        const dxil::V value = src2_form ? written : old;
                        if (wide) {
                            write64_bits(inst, value);
                        } else {
                            assign_first_write(inst, value);
                        }
                    }
                } else if (name == "ds_wrap_rtn_b32") {
                    // The count that wraps back into range, atomically: the
                    // dword comes down by the first data operand where it is not
                    // below it and up by the second where it is, and the
                    // destination is the value that was there before, which is
                    // the rule `DsWrapRtnB32` states over plain integers.
                    dxil::V written{};
                    const dxil::V down = ds->data.empty() ? mod.I32(0u)
                                                          : read_op(cur, inst, ds->data[0]);
                    const dxil::V up = ds->data.size() < 2u
                                           ? mod.I32(0u)
                                           : read_op(cur, inst, ds->data[1]);
                    assign_first_write(
                        inst, rmw_loop(ds_byte_off, false, down, "wrap", up, false, false,
                                      written));
                } else if (name == "ds_append" || name == "ds_consume" ||
                           name == "ds_ordered_count") {
                    // The group-shared queue counters are scalar operations: one
                    // exchange for the wave, at the byte the form's own offset
                    // names (these forms carry no address register), and every
                    // lane reads the value the wave found.  Only the wave's
                    // first active lane hands the compare-exchange a non-zero
                    // amount, so it is the only lane that moves the counter and
                    // its answer is the value that was there before, which is
                    // the `DsAppendCount` rule.  `ds_append` counts the wave's
                    // active lanes onto the counter and `ds_consume` takes them
                    // off; `ds_ordered_count` is the ordered increment whose
                    // GDS ordering has no DXIL form and is not modelled.
                    const dxil::V lane = host_lane_at(cur);
                    const dxil::V first =
                        mod.EmitCall(cur, ensure_wave_read_first(), {mod.I32(118u), lane});
                    const dxil::V is_first =
                        mod.EmitCmp(cur, dxil::pred::kEq, lane, first);
                    dxil::V delta = mod.I32(1u);
                    if (name != "ds_ordered_count") {
                        const dxil::V ballot = mod.EmitCall(
                            cur, ensure_wave_ballot(), {mod.I32(116u), mod.Bool(true)});
                        const dxil::V lo = mod.EmitExtract(cur, ballot, 0u);
                        const dxil::V hi = mod.EmitExtract(cur, ballot, 1u);
                        const dxil::V active = mod.EmitBin(
                            cur, dxil::Bin::Add,
                            mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(31u), lo}),
                            mod.EmitCall(cur, ensure_unary_bits(), {mod.I32(31u), hi}));
                        delta = name == "ds_consume"
                                    ? mod.EmitBin(cur, dxil::Bin::Sub, mod.I32(0u), active)
                                    : active;
                    }
                    const dxil::V amount =
                        mod.EmitSelect(cur, is_first, delta, mod.I32(0u));
                    dxil::V written{};
                    const dxil::V old = rmw_loop(ds_byte_off & ~3u, false, amount, "add",
                                                 mod.I32(0u), false, false, written);
                    assign_first_write(
                        inst, mod.EmitCall(cur, ensure_wave_read_first(), {mod.I32(118u), old}));
                } else if (name.rfind("ds_gws", 0) == 0) {
                    // The device-wide GDS semaphores and barrier.  DXIL has no
                    // device-wide wave sync and the runner allocates no GDS, so
                    // these are modelled over the workgroup's own block at the
                    // byte the form's offset names: `ds_gws_init` and
                    // `ds_gws_sema_release_all` clear the counter, the two
                    // signal forms add one or the data operand, `ds_gws_sema_p`
                    // takes one off without blocking and `ds_gws_barrier` is the
                    // group's own barrier.  The device-wide scope and the
                    // blocking wait are the stated gap `docs/TIER3_PROGRESS.md`
                    // names, not something this lowering can express.
                    if (name == "ds_gws_init" || name == "ds_gws_sema_release_all") {
                        const dxil::V init = ds->data.empty()
                                                 ? mod.I32(0u)
                                                 : read_op(cur, inst, ds->data[0]);
                        mod.EmitStore(cur, lds_ptr(ds_byte_off & ~3u), init);
                    } else if (name == "ds_gws_sema_v" || name == "ds_gws_sema_br" ||
                               name == "ds_gws_sema_p") {
                        dxil::V delta = mod.I32(1u);
                        if (name == "ds_gws_sema_br" && !ds->data.empty()) {
                            delta = read_op(cur, inst, ds->data[0]);
                        } else if (name == "ds_gws_sema_p") {
                            delta = mod.I32(UINT32_MAX);
                        }
                        dxil::V written{};
                        rmw_loop(ds_byte_off & ~3u, false, delta, "add", mod.I32(0u), false,
                                 false, written);
                    }
                    // GroupMemoryBarrierWithGroupSync: a thread-group sync with
                    // the group-shared memory fence.  The barriers these forms
                    // stand for are device-wide on the hardware; DXIL has no
                    // device-wide wave sync, and the group fence is the closest
                    // thing it can express (the stated gap in
                    // `docs/TIER3_PROGRESS.md`).
                    mod.EmitCall(cur, ensure_barrier(),
                                 {mod.I32(80u), mod.I32(lds_shared_stage ? 0x09u : 0x02u)});
                } else if (!ds->data.empty()) {
                    const dxil::V ptr = lds_ptr(ds_byte_off);
                    const dxil::V v0 = read_op(cur, inst, ds->data[0]);
                    if (name == "ds_cmpst_b32" || name == "ds_cmpst_rtn_b32" ||
                        name == "ds_cmpst_f32" || name == "ds_cmpst_rtn_f32") {
                        // The compare-store, over the bits the dword holds: the
                        // store happens where the old value equals the one the
                        // form compares against, which is the rule the b32 form
                        // has always had here and the f32 form follows - a NaN
                        // compare value therefore matches the same bit pattern
                        // instead of never matching.
                        const dxil::V v1 = (ds->data.size() >= 2) ? read_op(cur, inst, ds->data[1]) : mod.I32(0);
                        assign_first_write(inst, mod.EmitCmpXchg(cur, ptr, v0, v1));
                    } else if (name == "ds_max_f32" || name == "ds_min_f32" ||
                               name == "ds_max_rtn_f32" || name == "ds_min_rtn_f32") {
                        // The hardware's float order, as a compare-exchange
                        // loop: DXIL has no float atomics on group-shared
                        // memory.
                        assign_first_write(
                            inst, lds_rmw_loop(ptr, v0, false, true,
                                               name.find("max") != std::string_view::npos));
                    } else if (name == "ds_sub_u32" || name == "ds_sub_rtn_u32") {
                        // `ds_sub_u32`, the dword less the data, as a
                        // compare-exchange loop ([`lds_rmw_loop`]).
                        assign_first_write(inst, lds_rmw_loop(ptr, v0, true, false, false));
                    } else if (name == "ds_rsub_u32" || name == "ds_rsub_rtn_u32") {
                        // The data less the dword: the same loop with the
                        // operands the other way round (`lds_rmw_other`).
                        assign_first_write(inst, lds_rmw_other(ptr, v0, mod.I32(0), "rsub"));
                    } else if (name == "ds_inc_u32" || name == "ds_inc_rtn_u32") {
                        assign_first_write(inst, lds_rmw_other(ptr, v0, mod.I32(0), "inc"));
                    } else if (name == "ds_dec_u32" || name == "ds_dec_rtn_u32") {
                        assign_first_write(inst, lds_rmw_other(ptr, v0, mod.I32(0), "dec"));
                    } else if (name == "ds_mskor_b32" || name == "ds_mskor_rtn_b32") {
                        // `D = (old & ~mask) | (value & mask)`: the two data
                        // operands are the mask and the value.
                        const dxil::V v1 =
                            (ds->data.size() >= 2) ? read_op(cur, inst, ds->data[1])
                                                   : mod.I32(0);
                        assign_first_write(inst, lds_rmw_other(ptr, v0, v1, "mskor"));
                    } else if (name == "ds_add_f32" || name == "ds_add_rtn_f32") {
                        // DXIL has no float atomic on group shared memory, so
                        // the add is the compare-exchange loop's float step.
                        assign_first_write(inst, lds_rmw_other(ptr, v0, mod.I32(0), "add"));
                    } else {
                        std::optional<dxil::Rmw> rmw;
                        if (name == "ds_add_u32" || name == "ds_add_rtn_u32") rmw = dxil::Rmw::Add;
                        else if (name == "ds_and_b32" || name == "ds_and_rtn_b32") rmw = dxil::Rmw::And;
                        else if (name == "ds_or_b32" || name == "ds_or_rtn_b32") rmw = dxil::Rmw::Or;
                        else if (name == "ds_xor_b32" || name == "ds_xor_rtn_b32") rmw = dxil::Rmw::Xor;
                        else if (name == "ds_min_i32" || name == "ds_min_rtn_i32") rmw = dxil::Rmw::Min;
                        else if (name == "ds_max_i32" || name == "ds_max_rtn_i32") rmw = dxil::Rmw::Max;
                        else if (name == "ds_min_u32" || name == "ds_min_rtn_u32") rmw = dxil::Rmw::UMin;
                        else if (name == "ds_max_u32" || name == "ds_max_rtn_u32") rmw = dxil::Rmw::UMax;
                        else if (name == "ds_wrxchg_b32" || name == "ds_wrxchg_rtn_b32") rmw = dxil::Rmw::Xchg;
                        if (rmw.has_value()) {
                            assign_first_write(inst, mod.EmitAtomic(cur, *rmw, ptr, v0));
                        } else {
                            record_unsupported(name);
                            for (const auto& [r, sv] : inst.writes) {
                                val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                            }
                        }
                    }
                } else {
                    // A `ds_*` form with no data operand that no branch above
                    // names: reported rather than only zeroed.
                    if (name != "ds_nop") record_unsupported(name);
                    for (const auto& [r, sv] : inst.writes) {
                        val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                    }
                }
            } else if (const auto* sopp = std::get_if<SoppFields>(&inst.fields)) {
                // The scalar program-control forms that are left once the
                // structuring has taken the branches and the program's own end:
                // the ones with a state of their own, and the ones a runner
                // answers rather than the hardware (stage F39).  A form this
                // chain does not name is named in the report below, so a
                // program-control instruction never disappears silently.
                if (name == "s_barrier") {
                    if (emulate_wave64 && lane_independence.BarrierIsElidable(b)) {
                        // Stage F45: a 64-lane program emulated as two 32-lane
                        // host waves needs no barrier inside a loop whose body
                        // touches neither the group's shared block nor another
                        // lane's value.  A program that is not being emulated
                        // keeps every barrier it wrote, because the console
                        // itself may need it to hold the group's waves together.
                        ++barriers_elided;
                    } else {
                        // The group barrier every lane of the group waits at.
                        // It orders every UAV write made before it and holds
                        // the group's waves at the barrier, which is DXIL's
                        // thread-group and UAV-global pair (0x1 | 0x4).  The
                        // group-shared flag cannot be named beside the UAV one
                        // - the validator takes the wider of the two - so the
                        // write is the UAV global alone (stage F39).
                        mod.EmitCall(cur, ensure_barrier(),
                                     {mod.I32(80u), mod.I32(lds_shared_stage ? 0x5u : 0x2u)});
                    }
                } else if (name == "s_wakeup" || name == "s_icache_inv" ||
                           name == "s_version" || name == "s_subvector_loop_begin" ||
                           name == "s_subvector_loop_end") {
                    // No state and no effect on the values the program holds:
                    // waking the waves that are asleep and invalidating an
                    // instruction cache a lifted module does not have.
                } else if (name == "s_sendmsg" || name == "s_sendmsghalt") {
                    // A message to the console's debug interface, which is where
                    // the console writes its own assertions and performance
                    // counters.  A lifted module has no such interface, so the
                    // write is answered by nothing rather than by a broken
                    // module; the halt variant still halts the wave it was
                    // issued on, which is the wave end below.
                    if (name == "s_sendmsghalt") {
                        if (shader_mode_traps) {
                            // Issue #639: the halt is a wave end wherever it
                            // sits, so it leaves the block through the shared
                            // trap exit and the block's own exit edges go.
                            mod.Terminate(cur, dxil::Term::Br(ensure_trap_block()));
                            block_ended = true;
                            trap_ended[b] = 1u;
                            if (inst_index + 1u < block.insts.size()) ++mid_block_traps;
                        } else {
                            mod.Terminate(cur, dxil::Term::Ret());
                            block_ended = true;
                        }
                    }
                } else if (name == "s_sethalt" || name == "s_setkill" ||
                           name == "s_trap") {
                    // The three ways a program ends a wave before its own end:
                    // halting it, killing it, and trapping it.  DXIL's thread
                    // end is the only exit a module has, so with issue #639's
                    // switch off a form that closes its block ends this thread
                    // there and one in the middle of a block leaves the block
                    // whole (stage F39).  With the switch on a form in the middle
                    // of a block ends it too: the block branches to one shared
                    // trap block that returns, the block's own exit edges are
                    // gone, and the phi and loop wiring below drop the incoming
                    // entries that named those edges, so no phi is left with a
                    // dead edge.  A block that only this trap block reached is
                    // never laid out because the writer emits only blocks
                    // reachable from the entry.
                    if (shader_mode_traps) {
                        mod.Terminate(cur, dxil::Term::Br(ensure_trap_block()));
                        block_ended = true;
                        trap_ended[b] = 1u;
                        if (inst_index + 1u < block.insts.size()) ++mid_block_traps;
                    } else if (&inst == &block.insts.back()) {
                        mod.Terminate(cur, dxil::Term::Ret());
                        block_ended = true;
                    }
                } else if (name == "s_round_mode" || name == "s_denorm_mode") {
                    // Writes to the mode register's rounding and denormal fields.
                    // The value is recorded in the model so a `s_getreg_b32` of
                    // the same field reads back what the program wrote, but the
                    // float operations after it keep the rounding the DXIL module
                    // was compiled with (stage F39).  With issue #639's switch on
                    // a write that changes either field and can be followed by a
                    // float operation is recorded in the report and refused under
                    // kReject instead of staying silent.
                    const uint32_t id = static_cast<uint32_t>(HwReg::kMode);
                    const HwRegField field = name == "s_round_mode"
                                                 ? HwRegField{id, 0u, 4u, false}
                                                 : HwRegField{id, 4u, 4u, false};
                    const uint32_t value = sopp->imm;
                    if (shader_mode_traps && mode_write_touches_float_fields(field) &&
                        mode_write_changes_float_fields(field, value, true)) {
                        flag_float_mode_write(name, b, inst_index);
                    }
                    hwreg_write(id, b, hwreg_field_write(hwreg_read(id, b), field,
                                                         mod.I32(value)));
                } else {
                    record_unsupported(name);
                }
            } else if (const auto* exp = std::get_if<ExpFields>(&inst.fields)) {
                // Pixel discard: the export to the null target with the valid
                // mask bit set.  The program has already narrowed EXEC to the
                // lanes that survive, and the export's fourth source is the
                // per-lane keep bit (`1` keeps the lane), so the lanes whose
                // bit is zero are the ones DXIL's `dx.op.discard` ends.  An
                // export that is also `done` finishes the shader there: the
                // rest of the block is not reachable for any lane.
                // The console's null exports: the pixel stage's discard target
                // (9) and the GFX10 null target (8).  On the stages with
                // parameter exports the targets from 32 up are `param0..31`,
                // real outputs: the console's own container lists them in its
                // output signature (a VS `exp param0` at target 32 is its
                // TEXCOORD0 row).  Only the compute stages have no exports past
                // the parameter range to keep.
                const bool param_export_stage = program.stage == HwStage::Vs ||
                                                program.stage == HwStage::Hs ||
                                                program.stage == HwStage::Es ||
                                                program.stage == HwStage::Gs;
                if (exp->target == kExpNullTarget || exp->target == kExpNullTargetGfx10 ||
                    (program.stage != HwStage::Ps && program.stage != HwStage::Ms &&
                     !param_export_stage && exp->target >= 32u)) {
                    if (program.stage == HwStage::Ps && exp->vm && exp->src[3].has_value()) {
                        const dxil::V keep_mask = read_op(cur, inst, *exp->src[3]);
                        const dxil::V keep = mod.EmitCmp(
                            cur, dxil::pred::kNe,
                            mod.EmitBin(cur, dxil::Bin::And, keep_mask, mod.I32(1u)),
                            mod.I32(0u));
                        mod.EmitCall(cur, ensure_discard(),
                                     {mod.I32(82),
                                      mod.EmitBin(cur, dxil::Bin::Xor, keep, mod.Bool(true))});
                    }
                    if (exp->done) {
                        mod.Terminate(cur, dxil::Term::Ret());
                        block_ended = true;
                    }
                    continue;
                }
                uint8_t usage = 0;
                // A mesh program writes its own vertex (the position and the
                // attributes of the lane's vertex), its primitive's attributes
                // and, for `prim`, its primitive's connectivity; `storeVertexOutput`
                // and `storePrimitiveOutput` name the output by its place in the
                // signature the export belongs to, not by its register row.
                const bool mesh_connectivity = is_mesh && exp->target == kMeshPrimExportTarget;
                const bool mesh_prim_attr =
                    is_mesh && exp->target >= mesh_prim_param_base && exp->target < 64u;
                const dxil::V thread = is_mesh ? mesh_thread() : dxil::V{};
                uint32_t mesh_id = 0;
                if (is_mesh && !mesh_connectivity) {
                    auto& ids = mesh_prim_attr ? mesh_prim_ids : mesh_out_ids;
                    bool found = false;
                    for (const auto& [target, id] : ids) {
                        if (target == exp->target) {
                            mesh_id = id;
                            found = true;
                        }
                    }
                    if (!found) {
                        // A new export takes the next row of its own
                        // signature; the position and the attributes of one
                        // vertex must not share a row.
                        mesh_id = static_cast<uint32_t>(ids.size());
                        ids.emplace_back(exp->target, mesh_id);
                    }
                }
                if (mesh_connectivity) {
                    // The `prim` export is the primitive's connectivity: each
                    // enabled column is one primitive's index word, packed as
                    // its vertices' indices one byte each from the low byte up
                    // (three of them for a triangle, the first two for a line
                    // and the first for a point).  The lane writes column `k`
                    // at primitive slot `thread + k * group`, so a column whose
                    // slot is past the declared maximum has no slot in the ring
                    // and is dropped.
                    const uint32_t group_threads =
                        std::max<uint32_t>(1u, static_cast<uint32_t>(program.threads[0]) *
                                                   static_cast<uint32_t>(program.threads[1]) *
                                                   static_cast<uint32_t>(program.threads[2]));
                    for (uint32_t col = 0; col < kMeshPrimExportColumns; ++col) {
                        if (!exp->src[col].has_value()) continue;
                        const uint32_t base = col * group_threads;
                        if (base >= program.mesh_max_primitives) continue;
                        const dxil::V word = read_op(cur, inst, *exp->src[col]);
                        const dxil::V index0 = mod.EmitBin(cur, dxil::Bin::And, word, mod.I32(0xFFu));
                        const dxil::V index1 = mod.EmitBin(
                            cur, dxil::Bin::And,
                            mod.EmitBin(cur, dxil::Bin::LShr, word, mod.I32(8u)), mod.I32(0xFFu));
                        const dxil::V index2 = mod.EmitBin(
                            cur, dxil::Bin::And,
                            mod.EmitBin(cur, dxil::Bin::LShr, word, mod.I32(16u)), mod.I32(0xFFu));
                        dxil::V slot = thread;
                        if (base != 0u) {
                            slot = mod.EmitBin(cur, dxil::Bin::Add, slot, mod.I32(base));
                        }
                        mod.EmitCall(cur, ensure_emit_indices(),
                                     {mod.I32(169), slot, index0, index1, index2});
                    }
                }
                // The primitive's connectivity export names no signature at all
                // (the index ring a mesh program writes is
                // `dx.op.emitIndices`), so it creates no element and stores
                // nothing.
                // F46, issue #176: a render target is the pixel stage's own
                // export family.  On every other graphics stage a target below
                // 8 is an attribute of the vertex the program exports, and
                // naming it SV_Target there is a module dxil.dll refuses
                // ("Semantic 'SV_Target' is invalid as vs Output").  A lifted
                // vertex program's parameter exports are TEXCOORD elements.
                const bool is_mrt = exp->target < 8u && program.stage == HwStage::Ps;
                const bool is_pos = (exp->target >= 12u && exp->target <= (is_mesh ? 16u : 15u));
                // Every other export writes one element of the signature it
                // belongs to.  `storeOutput` names the output by that element's
                // place in the signature and not by the console's export target,
                // which only happens to be the place for a pixel shader's MRTs:
                // a position export at target 12 is the first element of a
                // vertex-shaped signature, not its thirteenth.
                const bool export_target_is_row = !(is_mesh || is_hull || is_domain || is_geom);
                std::vector<dxil::SigElement>& sig = mesh_prim_attr ? prim_outputs : outputs;
                uint32_t out_id = 0;
                if (!mesh_connectivity) {
                    dxil::SigElement se{};
                    se.name = is_mrt ? "SV_Target" : (is_pos ? "SV_Position" : "TEXCOORD");
                    se.comp = 9u;
                    if (is_mesh) {
                        // A mesh program names a parameter by its place in the
                        // parameter block (`param0..31`), so a vertex attribute
                        // and a primitive attribute never collide.
                        se.index = is_mrt ? exp->target
                                          : (is_pos ? 0u
                                                    : static_cast<uint32_t>(exp->target) - 32u);
                        se.kind = is_mrt ? 16u : (is_pos ? 3u : 0u);
                        // A primitive's attributes are constant over the
                        // primitive, as the container's PSG1 part says.
                        se.interp = mesh_prim_attr ? 1u : 0u;
                    } else {
                        se.index =
                            is_mrt ? exp->target
                                   : (is_pos ? 0u
                                             : (exp->target >= 32u
                                                    ? static_cast<uint32_t>(exp->target) - 32u
                                                    : static_cast<uint32_t>(exp->target)));
                        se.kind = is_mrt ? 16u : (is_pos ? 3u : 0u);
                        se.interp = 0u;
                    }
                    // A mesh program's outputs take a row of their own, named
                    // by their place in the signature they belong to.  A pixel
                    // shader's MRTs keep the console's target as their row,
                    // which is the render target slot; the other stages pack
                    // their elements from row 0.
                    se.row = is_mesh ? mesh_id : (export_target_is_row ? exp->target : 0u);
                    if (!is_mesh && program.stage == HwStage::Vs && exp->target >= 32u) {
                        // A vertex parameter export (param0..31, console target
                        // 32..63) cannot keep its target as the row: the row
                        // must fit the 32-row signature limit, and param0 is
                        // the TEXCOORD0 row the pixel stage reads at row 0.
                        // Use the parameter number as the row and step over a
                        // row another element already holds.
                        const uint32_t param = static_cast<uint32_t>(exp->target) - 32u;
                        uint32_t row = param;
                        auto row_used = [&](uint32_t r) {
                            for (const auto& e : sig) {
                                if (e.row == r) return true;
                            }
                            return false;
                        };
                        if (row >= 32u || row_used(row)) {
                            row = 32u;
                            for (uint32_t cand = 0; cand < 32u; ++cand) {
                                if (!row_used(cand)) {
                                    row = cand;
                                    break;
                                }
                            }
                        }
                        se.row = row;
                    }
                    se.col = 0u;
                    se.cols = 4u;
                    bool found = false;
                    for (size_t i = 0; i < sig.size(); ++i) {
                        if (sig[i].name == se.name && sig[i].index == se.index &&
                            sig[i].row == se.row) {
                            out_id = static_cast<uint32_t>(i);
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        out_id = static_cast<uint32_t>(sig.size());
                        if (!export_target_is_row) se.row = out_id;
                        sig.push_back(std::move(se));
                    }
                }
                for (uint8_t col = 0; col < 4u && !mesh_connectivity; ++col) {
                    if (exp->src[col].has_value()) {
                        usage |= static_cast<uint8_t>(1u << col);
                        const dxil::V fval = read_f32(cur, inst, *exp->src[col]);
                        if (is_mesh && mesh_prim_attr) {
                            // The primitive's attribute row, written for the
                            // lane's own primitive slot.
                            mod.EmitCall(cur, ensure_store_primitive_out(),
                                         {mod.I32(172), mod.I32(out_id), mod.I32(0),
                                          mod.I8(col), fval, thread});
                        } else if (is_mesh) {
                            mod.EmitCall(cur, ensure_store_vertex_out(),
                                         {mod.I32(171), mod.I32(out_id), mod.I32(0),
                                          mod.I8(col), fval, thread});
                        } else if (is_hull) {
                            // A hull invocation owns one output control point,
                            // and its exports are that point's attributes: the
                            // row is the point the invocation was given.
                            const dxil::V cp = mod.EmitCall(cur, ensure_output_cp_id(),
                                                            {mod.I32(107)});
                            mod.EmitCall(
                                cur,
                                ensure_store_out_f32(),
                                {mod.I32(5), mod.I32(out_id), cp, mod.I8(col), fval});
                        } else {
                            mod.EmitCall(
                                cur,
                                ensure_store_out_f32(),
                                {mod.I32(5), mod.I32(out_id), mod.I32(0), mod.I8(col), fval});
                        }
                    }
                }
                if (usage != 0) {
                    // The element covers the components the program writes and
                    // no more: a signature that declared four of them while the
                    // export only wrote one is refused ("Not all elements of
                    // output SV_Position were written"), and a program that
                    // writes a position's x alone is a program that means it.
                    sig[out_id].usage = usage;
                    // A position is a float4 whatever the program writes into
                    // it; every other element covers the components it writes
                    // and no more, because a signature that declared four of
                    // them while the export only wrote one is refused ("Not all
                    // elements of output ... were written").
                    uint8_t cols = 4u;
                    if (!is_pos) {
                        cols = 1u;
                        for (uint8_t c = 0; c < 4u; ++c) {
                            if ((usage & (1u << c)) != 0u) cols = static_cast<uint8_t>(c + 1u);
                        }
                    }
                    sig[out_id].cols = cols;
                }
            } else {
                // No branch of the lowering names this form.  Name it here
                // rather than only zeroing what it writes: a caller that asks
                // for `kReject` gets a refusal naming the opcode, and one that
                // asks for `kDiagnose` finds it in the report.
                record_unsupported(name);
                for (const auto& [r, sv] : inst.writes) {
                    val_map[sv] = (r.kind == Reg::Kind::Scc) ? mod.Bool(false) : mod.I32(0);
                }
            }
            }  // the instruction loop of this half's pass
            // A lowering that ended the block to build a loop of its own (the
            // LDS compare-exchange loops) leaves the other half of a paired
            // wave with no block of this one to be emitted into, so a paired
            // program that reaches one is refused rather than lowered with half
            // of its state missing.
            if (halves > 1u && cur != db && !block_ended) {
                return Status::Error(
                    StatusCode::UnsupportedFormat,
                    "a paired wave64 program reaches a form whose lowering builds a loop of "
                    "its own (an LDS compare-exchange loop), which the two halves cannot share");
            }
            if (block_ended) break;
        }
        val_map.half = 0;

        // Stage F45: a recovered whole-wave reduction is one intrinsic, not a
        // loop.  The value the accumulator enters the header with is reduced
        // across the wave here, and the back edge the latch would have taken is
        // never taken, so the loop body runs at most once and the intrinsic's
        // answer - not the body's own accumulation - is what the exit block's phi
        // carries out.  The body is still lowered: its blocks stay reachable from
        // the header the program wrote, so the module keeps the shape the IR
        // named and no value is left without a block that defines it.
        // The recovered reduction this block belongs to, header and latch both:
        // the header emits the intrinsic and the latch must never take its back
        // edge. Issue #573: the lookup was the header's alone, so at the latch
        // it found nothing, the back edge stayed live, and the exit phi carried
        // the intrinsic from the loop's last iteration instead of the answer the
        // header computed on the value the loop entered with.
        const WaveReduction* reduction =
            collapse_reductions ? wave_reductions.ReductionOfBlock(b) : nullptr;
        if (reduction != nullptr && reduction->header == b && !block_ended &&
            reduction->shape == WaveReductionShape::kWholeWave) {
            const dxil::V carried = get_val(reduction->carried, i32_t);
            const bool bits_form = reduction->kind == WaveReductionKind::kBitAnd ||
                                   reduction->kind == WaveReductionKind::kBitOr ||
                                   reduction->kind == WaveReductionKind::kBitXor;
            const uint32_t kind_value =
                static_cast<uint32_t>(reduction->kind) -
                (bits_form ? static_cast<uint32_t>(WaveReductionKind::kBitAnd) : 0u);
            const uint32_t sign_value = reduction->is_signed ? 0u : 1u;
            dxil::V reduced{};
            if (bits_form) {
                reduced = mod.EmitCall(cur, ensure_wave_active_bit(),
                                       {mod.I32(120u), carried, mod.I8(kind_value)});
            } else if (reduction->is_float) {
                const dxil::V as_float = mod.EmitCast(cur, dxil::Cast::Bitcast, carried, f32_t);
                const dxil::V across = mod.EmitCall(
                    cur, ensure_wave_active_op_f32(),
                    {mod.I32(119u), as_float, mod.I8(kind_value), mod.I8(0u)});
                reduced = mod.EmitCast(cur, dxil::Cast::Bitcast, across, i32_t);
            } else {
                reduced = mod.EmitCall(
                    cur, ensure_wave_active_op(),
                    {mod.I32(119u), carried, mod.I8(kind_value), mod.I8(sign_value)});
            }
            ++wave_reductions_applied;
            reduction_results[reduction->exit] = {reduced, b};
        }

        if (block_ended) {
            // The block ended inside an instruction; its terminator is already
            // written.
        } else if (reduction != nullptr && reduction->latch == b &&
                   reduction->shape == WaveReductionShape::kWholeWave) {
            // The back edge of a recovered reduction is never taken: the
            // intrinsic already answered what the loop would have accumulated.
            ++wave_reduction_back_edges_elided;
            mod.Terminate(cur, dxil::Term::CondBr(mod.Bool(false),
                                                 dxil_blocks[block.exit.taken],
                                                 dxil_blocks[block.exit.not_taken]));
        } else if (block.exit.kind == Exit::Kind::Jump) {
            mod.Terminate(cur, dxil::Term::Br(dxil_blocks[block.exit.taken]));
        } else if (ring != nullptr && ring->latch == b) {
            // F4: a collapsed waterfall loop does its whole job in one pass, so
            // the `s_cbranch_execnz` that would come back for the next index
            // never comes back.  The edge stays in the graph — the loop's phis
            // still have an entry for it — but it is never taken.
            mod.Terminate(cur, dxil::Term::CondBr(mod.Bool(false),
                                                 dxil_blocks[block.exit.taken],
                                                 dxil_blocks[block.exit.not_taken]));
        } else if (block.exit.kind == Exit::Kind::Indirect) {
            // A bounded indirect branch (`s_setpc_b64` over the handful of
            // targets the IR resolved) lowers as the compare cascade a dispatch
            // needs: the address the program computed is compared with each
            // target's own offset, in the order the IR named them, and the last
            // one is the fall-through of the cascade.  A lane that matches none
            // of them leaves the shader, which is what a return past the
            // program's own blocks means (stage F25).
            dxil::V address = mod.I32(0);
            if (!block.insts.empty()) {
                const IrInst& last = block.insts.back();
                if (const auto* sop = std::get_if<SopFields>(&last.fields)) {
                    if (!sop->src.empty()) address = read_op(cur, last, sop->src[0]);
                }
            }
            const std::vector<size_t>& targets = block.exit.targets;
            if (!targets.empty() && !block_ended) {
                // The cascade is a chain of conditional branches, so every
                // test but the last needs a block of its own.
                size_t test_block = cur;
                for (size_t k = 0; k < targets.size(); ++k) {
                    const dxil::V match = mod.EmitCmp(
                        test_block, dxil::pred::kEq, address,
                        mod.I32(static_cast<uint32_t>(ir.blocks[targets[k]].offset)));
                    edge_end[{b, targets[k]}] = test_block;
                    if (k + 1u == targets.size()) {
                        mod.Terminate(test_block, dxil::Term::Br(dxil_blocks[targets[k]]));
                        break;
                    }
                    const size_t unmatched = mod.NewBlock();
                    mod.Terminate(test_block,
                                  dxil::Term::CondBr(match, dxil_blocks[targets[k]],
                                                     unmatched));
                    test_block = unmatched;
                }
                cur = test_block;
            } else if (!block_ended) {
                if (is_amplification) emit_dispatch_mesh(cur);
                mod.Terminate(cur, dxil::Term::Ret());
            }
        } else if (block.exit.kind == Exit::Kind::Branch) {
            dxil::V cond = mod.Bool(false);
            bool invert = false;
            if (!block.insts.empty()) {
                const auto& last = block.insts.back();
                const std::string_view nm =
                    last.machine.name ? std::string_view(last.machine.name) : std::string_view{};
                if (nm == "s_cbranch_execz" || nm == "s_cbranch_execnz") {
                    const MaskBranchProof* proof = masks.BranchOf(b);
                    if (proof != nullptr) {
                        // Stage F45: the canonical mask table proved what the
                        // tested mask is for every wave, so the test is the
                        // constant it proved and no per-lane mask arithmetic is
                        // emitted for it.
                        cond = mod.Bool(proof->always_active);
                        ++mask_branches_proven;
                    } else {
                        // A branch tests the whole 64-lane wave, both halves of
                        // a paired one included: a lane left enabled in either
                        // half is a lane left enabled.
                        cond = any_half(cur, [&]() { return exec_active(cur, last); });
                    }
                    invert = (nm == "s_cbranch_execz");
                } else if (nm == "s_cbranch_vccz" || nm == "s_cbranch_vccnz") {
                    // `vcc` holds a compare's outcome across the wave: a lane
                    // of it set means the compare held somewhere, and a zero
                    // pair means it held nowhere.
                    cond = any_half(cur, [&]() {
                        return mask_active(cur, last, kOperandVcc, mask_dwords)
                            .value_or(mod.Bool(false));
                    });
                    invert = (nm == "s_cbranch_vccz");
                    if (std::binary_search(helper_lane_exit_blocks.begin(),
                                           helper_lane_exit_blocks.end(), b)) {
                        // Issue #1157: the exit test is the wave reduction of
                        // the lanes' own compare bits.  A pixel program's lanes
                        // outside the active mask (its quad helper lanes) test
                        // their own value: the reduction of a single lane is
                        // its own bit (the reduction is idempotent), so the
                        // condition selects the active lanes' reduction and
                        // leaves helper lanes their own predicate bit.
                        const dxil::V lane = guest_lane_at(cur);
                        const dxil::V low_shift =
                            mod.EmitBin(cur, dxil::Bin::And, lane, mod.I32(31u));
                        const dxil::V upper =
                            mask_dwords > 1u
                                ? mod.EmitCmp(cur, dxil::pred::kUgeI, lane, mod.I32(32u))
                                : mod.Bool(false);
                        auto word_from_reads = [&](const Reg& reg) -> dxil::V {
                            for (const auto& [read_reg, read_value] : last.reads) {
                                if (read_reg == reg) return get_val(read_value, i32_t);
                            }
                            return mod.I32(0u);
                        };
                        auto pick_word = [&](uint8_t first) -> dxil::V {
                            dxil::V word = word_from_reads(
                                Reg::S(static_cast<uint8_t>(first)));
                            if (mask_dwords > 1u) {
                                const dxil::V high = word_from_reads(
                                    Reg::S(static_cast<uint8_t>(first + 1u)));
                                word = mod.EmitSelect(cur, upper, high, word);
                            }
                            return word;
                        };
                        auto lane_bit_of = [&](dxil::V word) -> dxil::V {
                            const dxil::V shifted =
                                mod.EmitBin(cur, dxil::Bin::LShr, word, low_shift);
                            return mod.EmitCmp(cur, dxil::pred::kNe,
                                               mod.EmitBin(cur, dxil::Bin::And, shifted,
                                                           mod.I32(1u)),
                                               mod.I32(0u));
                        };
                        auto pick_exec_word = [&]() -> dxil::V {
                            dxil::V word = exec_dword_at(b, 0u);
                            if (mask_dwords > 1u) {
                                word = mod.EmitSelect(cur, upper, exec_dword_at(b, 1u), word);
                            }
                            return word;
                        };
                        const dxil::V own = lane_bit_of(pick_word(kOperandVcc));
                        const dxil::V active_bit = lane_bit_of(pick_exec_word());
                        const dxil::V active_pred =
                            mod.EmitBin(cur, dxil::Bin::And, own, active_bit);
                        auto wave_any = [&](dxil::V predicate) -> dxil::V {
                            const dxil::V ballot = mod.EmitCall(
                                cur, ensure_wave_ballot(), {mod.I32(116u), predicate});
                            const dxil::V both = mod.EmitBin(
                                cur, dxil::Bin::Or, mod.EmitExtract(cur, ballot, 0u),
                                mod.EmitExtract(cur, ballot, 1u));
                            return mod.EmitCmp(cur, dxil::pred::kNe, both, mod.I32(0u));
                        };
                        cond = mod.EmitSelect(cur, active_bit, wave_any(active_pred), own);
                        ++helper_lane_exit_tests;
                    }
                } else {
                    if (nm == "s_cbranch_scc0") invert = true;
                    // The scalar bit is one value for the wave, so a paired
                    // wave takes the branch when either half's copy of it is
                    // set.
                    cond = any_half(cur, [&]() {
                        for (const auto& [r, sv] : last.reads) {
                            if (r.kind == Reg::Kind::Scc) return get_val(sv, i1_t);
                        }
                        return mod.Bool(false);
                    });
                }
                if (invert) {
                    cond = mod.EmitBin(cur, dxil::Bin::Xor, cond, mod.Bool(true));
                }
            }
            mod.Terminate(
                cur,
                dxil::Term::CondBr(
                    cond,
                    dxil_blocks[block.exit.taken],
                    dxil_blocks[block.exit.not_taken]));
        } else {
            // An amplification program dispatches before it returns.
            if (is_amplification) emit_dispatch_mesh(cur);
            mod.Terminate(cur, dxil::Term::Ret());
        }
        block_end[b] = cur;
    }

    // A program with a form this lift could not lower is either refused whole
    // with the forms named, or reported once the module is written.  Both modes
    // are explicit: there is no path where an instruction disappears from the
    // lowering without a caller being able to see which one it was.
    if (!unsupported_opcodes.empty()) {
        std::vector<std::string> sorted = unsupported_opcodes;
        std::sort(sorted.begin(), sorted.end());
        if (options.unsupported_opcode == LiftOptions::UnsupportedOpcode::kReject) {
            std::string list;
            for (const auto& op : sorted) {
                if (!list.empty()) list += ", ";
                list += op;
            }
            return Status::Error(StatusCode::UnsupportedFormat,
                                 std::string(kUnsupportedOpcodeRefusalPrefix) + list);
        }
        unsupported_opcodes = std::move(sorted);
    }

    // ---- i354: a bounded counter and a real exit edge on every natural loop ----
    //
    // `dxil.dll` refuses a loop that has nothing but a back edge ("Loop must
    // have break"), and the module's own optimizer produces exactly that shape
    // from a loop whose carried value it can fold: the header phi's back-edge
    // incoming resolves to the phi itself, every use of it resolves to the
    // value the loop entered with, and what is left is `br label %self`.  The
    // refusal is the validator's rule about a control flow graph, not a defect
    // of one program, so it is answered where the graph is emitted: every
    // natural loop the structuring named gets an iteration-counter phi in its
    // header and a guard edge that leaves the program when the counter reaches
    // the stage's cap.  That exit exists whatever the program's own data does,
    // so no loop this pass bounds can be folded into one that has none.  A loop
    // a lowering helper builds for itself (the LDS compare-exchange loop, the
    // recovered wave reduction) is not walked here: those keep their own
    // data-dependent exits, and this report does not count them.
    //
    // The header keeps the predecessors its phis were wired for, and that is
    // what the shape below is for: the counter is a phi in the header itself,
    // the header's own terminator moves behind the guard into a continuation
    // block, and the counter's back-edge value is a `+ 1` emitted in the block
    // that carries the edge.  The abort block leaves the program, and the lift
    // states how many loops were bounded and at what cap in `LiftReport`, so a
    // module that carries the guard is never a silent truncation.
    const uint32_t loop_counter_cap = LoopCounterCap(program.stage);
    uint32_t loop_guards = 0;
    uint32_t loop_literal_exempt = 0;
    std::vector<uint32_t> guarded_loop_indices;
    std::vector<size_t> guarded_headers;
    std::map<size_t, dxil::V> loop_counter;
    // Issue #840: for a loop whose body holds a group barrier the increment is
    // emitted in the guard block ahead of the body, and this is that value.
    std::map<size_t, dxil::V> loop_ahead;
    std::map<size_t, std::vector<size_t>> loop_latches;
    // A block whose terminator the guard moved into a continuation: the edge the
    // block used to carry is the continuation's now, so a phi that names the
    // block as an incoming edge names the continuation, and a counter increment
    // is emitted where the back edge is.
    std::map<size_t, size_t> moved_terminator;
    auto carried_edge_block = [&](size_t block) -> size_t {
        for (;;) {
            const auto moved = moved_terminator.find(block);
            if (moved == moved_terminator.end()) return block;
            block = moved->second;
        }
    };
    // First the guards, so a header that is also a latch of another loop has
    // already moved its edge when the counters below are wired.
    LiteralCountedLookup literal_counted(ir);
    auto loop_has_group_barrier = [&](const LoopRegion& loop) {
        for (size_t b : loop.blocks) {
            if (b >= ir.blocks.size()) continue;
            for (const IrInst& inst : ir.blocks[b].insts) {
                const std::string_view name = inst.machine.name != nullptr
                                                  ? std::string_view(inst.machine.name)
                                                  : std::string_view{};
                if (name == "s_barrier" || name.rfind("ds_gws", 0) == 0) return true;
            }
        }
        return false;
    };
    for (size_t loop_index = 0; loop_index < control_flow.loops.size(); ++loop_index) {
        const LoopRegion& loop = control_flow.loops[loop_index];
        const size_t header = loop.header;
        if (header >= ir.blocks.size()) continue;
        if (ir.blocks[header].preds.empty()) continue;
        // Issue #639: a loop carrying a block whose own exit was replaced by a
        // trap still has a real exit edge (the trap block), so it needs no
        // guard, and the counter phi below must not name the edges the trap took
        // away.
        bool loop_has_trap_exit = false;
        for (size_t member : loop.blocks) {
            if (member < trap_ended.size() && trap_ended[member] != 0u) {
                loop_has_trap_exit = true;
                break;
            }
        }
        if (loop_has_trap_exit) continue;
        // Issue #527: a loop that counts itself to a literal constant has a
        // finite iteration count the program states, so it keeps its own exit
        // and no stage-scaled guard is put on it.
        if (literal_counted.Qualifies(loop)) {
            ++loop_literal_exempt;
            continue;
        }
        const size_t hb = dxil_blocks[header];
        if (loop_has_group_barrier(loop) && block_end[header] == hb &&
            mod.Terminator(hb).has_value()) {
            // Issue #840: the loop body holds a group barrier, so the bound
            // goes in front of the body rather than at the back edge: the
            // header's body and its own terminator move to a continuation
            // block, and the header keeps its phis and the edges that enter it
            // as the guard block.  The increment and the exit test are then
            // emitted before the first instruction of the body, hence before
            // any group barrier in it.
            const size_t body = mod.NewBlock();
            mod.MoveBody(hb, body);
            loop_counter[header] = mod.EmitPhi(hb, i32_t);
            loop_ahead[header] = mod.EmitBin(hb, dxil::Bin::Add, loop_counter[header],
                                             mod.I32(1u));
            loop_latches[header] = loop.latches;
            guarded_headers.push_back(header);
            const size_t abort_block = mod.NewBlock();
            mod.Terminate(abort_block, dxil::Term::Ret());
            const dxil::V within = mod.EmitCmp(hb, dxil::pred::kUltI, loop_counter[header],
                                              mod.I32(loop_counter_cap));
            mod.Terminate(hb, dxil::Term::CondBr(within, body, abort_block));
            moved_terminator[hb] = body;
            block_end[header] = body;
            guarded_loop_indices.push_back(static_cast<uint32_t>(loop_index));
            ++loop_guards;
            continue;
        }
        const size_t base = carried_edge_block(block_end[header]);
        const std::optional<dxil::Term> original = mod.Terminator(base);
        // A block no terminator was written for is a block nothing leaves, so it
        // cannot be the header of a loop that reached the structurer: skip it
        // rather than emit a counter no edge feeds.
        if (!original.has_value()) continue;
        loop_counter[header] = mod.EmitPhi(dxil_blocks[header], i32_t);
        loop_latches[header] = loop.latches;
        guarded_headers.push_back(header);
        const size_t continuation = mod.NewBlock();
        mod.Terminate(continuation, *original);
        const size_t abort_block = mod.NewBlock();
        mod.Terminate(abort_block, dxil::Term::Ret());
        const dxil::V within = mod.EmitCmp(base, dxil::pred::kUltI, loop_counter[header],
                                          mod.I32(loop_counter_cap));
        mod.Terminate(base, dxil::Term::CondBr(within, continuation, abort_block));
        moved_terminator[base] = continuation;
        guarded_loop_indices.push_back(static_cast<uint32_t>(loop_index));
        ++loop_guards;
    }
    // Issue #527: opt-in host loop report.  With BLACKWALL_LOOP_REPORT=1 the
    // lift records the guarded loops of the program under its code digest and
    // the host prints the program once, naming the program hash and each loop
    // index whose guard can leave at the cap.  Off by default; the report
    // never changes the emitted module.
    if (LoopReportEnabled()) {
        static LoopCapReportSink report_sink;
        static std::mutex report_print_mutex;
        const uint64_t program_hash =
            program.code.empty()
                ? kLiftCacheFnvOffsetBasis
                : LiftCacheChecksum(program.code.data(), program.code.size());
        if (report_sink.Record(program_hash, guarded_loop_indices, loop_literal_exempt,
                               helper_lane_exit_tests)) {
            const std::string line = FormatLoopCapReportLine(
                program_hash, guarded_loop_indices, loop_literal_exempt,
                helper_lane_exit_tests);
            std::lock_guard<std::mutex> lock(report_print_mutex);
            std::fprintf(stderr, "[Blackwall][d3d12_xs] %s\n", line.c_str());
        }
    }
    // Then the counters: zero on every edge into the loop from outside, and the
    // latch's own count plus one on every back edge.
    for (size_t header : guarded_headers) {
        const IrBlock& header_ir = ir.blocks[header];
        const std::vector<size_t>& latches = loop_latches[header];
        std::vector<std::pair<dxil::V, size_t>> incoming;
        incoming.reserve(header_ir.preds.size());
        std::map<size_t, dxil::V> increments;
        const auto ahead = loop_ahead.find(header);
        for (size_t pred : header_ir.preds) {
            // Issue #639: a predecessor whose block ended on a trap no longer
            // branches to the header, so the counter phi must not name it.
            if (pred < trap_ended.size() && trap_ended[pred] != 0u) continue;
            const auto edge = edge_end.find({pred, header});
            const size_t edge_block = carried_edge_block(
                edge != edge_end.end() ? edge->second : block_end[pred]);
            if (std::find(latches.begin(), latches.end(), pred) == latches.end()) {
                incoming.emplace_back(mod.I32(0u), edge_block);
                continue;
            }
            if (ahead != loop_ahead.end()) {
                // The increment was emitted in the guard block ahead of the
                // body; every back edge carries it.
                incoming.emplace_back(ahead->second, edge_block);
                continue;
            }
            auto known = increments.find(edge_block);
            if (known == increments.end()) {
                // The increment lands in the block that carries the back edge:
                // the writer emits a block's body ahead of its terminator, so
                // appending it after the terminator was written is still an
                // instruction of that block.
                known = increments
                            .emplace(edge_block,
                                     mod.EmitBin(edge_block, dxil::Bin::Add,
                                                 loop_counter[header], mod.I32(1u)))
                            .first;
            }
            incoming.emplace_back(known->second, edge_block);
        }
        // The entry edge into a guarded header that is the program's first block:
        // the count starts at zero there, the same value any other loop's entry
        // edge carries.  The prologue is that header's predecessor in the module,
        // so the counter phi names it.
        if (entry_prologue != SIZE_MAX && header == 0u) {
            incoming.emplace_back(mod.I32(0u), entry_prologue);
        }
        mod.SetPhi(loop_counter[header], std::move(incoming));
    }

    // Wire up Phi incoming values now that all blocks are lowered
    for (size_t b = 0; b < ir.blocks.size(); ++b) {
        const auto& block = ir.blocks[b];
        for (uint32_t half = 0; half < halves; ++half) {
            val_map.half = static_cast<uint8_t>(half);
            for (size_t pi = 0; pi < block.phis.size(); ++pi) {
                const auto& phi = block.phis[pi];
                const dxil::Ty pty = (phi.reg.kind == Reg::Kind::Scc) ? i1_t : i32_t;
                std::vector<std::pair<dxil::V, size_t>> inc;
                inc.reserve(phi.args.size());
                for (size_t k = 0; k < phi.args.size(); ++k) {
                    const size_t pred = block.preds[k];
                    // Issue #639: a predecessor whose block ended on a trap no
                    // longer branches here, so its incoming entry is dropped
                    // rather than left naming an edge the module does not have.
                    if (pred < trap_ended.size() && trap_ended[pred] != 0u) continue;
                    const auto edge = edge_end.find({pred, b});
                    // i354: a predecessor whose terminator the loop guard moved
                    // behind its own exit edge reaches this block from the
                    // continuation now, so that is the edge the phi names.
                    inc.emplace_back(get_val(phi.args[k], pty),
                                     carried_edge_block(edge != edge_end.end() ? edge->second
                                                                               : block_end[pred]));
                }
                // i354: the entry edge of a program whose first block is also
                // reached by an edge.  Its value is the one the program started
                // with - the program input the IR named as the phi's entry
                // incoming - and its predecessor in the module is the prologue.
                // A phi without an entry incoming (the switch flipped between
                // the IR build and the lift) still gets the edge, with the
                // constant this emitter answers an unresolved value with, so the
                // phi keeps one incoming per predecessor the module has.
                if (entry_prologue != SIZE_MAX && b == 0u) {
                    const dxil::V entered = phi.entry_arg != kNoValue
                                                ? get_val(phi.entry_arg, pty)
                                                : ((pty == i1_t) ? mod.Bool(false)
                                                                 : mod.I32(0));
                    inc.emplace_back(entered, entry_prologue);
                }
                // Stage F45: the exit block's phi for a recovered reduction's
                // accumulator takes the reduced value down every edge, because
                // the header leaves for the exit with the intrinsic's answer and
                // the back edge is never taken.  The edges themselves stay the
                // ones the IR named, so the phi keeps one entry per predecessor.
                const auto reduced = reduction_results.find(b);
                if (reduced != reduction_results.end()) {
                    const WaveReduction* recovered =
                        wave_reductions.ReductionOfHeader(reduced->second.second);
                    if (recovered != nullptr && phi.reg == recovered->accumulator) {
                        for (auto& incoming : inc) incoming.first = reduced->second.first;
                    }
                }
                mod.SetPhi(block_phis[b][half][pi], std::move(inc));
            }
        }
    }
    val_map.half = 0;

    // ---- Issue #96: the patch constant signature of a tessellated program ----
    // A hull program and the domain program that consumes its patches both carry
    // the patch constants as a signature of their own: it is the third slot of
    // the entry's signature metadata and the container's PSG1 part.  The
    // module's metadata groups the factors (one element per group, with the rows
    // the group covers); the container's signature table holds one entry per
    // row, which `BuildSignaturePart` does when an element's `rows` is above one.
    std::vector<dxil::SigElement> patch_constants;
    if (is_tess_stage) {
        const uint32_t edge_rows = (tess_domain == 1u) ? 2u : ((tess_domain == 3u) ? 4u : 3u);
        const uint32_t inside_rows = (tess_domain == 3u) ? 2u : 1u;
        dxil::SigElement edges{};
        edges.name = "SV_TessFactor";
        edges.kind = 25u;
        edges.comp = 9u;
        edges.interp = 0u;
        edges.rows = static_cast<uint8_t>(edge_rows);
        edges.row = 0u;
        edges.col = 3u;  // the fourth component of its own register, as dxc packs one factor per row
        edges.cols = 1u;
        edges.usage = 1u;
        edges.sysvalue = TessFactorSysValue(tess_domain, false);
        for (uint32_t i = 0; i < edge_rows; ++i) edges.indices.push_back(i);
        patch_constants.push_back(std::move(edges));
        dxil::SigElement inside{};
        inside.name = "SV_InsideTessFactor";
        inside.index = 0u;
        inside.kind = 26u;
        inside.comp = 9u;
        inside.interp = 0u;
        inside.rows = static_cast<uint8_t>(inside_rows);
        inside.row = edge_rows;
        inside.col = 0u;
        inside.cols = 1u;
        inside.usage = 1u;
        inside.sysvalue = TessFactorSysValue(tess_domain, true);
        for (uint32_t i = 0; i < inside_rows; ++i) inside.indices.push_back(i);
        patch_constants.push_back(std::move(inside));
    }

    // A hull entry names a patch constant function, and that function is what
    // writes the patch's factors.  By default its body is the factors the
    // program declares (`patch_constant_factors`) spread over the rows of the
    // two groups above.  F46, issue #176: a program that sets
    // `hs_patch_constants_from_control_points` has its factors read from its
    // own control points instead.  The hull entry's input signature carries
    // one one-row element per control point - named TEXCOORD, because dxil.dll
    // lets only a one-row element carry a system value, and the module's
    // signature metadata states one row per element, so the container and the
    // module agree element for element - and the patch constant function reads
    // one control point per factor through `dx.op.loadInput.f32`, the control
    // point naming the element the read takes.  The factor a row reads is the
    // position's x of the control point the row's index names, the edge rows
    // in order and the inside rows after them, wrapping within the control
    // points the program declares; that reading is this lift's stated
    // convention, the same kind of stand-in the earlier stages documented
    // theirs as.
    if (is_hull) {
        uint32_t control_point_rows = 0u;
        uint32_t control_point_base = 0u;
        if (program.hs_patch_constants_from_control_points) {
            const uint32_t control_points =
                std::max<uint32_t>(1u, program.hs_input_control_points);
            control_point_rows = std::min<uint32_t>(control_points, 255u);
            control_point_base = static_cast<uint32_t>(inputs.size());
            for (uint32_t r = 0; r < control_point_rows; ++r) {
                dxil::SigElement control_point{};
                control_point.name = "TEXCOORD";
                control_point.index = r;
                control_point.kind = 0u;  // arbitrary, not a system value
                control_point.comp = 9u;  // f32
                control_point.rows = 1u;
                control_point.cols = 4u;
                control_point.row = static_cast<uint32_t>(inputs.size());
                inputs.push_back(std::move(control_point));
            }
        }
        const size_t pc_block = mod.NewBlock();
        const uint32_t edge_rows = patch_constants[0].rows;
        const uint32_t inside_rows = patch_constants[1].rows;
        const uint32_t total = edge_rows + inside_rows;
        if (control_point_rows != 0u) {
            const auto control_point_x = [&](uint32_t cp) -> dxil::V {
                // dx.op.loadInput.f32(op, inputID, row, ...): opcode 4, the
                // element the control point names (they were declared in
                // control point order), row 0 - the position's x - wrapping
                // within the control points the program declares.
                return mod.EmitCall(
                    pc_block, ensure_load_input(),
                    {mod.I32(4),
                     mod.I32(control_point_base + (cp % control_point_rows)),
                     mod.I32(0), mod.I8(0), mod.I32(0)});
            };
            for (uint32_t i = 0; i < edge_rows; ++i) {
                mod.EmitCall(pc_block, ensure_store_patch_constant(),
                             {mod.I32(106), mod.I32(0), mod.I32(i), mod.I8(0),
                              control_point_x(i)});
            }
            for (uint32_t i = 0; i < inside_rows; ++i) {
                mod.EmitCall(pc_block, ensure_store_patch_constant(),
                             {mod.I32(106), mod.I32(1), mod.I32(i), mod.I8(0),
                              control_point_x(edge_rows + i)});
            }
        } else {
            for (uint32_t i = 0; i < edge_rows; ++i) {
                const float f = (i < total) ? program.patch_constant_factors[i] : 2.0f;
                mod.EmitCall(pc_block, ensure_store_patch_constant(),
                             {mod.I32(106), mod.I32(0), mod.I32(i), mod.I8(0),
                              mod.F32Bits(F32BitsOf(f))});
            }
            for (uint32_t i = 0; i < inside_rows; ++i) {
                const uint32_t at = edge_rows + i;
                const float f = (at < total) ? program.patch_constant_factors[at] : 2.0f;
                mod.EmitCall(pc_block, ensure_store_patch_constant(),
                             {mod.I32(106), mod.I32(1), mod.I32(i), mod.I8(0),
                              mod.F32Bits(F32BitsOf(f))});
            }
        }
        mod.Terminate(pc_block, dxil::Term::Ret());
        mod.FunctionBody(patch_constant_fn, {pc_block});
    }

    // Issue #403: recover early depth testing for an eligible pixel program.
    // A pixel program that writes depth (the RDNA2 MRTZ export, target 8) or
    // discards (the null export with the valid-mask bit, target 9) makes its
    // depth relation depend on the shader's own execution, so only a program
    // with neither export states the early-depth flag.  The flag is the
    // `earlydepthstencil` bit dxc writes in the entry properties.
    bool early_depth_stencil = program.stage == HwStage::Ps;
    if (early_depth_stencil) {
        for (const IrBlock& block : ir.blocks) {
            for (const IrInst& inst : block.insts) {
                const auto* exp = std::get_if<ExpFields>(&inst.fields);
                if (exp == nullptr) continue;
                if (exp->target == 8u) {
                    early_depth_stencil = false;
                    break;
                }
                if (exp->target == 9u && exp->vm && exp->src[3].has_value()) {
                    early_depth_stencil = false;
                    break;
                }
            }
            if (!early_depth_stencil) break;
        }
    }

    // ---- DXIL module metadata ----
    // A mesh program and an inline RayQuery ask for shader model 6.5, a
    // compute program for 6.6 (whose wave size and 64-bit support it uses).
    // A raw buffer access (`dx.op.rawBufferLoad`/`rawBufferStore`, which the
    // global-memory and scratch lowerings emit) is a 6.2 opcode, so a graphics
    // program that reaches memory that way is lifted to 6.2 rather than to the
    // 6.0 a program without one stays at.  The tessellation and geometry stages
    // are the 6.6 stages of issue #96: they name their handles the 6.6 way.
    const uint32_t raw_buffer_minor = (use_raw_buf_load || use_raw_buf_store) ? 2u : 0u;
    const uint32_t sm_minor =
        binding_handles ? 6u
                        : std::max<uint32_t>((use_ray_query || is_mesh || is_amplification) ? 5u : 0u,
                                             raw_buffer_minor);
    const dxil::Md ver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(sm_minor))});
    mod.NamedMd("dx.version", {ver});
    const dxil::Md valver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(8))});
    mod.NamedMd("dx.valver", {valver});
    const dxil::Md sm = mod.MdNode({
        mod.MdStr(ShaderModelTag(program.stage)),
        mod.MdValue(mod.I32(6)),
        mod.MdValue(mod.I32(sm_minor)),
    });
    mod.NamedMd("dx.shaderModel", {sm});

    // Helper to create an i32 metadata value.
    auto md_i32 = [&](uint32_t v) -> dxil::Md { return mod.MdValue(mod.I32(v)); };
    // Helper to create an i8 metadata value.
    auto md_i8 = [&](uint8_t v) -> dxil::Md { return mod.MdValue(mod.I8(v)); };
    // Helper to create a bool metadata value.
    auto md_bool = [&](bool v) -> dxil::Md { return mod.MdValue(mod.Bool(v)); };
    const dxil::Md empty_str = mod.MdStr("");

    // ---- dx.resources ----
    // Group bindings by resource class and assign per-class record ids.
    // Class mapping: psv_kind 4â†’SRV(0), 7â†’UAV(1), 2â†’CBV(2), 1â†’Sampler(3).
    struct ResRec {
        uint32_t cls;       // 0=SRV, 1=UAV, 2=CBV, 3=Sampler
        uint32_t psv_kind;  // original PSV kind for PSV0 binding output
        uint32_t dxil_kind; // ResourceKind (shape)
        uint32_t reg;       // lower bound (register)
        uint32_t id;        // position within its class list
        // What the program's FSSM used table states about the range (stage
        // F23), or null for a binding it does not account for.
        const ResourceBinding* meta = nullptr;
        // A sample-class image op reads this range, so its record must carry
        // the return type a sample needs (a texture shape and a float-family
        // component type); see the SRV record branch below.
        bool sampled = false;
    };
    // The ResourceBinding a sample-class use resolves to, matched into the
    // PSV0 list by the pointer each of its entries was recorded from.
    auto sampled_binding = [&](const ResourceBinding* meta) -> bool {
        if (meta == nullptr) return false;
        for (const DescriptorUse& use : resource_plan.uses) {
            if (use.sampled && use.cls == ResourceClass::kSrv &&
                use.binding < resource_plan.bindings.size() &&
                &resource_plan.bindings[use.binding] == meta) {
                return true;
            }
        }
        return false;
    };
    std::vector<ResRec> res_recs;
    uint32_t next_cls_id[4] = {0, 0, 0, 0};
    // A structured view whose stride the program's tables do not state is
    // recorded raw: dxil.dll requires every structured access to carry a
    // defined index and a defined offset, which a stride of zero cannot
    // produce (the byte address would have to split), while a raw view takes
    // the byte address alone. The accesses to such a view compute raw
    // coordinates for the same reason, and the PSV0 part has to name the
    // same kind the module's resource table does, so the mapping runs here,
    // before both the dx.resources records and the PSV0 bindings derive.
    for (size_t i = 0; i < bindings.size(); ++i) {
        const ResourceBinding* meta = binding_meta[i];
        if (bindings[i].dxil_kind == 12u && (meta == nullptr || meta->stride == 0u)) {
            bindings[i].dxil_kind = 11u;  // ResourceKind::kRawBuffer
        }
    }
    auto psv_to_cls = [](uint32_t pk) -> uint32_t {
        switch (pk) {
            case 4u: return 0u;  // SRV
            case 7u: return 1u;  // UAV
            case 2u: return 2u;  // CBV
            case 1u: return 3u;  // Sampler
            default: return 0u;
        }
    };
    for (size_t i = 0; i < bindings.size(); ++i) {
        const auto& b = bindings[i];
        const uint32_t cls = psv_to_cls(b.kind);
        const bool sampled =
            sampled_binding(binding_meta[i]) || (cls == 0u && sampled_srv_regs.count(b.reg) != 0u);
        // Deduplicate by (class, register).
        bool found = false;
        for (auto& r : res_recs) {
            if (r.cls == cls && r.reg == b.reg) {
                found = true;
                // One of the bindings this record stands for is sample-read:
                // the record inherits the shape the sample needs.
                if (sampled) r.sampled = true;
                break;
            }
        }
        if (!found) {
            res_recs.push_back({cls, b.kind, b.dxil_kind, b.reg, next_cls_id[cls]++,
                                binding_meta[i], sampled});
        }
    }

    // Build per-class resource record lists.
    // SRV record: [id, var, name, space, lower, range, shape, sampleCount, tags]
    // UAV record: [id, var, name, space, lower, range, shape, coherent, counter, rasterOrdered, tags]
    // CBV record: [id, var, name, space, lower, range, sizeInBytes, tags]
    // Sampler:    [id, var, name, space, lower, range, kind, tags]
    auto build_class_list = [&](uint32_t cls) -> std::optional<dxil::Md> {
        std::vector<std::optional<dxil::Md>> records;
        for (const auto& r : res_recs) {
            if (r.cls != cls) continue;
            // The kind here is the one the mapping above recorded: a
            // structured view without a stride already reads as raw.
            const uint32_t kind = r.dxil_kind;
            // Variable: for a library, the global the export's body loads (the
            // use the runtime data's reach record derives from); otherwise an
            // undef pointer to a named struct type.
            std::optional<dxil::Md> var_md;
            if (is_library) {
                const auto found =
                    dxr_resource_globals.find({r.cls, r.reg});
                if (found != dxr_resource_globals.end()) {
                    var_md = mod.MdValue(found->second);
                }
            }
            if (!var_md.has_value()) {
                dxil::Ty struct_ty;
                switch (cls) {
                    case 0u:  // SRV
                        if (kind == 16u) {
                            struct_ty = mod.NamedStruct("struct.RaytracingAccelerationStructure", {i32_t});
                        } else if (kind >= 1u && kind <= 9u) {
                            struct_ty = mod.NamedStruct("struct.Texture2D", {i32_t});
                        } else if (kind == 12u) {
                            struct_ty = mod.NamedStruct("struct.StructuredBuffer", {i32_t});
                        } else {
                            struct_ty = mod.NamedStruct("struct.ByteAddressBuffer", {i32_t});
                        }
                        break;
                    case 1u:  // UAV
                        if (kind >= 1u && kind <= 9u) {
                            struct_ty = mod.NamedStruct("struct.Texture2D", {i32_t});
                        } else {
                            struct_ty = mod.NamedStruct("struct.RWByteAddressBuffer", {i32_t});
                        }
                        break;
                    case 2u:  // CBV
                        struct_ty = mod.NamedStruct("struct.ConstantBuffer", {i32_t});
                        break;
                    case 3u:  // Sampler
                        struct_ty = mod.NamedStruct("struct.SamplerState", {i32_t});
                        break;
                    default:
                        struct_ty = mod.NamedStruct("struct.Resource", {i32_t});
                        break;
                }
                const dxil::Ty ptr_ty = mod.Ptr(struct_ty);
                const dxil::V undef_var = mod.Undef(ptr_ty);
                var_md = mod.MdValue(undef_var);
            }

            // Stage F23: the space and the range the program's own tables
            // state, and a constant buffer's size or a typed view's element
            // type, instead of space 0, a one-register range and the four-f32
            // shape for every view.
            const uint32_t space = r.meta != nullptr ? r.meta->space : 0u;
            const uint32_t range = r.meta != nullptr ? std::max<uint32_t>(1u, r.meta->range) : 1u;
            if (cls == 0u) {
                // SRV: [id, var, name, space, lower, range, shape, sampleCount, tags]
                std::optional<dxil::Md> tags = std::nullopt;
                // A texture a sample op reads must declare the component type
                // its format returns (UNORM, SNORM or a float family member);
                // the program's used table records it when it has one.
                const bool sampled_texture =
                    kind == 1u || kind == 2u || kind == 4u || kind == 5u ||
                    kind == 6u || kind == 7u || kind == 9u;
                // i339: a range a sample-class op reads returns what the
                // sample returns, and a sample returns a float-family
                // component type.  The shape override itself runs at the
                // binding resolution (so the PSV0 part and the resource
                // properties name the same kind this record does); here the
                // recorded element type is clamped to the f32 the sample's
                // lowering returns when the used table recorded an integer
                // family one, which dxil.dll refuses a sample read of.
                const uint32_t declared_element = r.meta != nullptr ? r.meta->element_type : 0u;
                if (r.sampled) {
                    const bool float_family =
                        declared_element == 8u || declared_element == 9u ||
                        (declared_element >= 11u && declared_element <= 14u);
                    const uint32_t sample_element = float_family ? declared_element : 9u;
                    tags = mod.MdNode({md_i32(0), md_i32(sample_element)});
                } else if (r.meta != nullptr && r.meta->element_type != 0u) {
                    // The element type the program's used table records.
                    tags = mod.MdNode({md_i32(0), md_i32(r.meta->element_type)});
                } else if (sampled_texture) {
                    // Texture2D and the rest of the sampled family: tag 0
                    // (ElementType) = 9 (f32), the same fallback for every
                    // shape dxil.dll demands a return type of.
                    tags = mod.MdNode({md_i32(0), md_i32(9)});
                } else if (kind == 16u) {
                    // An acceleration structure's element type is a u32, which
                    // dxil.dll requires of the view's return type.
                    tags = mod.MdNode({md_i32(0), md_i32(4)});
                }
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(space), md_i32(r.reg), md_i32(range),
                    md_i32(kind), md_i32(0), tags,
                }));
            } else if (cls == 1u) {
                // UAV: [id, var, name, space, lower, range, shape, coherent, counter, rasterOrdered, tags]
                std::optional<dxil::Md> tags = std::nullopt;
                if (r.meta != nullptr && r.meta->element_type != 0u) {
                    tags = mod.MdNode({md_i32(0), md_i32(r.meta->element_type)});
                } else if (kind >= 1u && kind <= 9u) {
                    // A typed texture UAV needs a defined element type; the
                    // same f32 fallback the sampled SRVs use.
                    tags = mod.MdNode({md_i32(0), md_i32(9)});
                }
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(space), md_i32(r.reg), md_i32(range),
                    md_i32(kind), md_bool(false), md_bool(false), md_bool(false),
                    tags,
                }));
            } else if (cls == 2u) {
                // CBV: [id, var, name, space, lower, range, sizeInBytes, tags]
                const uint32_t cbv_size =
                    r.meta != nullptr && r.meta->cbv_size != 0u ? r.meta->cbv_size : 65536u;
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(space), md_i32(r.reg), md_i32(range),
                    md_i32(cbv_size), std::nullopt,
                }));
            } else {
                // Sampler: [id, var, name, space, lower, range, kind, tags]
                records.push_back(mod.MdNode({
                    md_i32(r.id), var_md, empty_str,
                    md_i32(space), md_i32(r.reg), md_i32(range),
                    md_i32(0), std::nullopt,
                }));
            }
        }
        if (records.empty()) return std::nullopt;
        return mod.MdNode(std::move(records));
    };

    const auto srvs = build_class_list(0);
    const auto uavs = build_class_list(1);
    const auto cbvs = build_class_list(2);
    const auto samplers = build_class_list(3);
    const dxil::Md res_node = mod.MdNode({srvs, uavs, cbvs, samplers});
    // Stage F26: a library that names no resource states no `dx.resources` at
    // all, which is what dxc writes beside the module.  dxil.dll derives the
    // library's `RDAT` part from this table, and a present-but-empty one makes
    // that derivation differ from the part the lift writes, so the module entry
    // below names no resource table rather than four empty classes.
    const bool has_resources =
        srvs.has_value() || uavs.has_value() || cbvs.has_value() || samplers.has_value();
    // Stage F59: a library's module-level resource table is mirrored in its
    // runtime data - the export's record names the resources it reaches, and
    // dxil.dll refuses a part that does not match ("Container part 'Runtime
    // Data (RDAT)' does not match expected for module") - which the `RDAT`
    // build below derives from the same records this table was built from.
    std::optional<dxil::Md> res_md = res_node;
    if (!is_library || has_resources) {
        mod.NamedMd("dx.resources", {res_node});
    } else {
        res_md = std::nullopt;
    }

    // ---- Signature metadata ----
    // Element format: [id, name, comp(i8), kind(i8), indices, interp(i8),
    //                  rows(i32=1), cols(i8), row(i32 or -1), col(i8 or 255), usage]
    auto build_sig_md = [&](const std::vector<dxil::SigElement>& elems) -> std::optional<dxil::Md> {
        if (elems.empty()) return std::nullopt;
        std::vector<std::optional<dxil::Md>> list;
        for (size_t i = 0; i < elems.size(); ++i) {
            const auto& e = elems[i];
            // A group of factors names every index it covers, which is what the
            // container's signature table expands into its own rows.
            std::vector<std::optional<dxil::Md>> idx_ops;
            if (e.indices.empty()) {
                idx_ops.push_back(md_i32(e.index));
            } else {
                for (uint32_t idx : e.indices) idx_ops.push_back(md_i32(idx));
            }
            const dxil::Md idx_node = mod.MdNode(std::move(idx_ops));
            std::optional<dxil::Md> usage_md = std::nullopt;
            if (e.usage != 0) {
                usage_md = mod.MdNode({md_i32(3), md_i32(static_cast<uint32_t>(e.usage))});
            }
            list.push_back(mod.MdNode({
                md_i32(static_cast<uint32_t>(i)),
                mod.MdStr(e.name),
                md_i8(e.comp),
                md_i8(e.kind),
                idx_node,
                md_i8(e.interp),
                md_i32(e.rows),  // rows
                md_i8(e.cols),
                md_i32(e.row.value_or(UINT32_MAX)),
                md_i8(e.row.has_value() ? e.col : 0xFFu),
                usage_md,
            }));
        }
        return mod.MdNode(std::move(list));
    };

    // r66: the console's spare position exports (targets 13..15) are the misc
    // vector and the clip/cull distance vectors, not further SV_Position rows.
    // dxil.dll allows one SV_Position and refuses the module with "Semantic
    // 'SV_Position' overlap at 0" when the export names repeat. Keep POS0 as
    // SV_Position and name each spare position export as an unused TEXCOORD row;
    // the rasterizer ignores it and the signature stays valid.
    if (!is_mesh) {
        auto tex_index_used = [&](uint32_t index) {
            for (const auto& e : outputs) {
                if (e.name == "TEXCOORD" && e.index == index) return true;
            }
            return false;
        };
        bool seen_position = false;
        for (auto& e : outputs) {
            if (e.name != "SV_Position") continue;
            if (!seen_position) {
                seen_position = true;
                continue;
            }
            e.name = "TEXCOORD";
            e.kind = 0u;
            e.interp = 0u;
            uint32_t index = 32u;
            for (uint32_t cand = 31u;; --cand) {
                if (!tex_index_used(cand)) {
                    index = cand;
                    break;
                }
                if (cand == 0u) break;
            }
            e.index = index;
        }
    }

    // i322: a vertex program a pairing's consumer reads through rows its own
    // exports do not provide declares those rows here, once the program's own
    // exports are known and before any representation of the output signature
    // is built - the module's entry metadata below, the container's OSG1 part,
    // the PSV0 output table and the view-id state all derive from this list,
    // so the declared interface stays consistent with the module everywhere a
    // validator reads it. A row the program's own outputs already cover is
    // skipped; a row that exists but disagrees is widened the way the
    // container-level repair did (the extra columns are values the consumer
    // reads and the producer never wrote, which is the console pairing's own
    // shape); a row the program has no element for is added with no store
    // behind it. A re-point that would put two elements on one register is
    // skipped, not traded for an interface the host refuses for a second
    // reason.
    // r58: output elements and columns that no export writes still have to be
    // stored, or the host refuses the declared-but-unwritten row with linkage
    // error #664. The entry block stores a zero for each of them.
    std::vector<std::pair<uint32_t, uint8_t>> extra_zero_stores;
    if (!options.extra_outputs.empty() && program.stage == HwStage::Vs) {
        // The DXBC component type the consumer's row carries, in the encoding
        // the module's own elements use (1 i1, 4 i32, 5 u32, 9 f32).
        auto comp_from_dxbc = [](uint32_t dxbc_type) -> uint8_t {
            switch (dxbc_type) {
                case 1u: return 5u;  // u32
                case 2u: return 4u;  // i32
                case 3u: return 9u;  // f32
                default: return 9u;
            }
        };
        auto equals_ignore_case = [](const std::string& a, const std::string& b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                char ca = a[i], cb = b[i];
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
                if (ca != cb) return false;
            }
            return true;
        };
        // Two-pass reassignment so permutations (e.g. VS TEXCOORD0=r0,
        // TEXCOORD1=r1 vs PS TEXCOORD1=r0, TEXCOORD0=r1) move atomically
        // instead of blocking each other on a single-item collision check.
        std::vector<uint32_t> planned_rows(outputs.size(), 0u);
        std::vector<uint8_t> has_planned_row(outputs.size(), 0u);
        std::vector<const ExtraOutputRow*> unmatched_extras;
        for (size_t i = 0; i < outputs.size(); ++i) {
            if (outputs[i].row.has_value()) {
                planned_rows[i] = static_cast<uint32_t>(*outputs[i].row);
                has_planned_row[i] = 1u;
            }
        }
        std::vector<uint8_t> row_reassigned(outputs.size(), 0u);
        std::vector<std::pair<size_t, const ExtraOutputRow*>> matched_updates;
        for (const ExtraOutputRow& extra : options.extra_outputs) {
            size_t match_idx = outputs.size();
            for (size_t i = 0; i < outputs.size(); ++i) {
                if (outputs[i].index != extra.index) continue;
                if (!equals_ignore_case(outputs[i].name, extra.name)) continue;
                match_idx = i;
                break;
            }
            if (match_idx < outputs.size()) {
                matched_updates.emplace_back(match_idx, &extra);
                if (outputs[match_idx].row.has_value() &&
                    static_cast<uint32_t>(*outputs[match_idx].row) != extra.register_index) {
                    planned_rows[match_idx] = extra.register_index;
                    has_planned_row[match_idx] = 1u;
                    row_reassigned[match_idx] = 1u;
                }
            } else {
                unmatched_extras.push_back(&extra);
            }
        }
        // Commit row re-points only when the full planned assignment has no
        // two elements sharing a register (and no unmatched element collides).
        bool planned_collision = false;
        for (size_t i = 0; i < outputs.size() && !planned_collision; ++i) {
            if (!has_planned_row[i]) continue;
            for (size_t j = i + 1u; j < outputs.size(); ++j) {
                if (has_planned_row[j] && planned_rows[i] == planned_rows[j]) {
                    planned_collision = true;
                    break;
                }
            }
        }
        if (!planned_collision) {
            for (size_t i = 0; i < outputs.size(); ++i) {
                if (row_reassigned[i]) outputs[i].row = planned_rows[i];
            }
        }
        for (const auto& [match_idx, extra_ptr] : matched_updates) {
            dxil::SigElement& match = outputs[match_idx];
            const ExtraOutputRow& extra = *extra_ptr;
            const uint8_t mask = static_cast<uint8_t>(extra.mask & 0xFu);
            const uint8_t declared = static_cast<uint8_t>(
                ((1u << match.cols) - 1u) << match.col);
            const bool mask_ok = (mask & static_cast<uint8_t>(~declared & 0xFu)) == 0u;
            const uint8_t comp = comp_from_dxbc(extra.component_type);
            if (!mask_ok) {
                // The row's declared columns are contiguous from its own
                // column in this representation, so covering the union
                // means the whole row.  Every column the export does not
                // write is stored as zero from the entry block.
                match.col = 0u;
                match.cols = 4u;
                for (uint8_t c = 0; c < 4u; ++c) {
                    if ((match.usage & static_cast<uint8_t>(1u << c)) == 0u) {
                        extra_zero_stores.emplace_back(
                            static_cast<uint32_t>(match_idx), c);
                    }
                }
                match.usage = 0xFu;
            }
            if (match.comp != comp) match.comp = comp;
        }
        for (const ExtraOutputRow* extra_ptr : unmatched_extras) {
            const ExtraOutputRow& extra = *extra_ptr;
            dxil::SigElement added{};
            added.name = extra.name;
            added.index = extra.index;
            added.kind = 0u;
            added.comp = comp_from_dxbc(extra.component_type);
            added.interp = 0u;
            added.row = extra.register_index;
            added.col = 0u;
            added.cols = 4u;
            added.usage = 0xF;
            outputs.push_back(std::move(added));
            const uint32_t added_id = static_cast<uint32_t>(outputs.size() - 1u);
            for (uint8_t c = 0; c < 4u; ++c) {
                extra_zero_stores.emplace_back(added_id, c);
            }
        }
    }
    if (!extra_zero_stores.empty() && program.stage == HwStage::Vs &&
        !dxil_blocks.empty()) {
        // The prologue is the entry block when the first guest block carries
        // phis; otherwise the first guest block is.  Its body runs before the
        // terminator, so the stores precede every guest path; the real exports
        // overwrite the columns they write later.
        const size_t store_block =
            entry_prologue != SIZE_MAX ? entry_prologue : dxil_blocks[0];
        const dxil::V store_fn = ensure_store_out_f32();
        for (const auto& [out_index, column] : extra_zero_stores) {
            mod.EmitCall(store_block, store_fn,
                         {mod.I32(5), mod.I32(out_index), mod.I32(0),
                          mod.I8(column), mod.F32Bits(0u)});
        }
    }

    // A DXR library has no pipeline signature of its own: its exports carry
    // their own signatures, and the container's ISG1/OSG1/PSG1 parts are the
    // graphics stages' business (stage F26).
    const bool is_graphics =
        (program.stage != HwStage::Cs) && !is_amplification && !is_library;
    const auto ins_md = build_sig_md(inputs);
    const auto outs_md = build_sig_md(outputs);
    // The third signature slot is the program's third signature: a mesh
    // program's per-primitive outputs (stage B6) or a tessellated program's
    // patch constants (issue #96), which is the same list the container's PSG1
    // part carries.
    const auto third_md = build_sig_md(is_tess_stage ? patch_constants : prim_outputs);
    std::optional<dxil::Md> sigs_md = std::nullopt;
    if (is_graphics) {
        sigs_md = mod.MdNode({ins_md, outs_md, third_md});
    }
    // ---- Entry properties ----

    // ---- Entry properties ----
    // The module the translator built carries the instructions one per machine
    // instruction; a caller that asks for the optimizer runs the fixpoint over
    // it before the entry's flags are worked out (stage N10), because the flags
    // describe the module they are written into.  The fixpoint folds the last
    // 64-bit integer or double operation of a program away when nothing reads
    // it, and dxil.dll refuses a module that declares INT64_OPS or DOUBLES for
    // a module that no longer computes on them, so the two feature bits are
    // read back off the module instead of off the translator's own bookkeeping.
    // Issue #527: the loop-shape normalizer runs before the optimizer and the
    // writer, behind its own default-off switch, so the module it rewrites is
    // the one the optimizer and the validator see.
    if (LoopShapeEnabled()) (void)mod.NormalizeLoopShape();
    // Issue #644: the RDNA 2 driver hazard gates that rewrite the module. The
    // pixel discard gate runs on the module the translator built, so one pixel
    // program exits through one block; the repeated-count fold runs ahead of
    // the optimizer (which cleans up behind it) and only on an AMD host class.
    // Neither runs unless its gate bit is set, so every gate off leaves the
    // module byte for byte what it was.
    if (hazard_discards && program.stage == HwStage::Ps) {
        pixel_discard_exits = static_cast<uint32_t>(mod.UnifyPixelDiscardExits());
    }
    if (options.optimize && hazard_count_fold) {
        count_test_edges_folded = static_cast<uint32_t>(mod.FoldRepeatedCountTest());
    }
    // Issue #994: the opt-in DXIL barrier-elision and serial-LDS
    // parallelization passes sit behind the class B switch and run only on
    // compute modules, ahead of the optimizer so its cleanup sees the rewritten
    // IR. With the switch off this block is skipped and the module bytes stay
    // byte for byte what they were.
    if (program.stage == HwStage::Cs && blackwall::gpu::DxilBarrierLdsEnabled()) {
        (void)blackwall::gpu::RunDxilBarrierLdsPasses(mod, nullptr);
    }
    if (options.optimize) (void)mod.Optimize();
    // Issue #993: the opt-in DXIL register-pressure relief and wave-uniform
    // promotion passes, behind the class B switch. With the switch off no pass
    // runs and the module is byte for byte the one the lift produced before.
    if (dxil::DxilRegPressureEnabled()) {
        dxil::DxilRegPressureOptimizer reg_optimizer(mod);
        (void)reg_optimizer.Run();
        reg_pressure = reg_optimizer.report();
    }
    // Issue #1075: the opt-in DXIL store-provenance and finite legacy-multiply
    // passes, each behind its own class B switch. With a switch off its pass
    // never runs and the module bytes stay byte for byte what they were.
    if (blackwall::gpu::DxilStoreProvenanceEnabled()) {
        blackwall::gpu::DxilStoreProvenanceReport provenance{};
        (void)blackwall::gpu::RunDxilStoreProvenancePasses(mod, &provenance);
        store_provenance = provenance;
    }
    if (blackwall::gpu::DxilFiniteLegacyMulEnabled()) {
        blackwall::gpu::DxilFiniteLegacyMulReport finite_mul{};
        (void)blackwall::gpu::RunDxilFiniteLegacyMulPasses(mod, &finite_mul);
        finite_legacy_mul = finite_mul;
    }
    const bool module_int64 = use_int64 && mod.UsesInt64();
    const bool module_doubles = use_doubles && mod.UsesDouble();
    // The 11.1 double extensions are a narrower flag than the doubles one: the
    // validator collects it for a double division and for the conversions
    // between integers and doubles, and for nothing else, so a module that only
    // adds and multiplies doubles that declare it is refused.
    const bool module_double_extension = module_doubles && mod.UsesDoubleExtensions();
    uint64_t shader_flags = 0;
    // The wave operations flag is the same case as the int64 one: the
    // translator's own bookkeeping can name a use the optimizer folded away,
    // and a declared flag with no remaining `dx.op.wave*` call is refused
    // ("Flags declared=524288, actual=0"), so the answer comes off the module
    // (i351). The same answer decides whether the module declares a wave
    // size (issue #565): only a module whose own wave operations depend on
    // the width asks the host to run it at a fixed width.
    const bool module_wave_ops = mod.UsesWaveOps();
    if (module_wave_ops) {
        shader_flags |= (1ull << 19);  // WAVE_OPS (524288)
    }
    if (module_int64) {
        shader_flags |= (1ull << 20);  // INT64_OPS
    }
    if (module_doubles) {
        shader_flags |= (1ull << 2);  // DOUBLES
    }
    if (module_double_extension) {
        shader_flags |= (1ull << 6);  // 11_1_DOUBLE_EXTENSIONS
    }
    if (early_depth_stencil) {
        shader_flags |= (1ull << 3);  // FORCE_EARLY_DEPTH_STENCIL (earlydepthstencil)
    }
    if (use_ray_query) {
        shader_flags |= (1ull << 25);  // RAYTRACING_TIER_1_1
    }
    // Issue #459: a partial-mask image store reads the texel through
    // `dx.op.textureLoad.f32` on its typed four-component UAV before merging
    // the selected channels, and dxil.dll requires the flag that typed UAV
    // loads take.  The answer comes off the module so a folded-away or dead
    // load does not leave the flag declared.
    if (mod.UsesTypedUavLoad()) {
        shader_flags |= (1ull << 13);  // TYPED_UAV_LOAD_ADDITIONAL_FORMATS
    }
    // F4: a module that indexes a descriptor heap says which one here, the same
    // bits dxc sets for `ResourceDescriptorHeap[...]` / `SamplerDescriptorHeap[...]`.
    if (use_resource_heap) {
        shader_flags |= (1ull << 30);  // RESOURCE_DESCRIPTOR_HEAP_INDEXING
    }
    if (use_sampler_heap) {
        shader_flags |= (1ull << 31);  // SAMPLER_DESCRIPTOR_HEAP_INDEXING
    }
    // A module that names a raw or structured buffer says so here (bit 4,
    // "enable raw and structured buffers"), which is what dxil.dll collects
    // from the resources the module declares - a raw or structured SRV or UAV
    // sets it whatever stage reads or writes it.  A typed UAV alone does not
    // set it (a typed UAV store validated with the bit declared and no raw or
    // structured declaration is refused: "Flags declared=8208, actual=8192").
    for (const auto& b : bindings) {
        if (b.dxil_kind == 11u || b.dxil_kind == 12u) {
            shader_flags |= (1ull << 4);
            break;
        }
    }
    // i351: dxil.dll collects bit 4 only from the raw and structured
    // declarations the module itself carries, so a dynamic descriptor index
    // alone must not set it: a module with no raw declaration and the bit
    // declared is refused ("Flags declared=1048592, actual=1048576").  The
    // bit lands on the module only when a declaration above earned it.
    // DXIL validator 1.8 requires UAVsAtEveryStage (bit 16) for a non-PS/CS
    // graphics stage that declares any UAV, and dxil.dll checks the SFI0
    // feature bit (0x4) beside it.  The stage's UAVs are in the resource
    // list (kind 7) whatever the program's op family was.
    if (program.stage == HwStage::Vs || program.stage == HwStage::Es ||
        program.stage == HwStage::Hs || program.stage == HwStage::Gs ||
        program.stage == HwStage::Ls) {
        for (const auto& b : bindings) {
            if (b.kind == 7u) {
                shader_flags |= (1ull << 16);  // UAVS_AT_EVERY_STAGE
                break;
            }
        }
    }
    std::vector<std::optional<dxil::Md>> prop_entries;
    // A DXR library states its feature flags on the module's entry, not on an
    // export's: dxc writes them there as an i64 beside the module's resource
    // table, and dxil.dll compares them with what the whole module uses
    // (stage F26).
    const bool module_level_flags = is_library;
    if (shader_flags != 0 && !module_level_flags) {
        prop_entries.push_back(md_i32(0));
        prop_entries.push_back(md_i32(static_cast<uint32_t>(shader_flags)));
    }
    if (program.stage == HwStage::Cs) {
        // Tag 4: thread group size [x, y, z]
        prop_entries.push_back(md_i32(4));
        prop_entries.push_back(mod.MdNode({
            md_i32(host_threads[0]),
            md_i32(host_threads[1]),
            md_i32(host_threads[2]),
        }));
        // Tag 11: wave size (only for compute shaders per DXIL spec). It is
        // the width the module asks the host to run it at, and it is written
        // only when the module's own `dx.op.wave*` operations depend on that
        // width. A module with none answers the same at any wave width, so it
        // declares no width (the tag is absent, the PSV0 range stays
        // 0..UINT32_MAX) the way a dxc module without a wave-size attribute
        // does. Issue #565: a host whose wave lane range does not contain 32
        // (WARP reports 4..4) refuses a module that demands 32 at
        // CreateComputeShader with "Shader wants wave lane count of 32 but
        // maximum wave lane count for device is 4", so a needless
        // requirement kept every lifted container off the software adapter.
        if (module_wave_ops) {
            prop_entries.push_back(md_i32(11));
            prop_entries.push_back(mod.MdNode({md_i32(host_wave)}));
        }
    }
    if (is_hull) {
        // Tag 3: hull state - the patch constant function, the control point
        // counts, the tessellator domain, the partitioning, the output
        // primitive and the largest factor the program may ask for.
        prop_entries.push_back(md_i32(3));
        prop_entries.push_back(mod.MdNode({
            mod.MdValue(patch_constant_fn),
            md_i32(program.hs_input_control_points),
            md_i32(program.hs_output_control_points),
            md_i32(program.hs_tessellator_domain),
            md_i32(program.hs_tessellator_partitioning),
            md_i32(program.hs_tessellator_output_primitive),
            mod.MdValue(mod.F32Bits(F32BitsOf(program.hs_max_tess_factor))),
        }));
    }
    if (is_domain) {
        // Tag 2: domain state - the tessellator domain and the number of control
        // points each patch carries, which has to match the hull program's.
        prop_entries.push_back(md_i32(2));
        prop_entries.push_back(mod.MdNode({
            md_i32(program.ds_tessellator_domain),
            md_i32(program.ds_input_control_points),
        }));
    }
    if (is_geom) {
        // Tag 1: geometry state - the primitive the program is given, the most
        // vertices one invocation may emit, which streams are active, the
        // topology they are cut into and the instance count.
        prop_entries.push_back(md_i32(1));
        prop_entries.push_back(mod.MdNode({
            md_i32(program.gs_input_primitive),
            md_i32(program.gs_max_vertex_count),
            md_i32(program.gs_output_stream_mask),
            md_i32(program.gs_output_topology),
            md_i32(1),
        }));
    }
    if (is_mesh) {
        // Tag 9: mesh state - the thread-group size, the declared maxima, the
        // output topology and the payload bytes.
        prop_entries.push_back(md_i32(9));
        prop_entries.push_back(mod.MdNode({
            mod.MdNode({md_i32(program.threads[0]), md_i32(program.threads[1]),
                        md_i32(program.threads[2])}),
            md_i32(program.mesh_max_vertices),
            md_i32(program.mesh_max_primitives),
            md_i32(program.mesh_topology),
            md_i32(0),
        }));
    }
    if (is_amplification) {
        // Tag 10: the amplification stage's payload size in bytes, which the
        // validator compares against the one `dx.op.dispatchMesh` passes.
        prop_entries.push_back(md_i32(10));
        prop_entries.push_back(mod.MdNode({
            mod.MdNode({md_i32(program.threads[0]), md_i32(program.threads[1]),
                        md_i32(program.threads[2])}),
            md_i32(program.as_payload_bytes),
        }));
    }
    if (is_library) {
        // Stage F26: a library export's own properties, in the order dxc writes
        // them - tag 8 is the `ShaderKind` the export is (7 RayGeneration, 8
        // Intersection, 9 AnyHit, 10 ClosestHit, 11 Miss, 12 Callable), tag 6 the
        // byte size of the payload its signature carries, tag 7 the byte size of
        // its intersection attributes and tag 5 the ray flags it declares.  A
        // kind that is handed neither (a ray generation or intersection export)
        // states neither size.
        prop_entries.push_back(md_i32(8));
        prop_entries.push_back(md_i32(static_cast<uint32_t>(program.dxr_export_kind)));
        // A size is stated only when there is one: dxil.dll refuses a payload or
        // attribute size of zero in an export's properties.
        if (DxrExportTakesPayload(program.dxr_export_kind) && program.dxr_payload_bytes != 0u) {
            prop_entries.push_back(md_i32(6));
            prop_entries.push_back(md_i32(program.dxr_payload_bytes));
        }
        if (DxrExportTakesAttributes(program.dxr_export_kind) && program.dxr_attribute_bytes != 0u) {
            prop_entries.push_back(md_i32(7));
            prop_entries.push_back(md_i32(program.dxr_attribute_bytes));
        }
        prop_entries.push_back(md_i32(5));
        prop_entries.push_back(mod.MdNode({md_i32(program.dxr_ray_flags)}));
    }
    std::optional<dxil::Md> props_md = std::nullopt;
    if (!prop_entries.empty()) {
        props_md = mod.MdNode(std::move(prop_entries));
    }

    // ---- dx.viewIdState (graphics only) ----
    if (is_graphics) {
        // Compute the scalar counts of the view id state.
        auto count_scalars = [](const std::vector<dxil::SigElement>& els) -> uint32_t {
            uint32_t m = 0;
            for (const auto& e : els) {
                if (e.row.has_value()) {
                    m = std::max(m, *e.row * 4u + static_cast<uint32_t>(e.col + e.cols));
                }
            }
            return m;
        };
        const uint32_t ni = count_scalars(inputs);
        const uint32_t no = count_scalars(outputs);
        std::vector<uint32_t> view_vals = {ni, no};
        // The dependency masks, stream by stream (one stream outside a geometry
        // program): ni rows of ceil(no/32) words each.
        const uint32_t per = (no > 0) ? ((no + 31u) / 32u) : 0u;
        for (uint32_t i = 0; i < ni; ++i) {
            for (uint32_t k = 0; k < per; ++k) {
                const uint32_t bits = std::min<uint32_t>(no - 32u * k, 32u);
                view_vals.push_back(bits == 32u ? UINT32_MAX : ((1u << bits) - 1u));
            }
        }
        // A program with a third signature states it next, in the shape
        // `ComputeSeriaizedViewIDStateSizeInUInts` gives it: a mesh program and a
        // hull program index it by their inputs (a hull program's patch
        // constants are read from its control points), while a domain program
        // indexes it by its patch constants (they are given to it) against the
        // outputs.
        const uint32_t npc = static_cast<uint32_t>(patch_constants.empty()
                                                       ? prim_outputs.size()
                                                       : patch_constants.size()) *
                             4u;
        if (is_mesh || is_hull || is_domain) view_vals.push_back(npc);
        if (is_mesh) {
            const uint32_t per_pc = (npc > 0) ? ((npc + 31u) / 32u) : 0u;
            for (uint32_t i = 0; i < ni; ++i) {
                for (uint32_t k = 0; k < per_pc; ++k) {
                    const uint32_t bits = std::min<uint32_t>(npc - 32u * k, 32u);
                    view_vals.push_back(bits == 32u ? UINT32_MAX : ((1u << bits) - 1u));
                }
            }
        } else if (is_hull) {
            // Nothing the lowering emits reads a control point yet, so no patch
            // constant is derived from one: the same empty table the container's
            // PSV0 part carries.
            const uint32_t per_pc = (npc > 0) ? ((npc + 31u) / 32u) : 0u;
            for (uint32_t i = 0; i < ni; ++i) {
                for (uint32_t k = 0; k < per_pc; ++k) view_vals.push_back(0u);
            }
        } else if (is_domain) {
            for (uint32_t i = 0; i < npc; ++i) {
                for (uint32_t k = 0; k < per; ++k) view_vals.push_back(0u);
            }
        }
        const dxil::Ty arr_ty = mod.Array(static_cast<uint32_t>(view_vals.size()), i32_t);
        std::vector<dxil::V> arr_elems;
        arr_elems.reserve(view_vals.size());
        for (uint32_t v : view_vals) arr_elems.push_back(mod.I32(v));
        const dxil::V arr_val = mod.Aggregate(arr_ty, arr_elems);
        const dxil::Md view_node = mod.MdNode({mod.MdValue(arr_val)});
        mod.NamedMd("dx.viewIdState", {view_node});
    }

    // ---- dx.typeAnnotations ----
    // Stage F59: what the export's parameters hold.  dxc writes the metadata
    // as two tables: the type table (tag 0), one entry per aggregate an export
    // is handed - the struct type as an undef of it, then the struct's size in
    // bytes and one member record per field (the field name, its byte offset
    // and its component type) - and the function table (tag 1), one entry per
    // export: the function, then one parameter record per value it is handed,
    // the return first (tag 1), the payload next (tag 2) and the intersection
    // attributes last (tag 0).  An export that takes neither carries no
    // `dx.typeAnnotations` at all, which is what the parameterless exports'
    // validation needs nothing from.
    if (export_takes_payload || export_takes_attributes) {
        auto members = [&](dxil::Ty, uint32_t bytes) -> dxil::Md {
            std::vector<std::optional<dxil::Md>> ops;
            ops.push_back(md_i32(bytes));
            uint32_t at = 0;
            uint32_t field = 0;
            for (uint32_t d = 0; d < bytes / 4u; ++d, ++field) {
                ops.push_back(mod.MdNode({
                    md_i32(6), mod.MdStr("field" + std::to_string(field)),
                    md_i32(3), md_i32(at),
                    md_i32(7), md_i32(9),  // f32
                }));
                at += 4u;
            }
            return mod.MdNode(std::move(ops));
        };
        std::vector<std::optional<dxil::Md>> type_pairs;
        type_pairs.push_back(md_i32(0));
        if (export_takes_payload) {
            type_pairs.push_back(mod.MdValue(mod.Undef(payload_ty)));
            type_pairs.push_back(members(payload_ty, program.dxr_payload_bytes));
        }
        if (export_takes_attributes) {
            type_pairs.push_back(mod.MdValue(mod.Undef(attr_ty)));
            type_pairs.push_back(members(attr_ty, program.dxr_attribute_bytes));
        }
        const dxil::Md type_table = mod.MdNode(std::move(type_pairs));
        const dxil::Md empty = mod.MdNode({});
        auto param_annot = [&](uint32_t tag) -> dxil::Md {
            return mod.MdNode({md_i32(tag), empty, empty});
        };
        std::vector<std::optional<dxil::Md>> annot;
        annot.push_back(param_annot(1));  // the return
        if (export_takes_payload) annot.push_back(param_annot(2));
        if (export_takes_attributes) annot.push_back(param_annot(0));
        const dxil::Md func_table = mod.MdNode({
            md_i32(1), mod.MdValue(main_fn), mod.MdNode(std::move(annot)),
        });
        mod.NamedMd("dx.typeAnnotations", {type_table, func_table});
    }

    // ---- dx.entryPoints ----
    // A DXR library (stage F26) is a list of exports, and the list starts with
    // the module's own entry - no function, an empty name, no signatures and the
    // module's resource table - which is what dxc writes for `lib_6_6`.  Every
    // export that follows names its function, the name a state object looks it up
    // by, and the properties that say which ray-tracing shader kind it is.
    const std::string entry_name = is_library ? program.dxr_export_name : std::string("main");
    if (is_library) {
        std::optional<dxil::Md> module_props;
        if (shader_flags != 0) {
            // The flags are a 64-bit value, as dxc writes them for a library.
            const dxil::V flags64 = mod.IntConst(mod.Int(64), static_cast<int64_t>(shader_flags));
            module_props = mod.MdNode({md_i32(0), mod.MdValue(flags64)});
        }
        const dxil::Md module_entry = mod.MdNode({
            std::nullopt,
            mod.MdStr(""),
            std::nullopt,
            res_md,
            module_props,
        });
        const dxil::Md export_entry = mod.MdNode({
            mod.MdValue(main_fn),
            mod.MdStr(entry_name),
            std::nullopt,
            std::nullopt,
            props_md,
        });
        mod.NamedMd("dx.entryPoints", {module_entry, export_entry});
    } else {
        const dxil::Md entry = mod.MdNode({
            mod.MdValue(main_fn),
            mod.MdStr(entry_name),
            sigs_md,
            res_md,
            props_md,
        });
        mod.NamedMd("dx.entryPoints", {entry});
    }

    // ---- llvm.ident ----
    const dxil::Md ident = mod.MdNode({mod.MdStr("blackwall")});
    mod.NamedMd("llvm.ident", {ident});

    // The module the translator built carries the instructions one per machine
    // instruction; the optimization fixpoint above already ran over it, before
    // the entry's flags were worked out from what it still computes on.
    const std::vector<uint8_t> bitcode = mod.Write();
    const std::vector<uint8_t> dxil_chunk =
        dxil::WrapDxilProgram(DxbcProgramTypeForStage(program.stage), 6, sm_minor, 0x100u, bitcode);
    uint64_t sfi0_features = 0;
    if (shader_flags & (1ull << 19)) sfi0_features |= 0x4000ull;     // D3D_SHADER_FEATURE_WAVE_OPS
    if (shader_flags & (1ull << 2)) sfi0_features |= 0x1ull;        // D3D_SHADER_FEATURE_DOUBLES
    if (shader_flags & (1ull << 6)) sfi0_features |= 0x20ull;       // 11_1_DOUBLE_EXTENSIONS
    if (shader_flags & (1ull << 20)) sfi0_features |= 0x8000ull;     // D3D_SHADER_FEATURE_INT64_OPS
    if (shader_flags & (1ull << 30)) sfi0_features |= 0x2000000ull;  // RESOURCE_DESCRIPTOR_HEAP_INDEXING
    if (shader_flags & (1ull << 31)) sfi0_features |= 0x4000000ull;  // SAMPLER_DESCRIPTOR_HEAP_INDEXING
    if (shader_flags & (1ull << 25)) sfi0_features |= 0x100000ull;   // D3D_SHADER_FEATURE_RAYTRACING_TIER_1_1
    if (shader_flags & (1ull << 13)) sfi0_features |= 0x800ull;      // TYPED_UAV_LOAD_ADDITIONAL_FORMATS
    if (shader_flags & (1ull << 16)) sfi0_features |= 0x4ull;        // D3D_SHADER_FEATURE_UAVS_AT_EVERY_STAGE
    std::vector<uint8_t> sfi0(8u, 0u);
    std::memcpy(sfi0.data(), &sfi0_features, sizeof(sfi0_features));
    const std::vector<uint8_t> isg1 = dxil::BuildSignaturePart(inputs, true);
    const std::vector<uint8_t> osg1 = dxil::BuildSignaturePart(outputs, false);
    // The third signature is a signature of its own (PSG1), which is the part
    // dxil.dll compares a mesh program's primitive attributes - or a tessellated
    // program's patch constants - against.
    // A hull program writes the patch constants and a domain program reads them,
    // which is what decides the read/write mask the part carries.
    const std::vector<uint8_t> psg1 = dxil::BuildSignaturePart(
        is_tess_stage ? patch_constants : prim_outputs, is_domain);

    // Sort PSV0 bindings by class order: CBV(2), Sampler(1), SRV(4), UAV(7).
    // This matches the DxilModule internal ordering that the validator expects.
    std::vector<dxil::PsvBinding> sorted_bindings = bindings;
    auto psv_sort_key = [](uint32_t kind) -> uint32_t {
        switch (kind) {
            case 2u: return 0u;  // CBV first
            case 1u: return 1u;  // Sampler second
            case 4u: return 2u;  // SRV third
            case 7u: return 3u;  // UAV last
            default: return 4u;
        }
    };
    std::stable_sort(sorted_bindings.begin(), sorted_bindings.end(),
                     [&](const dxil::PsvBinding& a, const dxil::PsvBinding& b) {
                         return psv_sort_key(a.kind) < psv_sort_key(b.kind);
                     });

    dxil::PsvInfo psv_info{};
    // A library's runtime info describes its export, so the stage number it
    // carries is the export's own ray-tracing kind (stage F26).
    psv_info.stage = is_library ? PsvStageForDxrExport(program.dxr_export_kind)
                                : PsvStageForHwStage(program.stage);
    psv_info.inputs = inputs;
    psv_info.outputs = outputs;
    psv_info.prim_outputs = prim_outputs;
    psv_info.bindings = sorted_bindings;
    psv_info.entry_name = entry_name;
    // Only set threads and wave_size in PSV0 for compute shaders to match DXIL entry properties.
    if (program.stage == HwStage::Cs) {
        psv_info.threads = host_threads;
        // The runtime info states the same wave range the entry metadata does
        // (issue #565): only a module whose wave operations need a width
        // declares one, and a wave-free module leaves the range open.
        if (module_wave_ops) psv_info.wave_size = host_wave;
    }
    if (is_mesh) {
        psv_info.threads = program.threads;
        psv_info.mesh_max_vertices = program.mesh_max_vertices;
        psv_info.mesh_max_primitives = program.mesh_max_primitives;
        psv_info.mesh_topology = program.mesh_topology;
    }
    if (is_amplification) {
        // The amplification stage's own runtime info: its payload size, its
        // group size and no signature of any kind.
        psv_info.threads = program.threads;
        psv_info.payload_bytes = program.as_payload_bytes;
    }
    // Issue #96: a tessellation or geometry program states its own state in the
    // runtime info, in the first sixteen bytes `PSVRuntimeInfo0`'s union calls
    // `HSInfo`, `DSInfo` and `GSInfo`.  A domain program and a geometry program
    // also say whether they write the position.
    psv_info.patch_constants = patch_constants;
    psv_info.hs_input_control_points = program.hs_input_control_points;
    psv_info.hs_output_control_points = program.hs_output_control_points;
    psv_info.hs_tessellator_domain = program.hs_tessellator_domain;
    psv_info.hs_tessellator_output_primitive = program.hs_tessellator_output_primitive;
    psv_info.ds_input_control_points = program.ds_input_control_points;
    psv_info.ds_tessellator_domain = program.ds_tessellator_domain;
    psv_info.gs_input_primitive = program.gs_input_primitive;
    psv_info.gs_max_vertex_count = program.gs_max_vertex_count;
    psv_info.gs_output_topology = program.gs_output_topology;
    psv_info.gs_output_stream_mask = program.gs_output_stream_mask;
    for (const auto& e : outputs) {
        if (e.kind == 3u) {
            psv_info.output_position_present = true;
            break;
        }
    }
    // F46, issue #176: a vertex module's runtime info first byte is what
    // `PSVRuntimeInfo0`'s union spells `OutputPositionPresent` for a vertex
    // program, and dxil.dll compares it against the module's own output
    // signature: a vertex module that writes `SV_Position` has to say so.  The
    // console's vertex work arrives as both of the stages that lift to a vertex
    // module (`Ls` and `Vs`), so both carry the bit, taken from the outputs the
    // module itself declares so the byte and the signature cannot disagree.
    if (program.stage == HwStage::Vs || program.stage == HwStage::Ls) {
        psv_info.flag = psv_info.output_position_present;
    }
    const std::vector<uint8_t> psv0 = dxil::BuildPsv0Part(psv_info);

    // A program with a third signature carries it as a signature part of its own
    // (PSG1); a program without one has no such part, which is also what
    // dxil.dll expects of it.
    // A DXR library's container is not a pipeline stage's: it has no input,
    // output or patch-constant signature of its own (its exports carry their
    // signatures), and dxil.dll refuses those parts in a library outright
    // ("Unknown part 'ISG1' found in DXIL container").  What it does keep is the
    // `SFI0` feature table, the `RDAT` runtime data of the export and the `DXIL`
    // module itself (stage F26).
    std::vector<std::pair<std::string, std::vector<uint8_t>>> container_parts;
    if (is_library) {
        // dxil.dll refuses a `PSV0` part in a program type 6 container
        // ("Unknown part 'PSV0' found in DXIL container"), which is why dxc emits
        // none.  A library's runtime data is the `RDAT` export table instead, and
        // the container is refused without one ("Missing part 'Runtime Data
        // (RDAT)' required by module"): the record says the same thing the
        // export's `PSV0`-shaped runtime info above does - the shader kind the
        // export is, the name it is looked up by, and the payload and attribute
        // byte sizes its signature carries.
        dxil::RdatExport rdat_export{};
        rdat_export.function_name = entry_name;
        rdat_export.export_name = entry_name;
        rdat_export.shader_kind = static_cast<uint32_t>(program.dxr_export_kind);
        rdat_export.payload_bytes = program.dxr_payload_bytes;
        rdat_export.attribute_bytes = program.dxr_attribute_bytes;
        // The feature words the runtime data states are the module's own
        // feature flags - `GetFeatureInfo` of what the module declares, which
        // is what dxil.dll rebuilds the part from and refuses a word that
        // differs.  The `SFI0` feature table is that same conversion, so the
        // record carries it instead of zeros.
        rdat_export.feature_info1 = static_cast<uint32_t>(sfi0_features);
        rdat_export.feature_info2 = static_cast<uint32_t>(sfi0_features >> 32);
        // The export's own floor: an inline ray query is a shader model 6.5
        // feature, which is the minimum target dxc states for an export that
        // runs one, and dxil.dll rebuilds the record from the module's own
        // intrinsics.
        rdat_export.minimum_target_minor = use_ray_query ? 0x65u : 0x63u;
        // Stage F59: the resource table and the export's reach set, the two
        // parts dxil.dll compares `dx.resources` against - it rebuilds the
        // runtime data from the module and refuses a byte that differs
        // ("Runtime Data (RDAT)' does not match expected for module").  One
        // record per resource the module declares - the class, the
        // `ResourceKind`, the range id, the space and the register range the
        // binding states - in the order the runtime data writer walks the
        // resource classes (constant buffers, samplers, SRVs, UAVs), and, a
        // library being one export here, that export reaches every one of
        // them, which the function record states by naming the index array of
        // the whole table.
        std::vector<dxil::RdatResource> rdat_resources;
        if (has_resources) {
            rdat_resources.reserve(res_recs.size());
            const uint32_t class_order[4] = {2u, 3u, 0u, 1u};
            for (const uint32_t cls : class_order) {
                for (const auto& r : res_recs) {
                    if (r.cls != cls) continue;
                    dxil::RdatResource rr;
                    rr.cls = r.cls;
                    rr.kind = r.dxil_kind;
                    rr.id = r.id;
                    rr.space = r.meta != nullptr ? r.meta->space : 0u;
                    const uint32_t range =
                        r.meta != nullptr ? std::max<uint32_t>(1u, r.meta->range) : 1u;
                    rr.lower = r.reg;
                    rr.upper = r.reg + range - 1u;
                    rdat_resources.push_back(std::move(rr));
                }
            }
            rdat_export.resources.resize(rdat_resources.size());
            for (size_t i = 0; i < rdat_resources.size(); ++i) {
                rdat_export.resources[i] = static_cast<uint32_t>(i);
            }
        }
        const std::vector<uint8_t> rdat =
            dxil::BuildRdatPart(rdat_resources, {rdat_export});
        container_parts = {{"SFI0", sfi0}, {"RDAT", rdat}, {"DXIL", dxil_chunk}};
    } else {
        container_parts = {
            {"SFI0", sfi0},
            {"ISG1", isg1},
            {"OSG1", osg1},
            {"PSV0", psv0},
            {"DXIL", dxil_chunk},
        };
        if (!prim_outputs.empty() || !patch_constants.empty()) {
            container_parts.insert(container_parts.begin() + 3, {"PSG1", psg1});
        }
    }
    out_dxbc = dxil::BuildDxbcContainer(container_parts);
    if (report != nullptr) {
        report->unsupported_opcodes = unsupported_opcodes;
        report->mid_block_traps = mid_block_traps;
        report->float_mode_writes = float_mode_writes;
        // The spill arena is the UAV at register 1: a module that reached it is a
        // module whose `scratch_*` accesses have somewhere to go only once the
        // runtime binds that register.
        report->uses_spill_arena = false;
        for (const auto& b : bindings) {
            if (b.kind == 7u && b.reg == 1u) {
                report->uses_spill_arena = true;
                break;
            }
        }
        // Stage F25: a flow graph the IR builder had to duplicate to make
        // reducible is named here, so a caller can tell a program that was
        // structured as written from one that needed splitting.
        report->irreducible_splits = ir.irreducible_splits;
        // Stage F26: the BVH traversals this lift lowered onto DXIL's inline ray
        // query, and how many of them the console program drove in a loop.
        report->ray_query_traversals = ray_query_traversals;
        report->ray_query_console_loops = ray_query_console_loops;
        report->ray_query_site_refusals = ray_query_site_refusals;
        report->ray_query_site_refusal_reason = ray_query_site_refusal_reason;
        // Stage F45: the mask tests the canonical table decided, the mask writes
        // it found redundant, the barriers a lane-local loop did not need, and
        // the whole-wave reductions lowered onto DXIL's own intrinsic.
        report->mask_branches_proven = mask_branches_proven;
        report->mask_writes_elided = mask_writes_elided;
        report->mask_bdd_nodes = mask_bdd_nodes;
        report->mask_bdd_fallbacks = mask_bdd_fallbacks;
        report->barriers_elided = barriers_elided;
        report->wave_reductions = wave_reductions_applied;
        report->wave_reduction_back_edges_elided = wave_reduction_back_edges_elided;
        report->helper_lane_exit_tests = helper_lane_exit_tests;
        // Stage F65: the fences the Intel Arc path asked for.
        report->lds_fences_emitted = lds_fences_emitted;
        // Issue #403: the early-depth declaration and the buffer-load
        // coalescing the lowering applied.
        report->early_depth_stencil = early_depth_stencil;
        report->coalesced_buffer_loads = coalesced_buffer_loads;
        report->coalesced_buffer_load_ops = coalesced_buffer_load_ops;
        // Stage i354: the loops bounded with an iteration counter and a guard
        // edge, and the cap the counter reaches before the guard leaves.  A
        // caller that reads a count here knows the module cannot spin a loop
        // forever - and at what iteration it leaves instead.
        report->loop_guards = loop_guards;
        report->loop_counter_cap = loop_counter_cap;
        report->loop_literal_exempt = loop_literal_exempt;
        // Issue #531: the computed view indices the lift clamped.
        report->view_index_clamps = view_index_clamps;
        // Issue #644: what the RDNA 2 driver hazard gates did to this module.
        report->pixel_discard_exits = pixel_discard_exits;
        report->count_test_edges_folded = count_test_edges_folded;
        report->wave_lane_reads_masked = wave_lane_reads_masked;
        // Issue #993: what the DXIL register-pressure and wave-uniform passes did.
        report->dxil_stage_inputs_sunk = reg_pressure.stage_inputs_sunk;
        report->dxil_cbv_rows_fused = reg_pressure.cbv_rows_fused;
        report->dxil_integers_rematerialized = reg_pressure.integers_rematerialized;
        report->dxil_wave_uniform_promoted = reg_pressure.wave_uniform_promoted;
        // Issue #1075: what the store-provenance and finite legacy-multiply
        // passes did.
        report->dxil_stores_elided = store_provenance.stores_elided;
        report->dxil_uav_barriers_elided = store_provenance.uav_barriers_elided;
        report->dxil_legacy_muls_simplified = finite_legacy_mul.legacy_muls_simplified;
        // Issue #1008: wave-plan split selection and software RayNodes count.
        report->compute_wave_plan_uniform_split =
            compute_wave_plan_selected;
        report->compute_wave_plan_cross_half_ops = compute_wave_plan.cross_half_ops;
        report->compute_wave_plan_lds_ops = compute_wave_plan.lds_ops;
        report->compute_wave_plan_scalar_writes = compute_wave_plan.scalar_writes;
        report->ray_nodes_lowered = ray_nodes_lowered;
        // Stage F26: the export a library container carries.
        report->is_dxr_library = is_library;
        if (is_library) {
            report->dxr_export_kind = program.dxr_export_kind;
            report->dxr_export_name = entry_name;
            report->dxr_payload_bytes = program.dxr_payload_bytes;
            report->dxr_attribute_bytes = program.dxr_attribute_bytes;
        }
    }
    reset_guard.ok = true;
    return Status::Ok();
}

/// Whether a refusal is one the 32-lane emulation can answer: the lowering
/// named a wave64 form, or a lane form that only the paired mapping serves.
namespace {
bool WaveEmulationMayAnswer(const Status& status) {
    if (status.code != StatusCode::UnsupportedFormat) return false;
    return status.message.find("wave64") != std::string::npos ||
           status.message.find("64-lane") != std::string::npos ||
           status.message.find("lane of the other") != std::string::npos ||
           status.message.find("both 32-lane halves") != std::string::npos;
}
}  // namespace

Status LiftRdna2ToDxilWithWaveFallback(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options,
    LiftReport* report) {
    LiftReport local{};
    LiftReport* target = report != nullptr ? report : &local;
    *target = LiftReport{};
    const Status first = LiftRdna2ToDxil(program, out_dxbc, options, target);
    if (first.ok()) return first;
    // Only a 64-lane program, and only a refusal the wave model can answer, is
    // retried: a program that failed for any other reason keeps the status its
    // own wave size produced, so a real error is never masked by a second
    // attempt.
    if (!program.wave64 || !WaveEmulationMayAnswer(first)) return first;
    // The attempts, in the order the cascade tries them: the caller's other
    // pairing when it already asked for 32-lane host waves, then the pairing it
    // did not ask for, then the program's own wave size as the last resort.
    std::vector<LiftOptions> attempts;
    if (options.host_wave_size == 32u) {
        LiftOptions other = options;
        other.wave64_pairing = options.wave64_pairing == Wave64Pairing::kSplit
                                   ? Wave64Pairing::kPaired
                                   : Wave64Pairing::kSplit;
        attempts.push_back(other);
    } else {
        for (Wave64Pairing pairing : {Wave64Pairing::kSplit, Wave64Pairing::kPaired}) {
            LiftOptions emulated = options;
            emulated.host_wave_size = 32u;
            emulated.wave64_pairing = pairing;
            attempts.push_back(emulated);
        }
    }
    if (options.host_wave_size == 32u) {
        // A caller that asked for 32-lane host waves gets the program's own
        // wave only when no emulation serves it at all.
        LiftOptions native = options;
        native.host_wave_size = 0u;
        attempts.push_back(native);
    }
    for (const LiftOptions& attempt_options : attempts) {
        out_dxbc.clear();
        LiftReport attempt{};
        const Status st = LiftRdna2ToDxil(program, out_dxbc, attempt_options, &attempt);
        if (st.ok()) {
            *target = attempt;
            target->wave_size_fallback = true;
            return st;
        }
    }
    out_dxbc.clear();
    // The first attempt's status is the one a caller sees: it describes the
    // program's own wave size, which is what the caller asked for.
    if (report != nullptr) *report = LiftReport{};
    return first;
}

// ---------------------------------------------------------------------------
// Lifted DXIL disk cache (stage C3)
// ---------------------------------------------------------------------------

namespace {

// F9: a lift that had to run is recorded in the run's pipeline book, so the
// offline warm-up knows which modules a later boot would pay to lift. A run that
// named no book writes nothing, and nothing about a title's bytes is written
// anywhere else: the record names the lift, not what it read.
void RecordLiftInBook(const LiftKey& key, uint64_t lifted_bytes) {
    const std::string env_name(blackwall::gpu::kPipelineBookEnvVar);
    const std::string directory =
        blackwall::gpu::PipelineBookFromValue(std::getenv(env_name.c_str()));
    if (directory.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (!std::filesystem::is_directory(directory, ec)) return;
    blackwall::gpu::PipelineBookEntry entry;
    entry.key = key.combined;
    entry.kind = "shader";
    entry.vs_digest = key.code_digest;
    entry.shader_bytes = lifted_bytes;
    blackwall::gpu::AppendPipelineBook(
        (std::filesystem::path(directory) /
         std::string(blackwall::gpu::kPipelineBookFileName)).string(),
        entry);
}

// The container ABI a lift emits for.  It is part of the key's option digest, so
// a change to what a lift writes retires every entry this build would no longer
// produce instead of reading one it would not have written.  Since F57 this
// covers the core lowering only: the optional passes carry their own versions
// (`kLiftPassAbiVersion`), folded into a key only when the program invokes the
// pass, so a change to one pass no longer retires the entries of the programs
// that never ran it.  A change in the core lowering that makes a module this
// build would not have produced before - a different instruction for the same
// input, not just a different shape of the same one - bumps this, so a cache
// entry written by the older build is refused rather than served as if it were
// this build's answer; stage F5's paired mapping and its LDS bound are such a
// change, and issue #531's clamp of computed view indices (an `icmp ult` plus
// `select` around a dynamic index) is another. Issue #565 is one too: a
// wave-free compute module no longer writes the wave-size metadata tag or the
// fixed PSV0 wave range, so an entry the older build cached still carries the
// width a narrow-wave host refuses.
constexpr uint64_t kLifterAbiVersion = 8;

// "BWLIFTL1": eight bytes, so a file of another format is refused by its first
// eight bytes alone.
constexpr uint8_t kEntryMagic[8] = {'B', 'W', 'L', 'I', 'F', 'T', 'L', '1'};

// Folds one value into a digest.
uint64_t Fold(uint64_t h, uint64_t value) {
    h ^= value;
    h *= kLiftCacheFnvPrime;
    return h;
}

}  // namespace

// The digest of everything about the program and the options that changes the
// module a lift emits.  The program's own code is not in here: it is the key's
// separate `code_digest`, so a program with the same code and different options
// is a different entry and not a silently wrong hit.
uint64_t LiftOptionsDigest(
    const NativeProgram& program,
    const LiftOptions& options,
    const std::array<uint64_t, kLiftPassCount>& pass_versions) {
    uint64_t h = kLiftCacheFnvOffsetBasis;
    h = Fold(h, LiftCache::kFormatVersion);
    h = Fold(h, kLifterAbiVersion);
    h = Fold(h, static_cast<uint64_t>(program.stage));
    h = Fold(h, program.wave64 ? 1u : 0u);
    h = Fold(h, program.vgprs);
    h = Fold(h, program.sgprs);
    h = Fold(h, program.lds_bytes);
    for (uint32_t threads : program.threads) h = Fold(h, threads);
    h = Fold(h, program.mesh_max_vertices);
    h = Fold(h, program.mesh_max_primitives);
    h = Fold(h, program.mesh_topology);
    // Issue #96: the tessellation and geometry state the lift declares.
    h = Fold(h, program.hs_input_control_points);
    h = Fold(h, program.hs_output_control_points);
    h = Fold(h, program.hs_tessellator_domain);
    h = Fold(h, program.hs_tessellator_partitioning);
    h = Fold(h, program.hs_tessellator_output_primitive);
    h = Fold(h, std::bit_cast<uint32_t>(program.hs_max_tess_factor));
    for (float f : program.patch_constant_factors) h = Fold(h, std::bit_cast<uint32_t>(f));
    h = Fold(h, program.ds_input_control_points);
    h = Fold(h, program.ds_tessellator_domain);
    h = Fold(h, program.gs_input_primitive);
    h = Fold(h, program.gs_max_vertex_count);
    h = Fold(h, program.gs_output_topology);
    h = Fold(h, program.gs_output_stream_mask);
    h = Fold(h, program.hs_patch_constants_from_control_points ? 1u : 0u);
    h = Fold(h, program.mesh_prim_param_base);
    // Issue #1018: the metadata the lift declares on its own - the
    // amplification dispatch and payload, the DXR export fields, the input
    // signature and the FSSM root layout and used-resource tables - changes
    // the emitted module, so it is folded here or two programs with the same
    // code and different metadata collide.
    for (uint32_t groups : program.as_dispatch) h = Fold(h, groups);
    h = Fold(h, program.as_payload_bytes);
    h = Fold(h, program.as_payload_sgpr);
    h = Fold(h, static_cast<uint64_t>(program.dxr_export_kind));
    h = Fold(h, program.dxr_export_name.size());
    for (char c : program.dxr_export_name) h = Fold(h, static_cast<uint64_t>(c));
    h = Fold(h, 0xD5A1ull);
    h = Fold(h, program.dxr_payload_bytes);
    h = Fold(h, program.dxr_attribute_bytes);
    h = Fold(h, program.dxr_ray_flags);
    h = Fold(h, program.layout_declared ? 1u : 0u);
    h = Fold(h, program.layout.size());
    for (const RootLayoutEntry& entry : program.layout) {
        h = Fold(h, entry.root_type);
        h = Fold(h, entry.table_offset);
        h = Fold(h, entry.user_sgprs);
        h = Fold(h, entry.base_register);
        h = Fold(h, entry.first_user_data_dword);
        h = Fold(h, entry.root_slot);
        h = Fold(h, entry.register_space);
        h = Fold(h, 0x1E7Bull);  // the root-layout row boundary
    }
    h = Fold(h, program.used.size());
    for (const UsedResourceEntry& entry : program.used) {
        h = Fold(h, entry.resource_type);
        h = Fold(h, entry.root_type);
        h = Fold(h, entry.table_offset);
        h = Fold(h, entry.lower_bound);
        h = Fold(h, entry.stride);
        h = Fold(h, entry.descriptor_dwords);
        h = Fold(h, entry.first_user_data_dword);
        h = Fold(h, entry.root_slot);
        h = Fold(h, entry.value_type);
        h = Fold(h, entry.components);
        h = Fold(h, entry.register_space);
        h = Fold(h, 0x1E7C7ull);  // the used-resource row boundary
    }
    h = Fold(h, program.inputs.size());
    for (const CacheInputElement& input : program.inputs) {
        h = Fold(h, input.name.size());
        for (char c : input.name) h = Fold(h, static_cast<uint64_t>(c));
        h = Fold(h, input.index);
        h = Fold(h, input.format);
        h = Fold(h, input.offset);
        h = Fold(h, 0x1E7C8ull);  // the input-element row boundary
    }
    h = Fold(h, program.vs_fetch_inputs.size());
    for (const VsFetchInput& input : program.vs_fetch_inputs) {
        h = Fold(h, input.name.size());
        for (char c : input.name) h = Fold(h, static_cast<uint64_t>(c));
        h = Fold(h, input.index);
        h = Fold(h, input.sys_value);
        h = Fold(h, input.component_type);
        h = Fold(h, input.mask);
        h = Fold(h, input.vgpr_base);
        h = Fold(h, 0x1E7C9ull);  // the fetch-input row boundary
    }
    h = Fold(h, program.vs_direct_inputs.size());
    for (const VsDirectInput& input : program.vs_direct_inputs) {
        h = Fold(h, input.name.size());
        for (char c : input.name) h = Fold(h, static_cast<uint64_t>(c));
        h = Fold(h, input.index);
        h = Fold(h, input.sys_value);
        h = Fold(h, input.component_type);
        h = Fold(h, input.mask);
        h = Fold(h, input.vgpr_base);
        h = Fold(h, 0x1E7CAull);  // the direct-input row boundary
    }
    h = Fold(h, options.host_wave_size);
    h = Fold(h, static_cast<uint64_t>(options.wave64_pairing));
    h = Fold(h, options.optimize ? 1u : 0u);
    h = Fold(h, static_cast<uint64_t>(options.unsupported_opcode));
    h = Fold(h, static_cast<uint64_t>(options.quad_helper_lanes));
    h = Fold(h, static_cast<uint64_t>(options.pixel_heap_index));
    h = Fold(h, options.pixel_binding_handles ? 1u : 0u);
    // Issue #995: the opt-in RT traversal site gate changes what a lift emits
    // and what it refuses, so it is folded into the lift key.
    h = Fold(h, options.ray_query_site_gate ? 1u : 0u);
    // Issue #1008: the host RayQuery availability, the compute wave-plan
    // uniform split and the software RayNodes fallback each change the emitted
    // module, so their switches and option are part of the lift key.
    h = Fold(h, options.host_ray_query_available ? 1u : 0u);
    h = Fold(h, blackwall::gpu::ComputeWavePlanSplitEnabled() ? 1u : 0u);
    h = Fold(h, blackwall::gpu::BvhSoftwareRayNodesEnabled() ? 1u : 0u);
    // Issue #530: the device class the translation is for. The gated choices
    // above are folded on their own; the class tag makes forcing the class
    // move the key even where two classes currently resolve to the same
    // choices, so a module lifted under one device class is never served for
    // another.
    h = Fold(h, options.host_device_class_tag);
    // Issue #644: the RDNA 2 driver hazard gates change what a lift emits, so
    // a changed gate set is a different entry and never answers for this one.
    h = Fold(h, options.hazard_gates);
    // Issue #211: the fences change what a lift emits, so they are part of
    // what the option digest signs.
    h = Fold(h, options.lds_wave_fences ? 1u : 0u);
    // Issue #527: the effective loop counter cap and the two loop switches
    // change the module a lift emits, so a run under another cap or with a
    // switch flipped never reuses an entry made under this one.
    h = Fold(h, LoopCounterCap(program.stage));
    h = Fold(h, LoopReportEnabled() ? 1u : 0u);
    h = Fold(h, LoopShapeEnabled() ? 1u : 0u);
    // Issue #639: the mode-register rule and the mid-block trap lowering change
    // what a lift emits and what it refuses, so a run with the switch flipped
    // never reuses an entry made under the other state.
    h = Fold(h, ShaderModeTrapsEnabled() ? 1u : 0u);
    // Issue #945: the bounded newest-at-root mask walk changes what the lift
    // runs and reports, so a run with the switch flipped is its own entry.
    h = Fold(h, MaskBddNewestAtRootEnabled() ? 1u : 0u);
    // Issue #993: the opt-in DXIL register-pressure and wave-uniform passes
    // change the emitted module, so a run with the switch flipped is its own entry.
    h = Fold(h, dxil::DxilRegPressureEnabled() ? 1u : 0u);
    // Issue #994: the barrier-elision and serial-LDS passes change the lifted
    // compute module, so the switch state is part of the options digest.
    h = Fold(h, blackwall::gpu::DxilBarrierLdsEnabled() ? 1u : 0u);
    // Issue #1075: the store-provenance and finite legacy-multiply switches
    // change the emitted module, so each state is part of the options digest.
    h = Fold(h, blackwall::gpu::DxilStoreProvenanceEnabled() ? 1u : 0u);
    h = Fold(h, blackwall::gpu::DxilFiniteLegacyMulEnabled() ? 1u : 0u);
    // Issue #531: the probed host view-heap limit decides the null slot a
    // computed view index is clamped to, so a run under another limit never
    // reuses an entry made under this one.
    h = Fold(h, blackwall::gpu::ProbedDescriptorViewHeapLimit().limit);
    // i322: the extra output rows a consumer's pairing asks the lift to
    // declare change the module's signature metadata, so they are part of
    // what the option digest signs too. A lift under one row set is never
    // answered for another.
    h = Fold(h, options.extra_outputs.size());
    for (const ExtraOutputRow& row : options.extra_outputs) {
        h = Fold(h, row.index);
        h = Fold(h, row.register_index);
        h = Fold(h, row.component_type);
        h = Fold(h, row.mask);
        for (char c : row.name) h = Fold(h, static_cast<uint64_t>(c));
        h = Fold(h, 0x1E7Aull);  // the row boundary
    }
    // F57 (issue #204): the invoked passes' own ABI versions, each under its
    // own salt, and for no others.  A pass that changes moves only the keys of
    // the programs that invoke it; a program that invokes none of the passes
    // that changed keeps its key, which is what the scoping is for.
    const uint32_t invoked = InvokedLiftPasses(program, options);
    for (size_t pass = 0; pass < kLiftPassCount; ++pass) {
        if ((invoked & LiftPassBit(static_cast<LiftPass>(pass))) == 0) continue;
        h = Fold(h, 0x51F57D00ull + static_cast<uint64_t>(pass));
        h = Fold(h, pass_versions[pass]);
    }
    return h;
}

// Which optional passes a lift of `program` under `options` invokes.
//
// Two of the three are read from the fields the key already folds: the
// optimizer runs when it was asked for, and the wave64-on-wave32 loop and
// barrier lowering runs when a 64-lane program is lowered onto 32-lane host
// waves - the condition the wave emulation itself holds (line "options
// host_wave_size != 0 ... != guest_wave" in the lift's own wave selection).
//
// The RayQuery answer is read from the program's instructions: the lift lowers
// `image_bvh_intersect_ray` and `image_bvh64_intersect_ray` wherever it finds
// them, so a program that carries either invokes the pass.  Reading that costs
// one decode, so it is memoized per program: the digest is a pure function of
// the code bytes, and a title that lifts the same program twice pays for the
// decode once.
namespace {

// The memo: one entry per program, keyed by the same FNV digest the cache key
// folds the code by.  The value is whether the program carries a ray-query
// instruction; a program whose instructions could not be decoded answers
// true, because a key that is too new is a cache miss and never a wrong hit.
std::mutex g_ray_query_memo_mutex;
std::unordered_map<uint64_t, bool> g_ray_query_memo;

bool ProgramInvokesRayQuery(const NativeProgram& program) {
    const uint64_t digest = program.code.empty()
                                ? kLiftCacheFnvOffsetBasis
                                : LiftCacheChecksum(program.code.data(), program.code.size());
    {
        std::lock_guard<std::mutex> lock(g_ray_query_memo_mutex);
        const auto it = g_ray_query_memo.find(digest);
        if (it != g_ray_query_memo.end()) return it->second;
    }
    bool invokes = true;
    std::vector<Instruction> instructions;
    if (DecodeProgram(program.code.data(), program.code.size(), instructions).ok()) {
        invokes = false;
        for (const Instruction& instruction : instructions) {
            if (instruction.encoding != Encoding::Mimg) continue;
            const char* name = LookupOpcodeName(instruction.encoding, instruction.opcode);
            if (name == nullptr) continue;
            // The same two forms the lowering itself handles, by the same
            // names, so the key and the lift cannot disagree about what the
            // program invokes.
            if (std::strcmp(name, "image_bvh_intersect_ray") == 0 ||
                std::strcmp(name, "image_bvh64_intersect_ray") == 0) {
                invokes = true;
                break;
            }
        }
    }
    std::lock_guard<std::mutex> lock(g_ray_query_memo_mutex);
    g_ray_query_memo.emplace(digest, invokes);
    return invokes;
}

}  // namespace

uint32_t InvokedLiftPasses(const NativeProgram& program, const LiftOptions& options) {
    uint32_t mask = 0;
    if (options.optimize) mask |= LiftPassBit(LiftPass::kOptimizer);
    // A 64-lane program on 32-lane host waves is emulated, and the emulation's
    // loop and barrier lowering is what changes with this pass.  A 64-lane
    // program kept at 64 lanes, and any 32-lane program, invokes nothing here.
    if (program.wave64 && options.host_wave_size == 32u) {
        mask |= LiftPassBit(LiftPass::kWave64LightLoop);
    }
    if (ProgramInvokesRayQuery(program)) mask |= LiftPassBit(LiftPass::kRayQueryLowering);
    return mask;
}

namespace {

// Three folded digests into the one the entry is named by.  The finalizer spreads
// the result, which is what stops a change in one part from cancelling a change
// in another the way a plain exclusive-or of the three would.
uint64_t CombineLiftKey(uint64_t code_digest, uint64_t options_digest, uint64_t contract_digest,
                        uint64_t translator_digest) {
    uint64_t h = code_digest;
    h ^= options_digest + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h ^= contract_digest + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    // Issue #585: the translator identity is one of the parts, so a module
    // lifted by another identity never shares an entry name with this one.
    h ^= translator_digest + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return h;
}

// The name an entry is stored under: sixteen hex digits and the suffix.
std::string EntryFileName(uint64_t key) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx%s",
                  static_cast<unsigned long long>(key), LiftCache::kEntrySuffix);
    return std::string(text);
}

bool HasEntrySuffix(const std::string& name) {
    const size_t suffix = std::strlen(LiftCache::kEntrySuffix);
    if (name.size() <= suffix) return false;
    return name.compare(name.size() - suffix, suffix, LiftCache::kEntrySuffix) == 0;
}

// A replace that a crash cannot leave half done.  The bytes are written to a
// temporary file in the same directory and the entry is replaced under one call,
// so a reader sees the old entry or the new one and never a torn one.
bool ReplaceFileAtomically(const std::string& temp_path, const std::string& final_path) {
    return blackwall::ReplaceFileWithRetry(temp_path, final_path).ok;
}

// A per-process counter, so two writes of the same entry from two threads cannot
// pick the same temporary name.
std::atomic<uint64_t> g_entry_temp_counter{0};

// Writes a whole buffer to a file, and answers whether every byte reached it.
bool WriteWholeFile(const std::string& path, const void* head, size_t head_bytes,
                    const void* payload, size_t payload_bytes) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) return false;
    bool ok = true;
    if (head_bytes != 0) ok = ok && std::fwrite(head, 1, head_bytes, file) == head_bytes;
    if (payload_bytes != 0) ok = ok && std::fwrite(payload, 1, payload_bytes, file) == payload_bytes;
    if (std::fflush(file) != 0) ok = false;
    if (std::fclose(file) != 0) ok = false;
    return ok;
}

}  // namespace

uint64_t LiftCacheChecksum(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = kLiftCacheFnvOffsetBasis;
    if (bytes == nullptr) return h;
    for (size_t i = 0; i < size; ++i) h = Fold(h, bytes[i]);
    return h;
}

gpu::TranslatorIdentity CurrentTranslatorIdentity() {
    return gpu::MakeTranslatorIdentity(std::string(gpu::kLiftTranslatorName),
                                       static_cast<uint32_t>(kLifterAbiVersion));
}

LiftKey MakeLiftKeyForIdentity(const NativeProgram& program, const LiftOptions& options,
                               uint64_t contract_digest, const gpu::TranslatorIdentity& identity) {
    LiftKey key;
    key.code_digest = program.code.empty()
                          ? kLiftCacheFnvOffsetBasis
                          : LiftCacheChecksum(program.code.data(), program.code.size());
    key.options_digest = LiftOptionsDigest(program, options, kLiftPassAbiVersion);
    key.contract_digest = contract_digest;
    key.translator_digest = identity.digest;
    key.combined = CombineLiftKey(key.code_digest, key.options_digest, key.contract_digest,
                                  key.translator_digest);
    return key;
}

LiftKey MakeLiftKey(const NativeProgram& program, const LiftOptions& options,
                    uint64_t contract_digest) {
    return MakeLiftKeyForIdentity(program, options, contract_digest, CurrentTranslatorIdentity());
}

uint64_t LiftCacheMemoryCapFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return 0u;
    // A plain decimal number of bytes only: `strtoull` would take leading
    // whitespace and a sign, and neither is a cap anyone wrote down on purpose.
    if (value[0] < '0' || value[0] > '9') return 0u;
    char* end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::strtoull(value, &end, 10);
    if (errno == ERANGE) return 0u;
    if (end == value || *end != '\0' || parsed == 0) return 0u;
    return static_cast<uint64_t>(parsed);
}

LiftCache::LiftCache()
    : memory_cap_bytes_(LiftCacheMemoryCapFromValue(std::getenv(kLiftCacheMemoryCapEnvVar))),
      identity_(CurrentTranslatorIdentity()) {}

LiftCache::LiftCache(std::string directory)
    : directory_(std::move(directory)),
      memory_cap_bytes_(LiftCacheMemoryCapFromValue(std::getenv(kLiftCacheMemoryCapEnvVar))),
      identity_(CurrentTranslatorIdentity()) {}

LiftCache::LiftCache(std::string directory, gpu::TranslatorIdentity identity)
    : directory_(std::move(directory)),
      memory_cap_bytes_(LiftCacheMemoryCapFromValue(std::getenv(kLiftCacheMemoryCapEnvVar))),
      identity_(std::move(identity)) {}

gpu::TranslatorIdentity LiftCache::Identity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return identity_;
}

void LiftCache::SetDirectory(std::string directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    directory_ = std::move(directory);
}

void LiftCache::SetMemoryCapBytes(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    memory_cap_bytes_ = bytes;
    EnforceMemoryCapLocked();
}

uint64_t LiftCache::MemoryCapBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return memory_cap_bytes_;
}

bool LiftCache::TakeMemoryEntryLocked(uint64_t combined_key, std::vector<uint8_t>& out_dxbc) {
    const auto it = memory_.find(combined_key);
    if (it == memory_.end()) return false;
    lru_.splice(lru_.begin(), lru_, it->second.lru_position);
    out_dxbc = it->second.bytes;
    return true;
}

bool LiftCache::StoreMemoryEntryLocked(uint64_t combined_key,
                                       const std::vector<uint8_t>& bytes) {
    const auto existing = memory_.find(combined_key);
    if (existing != memory_.end()) {
        memory_bytes_ -= existing->second.bytes.size();
        existing->second.bytes = bytes;
        memory_bytes_ += existing->second.bytes.size();
        lru_.splice(lru_.begin(), lru_, existing->second.lru_position);
    } else {
        lru_.push_front(combined_key);
        MemoryEntry entry;
        entry.bytes = bytes;
        entry.lru_position = lru_.begin();
        memory_bytes_ += entry.bytes.size();
        memory_.emplace(combined_key, std::move(entry));
    }
    EnforceMemoryCapLocked();
    return memory_.find(combined_key) != memory_.end();
}

void LiftCache::ClearMemoryLocked() {
    memory_.clear();
    lru_.clear();
    memory_bytes_ = 0;
    memory_reports_.clear();
}

bool LiftCache::MemoryEntryCanBeRereadLocked(uint64_t combined_key) const {
    if (directory_.empty()) return false;
    std::error_code ec;
    const std::filesystem::path path =
        std::filesystem::path(directory_) / EntryFileName(combined_key);
    return std::filesystem::is_regular_file(path, ec) && !ec;
}

void LiftCache::EnforceMemoryCapLocked() {
    if (memory_cap_bytes_ == 0 || directory_.empty()) return;
    while (memory_bytes_ > memory_cap_bytes_ && !lru_.empty()) {
        // Evict the least-recently-used entry the cache can re-read from disk.
        // An entry whose file is not on disk is kept: an eviction must never
        // drop a module the cache could not serve again.
        bool evicted = false;
        for (auto rit = lru_.rbegin(); rit != lru_.rend(); ++rit) {
            const uint64_t key = *rit;
            if (!MemoryEntryCanBeRereadLocked(key)) continue;
            const auto entry_it = memory_.find(key);
            if (entry_it == memory_.end()) continue;
            const uint64_t entry_bytes = entry_it->second.bytes.size();
            lru_.erase(entry_it->second.lru_position);
            memory_.erase(entry_it);
            memory_bytes_ -= entry_bytes;
            memory_reports_.erase(key);
            ++stats_.evictions;
            evicted = true;
            break;
        }
        if (!evicted) break;
    }
}

std::string LiftCache::Directory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return directory_;
}

std::string LiftCache::EntryPath(const LiftKey& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (directory_.empty()) return std::string();
    return (std::filesystem::path(directory_) / EntryFileName(key.combined)).string();
}

bool LiftCache::ReadEntry(const std::string& path, const LiftKey* expected, LiftKey* out_key,
                          std::vector<uint8_t>& out_dxbc, LiftReport* out_report) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    LiftCacheEntryHeader header{};
    const size_t head_read = std::fread(&header, 1, sizeof(header), file);
    if (head_read != sizeof(header)) {
        std::fclose(file);
        return false;
    }
    // Every word of the header is checked before any of it is believed: the
    // magic, the format version, the header's own size, and then a checksum over
    // the header with its checksum field taken as zero.
    bool ok = std::memcmp(header.magic, kEntryMagic, sizeof(kEntryMagic)) == 0;
    ok = ok && header.format_version == kFormatVersion;
    ok = ok && header.header_bytes == sizeof(LiftCacheEntryHeader);
    if (ok) {
        LiftCacheEntryHeader checksummed = header;
        checksummed.header_checksum = 0;
        ok = LiftCacheChecksum(&checksummed, sizeof(checksummed)) == header.header_checksum;
    }
    // A length word past the ceiling is refused before anything is sized from it,
    // and the file has to hold the header, exactly that many payload bytes and a
    // report section whose length and checksum are stated in the header: a
    // truncated file and a file with anything appended are both refused.
    ok = ok && header.payload_bytes <= kMaxEntryBytes;
    ok = ok && header.report_bytes <= kMaxEntryBytes;
    if (ok) {
        std::error_code ec;
        const auto file_bytes = std::filesystem::file_size(path, ec);
        const uint64_t expected_bytes =
            static_cast<uint64_t>(sizeof(LiftCacheEntryHeader)) + header.payload_bytes +
            header.report_bytes;
        ok = !ec && static_cast<uint64_t>(file_bytes) == expected_bytes;
    }
    if (!ok) {
        std::fclose(file);
        return false;
    }
    LiftKey key;
    key.code_digest = header.code_digest;
    key.options_digest = header.options_digest;
    key.contract_digest = header.contract_digest;
    key.translator_digest = header.translator_digest;
    key.combined = header.key;
    // The key is repeated in the entry, so a file that was written for another
    // lift is refused even when it is intact.
    ok = key.combined == CombineLiftKey(key.code_digest, key.options_digest, key.contract_digest,
                                       key.translator_digest);
    ok = ok && (expected == nullptr || key == *expected);
    if (!ok) {
        std::fclose(file);
        return false;
    }
    std::vector<uint8_t> payload(static_cast<size_t>(header.payload_bytes));
    const size_t got = payload.empty() ? 0 : std::fread(payload.data(), 1, payload.size(), file);
    if (got != payload.size()) {
        std::fclose(file);
        return false;
    }
    std::vector<uint8_t> report_section(static_cast<size_t>(header.report_bytes));
    const size_t report_got =
        report_section.empty() ? 0 : std::fread(report_section.data(), 1, report_section.size(), file);
    std::fclose(file);
    if (report_got != report_section.size()) return false;
    if (LiftCacheChecksum(payload.data(), payload.size()) != header.payload_checksum) return false;
    if (header.report_bytes != 0 &&
        LiftCacheChecksum(report_section.data(), report_section.size()) != header.report_checksum)
        return false;
    // A payload that is not a DXBC container is not a module this translator
    // wrote, whatever its checksums say.
    if (payload.size() < 32u || std::memcmp(payload.data(), "DXBC", 4) != 0) return false;
    // A report section that fails to deserialize is a tampered entry: it is
    // refused and the entry is rebuilt on the next lift, whether or not the
    // caller asked for the report.
    if (header.report_bytes != 0) {
        LiftReport restored{};
        if (!DeserializeLiftReport(report_section.data(), report_section.size(), restored)) return false;
        if (out_report != nullptr) *out_report = std::move(restored);
    } else if (out_report != nullptr) {
        *out_report = LiftReport{};
    }
    if (out_key) *out_key = key;
    out_dxbc = std::move(payload);
    return true;
}

bool LiftCache::WriteEntry(const LiftKey& key, const std::vector<uint8_t>& dxbc,
                           const LiftReport* report) {
    std::string directory;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (directory_.empty()) return false;
        directory = directory_;
    }
    if (dxbc.empty() || dxbc.size() > kMaxEntryBytes) return false;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (!std::filesystem::is_directory(directory, ec)) return false;

    std::vector<uint8_t> report_section;
    if (report != nullptr) {
        if (!SerializeLiftReport(*report, report_section)) return false;
    }

    LiftCacheEntryHeader header{};
    std::memcpy(header.magic, kEntryMagic, sizeof(kEntryMagic));
    header.format_version = kFormatVersion;
    header.header_bytes = static_cast<uint32_t>(sizeof(LiftCacheEntryHeader));
    header.key = key.combined;
    header.code_digest = key.code_digest;
    header.options_digest = key.options_digest;
    header.contract_digest = key.contract_digest;
    header.translator_digest = key.translator_digest;
    header.payload_bytes = static_cast<uint64_t>(dxbc.size());
    header.payload_checksum = LiftCacheChecksum(dxbc.data(), dxbc.size());
    header.report_bytes = static_cast<uint64_t>(report_section.size());
    header.report_checksum = report_section.empty()
                                 ? 0
                                 : LiftCacheChecksum(report_section.data(), report_section.size());
    header.header_checksum = 0;
    header.header_checksum = LiftCacheChecksum(&header, sizeof(header));

    const std::filesystem::path final_path = std::filesystem::path(directory) /
                                             EntryFileName(key.combined);
    const std::string temp_path =
        final_path.string() + ".tmp" +
        std::to_string(g_entry_temp_counter.fetch_add(1, std::memory_order_relaxed));
    if (!WriteWholeFile(temp_path, &header, sizeof(header), dxbc.data(), dxbc.size())) {
        std::filesystem::remove(temp_path, ec);
        return false;
    }
    if (!report_section.empty()) {
        std::FILE* file = std::fopen(temp_path.c_str(), "ab");
        if (!file) {
            std::filesystem::remove(temp_path, ec);
            return false;
        }
        bool ok =
            std::fwrite(report_section.data(), 1, report_section.size(), file) ==
            report_section.size();
        if (std::fflush(file) != 0 || std::fclose(file) != 0) ok = false;
        if (!ok) {
            std::filesystem::remove(temp_path, ec);
            return false;
        }
    }
    if (!ReplaceFileAtomically(temp_path, final_path.string())) {
        std::filesystem::remove(temp_path, ec);
        return false;
    }
    return true;
}

bool LiftCache::Lookup(const LiftKey& key, std::vector<uint8_t>& out_dxbc,
                       LiftReport* out_report) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A cache detached by device teardown answers nothing, and a key of another
    // translator identity is not this cache's entry. Both are plain misses.
    if (detached_) return false;
    if (key.translator_digest != identity_.digest) return false;
    if (TakeMemoryEntryLocked(key.combined, out_dxbc)) {
        ++stats_.hits;
        if (out_report != nullptr) {
            const auto report_it = memory_reports_.find(key.combined);
            *out_report = report_it == memory_reports_.end()
                                ? LiftReport{}
                                : report_it->second;
        }
        return true;
    }
    if (directory_.empty()) return false;
    const std::filesystem::path path = std::filesystem::path(directory_) /
                                       EntryFileName(key.combined);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return false;
    std::vector<uint8_t> payload;
    LiftKey read_key;
    LiftReport report{};
    if (!ReadEntry(path.string(), &key, &read_key, payload, &report)) {
        // A file that is there but does not validate is deleted, not believed: the
        // next lift of the same program writes a good one in its place.
        ++stats_.corrupt_rejections;
        std::filesystem::remove(path, ec);
        return false;
    }
    const bool kept = StoreMemoryEntryLocked(key.combined, payload);
    if (kept) {
        memory_reports_[key.combined] = std::move(report);
        if (out_report != nullptr) *out_report = memory_reports_[key.combined];
    } else {
        memory_reports_.erase(key.combined);
        if (out_report != nullptr) *out_report = std::move(report);
    }
    out_dxbc = std::move(payload);
    ++stats_.disk_reloads;
    ++stats_.hits;
    return true;
}

Status LiftCache::Lift(const NativeProgram& program, const LiftOptions& options,
                       std::vector<uint8_t>& out_dxbc, uint64_t contract_digest,
                       LiftReport* report, bool* out_hit) {
    if (out_hit != nullptr) *out_hit = false;
    // Issue #403: a failed translation leaves no stale module or report in a
    // caller that reuses its output across shaders on one worker.
    out_dxbc.clear();
    if (report != nullptr) *report = LiftReport{};
    {
        // Issue #585: a cache detached by device teardown accepts no lift.
        std::lock_guard<std::mutex> lock(mutex_);
        if (detached_) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "lift cache is detached after device teardown");
        }
    }
    const LiftKey key = MakeLiftKeyForIdentity(program, options, contract_digest, Identity());
    LiftReport cached{};
    if (Lookup(key, out_dxbc, &cached)) {
        // A cached module is the module a lift emits, so what it needs at run time
        // is read back out of it: an entry written before a report existed, or by
        // another build, still describes itself correctly.
        if (report != nullptr) *report = cached;
        if (out_hit != nullptr) *out_hit = true;
        return Status::Ok();
    }
    // Issue #565: one lift per key at a time. A caller that asks for a key
    // whose lift is already running waits for that lift and then answers from
    // the memory entry it stored, instead of lifting the same program beside
    // it. The preload on two pool workers reaches this with two states that
    // share one shader: a host whose wave range lets the lifted container
    // compile preloads both states, and both must share the one lift.
    std::shared_ptr<InFlightLift> mine;
    for (;;) {
        std::shared_ptr<InFlightLift> other;
        bool memory_hit = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (detached_) {
                return Status::Error(StatusCode::InvalidArgument,
                                     "lift cache is detached after device teardown");
            }
            // Issue #565: the memory-entry check and the in-flight registration
            // are one atomic step under mutex_. A caller whose outer Lookup
            // missed can be descheduled while a leader runs and stores the
            // entry; answering from memory here keeps it from becoming a
            // second leader for the same key.
            if (key.translator_digest == identity_.digest &&
                TakeMemoryEntryLocked(key.combined, out_dxbc)) {
                ++stats_.hits;
                memory_hit = true;
            }
            if (!memory_hit) {
                const auto it = in_flight_.find(key.combined);
                if (it != in_flight_.end()) {
                    other = it->second;
                } else {
                    mine = std::make_shared<InFlightLift>();
                    in_flight_.emplace(key.combined, mine);
                }
            }
        }
        if (memory_hit) {
            if (report != nullptr) {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto report_it = memory_reports_.find(key.combined);
                *report = report_it == memory_reports_.end()
                              ? ReportFromLiftedModule(out_dxbc)
                              : report_it->second;
            }
            return Status::Ok();
        }
        if (!other) break;
        {
            std::unique_lock<std::mutex> wait_lock(other->mutex);
            other->cv.wait(wait_lock, [&other]() { return other->done; });
        }
        // The lift this caller waited on finished: answer from the cache when
        // it stored an entry, or try again (the other lift failed, or a
        // teardown won and the loop's detached check answers it).
        if (Lookup(key, out_dxbc, report)) return Status::Ok();
    }
    // The leader wakes its waiters when it leaves, on every path.
    struct FinishInFlightOnExit {
        LiftCache* cache;
        uint64_t combined_key;
        std::shared_ptr<InFlightLift> mine;
        ~FinishInFlightOnExit() {
            if (mine) cache->FinishInFlightLift(combined_key, mine);
        }
    } finish_guard{this, key.combined, mine};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.misses;
    }
    std::vector<uint8_t> lifted;
    // Issue #651: every entry carries the report section beside its payload, so
    // a caller that asked for no report still gets one stored and a later
    // lookup can restore it.
    LiftReport local_report{};
    LiftReport* const lift_report = report != nullptr ? report : &local_report;
    // Issue #530: a lift asked for the 32-lane host-wave emulation walks the
    // pairing cascade (`LiftRdna2ToDxilWithWaveFallback`), so a program the
    // emulation cannot place on 32-lane host waves still lifts on its own wave
    // instead of turning the host's default into a new refusal. The answer is
    // still a pure function of (program, options) and is stored under the key
    // the requested options name.
    Status st = options.host_wave_size == 32u
                    ? LiftRdna2ToDxilWithWaveFallback(program, lifted, options, lift_report)
                    : LiftRdna2ToDxil(program, lifted, options, lift_report);
    if (!st.ok()) {
        out_dxbc.clear();
        return st;
    }
    bool stored = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A device teardown that landed while the lift ran wins: the entry is
        // not kept in memory and not written to disk, so it cannot outlive the
        // device that asked for it. A translator reload that landed the same way
        // also wins: an entry keyed under an identity the cache no longer holds
        // would be an uncounted stale entry, so it is not stored either.
        if (!detached_ && key.translator_digest == identity_.digest) {
            if (StoreMemoryEntryLocked(key.combined, lifted)) {
                memory_reports_[key.combined] = *lift_report;
            } else {
                memory_reports_.erase(key.combined);
            }
            stored = true;
        }
    }
    out_dxbc = std::move(lifted);
    // Issue #403: the lifted module is already in memory and in the caller's
    // output.  A disk write that fails, is locked or throws, and a book record
    // that cannot be written, are diagnostics rather than translation failures:
    // the bytecode stays usable and the next lookup is answered from memory.
    if (stored) {
        try {
            if (WriteEntry(key, out_dxbc, lift_report)) {
                std::lock_guard<std::mutex> lock(mutex_);
                ++stats_.writes;
                // The entry is now on disk, so the cap may evict it (or an
                // older entry that could not be evicted while this write ran).
                EnforceMemoryCapLocked();
            }
            RecordLiftInBook(key, static_cast<uint64_t>(out_dxbc.size()));
        } catch (...) {
        }
    }
    return Status::Ok();
}

void LiftCache::FinishInFlightLift(uint64_t combined_key,
                                   const std::shared_ptr<InFlightLift>& mine) {
    std::shared_ptr<InFlightLift> done;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = in_flight_.find(combined_key);
        if (it != in_flight_.end() && it->second == mine) {
            done = it->second;
            in_flight_.erase(it);
        }
    }
    if (done) {
        std::lock_guard<std::mutex> lock(done->mutex);
        done->done = true;
        done->cv.notify_all();
    }
}
uint32_t LiftCache::WarmUpFromDisk() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (detached_) return 0;
    if (directory_.empty()) return 0;
    std::error_code ec;
    if (!std::filesystem::is_directory(directory_, ec)) return 0;
    uint32_t loaded = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, ec)) {
        if (ec) break;
        // A per-entry error code: one failed stat or delete must not end the
        // warm-up with the rest of the directory unread.
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) continue;
        const std::string name = entry.path().filename().string();
        if (!HasEntrySuffix(name)) continue;
        LiftKey key;
        std::vector<uint8_t> payload;
        LiftReport report{};
        if (!ReadEntry(entry.path().string(), nullptr, &key, payload, &report)) {
            ++stats_.corrupt_rejections;
            std::error_code remove_ec;
            std::filesystem::remove(entry.path(), remove_ec);
            continue;
        }
        // Issue #585: an entry of another translator identity is retired, not
        // served: delete it and count it, and keep sweeping the directory.
        if (key.translator_digest != identity_.digest) {
            std::error_code remove_ec;
            std::filesystem::remove(entry.path(), remove_ec);
            ++stats_.retired_entries;
            ++stats_.retired_disk_entries;
            continue;
        }
        if (StoreMemoryEntryLocked(key.combined, payload)) {
            memory_reports_[key.combined] = std::move(report);
        } else {
            memory_reports_.erase(key.combined);
        }
        ++loaded;
    }
    return loaded;
}

uint32_t LiftCache::WarmUp(const std::vector<NativeProgram>& programs, const LiftOptions& options,
                           uint64_t contract_digest) {
    uint32_t cached = 0;
    for (const NativeProgram& program : programs) {
        std::vector<uint8_t> dxbc;
        if (Lift(program, options, dxbc, contract_digest).ok()) ++cached;
    }
    return cached;
}

LiftCacheStats LiftCache::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    LiftCacheStats stats = stats_;
    // The byte total lives beside the table it counts, so the report copies it
    // in rather than duplicating a counter every store and eviction must move.
    stats.memory_bytes = memory_bytes_;
    return stats;
}

size_t LiftCache::MemoryEntries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return memory_.size();
}
size_t LiftCache::MemoryReportEntries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return memory_reports_.size();
}
void LiftCache::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.retired_entries += memory_.size();
    ClearMemoryLocked();
}

uint64_t LiftCache::SweepStaleDiskEntriesLocked() {
    if (directory_.empty()) return 0;
    std::error_code ec;
    if (!std::filesystem::is_directory(directory_, ec)) return 0;
    uint64_t retired = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, ec)) {
        if (ec) break;
        // One error must not poison the rest of the sweep: every entry gets its
        // own error code for the stat and the delete.
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) continue;
        const std::string name = entry.path().filename().string();
        if (!HasEntrySuffix(name)) continue;
        // Read just the fixed header. Only an entry whose header validates as
        // this format is judged on its identity; anything else is left for the
        // existing corrupt-entry path, and a foreign file is never opened.
        std::FILE* file = std::fopen(entry.path().string().c_str(), "rb");
        if (!file) continue;
        LiftCacheEntryHeader header{};
        const size_t got = std::fread(&header, 1, sizeof(header), file);
        std::fclose(file);
        if (got != sizeof(header)) continue;
        if (std::memcmp(header.magic, kEntryMagic, sizeof(kEntryMagic)) != 0) continue;
        if (header.format_version != kFormatVersion) continue;
        if (header.header_bytes != sizeof(LiftCacheEntryHeader)) continue;
        LiftCacheEntryHeader checksummed = header;
        checksummed.header_checksum = 0;
        if (LiftCacheChecksum(&checksummed, sizeof(checksummed)) != header.header_checksum) {
            continue;
        }
        if (header.translator_digest == identity_.digest) continue;
        std::error_code remove_ec;
        std::filesystem::remove(entry.path(), remove_ec);
        if (!remove_ec) ++retired;
    }
    return retired;
}

uint64_t LiftCache::ReloadTranslator(const gpu::TranslatorIdentity& identity) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (identity == identity_) return 0;
    uint64_t retired = memory_.size();
    ClearMemoryLocked();
    ++stats_.identity_retirements;
    stats_.retired_entries += retired;
    identity_ = identity;
    const uint64_t disk = SweepStaleDiskEntriesLocked();
    stats_.retired_entries += disk;
    stats_.retired_disk_entries += disk;
    return retired + disk;
}

uint64_t LiftCache::RetireStaleDiskEntries() {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t disk = SweepStaleDiskEntriesLocked();
    stats_.retired_entries += disk;
    stats_.retired_disk_entries += disk;
    return disk;
}

bool LiftCache::BindDevice(uint64_t device_token) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!device_.Bind(device_token)) return false;
    detached_ = false;
    return true;
}

void LiftCache::RetireForDeviceTeardown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (detached_ && !device_.bound()) return;
    stats_.retired_entries += memory_.size();
    ClearMemoryLocked();
    ++stats_.device_teardowns;
    device_.ForceRelease();
    detached_ = true;
}

bool LiftCache::IsDetached() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return detached_;
}

bool LiftCache::HasBoundDevice() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_.bound();
}

uint64_t LiftCache::BoundDeviceToken() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_.token();
}

}  // namespace blackwall::rdna2
