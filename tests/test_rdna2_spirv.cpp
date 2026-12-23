// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1007: RDNA2 structured IR to SPIR-V 1.5 emitter tests.
//
// Device-free checks cover SPIR-V word emission, structural invariants (magic,
// version, bound, entry point, decorations and SSA dominance), scalar/vector
// ALU, structured CFG with phis and loops, subgroup ballot/shuffle and the
// driver-quirk target flags. On Windows the emitted compute module is also
// dispatched on VulkanBackend and its storage-buffer readback is checked.

#include "sx_check.h"
#include "skip_report.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_spirv.h"

#if defined(_WIN32)
#include "blackwall/gpu/vulkan_backend.h"
#endif

namespace {

using blackwall::Status;
using blackwall::rdna2::BufferFields;
using blackwall::rdna2::DecodedFields;
using blackwall::rdna2::DsFields;
using blackwall::rdna2::Exit;
using blackwall::rdna2::ImageFields;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::IrBlock;
using blackwall::rdna2::IrInst;
using blackwall::rdna2::IrProgram;
using blackwall::rdna2::kNoValue;
using blackwall::rdna2::Operand;
using blackwall::rdna2::Phi;
using blackwall::rdna2::Reg;
using blackwall::rdna2::SopFields;
using blackwall::rdna2::SpirvEmitOptions;
using blackwall::rdna2::SpirvStage;
using blackwall::rdna2::SpirvStorageIo;
using blackwall::rdna2::SpirvTarget;
using blackwall::rdna2::Value;
using blackwall::rdna2::ValuFields;
using blackwall::rdna2::EmitRdna2Spirv;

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
constexpr uint32_t OpPhi = 245;
constexpr uint32_t OpLoopMerge = 246;
constexpr uint32_t OpSelectionMerge = 247;
constexpr uint32_t OpLabel = 248;
constexpr uint32_t OpBranch = 249;
constexpr uint32_t OpBranchConditional = 250;
constexpr uint32_t OpReturn = 253;
constexpr uint32_t OpControlBarrier = 224;
constexpr uint32_t OpMemoryBarrier = 225;
constexpr uint32_t OpAtomicCompareExchange = 230;
constexpr uint32_t OpAtomicIAdd = 234;
constexpr uint32_t OpAtomicISub = 235;
constexpr uint32_t OpAtomicSMin = 236;
constexpr uint32_t OpAtomicUMin = 237;
constexpr uint32_t OpTypeRayQueryKHR = 4472;
constexpr uint32_t OpRayQueryInitializeKHR = 4473;
constexpr uint32_t OpRayQueryProceedKHR = 4477;
constexpr uint32_t OpRayQueryGetIntersectionTypeKHR = 4479;
constexpr uint32_t OpTypeAccelerationStructureKHR = 5341;
constexpr uint32_t OpGroupNonUniformBallot = 339;
constexpr uint32_t OpGroupNonUniformShuffle = 345;

struct ParsedOp {
    uint32_t opcode = 0;
    std::vector<uint32_t> args;
};

std::vector<ParsedOp> ParseOps(const std::vector<uint32_t>& words) {
    std::vector<ParsedOp> ops;
    size_t cursor = 5u;
    while (cursor < words.size()) {
        const uint32_t header = words[cursor];
        const uint32_t word_count = header >> 16u;
        SX_REQUIRE(word_count != 0u);
        SX_REQUIRE(cursor + word_count <= words.size());
        ParsedOp op;
        op.opcode = header & 0xFFFFu;
        op.args.assign(words.begin() + static_cast<ptrdiff_t>(cursor + 1u),
                       words.begin() + static_cast<ptrdiff_t>(cursor + word_count));
        ops.push_back(std::move(op));
        cursor += word_count;
    }
    return ops;
}

struct OpInfo {
    int result_index = -1;
    std::vector<uint32_t> uses;
    std::vector<uint32_t> labels;
    bool phi = false;
};

OpInfo InfoForOp(uint32_t opcode, const std::vector<uint32_t>& args) {
    OpInfo info;
    auto add_use = [&](size_t index) {
        if (index < args.size()) info.uses.push_back(args[index]);
    };
    auto add_label = [&](size_t index) {
        if (index < args.size()) info.labels.push_back(args[index]);
    };
    switch (opcode) {
        case OpFunction:
            info.result_index = 1;
            break;
        case OpLabel:
            info.result_index = 0;
            break;
        case OpVariable:
            info.result_index = 1;
            if (args.size() > 3u) add_use(3u);
            break;
        case OpLoad:
            info.result_index = 1;
            add_use(2u);
            break;
        case OpStore:
            add_use(0u);
            add_use(1u);
            break;
        case OpAccessChain:
            info.result_index = 1;
            for (size_t i = 2u; i < args.size(); ++i) add_use(i);
            break;
        case OpCompositeExtract:
            info.result_index = 1;
            add_use(2u);
            break;
        case OpCopyObject:
        case OpBitcast:
        case OpConvertFToU:
        case OpConvertFToS:
        case OpConvertSToF:
        case OpConvertUToF:
        case OpLogicalNot:
        case OpNot:
            info.result_index = 1;
            add_use(2u);
            break;
        case OpIAdd:
        case OpFAdd:
        case OpISub:
        case OpFSub:
        case OpIMul:
        case OpFMul:
        case OpIEqual:
        case OpINotEqual:
        case OpUGreaterThan:
        case OpSGreaterThan:
        case OpUGreaterThanEqual:
        case OpSGreaterThanEqual:
        case OpULessThan:
        case OpSLessThan:
        case OpULessThanEqual:
        case OpSLessThanEqual:
        case OpFOrdEqual:
        case OpFOrdNotEqual:
        case OpFOrdLessThan:
        case OpFOrdGreaterThan:
        case OpFOrdLessThanEqual:
        case OpFOrdGreaterThanEqual:
        case OpShiftRightLogical:
        case OpShiftRightArithmetic:
        case OpShiftLeftLogical:
        case OpBitwiseOr:
        case OpBitwiseXor:
        case OpBitwiseAnd:
            info.result_index = 1;
            add_use(2u);
            add_use(3u);
            break;
        case OpSelect:
            info.result_index = 1;
            add_use(2u);
            add_use(3u);
            add_use(4u);
            break;
        case OpGroupNonUniformBallot:
        case OpGroupNonUniformShuffle:
            info.result_index = 1;
            for (size_t i = 2u; i < args.size(); ++i) add_use(i);
            break;
        case OpPhi:
            info.result_index = 1;
            info.phi = true;
            break;
        case OpLoopMerge:
            add_label(0u);
            add_label(1u);
            break;
        case OpSelectionMerge:
            add_label(0u);
            break;
        case OpBranch:
            add_label(0u);
            break;
        case OpBranchConditional:
            add_use(0u);
            add_label(1u);
            add_label(2u);
            break;
        case OpReturn:
        case OpFunctionEnd:
            break;
        default:
            break;
    }
    return info;
}

int ResultIndexForGlobal(uint32_t opcode) {
    switch (opcode) {
        case OpCapability:
        case OpExtension:
        case OpMemoryModel:
        case OpEntryPoint:
        case OpExecutionMode:
        case OpName:
        case OpDecorate:
        case OpMemberDecorate:
        case OpFunctionEnd:
        case OpReturn:
        case OpStore:
        case OpPhi:
        case OpLoopMerge:
        case OpSelectionMerge:
        case OpBranch:
        case OpBranchConditional:
        case OpControlBarrier:
        case OpMemoryBarrier:
        case OpImageWrite:
        case OpRayQueryInitializeKHR:
            return -1;
        case OpConstant:
        case OpConstantTrue:
        case OpConstantFalse:
        case OpVariable:
        case OpFunction:
            return 1;
        case OpTypeVoid:
        case OpTypeBool:
        case OpTypeInt:
        case OpTypeFloat:
        case OpTypeVector:
        case OpTypeImage:
        case OpTypeSampler:
        case OpTypeSampledImage:
        case OpTypeArray:
        case OpTypeRuntimeArray:
        case OpTypeStruct:
        case OpTypePointer:
        case OpTypeFunction:
        case OpTypeAccelerationStructureKHR:
        case OpTypeRayQueryKHR:
        case OpLabel:
            return 0;
        default:
            return 1;
    }
}

struct DomBlock {
    uint32_t label = 0;
    std::vector<ParsedOp> ops;
};

bool ValidateModule(const std::vector<uint32_t>& words, uint32_t entry_model,
                    bool require_decorations) {
    SX_REQUIRE(words.size() >= 5u);
    SX_REQUIRE(words[0] == 0x07230203u);
    SX_REQUIRE((words[1] >> 16u) == 1u);
    SX_REQUIRE(((words[1] >> 8u) & 0xFFu) >= 5u);
    const uint32_t bound = words[3];
    SX_REQUIRE(bound > 0u);
    const std::vector<ParsedOp> ops = ParseOps(words);

    std::set<uint32_t> defined;
    uint32_t max_defined = 0u;
    bool has_entry = false;
    bool has_shader = false;
    bool has_memory_model = false;
    bool has_decorate = false;
    bool has_block = false;
    bool has_binding = false;
    bool has_descriptor_set = false;
    bool has_builtin = false;
    for (const ParsedOp& op : ops) {
        if (op.opcode == OpCapability && !op.args.empty() && op.args[0] == 1u) {
            has_shader = true;
        }
        if (op.opcode == OpMemoryModel) has_memory_model = true;
        if (op.opcode == OpEntryPoint) {
            SX_REQUIRE(op.args.size() >= 3u);
            SX_REQUIRE(op.args[0] == entry_model);
            has_entry = true;
            SX_REQUIRE(defined.count(op.args[1]) != 0u || op.args[1] < bound);
        }
        if (op.opcode == OpExecutionMode) {
            SX_REQUIRE(!op.args.empty() && op.args[0] < bound);
        }
        if (op.opcode == OpDecorate) {
            has_decorate = true;
            SX_REQUIRE(op.args.size() >= 2u);
            if (op.args[1] == 2u) has_block = true;
            if (op.args[1] == 33u) has_binding = true;
            if (op.args[1] == 34u) has_descriptor_set = true;
            if (op.args[1] == 11u && op.args.size() > 2u &&
                op.args[2] == 28u) {
                has_builtin = true;
            }
        }
        const int result_index = ResultIndexForGlobal(op.opcode);
        if (result_index >= 0) {
            SX_REQUIRE(static_cast<size_t>(result_index) < op.args.size());
            const uint32_t id = op.args[static_cast<size_t>(result_index)];
            SX_REQUIRE(id > 0u);
            SX_REQUIRE(id < bound);
            SX_REQUIRE(defined.insert(id).second);
            max_defined = std::max(max_defined, id);
        }
    }
    SX_REQUIRE(has_entry);
    SX_REQUIRE(has_shader);
    SX_REQUIRE(has_memory_model);
    SX_REQUIRE(max_defined < bound);
    if (require_decorations) {
        SX_REQUIRE(has_decorate);
        SX_REQUIRE(has_block);
        SX_REQUIRE(has_binding);
        SX_REQUIRE(has_descriptor_set);
        SX_REQUIRE(has_builtin);
    }

    // Function-body SSA dominance over the emitted block graph.
    std::vector<DomBlock> blocks;
    bool in_function = false;
    uint32_t current_label = 0u;
    for (const ParsedOp& op : ops) {
        if (op.opcode == OpFunction) {
            in_function = true;
            blocks.clear();
            continue;
        }
        if (!in_function) continue;
        if (op.opcode == OpFunctionEnd) {
            in_function = false;
            continue;
        }
        if (op.opcode == OpLabel) {
            SX_REQUIRE(op.args.size() == 1u);
            DomBlock block;
            block.label = op.args[0];
            blocks.push_back(std::move(block));
            current_label = blocks.back().label;
            (void)current_label;
            continue;
        }
        SX_REQUIRE(!blocks.empty());
        blocks.back().ops.push_back(op);
    }
    if (blocks.empty()) return true;

    std::unordered_map<uint32_t, size_t> label_index;
    for (size_t i = 0; i < blocks.size(); ++i) {
        SX_REQUIRE(label_index.emplace(blocks[i].label, i).second);
    }
    std::vector<std::vector<size_t>> successors(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        for (const ParsedOp& op : blocks[i].ops) {
            const OpInfo info = InfoForOp(op.opcode, op.args);
            for (uint32_t label : info.labels) {
                auto it = label_index.find(label);
                SX_REQUIRE(it != label_index.end());
                successors[i].push_back(it->second);
            }
        }
        std::sort(successors[i].begin(), successors[i].end());
        successors[i].erase(std::unique(successors[i].begin(), successors[i].end()),
                            successors[i].end());
    }
    std::vector<std::vector<size_t>> preds(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        for (size_t s : successors[i]) preds[s].push_back(i);
    }
    std::vector<std::set<size_t>> dom(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (i == 0u) dom[i].insert(i);
        else {
            for (size_t j = 0; j < blocks.size(); ++j) dom[i].insert(j);
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 1u; i < blocks.size(); ++i) {
            std::set<size_t> next;
            if (!preds[i].empty()) {
                next = dom[preds[i][0]];
                for (size_t p : preds[i]) {
                    std::set<size_t> keep;
                    for (size_t value : next) {
                        if (dom[p].count(value) != 0u) keep.insert(value);
                    }
                    next = std::move(keep);
                }
            }
            next.insert(i);
            if (next != dom[i]) {
                dom[i] = std::move(next);
                changed = true;
            }
        }
    }

    struct DefSite {
        size_t block = 0;
        size_t order = 0;
    };
    std::unordered_map<uint32_t, DefSite> defs;
    for (size_t b = 0; b < blocks.size(); ++b) {
        for (size_t i = 0; i < blocks[b].ops.size(); ++i) {
            const ParsedOp& op = blocks[b].ops[i];
            const OpInfo info = InfoForOp(op.opcode, op.args);
            if (info.result_index >= 0) {
                SX_REQUIRE(static_cast<size_t>(info.result_index) < op.args.size());
                const uint32_t id = op.args[static_cast<size_t>(info.result_index)];
                SX_REQUIRE(id > 0u && id < bound);
                SX_REQUIRE(defs.emplace(id, DefSite{b, i}).second);
            }
        }
    }
    auto defined_and_dominates = [&](uint32_t id, size_t block,
                                    size_t order, bool allow_equal_order) {
        auto it = defs.find(id);
        if (it == defs.end()) return true;  // Global constant, type or variable.
        const DefSite& site = it->second;
        if (site.block == block) {
            return allow_equal_order ? site.order <= order : site.order < order;
        }
        return dom[block].count(site.block) != 0u;
    };
    for (size_t b = 0; b < blocks.size(); ++b) {
        for (size_t i = 0; i < blocks[b].ops.size(); ++i) {
            const ParsedOp& op = blocks[b].ops[i];
            const OpInfo info = InfoForOp(op.opcode, op.args);
            if (info.phi) {
                SX_REQUIRE(op.args.size() >= 4u &&
                           op.args.size() % 2u == 0u);
                for (size_t k = 2u; k + 1u < op.args.size(); k += 2u) {
                    const uint32_t incoming = op.args[k];
                    const uint32_t label = op.args[k + 1u];
                    auto label_it = label_index.find(label);
                    SX_REQUIRE(label_it != label_index.end());
                    const size_t pred_block = label_it->second;
                    SX_REQUIRE(std::find(preds[b].begin(), preds[b].end(),
                                         pred_block) != preds[b].end());
                    SX_REQUIRE(defined_and_dominates(incoming, pred_block,
                                                     blocks[pred_block].ops.size(),
                                                     true));
                }
                continue;
            }
            for (uint32_t use : info.uses) {
                SX_REQUIRE(defined_and_dominates(use, b, i, false));
            }
        }
    }
    return true;
}

bool ModuleHasOpcode(const std::vector<uint32_t>& words, uint32_t opcode) {
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode == opcode) return true;
    }
    return false;
}

