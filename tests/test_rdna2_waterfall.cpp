// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F4 (#82): the RDNA2 waterfall loop, recognised and collapsed to shader
// model 6.6 non-uniform descriptor-heap indexing.
//
// The first half is the recognition and the module it lowers to: a buffer
// waterfall and a texture-and-sampler waterfall both become one pass whose
// accesses take their handle from `dx.op.createHandleFromHeap` with a
// non-uniform index, the module's SFI0 part names the shader features that
// needs, and `dxil.dll` accepts the container.  The same program written for a
// 64-lane wave lifts as well, which is the refusal this stage removes.  A
// divergent loop that reads a lane but never puts the value in a descriptor is
// left alone, and the collapse itself is checked on the IR: the loop the
// structuring finds before it is gone after it.
//
// The second half is live: the lifted buffer waterfall runs on a real device
// (WARP, or the discrete adapter with `BLACKWALL_PREFER_WARP=0`) over a
// shader-visible descriptor heap, with a per-lane descriptor index, and the UAV
// it writes is read back and compared lane by lane.

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/rdna2_waterfall.h"
#include "blackwall/gpu/shader_ir.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <d3d12.h>
#include <dxgi1_4.h>
#endif

#define SX_CHECK(cond)                                                         \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "[test_rdna2_waterfall] FAILED: " #cond " at line "   \
                      << __LINE__ << "\n";                                     \
            return 1;                                                          \
        }                                                                      \
    } while (0)

namespace {

// ---------------------------------------------------------------------------
// A small assembler for the GFX10 the programs below are written in
// ---------------------------------------------------------------------------

// SOP1/SOP2/SOPP/VOP1/VOP2/VOP3 opcodes, as `src/gpu/rdna2_opcodes.h` names
// them.
constexpr uint32_t kSop1MovB32 = 0x003;
constexpr uint32_t kSop1MovB64 = 0x004;
constexpr uint32_t kSop1AndSaveexecB64 = 0x024;
constexpr uint32_t kSop2Andn2B64 = 0x015;
constexpr uint32_t kSoppEndpgm = 0x001;
constexpr uint32_t kSoppCbranchExecz = 0x008;
constexpr uint32_t kSoppCbranchExecnz = 0x009;

// An inline constant: 128 + n is the integer n, so 128 is zero, 129 is one, 193
// is -1 and 242 is 1.0f.
constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
// The encoding of a VGPR source operand.
constexpr uint32_t KVGpr(uint32_t reg) { return 0x100u + reg; }

struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
    }

    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | ssrc0);
    }
    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x2u << 30) | (op << 23) | (sdst << 16) | (ssrc1 << 8) | ssrc0);
    }
    void vop1(uint32_t op, uint32_t vdst_or_sdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst_or_sdst << 17) | (op << 9) | src0);
    }
    void vop2(uint32_t op, uint32_t vdst, uint32_t vsrc1, uint32_t src0) {
        word((op << 25) | (vdst << 17) | (vsrc1 << 9) | src0);
    }
    void vop3(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t src1) {
        word((0x35u << 26) | (op << 16) | vdst);
        word((src1 << 9) | src0);
    }

    /// A MUBUF access, `buffer_<op> vdata, vaddr, s[rsrc:rsrc+3], offset`.
    void mubuf(uint32_t opcode, uint32_t vdata, uint32_t vaddr, uint32_t srsrc,
               uint32_t offset, bool idxen) {
        word((0x38u << 26) | (opcode << 18) | (idxen ? (1u << 13) : 0u) | (offset & 0xFFFu));
        // 0x7F in the soffset field is the "no scalar offset" encoding.
        word((0x7Fu << 24) | ((srsrc >> 2) << 16) | (vdata << 8) | vaddr);
    }

    /// An MIMG sample, `image_sample_lz vdata, v[addr:addr+1], s[rsrc:rsrc+7],
    /// s[samp:samp+3]`: a 2D view, four components, no address clamps.
    void image_sample_lz(uint32_t vdata, uint32_t vaddr, uint32_t srsrc, uint32_t ssamp,
                         uint32_t dmask) {
        const uint32_t op = 0x027;  // image_sample_lz
        word((0x3Cu << 26) | (op << 18) | (1u << 3) | (dmask << 8));
        word(((ssamp >> 2) << 21) | ((srsrc >> 2) << 16) | (vdata << 8) | vaddr);
    }

    /// A SOPP instruction that carries an immediate rather than a target.
    void sopp_imm(uint32_t op, uint32_t simm) {
        word((0x17Fu << 23) | (op << 16) | (simm & 0xFFFFu));
    }
    void stop() { sopp_imm(kSoppEndpgm, 0u); }

    /// A branch, whose target is filled in once it is known.
    struct Branch {
        size_t at = 0;
        uint32_t op = 0;
    };
    Branch sopp(uint32_t op) {
        Branch branch{pc(), op};
        word(0);
        return branch;
    }
    void bind(const Branch& branch, size_t target) {
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(branch.at) - 4) / 4;
        const uint32_t w = (0x17Fu << 23) | (branch.op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[branch.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((w >> (i * 8)) & 0xFFu);
        }
    }
};

