// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_spirv.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "blackwall/gpu/rdna2_cfg.h"

namespace blackwall::rdna2 {

namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;
constexpr uint32_t kSpirvVersion15 = 0x00010500u;

// SPIR-V opcodes used by the emitter.
constexpr uint32_t OpName = 5;
constexpr uint32_t OpExtension = 10;
constexpr uint32_t OpMemoryModel = 14;
constexpr uint32_t OpEntryPoint = 15;
constexpr uint32_t OpExecutionMode = 16;
constexpr uint32_t OpCapability = 17;
constexpr uint32_t OpTypeVoid = 19;
constexpr uint32_t OpTypeBool = 20;
constexpr uint32_t OpTypeInt = 21;
constexpr uint32_t OpTypeFloat = 22;
constexpr uint32_t OpTypeVector = 23;
constexpr uint32_t OpTypeImage = 25;
constexpr uint32_t OpTypeSampler = 26;
constexpr uint32_t OpTypeSampledImage = 27;
constexpr uint32_t OpTypeArray = 28;
constexpr uint32_t OpTypeRuntimeArray = 29;
constexpr uint32_t OpTypeStruct = 30;
constexpr uint32_t OpTypePointer = 32;
constexpr uint32_t OpTypeFunction = 33;
constexpr uint32_t OpConstantTrue = 41;
constexpr uint32_t OpConstantFalse = 42;
constexpr uint32_t OpConstant = 43;
constexpr uint32_t OpFunction = 54;
constexpr uint32_t OpFunctionEnd = 56;
constexpr uint32_t OpVariable = 59;
constexpr uint32_t OpLoad = 61;
constexpr uint32_t OpStore = 62;
constexpr uint32_t OpAccessChain = 65;
constexpr uint32_t OpDecorate = 71;
constexpr uint32_t OpMemberDecorate = 72;
constexpr uint32_t OpImageTexelPointer = 60;
constexpr uint32_t OpCompositeConstruct = 80;
constexpr uint32_t OpCompositeExtract = 81;
constexpr uint32_t OpCopyObject = 83;
constexpr uint32_t OpSampledImage = 86;
constexpr uint32_t OpImageSampleImplicitLod = 87;
constexpr uint32_t OpImageFetch = 95;
constexpr uint32_t OpImageRead = 98;
constexpr uint32_t OpImageWrite = 99;
constexpr uint32_t OpConvertFToU = 109;
constexpr uint32_t OpConvertFToS = 110;
constexpr uint32_t OpConvertSToF = 111;
constexpr uint32_t OpConvertUToF = 112;
constexpr uint32_t OpBitcast = 124;
constexpr uint32_t OpIAdd = 128;
constexpr uint32_t OpFAdd = 129;
constexpr uint32_t OpISub = 130;
constexpr uint32_t OpFSub = 131;
constexpr uint32_t OpIMul = 132;
constexpr uint32_t OpFMul = 133;
constexpr uint32_t OpLogicalNot = 168;
constexpr uint32_t OpSelect = 169;
constexpr uint32_t OpIEqual = 170;
constexpr uint32_t OpINotEqual = 171;
constexpr uint32_t OpUGreaterThan = 172;
constexpr uint32_t OpSGreaterThan = 173;
constexpr uint32_t OpUGreaterThanEqual = 174;
constexpr uint32_t OpSGreaterThanEqual = 175;
constexpr uint32_t OpULessThan = 176;
constexpr uint32_t OpSLessThan = 177;
constexpr uint32_t OpULessThanEqual = 178;
constexpr uint32_t OpSLessThanEqual = 179;
constexpr uint32_t OpFOrdEqual = 180;
constexpr uint32_t OpFOrdNotEqual = 182;
constexpr uint32_t OpFOrdLessThan = 184;
constexpr uint32_t OpFOrdGreaterThan = 186;
constexpr uint32_t OpFOrdLessThanEqual = 188;
constexpr uint32_t OpFOrdGreaterThanEqual = 190;
constexpr uint32_t OpShiftRightLogical = 194;
constexpr uint32_t OpShiftRightArithmetic = 195;
constexpr uint32_t OpShiftLeftLogical = 196;
constexpr uint32_t OpBitwiseOr = 197;
constexpr uint32_t OpBitwiseXor = 198;
constexpr uint32_t OpBitwiseAnd = 199;
constexpr uint32_t OpNot = 200;
constexpr uint32_t OpLoopMerge = 246;
constexpr uint32_t OpSelectionMerge = 247;
constexpr uint32_t OpLabel = 248;
constexpr uint32_t OpBranch = 249;
constexpr uint32_t OpBranchConditional = 250;
constexpr uint32_t OpReturn = 253;
constexpr uint32_t OpControlBarrier = 224;
constexpr uint32_t OpMemoryBarrier = 225;
constexpr uint32_t OpAtomicExchange = 229;
constexpr uint32_t OpAtomicCompareExchange = 230;
constexpr uint32_t OpAtomicIAdd = 234;
constexpr uint32_t OpAtomicISub = 235;
constexpr uint32_t OpAtomicSMin = 236;
constexpr uint32_t OpAtomicUMin = 237;
constexpr uint32_t OpAtomicSMax = 238;
constexpr uint32_t OpAtomicUMax = 239;
constexpr uint32_t OpAtomicAnd = 240;
constexpr uint32_t OpAtomicOr = 241;
constexpr uint32_t OpAtomicXor = 242;
constexpr uint32_t OpTypeAccelerationStructureKHR = 5341;
constexpr uint32_t OpTypeRayQueryKHR = 4472;
constexpr uint32_t OpRayQueryInitializeKHR = 4473;
constexpr uint32_t OpRayQueryProceedKHR = 4477;
constexpr uint32_t OpRayQueryGetIntersectionTypeKHR = 4479;
constexpr uint32_t OpGroupNonUniformBallot = 339;
constexpr uint32_t OpPhi = 245;
constexpr uint32_t OpGroupNonUniformShuffle = 345;

constexpr uint32_t CapShader = 1;
constexpr uint32_t CapGeometry = 2;
constexpr uint32_t CapTessellation = 3;
constexpr uint32_t CapFloat16 = 9;
constexpr uint32_t CapGroupNonUniformBallot = 64;
constexpr uint32_t CapGroupNonUniformShuffle = 65;
constexpr uint32_t CapRayQueryKHR = 4472;
constexpr uint32_t CapMeshShadingEXT = 5283;

constexpr uint32_t DecBlock = 2;
constexpr uint32_t DecArrayStride = 6;
constexpr uint32_t DecBuiltIn = 11;
constexpr uint32_t DecBinding = 33;
constexpr uint32_t DecDescriptorSet = 34;
constexpr uint32_t DecOffset = 35;

constexpr uint32_t BuiltInGlobalInvocationId = 28;
constexpr uint32_t StorageClassUniformConstant = 0;
constexpr uint32_t StorageClassInput = 1;
constexpr uint32_t StorageClassWorkgroup = 4;
constexpr uint32_t StorageClassFunction = 7;
constexpr uint32_t StorageClassStorageBuffer = 12;

constexpr uint32_t ExecutionModelVertex = 0;
constexpr uint32_t ExecutionModelTessellationControl = 1;
constexpr uint32_t ExecutionModelTessellationEvaluation = 2;
constexpr uint32_t ExecutionModelGeometry = 3;
constexpr uint32_t ExecutionModelFragment = 4;
constexpr uint32_t ExecutionModelGLCompute = 5;
constexpr uint32_t ExecutionModelTaskEXT = 5364;
constexpr uint32_t ExecutionModelMeshEXT = 5365;
constexpr uint32_t ModeOriginUpperLeft = 7;
constexpr uint32_t ModeLocalSize = 17;
constexpr uint32_t ModeOutputVertices = 26;
constexpr uint32_t ModeOutputPrimitivesEXT = 5270;
constexpr uint32_t ModeDenormPreserve = 4459;
constexpr uint32_t ModeDenormFlushToZero = 4460;
constexpr uint32_t ModeSignedZeroInfNanPreserve = 4462;
constexpr uint32_t ModeRoundingModeRTZ = 4464;

constexpr uint32_t ScopeWorkgroup = 2;
constexpr uint32_t ScopeDevice = 1;
constexpr uint32_t MemorySemanticsAcquireRelease = 2;
constexpr uint32_t MemorySemanticsWorkgroupMemory = 256;

enum class SpvType : uint8_t { kInt32, kFloat32, kBool };

struct SpvValue {
    uint32_t id = 0;
    SpvType type = SpvType::kInt32;
};

void EmitWords(std::vector<uint32_t>& out, uint32_t opcode,
               std::initializer_list<uint32_t> operands) {
    out.push_back((static_cast<uint32_t>(operands.size() + 1u) << 16u) | opcode);
    out.insert(out.end(), operands.begin(), operands.end());
}

void EmitWords(std::vector<uint32_t>& out, uint32_t opcode,
               const std::vector<uint32_t>& operands) {
    out.push_back((static_cast<uint32_t>(operands.size() + 1u) << 16u) | opcode);
    out.insert(out.end(), operands.begin(), operands.end());
}

void AppendString(std::vector<uint32_t>& out, std::string_view text) {
    size_t cursor = 0;
    while (cursor < text.size()) {
        const size_t count = std::min<size_t>(4u, text.size() - cursor);
        uint32_t word = 0;
        for (size_t i = 0; i < count; ++i) {
            word |= static_cast<uint32_t>(static_cast<uint8_t>(text[cursor + i]))
                    << (8u * i);
        }
        out.push_back(word);
        cursor += count;
    }
    if (text.size() % 4u == 0u) out.push_back(0u);
}

uint32_t FloatBits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

bool StartsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool Contains(std::string_view text, std::string_view needle) {
    return text.find(needle) != std::string_view::npos;
}

bool IsBranchName(std::string_view name) {
    return name == "s_branch" || StartsWith(name, "s_cbranch_");
}

bool IsStopName(std::string_view name) {
    return name == "s_endpgm" || name == "s_endpgm_saved" ||
           name == "s_endpgm_ordered_ps_done" || name == "s_code_end";
}

struct SpirvWriter {
    uint32_t next_id = 1;
    std::vector<uint32_t> capabilities;
    std::vector<std::string> extension_names;
    std::vector<uint32_t> entry_points;
    std::vector<uint32_t> execution_modes;
    std::vector<uint32_t> debug;
    std::vector<uint32_t> annotations;
    std::vector<uint32_t> globals;
    std::vector<uint32_t> code;

    uint32_t NewId() { return next_id++; }