bool ModuleHasExecutionMode(const std::vector<uint32_t>& words, uint32_t mode,
                            uint32_t width) {
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode != OpExecutionMode) continue;
        if (op.args.size() >= 3u && op.args[1] == mode && op.args[2] == width)
            return true;
    }
    return false;
}

bool ModuleHasExecutionModeOnly(const std::vector<uint32_t>& words,
                                uint32_t mode) {
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode == OpExecutionMode && op.args.size() >= 2u &&
            op.args[1] == mode) {
            return true;
        }
    }
    return false;
}

bool ModuleHasCapability(const std::vector<uint32_t>& words, uint32_t cap) {
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode == OpCapability && !op.args.empty() && op.args[0] == cap)
            return true;
    }
    return false;
}

bool ModuleHasExtension(const std::vector<uint32_t>& words,
                        std::string_view name) {
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode != OpExtension || op.args.empty()) continue;
        std::string decoded;
        for (uint32_t word : op.args) {
            for (int i = 0; i < 4; ++i) {
                const char c = static_cast<char>((word >> (i * 8)) & 0xFFu);
                if (c == '\0') break;
                decoded.push_back(c);
            }
        }
        if (decoded == name) return true;
    }
    return false;
}

bool ModuleHasStorageClassVariable(const std::vector<uint32_t>& words,
                                   uint32_t storage_class) {
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode != OpVariable) continue;
        if (op.args.size() >= 3u && op.args[2] == storage_class) return true;
    }
    return false;
}