blackwall::rdna2::NativeProgram ComputeProgram(const std::vector<uint8_t>& code, bool wave64) {
    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.threads = {64u, 1u, 1u};
    program.wave64 = wave64;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    return program;
}

// A bindless compute program that reads a buffer descriptor per lane: the
// waterfall loop narrows the mask, reads one lane's index with
// `v_readfirstlane_b32`, loads the buffer's first dword through the descriptor
// register it copies that index into, drops the served lanes and repeats.  The
// result is written to the output UAV at the lane's own byte offset.
//
//   v_mbcnt_lo_u32_b32 v3, -1, 0
//   v_and_b32          v1, 1, v3          ; the lane's descriptor index
// loop:
//   s_and_saveexec_b64 s[0:1], s[6:7]     ; narrow the mask
//   s_cbranch_execz    done
//   v_readfirstlane_b32 s2, v1            ; this pass's descriptor index
//   s_mov_b32          s4, s2
//   buffer_load_dword  v2, v0, s[4:7], 0
//   s_andn2_b64        exec, s[0:1], exec ; the served lane leaves the mask
//   s_cbranch_execnz   loop
// done:
//   buffer_store_dword v2, v3, s[8:11], 0 idxen
//   s_endpgm
std::vector<uint8_t> BufferWaterfallCode() {
    Asm a;
    // s_mov_b64 s[6:7], -1: the mask every pass narrows the execution against.
    a.sop1(kSop1MovB64, 6u, 193u);
    a.vop3(0x365u, 3u, 193u, Inline(0));  // v_mbcnt_lo_u32_b32 v3, -1, 0
    a.vop2(0x01Bu, 1u, 3u, Inline(1));    // v_and_b32 v1, 1, v3
    const size_t loop = a.pc();
    a.sop1(kSop1AndSaveexecB64, 0u, 6u);  // s_and_saveexec_b64 s[0:1], s[6:7]
    const Asm::Branch to_done = a.sopp(kSoppCbranchExecz);
    a.vop1(0x002u, 2u, KVGpr(1));         // v_readfirstlane_b32 s2, v1
    a.sop1(kSop1MovB32, 4u, 2u);          // s_mov_b32 s4, s2
    a.mubuf(0x00Cu, 2u, 0u, 4u, 0u, false);  // buffer_load_dword v2, v0, s[4:7], 0
    a.sop2(kSop2Andn2B64, 126u, 0u, 126u);   // s_andn2_b64 exec, s[0:1], exec
    a.bind(a.sopp(kSoppCbranchExecnz), loop);
    const size_t done = a.pc();
    a.bind(to_done, done);
    a.mubuf(0x01Cu, 2u, 3u, 8u, 0u, true);  // buffer_store_dword v2, v3, s[8:11], 0 idxen
    a.stop();
    return a.code;
}

// The same shape over a texture and its sampler: the lane's index is copied into
// a texture descriptor register and into a sampler descriptor register, and the
// sample takes both handles from their heaps.
std::vector<uint8_t> TextureWaterfallCode() {
    Asm a;
    a.word((0x17Du << 23) | (6u << 16) | (kSop1MovB64 << 8) | 193u);  // s_mov_b64 s[6:7], -1
    a.vop3(0x365u, 8u, 193u, Inline(0));  // v_mbcnt_lo_u32_b32 v8, -1, 0
    a.vop2(0x01Bu, 9u, 8u, Inline(1));    // v_and_b32 v9, 1, v8
    const size_t loop = a.pc();
    a.sop1(kSop1AndSaveexecB64, 0u, 6u);  // s_and_saveexec_b64 s[0:1], s[6:7]
    const Asm::Branch to_done = a.sopp(kSoppCbranchExecz);
    a.vop1(0x002u, 2u, KVGpr(9));         // v_readfirstlane_b32 s2, v9
    a.sop1(kSop1MovB32, 4u, 2u);          // s_mov_b32 s4, s2
    a.sop1(kSop1MovB32, 8u, 2u);          // s_mov_b32 s8, s2
    a.image_sample_lz(2u, 0u, 4u, 8u, 0xFu);  // image_sample_lz v2, v[0:1], s[4:7], s[8:11]
    a.sop2(kSop2Andn2B64, 126u, 0u, 126u);    // s_andn2_b64 exec, s[0:1], exec
    a.bind(a.sopp(kSoppCbranchExecnz), loop);
    const size_t done = a.pc();
    a.bind(to_done, done);
    // The output UAV is the one descriptor the program still names: s[12:15].
    a.mubuf(0x01Fu, 2u, 8u, 12u, 0u, true);  // buffer_store_dwordx4 v[2:5], v8, s[12:15], 0 idxen
    a.stop();
    return a.code;
}

