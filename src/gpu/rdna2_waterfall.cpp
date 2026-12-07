// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_waterfall.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>

#include "blackwall/gpu/rdna2_isa.h"

namespace blackwall::rdna2 {

namespace {

// How far up a value's definitions the search for the peeled index follows.
constexpr size_t kDerivationBudget = 64;

std::string_view NameOf(const IrInst& inst) {
    return inst.machine.name != nullptr ? std::string_view(inst.machine.name)
                                       : std::string_view{};
}

// The SSA value an operand reads, or `kNoValue`.
Value ReadValue(const IrInst& inst, const Operand& op) {
    switch (op.kind) {
        case Operand::Kind::Scalar:
            for (const auto& [reg, value] : inst.reads) {
                if (reg.kind == Reg::Kind::S && reg.index == op.code) return value;
            }
            return kNoValue;
        case Operand::Kind::Vector:
            for (const auto& [reg, value] : inst.reads) {
                if (reg.kind == Reg::Kind::V && reg.index == op.code) return value;
            }
            return kNoValue;
        default:
            return kNoValue;
    }
}

// Every SSA value's defining instruction, so a value can be traced back to the
// registers it came from.
using DefMap = std::unordered_map<Value, const IrInst*>;

void BuildDefMap(const IrProgram& program, DefMap& defs) {
    defs.clear();
    for (const auto& block : program.blocks) {
        for (const auto& inst : block.insts) {
            for (const auto& [reg, value] : inst.writes) {
                (void)reg;
                defs.emplace(value, &inst);
            }
        }
    }
}

// Whether `value` is `target`, or comes from it through a chain of definitions:
// the peeled index reaches a descriptor load's offset through a shift or an add,
// not directly.
bool DerivesFrom(Value value, Value target, const DefMap& defs) {
    if (value == kNoValue || target == kNoValue) return false;
    std::vector<Value> work = {value};
    std::vector<Value> seen;
    size_t budget = kDerivationBudget;
    while (!work.empty() && budget != 0u) {
        const Value v = work.back();
        work.pop_back();
        if (v == target) return true;
        if (v == kNoValue) continue;
        if (std::find(seen.begin(), seen.end(), v) != seen.end()) continue;
        seen.push_back(v);
        --budget;
        const auto it = defs.find(v);
        if (it == defs.end()) continue;
        for (const auto& [reg, read] : it->second->reads) {
            (void)reg;
            if (read != kNoValue) work.push_back(read);
        }
    }
    return false;
}

// The EXEC save of the idiom: `s_or_saveexec_b64` and the other `*saveexec*`
// forms keep the wave's incoming mask in a scalar pair, so the loop can put the
// mask back when it is done.
bool SavesExec(std::string_view name) {
    return name.find("saveexec") != std::string_view::npos;
}

// The EXEC clear of the idiom: the lanes just served drop out of
// `s_andn2_b64 exec, exec, <the compare>`.  The `andn1` and in-place
// `*_saveexec_*` forms do the same thing.
bool ClearsExec(std::string_view name) {
    static constexpr const char* kClears[] = {
        "s_andn2_b64",          "s_andn2_b32",          "s_andn1_b64",
        "s_andn1_b32",          "s_andn2_saveexec_b64", "s_andn2_saveexec_b32",
        "s_andn1_saveexec_b64", "s_andn1_saveexec_b32",
    };
    for (const char* c : kClears) {
        if (name == c) return true;
    }
    return false;
}

// Whether the instruction writes EXEC itself, which is how the save and clear
// forms are told from the same mnemonics on another register pair.
bool WritesExec(const IrInst& inst) {
    for (const auto& [reg, value] : inst.writes) {
        (void)value;
        if (reg.kind == Reg::Kind::S && reg.index == kOperandExec) return true;
    }
    return false;
}

// The `v_readfirstlane_b32` of `block`: `lane_index` is the SSA value of the
// VGPR it peels and `first_lane` the scalar value it peels into.
bool FindPeel(const IrBlock& block, Value& lane_index, Value& first_lane) {
    for (const auto& inst : block.insts) {
        if (NameOf(inst) != "v_readfirstlane_b32") continue;
        const auto* valu = std::get_if<ValuFields>(&inst.fields);
        if (valu == nullptr || valu->src.empty() || inst.writes.empty()) continue;
        if (valu->src[0].kind != Operand::Kind::Vector) continue;
        lane_index = ReadValue(inst, valu->src[0]);
        if (lane_index == kNoValue) continue;
        first_lane = inst.writes.front().second;
        return true;
    }
    return false;
}

// Notes the descriptor `kind` at `slot` as one the peeled index selected, and
// answers whether it was one.
bool NoteDescriptor(std::vector<WaterfallDescriptor>& descriptors, uint8_t kind, uint32_t slot) {
    for (auto& descriptor : descriptors) {
        if (descriptor.slot != slot) continue;
        if (descriptor.kind == 0xFFu) descriptor.kind = kind;
        return true;
    }
    return false;
}

// What the instruction's access does with a descriptor the loop selected.
void ClassifyAccess(const IrInst& inst, std::vector<WaterfallDescriptor>& descriptors,
                    uint32_t& accesses) {
    const std::string_view name = NameOf(inst);
    if (const auto* buf = std::get_if<BufferFields>(&inst.fields)) {
        // A descriptor operand's code is the SGPR its range starts at.
        const bool writes = name.find("_store_") != std::string_view::npos ||
                            name.starts_with("buffer_atomic_");
        if (NoteDescriptor(descriptors, writes ? 1u : 0u, buf->rsrc.code)) {
            accesses |= kWaterfallBufferAccess;
        }
        return;
    }
    if (const auto* img = std::get_if<ImageFields>(&inst.fields)) {
        const bool writes = name.starts_with("image_store") ||
                            name.starts_with("image_atomic_");
        if (NoteDescriptor(descriptors, writes ? 1u : 0u, img->rsrc.code)) {
            accesses |= kWaterfallTextureAccess;
        }
        if (img->sampler.has_value() &&
            NoteDescriptor(descriptors, 3u, img->sampler->code)) {
            accesses |= kWaterfallSamplerAccess;
        }
    }
}

}  // namespace

bool WaterfallLoop::Contains(size_t block) const {
    return std::binary_search(blocks.begin(), blocks.end(), block);
}

bool WaterfallLoop::References(uint8_t kind, uint32_t slot) const {
    for (const auto& descriptor : descriptors) {
        if (descriptor.slot == slot && descriptor.kind == kind) return true;
    }
    return false;
}

bool WaterfallLoop::IndexesSamplerHeap() const {
    for (const auto& descriptor : descriptors) {
        if (descriptor.kind == 3u) return true;
    }
    return false;
}

const WaterfallLoop* WaterfallReport::LoopOfBlock(size_t block) const {
    for (const auto& loop : loops) {
        if (loop.Contains(block)) return &loop;
    }
    return nullptr;
}

const WaterfallLoop* WaterfallReport::LoopOfFirstLane(Value value) const {
    if (value == kNoValue) return nullptr;
    for (const auto& loop : loops) {
        if (loop.first_lane == value) return &loop;
    }
    return nullptr;
}

bool WaterfallReport::IndexesHeap(WaterfallHeap heap) const {
    for (const auto& loop : loops) {
        if (heap == WaterfallHeap::Sampler ? loop.IndexesSamplerHeap() : !loop.descriptors.empty()) {
            return true;
        }
    }
    return false;
}

Status RecognizeWaterfallLoops(const IrProgram& program, const ControlFlow& control_flow,
                               WaterfallReport& out) {
    out.loops.clear();
    DefMap defs;
    BuildDefMap(program, defs);

    // Every natural loop of the program, in the order the structuring lists
    // them: an inner loop follows the loop around it, and a body is claimed
    // once — the outermost loop that holds it lifts it.
    for (const auto& region : control_flow.loops) {
        if (region.header == kNoBlock || region.latches.empty()) continue;

        Value lane_index = kNoValue;
        Value first_lane = kNoValue;
        if (!FindPeel(program.blocks[region.header], lane_index, first_lane)) continue;

        // The back edge has to be the `s_cbranch_execnz` the idiom ends with:
        // the loop comes back while a lane is still waiting for its index.
        size_t latch = kNoBlock;
        for (size_t candidate : region.latches) {
            if (candidate == kNoBlock || candidate >= program.blocks.size()) continue;
            const IrBlock& block = program.blocks[candidate];
            if (block.exit.kind != Exit::Kind::Branch) continue;
            if (block.exit.taken != region.header) continue;
            if (block.insts.empty()) continue;
            if (NameOf(block.insts.back()) != "s_cbranch_execnz") continue;
            latch = candidate;
            break;
        }
        if (latch == kNoBlock) continue;

        // The descriptors the peeled index selects: a descriptor load
        // (`s_load_dwordx4` and friends) whose offset that value reaches.  The
        // register range the load fills is the one the body's access names.
        std::vector<WaterfallDescriptor> descriptors;
        bool saves = false;
        bool clears = false;
        for (size_t b : region.blocks) {
            if (b >= program.blocks.size()) continue;
            for (const auto& inst : program.blocks[b].insts) {
                const std::string_view name = NameOf(inst);
                if (SavesExec(name) && WritesExec(inst)) saves = true;
                if (ClearsExec(name) && WritesExec(inst)) clears = true;
                const auto* smem = std::get_if<SmemFields>(&inst.fields);
                if (smem == nullptr || !smem->data.has_value()) continue;
                if (name.find("_load_") == std::string_view::npos) continue;
                const bool selected =
                    DerivesFrom(ReadValue(inst, smem->soffset), first_lane, defs) ||
                    DerivesFrom(ReadValue(inst, smem->base), first_lane, defs);
                if (!selected) continue;
                descriptors.push_back(WaterfallDescriptor{0xFFu, smem->data->code});
            }
        }
        // A compiler saves the wave's mask just before the loop rather than in
        // its header, so the save is looked for there as well.
        if (!saves && region.preheader != kNoBlock && region.preheader < program.blocks.size()) {
            for (const auto& inst : program.blocks[region.preheader].insts) {
                if (SavesExec(NameOf(inst)) && WritesExec(inst)) saves = true;
            }
        }
        if (descriptors.empty()) continue;

        uint32_t accesses = 0;
        for (size_t b : region.blocks) {
            if (b >= program.blocks.size()) continue;
            for (const auto& inst : program.blocks[b].insts) {
                ClassifyAccess(inst, descriptors, accesses);
            }
        }
        // A descriptor nothing accesses is not what the loop iterates over.
        descriptors.erase(
            std::remove_if(descriptors.begin(), descriptors.end(),
                           [](const WaterfallDescriptor& d) { return d.kind == 0xFFu; }),
            descriptors.end());

        // All four tokens of the idiom, and a descriptor for the index to
        // select: without one the loop is left as it stands.
        if (!saves || !clears || accesses == 0u || descriptors.empty()) continue;

        WaterfallLoop loop{};
        loop.header = region.header;
        loop.latch = latch;
        loop.exit = program.blocks[latch].exit.not_taken;
        loop.blocks = region.blocks;
        loop.lane_index = lane_index;
        loop.first_lane = first_lane;
        loop.descriptors = std::move(descriptors);
        loop.accesses = accesses;
        out.loops.push_back(std::move(loop));
    }

    return Status::Ok();
}

}  // namespace blackwall::rdna2