// GFX10 machine code helpers for programs built through BuildSsaIr.
struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }
    void word(uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
        }
    }
    void sop1(uint32_t opcode, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (opcode << 8) | ssrc0);
    }
    void sop1_literal(uint32_t sdst, uint32_t literal) {
        sop1(0x003u, sdst, 0xFFu);
        word(literal);
    }
    void sopc(uint32_t opcode, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x17Eu << 23) | (opcode << 16) | (ssrc1 << 8) | ssrc0);
    }
    void sop2(uint32_t opcode, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x2u << 30) | (opcode << 23) | (sdst << 16) |
             (ssrc1 << 8) | ssrc0);
    }
    void vop2(uint32_t opcode, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
        word((opcode << 25) | (vdst << 17) | ((vsrc1 & 0xFFu) << 9) |
             (src0 & 0x1FFu));
    }
    void vop1(uint32_t opcode, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (opcode << 9) | (src0 & 0x1FFu));
    }
    struct Branch {
        size_t at = 0;
        uint32_t opcode = 0;
    };
    Branch branch(uint32_t opcode) {
        Branch result{pc(), opcode};
        word(0u);
        return result;
    }
    void bind(const Branch& branch, size_t target) {
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(branch.at) - 4) / 4;
        const uint32_t value = (0x17Fu << 23) | (branch.opcode << 16) |
                               (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[branch.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((value >> (i * 8)) & 0xFFu);
        }
    }
    void stop() { word((0x17Fu << 23) | (1u << 16)); }
};

std::vector<uint8_t> ComputeScaledAddProgram() {
    Asm a;
    a.sop1_literal(0u, 7u);      // s0 = 7
    a.vop2(0x025u, 1u, 256u, 0u);  // v1 = v0 + v0
    a.vop2(0x025u, 1u, 256u, 1u);  // v1 = v0 + v1
    a.vop2(0x025u, 1u, 0u, 1u);    // v1 = s0 + v1
    a.stop();
    return a.code;
}

IrProgram BuildIr(const std::vector<uint8_t>& code) {
    IrProgram program;
    const Status st = blackwall::rdna2::BuildSsaIr(
        code.data(), code.size(), false, 16u, program, 32u);
    if (!st.ok()) {
        std::cerr << "IR build failed: " << st.message << "\n";
    }
    SX_REQUIRE(st.ok());
    return program;
}

IrProgram DiamondProgram() {
    Asm a;
    a.sop1_literal(0u, 1u);  // s0 = 1
    a.sopc(0x006u, 0u, 0u);  // s_cmp_eq_u32 s0, s0
    const auto to_then = a.branch(0x005u);  // s_cbranch_scc1 then
    a.sop1_literal(1u, 10u);  // s1 = 10
    const auto to_join = a.branch(0x002u);  // s_branch join
    a.bind(to_then, a.pc());
    a.sop1_literal(1u, 20u);  // then: s1 = 20
    a.bind(to_join, a.pc());
    a.sop2(0x000u, 2u, 1u, 129u);  // join: s2 = s1 + 1
    a.stop();
    return BuildIr(a.code);
}

IrProgram LoopProgram() {
    Asm a;
    a.sop1_literal(0u, 0u);  // s0 = 0
    a.sop1_literal(1u, 4u);  // s1 = 4
    const size_t header = a.pc();
    a.sopc(0x009u, 0u, 1u);  // s_cmp_ge_u32 s0, s1
    const auto to_exit = a.branch(0x005u);  // s_cbranch_scc1 exit
    a.sop2(0x000u, 0u, 0u, 129u);  // s0 = s0 + 1
    const auto back = a.branch(0x002u);  // s_branch header
    a.bind(to_exit, a.pc());
    a.bind(back, header);
    a.vop1(0x001u, 0u, 0u);  // v0 = s0
    a.stop();
    return BuildIr(a.code);
}

IrProgram ManualProgram(std::vector<IrInst> insts,
                        std::vector<std::pair<Reg, Value>> inputs = {}) {
    IrProgram program;
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.inputs = std::move(inputs);
    IrBlock block;
    block.insts = std::move(insts);
    block.exit.kind = Exit::Kind::End;
    program.blocks.push_back(std::move(block));
    return program;
}

IrInst MakeValuInst(const char* name, Reg dst, std::vector<Operand> src,
                    std::vector<std::pair<Reg, Value>> reads, Value write_value) {
    IrInst inst;
    inst.machine.name = name;
    ValuFields fields;
    fields.dst = Operand(dst.kind == Reg::Kind::V
                             ? Operand::Vector(dst.index)
                             : Operand::Scalar(dst.index));
    fields.src = std::move(src);
    inst.fields = std::move(fields);
    inst.reads = std::move(reads);
    inst.writes.emplace_back(dst, write_value);
    return inst;
}

IrInst MakeSopInst(const char* name, Reg dst, std::vector<Operand> src,
                   std::vector<std::pair<Reg, Value>> reads, Value write_value) {
    IrInst inst;
    inst.machine.name = name;
    SopFields fields;
    fields.dst = Operand::Scalar(dst.index);
    fields.src = std::move(src);
    inst.fields = std::move(fields);
    inst.reads = std::move(reads);
    inst.writes.emplace_back(dst, write_value);
    return inst;
}

IrInst MakeBranchInst(const char* name, Value condition) {
    IrInst inst;
    inst.machine.name = name;
    SopFields fields;
    fields.dst = Operand::Scalar(0);
    inst.fields = std::move(fields);
    inst.reads.emplace_back(Reg::Scc(), condition);
    return inst;
}

IrInst MakeDsInst(const char* name, DsFields fields,
                  std::vector<std::pair<Reg, Value>> reads,
                  std::vector<std::pair<Reg, Value>> writes) {
    IrInst inst;
    inst.machine.name = name;
    inst.fields = std::move(fields);
    inst.reads = std::move(reads);
    inst.writes = std::move(writes);
    return inst;
}

IrInst MakeBufferInst(const char* name, BufferFields fields,
                      std::vector<std::pair<Reg, Value>> reads,
                      std::vector<std::pair<Reg, Value>> writes) {
    IrInst inst;
    inst.machine.name = name;
    inst.fields = std::move(fields);
    inst.reads = std::move(reads);
    inst.writes = std::move(writes);
    return inst;
}

IrInst MakeImageInst(const char* name, ImageFields fields,
                     std::vector<std::pair<Reg, Value>> reads,
                     std::vector<std::pair<Reg, Value>> writes) {
    IrInst inst;
    inst.machine.name = name;
    inst.fields = std::move(fields);
    inst.reads = std::move(reads);
    inst.writes = std::move(writes);
    return inst;
}

void TestWordEmissionAndComputeModule() {
    const IrProgram program = BuildIr(ComputeScaledAddProgram());
    SpirvEmitOptions options;
    options.stage = SpirvStage::kCompute;
    options.target = SpirvTarget::Generic();
    options.local_size_x = 64u;
    options.storage_io.enabled = true;
    options.storage_io.input_register = Reg::V(0);
    options.storage_io.output_register = Reg::V(1);
    options.storage_io.input_binding = 0u;
    options.storage_io.output_binding = 1u;

    std::vector<uint32_t> words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, words).ok());
    ValidateModule(words, 5u, true);

    std::vector<uint32_t> again;
    SX_REQUIRE(EmitRdna2Spirv(program, options, again).ok());
    SX_REQUIRE(words == again);
    SX_REQUIRE(ModuleHasExecutionMode(words, 17u, 64u));
    SX_REQUIRE(ModuleHasOpcode(words, OpIAdd));
    SX_REQUIRE(ModuleHasOpcode(words, OpAccessChain));
    SX_REQUIRE(ModuleHasOpcode(words, OpLoad));
    SX_REQUIRE(ModuleHasOpcode(words, OpStore));

    // The same program with vertex and fragment stages emits valid graphics
    // entry points with the stage execution mode.
    for (const SpirvStage stage : {SpirvStage::kVertex, SpirvStage::kFragment}) {
        SpirvEmitOptions graphics = options;
        graphics.stage = stage;
        graphics.storage_io = SpirvStorageIo{};
        std::vector<uint32_t> graphics_words;
        SX_REQUIRE(EmitRdna2Spirv(program, graphics, graphics_words).ok());
        const uint32_t model = stage == SpirvStage::kVertex ? 0u : 4u;
        ValidateModule(graphics_words, model, false);
        if (stage == SpirvStage::kFragment) {
            SX_REQUIRE(ModuleHasExecutionModeOnly(graphics_words, 7u));
        }
    }
}