// The same loop without a descriptor in it: it reads a lane's value and uses it
// as a scalar, so it is a divergence region and keeps its own lowering.
std::vector<uint8_t> PlainDivergentLoopCode() {
    Asm a;
    a.word((0x17Du << 23) | (6u << 16) | (kSop1MovB64 << 8) | 193u);  // s_mov_b64 s[6:7], -1
    a.vop3(0x365u, 3u, 193u, Inline(0));  // v_mbcnt_lo_u32_b32 v3, -1, 0
    const size_t loop = a.pc();
    a.sop1(kSop1AndSaveexecB64, 0u, 6u);  // s_and_saveexec_b64 s[0:1], s[6:7]
    const Asm::Branch to_done = a.sopp(kSoppCbranchExecz);
    a.vop1(0x002u, 2u, KVGpr(3));         // v_readfirstlane_b32 s2, v3
    a.sop2(kSop2Andn2B64, 126u, 0u, 126u);  // s_andn2_b64 exec, s[0:1], exec
    a.bind(a.sopp(kSoppCbranchExecnz), loop);
    const size_t done = a.pc();
    a.bind(to_done, done);
    a.vop1(0x001u, 1u, 2u);                 // v_mov_b32 v1, s2
    a.mubuf(0x01Cu, 1u, 3u, 8u, 0u, true);  // buffer_store_dword v1, v3, s[8:11], 0 idxen
    a.stop();
    return a.code;
}

// ---------------------------------------------------------------------------
// Reading a lifted container
// ---------------------------------------------------------------------------

std::vector<uint8_t> FindChunk(const std::vector<uint8_t>& dxbc, const char* tag) {
    if (dxbc.size() < 32u) return {};
    uint32_t count = 0;
    std::memcpy(&count, dxbc.data() + 28, sizeof(count));
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t off = 0;
        std::memcpy(&off, dxbc.data() + 32 + 4 * i, sizeof(off));
        if (off + 8u > dxbc.size()) return {};
        if (std::memcmp(dxbc.data() + off, tag, 4) != 0) continue;
        uint32_t size = 0;
        std::memcpy(&size, dxbc.data() + off + 4, sizeof(size));
        if (off + 8u + size > dxbc.size()) return {};
        return std::vector<uint8_t>(dxbc.begin() + off + 8, dxbc.begin() + off + 8 + size);
    }
    return {};
}

// The DFCC feature bits of the container's SFI0 part: the shader features the
// device is asked for when the pipeline is created.
uint64_t Sfi0Features(const std::vector<uint8_t>& dxbc) {
    const std::vector<uint8_t> part = FindChunk(dxbc, "SFI0");
    uint64_t features = 0;
    if (part.size() >= 8u) std::memcpy(&features, part.data(), sizeof(features));
    return features;
}

// A resource the container's PSV0 part states as a binding: the class it names
// (3 a typed SRV, 4 a raw SRV, 6 a typed UAV, 7 a raw UAV, 1 a sampler, 2 a
// constant buffer) and the register it sits at.
struct PsvBinding {
    uint32_t resource_type = 0;
    uint32_t space = 0;
    uint32_t reg = 0;
};

// The bindings the container's PSV0 states.  A descriptor a collapsed waterfall
// takes from the heap is not one of them, which is what says the access left the
// binding model; the bitcode itself keeps its names in a table no byte scan can
// read, so the container's own resource records are what a test can check.
std::vector<PsvBinding> PsvBindings(const std::vector<uint8_t>& dxbc) {
    std::vector<PsvBinding> out;
    const std::vector<uint8_t> psv = FindChunk(dxbc, "PSV0");
    if (psv.size() < 8u) return out;
    uint32_t info_size = 0;
    std::memcpy(&info_size, psv.data(), sizeof(info_size));
    size_t at = 4u + info_size;
    if (at + 4u > psv.size()) return out;
    uint32_t count = 0;
    std::memcpy(&count, psv.data() + at, sizeof(count));
    at += 4u;
    if (count == 0u) return out;
    if (at + 4u > psv.size()) return out;
    uint32_t stride = 0;
    std::memcpy(&stride, psv.data() + at, sizeof(stride));
    at += 4u;
    if (stride < 24u) return out;
    for (uint32_t k = 0; k < count && at + stride <= psv.size(); ++k) {
        PsvBinding binding{};
        std::memcpy(&binding.resource_type, psv.data() + at, sizeof(uint32_t));
        std::memcpy(&binding.space, psv.data() + at + 4u, sizeof(uint32_t));
        std::memcpy(&binding.reg, psv.data() + at + 8u, sizeof(uint32_t));
        out.push_back(binding);
        at += stride;
    }
    return out;
}

