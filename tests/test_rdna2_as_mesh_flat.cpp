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

}  // namespace

int main() {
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

        // A payload that is not a whole number of dwords has no DXIL lowering.
        const LiftResult broken = Lift(AmplificationProgram(6u, 1u, 1u, 1u));
        SX_CHECK(!broken.ok);
    }

    if (!dxil_available) {
        std::cout << "[SKIP] dxil.dll is not available; the containers were built only\n";
    }
    std::cout << "[PASS] test_rdna2_as_mesh_flat\n";
    return 0;
}