void TestAluAndSubgroupModule() {
    // Integer and float ALU mix built directly over the IR instruction record.
    std::vector<IrInst> insts;
    // v_add_f32 v1, v0, v0
    insts.push_back(MakeValuInst(
        "v_add_f32", Reg::V(1),
        {Operand::Vector(0), Operand::Vector(0)},
        {{Reg::V(0), 0u}}, 1u));
    // v_mul_f32 v2, v1, v0
    insts.push_back(MakeValuInst(
        "v_mul_f32", Reg::V(2),
        {Operand::Vector(1), Operand::Vector(0)},
        {{Reg::V(1), 1u}, {Reg::V(0), 0u}}, 2u));
    // s_abs_i32 s0, s0
    insts.push_back(MakeSopInst(
        "s_abs_i32", Reg::S(0), {Operand::Scalar(0)},
        {{Reg::S(0), 3u}}, 4u));
    // v_min_u32 v3, v2, v0
    insts.push_back(MakeValuInst(
        "v_min_u32", Reg::V(3),
        {Operand::Vector(2), Operand::Vector(0)},
        {{Reg::V(2), 2u}, {Reg::V(0), 0u}}, 5u));
    IrProgram program = ManualProgram(
        std::move(insts), {{Reg::V(0), 0u}, {Reg::S(0), 3u}});
    SpirvEmitOptions options;
    options.target.integer_abs_select = true;
    std::vector<uint32_t> words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, words).ok());
    ValidateModule(words, 5u, false);
    SX_REQUIRE(ModuleHasOpcode(words, OpFAdd));
    SX_REQUIRE(ModuleHasOpcode(words, OpFMul));
    SX_REQUIRE(ModuleHasOpcode(words, OpSelect));
    SX_REQUIRE(ModuleHasOpcode(words, OpSLessThan));
    SX_REQUIRE(ModuleHasOpcode(words, OpULessThan));
    SX_REQUIRE(!ModuleHasOpcode(words, OpShiftRightArithmetic));

    // Subgroup ballot from v_cmpx and shuffle from v_readlane_b32.
    std::vector<IrInst> sub_insts;
    sub_insts.push_back(MakeValuInst(
        "v_cmpx_lt_u32", Reg::S(126),
        {Operand::Vector(0), Operand::Vector(1)},
        {{Reg::V(0), 0u}, {Reg::V(1), 1u}}, 2u));
    sub_insts.push_back(MakeValuInst(
        "v_readlane_b32", Reg::V(2),
        {Operand::Vector(0), Operand::Literal(2u)},
        {{Reg::V(0), 0u}}, 3u));
    IrProgram subgroup = ManualProgram(
        std::move(sub_insts),
        {{Reg::V(0), 0u}, {Reg::V(1), 1u}});
    std::vector<uint32_t> subgroup_words;
    SX_REQUIRE(EmitRdna2Spirv(subgroup, options, subgroup_words).ok());
    ValidateModule(subgroup_words, 5u, false);
    SX_REQUIRE(ModuleHasOpcode(subgroup_words, OpGroupNonUniformBallot));
    SX_REQUIRE(ModuleHasOpcode(subgroup_words, OpGroupNonUniformShuffle));
    SX_REQUIRE(ModuleHasCapability(subgroup_words, 64u));
    SX_REQUIRE(ModuleHasCapability(subgroup_words, 65u));
}

void TestCfgModules() {
    SpirvEmitOptions options;
    std::vector<uint32_t> diamond_words;
    SX_REQUIRE(EmitRdna2Spirv(DiamondProgram(), options, diamond_words).ok());
    ValidateModule(diamond_words, 5u, false);
    SX_REQUIRE(ModuleHasOpcode(diamond_words, OpSelectionMerge));
    SX_REQUIRE(ModuleHasOpcode(diamond_words, OpPhi));
    size_t label_count = 0u;
    for (const ParsedOp& op : ParseOps(diamond_words)) {
        if (op.opcode == OpLabel) ++label_count;
    }
    SX_REQUIRE(label_count >= 4u);

    std::vector<uint32_t> loop_words;
    SX_REQUIRE(EmitRdna2Spirv(LoopProgram(), options, loop_words).ok());
    ValidateModule(loop_words, 5u, false);
    SX_REQUIRE(ModuleHasOpcode(loop_words, OpLoopMerge));
    SX_REQUIRE(ModuleHasOpcode(loop_words, OpPhi));
    SX_REQUIRE(ModuleHasOpcode(loop_words, OpBranchConditional));
}

// Issue #1060: phi type inference and OpBitcast placement.  The module is
// split into emitted function blocks so a test can check where each OpPhi and
// each conversion actually landed.
struct FunctionBlockView {
    uint32_t label = 0;
    std::vector<ParsedOp> ops;
};

std::vector<FunctionBlockView> FunctionBlocks(const std::vector<uint32_t>& words) {
    std::vector<FunctionBlockView> blocks;
    bool in_function = false;
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode == OpFunction) {
            in_function = true;
            continue;
        }
        if (!in_function) continue;
        if (op.opcode == OpFunctionEnd) {
            in_function = false;
            continue;
        }
        if (op.opcode == OpLabel) {
            SX_REQUIRE(op.args.size() == 1u);
            FunctionBlockView block;
            block.label = op.args[0];
            blocks.push_back(std::move(block));
            continue;
        }
        SX_REQUIRE(!blocks.empty());
        blocks.back().ops.push_back(op);
    }
    return blocks;
}

uint32_t DefinedTypeId(const std::vector<uint32_t>& words,
                       uint32_t type_opcode) {
    for (const ParsedOp& op : ParseOps(words)) {
        if (op.opcode == type_opcode && !op.args.empty()) return op.args[0];
    }
    SX_REQUIRE(false);
    return 0u;
}

size_t BlockIndexForLabel(const std::vector<FunctionBlockView>& blocks,
                          uint32_t label) {
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].label == label) return i;
    }
    SX_REQUIRE(false);
    return blocks.size();
}

size_t BlockWithOpcode(const std::vector<FunctionBlockView>& blocks,
                       uint32_t opcode) {
    for (size_t i = 0; i < blocks.size(); ++i) {
        for (const ParsedOp& op : blocks[i].ops) {
            if (op.opcode == opcode) return i;
        }
    }
    SX_REQUIRE(false);
    return blocks.size();
}

struct DefinitionSite {
    size_t block = 0;
    size_t index = 0;
    bool found = false;
};

DefinitionSite FindDefinition(const std::vector<FunctionBlockView>& blocks,
                              uint32_t id) {
    for (size_t b = 0; b < blocks.size(); ++b) {
        for (size_t i = 0; i < blocks[b].ops.size(); ++i) {
            const ParsedOp& op = blocks[b].ops[i];
            const OpInfo info = InfoForOp(op.opcode, op.args);
            if (info.result_index < 0) continue;
            const size_t result_index = static_cast<size_t>(info.result_index);
            if (result_index < op.args.size() && op.args[result_index] == id) {
                return DefinitionSite{b, i, true};
            }
        }
    }
    return DefinitionSite{};
}

bool IsTerminatorOpcode(uint32_t opcode) {
    return opcode == OpBranch || opcode == OpBranchConditional ||
           opcode == OpReturn;
}

// SPIR-V requires every OpPhi of a block to precede every other instruction of
// that block, with nothing interleaved.
void RequireContiguousPhis(const std::vector<FunctionBlockView>& blocks) {
    for (const FunctionBlockView& block : blocks) {
        bool seen_non_phi = false;
        for (const ParsedOp& op : block.ops) {
            if (op.opcode == OpPhi) {
                SX_REQUIRE(!seen_non_phi);
            } else {
                seen_non_phi = true;
            }
        }
    }
}

uint32_t PhiIncomingForLabel(const ParsedOp& phi, uint32_t label) {
    for (size_t k = 2u; k + 1u < phi.args.size(); k += 2u) {
        if (phi.args[k + 1u] == label) return phi.args[k];
    }
    SX_REQUIRE(false);
    return 0u;
}