    void AddCapability(uint32_t capability) {
        if (std::find(capabilities.begin(), capabilities.end(), capability) ==
            capabilities.end()) {
            capabilities.push_back(capability);
        }
    }
    void AddExtension(std::string_view name) {
        if (std::find(extension_names.begin(), extension_names.end(),
                      std::string(name)) == extension_names.end()) {
            extension_names.emplace_back(name);
        }
    }
    void Name(uint32_t id, std::string_view text) {
        std::vector<uint32_t> ops{id};
        AppendString(ops, text);
        EmitWords(debug, OpName, ops);
    }
    void EntryPoint(uint32_t model, uint32_t id, std::string_view name,
                    const std::vector<uint32_t>& interfaces) {
        std::vector<uint32_t> ops{model, id};
        AppendString(ops, name);
        ops.insert(ops.end(), interfaces.begin(), interfaces.end());
        EmitWords(entry_points, OpEntryPoint, ops);
    }
    std::vector<uint32_t> Assemble() const {
        std::vector<uint32_t> out;
        out.reserve(5u + capabilities.size() * 2u + entry_points.size() +
                    execution_modes.size() + debug.size() + annotations.size() +
                    globals.size() + code.size() + 3u);
        out.push_back(kSpirvMagic);
        out.push_back(kSpirvVersion15);
        out.push_back(0u);
        out.push_back(next_id);
        out.push_back(0u);
        for (uint32_t capability : capabilities) {
            EmitWords(out, OpCapability, {capability});
        }
        for (const std::string& extension_name : extension_names) {
            std::vector<uint32_t> ops;
            AppendString(ops, extension_name);
            EmitWords(out, OpExtension, ops);
        }
        EmitWords(out, OpMemoryModel, {0u, 1u});
        out.insert(out.end(), entry_points.begin(), entry_points.end());
        out.insert(out.end(), execution_modes.begin(), execution_modes.end());
        out.insert(out.end(), debug.begin(), debug.end());
        out.insert(out.end(), annotations.begin(), annotations.end());
        out.insert(out.end(), globals.begin(), globals.end());
        out.insert(out.end(), code.begin(), code.end());
        return out;
    }
};

class Emitter {
public:
    Emitter(const IrProgram& program, const SpirvEmitOptions& options)
        : program_(program), options_(options) {}

    Status Build(std::vector<uint32_t>& out) {
        if (program_.blocks.empty()) {
            return Status::Error(StatusCode::ShaderError, "SPIR-V: empty IR program");
        }
        if (options_.stage == SpirvStage::kCompute &&
            (options_.local_size_x == 0u || options_.local_size_y == 0u ||
             options_.local_size_z == 0u)) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "SPIR-V: compute local sizes must be non-zero");
        }
        if (options_.storage_io.enabled && options_.stage != SpirvStage::kCompute) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "SPIR-V: storage I/O is compute-only");
        }
        Status st = AnalyzeControlFlow(program_, flow_);
        if (!st.ok()) return st;
        PrepareResourceNeeds();
        if (options_.ray_query && needs_ray_query_) {
            std::vector<RtTraversalSite> sites;
            if (DeriveRtTraversalSites(program_, flow_, sites).ok()) {
                for (const RtTraversalSite& site : sites) {
                    if (site.intersect_block >= program_.blocks.size()) continue;
                    const IrBlock& block = program_.blocks[site.intersect_block];
                    if (site.intersect_inst >= block.insts.size()) continue;
                    rt_sites_[&block.insts[site.intersect_inst]] = site;
                }
            }
        }
        st = PrepareValues();
        if (!st.ok()) return st;
        PrepareTypesAndIo();
        PlanPhiConversions();
        st = EmitFunction();
        if (!st.ok()) return st;
        out = writer_.Assemble();
        return Status::Ok();
    }

