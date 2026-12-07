// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F4 (#82): the waterfall loop a bindless RDNA2 shader walks one lane at a
// time, recognised and collapsed to the single pass a shader model 6.6 module
// can run with a non-uniform heap index.
//
// The recognition is over the SSA IR and the structuring, so what a loop has to
// look like is written down once (see `rdna2_waterfall.h`) and checked against
// the decoded instructions themselves rather than against a text pattern.  The
// collapse is the smallest rewrite that removes the loop: the back edge goes to
// the loop's exit, the block it came from stops being a predecessor of the
// header, and the values the header carries in phis are read from outside the
// loop only.

#include "blackwall/gpu/rdna2_waterfall.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

namespace blackwall::rdna2 {

namespace {

std::string_view NameOf(const Instruction& machine) {
    return machine.name ? std::string_view(machine.name) : std::string_view{};
}

/// Whether `inst` writes a dword of the execution mask.
bool WritesExec(const IrInst& inst) {
    for (const auto& [reg, value] : inst.writes) {
        (void)value;
        if (reg.kind == Reg::Kind::S && reg.index == kOperandExec) return true;
    }
    return false;
}

/// The registers an access names as its descriptors: the resource's, and the
/// sampler's when the access has one.  A descriptor is four SGPRs, so the
/// register an access names is the one the lowering calls the descriptor's slot
/// times four.  0xFF stands for "none".
void DescriptorRegistersOf(const IrInst& inst, uint8_t& out_resource, uint8_t& out_sampler) {
    out_resource = 0xFFu;
    out_sampler = 0xFFu;
    if (const auto* buf = std::get_if<BufferFields>(&inst.fields)) {
        if (buf->rsrc.kind != Operand::Kind::Scalar) return;
        out_resource = buf->rsrc.code;
    } else if (const auto* img = std::get_if<ImageFields>(&inst.fields)) {
        if (img->sampler.has_value() && img->sampler->kind == Operand::Kind::Scalar) {
            out_sampler = img->sampler->code;
        }
        if (img->rsrc.kind != Operand::Kind::Scalar) return;
        out_resource = img->rsrc.code;
    } else if (const auto* smem = std::get_if<SmemFields>(&inst.fields)) {
        if (smem->base.kind != Operand::Kind::Scalar) return;
        out_resource = smem->base.code;
    }
}

/// Whether `inst` is a constant-buffer access, which keeps its own lowering.
bool IsConstantBufferAccess(const IrInst& inst) {
    return std::get_if<SmemFields>(&inst.fields) != nullptr;
}

bool Contains(const std::vector<uint8_t>& regs, uint8_t reg) {
    return std::find(regs.begin(), regs.end(), reg) != regs.end();
}

/// The blocks `block` can go on to, in the order its exit names them.
void AppendSuccessors(const IrBlock& block, std::vector<size_t>& out) {
    switch (block.exit.kind) {
        case Exit::Kind::Jump:
            out.push_back(block.exit.taken);
            break;
        case Exit::Kind::Branch:
            out.push_back(block.exit.taken);
            out.push_back(block.exit.not_taken);
            break;
        case Exit::Kind::End:
        case Exit::Kind::Indirect:
            break;
    }
}

/// Whether `a` dominates `b` on the dominator tree `dominator` describes.
bool Dominates(const std::vector<size_t>& dominator, size_t a, size_t b) {
    size_t block = b;
    for (size_t step = 0; step <= dominator.size(); ++step) {
        if (block == a) return true;
        if (block == kNoBlock || block >= dominator.size()) return false;
        const size_t next = dominator[block];
        if (next == block) return false;
        block = next;
    }
    return false;
}

/// Whether `loop` is a waterfall: a body that
/// saves and narrows the mask and drops the served lanes, one divergent back
/// edge taken on that mask and one exit, and at least one access whose resource
/// or sampler descriptor is the value that was read.
bool RecognizeLoop(const IrProgram& program, const ControlFlow& control_flow, const LoopRegion& loop,
                   WaterfallLoop& out) {
    size_t readfirst_block = kNoBlock;
    size_t readfirst_inst = 0;
    size_t readfirst_count = 0;
    uint8_t index_sgpr = 0;
    uint8_t index_vgpr = 0;
    bool has_saveexec = false;
    bool has_drop = false;
    size_t back_edge = kNoBlock;
    std::vector<size_t> outside_targets;

    for (size_t b : loop.blocks) {
        const IrBlock& block = program.blocks[b];
        for (size_t i = 0; i < block.insts.size(); ++i) {
            const IrInst& inst = block.insts[i];
            const std::string_view name = NameOf(inst.machine);
            if (name == "v_readfirstlane_b32") {
                const auto* valu = std::get_if<ValuFields>(&inst.fields);
                if (valu == nullptr || valu->src.empty() || !valu->dst.has_value()) continue;
                if (valu->src[0].kind != Operand::Kind::Vector) continue;
                if (valu->dst->kind != Operand::Kind::Scalar) continue;
                if (valu->dst->code == kOperandNull || valu->dst->code == kOperandExec) continue;
                ++readfirst_count;
                readfirst_block = b;
                readfirst_inst = i;
                index_sgpr = valu->dst->code;
                index_vgpr = valu->src[0].code;
            } else if (name.find("saveexec") != std::string_view::npos) {
                if (WritesExec(inst)) has_saveexec = true;
            } else if (name == "s_andn2_b64" || name == "s_andn2_b32") {
                if (WritesExec(inst)) has_drop = true;
            }
        }

        std::vector<size_t> successors;
        AppendSuccessors(block, successors);
        bool leaves = false;
        for (size_t s : successors) {
            if (std::binary_search(loop.blocks.begin(), loop.blocks.end(), s)) continue;
            leaves = true;
        }
        // The back edge the waterfall repeats on is a branch of the narrowed
        // mask: the mask is zero once every lane has been served.
        if (leaves && !block.insts.empty()) {
            const std::string_view last = NameOf(block.insts.back().machine);
            if (last == "s_cbranch_execnz" || last == "s_cbranch_execz") {
                for (size_t s : successors) {
                    if (s == loop.header) back_edge = b;
                }
            }
        }
        for (size_t s : successors) {
            if (std::binary_search(loop.blocks.begin(), loop.blocks.end(), s)) continue;
            if (std::find(outside_targets.begin(), outside_targets.end(), s) ==
                outside_targets.end()) {
                outside_targets.push_back(s);
            }
        }
    }

    if (readfirst_count != 1u) return false;
    if (!has_saveexec || !has_drop) return false;
    if (back_edge == kNoBlock) return false;
    if (outside_targets.size() != 1u) return false;

    // The scalars the index reaches: the register it was read into, and every
    // scalar of the body a `s_mov_b32`/`s_mov_b64` copies it into.
    std::vector<uint8_t> regs;
    regs.push_back(index_sgpr);
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t b : loop.blocks) {
            for (const IrInst& inst : program.blocks[b].insts) {
                const std::string_view name = NameOf(inst.machine);
                if (name != "s_mov_b32" && name != "s_mov_b64") continue;
                const auto* sop = std::get_if<SopFields>(&inst.fields);
                if (sop == nullptr || !sop->dst.has_value() || sop->src.empty()) continue;
                if (sop->src[0].kind != Operand::Kind::Scalar) continue;
                if (sop->dst->code == kOperandExec) continue;
                for (uint32_t k = 0; k < sop->dst->dwords; ++k) {
                    const uint8_t dst = static_cast<uint8_t>(sop->dst->code + k);
                    if (!Contains(regs, static_cast<uint8_t>(sop->src[0].code + k))) continue;
                    if (Contains(regs, dst)) continue;
                    regs.push_back(dst);
                    changed = true;
                }
            }
        }
    }