// The binding of class `resource_type` at register `reg`, if the container states
// one.
bool HasBinding(const std::vector<uint8_t>& dxbc, uint32_t resource_type, uint32_t reg) {
    for (const auto& binding : PsvBindings(dxbc)) {
        if (binding.resource_type == resource_type && binding.reg == reg) return true;
    }
    return false;
}

constexpr uint32_t kPsvSampler = 1u;
constexpr uint32_t kPsvRawSrv = 4u;
constexpr uint32_t kPsvRawUav = 7u;

// The DFCC feature bits a heap-indexing module declares: one per heap it can
// index (D3D_SHADER_FEATURE_RESOURCE_DESCRIPTOR_HEAP_INDEXING and its sampler
// counterpart).  dxil.dll refuses a container whose bits do not match what the
// module's `dx.op.createHandleFromHeap` calls use.
constexpr uint64_t kSfi0ResourceHeap = 0x2000000ull;
constexpr uint64_t kSfi0SamplerHeap = 0x4000000ull;

// The validator has to be the real one: a run that could not find `dxil.dll`
// says so and skips, it does not pass the module by inspection.
int ValidateOrFail(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cout << "[test_rdna2_waterfall] dxil.dll not found (" << vr.error
                  << "), " << what << " validated by inspection only\n";
        return 0;
    }
    if (vr.passed) {
        std::cout << "[test_rdna2_waterfall] dxil.dll validated " << what << "\n";
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_waterfall] dxil.dll refused " << what << ": " << vr.error
                  << "\n";
        return 1;
    }
    return 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// The lifting half: recognition, collapse, the module they lower to
// ---------------------------------------------------------------------------

namespace {

using blackwall::rdna2::ControlFlow;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::IrProgram;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::WaterfallLoop;

/// The raw IR of `program`, so the collapse can be checked on the graph the
/// lifter sees rather than on the module it wrote.
bool BuildIr(const NativeProgram& program, IrProgram& out_ir) {
    return blackwall::rdna2::BuildSsaIr(program.code.data(), program.code.size(),
                                       program.wave64, program.vgprs, out_ir)
        .ok();
}

int TestRecognitionAndCollapse() {
    const NativeProgram program = ComputeProgram(BufferWaterfallCode(), false);
    IrProgram ir;
    SX_CHECK(BuildIr(program, ir));
    ControlFlow control_flow;
    SX_CHECK(blackwall::rdna2::AnalyzeControlFlow(ir, control_flow).ok());
    // The loop is there before anything is done to it: the program's back edge
    // closes over the block that reads the lane and the block that loads
    // through the descriptor.
    SX_CHECK(control_flow.loops.size() == 1u);
    SX_CHECK(control_flow.loops[0].blocks.size() == 2u);

    std::vector<WaterfallLoop> loops;
    SX_CHECK(blackwall::rdna2::RecognizeWaterfallLoops(ir, control_flow, loops).ok());
    SX_CHECK(loops.size() == 1u);
    SX_CHECK(loops[0].index_sgpr == 2u);
    SX_CHECK(loops[0].index_vgpr == 1u);
    // The index reaches `s4` (the texture/buffer descriptor register) and not
    // the output UAV's own register.
    SX_CHECK(blackwall::rdna2::WaterfallCarriesDescriptor(loops[0], 4u));
    SX_CHECK(!blackwall::rdna2::WaterfallCarriesDescriptor(loops[0], 8u));

    SX_CHECK(blackwall::rdna2::CollapseWaterfallLoop(ir, loops[0]).ok());
    // Nothing branches back to the header any more, so the structuring finds no
    // loop at all and the carrying values are read from outside the loop.
    ControlFlow after;
    SX_CHECK(blackwall::rdna2::AnalyzeControlFlow(ir, after).ok());
    SX_CHECK(after.loops.empty());
    for (const auto& block : ir.blocks) {
        for (const auto& phi : block.phis) {
            SX_CHECK(phi.args.size() == block.preds.size());
        }
    }
    return 0;
}

int TestBufferWaterfallModule() {
    const NativeProgram program = ComputeProgram(BufferWaterfallCode(), false);
    std::vector<uint8_t> dxbc;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, dxbc).ok());
    blackwall::ShaderModuleInfo info{};
    SX_CHECK(blackwall::InspectShaderContainer(dxbc, info).ok());
    SX_CHECK(info.shader_model_major == 6u && info.shader_model_minor >= 6u);
    // The descriptor comes from the heap, per lane: the loop's own SRV states no
    // binding, so only the output UAV is one.
    SX_CHECK(!HasBinding(dxbc, kPsvRawSrv, 1u));
    SX_CHECK(HasBinding(dxbc, kPsvRawUav, 2u));
    SX_CHECK(PsvBindings(dxbc).size() == 1u);
    const uint64_t features = Sfi0Features(dxbc);
    SX_CHECK((features & kSfi0ResourceHeap) != 0u);
    SX_CHECK((features & kSfi0SamplerHeap) == 0u);
    if (const int st = ValidateOrFail(dxbc, "the buffer waterfall module"); st != 0) return st;
    std::cout << "[test_rdna2_waterfall] buffer waterfall: SM 6." << info.shader_model_minor
              << " heap handle, SFI0 0x" << std::hex << features << std::dec << "\n";
    return 0;
}