// Each incoming operand must be defined in the predecessor block the OpPhi
// names, and an OpBitcast that produces one must sit inside that predecessor
// ahead of its terminator.
void RequirePhiIncomingInPredecessor(
    const std::vector<FunctionBlockView>& blocks, size_t phi_block) {
    for (const ParsedOp& op : blocks[phi_block].ops) {
        if (op.opcode != OpPhi) break;
        for (size_t k = 2u; k + 1u < op.args.size(); k += 2u) {
            const uint32_t incoming = op.args[k];
            const uint32_t pred_label = op.args[k + 1u];
            const size_t pred_block = BlockIndexForLabel(blocks, pred_label);
            const DefinitionSite def = FindDefinition(blocks, incoming);
            SX_REQUIRE(def.found);
            SX_REQUIRE(def.block == pred_block);
            if (blocks[pred_block].ops[def.index].opcode == OpBitcast) {
                SX_REQUIRE(!blocks[pred_block].ops.empty());
                SX_REQUIRE(IsTerminatorOpcode(blocks[pred_block].ops.back().opcode));
                SX_REQUIRE(def.index + 1u < blocks[pred_block].ops.size());
            }
        }
    }
}

void TestMixedPhiCoercion() {
    IrProgram program;
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.inputs = {{Reg::V(0), 0u}};

    // Entry: a compare and a branch into the two arms.
    IrBlock entry;
    entry.insts.push_back(MakeSopInst(
        "s_mov_b32", Reg::S(0), {Operand::Literal(1u)}, {}, 1u));
    entry.insts.push_back(MakeSopInst(
        "s_cmp_eq_u32", Reg::Scc(),
        {Operand::Scalar(0), Operand::Scalar(0)}, {{Reg::S(0), 1u}}, 2u));
    entry.insts.push_back(MakeBranchInst("s_cbranch_scc1", 2u));
    entry.exit.kind = Exit::Kind::Branch;
    entry.exit.taken = 1u;
    entry.exit.not_taken = 2u;
    program.blocks.push_back(std::move(entry));

    // Then arm: a float result.
    IrBlock then_block;
    then_block.preds = {0u};
    then_block.insts.push_back(MakeValuInst(
        "v_add_f32", Reg::V(1),
        {Operand::Literal(0x3F800000u), Operand::Literal(0x3F800000u)}, {},
        100u));
    then_block.exit.kind = Exit::Kind::Jump;
    then_block.exit.taken = 3u;
    program.blocks.push_back(std::move(then_block));

    // Else arm: an integer result.
    IrBlock else_block;
    else_block.preds = {0u};
    else_block.insts.push_back(MakeValuInst(
        "v_add_u32", Reg::V(2), {Operand::Literal(4u), Operand::Literal(5u)},
        {}, 101u));
    else_block.exit.kind = Exit::Kind::Jump;
    else_block.exit.taken = 3u;
    program.blocks.push_back(std::move(else_block));

    // Join: a phi that mixes the float and integer arms.  Its canonical type
    // is the integer type, so the float arm must be bitcast in its own block.
    IrBlock join;
    join.preds = {1u, 2u};
    Phi phi;
    phi.reg = Reg::V(1);
    phi.value = 102u;
    phi.args = {100u, 101u};
    join.phis.push_back(phi);
    join.insts.push_back(MakeValuInst(
        "v_mul_f32", Reg::V(3),
        {Operand::Vector(1), Operand::Literal(0x3F800000u)},
        {{Reg::V(1), 102u}}, 103u));
    join.exit.kind = Exit::Kind::End;
    program.blocks.push_back(std::move(join));

    SpirvEmitOptions options;
    std::vector<uint32_t> words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, words).ok());
    ValidateModule(words, 5u, false);

    const std::vector<FunctionBlockView> blocks = FunctionBlocks(words);
    RequireContiguousPhis(blocks);
    const size_t phi_block = BlockWithOpcode(blocks, OpPhi);
    SX_REQUIRE(blocks[phi_block].ops[0].opcode == OpPhi);
    const ParsedOp& emitted_phi = blocks[phi_block].ops[0];
    SX_REQUIRE(emitted_phi.args[0] == DefinedTypeId(words, OpTypeInt));
    RequirePhiIncomingInPredecessor(blocks, phi_block);

    const size_t float_view = BlockWithOpcode(blocks, OpFAdd);
    const uint32_t float_incoming =
        PhiIncomingForLabel(emitted_phi, blocks[float_view].label);
    const DefinitionSite float_def = FindDefinition(blocks, float_incoming);
    SX_REQUIRE(float_def.found);
    SX_REQUIRE(float_def.block == float_view);
    SX_REQUIRE(blocks[float_view].ops[float_def.index].opcode == OpBitcast);

    const size_t int_view = BlockWithOpcode(blocks, OpIAdd);
    const uint32_t int_incoming =
        PhiIncomingForLabel(emitted_phi, blocks[int_view].label);
    const DefinitionSite int_def = FindDefinition(blocks, int_incoming);
    SX_REQUIRE(int_def.found);
    SX_REQUIRE(int_def.block == int_view);
    SX_REQUIRE(blocks[int_view].ops[int_def.index].opcode == OpIAdd);
}

void TestLoopBackedgePhiCoercion() {
    IrProgram program;
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.inputs = {{Reg::V(0), 0u}};

    // Entry: initial integer loop value.
    IrBlock entry;
    entry.insts.push_back(MakeSopInst(
        "s_mov_b32", Reg::S(0), {Operand::Literal(0u)}, {}, 200u));
    entry.exit.kind = Exit::Kind::Jump;
    entry.exit.taken = 1u;
    program.blocks.push_back(std::move(entry));

    // Header: the loop phi mixes the entry integer with the float backedge.
    IrBlock header;
    header.preds = {0u, 2u};
    Phi phi;
    phi.reg = Reg::S(0);
    phi.value = 201u;
    phi.args = {200u, 202u};
    header.phis.push_back(phi);
    header.insts.push_back(MakeSopInst(
        "s_cmp_ge_u32", Reg::Scc(),
        {Operand::Scalar(0), Operand::Literal(4u)}, {{Reg::S(0), 201u}},
        203u));
    header.insts.push_back(MakeBranchInst("s_cbranch_scc1", 203u));
    header.exit.kind = Exit::Kind::Branch;
    header.exit.taken = 3u;
    header.exit.not_taken = 2u;
    program.blocks.push_back(std::move(header));

    // Latch: produces the float value carried back to the integer phi.
    IrBlock latch;
    latch.preds = {1u};
    latch.insts.push_back(MakeValuInst(
        "v_add_f32", Reg::V(1),
        {Operand::Literal(0x3F800000u), Operand::Literal(0x40000000u)}, {},
        202u));
    latch.exit.kind = Exit::Kind::Jump;
    latch.exit.taken = 1u;
    program.blocks.push_back(std::move(latch));

    IrBlock exit_block;
    exit_block.preds = {1u};
    exit_block.insts.push_back(MakeValuInst(
        "v_mov_b32", Reg::V(2), {Operand::Literal(7u)}, {}, 204u));
    exit_block.exit.kind = Exit::Kind::End;
    program.blocks.push_back(std::move(exit_block));

    SpirvEmitOptions options;
    std::vector<uint32_t> words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, words).ok());
    ValidateModule(words, 5u, false);
    SX_REQUIRE(ModuleHasOpcode(words, OpLoopMerge));

    const std::vector<FunctionBlockView> blocks = FunctionBlocks(words);
    RequireContiguousPhis(blocks);
    const size_t phi_block = BlockWithOpcode(blocks, OpPhi);
    SX_REQUIRE(blocks[phi_block].ops[0].opcode == OpPhi);
    const ParsedOp& emitted_phi = blocks[phi_block].ops[0];
    SX_REQUIRE(emitted_phi.args[0] == DefinedTypeId(words, OpTypeInt));
    RequirePhiIncomingInPredecessor(blocks, phi_block);

    // The backedge value is defined in the latch, so its OpBitcast must sit in
    // the latch ahead of the branch back to the header, never beside the phi.
    const size_t latch_view = BlockWithOpcode(blocks, OpFAdd);
    const uint32_t backedge =
        PhiIncomingForLabel(emitted_phi, blocks[latch_view].label);
    const DefinitionSite backedge_def = FindDefinition(blocks, backedge);
    SX_REQUIRE(backedge_def.found);
    SX_REQUIRE(backedge_def.block == latch_view);
    SX_REQUIRE(blocks[latch_view].ops[backedge_def.index].opcode == OpBitcast);
    SX_REQUIRE(blocks[latch_view].ops.back().opcode == OpBranch);

    // The entry value already has the canonical integer type: no conversion.
    const size_t entry_view = BlockWithOpcode(blocks, OpCopyObject);
    const uint32_t entry_incoming =
        PhiIncomingForLabel(emitted_phi, blocks[entry_view].label);
    const DefinitionSite entry_def = FindDefinition(blocks, entry_incoming);
    SX_REQUIRE(entry_def.found);
    SX_REQUIRE(entry_def.block == entry_view);
    SX_REQUIRE(blocks[entry_view].ops[entry_def.index].opcode == OpCopyObject);
}