    // The access the loop is about: one whose resource or sampler descriptor is
    // one of those scalars.  A loop that reads a lane but never puts the value
    // in a descriptor is a divergence region, not a waterfall, and keeps its own
    // lowering; a loop that also reads a constant buffer through it is refused
    // outright, because the heap path below is the resource and sampler heaps
    // and an `s_load` through a lane's value is not a descriptor index.
    bool carries = false;
    for (size_t b : loop.blocks) {
        for (const IrInst& inst : program.blocks[b].insts) {
            uint8_t resource = 0xFFu;
            uint8_t sampler = 0xFFu;
            DescriptorRegistersOf(inst, resource, sampler);
            const bool resource_carries = resource != 0xFFu && Contains(regs, resource);
            const bool sampler_carries = sampler != 0xFFu && Contains(regs, sampler);
            if (!resource_carries && !sampler_carries) continue;
            if (IsConstantBufferAccess(inst)) return false;
            // The read has to come before the access on every path that reaches
            // it: the collapse replaces the one value the access would have
            // indexed with, so there has to be exactly one, in a block every path
            // to the access passes.
            if (!Dominates(control_flow.dominator, readfirst_block, b)) return false;
            carries = true;
        }
    }
    if (!carries) return false;

    out = WaterfallLoop{};
    out.header = loop.header;
    out.blocks = loop.blocks;
    out.exit = outside_targets[0];
    out.index_sgpr = index_sgpr;
    out.index_vgpr = index_vgpr;
    out.descriptor_regs = std::move(regs);
    out.readfirst_block = readfirst_block;
    out.readfirst_inst = readfirst_inst;
    (void)back_edge;
    return true;
}

}  // namespace

