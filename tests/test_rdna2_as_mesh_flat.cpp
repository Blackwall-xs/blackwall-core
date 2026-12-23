// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Stage F6 - the amplification stage (`as_6_5`), the mesh `prim` connectivity
// export and the `flat_*` address space.
//
// Part 1 lifts amplification programs: the stage has a `HwStage` entry, a
// program type and a shader model of its own, its dispatch is one
// `dx.op.dispatchMesh` carrying the declared group counts and the payload the
// group left in its shared memory, and the entry properties declare the payload
// size the validator compares that argument against.  Every container here is
// handed to the system `dxil.dll`.
//
// Part 2 lifts a mesh program whose `prim` export (target 20) carries
// connectivity words, and requires the index ring to be written from them
// instead of from the constant slots the earlier stages culled.
//
// Part 3 lifts programs that reach memory through the `flat_*` address space:
// the same addresses routed to the global memory buffer when the instruction's
// `lds` bit is clear, and to the group's shared memory when it is set.

#include "skip_report.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_as_mesh_flat] FAILED: " #cond             \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

void PushCode(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

uint32_t ReadU32(const std::vector<uint8_t>& b, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}

using Parts = std::vector<std::pair<std::string, std::vector<uint8_t>>>;

Parts SplitContainer(const std::vector<uint8_t>& c) {
    Parts parts;
    const uint32_t count = ReadU32(c, 28);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(c, 32 + 4 * i);
        parts.emplace_back(std::string(reinterpret_cast<const char*>(c.data() + off), 4),
                           std::vector<uint8_t>(c.begin() + off + 8,
                                                c.begin() + off + 8 + ReadU32(c, off + 4)));
    }
    return parts;
}

const std::vector<uint8_t>* FindPart(const Parts& parts, const std::string& name) {
    for (const auto& [fcc, data] : parts) {
        if (fcc == name) return &data;
    }
    return nullptr;
}

struct LiftResult {
    bool ok = false;
    blackwall::Status status{};
    std::vector<uint8_t> dxbc;
};

LiftResult Lift(const blackwall::rdna2::NativeProgram& prog, bool optimize = false) {
    LiftResult r{};
    blackwall::rdna2::LiftOptions options{};
    options.optimize = optimize;
    const blackwall::Status st = blackwall::rdna2::LiftRdna2ToDxil(prog, r.dxbc, options);
    r.ok = st.ok();
    r.status = st;
    return r;
}

bool Validate(const std::vector<uint8_t>& dxbc, const char* what, bool& available) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    available = vr.available;
    if (!vr.available) return true;
    if (!vr.passed) {
        std::cerr << "[FAIL] " << what << ": " << vr.error << "\n";
        return false;
    }
    return true;
}

// The PSV0 payload's runtime info: a four-byte size, then the info itself.
struct Psv0View {
    const std::vector<uint8_t>* payload = nullptr;
    uint32_t info_size = 0;
    const uint8_t* info = nullptr;
    bool ok() const { return payload != nullptr && info != nullptr; }
    uint8_t Byte(size_t off) const { return info[off]; }
    uint32_t U32(size_t off) const { return ReadU32(*payload, 4 + off); }
};

Psv0View ReadPsv0(const Parts& parts) {
    Psv0View view{};
    const std::vector<uint8_t>* p = FindPart(parts, "PSV0");
    if (p == nullptr || p->size() < 8) return view;
    view.payload = p;
    view.info_size = ReadU32(*p, 0);
    view.info = p->data() + 4;
    return view;
}

// ---------------------------------------------------------------------------
// Part 1 - the amplification stage
// ---------------------------------------------------------------------------