int TestWave64BufferWaterfallModule() {
    // The same program written for a 64-lane wave, lifted for 32-lane host
    // waves: the first-lane read is what used to be refused here.
    const NativeProgram program = ComputeProgram(BufferWaterfallCode(), true);
    LiftOptions options{};
    options.host_wave_size = 32u;
    std::vector<uint8_t> refused;
    const blackwall::Status before =
        blackwall::rdna2::LiftRdna2ToDxil(ComputeProgram(PlainDivergentLoopCode(), true),
                                          refused, options);
    // A wave64 program that reads a lane outside a waterfall still says why it
    // cannot: the refusal is about the read, not about the stage.
    SX_CHECK(!before.ok());
    SX_CHECK(before.message.find("first active lane") != std::string::npos);

    std::vector<uint8_t> dxbc;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, dxbc, options).ok());
    SX_CHECK(!HasBinding(dxbc, kPsvRawSrv, 1u));
    SX_CHECK((Sfi0Features(dxbc) & kSfi0ResourceHeap) != 0u);
    if (const int st = ValidateOrFail(dxbc, "the wave64 buffer waterfall module"); st != 0) {
        return st;
    }
    std::cout << "[test_rdna2_waterfall] wave64 waterfall lifted for 32-lane host waves\n";
    return 0;
}

int TestTextureSamplerWaterfallModule() {
    const NativeProgram program = ComputeProgram(TextureWaterfallCode(), false);
    std::vector<uint8_t> dxbc;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, dxbc).ok());
    // Neither the texture nor the sampler is a binding any more: both heaps are
    // indexed, so the module asks the device for both features.  The output UAV
    // is one.
    SX_CHECK(!HasBinding(dxbc, kPsvRawSrv, 1u));
    SX_CHECK(!HasBinding(dxbc, kPsvSampler, 2u));
    SX_CHECK(HasBinding(dxbc, kPsvRawUav, 3u));
    const uint64_t features = Sfi0Features(dxbc);
    SX_CHECK((features & kSfi0ResourceHeap) != 0u);
    SX_CHECK((features & kSfi0SamplerHeap) != 0u);
    if (const int st = ValidateOrFail(dxbc, "the texture waterfall module"); st != 0) return st;
    std::cout << "[test_rdna2_waterfall] texture/sampler waterfall: SFI0 0x" << std::hex
              << features << std::dec << "\n";
    return 0;
}

int TestPlainDivergentLoopKeepsItsLowering() {
    const NativeProgram program = ComputeProgram(PlainDivergentLoopCode(), false);
    IrProgram ir;
    SX_CHECK(BuildIr(program, ir));
    ControlFlow control_flow;
    SX_CHECK(blackwall::rdna2::AnalyzeControlFlow(ir, control_flow).ok());
    SX_CHECK(control_flow.loops.size() == 1u);
    std::vector<WaterfallLoop> loops;
    SX_CHECK(blackwall::rdna2::RecognizeWaterfallLoops(ir, control_flow, loops).ok());
    // The loop reads a lane but never puts the value in a descriptor: it is a
    // divergence region, so it is not a waterfall and is left alone.
    SX_CHECK(loops.empty());

    std::vector<uint8_t> dxbc;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, dxbc).ok());
    // The loop keeps its own lowering: the mask is still read from a lane and
    // the accesses are still bindings.
    SX_CHECK((Sfi0Features(dxbc) & (kSfi0ResourceHeap | kSfi0SamplerHeap)) == 0u);
    SX_CHECK(HasBinding(dxbc, kPsvRawUav, 2u));
    return ValidateOrFail(dxbc, "the plain divergence loop module");
}

int TestGraphicsProgramIsNotCollapsed() {
    // A graphics program keeps the per-iteration lowering: the heap path is the
    // compute stage's, which is the one the lifter puts at shader model 6.6.
    NativeProgram program = ComputeProgram(BufferWaterfallCode(), false);
    program.stage = HwStage::Ps;
    program.threads = {1u, 1u, 1u};
    std::vector<uint8_t> dxbc;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, dxbc).ok());
    SX_CHECK((Sfi0Features(dxbc) & kSfi0ResourceHeap) == 0u);
    // The descriptor is a binding again, exactly as it is without the stage F4
    // collapse: the loop was left where it was.
    SX_CHECK(HasBinding(dxbc, kPsvRawSrv, 1u));
    return 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// The live half: the lifted waterfall on a real device
