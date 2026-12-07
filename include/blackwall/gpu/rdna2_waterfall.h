// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"

namespace blackwall::rdna2 {

// F4: RDNA2 waterfall loops
//
// A bindless shader walks a divergent set of descriptor indices by scalarizing
// the walk: `v_readfirstlane_b32` peels one active lane's index into a scalar,
// the body loads that index's descriptor out of the binding table, does the
// access with it and retires the lanes it served (`s_andn2_b64`), and
// `s_cbranch_execnz` comes back while any lane is left.  The loop runs once per
// distinct index, so one wave does one descriptor at a time.
//
// Shader model 6.6 does the same in a single pass: `dx.op.createHandleFromHeap`
// with `nonUniformIndex` over `ResourceDescriptorHeap` /
// `SamplerDescriptorHeap` lets every lane index its own descriptor.  A loop this
// pass recognizes is lifted that way, so the body becomes one straight-line
// pass where each lane works on its own descriptor and the back edge is gone.

// The descriptor heap a recognized loop's index selects from.
enum class WaterfallHeap : uint8_t {
    Resource = 0,  // ResourceDescriptorHeap: buffers, textures, typed views
    Sampler = 1,   // SamplerDescriptorHeap
};

// The kinds of access the loop body makes through the descriptors its index
// selected.
inline constexpr uint32_t kWaterfallBufferAccess = 1u << 0;
inline constexpr uint32_t kWaterfallTextureAccess = 1u << 1;
inline constexpr uint32_t kWaterfallSamplerAccess = 1u << 2;

// One descriptor the loop's index selects: the register range the peeled index
// loads it into, and the handle class its access uses it as.
struct WaterfallDescriptor {
    // The handle classes of the lift: 0 SRV, 1 UAV, 3 sampler; `kNoHandleClass`
    // until an access in the body is seen using it.
    uint8_t kind = 0xFFu;
    // The SGPR the descriptor's first dword lives in.  A binding names a
    // resource by its place in its class, which is that register divided by
    // four (a descriptor is four dwords), so the lowering converts.
    uint32_t slot = 0;
};

// One recognized scalarized waterfall loop.
struct WaterfallLoop {
    size_t header = kNoBlock;  // the block the back edge returns to
    size_t latch = kNoBlock;   // the block whose `s_cbranch_execnz` is the edge
    size_t exit = kNoBlock;    // where the loop goes once no lane is left
    // The loop's blocks in ascending order: the header and everything the back
    // edge closes over.
    std::vector<size_t> blocks;
    // The per-lane descriptor index the loop iterates (the VGPR
    // `v_readfirstlane_b32` peels) and the SSA value it peels into.
    Value lane_index = kNoValue;
    Value first_lane = kNoValue;
    // The descriptors the peeled index selected, which are the ones the lift
    // takes out of a heap.
    std::vector<WaterfallDescriptor> descriptors;
    // A byte of the `kWaterfall*Access` bits for the accesses in the body.
    uint32_t accesses = 0;

    bool Contains(size_t block) const;
    // Whether the descriptor at register `slot`, used as handle class `kind`,
    // is one this loop's index selects.  `slot` is the SGPR itself, not the
    // binding's place in its class.
    bool References(uint8_t kind, uint32_t slot) const;
    // Whether the loop indexes the sampler heap (a descriptor of class 3).
    bool IndexesSamplerHeap() const;
};

// The waterfall loops one program contains.
struct WaterfallReport {
    std::vector<WaterfallLoop> loops;

    // The loop `block` belongs to, or nullptr.
    const WaterfallLoop* LoopOfBlock(size_t block) const;
    // The loop whose `v_readfirstlane_b32` writes `value`, or nullptr.
    const WaterfallLoop* LoopOfFirstLane(Value value) const;
    // Whether any loop indexes `heap`.
    bool IndexesHeap(WaterfallHeap heap) const;
};

// Recognizes the scalarized waterfall loops of `program`, on the control flow
// `AnalyzeControlFlow` already names: an EXEC save (`s_or_saveexec_b64`), a
// `v_readfirstlane_b32` of a per-lane VGPR, a descriptor load whose offset that
// peeled value feeds, an EXEC clear (`s_andn2_b64`) and an `s_cbranch_execnz`
// back to the header, all inside one natural loop.  A loop that peels an index
// but selects no descriptor with it is left alone: there is nothing to make
// non-uniform.
Status RecognizeWaterfallLoops(const IrProgram& program, const ControlFlow& control_flow,
                               WaterfallReport& out);

}  // namespace blackwall::rdna2