void TestDriverQuirkFlags() {
    const SpirvTarget generic = SpirvTarget::Generic();
    const SpirvTarget radv = SpirvTarget::Radv();
    const SpirvTarget nvidia = SpirvTarget::Nvidia();
    const SpirvTarget intel = SpirvTarget::Intel();
    SX_REQUIRE(!generic.denormal_preserve && !generic.preserve_nan_payload &&
               !generic.half_float_rtz && !generic.integer_abs_select &&
               !generic.flush_to_zero);
    SX_REQUIRE(radv.denormal_preserve && radv.preserve_nan_payload &&
               !radv.half_float_rtz && !radv.integer_abs_select &&
               !radv.flush_to_zero);
    SX_REQUIRE(nvidia.denormal_preserve && nvidia.preserve_nan_payload &&
               !nvidia.half_float_rtz && nvidia.integer_abs_select &&
               !nvidia.flush_to_zero);
    SX_REQUIRE(!intel.denormal_preserve && !intel.preserve_nan_payload &&
               intel.half_float_rtz && !intel.integer_abs_select &&
               intel.flush_to_zero);

    const IrProgram program = BuildIr(ComputeScaledAddProgram());
    SpirvEmitOptions options;
    options.storage_io.enabled = true;

    std::vector<uint32_t> generic_words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, generic_words).ok());
    SX_REQUIRE(!ModuleHasExecutionMode(generic_words, 4459u, 32u));
    SX_REQUIRE(!ModuleHasExecutionMode(generic_words, 4460u, 32u));
    SX_REQUIRE(!ModuleHasExecutionMode(generic_words, 4462u, 32u));
    SX_REQUIRE(!ModuleHasExecutionMode(generic_words, 4464u, 16u));

    options.target = radv;
    std::vector<uint32_t> radv_words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, radv_words).ok());
    ValidateModule(radv_words, 5u, true);
    SX_REQUIRE(ModuleHasExecutionMode(radv_words, 4459u, 32u));
    SX_REQUIRE(ModuleHasExecutionMode(radv_words, 4462u, 32u));
    SX_REQUIRE(!ModuleHasExecutionMode(radv_words, 4460u, 32u));
    SX_REQUIRE(!ModuleHasExecutionMode(radv_words, 4464u, 16u));

    options.target = intel;
    std::vector<uint32_t> intel_words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, intel_words).ok());
    ValidateModule(intel_words, 5u, true);
    SX_REQUIRE(ModuleHasExecutionMode(intel_words, 4460u, 32u));
    SX_REQUIRE(ModuleHasExecutionMode(intel_words, 4464u, 16u));
    SX_REQUIRE(ModuleHasCapability(intel_words, 9u));
    SX_REQUIRE(!ModuleHasExecutionMode(intel_words, 4459u, 32u));
    SX_REQUIRE(!ModuleHasExecutionMode(intel_words, 4462u, 32u));

    // Flush-to-zero wins over preserve when both flags are set.
    options.target = SpirvTarget{};
    options.target.denormal_preserve = true;
    options.target.flush_to_zero = true;
    std::vector<uint32_t> both_words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, both_words).ok());
    SX_REQUIRE(ModuleHasExecutionMode(both_words, 4460u, 32u));
    SX_REQUIRE(!ModuleHasExecutionMode(both_words, 4459u, 32u));

    // Integer abs select changes the emitted bit sequence.
    std::vector<IrInst> abs_insts;
    abs_insts.push_back(MakeSopInst(
        "s_mov_b32", Reg::S(1), {Operand::Literal(0xFFFFFFFBu)},
        {}, 0u));
    abs_insts.push_back(MakeSopInst(
        "s_abs_i32", Reg::S(0), {Operand::Scalar(1)},
        {{Reg::S(1), 0u}}, 1u));
    const IrProgram abs_program = ManualProgram(std::move(abs_insts));
    SpirvEmitOptions mask_options;
    mask_options.target.integer_abs_select = false;
    std::vector<uint32_t> mask_words;
    SX_REQUIRE(EmitRdna2Spirv(abs_program, mask_options, mask_words).ok());
    ValidateModule(mask_words, 5u, false);
    SX_REQUIRE(ModuleHasOpcode(mask_words, OpShiftRightArithmetic));
    SX_REQUIRE(ModuleHasOpcode(mask_words, OpBitwiseXor));
    SX_REQUIRE(!ModuleHasOpcode(mask_words, OpSelect));

    SpirvEmitOptions select_options;
    select_options.target.integer_abs_select = true;
    std::vector<uint32_t> select_words;
    SX_REQUIRE(EmitRdna2Spirv(abs_program, select_options, select_words).ok());
    ValidateModule(select_words, 5u, false);
    SX_REQUIRE(!ModuleHasOpcode(select_words, OpShiftRightArithmetic));
    SX_REQUIRE(ModuleHasOpcode(select_words, OpSLessThan));
    SX_REQUIRE(ModuleHasOpcode(select_words, OpSelect));
}