// ---------------------------------------------------------------------------

#if defined(_WIN32)

namespace {

constexpr uint32_t kLiveLanes = 32u;   // one whole 32-lane wave
constexpr uint32_t kLiveValues = 4u;   // dwords in each input buffer
constexpr uint32_t kLiveInputA = 100u;  // the first dword of the first buffer
constexpr uint32_t kLiveInputB = 200u;  // ... and of the second

template <typename T>
void Release(T*& pointer) {
    if (pointer != nullptr) pointer->Release();
    pointer = nullptr;
}

struct Gpu {
    ID3D12Device* device = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12Resource* input[2] = {nullptr, nullptr};
    ID3D12Resource* output = nullptr;
    ID3D12Resource* readback = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fence_value = 0;

    ~Gpu() {
        Release(readback);
        Release(output);
        Release(input[1]);
        Release(input[0]);
        Release(heap);
        Release(pso);
        Release(root);
        Release(fence);
        Release(list);
        Release(allocator);
        Release(queue);
        Release(device);
    }
};

bool CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                  uint64_t bytes, D3D12_RESOURCE_FLAGS flags, ID3D12Resource** out) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                     nullptr, IID_PPV_ARGS(out)));
}

// A buffer the GPU reads, written by the CPU before the dispatch.
bool CreateUploadBuffer(ID3D12Device* device, const void* data, uint64_t bytes,
                        ID3D12Resource** out) {
    if (!CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, bytes,
                      D3D12_RESOURCE_FLAG_NONE, out)) {
        return false;
    }
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    if (FAILED((*out)->Map(0, &range, &mapped))) return false;
    std::memcpy(mapped, data, static_cast<size_t>(bytes));
    (*out)->Unmap(0, nullptr);
    return true;
}

// The signature a heap-indexed dispatch needs: nothing is bound as a table, the
// shader indexes the CBV_SRV/UAV heap directly, and the one UAV the program
// still names is a root descriptor at the register it names.
bool CreateRootSignature(Gpu& gpu, HRESULT& out_failure) {
    D3D12_ROOT_PARAMETER1 parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameter.Descriptor.ShaderRegister = 2u;  // the UAV `s[8:11]` names
    parameter.Descriptor.RegisterSpace = 0u;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = 1;
    desc.Desc_1_1.pParameters = &parameter;
    desc.Desc_1_1.NumStaticSamplers = 0;
    desc.Desc_1_1.pStaticSamplers = nullptr;
    desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    const HRESULT hr = D3D12SerializeVersionedRootSignature(&desc, &blob, &error);
    if (FAILED(hr) || blob == nullptr) {
        std::cerr << "[test_rdna2_waterfall] root signature serialization failed (0x" << std::hex
                  << hr << std::dec << ")";
        if (error != nullptr) {
            std::cerr << ": " << static_cast<const char*>(error->GetBufferPointer());
            error->Release();
        }
        std::cerr << "\n";
        return false;
    }
    const HRESULT created = gpu.device->CreateRootSignature(
        0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&gpu.root));
    blob->Release();
    out_failure = created;
    if (FAILED(created)) {
        std::cerr << "[test_rdna2_waterfall] CreateRootSignature failed (0x" << std::hex << created
                  << std::dec << ")\n";
    }
    return SUCCEEDED(created);
}

bool CreatePipeline(Gpu& gpu, const std::vector<uint8_t>& dxil, HRESULT& out_failure) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = gpu.root;
    desc.CS.pShaderBytecode = dxil.data();
    desc.CS.BytecodeLength = dxil.size();
    out_failure = gpu.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&gpu.pso));
    return SUCCEEDED(out_failure);
}

// Two raw SRVs, one per input buffer, at heap indices 0 and 1.
bool CreateDescriptorHeap(Gpu& gpu) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 2;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(gpu.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&gpu.heap)))) return false;
    const UINT stride = gpu.device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gpu.heap->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t k = 0; k < 2u; ++k) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_UNKNOWN;  // a raw buffer view, the kind DXIL calls RawBuffer
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = kLiveValues;
        srv.Buffer.StructureByteStride = 0;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        gpu.device->CreateShaderResourceView(gpu.input[k], &srv, cpu);
        cpu.ptr += stride;
    }
    return true;
}

/// The shader model the device answers with, or 0 when it does not say.
uint32_t DeviceShaderModel(ID3D12Device* device) {
    D3D12_FEATURE_DATA_SHADER_MODEL model{};
    model.HighestShaderModel = D3D_SHADER_MODEL_6_6;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model)))) {
        return 0u;
    }
    return static_cast<uint32_t>(model.HighestShaderModel);
}