private:
    void AddCapability(uint32_t capability) { writer_.AddCapability(capability); }
    uint32_t TypeId(SpvType type) const {
        switch (type) {
            case SpvType::kInt32: return uint_type_;
            case SpvType::kFloat32: return float_type_;
            case SpvType::kBool: return bool_type_;
        }
        return uint_type_;
    }
    uint32_t ConstUint(uint32_t value) {
        auto it = int_constants_.find(value);
        if (it != int_constants_.end()) return it->second;
        const uint32_t id = writer_.NewId();
        EmitWords(writer_.globals, OpConstant, {uint_type_, id, value});
        int_constants_.emplace(value, id);
        return id;
    }
    uint32_t ConstFloat(float value) { return ConstFloatBits(FloatBits(value)); }
    uint32_t ConstFloatBits(uint32_t bits) {
        auto it = float_constants_.find(bits);
        if (it != float_constants_.end()) return it->second;
        const uint32_t id = writer_.NewId();
        EmitWords(writer_.globals, OpConstant, {float_type_, id, bits});
        float_constants_.emplace(bits, id);
        return id;
    }
    uint32_t ConstBool(bool value) {
        if (value) {
            if (true_constant_ == 0u) {
                true_constant_ = writer_.NewId();
                EmitWords(writer_.globals, OpConstantTrue,
                          {bool_type_, true_constant_});
            }
            return true_constant_;
        }
        if (false_constant_ == 0u) {
            false_constant_ = writer_.NewId();
            EmitWords(writer_.globals, OpConstantFalse,
                      {bool_type_, false_constant_});
        }
        return false_constant_;
    }
    uint32_t ZeroOf(SpvType type) {
        if (type == SpvType::kBool) return ConstBool(false);
        if (type == SpvType::kFloat32) return ConstFloatBits(0u);
        return ConstUint(0u);
    }

    void PrepareResourceNeeds() {
        for (const IrBlock& block : program_.blocks) {
            for (const IrInst& inst : block.insts) {
                const std::string_view name =
                    inst.machine.name ? std::string_view(inst.machine.name)
                                      : std::string_view{};
                if (StartsWith(name, "ds_") && name != "ds_nop" &&
                    name != "ds_gws_barrier") {
                    needs_lds_ = true;
                }
                if (StartsWith(name, "buffer_")) needs_buffer_ = true;
                if (StartsWith(name, "image_")) {
                    if (StartsWith(name, "image_sample") ||
                        StartsWith(name, "image_gather")) {
                        needs_sampled_image_ = true;
                    } else if (name == "image_bvh_intersect_ray" ||
                               name == "image_bvh64_intersect_ray") {
                        if (options_.ray_query) needs_ray_query_ = true;
                    } else {
                        needs_storage_image_ = true;
                    }
                }
            }
        }
    }

    void DeclareLds() {
        const uint32_t length =
            ConstUint(std::max<uint32_t>(1u, options_.resources.lds_dwords));
        lds_array_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeArray,
                  {lds_array_type_, uint_type_, length});
        EmitWords(writer_.annotations, OpDecorate,
                  {lds_array_type_, DecArrayStride, 4u});
        ptr_lds_array_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypePointer,
                  {ptr_lds_array_, StorageClassWorkgroup, lds_array_type_});
        ptr_uint_workgroup_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypePointer,
                  {ptr_uint_workgroup_, StorageClassWorkgroup, uint_type_});
        lds_var_ = writer_.NewId();
        EmitWords(writer_.globals, OpVariable,
                  {ptr_lds_array_, lds_var_, StorageClassWorkgroup});
    }

    void DeclareBuffer() {
        const uint32_t runtime_array = writer_.NewId();
        EmitWords(writer_.globals, OpTypeRuntimeArray,
                  {runtime_array, uint_type_});
        EmitWords(writer_.annotations, OpDecorate,
                  {runtime_array, DecArrayStride, 4u});
        const uint32_t struct_type = writer_.NewId();
        EmitWords(writer_.globals, OpTypeStruct, {struct_type, runtime_array});
        EmitWords(writer_.annotations, OpMemberDecorate,
                  {struct_type, 0u, DecOffset, 0u});
        EmitWords(writer_.annotations, OpDecorate,
                  {struct_type, DecBlock});
        const uint32_t ptr_struct = writer_.NewId();
        EmitWords(writer_.globals, OpTypePointer,
                  {ptr_struct, StorageClassStorageBuffer, struct_type});
        ptr_uint_buffer_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypePointer,
                  {ptr_uint_buffer_, StorageClassStorageBuffer, uint_type_});
        buffer_var_ = writer_.NewId();
        EmitWords(writer_.globals, OpVariable,
                  {ptr_struct, buffer_var_, StorageClassStorageBuffer});
        EmitWords(writer_.annotations, OpDecorate,
                  {buffer_var_, DecDescriptorSet, options_.resources.descriptor_set});
        EmitWords(writer_.annotations, OpDecorate,
                  {buffer_var_, DecBinding, options_.resources.buffer_binding});
    }

    void DeclareImages() {
        vec2_int_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeVector,
                  {vec2_int_type_, uint_type_, 2u});
        vec2_float_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeVector,
                  {vec2_float_type_, float_type_, 2u});
        vec4_float_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeVector,
                  {vec4_float_type_, float_type_, 4u});
        if (needs_storage_image_) {
            image_type_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypeImage,
                      {image_type_, float_type_, 1u, 0u, 0u, 0u, 2u, 1u});
            ptr_image_storage_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypePointer,
                      {ptr_image_storage_, StorageClassUniformConstant, image_type_});
            ptr_uint_image_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypePointer,
                      {ptr_uint_image_, StorageClassUniformConstant, uint_type_});
            image_var_ = writer_.NewId();
            EmitWords(writer_.globals, OpVariable,
                      {ptr_image_storage_, image_var_, StorageClassUniformConstant});
            EmitWords(writer_.annotations, OpDecorate,
                      {image_var_, DecDescriptorSet, options_.resources.descriptor_set});
            EmitWords(writer_.annotations, OpDecorate,
                      {image_var_, DecBinding, options_.resources.image_binding});
        }
        if (needs_sampled_image_) {
            sampled_image_type_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypeImage,
                      {sampled_image_type_, float_type_, 1u, 0u, 0u, 0u, 1u, 0u});
            ptr_sampled_image_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypePointer,
                      {ptr_sampled_image_, StorageClassUniformConstant,
                       sampled_image_type_});
            sampled_image_var_ = writer_.NewId();
            EmitWords(writer_.globals, OpVariable,
                      {ptr_sampled_image_, sampled_image_var_,
                       StorageClassUniformConstant});
            EmitWords(writer_.annotations, OpDecorate,
                      {sampled_image_var_, DecDescriptorSet,
                       options_.resources.descriptor_set});
            EmitWords(writer_.annotations, OpDecorate,
                      {sampled_image_var_, DecBinding,
                       options_.resources.sampled_image_binding});
            sampler_type_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypeSampler, {sampler_type_});
            ptr_sampler_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypePointer,
                      {ptr_sampler_, StorageClassUniformConstant, sampler_type_});
            sampler_var_ = writer_.NewId();
            EmitWords(writer_.globals, OpVariable,
                      {ptr_sampler_, sampler_var_, StorageClassUniformConstant});
            EmitWords(writer_.annotations, OpDecorate,
                      {sampler_var_, DecDescriptorSet, options_.resources.descriptor_set});
            EmitWords(writer_.annotations, OpDecorate,
                      {sampler_var_, DecBinding, options_.resources.sampler_binding});
            combined_image_type_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypeSampledImage,
                      {combined_image_type_, sampled_image_type_});
        }
    }

    void DeclareRayQuery() {
        writer_.AddCapability(CapRayQueryKHR);
        writer_.AddExtension("SPV_KHR_ray_query");
        vec3_float_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeVector,
                  {vec3_float_type_, float_type_, 3u});
        accel_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeAccelerationStructureKHR, {accel_type_});
        ptr_accel_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypePointer,
                  {ptr_accel_, StorageClassUniformConstant, accel_type_});
        accel_var_ = writer_.NewId();
        EmitWords(writer_.globals, OpVariable,
                  {ptr_accel_, accel_var_, StorageClassUniformConstant});
        EmitWords(writer_.annotations, OpDecorate,
                  {accel_var_, DecDescriptorSet, options_.resources.descriptor_set});
        EmitWords(writer_.annotations, OpDecorate,
                  {accel_var_, DecBinding,
                   options_.resources.acceleration_structure_binding});
        ray_query_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeRayQueryKHR, {ray_query_type_});
        ptr_ray_query_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypePointer,
                  {ptr_ray_query_, StorageClassFunction, ray_query_type_});
    }

    void PrepareTypesAndIo() {
        writer_.AddCapability(CapShader);
        void_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeVoid, {void_type_});
        bool_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeBool, {bool_type_});
        uint_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeInt, {uint_type_, 32u, 0u});
        float_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeFloat, {float_type_, 32u});
        fn_type_ = writer_.NewId();
        EmitWords(writer_.globals, OpTypeFunction, {fn_type_, void_type_});

        bool needs_ballot_type = false;
        for (const IrBlock& block : program_.blocks) {
            for (const IrInst& inst : block.insts) {
                const std::string_view name =
                    inst.machine.name ? std::string_view(inst.machine.name)
                                      : std::string_view{};
                if (StartsWith(name, "v_cmpx_")) needs_ballot_type = true;
            }
        }
        if (needs_ballot_type) {
            vec4_uint_type_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypeVector,
                      {vec4_uint_type_, uint_type_, 4u});
        }

        if (needs_lds_) DeclareLds();
        if (needs_buffer_) DeclareBuffer();
        if (needs_storage_image_ || needs_sampled_image_) DeclareImages();
        if (needs_ray_query_) DeclareRayQuery();

        if (options_.storage_io.enabled) {
            vec3_uint_type_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypeVector,
                      {vec3_uint_type_, uint_type_, 3u});
            ptr_input_vec3_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypePointer,
                      {ptr_input_vec3_, StorageClassInput, vec3_uint_type_});
            gl_invocation_id_ = writer_.NewId();
            EmitWords(writer_.globals, OpVariable,
                      {ptr_input_vec3_, gl_invocation_id_, StorageClassInput});
            EmitWords(writer_.annotations, OpDecorate,
                      {gl_invocation_id_, DecBuiltIn, BuiltInGlobalInvocationId});

            const uint32_t runtime_array = writer_.NewId();
            EmitWords(writer_.globals, OpTypeRuntimeArray,
                      {runtime_array, uint_type_});
            EmitWords(writer_.annotations, OpDecorate,
                      {runtime_array, DecArrayStride, 4u});
            const uint32_t struct_type = writer_.NewId();
            EmitWords(writer_.globals, OpTypeStruct, {struct_type, runtime_array});
            EmitWords(writer_.annotations, OpMemberDecorate,
                      {struct_type, 0u, DecOffset, 0u});
            EmitWords(writer_.annotations, OpDecorate,
                      {struct_type, DecBlock});
            const uint32_t ptr_struct = writer_.NewId();
            EmitWords(writer_.globals, OpTypePointer,
                      {ptr_struct, StorageClassStorageBuffer, struct_type});
            ptr_uint_storage_ = writer_.NewId();
            EmitWords(writer_.globals, OpTypePointer,
                      {ptr_uint_storage_, StorageClassStorageBuffer, uint_type_});

            input_buffer_ = writer_.NewId();
            EmitWords(writer_.globals, OpVariable,
                      {ptr_struct, input_buffer_, StorageClassStorageBuffer});
            EmitWords(writer_.annotations, OpDecorate,
                      {input_buffer_, DecDescriptorSet, options_.storage_io.descriptor_set});
            EmitWords(writer_.annotations, OpDecorate,
                      {input_buffer_, DecBinding, options_.storage_io.input_binding});
            output_buffer_ = writer_.NewId();
            EmitWords(writer_.globals, OpVariable,
                      {ptr_struct, output_buffer_, StorageClassStorageBuffer});
            EmitWords(writer_.annotations, OpDecorate,
                      {output_buffer_, DecDescriptorSet, options_.storage_io.descriptor_set});
            EmitWords(writer_.annotations, OpDecorate,
                      {output_buffer_, DecBinding, options_.storage_io.output_binding});
        }
    }

    static SpvType ResultTypeFor(std::string_view name, size_t write_index) {
        if (StartsWith(name, "v_cmpx_")) return SpvType::kInt32;
        if (StartsWith(name, "v_cmp_") || StartsWith(name, "s_cmp"))
            return SpvType::kBool;
        if (write_index > 0u) return SpvType::kBool;
        if (StartsWith(name, "v_cvt_f32_")) return SpvType::kFloat32;
        if (StartsWith(name, "v_cvt_u32_") || StartsWith(name, "v_cvt_i32_"))
            return SpvType::kInt32;
        if (Contains(name, "_f32") && name != "v_cvt_f32_u32" &&
            name != "v_cvt_f32_i32") {
            return SpvType::kFloat32;
        }
        return SpvType::kInt32;
    }

    Status PrepareValues() {
        for (const auto& [reg, value] : program_.inputs) {
            (void)reg;
            if (value == kNoValue || values_.count(value) != 0u) continue;
            values_.emplace(value, SpvValue{writer_.NewId(), SpvType::kInt32});
        }
        // Phi results are seeded with an id so every later pass can look them
        // up, then given their real type from their incoming operands once all
        // inputs and instruction results carry a type.

        for (const IrBlock& block : program_.blocks) {
            for (const Phi& phi : block.phis) {
                if (phi.value == kNoValue || values_.count(phi.value) != 0u) continue;
                values_.emplace(phi.value, SpvValue{writer_.NewId(), SpvType::kInt32});
            }
            for (const IrInst& inst : block.insts) {
                const std::string_view name =
                    inst.machine.name ? std::string_view(inst.machine.name)
                                      : std::string_view{};
                for (size_t i = 0; i < inst.writes.size(); ++i) {
                    const Value value = inst.writes[i].second;
                    if (value == kNoValue || values_.count(value) != 0u) continue;
                    values_.emplace(value,
                                    SpvValue{writer_.NewId(),
                                             ResultTypeFor(name, i)});
                }
            }
        }
        for (size_t i = 0; i < program_.blocks.size(); ++i) {
            block_labels_.push_back(writer_.NewId());
        }
        emitted_.assign(program_.blocks.size(), false);
        InferPhiTypes();
        for (const LoopRegion& loop : flow_.loops) {
            if (loop.header != kNoBlock) header_loops_[loop.header] = &loop;
        }
        ComputePostdominators();
        return Status::Ok();
    }

    // Infers each phi's SpvType from the operands that feed it instead of
    // stamping every phi as a 32-bit integer.  A phi whose incoming operands
    // all agree keeps their type.  A phi that mixes float and integer bits (or
    // an otherwise ambiguous mix) takes the canonical integer type, and the
    // mismatched incoming operands are converted where they are produced.
    // Phis that name each other across a loop backedge resolve to a fixpoint.
    void InferPhiTypes() {
        std::unordered_set<Value> phi_values;
        std::vector<const Phi*> phis;
        for (const IrBlock& block : program_.blocks) {
            for (const Phi& phi : block.phis) {
                if (phi.value == kNoValue || values_.count(phi.value) == 0u) continue;
                if (!phi_values.insert(phi.value).second) continue;
                phis.push_back(&phi);
            }
        }
        std::unordered_map<Value, SpvType> resolved;
        auto known_type = [&](Value value, SpvType& out) -> bool {
            auto it = values_.find(value);
            if (it == values_.end()) return false;
            if (phi_values.count(value) != 0u) {
                auto phi_it = resolved.find(value);
                if (phi_it == resolved.end()) return false;
                out = phi_it->second;
                return true;
            }
            out = it->second.type;
            return true;
        };
        bool changed = true;
        while (changed) {
            changed = false;
            for (const Phi* phi : phis) {
                if (resolved.count(phi->value) != 0u) continue;
                bool have = false;
                bool mixed = false;
                SpvType first = SpvType::kInt32;
                for (const Value arg : phi->args) {
                    if (arg == kNoValue) continue;
                    SpvType type = SpvType::kInt32;
                    if (!known_type(arg, type)) continue;
                    if (!have) {
                        have = true;
                        first = type;
                    } else if (type != first) {
                        mixed = true;
                    }
                }
                if (!have) continue;
                resolved.emplace(phi->value, mixed ? SpvType::kInt32 : first);
                changed = true;
            }
        }
        for (const Phi* phi : phis) {
            auto it = values_.find(phi->value);
            if (it == values_.end()) continue;
            auto decoded = resolved.find(phi->value);
            it->second.type =
                decoded != resolved.end() ? decoded->second : SpvType::kInt32;
        }
    }

    // Plans the conversion each incoming phi operand needs and parks it in the
    // predecessor block that supplies the operand.  OpPhi instructions must be
    // contiguous at the start of their block, and an incoming value has to be
    // defined where the predecessor's terminator can see it (a loop backedge
    // does not dominate the header at all), so a conversion can never sit
    // beside the OpPhi that consumes it.
    void PlanPhiConversions() {
        phi_incoming_.assign(program_.blocks.size(),
                             std::vector<std::vector<uint32_t>>{});
        std::unordered_map<uint64_t, uint32_t> cache;
        for (size_t b = 0; b < program_.blocks.size(); ++b) {
            const IrBlock& block = program_.blocks[b];
            phi_incoming_[b].resize(block.phis.size());
            for (size_t p = 0; p < block.phis.size(); ++p) {
                const Phi& phi = block.phis[p];
                if (phi.value == kNoValue) continue;
                auto found = values_.find(phi.value);
                if (found == values_.end()) continue;
                const SpvType want = found->second.type;
                std::vector<uint32_t>& incoming = phi_incoming_[b][p];
                incoming.reserve(block.preds.size());
                for (size_t i = 0; i < block.preds.size(); ++i) {
                    const size_t pred = block.preds[i];
                    const Value arg = i < phi.args.size() ? phi.args[i] : kNoValue;
                    uint32_t id = 0u;
                    if (arg != kNoValue) {
                        auto it = values_.find(arg);
                        if (it != values_.end()) {
                            id = PlanCoercion(pred, it->second, want, cache);
                        }
                    }
                    incoming.push_back(id);
                }
            }
        }
    }

    // Returns the id an incoming phi operand has after conversion to `want`,
    // queueing the conversion instruction for the end of `pred`.  The cache is
    // keyed by predecessor as well as value so a conversion is only ever
    // referenced from the block that defines it.
    uint32_t PlanCoercion(size_t pred, SpvValue value, SpvType want,
                          std::unordered_map<uint64_t, uint32_t>& cache) {
        if (value.type == want) return value.id;
        if (pred >= program_.blocks.size()) return value.id;
        const uint64_t key = (static_cast<uint64_t>(pred) << 40u) |
                             (static_cast<uint64_t>(value.id) << 8u) |
                             static_cast<uint64_t>(static_cast<uint8_t>(want));
        auto cached = cache.find(key);
        if (cached != cache.end()) return cached->second;
        if (want == SpvType::kFloat32 && value.type == SpvType::kBool) {
            // A bool has no float bit pattern: widen to integer, then bitcast.
            const uint32_t widened =
                PlanCoercion(pred, value, SpvType::kInt32, cache);
            const uint32_t bits = PlanCoercion(
                pred, SpvValue{widened, SpvType::kInt32}, SpvType::kFloat32,
                cache);
            cache.emplace(key, bits);
            return bits;
        }
        const bool bitcast =
            (value.type == SpvType::kInt32 && want == SpvType::kFloat32) ||
            (value.type == SpvType::kFloat32 && want == SpvType::kInt32);
        const bool bool_to_int =
            value.type == SpvType::kBool && want == SpvType::kInt32;
        const bool int_to_bool =
            value.type == SpvType::kInt32 && want == SpvType::kBool;
        if (!bitcast && !bool_to_int && !int_to_bool) {
            // No conversion exists for this pair; keep the value as it stands.
            cache.emplace(key, value.id);
            return value.id;
        }
        std::vector<uint32_t> words;
        const uint32_t result = writer_.NewId();
        if (bitcast) {
            EmitWords(words, OpBitcast, {TypeId(want), result, value.id});
        } else if (bool_to_int) {
            EmitWords(words, OpSelect,
                      {uint_type_, result, value.id, ConstUint(1u),
                       ConstUint(0u)});
        } else {
            EmitWords(words, OpINotEqual,
                      {bool_type_, result, value.id, ConstUint(0u)});
        }
        pred_coercions_[pred].push_back(std::move(words));
        cache.emplace(key, result);
        return result;
    }

    void ComputePostdominators() {
        const size_t count = program_.blocks.size();
        const size_t exit_node = count;
        postdom_.assign(count + 1u, std::vector<uint8_t>(count + 1u, 0u));
        for (size_t b = 0; b < count; ++b) {
            for (size_t x = 0; x <= count; ++x) postdom_[b][x] = 1u;
        }
        postdom_[exit_node][exit_node] = 1u;
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t b = count; b-- > 0u;) {
                std::vector<size_t> successors;
                CollectSuccessors(program_.blocks[b], successors);
                std::vector<uint8_t> next(count + 1u, 1u);
                if (successors.empty()) {
                    next.assign(count + 1u, 0u);
                    next[exit_node] = 1u;
                } else {
                    for (size_t succ : successors) {
                        const size_t mapped = succ < count ? succ : exit_node;
                        for (size_t x = 0; x <= count; ++x) {
                            next[x] = static_cast<uint8_t>(
                                next[x] && postdom_[mapped][x]);
                        }
                    }
                }
                next[b] = 1u;
                if (next != postdom_[b]) {
                    postdom_[b] = next;
                    changed = true;
                }
            }
        }
    }

    static void CollectSuccessors(const IrBlock& block,
                                  std::vector<size_t>& out) {
        out.clear();
        switch (block.exit.kind) {
            case Exit::Kind::Jump:
                out.push_back(block.exit.taken);
                break;
            case Exit::Kind::Branch:
                out.push_back(block.exit.taken);
                out.push_back(block.exit.not_taken);
                break;
            case Exit::Kind::Indirect:
                out.insert(out.end(), block.exit.targets.begin(),
                           block.exit.targets.end());
                break;
            case Exit::Kind::End:
                break;
        }
    }

    size_t ImmediatePostdominator(size_t block) const {
        const size_t exit_node = program_.blocks.size();
        size_t best = exit_node;
        size_t best_weight = 0;
        for (size_t candidate = 0; candidate <= program_.blocks.size(); ++candidate) {
            if (candidate == block || postdom_[block][candidate] == 0u) continue;
            if (candidate == block) continue;
            if (candidate == exit_node) {
                if (best == exit_node) best = exit_node;
                continue;
            }
            size_t weight = 0;
            for (uint8_t bit : postdom_[candidate]) weight += bit;
            if (best == exit_node || weight > best_weight) {
                best = candidate;
                best_weight = weight;
            }
        }
        return best;
    }

    std::optional<SpvValue> WriteValue(const IrInst& inst, size_t index = 0u) const {
        if (index >= inst.writes.size()) return std::nullopt;
        const Value value = inst.writes[index].second;
        if (value == kNoValue) return std::nullopt;
        auto it = values_.find(value);
        if (it == values_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<SpvValue> ReadRegister(const IrInst& inst, Reg reg) const {
        for (const auto& [candidate, value] : inst.reads) {
            if (candidate != reg || value == kNoValue) continue;
            auto it = values_.find(value);
            if (it != values_.end()) return it->second;
        }
        return std::nullopt;
    }

    uint32_t Coerce(uint32_t id, SpvType have, SpvType want) {
        if (have == want) return id;
        if ((have == SpvType::kInt32 && want == SpvType::kFloat32) ||
            (have == SpvType::kFloat32 && want == SpvType::kInt32)) {
            const uint32_t result = writer_.NewId();
            EmitWords(writer_.code, OpBitcast,
                      {TypeId(want), result, id});
            return result;
        }
        if (have == SpvType::kBool && want == SpvType::kInt32) {
            const uint32_t result = writer_.NewId();
            EmitWords(writer_.code, OpSelect,
                      {uint_type_, result, id, ConstUint(1u), ConstUint(0u)});
            return result;
        }
        if (have == SpvType::kInt32 && want == SpvType::kBool) {
            const uint32_t result = writer_.NewId();
            EmitWords(writer_.code, OpINotEqual,
                      {bool_type_, result, id, ConstUint(0u)});
            return result;
        }
        return id;
    }

    SpvValue Coerce(SpvValue value, SpvType want) {
        value.id = Coerce(value.id, value.type, want);
        value.type = want;
        return value;
    }

    SpvValue ZeroOfValue(SpvType type) {
        return SpvValue{ZeroOf(type), type};
    }

    SpvValue ResolveOperand(const IrInst& inst, const Operand& operand,
                            SpvType want) {
        if (operand.kind == Operand::Kind::Literal) {
            if (want == SpvType::kFloat32) {
                return SpvValue{ConstFloatBits(operand.literal), want};
            }
            return SpvValue{ConstUint(operand.literal), want};
        }
        if (operand.kind == Operand::Kind::Const) {
            if (operand.code >= 128u && operand.code <= 192u) {
                const uint32_t value = operand.code - 128u;
                if (want == SpvType::kFloat32) {
                    return SpvValue{ConstFloat(static_cast<float>(value)), want};
                }
                return SpvValue{ConstUint(value), want};
            }
            if (operand.code >= 193u && operand.code <= 208u) {
                const int32_t value = -static_cast<int32_t>(operand.code - 192u);
                if (want == SpvType::kFloat32) {
                    return SpvValue{ConstFloat(static_cast<float>(value)), want};
                }
                return SpvValue{ConstUint(static_cast<uint32_t>(value)), want};
            }
            Reg reg = Reg::S(kOperandNull);
            if (operand.code == 251u) reg = Reg::S(kOperandVcc);
            else if (operand.code == 252u) reg = Reg::S(kOperandExec);
            else if (operand.code == 253u) reg = Reg::Scc();
            else if (operand.code == 254u) reg = Reg::S(kRegM0);
            else return ZeroOfValue(want);
            auto found = ReadRegister(inst, reg);
            if (!found.has_value()) return ZeroOfValue(want);
            return Coerce(*found, want);
        }
        if (operand.kind == Operand::Kind::Scalar) {
            if (operand.code == kOperandNull) return ZeroOfValue(want);
            auto found = ReadRegister(inst, Reg::S(operand.code));
            if (!found.has_value()) return ZeroOfValue(want);
            return Coerce(*found, want);
        }
        if (operand.kind == Operand::Kind::Vector) {
            auto found = ReadRegister(inst, Reg::V(operand.code));
            if (!found.has_value()) return ZeroOfValue(want);
            return Coerce(*found, want);
        }
        return ZeroOfValue(want);
    }

    static std::vector<Operand> Sources(const IrInst& inst) {
        if (const auto* valu = std::get_if<ValuFields>(&inst.fields)) {
            return valu->src;
        }
        if (const auto* sop = std::get_if<SopFields>(&inst.fields)) {
            return sop->src;
        }
        if (const auto* ds = std::get_if<DsFields>(&inst.fields)) {
            std::vector<Operand> out;
            if (ds->addr.has_value()) out.push_back(*ds->addr);
            for (const Operand& op : ds->data) out.push_back(op);
            return out;
        }
        return {};
    }

    std::optional<uint32_t> BranchCondition(const IrBlock& block) {
        if (block.insts.empty()) return std::nullopt;
        const IrInst& branch = block.insts.back();
        const std::string_view name =
            branch.machine.name ? std::string_view(branch.machine.name)
                                : std::string_view{};
        if (!StartsWith(name, "s_cbranch_")) return std::nullopt;
        bool invert = name == "s_cbranch_scc0" || name == "s_cbranch_vccz" ||
                      name == "s_cbranch_execz";
        Reg reg = Reg::Scc();
        if (name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") {
            reg = Reg::S(kOperandVcc);
        } else if (name == "s_cbranch_execz" || name == "s_cbranch_execnz") {
            reg = Reg::S(kOperandExec);
        }
        auto found = ReadRegister(branch, reg);
        if (!found.has_value()) {
            // The EXEC/VCC condition may be represented by the first read.
            for (const auto& [read_reg, value] : branch.reads) {
                (void)read_reg;
                if (value == kNoValue) continue;
                auto it = values_.find(value);
                if (it != values_.end()) {
                    found = it->second;
                    break;
                }
            }
        }
        if (!found.has_value()) return ConstBool(false);
        SpvValue cond = Coerce(*found, SpvType::kBool);
        if (invert) {
            const uint32_t result = writer_.NewId();
            EmitWords(writer_.code, OpLogicalNot,
                      {bool_type_, result, cond.id});
            return result;
        }
        return cond.id;
    }

    void EmitStoragePrologue() {
        const uint32_t loaded_vec = writer_.NewId();
        EmitWords(writer_.code, OpLoad,
                  {vec3_uint_type_, loaded_vec, gl_invocation_id_});
        gid_value_ = writer_.NewId();
        EmitWords(writer_.code, OpCompositeExtract,
                  {uint_type_, gid_value_, loaded_vec, 0u});
        const uint32_t zero = ConstUint(0u);
        const uint32_t ptr = writer_.NewId();
        EmitWords(writer_.code, OpAccessChain,
                  {ptr_uint_storage_, ptr, input_buffer_, zero, gid_value_});
        Value input_value = kNoValue;
        for (const auto& [reg, value] : program_.inputs) {
            if (reg == options_.storage_io.input_register && value != kNoValue) {
                input_value = value;
                break;
            }
        }
        if (input_value != kNoValue) {
            auto it = values_.find(input_value);
            if (it != values_.end()) {
                EmitWords(writer_.code, OpLoad, {uint_type_, it->second.id, ptr});
                return;
            }
        }
        const uint32_t ignored = writer_.NewId();
        EmitWords(writer_.code, OpLoad, {uint_type_, ignored, ptr});
    }

    Value FindOutputValue() const {
        Value last = kNoValue;
        for (size_t b : flow_.order) {
            if (b >= program_.blocks.size()) continue;
            const IrBlock& block = program_.blocks[b];
            for (const Phi& phi : block.phis) {
                if (phi.reg == options_.storage_io.output_register) last = phi.value;
            }
            for (const IrInst& inst : block.insts) {
                for (const auto& [reg, value] : inst.writes) {
                    if (reg == options_.storage_io.output_register &&
                        value != kNoValue) {
                        last = value;
                    }
                }
            }
        }
        if (last != kNoValue) return last;
        for (const auto& [reg, value] : program_.inputs) {
            if (reg == options_.storage_io.output_register && value != kNoValue) {
                return value;
            }
        }
        return kNoValue;
    }

    void EmitStorageEpilogue() {
        if (gid_value_ == 0u || output_buffer_ == 0u) return;
        uint32_t value_id = ZeroOf(SpvType::kInt32);
        const Value output = FindOutputValue();
        if (output != kNoValue) {
            auto it = values_.find(output);
            if (it != values_.end()) {
                SpvValue coerced = Coerce(it->second, SpvType::kInt32);
                value_id = coerced.id;
            }
        }
        const uint32_t zero = ConstUint(0u);
        const uint32_t ptr = writer_.NewId();
        EmitWords(writer_.code, OpAccessChain,
                  {ptr_uint_storage_, ptr, output_buffer_, zero, gid_value_});
        EmitWords(writer_.code, OpStore, {ptr, value_id});
    }

    struct CompareSpec {
        uint32_t opcode = 0;
        bool float_operands = false;
    };

    std::optional<CompareSpec> CompareOf(std::string_view name) const {
        const bool is_float = Contains(name, "_f32");
        const bool is_unsigned = Contains(name, "_u32");
        CompareSpec spec{};
        spec.float_operands = is_float;
        if (Contains(name, "_eq_")) {
            spec.opcode = is_float ? OpFOrdEqual
                                   : OpIEqual;
        } else if (Contains(name, "_ne_") || Contains(name, "_neq_") ||
                   Contains(name, "_lg_")) {
            spec.opcode = is_float ? OpFOrdNotEqual
                                   : OpINotEqual;
        } else if (Contains(name, "_lt_") || Contains(name, "_nge_")) {
            spec.opcode = is_float ? OpFOrdLessThan
                                   : (is_unsigned ? OpULessThan : OpSLessThan);
        } else if (Contains(name, "_le_") || Contains(name, "_ngt_")) {
            spec.opcode = is_float ? OpFOrdLessThanEqual
                                   : (is_unsigned ? OpULessThanEqual
                                                  : OpSLessThanEqual);
        } else if (Contains(name, "_gt_") || Contains(name, "_nle_")) {
            spec.opcode = is_float ? OpFOrdGreaterThan
                                   : (is_unsigned ? OpUGreaterThan
                                                  : OpSGreaterThan);
        } else if (Contains(name, "_ge_") || Contains(name, "_nlt_")) {
            spec.opcode = is_float ? OpFOrdGreaterThanEqual
                                   : (is_unsigned ? OpUGreaterThanEqual
                                                  : OpSGreaterThanEqual);
        } else {
            return std::nullopt;
        }
        return spec;
    }

    uint32_t ByteWordIndex(SpvValue address, uint32_t byte_offset) {
        uint32_t byte = address.id;
        if (byte_offset != 0u) {
            byte = writer_.NewId();
            EmitWords(writer_.code, OpIAdd,
                      {uint_type_, byte, address.id, ConstUint(byte_offset)});
        }
        const uint32_t index = writer_.NewId();
        EmitWords(writer_.code, OpShiftRightLogical,
                  {uint_type_, index, byte, ConstUint(2u)});
        return index;
    }

    uint32_t AddWordOffset(uint32_t index, uint32_t delta) {
        if (delta == 0u) return index;
        const uint32_t shifted = writer_.NewId();
        EmitWords(writer_.code, OpIAdd,
                  {uint_type_, shifted, index, ConstUint(delta)});
        return shifted;
    }

    uint32_t LdsPointer(uint32_t word_index) {
        const uint32_t ptr = writer_.NewId();
        EmitWords(writer_.code, OpAccessChain,
                  {ptr_uint_workgroup_, ptr, lds_var_, word_index});
        return ptr;
    }

    uint32_t BufferPointer(uint32_t word_index) {
        const uint32_t ptr = writer_.NewId();
        EmitWords(writer_.code, OpAccessChain,
                  {ptr_uint_buffer_, ptr, buffer_var_, ConstUint(0u), word_index});
        return ptr;
    }

    void EmitWorkgroupBarrier() {
        const uint32_t scope = ConstUint(ScopeWorkgroup);
        const uint32_t semantics =
            ConstUint(MemorySemanticsAcquireRelease | MemorySemanticsWorkgroupMemory);
        EmitWords(writer_.code, OpControlBarrier, {scope, scope, semantics});
    }

    void EmitWorkgroupMemoryBarrier() {
        const uint32_t scope = ConstUint(ScopeWorkgroup);
        const uint32_t semantics =
            ConstUint(MemorySemanticsAcquireRelease | MemorySemanticsWorkgroupMemory);
        EmitWords(writer_.code, OpMemoryBarrier, {scope, semantics});
    }

    static uint32_t AtomicOpcodeFor(std::string_view name) {
        if (Contains(name, "cmpswap") || Contains(name, "cmpst")) {
            return OpAtomicCompareExchange;
        }
        if (Contains(name, "swap") || Contains(name, "wrxchg") ||
            Contains(name, "mskor")) {
            return OpAtomicExchange;
        }
        if (Contains(name, "xor")) return OpAtomicXor;
        if (Contains(name, "_or_") || Contains(name, "_or") ||
            Contains(name, "or_src2")) {
            return OpAtomicOr;
        }
        if (Contains(name, "and")) return OpAtomicAnd;
        if (Contains(name, "smin") || Contains(name, "min_i") ||
            Contains(name, "min_src2_i")) {
            return OpAtomicSMin;
        }
        if (Contains(name, "umin") || Contains(name, "min_u") ||
            Contains(name, "min_src2_u")) {
            return OpAtomicUMin;
        }
        if (Contains(name, "smax") || Contains(name, "max_i") ||
            Contains(name, "max_src2_i")) {
            return OpAtomicSMax;
        }
        if (Contains(name, "umax") || Contains(name, "max_u") ||
            Contains(name, "max_src2_u")) {
            return OpAtomicUMax;
        }
        if (Contains(name, "min")) return OpAtomicSMin;
        if (Contains(name, "max")) return OpAtomicSMax;
        if (Contains(name, "sub") || Contains(name, "dec")) {
            return OpAtomicISub;
        }
        return OpAtomicIAdd;
    }

    Status EmitDs(const IrInst& inst, std::string_view name) {
        const auto* ds = std::get_if<DsFields>(&inst.fields);
        if (ds == nullptr) {
            return Status::Error(StatusCode::UnsupportedFormat,
                                 "SPIR-V: ds_* instruction has no DS fields");
        }
        SpvValue address = ZeroOfValue(SpvType::kInt32);
        if (ds->addr.has_value()) {
            address = ResolveOperand(inst, *ds->addr, SpvType::kInt32);
        }
        const uint32_t base_index = ByteWordIndex(address, ds->offset0);
        if (Contains(name, "read")) {
            const size_t count = std::max<size_t>(1u, inst.writes.size());
            for (size_t i = 0; i < count; ++i) {
                const uint32_t ptr =
                    LdsPointer(AddWordOffset(base_index, static_cast<uint32_t>(i)));
                auto write = WriteValue(inst, i);
                const uint32_t result = write.has_value() ? write->id : writer_.NewId();
                EmitWords(writer_.code, OpLoad, {uint_type_, result, ptr});
            }
            EmitWorkgroupMemoryBarrier();
            return Status::Ok();
        }
        if (Contains(name, "write")) {
            size_t i = 0;
            for (const Operand& operand : ds->data) {
                SpvValue value = ResolveOperand(inst, operand, SpvType::kInt32);
                const uint32_t ptr =
                    LdsPointer(AddWordOffset(base_index, static_cast<uint32_t>(i)));
                EmitWords(writer_.code, OpStore, {ptr, value.id});
                ++i;
            }
            EmitWorkgroupMemoryBarrier();
            return Status::Ok();
        }
        const uint32_t opcode = AtomicOpcodeFor(name);
        SpvValue value = ZeroOfValue(SpvType::kInt32);
        if (!ds->data.empty()) {
            value = ResolveOperand(inst, ds->data[0], SpvType::kInt32);
        }
        const uint32_t ptr = LdsPointer(base_index);
        const uint32_t scope = ConstUint(ScopeWorkgroup);
        const uint32_t semantics = ConstUint(0u);
        auto write = WriteValue(inst, 0u);
        const uint32_t result = write.has_value() ? write->id : writer_.NewId();
        if (opcode == OpAtomicCompareExchange) {
            SpvValue compare = ZeroOfValue(SpvType::kInt32);
            if (ds->data.size() > 1u) {
                compare = ResolveOperand(inst, ds->data[1], SpvType::kInt32);
            }
            EmitWords(writer_.code, OpAtomicCompareExchange,
                      {uint_type_, result, ptr, scope, semantics, semantics,
                       value.id, compare.id});
        } else {
            EmitWords(writer_.code, opcode,
                      {uint_type_, result, ptr, scope, semantics, value.id});
        }
        EmitWorkgroupMemoryBarrier();
        return Status::Ok();
    }

    Status EmitBuffer(const IrInst& inst, std::string_view name) {
        const auto* buf = std::get_if<BufferFields>(&inst.fields);
        if (buf == nullptr) {
            return Status::Error(StatusCode::UnsupportedFormat,
                                 "SPIR-V: buffer_* instruction has no buffer fields");
        }
        SpvValue byte = ZeroOfValue(SpvType::kInt32);
        const bool has_address = buf->offen || buf->idxen;
        if (has_address) {
            byte = ResolveOperand(inst, buf->addr, SpvType::kInt32);
        }
        SpvValue soffset = ResolveOperand(inst, buf->soffset, SpvType::kInt32);
        if (!has_address) {
            byte = soffset;
        } else {
            const uint32_t sum = writer_.NewId();
            EmitWords(writer_.code, OpIAdd,
                      {uint_type_, sum, byte.id, soffset.id});
            byte.id = sum;
        }
        const uint32_t base_index = ByteWordIndex(byte, buf->offset);
        if (Contains(name, "_load_")) {
            const size_t count = std::max<size_t>(1u, inst.writes.size());
            for (size_t i = 0; i < count; ++i) {
                const uint32_t ptr =
                    BufferPointer(AddWordOffset(base_index, static_cast<uint32_t>(i)));
                auto write = WriteValue(inst, i);
                const uint32_t result = write.has_value() ? write->id : writer_.NewId();
                EmitWords(writer_.code, OpLoad, {uint_type_, result, ptr});
            }
            return Status::Ok();
        }
        if (Contains(name, "_store_")) {
            if (!buf->data.has_value()) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: buffer_store has no data operand");
            }
            SpvValue value = ResolveOperand(inst, *buf->data, SpvType::kInt32);
            const uint32_t ptr = BufferPointer(base_index);
            EmitWords(writer_.code, OpStore, {ptr, value.id});
            return Status::Ok();
        }
        const uint32_t opcode = AtomicOpcodeFor(name);
        SpvValue value = ZeroOfValue(SpvType::kInt32);
        if (buf->data.has_value()) {
            value = ResolveOperand(inst, *buf->data, SpvType::kInt32);
        }
        const uint32_t ptr = BufferPointer(base_index);
        const uint32_t scope = ConstUint(ScopeDevice);
        const uint32_t semantics = ConstUint(0u);
        auto write = WriteValue(inst, 0u);
        const uint32_t result = write.has_value() ? write->id : writer_.NewId();
        if (opcode == OpAtomicCompareExchange) {
            EmitWords(writer_.code, OpAtomicCompareExchange,
                      {uint_type_, result, ptr, scope, semantics, semantics,
                       value.id, ConstUint(0u)});
        } else {
            EmitWords(writer_.code, opcode,
                      {uint_type_, result, ptr, scope, semantics, value.id});
        }
        return Status::Ok();
    }

    SpvValue ImageCoordinate(const IrInst& inst, const ImageFields& img,
                             bool float_coord) {
        const SpvType want = float_coord ? SpvType::kFloat32 : SpvType::kInt32;
        SpvValue x = ZeroOfValue(want);
        SpvValue y = ZeroOfValue(want);
        if (!img.addr.empty()) {
            x = ResolveOperand(inst, img.addr[0], want);
        }
        if (img.addr.size() > 1u) {
            y = ResolveOperand(inst, img.addr[1], want);
        }
        const uint32_t coord = writer_.NewId();
        EmitWords(writer_.code, OpCompositeConstruct,
                  {float_coord ? vec2_float_type_ : vec2_int_type_, coord, x.id,
                   y.id});
        return SpvValue{coord, want};
    }

    void WriteVec4Components(const std::vector<uint32_t>& writes,
                             uint32_t vec4_id) {
        for (size_t i = 0; i < writes.size() && i < 4u; ++i) {
            const uint32_t component = writer_.NewId();
            EmitWords(writer_.code, OpCompositeExtract,
                      {float_type_, component, vec4_id,
                       static_cast<uint32_t>(i)});
            EmitWords(writer_.code, OpBitcast,
                      {uint_type_, writes[i], component});
        }
    }

    std::vector<uint32_t> WriteIds(const IrInst& inst) {
        std::vector<uint32_t> ids;
        ids.reserve(inst.writes.size());
        for (size_t i = 0; i < inst.writes.size(); ++i) {
            auto write = WriteValue(inst, i);
            ids.push_back(write.has_value() ? write->id : 0u);
        }
        return ids;
    }

    Status EmitRayQuery(const IrInst& inst) {
        if (!options_.ray_query || ray_query_var_ == 0u) {
            return Status::Error(StatusCode::UnsupportedFormat,
                                 "SPIR-V: inline BVH traversal needs ray query lowering");
        }
        const RtTraversalSite* site = nullptr;
        auto site_it = rt_sites_.find(&inst);
        if (site_it != rt_sites_.end()) site = &site_it->second;
        auto role_value = [&](RtRayParameterRole role, SpvType want) {
            if (site != nullptr) {
                for (const RtRayParameter& parameter : site->ray_parameters) {
                    if (parameter.role != role) continue;
                    auto found = ReadRegister(inst, parameter.reg);
                    if (found.has_value()) return Coerce(*found, want);
                }
            }
            return ZeroOfValue(want);
        };
        SpvValue flags = site != nullptr && site->ray_flags.has_value()
                             ? SpvValue{ConstUint(*site->ray_flags), SpvType::kInt32}
                             : role_value(RtRayParameterRole::kRayFlags,
                                          SpvType::kInt32);
        SpvValue mask = site != nullptr && site->ray_mask.has_value()
                            ? SpvValue{ConstUint(*site->ray_mask), SpvType::kInt32}
                            : role_value(RtRayParameterRole::kRayMask,
                                         SpvType::kInt32);
        const SpvValue ox = role_value(RtRayParameterRole::kOriginX, SpvType::kFloat32);
        const SpvValue oy = role_value(RtRayParameterRole::kOriginY, SpvType::kFloat32);
        const SpvValue oz = role_value(RtRayParameterRole::kOriginZ, SpvType::kFloat32);
        const uint32_t origin = writer_.NewId();
        EmitWords(writer_.code, OpCompositeConstruct,
                  {vec3_float_type_, origin, ox.id, oy.id, oz.id});
        const SpvValue dx = role_value(RtRayParameterRole::kDirectionX, SpvType::kFloat32);
        const SpvValue dy = role_value(RtRayParameterRole::kDirectionY, SpvType::kFloat32);
        const SpvValue dz = role_value(RtRayParameterRole::kDirectionZ, SpvType::kFloat32);
        const uint32_t direction = writer_.NewId();
        EmitWords(writer_.code, OpCompositeConstruct,
                  {vec3_float_type_, direction, dx.id, dy.id, dz.id});
        SpvValue tmax = role_value(RtRayParameterRole::kTMax, SpvType::kFloat32);
        if (tmax.id == ZeroOf(tmax.type)) {
            tmax.id = ConstFloat(1.0e30f);
        }
        const uint32_t tmin = ConstFloat(0.0f);
        EmitWords(writer_.code, OpRayQueryInitializeKHR,
                  {ray_query_var_, accel_var_, flags.id, mask.id, origin, tmin,
                   direction, tmax.id});
        const uint32_t proceed = writer_.NewId();
        EmitWords(writer_.code, OpRayQueryProceedKHR,
                  {bool_type_, proceed, ray_query_var_});
        const std::vector<uint32_t> writes = WriteIds(inst);
        const uint32_t type_result =
            writes.empty() || writes[0] == 0u ? writer_.NewId() : writes[0];
        EmitWords(writer_.code, OpRayQueryGetIntersectionTypeKHR,
                  {uint_type_, type_result, ray_query_var_, ConstUint(0u)});
        for (size_t i = 1u; i < writes.size(); ++i) {
            if (writes[i] == 0u) continue;
            EmitWords(writer_.code, OpCopyObject,
                      {uint_type_, writes[i], ConstUint(0u)});
        }
        return Status::Ok();
    }

    Status EmitImage(const IrInst& inst, std::string_view name) {
        if (name == "image_bvh_intersect_ray" ||
            name == "image_bvh64_intersect_ray") {
            return EmitRayQuery(inst);
        }
        const auto* img = std::get_if<ImageFields>(&inst.fields);
        if (img == nullptr) {
            return Status::Error(StatusCode::UnsupportedFormat,
                                 "SPIR-V: image_* instruction has no image fields");
        }
        if (StartsWith(name, "image_sample")) {
            const SpvValue coord = ImageCoordinate(inst, *img, true);
            const uint32_t sampled = writer_.NewId();
            EmitWords(writer_.code, OpSampledImage,
                      {combined_image_type_, sampled, sampled_image_var_,
                       sampler_var_});
            const uint32_t result = writer_.NewId();
            EmitWords(writer_.code, OpImageSampleImplicitLod,
                      {vec4_float_type_, result, sampled, coord.id});
            WriteVec4Components(WriteIds(inst), result);
            return Status::Ok();
        }
        if (StartsWith(name, "image_gather")) {
            const SpvValue coord = ImageCoordinate(inst, *img, false);
            const uint32_t result = writer_.NewId();
            EmitWords(writer_.code, OpImageFetch,
                      {vec4_float_type_, result, sampled_image_var_, coord.id});
            WriteVec4Components(WriteIds(inst), result);
            return Status::Ok();
        }
        if (Contains(name, "_store")) {
            const SpvValue coord = ImageCoordinate(inst, *img, false);
            std::vector<uint32_t> channels;
            SpvValue source = ResolveOperand(inst, img->data, SpvType::kFloat32);
            channels.push_back(source.id);
            for (size_t i = 1u; i < 4u; ++i) {
                channels.push_back(ConstFloatBits(0u));
            }
            const uint32_t texel = writer_.NewId();
            EmitWords(writer_.code, OpCompositeConstruct,
                      {vec4_float_type_, texel, channels[0], channels[1],
                       channels[2], channels[3]});
            EmitWords(writer_.code, OpImageWrite,
                      {image_var_, coord.id, texel});
            return Status::Ok();
        }
        const SpvValue coord = ImageCoordinate(inst, *img, false);
        if (Contains(name, "_atomic_")) {
            const uint32_t texel_ptr = writer_.NewId();
            EmitWords(writer_.code, OpImageTexelPointer,
                      {ptr_uint_image_, texel_ptr, image_var_, coord.id,
                       ConstUint(0u)});
            const uint32_t opcode = AtomicOpcodeFor(name);
            SpvValue value = ResolveOperand(inst, img->data, SpvType::kInt32);
            auto write = WriteValue(inst, 0u);
            const uint32_t result = write.has_value() ? write->id : writer_.NewId();
            const uint32_t scope = ConstUint(ScopeDevice);
            const uint32_t semantics = ConstUint(0u);
            if (opcode == OpAtomicCompareExchange) {
                EmitWords(writer_.code, OpAtomicCompareExchange,
                          {uint_type_, result, texel_ptr, scope, semantics,
                           semantics, value.id, ConstUint(0u)});
            } else {
                EmitWords(writer_.code, opcode,
                          {uint_type_, result, texel_ptr, scope, semantics,
                           value.id});
            }
            return Status::Ok();
        }
        const uint32_t result = writer_.NewId();
        EmitWords(writer_.code, OpImageRead,
                  {vec4_float_type_, result, image_var_, coord.id});
        WriteVec4Components(WriteIds(inst), result);
        return Status::Ok();
    }

    Status EmitInstruction(const IrInst& inst) {
        const std::string_view name =
            inst.machine.name ? std::string_view(inst.machine.name)
                              : std::string_view{};
        if (name.empty()) return Status::Ok();
        if (IsBranchName(name) || IsStopName(name)) return Status::Ok();
        if (name == "s_nop" || name == "s_waitcnt" || name == "v_nop" ||
            name == "ds_nop") {
            return Status::Ok();
        }
        if (name == "s_barrier" || name == "ds_gws_barrier") {
            EmitWorkgroupBarrier();
            return Status::Ok();
        }
        if (StartsWith(name, "ds_")) return EmitDs(inst, name);
        if (StartsWith(name, "buffer_")) return EmitBuffer(inst, name);
        if (StartsWith(name, "image_")) return EmitImage(inst, name);

        const std::vector<Operand> sources = Sources(inst);
        auto write = WriteValue(inst);

        if (name == "s_mov_b32" || name == "v_mov_b32") {
            if (!write.has_value() || sources.empty()) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: mov form is incomplete");
            }
            SpvValue src = ResolveOperand(inst, sources[0], write->type);
            EmitWords(writer_.code, OpCopyObject,
                      {TypeId(write->type), write->id, src.id});
            return Status::Ok();
        }

        const bool is_int_add =
            name == "v_add_u32" || name == "v_add_nc_u32" ||
            name == "v_add_i32" || name == "s_add_u32" || name == "s_add_i32";
        const bool is_int_sub =
            name == "v_sub_u32" || name == "v_sub_nc_u32" ||
            name == "v_sub_i32" || name == "s_sub_u32" || name == "s_sub_i32";
        const bool is_int_mul =
            name == "v_mul_lo_u32" || name == "v_mul_i32_i24" ||
            name == "s_mul_i32";
        const bool is_float_add =
            name == "v_add_f32" || name == "v_add_f32_dx9";
        const bool is_float_sub =
            name == "v_sub_f32" || name == "v_subrev_f32";
        const bool is_float_mul = name == "v_mul_f32";
        if (is_int_add || is_int_sub || is_int_mul || is_float_add ||
            is_float_sub || is_float_mul) {
            if (!write.has_value() || sources.size() < 2u) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: binary ALU form is incomplete");
            }
            const SpvType operand_type =
                (is_float_add || is_float_sub || is_float_mul)
                    ? SpvType::kFloat32
                    : SpvType::kInt32;
            SpvValue a = ResolveOperand(inst, sources[0], operand_type);
            SpvValue b = ResolveOperand(inst, sources[1], operand_type);
            if (name == "v_subrev_f32") std::swap(a, b);
            uint32_t opcode = OpIAdd;
            if (is_int_add) opcode = OpIAdd;
            else if (is_int_sub) opcode = OpISub;
            else if (is_int_mul) opcode = OpIMul;
            else if (is_float_add) opcode = OpFAdd;
            else if (is_float_sub) opcode = OpFSub;
            else opcode = OpFMul;
            EmitWords(writer_.code, opcode,
                      {TypeId(operand_type), write->id, a.id, b.id});
            return Status::Ok();
        }

        if (StartsWith(name, "s_cmp") || StartsWith(name, "v_cmp_") ||
            StartsWith(name, "v_cmpx_")) {
            const auto spec = CompareOf(name);
            if (!spec.has_value()) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: unsupported compare predicate: " +
                                         std::string(name));
            }
            if (!write.has_value() || sources.size() < 2u) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: compare form is incomplete");
            }
            const SpvType operand_type =
                spec->float_operands ? SpvType::kFloat32 : SpvType::kInt32;
            SpvValue a = ResolveOperand(inst, sources[0], operand_type);
            SpvValue b = ResolveOperand(inst, sources[1], operand_type);
            if (StartsWith(name, "v_cmpx_")) {
                const uint32_t cond = writer_.NewId();
                EmitWords(writer_.code, spec->opcode,
                          {bool_type_, cond, a.id, b.id});
                const uint32_t ballot = writer_.NewId();
                const uint32_t scope = ConstUint(3u);  // Subgroup
                EmitWords(writer_.code, OpGroupNonUniformBallot,
                          {vec4_uint_type_, ballot, scope, cond});
                EmitWords(writer_.code, OpCompositeExtract,
                          {uint_type_, write->id, ballot, 0u});
                AddCapability(CapGroupNonUniformBallot);
                return Status::Ok();
            }
            EmitWords(writer_.code, spec->opcode,
                      {bool_type_, write->id, a.id, b.id});
            return Status::Ok();
        }

        if (StartsWith(name, "v_min_") || StartsWith(name, "v_max_") ||
            StartsWith(name, "s_min_") || StartsWith(name, "s_max_")) {
            if (!write.has_value() || sources.size() < 2u) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: min/max form is incomplete");
            }
            const bool is_float = Contains(name, "_f32");
            const bool is_unsigned = Contains(name, "_u32");
            const SpvType operand_type =
                is_float ? SpvType::kFloat32 : SpvType::kInt32;
            SpvValue a = ResolveOperand(inst, sources[0], operand_type);
            SpvValue b = ResolveOperand(inst, sources[1], operand_type);
            const bool is_min = Contains(name, "_min_");
            uint32_t compare_op = OpSLessThan;
            if (is_float) compare_op = is_min ? OpFOrdLessThan : OpFOrdGreaterThan;
            else if (is_unsigned) compare_op = is_min ? OpULessThan : OpUGreaterThan;
            else compare_op = is_min ? OpSLessThan : OpSGreaterThan;
            const uint32_t cond = writer_.NewId();
            EmitWords(writer_.code, compare_op,
                      {bool_type_, cond, a.id, b.id});
            EmitWords(writer_.code, OpSelect,
                      {TypeId(write->type), write->id, cond, a.id, b.id});
            return Status::Ok();
        }

        if (name == "s_abs_i32" || name == "v_abs_i32") {
            if (!write.has_value() || sources.empty()) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: abs form is incomplete");
            }
            SpvValue src = ResolveOperand(inst, sources[0], SpvType::kInt32);
            if (options_.target.integer_abs_select) {
                const uint32_t lt = writer_.NewId();
                EmitWords(writer_.code, OpSLessThan,
                          {bool_type_, lt, src.id, ConstUint(0u)});
                const uint32_t neg = writer_.NewId();
                EmitWords(writer_.code, OpISub,
                          {uint_type_, neg, ConstUint(0u), src.id});
                EmitWords(writer_.code, OpSelect,
                          {uint_type_, write->id, lt, neg, src.id});
            } else {
                const uint32_t mask = writer_.NewId();
                EmitWords(writer_.code, OpShiftRightArithmetic,
                          {uint_type_, mask, src.id, ConstUint(31u)});
                const uint32_t sum = writer_.NewId();
                EmitWords(writer_.code, OpIAdd,
                          {uint_type_, sum, src.id, mask});
                EmitWords(writer_.code, OpBitwiseXor,
                          {uint_type_, write->id, sum, mask});
            }
            return Status::Ok();
        }

        const bool is_and = name == "v_and_b32" || name == "s_and_b32";
        const bool is_or = name == "v_or_b32" || name == "s_or_b32";
        const bool is_xor = name == "v_xor_b32" || name == "s_xor_b32";
        const bool is_not = name == "v_not_b32" || name == "s_not_b32";
        if (is_and || is_or || is_xor || is_not) {
            if (!write.has_value() || sources.empty()) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: bitwise form is incomplete");
            }
            SpvValue a = ResolveOperand(inst, sources[0], SpvType::kInt32);
            if (is_not) {
                EmitWords(writer_.code, OpNot,
                          {uint_type_, write->id, a.id});
                return Status::Ok();
            }
            if (sources.size() < 2u) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: bitwise form is incomplete");
            }
            SpvValue b = ResolveOperand(inst, sources[1], SpvType::kInt32);
            const uint32_t op = is_and ? OpBitwiseAnd
                                       : (is_or ? OpBitwiseOr : OpBitwiseXor);
            EmitWords(writer_.code, op,
                      {uint_type_, write->id, a.id, b.id});
            return Status::Ok();
        }

        const bool is_lshl_rev = name == "v_lshlrev_b32";
        const bool is_lshr_rev = name == "v_lshrrev_b32";
        const bool is_ashr_rev = name == "v_ashrrev_i32";
        const bool is_lshl = is_lshl_rev || name == "s_lshl_b32";
        const bool is_lshr = is_lshr_rev || name == "s_lshr_b32";
        const bool is_ashr = is_ashr_rev || name == "s_ashr_i32";
        if (is_lshl || is_lshr || is_ashr) {
            if (!write.has_value() || sources.size() < 2u) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: shift form is incomplete");
            }
            SpvValue a = ResolveOperand(inst, sources[0], SpvType::kInt32);
            SpvValue b = ResolveOperand(inst, sources[1], SpvType::kInt32);
            SpvValue value = (is_lshl_rev || is_lshr_rev || is_ashr_rev) ? b : a;
            SpvValue amount = (is_lshl_rev || is_lshr_rev || is_ashr_rev) ? a : b;
            const uint32_t op = is_lshl ? OpShiftLeftLogical
                                        : (is_lshr ? OpShiftRightLogical
                                                   : OpShiftRightArithmetic);
            EmitWords(writer_.code, op,
                      {uint_type_, write->id, value.id, amount.id});
            return Status::Ok();
        }

        if (name == "v_cvt_f32_u32" || name == "v_cvt_f32_i32" ||
            name == "v_cvt_u32_f32" || name == "v_cvt_i32_f32") {
            if (!write.has_value() || sources.empty()) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: conversion form is incomplete");
            }
            const bool to_float = StartsWith(name, "v_cvt_f32_");
            const bool unsigned_form =
                name == "v_cvt_f32_u32" || name == "v_cvt_u32_f32";
            const SpvType source_type =
                to_float ? SpvType::kInt32 : SpvType::kFloat32;
            SpvValue src = ResolveOperand(inst, sources[0], source_type);
            uint32_t op = OpConvertUToF;
            if (to_float) op = unsigned_form ? OpConvertUToF : OpConvertSToF;
            else op = unsigned_form ? OpConvertFToU : OpConvertFToS;
            EmitWords(writer_.code, op,
                      {TypeId(write->type), write->id, src.id});
            return Status::Ok();
        }

        if (name == "v_readlane_b32") {
            if (!write.has_value() || sources.size() < 2u) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: readlane form is incomplete");
            }
            SpvValue value = ResolveOperand(inst, sources[0], SpvType::kInt32);
            SpvValue lane = ResolveOperand(inst, sources[1], SpvType::kInt32);
            const uint32_t scope = ConstUint(3u);  // Subgroup
            EmitWords(writer_.code, OpGroupNonUniformShuffle,
                      {uint_type_, write->id, scope, value.id, lane.id});
            AddCapability(CapGroupNonUniformShuffle);
            return Status::Ok();
        }

        if (name == "s_cselect_b32" || name == "v_cndmask_b32") {
            if (!write.has_value() || sources.size() < 2u) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: select form is incomplete");
            }
            SpvValue a = ResolveOperand(inst, sources[0], write->type);
            SpvValue b = ResolveOperand(inst, sources[1], write->type);
            Reg condition_reg = Reg::Scc();
            if (name == "v_cndmask_b32") condition_reg = Reg::S(kOperandVcc);
            auto cond = ReadRegister(inst, condition_reg);
            if (!cond.has_value()) {
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: select has no condition value");
            }
            SpvValue condition = Coerce(*cond, SpvType::kBool);
            EmitWords(writer_.code, OpSelect,
                      {TypeId(write->type), write->id, condition.id, a.id, b.id});
            return Status::Ok();
        }

        if (const auto* exp = std::get_if<ExpFields>(&inst.fields)) {
            (void)exp;
            return Status::Ok();
        }
        return Status::Error(StatusCode::UnsupportedFormat,
                             "SPIR-V: unsupported RDNA2 instruction: " +
                                 std::string(name));
    }

    Status EmitBlock(size_t block_index, size_t stop_block) {
        if (block_index >= program_.blocks.size()) {
            return Status::Error(StatusCode::ShaderError,
                                 "SPIR-V: branch names a missing block");
        }
        if (emitted_[block_index]) return Status::Ok();
        emitted_[block_index] = true;
        const IrBlock& block = program_.blocks[block_index];
        EmitWords(writer_.code, OpLabel, {block_labels_[block_index]});

        // OpPhi instructions must precede all non-phi instructions in a block.
        // Incoming operands arrive already converted: PlanPhiConversions parks
        // every conversion in the predecessor block, so nothing is emitted here
        // but the OpPhi instructions themselves.
        for (size_t p = 0; p < block.phis.size(); ++p) {
            const Phi& phi = block.phis[p];
            auto result = values_.find(phi.value);
            if (result == values_.end()) continue;
            std::vector<uint32_t> ops{TypeId(result->second.type),
                                      result->second.id};
            for (size_t i = 0; i < block.preds.size(); ++i) {
                const size_t pred = block.preds[i];
                uint32_t incoming = 0u;
                if (p < phi_incoming_[block_index].size() &&
                    i < phi_incoming_[block_index][p].size()) {
                    incoming = phi_incoming_[block_index][p][i];
                }
                if (incoming == 0u) incoming = ZeroOf(result->second.type);
                ops.push_back(incoming);
                ops.push_back(block_labels_[pred]);
            }
            EmitWords(writer_.code, OpPhi, ops);
        }
        if (block_index == 0u && needs_ray_query_ && ray_query_var_ == 0u) {
            ray_query_var_ = writer_.NewId();
            EmitWords(writer_.code, OpVariable,
                      {ptr_ray_query_, ray_query_var_, StorageClassFunction});
        }
        if (block_index == 0u && options_.storage_io.enabled) {
            EmitStoragePrologue();
        }
        for (const IrInst& inst : block.insts) {
            Status st = EmitInstruction(inst);
            if (!st.ok()) return st;
        }

        // Conversions this block owes its successors' OpPhi instructions are
        // defined here, ahead of the terminator that names the edge.
        auto pending = pred_coercions_.find(block_index);
        if (pending != pred_coercions_.end()) {
            for (const std::vector<uint32_t>& words : pending->second) {
                writer_.code.insert(writer_.code.end(), words.begin(),
                                    words.end());
            }
        }

        switch (block.exit.kind) {
            case Exit::Kind::End:
                if (options_.storage_io.enabled) EmitStorageEpilogue();
                EmitWords(writer_.code, OpReturn, {});
                return Status::Ok();
            case Exit::Kind::Jump: {
                const size_t target = block.exit.taken;
                EmitWords(writer_.code, OpBranch, {block_labels_[target]});
                if (target != stop_block && !emitted_[target]) {
                    return EmitBlock(target, stop_block);
                }
                return Status::Ok();
            }
            case Exit::Kind::Branch: {
                const size_t taken = block.exit.taken;
                const size_t not_taken = block.exit.not_taken;
                size_t merge = ImmediatePostdominator(block_index);
                const size_t exit_node = program_.blocks.size();
                const auto loop_it = header_loops_.find(block_index);
                const bool is_loop_header = loop_it != header_loops_.end();
                if (is_loop_header) {
                    const LoopRegion& loop = *loop_it->second;
                    if (loop.latches.size() != 1u) {
                        return Status::Error(
                            StatusCode::UnsupportedFormat,
                            "SPIR-V: loop with multiple latches is not structured");
                    }
                    const size_t continue_target = loop.latches[0];
                    size_t exit_target = exit_node;
                    for (size_t body_block : loop.blocks) {
                        std::vector<size_t> succ;
                        CollectSuccessors(program_.blocks[body_block], succ);
                        for (size_t s : succ) {
                            if (std::find(loop.blocks.begin(), loop.blocks.end(), s) ==
                                loop.blocks.end()) {
                                if (exit_target == exit_node) {
                                    exit_target = s;
                                } else if (exit_target != s) {
                                    return Status::Error(
                                        StatusCode::UnsupportedFormat,
                                        "SPIR-V: loop with multiple exits is not structured");
                                }
                            }
                        }
                    }
                    if (exit_target == exit_node) {
                        return Status::Error(
                            StatusCode::UnsupportedFormat,
                            "SPIR-V: loop has no exit block");
                    }
                    merge = exit_target;
                    EmitWords(writer_.code, OpLoopMerge,
                              {block_labels_[merge],
                               block_labels_[continue_target], 0u});
                } else {
                    if (merge == exit_node) {
                        return Status::Error(
                            StatusCode::UnsupportedFormat,
                            "SPIR-V: conditional branch has no merge block");
                    }
                    EmitWords(writer_.code, OpSelectionMerge,
                              {block_labels_[merge], 0u});
                }
                const auto cond = BranchCondition(block);
                if (!cond.has_value()) {
                    return Status::Error(
                        StatusCode::UnsupportedFormat,
                        "SPIR-V: branch has no supported condition");
                }
                EmitWords(writer_.code, OpBranchConditional,
                          {*cond, block_labels_[taken], block_labels_[not_taken]});
                if (taken != merge) {
                    Status st = EmitBlock(taken, merge);
                    if (!st.ok()) return st;
                }
                if (not_taken != merge) {
                    Status st = EmitBlock(not_taken, merge);
                    if (!st.ok()) return st;
                }
                if (merge != stop_block) {
                    Status st = EmitBlock(merge, stop_block);
                    if (!st.ok()) return st;
                }
                return Status::Ok();
            }
            case Exit::Kind::Indirect:
                return Status::Error(StatusCode::UnsupportedFormat,
                                     "SPIR-V: indirect branches are not emitted");
        }
        return Status::Error(StatusCode::ShaderError,
                             "SPIR-V: malformed block exit");
    }

    Status EmitFunction() {
        entry_function_ = writer_.NewId();
        writer_.Name(entry_function_, "main");
        uint32_t model = ExecutionModelGLCompute;
        switch (options_.stage) {
            case SpirvStage::kVertex:
                model = ExecutionModelVertex;
                break;
            case SpirvStage::kFragment:
                model = ExecutionModelFragment;
                break;
            case SpirvStage::kHull:
                model = ExecutionModelTessellationControl;
                AddCapability(CapTessellation);
                break;
            case SpirvStage::kDomain:
                model = ExecutionModelTessellationEvaluation;
                AddCapability(CapTessellation);
                break;
            case SpirvStage::kGeometry:
                model = ExecutionModelGeometry;
                AddCapability(CapGeometry);
                break;
            case SpirvStage::kMesh:
                model = ExecutionModelMeshEXT;
                AddCapability(CapMeshShadingEXT);
                writer_.AddExtension("SPV_EXT_mesh_shader");
                break;
            case SpirvStage::kTask:
                model = ExecutionModelTaskEXT;
                AddCapability(CapMeshShadingEXT);
                writer_.AddExtension("SPV_EXT_mesh_shader");
                break;
            case SpirvStage::kCompute:
            default:
                model = ExecutionModelGLCompute;
                break;
        }
        std::vector<uint32_t> interfaces;
        if (options_.storage_io.enabled) {
            interfaces.push_back(gl_invocation_id_);
            interfaces.push_back(input_buffer_);
            interfaces.push_back(output_buffer_);
        }
        if (needs_lds_) interfaces.push_back(lds_var_);
        if (needs_buffer_) interfaces.push_back(buffer_var_);
        if (needs_storage_image_) interfaces.push_back(image_var_);
        if (needs_sampled_image_) {
            interfaces.push_back(sampled_image_var_);
            interfaces.push_back(sampler_var_);
        }
        if (needs_ray_query_) interfaces.push_back(accel_var_);
        writer_.EntryPoint(model, entry_function_, "main", interfaces);
        const bool uses_local_size = options_.stage == SpirvStage::kCompute ||
                                     options_.stage == SpirvStage::kTask ||
                                     options_.stage == SpirvStage::kMesh;
        if (uses_local_size) {
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeLocalSize, options_.local_size_x,
                       options_.local_size_y, options_.local_size_z});
        }
        if (options_.stage == SpirvStage::kFragment) {
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeOriginUpperLeft});
        }
        if (options_.stage == SpirvStage::kMesh) {
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeOutputVertices,
                       options_.mesh_output_vertices});
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeOutputPrimitivesEXT,
                       options_.mesh_output_primitives});
        }
        if (options_.target.flush_to_zero) {
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeDenormFlushToZero, 32u});
        } else if (options_.target.denormal_preserve) {
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeDenormPreserve, 32u});
        }
        if (options_.target.preserve_nan_payload) {
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeSignedZeroInfNanPreserve, 32u});
        }
        if (options_.target.half_float_rtz) {
            AddCapability(CapFloat16);
            EmitWords(writer_.execution_modes, OpExecutionMode,
                      {entry_function_, ModeRoundingModeRTZ, 16u});
        }

        EmitWords(writer_.code, OpFunction,
                  {void_type_, entry_function_, 0u, fn_type_});
        Status st = EmitBlock(0u, kNoBlock);
        if (!st.ok()) return st;
        EmitWords(writer_.code, OpFunctionEnd, {});
        return Status::Ok();
    }

    const IrProgram& program_;
    const SpirvEmitOptions& options_;
    SpirvWriter writer_;
    ControlFlow flow_;
    std::unordered_map<Value, SpvValue> values_;
    std::unordered_map<size_t, const LoopRegion*> header_loops_;
    std::vector<uint32_t> block_labels_;
    std::vector<std::vector<std::vector<uint32_t>>> phi_incoming_;
    std::unordered_map<size_t, std::vector<std::vector<uint32_t>>>
        pred_coercions_;
    std::vector<uint8_t> emitted_;
    std::vector<std::vector<uint8_t>> postdom_;
    std::unordered_map<uint32_t, uint32_t> int_constants_;
    std::unordered_map<uint32_t, uint32_t> float_constants_;
    uint32_t void_type_ = 0;
    uint32_t bool_type_ = 0;
    uint32_t uint_type_ = 0;
    uint32_t float_type_ = 0;
    uint32_t fn_type_ = 0;
    uint32_t vec4_uint_type_ = 0;
    uint32_t true_constant_ = 0;
    uint32_t false_constant_ = 0;
    uint32_t entry_function_ = 0;
    uint32_t gl_invocation_id_ = 0;
    uint32_t gid_value_ = 0;
    uint32_t input_buffer_ = 0;
    uint32_t output_buffer_ = 0;
    uint32_t vec3_uint_type_ = 0;
    uint32_t ptr_input_vec3_ = 0;
    uint32_t ptr_uint_storage_ = 0;
    bool needs_lds_ = false;
    bool needs_buffer_ = false;
    bool needs_storage_image_ = false;
    bool needs_sampled_image_ = false;
    bool needs_ray_query_ = false;
    uint32_t lds_array_type_ = 0;
    uint32_t ptr_lds_array_ = 0;
    uint32_t ptr_uint_workgroup_ = 0;
    uint32_t lds_var_ = 0;
    uint32_t ptr_uint_buffer_ = 0;
    uint32_t buffer_var_ = 0;
    uint32_t vec2_int_type_ = 0;
    uint32_t vec2_float_type_ = 0;
    uint32_t vec4_float_type_ = 0;
    uint32_t image_type_ = 0;
    uint32_t ptr_image_storage_ = 0;
    uint32_t ptr_uint_image_ = 0;
    uint32_t image_var_ = 0;
    uint32_t sampled_image_type_ = 0;
    uint32_t ptr_sampled_image_ = 0;
    uint32_t sampled_image_var_ = 0;
    uint32_t sampler_type_ = 0;
    uint32_t ptr_sampler_ = 0;
    uint32_t sampler_var_ = 0;
    uint32_t combined_image_type_ = 0;
    uint32_t vec3_float_type_ = 0;
    uint32_t accel_type_ = 0;
    uint32_t ptr_accel_ = 0;
    uint32_t accel_var_ = 0;
    uint32_t ray_query_type_ = 0;
    uint32_t ptr_ray_query_ = 0;
    uint32_t ray_query_var_ = 0;
    std::unordered_map<const IrInst*, RtTraversalSite> rt_sites_;
};

}  // namespace

Status EmitRdna2Spirv(const IrProgram& program, const SpirvEmitOptions& options,
                      std::vector<uint32_t>& out_words) {
    Emitter emitter(program, options);
    return emitter.Build(out_words);
}

}  // namespace blackwall::rdna2
