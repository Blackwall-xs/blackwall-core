// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #572: device-free checks for the two atomics conformance cases.
//
// The conformance runner's `lds_atomics` and `global_atomic` cases answer with
// one four-dword slot per lane. Their CPU reference rules live in
// `src/gpu/rdna2_isa.cpp` (`LdsAtomicsLaneDwords`, `GlobalAtomicCounter`), the
// same way `TrigPreopF64Bits` is the reference of record for the 2/pi
// reduction, and this test pins both to hand-computed answers:
//
//   * `lds_atomics`: a lane initializes its own shared-memory slot to the lane
//     number, adds 1 (old = lane), compare-exchanges `lane + 1` for 9
//     (old = lane + 1, slot = 9), reads 9 back, writes the lane number and
//     reads that back;
//   * `global_atomic`: 32 lanes add lane + 1 to one device counter, so the
//     counter holds 528 (32 * 33 / 2) and every lane records 528 in all four
//     of its dwords.
//
// It also lifts both programs with the real lifter and checks that each module
// has exactly one resource binding: the one raw UAV at register 0 the loads,
// stores and atomics all use, which is the fix for the global load reading a
// separate SRV. When `dxil.dll` is present both containers are also handed to
// the real validator; when it is absent the test still passes, because the
// `cpu` lane it runs on does not depend on `dxil.dll`.

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_atomics_ref] FAILED: " #cond              \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

using blackwall::rdna2::GlobalAtomicCounter;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::LdsAtomicsLaneDwords;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;

// --- GFX10 encoding ---------------------------------------------------------
//
// The same clean-room operand and instruction convention the conformance
// runner and the decoder use. Only the instructions the two cases contain are
// encoded here.

constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t Sgpr(uint32_t r) { return r; }
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }

constexpr uint32_t kExec = 126u;
constexpr uint32_t kNullSaddr = 125u;

constexpr uint32_t kSoppBarrier = 0x00Au;
constexpr uint32_t kVop1MovB32 = 0x001u;
constexpr uint32_t kVop2LshlrevB32 = 0x01Au;
constexpr uint32_t kVop2AddNcU32 = 0x025u;
constexpr uint32_t kVop3MbcntLoU32B32 = 0x365u;
constexpr uint32_t kDsWriteB32 = 0x00Du;
constexpr uint32_t kDsAddRtnU32 = 0x020u;
constexpr uint32_t kDsCmpstRtnB32 = 0x030u;
constexpr uint32_t kDsReadB32 = 0x036u;
constexpr uint32_t kGlobalLoadDword = 0x00Cu;
constexpr uint32_t kGlobalStoreDword = 0x01Cu;
constexpr uint32_t kGlobalAtomicAdd = 0x032u;

struct Asm {
    std::vector<uint8_t> code;

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
        }
    }

    void sopp(uint32_t op, uint32_t imm = 0u) {
        word((0x17Fu << 23) | (op << 16) | (imm & 0xFFFFu));
    }

    void barrier() { sopp(kSoppBarrier); }
    void stop() { sopp(1u); }  // s_endpgm

    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | (src0 & 0x1FFu));
    }

    void vop2(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
        word((op << 25) | (vdst << 17) | ((vsrc1 & 0xFFu) << 9) | (src0 & 0x1FFu));
    }

    // `v_mbcnt_lo_u32_b32 vdst, exec, 0`: the lane index of this invocation.
    void lane_id(uint32_t vdst) {
        word((0x35u << 26) | (kVop3MbcntLoU32B32 << 16) | (vdst & 0xFFu));
        word((Inline(0u) & 0x1FFu) << 9 | (Sgpr(kExec) & 0x1FFu));
    }

    // DS `ds_<op> vdst, vaddr, data0[, data1], offset`.
    void ds(uint32_t op, uint32_t vdst, uint32_t vaddr, uint32_t data0,
            uint32_t data1, uint32_t offset16) {
        word((0x36u << 26) | (op << 18) | (offset16 & 0xFFu) |
             (((offset16 >> 8) & 0xFFu) << 8));
        word((vdst << 24) | ((data1 & 0xFFu) << 16) | ((data0 & 0xFFu) << 8) |
             (vaddr & 0xFFu));
    }

    // A GLOBAL-family access over the one raw UAV at register 0.
    void global(uint32_t op, uint32_t vdst, uint32_t vdata, uint32_t vaddr,
                uint32_t byte_offset) {
        word((0x37u << 26) | (2u << 14) | (op << 18) | (byte_offset & 0xFFFu));
        word((vdst << 24) | (kNullSaddr << 16) | ((vdata & 0xFFu) << 8) |
             (vaddr & 0xFFu));
    }
};