void TestLdsBufferImageOps() {
    SpirvEmitOptions options;
    options.resources.lds_dwords = 256u;

    // ds_* LDS operations: workgroup variable, loads/stores, atomic and both
    // barrier forms.
    std::vector<IrInst> lds_insts;
    DsFields write_fields;
    write_fields.addr = Operand::Vector(0);
    write_fields.data = {Operand::Vector(1)};
    lds_insts.push_back(MakeDsInst(
        "ds_write_b32", write_fields,
        {{Reg::V(0), 0u}, {Reg::V(1), 1u}}, {}));
    DsFields read_fields;
    read_fields.addr = Operand::Vector(0);
    read_fields.dst = Operand::Vector(2);
    lds_insts.push_back(MakeDsInst(
        "ds_read_b32", read_fields, {{Reg::V(0), 0u}},
        {{Reg::V(2), 2u}}));
    DsFields atomic_fields;
    atomic_fields.addr = Operand::Vector(0);
    atomic_fields.data = {Operand::Vector(1)};
    atomic_fields.dst = Operand::Vector(3);
    lds_insts.push_back(MakeDsInst(
        "ds_add_rtn_u32", atomic_fields,
        {{Reg::V(0), 0u}, {Reg::V(1), 1u}}, {{Reg::V(3), 3u}}));
    IrInst barrier;
    barrier.machine.name = "s_barrier";
    barrier.fields = SopFields{};
    lds_insts.push_back(barrier);
    IrProgram lds_program = ManualProgram(
        std::move(lds_insts), {{Reg::V(0), 0u}, {Reg::V(1), 1u}});
    std::vector<uint32_t> lds_words;
    SX_REQUIRE(EmitRdna2Spirv(lds_program, options, lds_words).ok());
    ValidateModule(lds_words, 5u, false);
    SX_REQUIRE(ModuleHasStorageClassVariable(lds_words, 4u));
    SX_REQUIRE(ModuleHasOpcode(lds_words, OpTypeArray));
    SX_REQUIRE(ModuleHasOpcode(lds_words, OpAccessChain));
    SX_REQUIRE(ModuleHasOpcode(lds_words, OpLoad));
    SX_REQUIRE(ModuleHasOpcode(lds_words, OpStore));
    SX_REQUIRE(ModuleHasOpcode(lds_words, OpAtomicIAdd));
    SX_REQUIRE(ModuleHasOpcode(lds_words, OpMemoryBarrier));
    SX_REQUIRE(ModuleHasOpcode(lds_words, OpControlBarrier));

    // buffer_load/store/atomic over a storage buffer.
    std::vector<IrInst> buffer_insts;
    BufferFields load_fields;
    load_fields.data = Operand::Vector(1);
    load_fields.addr = Operand::Vector(0);
    load_fields.rsrc = Operand::Scalar(8);
    load_fields.soffset = Operand::Scalar(12);
    load_fields.offen = true;
    buffer_insts.push_back(MakeBufferInst(
        "buffer_load_dword", load_fields,
        {{Reg::V(0), 0u}, {Reg::S(8), 2u}, {Reg::S(12), 3u}},
        {{Reg::V(1), 4u}}));
    BufferFields store_fields;
    store_fields.data = Operand::Vector(1);
    store_fields.addr = Operand::Vector(0);
    store_fields.rsrc = Operand::Scalar(8);
    store_fields.soffset = Operand::Scalar(12);
    store_fields.offen = true;
    buffer_insts.push_back(MakeBufferInst(
        "buffer_store_dword", store_fields,
        {{Reg::V(0), 0u}, {Reg::V(1), 1u}, {Reg::S(8), 2u},
         {Reg::S(12), 3u}},
        {}));
    BufferFields atomic_buf_fields;
    atomic_buf_fields.data = Operand::Vector(1);
    atomic_buf_fields.addr = Operand::Vector(0);
    atomic_buf_fields.rsrc = Operand::Scalar(8);
    atomic_buf_fields.soffset = Operand::Scalar(12);
    atomic_buf_fields.offen = true;
    buffer_insts.push_back(MakeBufferInst(
        "buffer_atomic_add", atomic_buf_fields,
        {{Reg::V(0), 0u}, {Reg::V(1), 1u}, {Reg::S(8), 2u},
         {Reg::S(12), 3u}},
        {{Reg::V(2), 5u}}));
    IrProgram buffer_program = ManualProgram(
        std::move(buffer_insts),
        {{Reg::V(0), 0u}, {Reg::V(1), 1u}, {Reg::S(8), 2u},
         {Reg::S(12), 3u}});
    std::vector<uint32_t> buffer_words;
    SX_REQUIRE(EmitRdna2Spirv(buffer_program, options, buffer_words).ok());
    ValidateModule(buffer_words, 5u, false);
    SX_REQUIRE(ModuleHasStorageClassVariable(buffer_words, 12u));
    SX_REQUIRE(ModuleHasOpcode(buffer_words, OpLoad));
    SX_REQUIRE(ModuleHasOpcode(buffer_words, OpStore));
    SX_REQUIRE(ModuleHasOpcode(buffer_words, OpAtomicIAdd));

    // image_load/store/sample/gather: OpImageRead, OpImageWrite,
    // OpImageSampleImplicitLod and OpImageFetch.
    std::vector<IrInst> image_insts;
    ImageFields image_load_fields;
    image_load_fields.data = Operand::Vector(1);
    image_load_fields.addr = {Operand::Vector(0), Operand::Vector(5)};
    image_load_fields.rsrc = Operand::Scalar(8);
    image_insts.push_back(MakeImageInst(
        "image_load", image_load_fields,
        {{Reg::V(0), 0u}, {Reg::V(5), 1u}, {Reg::S(8), 2u}},
        {{Reg::V(1), 10u}}));
    ImageFields image_store_fields;
    image_store_fields.data = Operand::Vector(1);
    image_store_fields.addr = {Operand::Vector(0), Operand::Vector(5)};
    image_store_fields.rsrc = Operand::Scalar(8);
    image_insts.push_back(MakeImageInst(
        "image_store", image_store_fields,
        {{Reg::V(0), 0u}, {Reg::V(5), 1u}, {Reg::V(1), 4u},
         {Reg::S(8), 2u}},
        {}));
    ImageFields image_sample_fields;
    image_sample_fields.data = Operand::Vector(2);
    image_sample_fields.addr = {Operand::Vector(0), Operand::Vector(5)};
    image_sample_fields.rsrc = Operand::Scalar(8);
    image_sample_fields.sampler = Operand::Scalar(10);
    image_insts.push_back(MakeImageInst(
        "image_sample", image_sample_fields,
        {{Reg::V(0), 0u}, {Reg::V(5), 1u}, {Reg::S(8), 2u},
         {Reg::S(10), 3u}},
        {{Reg::V(2), 11u}}));
    ImageFields image_gather_fields;
    image_gather_fields.data = Operand::Vector(3);
    image_gather_fields.addr = {Operand::Vector(0), Operand::Vector(5)};
    image_gather_fields.rsrc = Operand::Scalar(8);
    image_insts.push_back(MakeImageInst(
        "image_gather4", image_gather_fields,
        {{Reg::V(0), 0u}, {Reg::V(5), 1u}, {Reg::S(8), 2u}},
        {{Reg::V(3), 12u}}));
    IrProgram image_program = ManualProgram(
        std::move(image_insts),
        {{Reg::V(0), 0u}, {Reg::V(5), 1u}, {Reg::S(8), 2u},
         {Reg::S(10), 3u}, {Reg::V(1), 4u}, {Reg::V(2), 5u},
         {Reg::V(3), 6u}});
    std::vector<uint32_t> image_words;
    SX_REQUIRE(EmitRdna2Spirv(image_program, options, image_words).ok());
    ValidateModule(image_words, 5u, false);
    SX_REQUIRE(ModuleHasOpcode(image_words, OpTypeImage));
    SX_REQUIRE(ModuleHasOpcode(image_words, OpTypeSampler));
    SX_REQUIRE(ModuleHasOpcode(image_words, OpTypeSampledImage));
    SX_REQUIRE(ModuleHasOpcode(image_words, OpSampledImage));
    SX_REQUIRE(ModuleHasOpcode(image_words, OpImageRead));
    SX_REQUIRE(ModuleHasOpcode(image_words, OpImageWrite));
    SX_REQUIRE(ModuleHasOpcode(image_words, OpImageSampleImplicitLod));
    SX_REQUIRE(ModuleHasOpcode(image_words, OpImageFetch));
}

void TestExtendedStages() {
    const IrProgram program = BuildIr(ComputeScaledAddProgram());
    struct StageCase {
        SpirvStage stage;
        uint32_t model;
        uint32_t capability;
    };
    const StageCase cases[] = {
        {SpirvStage::kHull, 1u, 3u},
        {SpirvStage::kDomain, 2u, 3u},
        {SpirvStage::kGeometry, 3u, 2u},
        {SpirvStage::kMesh, 5365u, 5283u},
        {SpirvStage::kTask, 5364u, 5283u},
    };
    for (const StageCase& test_case : cases) {
        SpirvEmitOptions options;
        options.stage = test_case.stage;
        options.local_size_x = 32u;
        std::vector<uint32_t> words;
        SX_REQUIRE(EmitRdna2Spirv(program, options, words).ok());
        ValidateModule(words, test_case.model, false);
        SX_REQUIRE(ModuleHasCapability(words, test_case.capability));
        if (test_case.stage == SpirvStage::kMesh ||
            test_case.stage == SpirvStage::kTask) {
            SX_REQUIRE(ModuleHasExtension(words, "SPV_EXT_mesh_shader"));
            SX_REQUIRE(ModuleHasExecutionMode(words, 17u, 32u));
        }
        if (test_case.stage == SpirvStage::kMesh) {
            SX_REQUIRE(ModuleHasExecutionModeOnly(words, 26u));
            SX_REQUIRE(ModuleHasExecutionModeOnly(words, 5270u));
        }
    }
}

void TestRayQueryLowering() {
    std::vector<std::pair<Reg, Value>> reads;
    for (uint32_t i = 0; i < 9u; ++i) {
        reads.emplace_back(Reg::V(static_cast<uint8_t>(i)), i);
    }
    reads.emplace_back(Reg::S(8), 9u);
    ImageFields fields;
    fields.data = Operand::Vector(4);
    fields.rsrc = Operand::Scalar(8);
    for (uint32_t i = 0; i < 9u; ++i) {
        fields.addr.push_back(Operand::Vector(static_cast<uint8_t>(i)));
    }
    std::vector<std::pair<Reg, Value>> writes;
    for (uint32_t i = 0; i < 4u; ++i) {
        writes.emplace_back(Reg::V(static_cast<uint8_t>(4u + i)), 20u + i);
    }
    std::vector<IrInst> insts;
    insts.push_back(MakeImageInst("image_bvh_intersect_ray", fields,
                                  std::move(reads), std::move(writes)));
    IrProgram program = ManualProgram(std::move(insts), {{Reg::S(8), 9u}});

    SpirvEmitOptions options;
    options.ray_query = true;
    std::vector<uint32_t> words;
    SX_REQUIRE(EmitRdna2Spirv(program, options, words).ok());
    ValidateModule(words, 5u, false);
    SX_REQUIRE(ModuleHasCapability(words, 4472u));
    SX_REQUIRE(ModuleHasExtension(words, "SPV_KHR_ray_query"));
    SX_REQUIRE(ModuleHasOpcode(words, OpTypeRayQueryKHR));
    SX_REQUIRE(ModuleHasOpcode(words, OpTypeAccelerationStructureKHR));
    SX_REQUIRE(ModuleHasOpcode(words, OpRayQueryInitializeKHR));
    SX_REQUIRE(ModuleHasOpcode(words, OpRayQueryProceedKHR));
    SX_REQUIRE(ModuleHasOpcode(words, OpRayQueryGetIntersectionTypeKHR));

    SpirvEmitOptions disabled;
    std::vector<uint32_t> refused;
    SX_REQUIRE(!EmitRdna2Spirv(program, disabled, refused).ok());
}