// An amplification program: one lane reads its user data and the group
// dispatches with the payload those dwords make up.
blackwall::rdna2::NativeProgram AmplificationProgram(uint32_t payload_bytes,
                                                    uint32_t groups_x,
                                                    uint32_t groups_y,
                                                    uint32_t groups_z) {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::As;
    prog.threads = {1u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    prog.as_payload_bytes = payload_bytes;
    prog.as_payload_sgpr = 2u;
    prog.as_dispatch = {groups_x, groups_y, groups_z};
    // v_mov_b32 v0, s2: the payload's first dword reaches a vector register.
    PushCode(prog.code, (0x3Fu << 25) | (2u << 8) | (1u << 9) | 0u);
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// ---------------------------------------------------------------------------
// Part 2 - the mesh `prim` connectivity export
// ---------------------------------------------------------------------------

// A mesh program that writes its vertex's position, exports the connectivity
// words of up to `columns` primitives through `prim` (target 20) and writes the
// attributes `params` names (export targets 32 + param).
blackwall::rdna2::NativeProgram MeshProgram(uint32_t max_primitives,
                                           uint32_t columns,
                                           const std::vector<uint32_t>& params,
                                           uint32_t prim_param_base,
                                           bool export_connectivity = true) {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Ms;
    prog.threads = {32u, 1u, 1u};
    prog.mesh_max_vertices = 64u;
    prog.mesh_max_primitives = max_primitives;
    prog.mesh_topology = 2u;
    prog.mesh_prim_param_base = prim_param_base;
    prog.wave64 = false;
    prog.vgprs = 8;
    prog.sgprs = 8;
    // v_mov_b32 v0, lit 0x00020100: the connectivity of vertices 0, 1 and 2.
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (255u << 9) | 0u);
    PushCode(prog.code, 0x00020100u);
    // v_mov_b32 v1, 1
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 129u);
    // v_mov_b32 v2, 1
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 129u);
    // v_mov_b32 v3, 1
    PushCode(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 129u);
    // exp pos0 v0, v1, v2, v3 (target 12, en 0xF, done)
    PushCode(prog.code, (0x3Eu << 26) | (12u << 4) | 0xFu | (1u << 11));
    PushCode(prog.code, 0x00000100u);
    // The attributes, one export each: v0's value is the connectivity word, so
    // an attribute's own value does not matter.
    for (uint32_t p : params) {
        PushCode(prog.code, (0x3Eu << 26) | ((32u + p) << 4) | 0x1u | (1u << 11));
        PushCode(prog.code, 0x00000100u);
    }
    if (export_connectivity) {
        uint32_t en = 0u;
        for (uint32_t k = 0; k < columns && k < 4u; ++k) en |= (1u << k);
        PushCode(prog.code, (0x3Eu << 26) | (20u << 4) | en | (1u << 11));
        PushCode(prog.code, 0x00000100u);
    }
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

// ---------------------------------------------------------------------------
// Part 3 - the `flat_*` address space
// ---------------------------------------------------------------------------

// One FLAT-encoded instruction: `word0` carries the opcode, the segment and the
// immediate offset, `word1` the vector address, the data or destination
// register and the destination of a returning atomic.
uint32_t FlatWord0(uint32_t op, bool lds_aperture, uint32_t offset = 0u,
                   bool glc = false) {
    // The FLAT segment (bits 14-15) is 0 for `flat_*`; bit 13 is the `lds`
    // aperture bit, which is what routes the access to the group's shared
    // memory instead of the global memory buffer.
    uint32_t w = (0x37u << 26) | (op << 18) | (offset & 0x7FFu);
    if (lds_aperture) w |= 1u << 13;
    if (glc) w |= 1u << 16;
    return w;
}

uint32_t FlatWord1(uint32_t addr, uint32_t data, uint32_t vdst) {
    return (addr & 0xFFu) | ((data & 0xFFu) << 8) | ((vdst & 0xFFu) << 24);
}

// A compute program that reaches memory through `flat_*` only.  The `lds`
// aperture bit decides which of the two address spaces each access names.
blackwall::rdna2::NativeProgram FlatProgram(bool lds_aperture) {
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 16;
    prog.sgprs = 8;
    prog.lds_bytes = 4096u;
    const uint32_t ops[8][3] = {
        // flat_load_dword v1, v[0:1]
        {0x0Cu, 0u, 1u},
        // flat_store_dword v[0:1], v1
        {0x1Cu, 1u, 0u},
        // flat_load_ubyte_d16 v2, v[0:1]
        {0x20u, 0u, 2u},
        // flat_store_short_d16_hi v[0:1], v2
        {0x1Bu, 2u, 0u},
        // flat_load_dwordx2 v[4:5], v[0:1]
        {0x0Du, 0u, 4u},
        // flat_store_dwordx2 v[0:1], v[4:5]
        {0x1Du, 4u, 0u},
        // flat_atomic_add v3, v[0:1], v1 (glc: the old value comes back)
        {0x32u, 1u, 3u},
    };
    for (const auto& o : ops) {
        PushCode(prog.code, FlatWord0(o[0], lds_aperture, 0u, o[0] == 0x32u));
        PushCode(prog.code, FlatWord1(0u, o[1], o[2]));
    }
    // s_endpgm
    PushCode(prog.code, (0x17Fu << 23) | (1u << 16));
    return prog;
}

}  // namespace