void MoveZero(Asm& a, uint32_t vdst) { a.vop1(kVop1MovB32, vdst, Inline(0u)); }

void MoveLiteral(Asm& a, uint32_t vdst, uint32_t value) {
    a.vop1(kVop1MovB32, vdst, 255u);  // the literal source
    a.word(value);
}

// The lane's own dword index: `vdst = lane << 2` (the byte offset).
void LaneByteOffset(Asm& a, uint32_t vdst, uint32_t vlane) {
    a.vop2(kVop2LshlrevB32, vdst, Inline(2u), Vgpr(vlane));
}

// The `lds_atomics` program: the same instruction stream the conformance case
// lifts. Every lane initializes its slot to its own number, runs the returning
// add and compare-exchange, reads the slot back after the swap and after the
// write, and stores the four answers in its own dword slot.
std::vector<uint8_t> LdsAtomicsProgram() {
    Asm a;
    a.lane_id(1u);                                       // v1 = lane
    LaneByteOffset(a, 2u, 1u);                           // v2 = lane * 4
    a.ds(kDsWriteB32, 0u, 2u, 1u, 0u, 0u);               // lds[lane] = lane (initialize)
    MoveLiteral(a, 4u, 1u);                              // v4 = 1
    a.ds(kDsAddRtnU32, 3u, 2u, 4u, 0u, 0u);              // old = lds[lane]; lds[lane] += 1
    a.vop2(kVop2AddNcU32, 9u, Vgpr(1u), Vgpr(4u));       // v9 = lane + 1
    MoveLiteral(a, 5u, 9u);                              // v5 = 9
    a.ds(kDsCmpstRtnB32, 6u, 2u, 9u, 5u, 0u);            // lds[lane] == lane + 1: swap in 9
    a.ds(kDsReadB32, 7u, 2u, 0u, 0u, 0u);                // v7 = lds[lane] (9)
    a.ds(kDsWriteB32, 0u, 2u, 1u, 0u, 0u);               // lds[lane] = lane
    a.ds(kDsReadB32, 10u, 2u, 0u, 0u, 0u);               // v10 = lds[lane] (lane)
    a.vop2(kVop2LshlrevB32, 11u, Inline(4u), Vgpr(1u));  // v11 = lane * 16
    a.global(kGlobalStoreDword, 0u, 3u, 11u, 0u);        // uav[+0] = the add's old
    a.global(kGlobalStoreDword, 0u, 6u, 11u, 4u);        // uav[+1] = the compare-exchange's old
    a.global(kGlobalStoreDword, 0u, 7u, 11u, 8u);        // uav[+2] = the read-back after the swap
    a.global(kGlobalStoreDword, 0u, 10u, 11u, 12u);      // uav[+3] = the read-back after the write
    a.stop();
    return a.code;
}