bool WaterfallCarriesDescriptor(const WaterfallLoop& loop, uint8_t reg) {
    return Contains(loop.descriptor_regs, reg);
}

const WaterfallLoop* WaterfallAt(const std::vector<WaterfallLoop>& loops, size_t block) {
    for (const auto& loop : loops) {
        if (std::binary_search(loop.blocks.begin(), loop.blocks.end(), block)) return &loop;
    }
    return nullptr;
}

Status RecognizeWaterfallLoops(
    const IrProgram& program,
    const ControlFlow& control_flow,
    std::vector<WaterfallLoop>& out_loops) {
    out_loops.clear();
    // The structuring orders its loops by their header's place in the emission
    // order, so an outer loop is met before the loops it holds: a loop inside a
    // recognised waterfall is not reported on its own, because the outer pass is
    // the one that runs.
    for (const LoopRegion& loop : control_flow.loops) {
        if (WaterfallAt(out_loops, loop.header) != nullptr) continue;
        WaterfallLoop recognized;
        if (!RecognizeLoop(program, control_flow, loop, recognized)) continue;
        out_loops.push_back(std::move(recognized));
    }
    return Status::Ok();
}

Status CollapseWaterfallLoop(IrProgram& program, const WaterfallLoop& loop) {
    std::vector<IrBlock>& blocks = program.blocks;

    // Every edge back to the header becomes the loop's own exit: the pass the
    // loop would have repeated is the one it just took.
    bool collapsed = false;
    for (size_t b : loop.blocks) {
        Exit& exit = blocks[b].exit;
        if (exit.kind != Exit::Kind::Branch) continue;
        size_t keep = kNoBlock;
        if (exit.taken == loop.header) {
            keep = exit.not_taken;
        } else if (exit.not_taken == loop.header) {
            keep = exit.taken;
        }
        if (keep == kNoBlock) continue;
        if (keep != loop.exit) {
            return Status::Error(
                StatusCode::ShaderError,
                "the waterfall loop at block " + std::to_string(b) + " would leave for block " +
                    std::to_string(keep) +
                    " instead of the exit the loop's own condition names");
        }
        exit.kind = Exit::Kind::Jump;
        exit.taken = keep;
        exit.not_taken = 0;
        collapsed = true;
    }
    if (!collapsed) {
        return Status::Error(StatusCode::ShaderError,
                             "the waterfall loop at block " + std::to_string(loop.header) +
                                 " has no back edge left to collapse");
    }

    // The values a block carries in phis are named by their predecessors, so
    // they are lifted out of the way before the predecessors are relinked.
    std::vector<std::vector<std::vector<std::pair<size_t, Value>>>> args(blocks.size());
    for (size_t b = 0; b < blocks.size(); ++b) {
        args[b].reserve(blocks[b].phis.size());
        for (const Phi& phi : blocks[b].phis) {
            std::vector<std::pair<size_t, Value>> pairs;
            pairs.reserve(phi.args.size());
            for (size_t k = 0; k < phi.args.size() && k < blocks[b].preds.size(); ++k) {
                pairs.emplace_back(blocks[b].preds[k], phi.args[k]);
            }
            args[b].push_back(std::move(pairs));
        }
    }

    // Relink: a block's predecessors are the blocks whose exit names it.
    for (auto& block : blocks) block.preds.clear();
    for (size_t b = 0; b < blocks.size(); ++b) {
        std::vector<size_t> successors;
        AppendSuccessors(blocks[b], successors);
        for (size_t s : successors) {
            if (s < blocks.size()) blocks[s].preds.push_back(b);
        }
    }
    for (auto& block : blocks) {
        std::sort(block.preds.begin(), block.preds.end());
        block.preds.erase(std::unique(block.preds.begin(), block.preds.end()), block.preds.end());
    }

    // A carried value the loop no longer reaches from inside reads what the
    // block outside the loop left there.  Every remaining predecessor is one the
    // phi already had, so the value it takes is the one it took before.
    for (size_t b = 0; b < blocks.size(); ++b) {
        for (size_t k = 0; k < blocks[b].phis.size(); ++k) {
            Phi& phi = blocks[b].phis[k];
            phi.args.assign(blocks[b].preds.size(), kNoValue);
            for (size_t at = 0; at < blocks[b].preds.size(); ++at) {
                for (const auto& [pred, value] : args[b][k]) {
                    if (pred != blocks[b].preds[at]) continue;
                    phi.args[at] = value;
                    break;
                }
                if (phi.args[at] == kNoValue) {
                    return Status::Error(
                        StatusCode::ShaderError,
                        "the value a waterfall loop carries through block " + std::to_string(b) +
                            " has no value from block " + std::to_string(blocks[b].preds[at]) +
                            " once the loop is collapsed");
                }
            }
        }
    }
    return Status::Ok();
}

}  // namespace blackwall::rdna2