void TestRefusals() {
    IrProgram empty;
    std::vector<uint32_t> words;
    SpirvEmitOptions options;
    SX_REQUIRE(!EmitRdna2Spirv(empty, options, words).ok());

    IrProgram program = BuildIr(ComputeScaledAddProgram());
    options.local_size_x = 0u;
    SX_REQUIRE(!EmitRdna2Spirv(program, options, words).ok());
    options = SpirvEmitOptions{};
    options.stage = SpirvStage::kVertex;
    options.storage_io.enabled = true;
    SX_REQUIRE(!EmitRdna2Spirv(program, options, words).ok());

    std::vector<IrInst> bad_insts;
    bad_insts.push_back(MakeValuInst(
        "unsupported_op", Reg::V(1), {Operand::Vector(0)},
        {{Reg::V(0), 0u}}, 1u));
    IrProgram bad = ManualProgram(std::move(bad_insts), {{Reg::V(0), 0u}});
    options = SpirvEmitOptions{};
    SX_REQUIRE(!EmitRdna2Spirv(bad, options, words).ok());
}

#if defined(_WIN32)
constexpr uint32_t kBufferUsageStorage = 0x00000020u;
constexpr uint32_t kDescriptorTypeStorageBuffer = 7u;
constexpr uint32_t kShaderStageCompute = 0x00000020u;

[[maybe_unused]] constexpr const char* kTestName = "test_rdna2_spirv";

// The live dispatch is one part of a test whose emitter checks are device-free;
// a host with no Vulkan device records the skipped part and the run closes with
// the summary line.
bool TestLiveComputeDispatch() {
    const IrProgram program = BuildIr(ComputeScaledAddProgram());
    SpirvEmitOptions options;
    options.stage = SpirvStage::kCompute;
    options.target = SpirvTarget::Generic();
    options.local_size_x = 64u;
    options.storage_io.enabled = true;
    options.storage_io.input_register = Reg::V(0);
    options.storage_io.output_register = Reg::V(1);
    options.storage_io.input_binding = 0u;
    options.storage_io.output_binding = 1u;
    std::vector<uint32_t> spirv;
    SX_REQUIRE(EmitRdna2Spirv(program, options, spirv).ok());
    ValidateModule(spirv, 5u, true);

    blackwall::VulkanBackend vk;
    const Status init = vk.Initialize();
    if (!init.ok()) {
        blackwall::test::ReportSkippedPart(kTestName, "live-compute-dispatch", init.message);
        return false;
    }

    constexpr uint32_t kElementCount = 256u;
    constexpr uint64_t kByteSize = kElementCount * sizeof(uint32_t);
    std::vector<uint32_t> input(kElementCount);
    for (uint32_t i = 0; i < kElementCount; ++i) input[i] = i * 5u + 1u;

    blackwall::VulkanBackend::BufferDesc input_desc;
    input_desc.size = kByteSize;
    input_desc.usage = kBufferUsageStorage;
    input_desc.host_visible = true;
    input_desc.device_local = false;
    blackwall::VulkanBackend::Buffer input_buffer;
    SX_REQUIRE(vk.CreateBuffer(input_desc, input_buffer).ok());
    SX_REQUIRE(input_buffer.Write(input.data(), kByteSize));

    blackwall::VulkanBackend::BufferDesc output_desc;
    output_desc.size = kByteSize;
    output_desc.usage = kBufferUsageStorage;
    output_desc.host_visible = false;
    output_desc.device_local = true;
    blackwall::VulkanBackend::Buffer output_buffer;
    SX_REQUIRE(vk.CreateBuffer(output_desc, output_buffer).ok());

    blackwall::VulkanBackend::BufferDesc readback_desc;
    readback_desc.size = kByteSize;
    readback_desc.usage = 0u;
    readback_desc.host_visible = true;
    readback_desc.device_local = false;
    blackwall::VulkanBackend::Buffer readback_buffer;
    SX_REQUIRE(vk.CreateBuffer(readback_desc, readback_buffer).ok());

    std::vector<blackwall::VulkanBackend::DescriptorBinding> bindings(2u);
    for (uint32_t i = 0; i < 2u; ++i) {
        bindings[i].binding = i;
        bindings[i].count = 1u;
        bindings[i].descriptor_type = kDescriptorTypeStorageBuffer;
        bindings[i].stages = kShaderStageCompute;
    }
    blackwall::VulkanBackend::DescriptorSetLayout set_layout;
    SX_REQUIRE(vk.CreateDescriptorSetLayout(bindings, set_layout).ok());
    blackwall::VulkanBackend::DescriptorPool pool;
    SX_REQUIRE(vk.CreateDescriptorPool(1u, bindings, pool).ok());
    blackwall::VulkanBackend::DescriptorSet set;
    SX_REQUIRE(vk.AllocateDescriptorSet(pool, set_layout, set).ok());
    SX_REQUIRE(vk.WriteDescriptorBuffer(set, 0u, 0u, input_buffer, 0u, kByteSize).ok());
    SX_REQUIRE(vk.WriteDescriptorBuffer(set, 1u, 0u, output_buffer, 0u, kByteSize).ok());

    blackwall::VulkanBackend::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.compute_spirv = spirv;
    blackwall::VulkanBackend::Pipeline pipeline;
    const Status pipe_status =
        vk.CreateComputePipeline(pipeline_desc, set_layout, pipeline);
    if (!pipe_status.ok()) {
        blackwall::test::ReportSkippedPart(kTestName, "live-compute-dispatch-pipeline",
                                           pipe_status.message);
        vk.Shutdown();
        return false;
    }

    // The structured diamond and loop modules are also accepted by the device
    // driver, beside the device-free dominance checks above.
    for (const char* name : {"diamond", "loop"}) {
        IrProgram cfg_program = std::strcmp(name, "diamond") == 0
                                    ? DiamondProgram()
                                    : LoopProgram();
        SpirvEmitOptions cfg_options;
        cfg_options.stage = SpirvStage::kCompute;
        cfg_options.local_size_x = 1u;
        std::vector<uint32_t> cfg_spirv;
        SX_REQUIRE(EmitRdna2Spirv(cfg_program, cfg_options, cfg_spirv).ok());
        ValidateModule(cfg_spirv, 5u, false);
        blackwall::VulkanBackend::GraphicsPipelineDesc cfg_desc;
        cfg_desc.compute_spirv = cfg_spirv;
        blackwall::VulkanBackend::Pipeline cfg_pipeline;
        const Status cfg_status =
            vk.CreateComputePipeline(cfg_desc, set_layout, cfg_pipeline);
        if (!cfg_status.ok()) {
            blackwall::test::ReportSkippedPart(kTestName, std::string("live-") + name + "-pipeline",
                                               cfg_status.message);
            vk.Shutdown();
            return false;
        }
    }

    blackwall::VulkanBackend::CommandList list;
    SX_REQUIRE(vk.BeginCommandList(list).ok());
    vk.CmdBindPipeline(list, pipeline);
    vk.CmdBindDescriptorSets(list, pipeline, set_layout, set, 0u);
    vk.CmdDispatch(list, kElementCount / 64u, 1u, 1u);
    vk.CmdTransitionBuffer(list, output_buffer,
                           blackwall::gpu::vk::ResourceState::kUnorderedAccess,
                           blackwall::gpu::vk::ResourceState::kCopySource);
    vk.CmdCopyBuffer(list, output_buffer, readback_buffer, 0u, 0u, kByteSize);
    SX_REQUIRE(vk.EndCommandList(list).ok());
    SX_REQUIRE(vk.SubmitAndWait(list).ok());

    const void* mapped = readback_buffer.Map();
    SX_REQUIRE(mapped != nullptr);
    const auto* results = static_cast<const uint32_t*>(mapped);
    for (uint32_t i = 0; i < kElementCount; ++i) {
        SX_REQUIRE(results[i] == input[i] * 3u + 7u);
    }
    readback_buffer.Unmap();
    vk.Shutdown();
    std::cout << "[PASS] live compute dispatch: " << kElementCount
              << " elements read back from the emitted SPIR-V module\n";
    return true;
}
#endif

}  // namespace

int main() {
    // The emitter checks below are device-free and always run.
    TestWordEmissionAndComputeModule();
    TestAluAndSubgroupModule();
    TestCfgModules();
    TestMixedPhiCoercion();
    TestLoopBackedgePhiCoercion();
    TestDriverQuirkFlags();
    TestLdsBufferImageOps();
    TestExtendedStages();
    TestRayQueryLowering();
    TestRefusals();
#if defined(_WIN32)
    if (!TestLiveComputeDispatch()) {
        blackwall::test::ReportSkipSummary(kTestName, 10u, 1u);
    }
#endif
    std::puts("test_rdna2_spirv: all checks passed");
    return 0;
}