// The `global_atomic` program: the same instruction stream the conformance
// case lifts. Every lane adds lane + 1 to one device counter, waits at a
// barrier, loads the counter back through the same global UAV and records it
// in all four dwords of its own slot after a second barrier.
std::vector<uint8_t> GlobalAtomicProgram() {
    Asm a;
    a.lane_id(1u);                            // v1 = lane
    a.vop1(kVop1MovB32, 4u, Inline(1u));      // v4 = 1
    a.vop2(kVop2AddNcU32, 2u, Vgpr(1u), Vgpr(4u));  // v2 = lane + 1
    MoveZero(a, 3u);                          // v3 = 0 (the counter's byte offset)
    a.global(kGlobalAtomicAdd, 0u, 2u, 3u, 0u);          // uav[0] += lane + 1
    a.barrier();
    a.global(kGlobalLoadDword, 5u, 0u, 3u, 0u);          // v5 = uav[0]
    a.barrier();                                         // every lane has read the counter
    a.vop2(kVop2LshlrevB32, 6u, Inline(4u), Vgpr(1u));   // v6 = lane * 16
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 0u);         // uav[lane*4+0] = the counter
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 4u);         // uav[lane*4+1] = the counter
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 8u);         // uav[lane*4+2] = the counter
    a.global(kGlobalStoreDword, 0u, 5u, 6u, 12u);        // uav[lane*4+3] = the counter
    a.stop();
    return a.code;
}

NativeProgram MakeCompute(const std::vector<uint8_t>& code, uint32_t lds_bytes) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {32u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 32;
    prog.sgprs = 32;
    prog.lds_bytes = lds_bytes;
    prog.code = code;
    return prog;
}

struct Lifted {
    bool ok = false;
    std::vector<uint8_t> dxbc;
};

Lifted Lift(const NativeProgram& prog, const char* what) {
    Lifted out{};
    LiftOptions options{};
    options.optimize = false;
    LiftReport report{};
    const blackwall::Status st =
        blackwall::rdna2::LiftRdna2ToDxil(prog, out.dxbc, options, &report);
    if (!st.ok()) {
        std::cerr << "[test_rdna2_atomics_ref] " << what << " did not lift\n";
        return out;
    }
    if (!report.unsupported_opcodes.empty()) {
        std::cerr << "[test_rdna2_atomics_ref] " << what << " left '"
                  << report.unsupported_opcodes[0] << "' unlowered\n";
        return out;
    }
    out.ok = true;
    return out;
}

// The number of resource bindings the container's PSV0 part declares: the
// runtime info's size at the payload's first dword, then the binding count.
uint32_t BindingCount(const std::vector<uint8_t>& container) {
    if (container.size() < 32u) return 0u;
    uint32_t part_count = 0;
    std::memcpy(&part_count, container.data() + 28u, 4u);
    for (uint32_t i = 0; i < part_count; ++i) {
        const size_t entry = 32u + 4u * i;
        if (entry + 4u > container.size()) return 0u;
        uint32_t off = 0;
        std::memcpy(&off, container.data() + entry, 4u);
        if (static_cast<size_t>(off) + 12u > container.size()) continue;
        if (std::memcmp(container.data() + off, "PSV0", 4u) != 0) continue;
        uint32_t info_size = 0;
        std::memcpy(&info_size, container.data() + off + 8u, 4u);
        const size_t count_at = static_cast<size_t>(off) + 8u + 4u + info_size;
        if (count_at + 4u > container.size()) return 0u;
        uint32_t count = 0;
        std::memcpy(&count, container.data() + count_at, 4u);
        return count;
    }
    return 0u;
}

bool Validate(const std::vector<uint8_t>& dxbc, const char* what, bool& available) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    available = vr.available;
    if (!vr.available) return true;
    if (!vr.passed) {
        std::cerr << "[test_rdna2_atomics_ref] dxil.dll rejected " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    return true;
}

}  // namespace