int main() {
    constexpr const char* kTestName = "test_rdna2_as_mesh_flat";
    bool dxil_available = false;

    // ------------------------------------------------------------------
    // 1. The amplification stage: the stage entry, the dispatch and the
    //    payload size the validator compares.
    // ------------------------------------------------------------------
    {
        const blackwall::rdna2::NativeProgram prog = AmplificationProgram(8u, 2u, 1u, 1u);
        const LiftResult lifted = Lift(prog);
        SX_CHECK(lifted.ok);

        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(lifted.dxbc, info).ok());
        SX_CHECK(info.shader_model_major == 6u && info.shader_model_minor == 5u);

        const Parts parts = SplitContainer(lifted.dxbc);
        const Psv0View psv = ReadPsv0(parts);
        SX_CHECK(psv.ok());
        SX_CHECK(psv.Byte(24) == 14u);  // amplification shader
        SX_CHECK(psv.U32(36) == 1u);    // thread group size x
        SX_CHECK(psv.U32(40) == 1u);
        SX_CHECK(psv.U32(44) == 1u);
        // An amplification program has no signature of any kind.
        const std::vector<uint8_t>* isg1 = FindPart(parts, "ISG1");
        const std::vector<uint8_t>* osg1 = FindPart(parts, "OSG1");
        SX_CHECK(isg1 == nullptr || ReadU32(*isg1, 0) == 0u);
        SX_CHECK(osg1 == nullptr || ReadU32(*osg1, 0) == 0u);

        SX_CHECK(Validate(lifted.dxbc, "amplification shader", dxil_available));

        // A different payload or other counts is a different module: the
        // dispatch arguments and the declared payload size are the program's,
        // not a constant of the lowering.
        const LiftResult wider = Lift(AmplificationProgram(16u, 4u, 3u, 1u));
        SX_CHECK(wider.ok);
        SX_CHECK(wider.dxbc != lifted.dxbc);
        SX_CHECK(Validate(wider.dxbc, "amplification shader with a wider payload", dxil_available));

        // The optimizer has to leave the payload slot and its dispatch alone: an
        // alloca is not one of the instructions it may erase, and the stores
        // into it are what the dispatch reads.
        const LiftResult optimized = Lift(prog, true);
        SX_CHECK(optimized.ok);
        SX_CHECK(Validate(optimized.dxbc, "optimized amplification shader", dxil_available));

        // A payload that is not a whole number of dwords has no DXIL lowering.
        const LiftResult broken = Lift(AmplificationProgram(6u, 1u, 1u, 1u));
        SX_CHECK(!broken.ok);
    }

    // ------------------------------------------------------------------
    // 2. The mesh `prim` connectivity export: the index ring is written from
    //    the export's words, and the attribute layout is the program's.
    // ------------------------------------------------------------------
    {
        const auto dxil_bytes = [](const LiftResult& r) -> size_t {
            const Parts parts = SplitContainer(r.dxbc);
            const std::vector<uint8_t>* dxil = FindPart(parts, "DXIL");
            return dxil == nullptr ? 0u : dxil->size();
        };
        const auto signature_count = [](const LiftResult& r, const char* part) -> uint32_t {
            const Parts parts = SplitContainer(r.dxbc);
            const std::vector<uint8_t>* p = FindPart(parts, part);
            return p == nullptr ? 0u : ReadU32(*p, 0);
        };

        // One primitive attribute, the layout default (`param16`).
        const auto base_prog = MeshProgram(64u, 2u, {4u, 16u}, 48u, true);
        const LiftResult with_ring = Lift(base_prog);
        SX_CHECK(with_ring.ok);
        SX_CHECK(Validate(with_ring.dxbc, "mesh shader with decoded prim connectivity",
                          dxil_available));
        SX_CHECK(signature_count(with_ring, "OSG1") == 2u);   // position, param4
        SX_CHECK(signature_count(with_ring, "PSG1") == 1u);   // param16

        // The same program without the `prim` export: one export fewer, and the
        // connectivity decode's shifts and masks are what the difference comes
        // from.  The ring is still culled (every declared slot), so the module
        // keeps its prologue.
        const LiftResult no_ring = Lift(MeshProgram(64u, 2u, {4u, 16u}, 48u, false));
        SX_CHECK(no_ring.ok);
        SX_CHECK(Validate(no_ring.dxbc, "mesh shader without its prim export", dxil_available));
        std::cout << "[info] mesh connectivity: " << dxil_bytes(no_ring) << " -> "
                  << dxil_bytes(with_ring) << " DXIL chunk bytes\n";
        SX_CHECK(dxil_bytes(with_ring) > dxil_bytes(no_ring));

        // Two connectivity columns need two index-ring writes; four columns need
        // four, so the module grows with the export's width.
        const LiftResult wide = Lift(MeshProgram(256u, 4u, {4u, 16u}, 48u, true));
        SX_CHECK(wide.ok);
        SX_CHECK(Validate(wide.dxbc, "mesh shader with four connectivity columns",
                          dxil_available));
        SX_CHECK(dxil_bytes(wide) > dxil_bytes(with_ring));

        // A column whose slot is past the declared maximum has nowhere to go:
        // the ring is 32 primitives wide with a 32-lane group, so the second
        // column is dropped and the module matches the one with one column.
        const LiftResult narrow_ring = Lift(MeshProgram(32u, 2u, {4u, 16u}, 48u, true));
        const LiftResult one_column = Lift(MeshProgram(32u, 1u, {4u, 16u}, 48u, true));
        SX_CHECK(narrow_ring.ok && one_column.ok);
        SX_CHECK(narrow_ring.dxbc == one_column.dxbc);

        // The vertex/primitive attribute split is the program's: with the split
        // at `param8` the second attribute is the primitive's too.
        const LiftResult split = Lift(MeshProgram(64u, 2u, {4u, 8u, 16u}, 40u, true));
        SX_CHECK(split.ok);
        SX_CHECK(Validate(split.dxbc, "mesh shader with a split at param8", dxil_available));
        SX_CHECK(signature_count(split, "OSG1") == 2u);   // position, param4
        SX_CHECK(signature_count(split, "PSG1") == 2u);   // param8, param16
        const Parts split_parts = SplitContainer(split.dxbc);
        const Psv0View split_psv = ReadPsv0(split_parts);
        SX_CHECK(split_psv.ok());
        SX_CHECK(split_psv.Byte(26) == 2u);   // two per-primitive vectors
        SX_CHECK(split_psv.Byte(30) == 2u);   // two primitive elements
        SX_CHECK(split_psv.Byte(29) == 2u);   // two vertex elements
    }

    // ------------------------------------------------------------------
    // 3. The `flat_*` address space: the same instruction routed to the
    //    global memory buffer or to the group's shared memory.
    // ------------------------------------------------------------------
    {
        const auto binding_count = [](const LiftResult& r) -> uint32_t {
            const Parts parts = SplitContainer(r.dxbc);
            const Psv0View psv = ReadPsv0(parts);
            if (!psv.ok()) return 0u;
            return ReadU32(*psv.payload, 4u + psv.info_size);
        };
        const auto dxil_bytes = [](const LiftResult& r) -> size_t {
            const Parts parts = SplitContainer(r.dxbc);
            const std::vector<uint8_t>* dxil = FindPart(parts, "DXIL");
            return dxil == nullptr ? 0u : dxil->size();
        };

        const LiftResult global_flat = Lift(FlatProgram(false));
        SX_CHECK(global_flat.ok);
        SX_CHECK(Validate(global_flat.dxbc, "compute shader over the flat address space",
                          dxil_available));
        // The global memory buffer is one raw UAV at register 0: the loads,
        // the store and the atomic name the same resource, because a load has
        // to observe what the store and the atomic wrote (issue #572).
        SX_CHECK(binding_count(global_flat) == 1u);

        // The same instructions through the shared-memory aperture: no resource
        // at all, and a module of its own (the addresses are the group's block).
        const LiftResult lds_flat = Lift(FlatProgram(true));
        SX_CHECK(lds_flat.ok);
        SX_CHECK(Validate(lds_flat.dxbc, "compute shader over the flat LDS aperture",
                          dxil_available));
        SX_CHECK(binding_count(lds_flat) == 0u);
        std::cout << "[info] flat: " << dxil_bytes(global_flat) << " global, "
                  << dxil_bytes(lds_flat) << " LDS DXIL chunk bytes\n";
        SX_CHECK(global_flat.dxbc != lds_flat.dxbc);

        // An access whose opcode is outside the flat segment's own list is the
        // reserved-encoding refusal, not a silent zero.
        {
            blackwall::rdna2::NativeProgram bad = FlatProgram(false);
            bad.code[0] = bad.code[0];  // the program itself is fine
            bad.code.clear();
            // flat_load_dword with a segment of 3, which the encoding leaves
            // reserved.
            PushCode(bad.code, (0x37u << 26) | (3u << 14) | (0x0Cu << 18));
            PushCode(bad.code, FlatWord1(0u, 0u, 1u));
            PushCode(bad.code, (0x17Fu << 23) | (1u << 16));
            SX_CHECK(!Lift(bad).ok);
        }
    }

    if (!dxil_available) {
        blackwall::test::ReportSkippedPart(kTestName, "dxil-validation",
                                           "dxil.dll is not available; the containers were built "
                                           "only");
        blackwall::test::ReportSkipSummary(kTestName, 3u, 1u);
    }
    std::cout << "[PASS] test_rdna2_as_mesh_flat\n";
    return 0;
}