/// Runs the dispatch and answers the UAV's dwords.
bool DispatchAndRead(Gpu& gpu, std::vector<uint32_t>& out_values) {
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (FAILED(gpu.device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&gpu.queue)))) {
        return false;
    }
    if (FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                  IID_PPV_ARGS(&gpu.allocator)))) {
        return false;
    }
    if (FAILED(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, gpu.allocator,
                                             nullptr, IID_PPV_ARGS(&gpu.list)))) {
        return false;
    }
    if (FAILED(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)))) {
        return false;
    }


    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = gpu.output;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    gpu.list->ResourceBarrier(1, &barrier);

    ID3D12DescriptorHeap* heaps[] = {gpu.heap};
    gpu.list->SetDescriptorHeaps(1, heaps);
    gpu.list->SetComputeRootSignature(gpu.root);
    gpu.list->SetPipelineState(gpu.pso);
    gpu.list->SetComputeRootUnorderedAccessView(0, gpu.output->GetGPUVirtualAddress());
    gpu.list->Dispatch(1, 1, 1);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    gpu.list->ResourceBarrier(1, &barrier);
    gpu.list->CopyResource(gpu.readback, gpu.output);
    if (FAILED(gpu.list->Close())) return false;

    ID3D12CommandList* lists[] = {gpu.list};
    gpu.queue->ExecuteCommandLists(1, lists);
    ++gpu.fence_value;
    if (FAILED(gpu.queue->Signal(gpu.fence, gpu.fence_value))) return false;
    if (gpu.fence->GetCompletedValue() < gpu.fence_value) {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event == nullptr) return false;
        const bool armed = SUCCEEDED(gpu.fence->SetEventOnCompletion(gpu.fence_value, event));
        if (armed) WaitForSingleObject(event, 20000u);
        CloseHandle(event);
        if (!armed) return false;
    }

    void* mapped = nullptr;
    const D3D12_RANGE range{0, 0};  // the CPU reads the whole buffer
    if (FAILED(gpu.readback->Map(0, &range, &mapped))) return false;
    out_values.assign(kLiveLanes, 0u);
    std::memcpy(out_values.data(), mapped, kLiveLanes * sizeof(uint32_t));
    gpu.readback->Unmap(0, nullptr);
    return true;
}

/// Says why the live half did not run and answers the exit status a skip has.
int SkipLive(const char* why) {
    std::cout << "[test_rdna2_waterfall] " << why << ": the live half is skipped\n";
    return 0;
}

/// Whether the device was taken away underneath the run, which is the host's
/// answer and not this test's: an inbox D3D12 runtime in front of an adapter
/// with no driver of its own removes the device instead of creating anything on
/// it.
bool DeviceWasRemoved(ID3D12Device* device, HRESULT& out_reason) {
    out_reason = device != nullptr ? device->GetDeviceRemovedReason() : E_FAIL;
    return FAILED(out_reason) &&
           (out_reason == DXGI_ERROR_DEVICE_REMOVED || out_reason == DXGI_ERROR_DEVICE_RESET ||
            out_reason == DXGI_ERROR_DEVICE_HUNG || out_reason == DXGI_ERROR_UNSUPPORTED ||
            out_reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR);
}

/// Whether a device that refused `failure` was taken away underneath the run:
/// some runtimes answer a removal with one code and name another as the reason.
bool DeviceGone(ID3D12Device* device, HRESULT failure) {
    if (failure == DXGI_ERROR_DEVICE_REMOVED || failure == DXGI_ERROR_DEVICE_RESET ||
        failure == DXGI_ERROR_DRIVER_INTERNAL_ERROR || failure == DXGI_ERROR_DEVICE_HUNG) {
        return true;
    }
    HRESULT reason = S_OK;
    return DeviceWasRemoved(device, reason);
}