int main() {
    // 1. `lds_atomics` reference rule: hand-computed answers for lanes across
    //    the wave. The slot starts at the lane number, so the returning add
    //    sees `lane`, the compare-exchange sees `lane + 1` and swaps in 9, the
    //    first read-back is 9 and the last read-back is `lane` again.
    {
        const std::array<uint32_t, 4> lane0 = LdsAtomicsLaneDwords(0u);
        SX_CHECK((lane0 == std::array<uint32_t, 4>{0u, 1u, 9u, 0u}));
        const std::array<uint32_t, 4> lane1 = LdsAtomicsLaneDwords(1u);
        SX_CHECK((lane1 == std::array<uint32_t, 4>{1u, 2u, 9u, 1u}));
        const std::array<uint32_t, 4> lane16 = LdsAtomicsLaneDwords(16u);
        SX_CHECK((lane16 == std::array<uint32_t, 4>{16u, 17u, 9u, 16u}));
        const std::array<uint32_t, 4> lane31 = LdsAtomicsLaneDwords(31u);
        SX_CHECK((lane31 == std::array<uint32_t, 4>{31u, 32u, 9u, 31u}));
        // Every lane owns its own slot, so no two lanes share their old add
        // value; the swapped-in value is 9 for every lane.
        for (uint32_t lane = 0; lane < 32u; ++lane) {
            const std::array<uint32_t, 4> d = LdsAtomicsLaneDwords(lane);
            SX_CHECK(d[0] == lane);
            SX_CHECK(d[1] == lane + 1u);
            SX_CHECK(d[2] == 9u);
            SX_CHECK(d[3] == lane);
        }
        SX_CHECK(lane0[0] != lane1[0]);
        SX_CHECK(lane16[3] != lane0[3]);
    }

    // 2. `global_atomic` reference rule: hand-computed triangular sums.
    {
        SX_CHECK(GlobalAtomicCounter(0u) == 0u);
        SX_CHECK(GlobalAtomicCounter(1u) == 1u);
        SX_CHECK(GlobalAtomicCounter(16u) == 136u);   // 16 * 17 / 2
        SX_CHECK(GlobalAtomicCounter(32u) == 528u);   // 32 * 33 / 2 = 0x210
        SX_CHECK(GlobalAtomicCounter(64u) == 2080u);  // 64 * 65 / 2 = 0x820
        // Not the lane count and not the sixteen-lane sum the old finding
        // named.
        SX_CHECK(GlobalAtomicCounter(32u) != 32u);
        SX_CHECK(GlobalAtomicCounter(32u) != GlobalAtomicCounter(16u));
    }

    // 3. Both programs lift whole and lower to one resource binding: the raw
    //    UAV at register 0 that the loads, stores and atomics share.
    const Lifted lds = Lift(MakeCompute(LdsAtomicsProgram(), 1024u), "lds_atomics");
    SX_CHECK(lds.ok);
    const Lifted global = Lift(MakeCompute(GlobalAtomicProgram(), 0u), "global_atomic");
    SX_CHECK(global.ok);
    SX_CHECK(lds.dxbc != global.dxbc);

    blackwall::ShaderModuleInfo lds_info{};
    SX_CHECK(blackwall::InspectShaderContainer(lds.dxbc, lds_info).ok());
    blackwall::ShaderModuleInfo global_info{};
    SX_CHECK(blackwall::InspectShaderContainer(global.dxbc, global_info).ok());
    SX_CHECK(BindingCount(lds.dxbc) == 1u);
    SX_CHECK(BindingCount(global.dxbc) == 1u);

    // 4. When dxil.dll is present both containers pass the real validator;
    //    when it is absent the lift and inspection above still stand.
    bool lds_available = false;
    SX_CHECK(Validate(lds.dxbc, "lds_atomics container", lds_available));
    bool global_available = false;
    SX_CHECK(Validate(global.dxbc, "global_atomic container", global_available));
    if (lds_available && global_available) {
        std::cout << "[info] dxil.dll validated both lifted containers\n";
    } else {
        std::cout << "[info] dxil.dll is not available; both containers lifted and "
                     "inspected only\n";
    }
    std::cout << "[PASS] test_rdna2_atomics_ref\n";
    return 0;
}