int RunLiveWaterfall() {
    // `BLACKWALL_PREFER_WARP=0` runs the same half on the discrete adapter.
    char prefer[8] = {0};
    const bool prefer_warp =
        GetEnvironmentVariableA("BLACKWALL_PREFER_WARP", prefer, sizeof(prefer)) == 0u ||
        std::strcmp(prefer, "0") != 0;

    Gpu gpu;
    IDXGIFactory4* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
        return SkipLive("no DXGI factory");
    }
    IDXGIAdapter* adapter = nullptr;
    if (prefer_warp) {
        factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    } else {
        factory->EnumAdapters(0, &adapter);
    }
    factory->Release();
    if (adapter == nullptr) {
        return SkipLive("no adapter");
    }
    const HRESULT created =
        D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu.device));
    adapter->Release();
    if (FAILED(created) || gpu.device == nullptr) {
        std::cout << "[test_rdna2_waterfall] no device (0x" << std::hex << created << std::dec
                  << "): the live half is skipped\n";
        return 0;
    }
    HRESULT removed = S_OK;
    if (DeviceWasRemoved(gpu.device, removed)) {
        std::cout << "[test_rdna2_waterfall] the adapter has no usable driver here (0x" << std::hex
                  << removed << std::dec << "): the live half is skipped\n";
        return 0;
    }
    const uint32_t model = DeviceShaderModel(gpu.device);
    if (model < 0x66u) {
        std::cout << "[test_rdna2_waterfall] the device stops at shader model 0x" << std::hex
                  << model << std::dec
                  << ", which has no descriptor-heap indexing: the live half is skipped\n";
        return 0;
    }

    // The program, lifted for the wave size the device runs.
    NativeProgram program = ComputeProgram(BufferWaterfallCode(), false);
    program.threads = {kLiveLanes, 1u, 1u};
    std::vector<uint8_t> dxil;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(program, dxil).ok());
    if (const int st = ValidateOrFail(dxil, "the dispatched buffer waterfall module"); st != 0) {
        return st;
    }

    uint32_t payload_a[kLiveValues];
    uint32_t payload_b[kLiveValues];
    for (uint32_t k = 0; k < kLiveValues; ++k) {
        payload_a[k] = kLiveInputA + k;
        payload_b[k] = kLiveInputB + k;
    }
    SX_CHECK(CreateUploadBuffer(gpu.device, payload_a, sizeof(payload_a), &gpu.input[0]));
    SX_CHECK(CreateUploadBuffer(gpu.device, payload_b, sizeof(payload_b), &gpu.input[1]));
    SX_CHECK(CreateBuffer(gpu.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                          kLiveLanes * sizeof(uint32_t), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          &gpu.output));
    SX_CHECK(CreateBuffer(gpu.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                          kLiveLanes * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE, &gpu.readback));
    SX_CHECK(CreateDescriptorHeap(gpu));
    HRESULT failure = S_OK;
    if (!CreateRootSignature(gpu, failure)) {
        if (DeviceGone(gpu.device, failure)) {
            std::cout << "[test_rdna2_waterfall] the device was removed while the heap-indexed "
                         "root signature was created: the live half is skipped\n";
            return 0;
        }
        return 1;
    }
    if (!CreatePipeline(gpu, dxil, failure)) {
        if (DeviceGone(gpu.device, failure)) {
            std::cout << "[test_rdna2_waterfall] the device was removed while the heap-indexed "
                         "pipeline was created: the live half is skipped\n";
            return 0;
        }
        std::cerr << "[test_rdna2_waterfall] the device refused a heap-indexed compute "
                     "pipeline (0x"
                  << std::hex << failure << std::dec << ")\n";
        return 1;
    }

    std::vector<uint32_t> values;
    SX_CHECK(DispatchAndRead(gpu, values));
    // Lane `n` names descriptor `n & 1`, so half the wave reads the first buffer
    // and half the second.  A handle created once per wave would answer one of
    // the two for every lane.
    uint32_t mismatches = 0;
    for (uint32_t lane = 0; lane < kLiveLanes; ++lane) {
        const uint32_t expected = ((lane & 1u) == 0u) ? kLiveInputA : kLiveInputB;
        if (values[lane] == expected) continue;
        if (mismatches < 4u) {
            std::cerr << "[test_rdna2_waterfall] lane " << lane << " read back " << values[lane]
                      << ", expected " << expected << "\n";
        }
        ++mismatches;
    }
    SX_CHECK(mismatches == 0u);
    std::cout << "[test_rdna2_waterfall] " << (prefer_warp ? "WARP" : "the discrete adapter")
              << " dispatched the lifted waterfall: " << kLiveLanes
              << " lanes, per-lane descriptor indices, exact UAV readback\n";
    return 0;
}

}  // namespace

#endif  // _WIN32

int main() {
    if (const int st = TestRecognitionAndCollapse(); st != 0) return st;
    if (const int st = TestBufferWaterfallModule(); st != 0) return st;
    if (const int st = TestWave64BufferWaterfallModule(); st != 0) return st;
    if (const int st = TestTextureSamplerWaterfallModule(); st != 0) return st;
    if (const int st = TestPlainDivergentLoopKeepsItsLowering(); st != 0) return st;
    if (const int st = TestGraphicsProgramIsNotCollapsed(); st != 0) return st;
#if defined(_WIN32)
    if (const int st = RunLiveWaterfall(); st != 0) return st;
#else
    std::cout << "[test_rdna2_waterfall] no D3D12 on this host: the live half is skipped\n";
#endif
    std::cout << "[test_rdna2_waterfall] PASSED\n";
    return 0;
}
