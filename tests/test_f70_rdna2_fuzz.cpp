// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F70 (issue #216), part three: the deterministic seeded fuzzer over the
// RDNA2-to-DXIL lifter and the codecs a DirectStorage or audio request
// decodes.
//
// Four arms, every one of them reproducible from a fixed seed list, so a
// failure a CI run finds is one a local run can step through again:
//
//   1. Structured programs. A generator composes GFX10 programs out of the
//      forms the lifter lowers - scalar ALU chains, divergent EXEC regions
//      (`s_and_saveexec_b32` plus `s_cbranch_execz` and a converging join),
//      a bounded counting loop with a whole-wave read-lane reduction, and
//      SMEM constant-buffer loads - lifts each one and requires the real
//      `dxil.dll` to accept the container, with the re-lift required to be
//      byte-identical and the report required to name no unsupported
//      opcode. A generator that only ever produced one module would prove
//      nothing, so the seed set's modules are required to differ.
//   2. Mutants. Bits of the operand fields of a structured program are
//      flipped - never an opcode field, never a branch offset, the ranges
//      the generator records as it emits each word - and every mutant has
//      to end the same two ways a real mislifted stream can: a clean
//      refusal with a reason, or a module `dxil.dll` accepts. A crash, a
//      hang or a silent zero module is a failure.
//   3. Word soup. Seeded random dwords go through the decoder, and the only
//      contract is the same one: survive with an answer or a refusal,
//      never a crash.
//   4. Malformed codec input. Seeded random and mutated bytes go through
//      the BCPack rANS decoder, the DirectStorage source decoders (the
//      GDeflate, Zlib and BCPack kinds), the XG texture layout computers,
//      the XMA2 packet bridge, the xapu Opus packet decoder and the Bink 2
//      container opener, and the only contract is the one a malformed
//      stream has: a refusal or a bounded answer, never a crash.
//
// The whole test is device-free: nothing here asks for an adapter, so it
// runs on every host CI has.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/audio/xapu_abi.h"
#include "blackwall/audio/xaudio2_abi.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/xg_layout.h"
#include "blackwall/io/bcpack.h"
#include "blackwall/io/dstorage_codec.h"
#include "blackwall/middleware/bink2_abi.h"

namespace rdna2 = blackwall::rdna2;

namespace {

#define FZ_CHECK(cond)                                                       \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "[test_f70_rdna2_fuzz] FAILED: " #cond " at line "  \
                      << __LINE__ << "\n";                                   \
            return 1;                                                        \
        }                                                                    \
    } while (0)

// The seeded generator: one 64-bit state per arm, stepped by the
// splitmix64 finalizer, so the sequence is the same on every host and
// every run and a seed number names one exact stream.
struct FzRng {
    uint64_t state = 0;

    uint64_t Next() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }

    uint32_t U32(uint32_t bound) {
        return bound == 0 ? 0u
                          : static_cast<uint32_t>(Next() % bound);
    }

    bool Chance(uint32_t one_in) { return U32(one_in) == 0u; }
};

// --- GFX10 encoding ---------------------------------------------------------
//
// The same clean-room operand convention the decoder reads: an SGPR is its
// own number, a VGPR is 256 plus its number, 128 to 208 are the inline
// constants and 255 is a literal in the next word.

constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t Sgpr(uint32_t r) { return r; }
constexpr uint32_t Vgpr(uint32_t r) { return 256u + r; }
constexpr uint32_t kExec = 126u;
constexpr uint32_t kVcc = 106u;
constexpr uint32_t kNullSoffset = 127u;
constexpr uint32_t kNullSaddr = 125u;

constexpr uint32_t kSoppBranch = 0x002u;
constexpr uint32_t kSoppCbranchScc0 = 0x004u;
constexpr uint32_t kSoppCbranchScc1 = 0x005u;
constexpr uint32_t kSoppCbranchExecz = 0x008u;
// SOP1.
constexpr uint32_t kSop1MovB32 = 0x003u;
constexpr uint32_t kSop1AndSaveexecB32 = 0x03Cu;
// SOP2.
constexpr uint32_t kSop2AddI32 = 0x002u;
constexpr uint32_t kSop2Andn2B32 = 0x014u;
// SOPC.
constexpr uint32_t kSopcCmpLtU32 = 0x00Au;
// VOP1.
constexpr uint32_t kVop1MovB32 = 0x001u;
// VOP2.
constexpr uint32_t kVop2AddF32 = 0x003u;
constexpr uint32_t kVop2MulF32 = 0x008u;
constexpr uint32_t kVop2MinF32 = 0x00Fu;
constexpr uint32_t kVop2MaxF32 = 0x010u;
constexpr uint32_t kVop2LshlrevB32 = 0x01Au;
constexpr uint32_t kVop2AndB32 = 0x01Bu;
constexpr uint32_t kVop2OrB32 = 0x01Cu;
constexpr uint32_t kVop2XorB32 = 0x01Du;
constexpr uint32_t kVop2AddNcU32 = 0x025u;
constexpr uint32_t kVop2SubRevU32 = 0x027u;
// VOPC.
constexpr uint32_t kVopcCmpLtU32 = 0x0C1u;
// VOP3.
constexpr uint32_t kVop3MulLoU32 = 0x169u;
constexpr uint32_t kVop3MbcntLoU32B32 = 0x365u;
constexpr uint32_t kVop3ReadlaneB32 = 0x360u;
// SMEM.
constexpr uint32_t kSmemLoadDwordx4 = 0x002u;

// One emitted word and the operand ranges inside it a mutant may flip. The
// opcode fields and the branch offsets are never named here, so a mutant
// can change what an instruction computes and where it writes, but never
// what instruction it is or where a branch goes.
struct FzWordRange {
    size_t offset = 0;  // byte offset in the program's code
    uint32_t low = 0;   // first bit a mutant may flip
    uint32_t high = 0;  // last bit a mutant may flip, inclusive
};

struct FzAsm {
    std::vector<uint8_t> code;
    std::vector<FzWordRange> ranges;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
        }
    }

    void mark(uint32_t lo, uint32_t hi) {
        FzWordRange range;
        range.offset = code.size() - 4;
        range.low = lo;
        range.high = hi;
        ranges.push_back(range);
    }

    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | (ssrc0 & 0xFFu));
        mark(0, 8);        // ssrc0
        mark(16, 23);      // sdst
    }

    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word(0x80000000u | (op << 23) | (sdst << 16) | ((ssrc1 & 0xFFu) << 8) |
             (ssrc0 & 0xFFu));
        mark(0, 8);        // ssrc0
        mark(8, 16);       // ssrc1
        mark(16, 23);      // sdst
    }

    void sopc(uint32_t op, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x17Eu << 23) | (op << 16) | ((ssrc1 & 0xFFu) << 8) |
             (ssrc0 & 0xFFu));
        mark(0, 8);        // ssrc0
        mark(8, 16);       // ssrc1
    }

    void sopp(uint32_t op, uint32_t imm = 0u) {
        word((0x17Fu << 23) | (op << 16) | (imm & 0xFFFFu));
        // No range: the immediate of a branch is a branch offset, and the
        // rest are control forms a mutant has no business flipping.
    }

    void barrier() { sopp(0x00Au); }
    void stop() { sopp(1u); }

    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | (src0 & 0x1FFu));
        mark(0, 8);        // src0
        mark(17, 24);      // vdst
    }

    void vop2(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
        word((op << 25) | (vdst << 17) | ((vsrc1 & 0xFFu) << 9) |
             (src0 & 0x1FFu));
        mark(0, 8);        // src0
        mark(9, 16);       // vsrc1
        mark(17, 24);      // vdst
    }

    void vop3(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t src1) {
        word((0x35u << 26) | (op << 16) | (vdst & 0xFFu));
        mark(0, 7);                          // vdst of word 0
        word(((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
        mark(0, 29);                         // both sources of word 1
    }

    void vopc(uint32_t op, uint32_t src0, uint32_t src1) {
        word((0x3Eu << 25) | (op << 17) | ((src1 & 0xFFu) << 9) |
             (src0 & 0x1FFu));
        mark(0, 8);        // src0
        mark(9, 16);       // src1
    }

    // The lane count of this invocation: `v_mbcnt_lo_u32_b32 vdst, exec, 0`.
    void lane_id(uint32_t vdst) {
        word((0x35u << 26) | (kVop3MbcntLoU32B32 << 16) | (vdst & 0xFFu));
        mark(0, 7);        // vdst of word 0
        word((Inline(0u) & 0x1FFu) << 9 | (Sgpr(kExec) & 0x1FFu));
        mark(0, 29);       // word 1's sources
    }

    // SMEM `s_load_dwordx* s[sdata..], s[sbase:sbase+1], offset`.
    void smem(uint32_t op, uint32_t sdata, uint32_t sbase, uint32_t byte_offset) {
        word((0x3Du << 26) | (op << 18) | ((sdata & 0x7Fu) << 6) |
             ((sbase >> 1) & 0x3Fu));
        mark(0, 12);       // sbase and sdata of word 0
        word((byte_offset & 0x1FFFFFu) | (kNullSoffset << 25));
        mark(0, 20);       // the byte offset of word 1, not its soffset
    }

    // A GLOBAL-family access over the SRV (load) or UAV (store) at
    // register 0, the address the VGPR holds plus the 12-bit offset.
    void global(uint32_t op, uint32_t vdst, uint32_t vdata, uint32_t vaddr,
                uint32_t byte_offset) {
        word((0x37u << 26) | (2u << 14) | (op << 18) | (byte_offset & 0xFFFu));
        mark(0, 11);       // the byte offset of word 0
        word((vdst << 24) | (kNullSaddr << 16) | ((vdata & 0xFFu) << 8) |
             (vaddr & 0xFFu));
        mark(0, 31);       // word 1's fields
    }

    // The literal word a `v_mov_b32` with source 255 is followed by.
    void literal(uint32_t value) {
        word(value);
        mark(0, 31);
    }
};

// Writes the branch delta a `sopp` placeholder left behind.
void FzBindBranch(FzAsm& a, size_t at, size_t target) {
    const int64_t delta =
        (static_cast<int64_t>(target) - static_cast<int64_t>(at) - 4) / 4;
    const uint32_t w =
        (0x17Fu << 23) | (static_cast<uint32_t>(delta) & 0xFFFFu);
    for (int i = 0; i < 4; ++i) {
        a.code[at + static_cast<size_t>(i)] =
            static_cast<uint8_t>((w >> (8 * i)) & 0xFFu);
    }
}

// The lane's own byte slot in the UAV: `vdst = lane << 2`.
void FzLaneByteOffset(FzAsm& a, uint32_t vdst, uint32_t vlane) {
    a.vop2(kVop2LshlrevB32, vdst, Inline(2u), Vgpr(vlane));
}

// --- The structured-program generator ---------------------------------------
//
// The register layout every generated program shares: s[4:11] hold the
// constant-buffer words the SMEM loads fetched, s20 holds the saved EXEC of
// the divergent region, s0 and s1 are the reduction loop's index and bound,
// v30 is the lane number, v10..v15 are the source ring (written once, read
// many), v16..v25 are the destination ring (written by the body) and v31
// holds the store offset. The UAV the stores write is the one the lift puts
// at register 0, so no metadata is needed.

constexpr uint32_t kFzSrcRing = 10u;
constexpr uint32_t kFzSrcRingSize = 6u;
constexpr uint32_t kFzDstRing = 16u;
constexpr uint32_t kFzDstRingSize = 10u;
constexpr uint32_t kFzLane = 30u;
constexpr uint32_t kFzOffset = 31u;

struct FzProgram {
    rdna2::NativeProgram program;
    std::vector<FzWordRange> ranges;
};

// The whole-program context one generator pass works over.
struct FzGen {
    FzRng* rng = nullptr;
    FzAsm a;

    // The source ring slots of a program, each holding a constant-buffer
    // word, so every body op reads data that is defined.
    void Header() {
        a.smem(kSmemLoadDwordx4, 4u, 0u, 0u);    // s[4:7]  <- words 0..3
        a.smem(kSmemLoadDwordx4, 8u, 0u, 16u);   // s[8:11] <- words 4..7
        for (uint32_t i = 0; i < kFzSrcRingSize; ++i) {
            a.vop1(kVop1MovB32, kFzSrcRing + i, Sgpr(4u + (i % 4u)));
        }
        a.lane_id(kFzLane);
    }

    uint32_t SrcSlot() {
        return kFzSrcRing + rng->U32(kFzSrcRingSize);
    }

    uint32_t SrcScalar() {
        return rng->Chance(2) ? Sgpr(4u + rng->U32(8u)) : Inline(rng->U32(16u));
    }

    // One ALU op into the destination ring: a VOP2 (scalar or inline first
    // source, a source-ring VGPR second) or a VOP3 with two sources.
    void BodyOp(uint32_t step) {
        const uint32_t dst =
            kFzDstRing + (step % kFzDstRingSize);
        const uint32_t src_vgpr = Vgpr(SrcSlot());
        switch (rng->U32(9)) {
            case 0: a.vop2(kVop2AddNcU32, dst, SrcScalar(), src_vgpr); break;
            case 1: a.vop2(kVop2SubRevU32, dst, SrcScalar(), src_vgpr); break;
            case 2: a.vop2(kVop2MulF32, dst, SrcScalar(), src_vgpr); break;
            case 3: a.vop2(kVop2AddF32, dst, SrcScalar(), src_vgpr); break;
            case 4: a.vop2(kVop2MinF32, dst, SrcScalar(), src_vgpr); break;
            case 5: a.vop2(kVop2MaxF32, dst, SrcScalar(), src_vgpr); break;
            case 6: a.vop2(kVop2AndB32, dst, SrcScalar(), src_vgpr); break;
            case 7: a.vop2(kVop2OrB32, dst, SrcScalar(), src_vgpr); break;
            default: a.vop3(kVop3MulLoU32, dst, SrcScalar(), src_vgpr); break;
        }
    }

    // A divergent region: an EXEC mask from a compare of the lane number
    // against a threshold, a then region, a converging join and an else
    // region, the shape the conformance runner's cfg_divergence case runs.
    void DivergentRegion() {
        const uint32_t threshold = 1u + rng->U32(31u);
        a.vopc(kVopcCmpLtU32, Vgpr(kFzLane), Inline(threshold));
        a.sop1(kSop1AndSaveexecB32, 20u, Sgpr(kVcc));
        const size_t else_at = a.pc();
        a.sopp(kSoppCbranchExecz);
        BodyOp(rng->U32(1000u));
        if (rng->Chance(2)) BodyOp(rng->U32(1000u) + 1u);
        const size_t join1 = a.pc();
        a.sopp(kSoppBranch);
        const size_t else1 = a.pc();
        a.sop2(kSop2Andn2B32, kExec, Sgpr(20u), Sgpr(kVcc));
        const size_t else2_at = a.pc();
        a.sopp(kSoppCbranchExecz);
        BodyOp(rng->U32(1000u) + 2u);
        const size_t merge = a.pc();
        FzBindBranch(a, else_at, else1);
        FzBindBranch(a, join1, merge);
        FzBindBranch(a, else2_at, merge);
    }

    // The whole-wave reduction the console writes as a bounded counting
    // loop: lane 0's running sum read back per iteration through
    // `v_readlane_b32`, lowered by the lifter onto `dx.op.waveActiveOp`.
    void WaveReduction() {
        a.sop1(kSop1MovB32, 0u, Inline(0u));     // s0 = the loop's lane
        a.sop1(kSop1MovB32, 1u, Inline(32u));    // s1 = the wave's lanes
        a.vop1(kVop1MovB32, 11u, Sgpr(4u + rng->U32(8u)));  // v11 = a word
        a.vop2(kVop2AddNcU32, 12u, Inline(1u), Vgpr(11u));  // v12 = v11 + 1
        const size_t header = a.pc();
        a.sopc(kSopcCmpLtU32, Sgpr(0u), Sgpr(1u));
        const size_t leave_at = a.pc();
        a.sopp(kSoppCbranchScc0);
        // s5 = v12 of lane s0: the read-lane the loop sums through, its
        // destination the scalar the next two instructions read.
        a.vop3(kVop3ReadlaneB32, 5u, Vgpr(12u), Sgpr(0u));
        a.vop1(kVop1MovB32, 13u, Sgpr(5u));     // v13 = s5
        a.vop2(kVop2AddNcU32, 12u, Sgpr(5u), Vgpr(12u));  // v12 += s5
        a.sop2(kSop2AddI32, 0u, Sgpr(0u), Inline(1u));      // s0 += 1
        a.sopc(kSopcCmpLtU32, Sgpr(0u), Sgpr(1u));
        const size_t repeat_at = a.pc();
        a.sopp(kSoppCbranchScc1);
        const size_t exit = a.pc();
        FzBindBranch(a, leave_at, exit);
        FzBindBranch(a, repeat_at, header);
    }

    // The epilogue: four stores, each a destination-ring value (or the
    // reduction's answer) at the lane's own offset.
    void Epilogue() {
        FzLaneByteOffset(a, kFzOffset, kFzLane);
        for (uint32_t out = 0; out < 4; ++out) {
            const uint32_t value =
                kFzDstRing + rng->U32(kFzDstRingSize);
            a.global(0x01Cu, 0u, value, kFzOffset, out * 4u);  // store dword
        }
        a.stop();
    }
};

// Generates one structured program from a seed.
FzProgram FzGenerateProgram(uint64_t seed) {
    FzRng rng;
    rng.state = seed;
    FzGen gen;
    gen.rng = &rng;
    gen.Header();
    const uint32_t ops = 4u + rng.U32(20u);
    uint32_t regions = 0;
    for (uint32_t step = 0; step < ops; ++step) {
        if (regions < 2 && rng.Chance(5)) {
            gen.DivergentRegion();
            ++regions;
        } else {
            gen.BodyOp(step);
        }
    }
    if (rng.Chance(3)) gen.WaveReduction();
    gen.Epilogue();

    FzProgram out;
    out.program.stage = rdna2::HwStage::Cs;
    out.program.threads = {32u, 1u, 1u};
    out.program.wave64 = false;
    out.program.vgprs = 32;
    out.program.sgprs = 32;
    out.program.lds_bytes = 0;
    out.program.code = std::move(gen.a.code);
    out.ranges = std::move(gen.a.ranges);
    return out;
}

}  // namespace

namespace {

// The seed list. Every arm walks the same list, so a seed number names the
// same stream in every run.
constexpr uint64_t kFzSeeds[] = {
    0xF700000000000001ull, 0xF700000000000002ull, 0xF700000000000003ull,
    0xF700000000000004ull, 0xF700000000000005ull, 0xF700000000000006ull,
    0xF700000000000007ull, 0xF700000000000008ull, 0xF700000000000009ull,
    0xF70000000000000Aull, 0xF70000000000000Bull, 0xF70000000000000Cull,
};
constexpr size_t kFzSeedCount = sizeof(kFzSeeds) / sizeof(kFzSeeds[0]);

uint64_t FzHash(const std::vector<uint8_t>& bytes) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint8_t b : bytes) {
        hash = (hash ^ b) * 0x100000001B3ull;
    }
    return hash;
}

}  // namespace

namespace {

// Lifts `program` and judges it the three ways the structured arm requires:
// the lift answers, the report names no unsupported opcode, and the module
// the lift emits is byte-identical when the same program is lifted again.
// When dxil.dll is present the module also has to pass it. Returns false
// with the reason in `why` on the first requirement that fails.
bool FzLiftAndJudge(const rdna2::NativeProgram& program, const char* what,
                    std::string* why, rdna2::LiftReport* out_report = nullptr) {
    rdna2::LiftOptions options;
    options.host_wave_size = 32;
    std::vector<uint8_t> first;
    rdna2::LiftReport report;
    const blackwall::Status st = rdna2::LiftRdna2ToDxil(program, first, options, &report);
    if (!st.ok()) {
        *why = std::string(what) + ": lift refused: " + st.message;
        return false;
    }
    if (!report.unsupported_opcodes.empty()) {
        *why = std::string(what) + ": the lift named unsupported opcodes";
        return false;
    }
    std::vector<uint8_t> second;
    const blackwall::Status st2 = rdna2::LiftRdna2ToDxil(program, second, options, nullptr);
    if (!st2.ok()) {
        *why = std::string(what) + ": the re-lift refused";
        return false;
    }
    if (first != second) {
        *why = std::string(what) + ": the re-lift is not byte-identical";
        return false;
    }
    blackwall::dxil::DxilValidationResult validation =
        blackwall::dxil::ValidateDxbcContainer(first);
    if (validation.available && !validation.passed) {
        *why = std::string(what) + ": dxil.dll refused: " + validation.error;
        return false;
    }
    if (out_report != nullptr) *out_report = report;
    return true;
}

}  // namespace

int main() {
    // Whether dxil.dll answered at all, printed once so a run without it is
    // an honest run and not a silently weaker one. The path answer, not an
    // empty-container validation call: the validator returns early on an
    // empty container before it ever reaches the DLL.
    const bool dxil_available =
        !blackwall::dxil::FindDxilDllPath().empty();
    std::cout << "[f70-fuzz] dxil.dll "
              << (dxil_available ? "available" : "NOT available: the "
                                                 "structured arm runs "
                                                 "without validation")
              << "\n";

    // --- Arm 1: the structured programs ---------------------------------
    uint64_t distinct_modules = 0;
    {
        uint64_t first_hash = 0;
        bool have_first = false;
        for (size_t i = 0; i < kFzSeedCount; ++i) {
            const FzProgram generated = FzGenerateProgram(kFzSeeds[i]);
            FZ_CHECK(generated.program.code.size() > 0);
            FZ_CHECK(!generated.ranges.empty());
            std::string why;
            rdna2::LiftReport report;
            if (!FzLiftAndJudge(generated.program, "structured", &why, &report)) {
                std::cerr << "[test_f70_rdna2_fuzz] seed " << i << " (0x"
                          << std::hex << kFzSeeds[i] << std::dec << "): " << why
                          << "\n";
                return 1;
            }
            const uint64_t hash = FzHash(generated.program.code);
            if (!have_first) {
                first_hash = hash;
                have_first = true;
            } else if (hash != first_hash) {
                ++distinct_modules;
            }
        }
        // A generator that always emitted the same module proves nothing
        // about the lifter; the seed set has to produce more than one.
        FZ_CHECK(distinct_modules > 0);
    }
    std::cout << "[f70-fuzz] structured: " << kFzSeedCount
              << " programs lifted, validated, re-lifted identical ("
              << (1 + distinct_modules) << " distinct modules)\n";

    // --- Arm 2: the mutants ---------------------------------------------
    {
        uint32_t refused = 0;
        uint32_t lifted = 0;
        uint32_t validated = 0;
        for (size_t i = 0; i < kFzSeedCount; ++i) {
            FzProgram generated = FzGenerateProgram(kFzSeeds[i]);
            FzRng rng;
            rng.state = 0xF701000000000000ull + kFzSeeds[i];
            // Four mutants per seed, each flipping one to three bits inside
            // the ranges the generator marked: operand fields only, never
            // an opcode field and never a branch offset.
            for (uint32_t mutant = 0; mutant < 4; ++mutant) {
                rdna2::NativeProgram copy = generated.program;
                const uint32_t flips = 1u + rng.U32(3u);
                for (uint32_t flip = 0; flip < flips; ++flip) {
                    const FzWordRange& range =
                        generated.ranges[rng.U32(static_cast<uint32_t>(
                            generated.ranges.size()))];
                    const uint32_t bit =
                        range.low + rng.U32(range.high - range.low + 1u);
                    copy.code[range.offset + (bit / 8u)] ^=
                        static_cast<uint8_t>(1u << (bit % 8u));
                }
                std::vector<uint8_t> module;
                rdna2::LiftReport report;
                const blackwall::Status st = rdna2::LiftRdna2ToDxil(
                    copy, module, rdna2::LiftOptions{}, &report);
                if (st.ok()) {
                    ++lifted;
                    FZ_CHECK(!module.empty());
                    if (dxil_available) {
                        blackwall::dxil::DxilValidationResult validation =
                            blackwall::dxil::ValidateDxbcContainer(module);
                        FZ_CHECK(validation.passed);
                        ++validated;
                    }
                } else {
                    ++refused;
                    FZ_CHECK(!st.message.empty());
                }
            }
        }
        // The contract the issue names is per mutant: an operand mutant
        // ends either cleanly refused or lifted, and a lifted one is
        // dxil.dll-validated when the validator is on the host. Operand
        // bit flips inside the ranges the generator marked never change an
        // opcode, so on this lifter they all lift; the refusal half of the
        // contract is the word soup's and the codec arm's business.
        std::cout << "[f70-fuzz] mutants: " << (kFzSeedCount * 4u) << " runs, "
                  << lifted << " lifted (" << validated
                  << " validated), " << refused << " cleanly refused\n";
    }

    // --- Arm 3: the word soup -------------------------------------------
    {
        uint32_t refused = 0;
        uint32_t lifted = 0;
        for (uint32_t i = 0; i < 32; ++i) {
            FzRng rng;
            rng.state = 0xF702000000000000ull + i;
            rdna2::NativeProgram soup;
            soup.stage = rdna2::HwStage::Cs;
            soup.threads = {1u, 1u, 1u};
            soup.wave64 = false;
            soup.vgprs = 8;
            soup.sgprs = 8;
            const uint32_t words = 8u + rng.U32(56u);
            for (uint32_t w = 0; w < words; ++w) {
                const uint32_t value = static_cast<uint32_t>(rng.Next());
                for (int b = 0; b < 4; ++b) {
                    soup.code.push_back(
                        static_cast<uint8_t>((value >> (8 * b)) & 0xFFu));
                }
            }
            std::vector<uint8_t> module;
            const blackwall::Status st = rdna2::LiftRdna2ToDxil(soup, module);
            if (st.Ok()) {
                ++lifted;
            } else {
                ++refused;
            }
        }
        std::cout << "[f70-fuzz] word soup: 32 streams, " << lifted
                  << " lifted, " << refused << " refused, none crashed\n";
    }

    // --- Arm 4: the malformed codec input --------------------------------
    {
        FzRng rng;
        rng.state = 0xF703000000000000ull;
        uint32_t refused = 0;
        uint32_t accepted = 0;
        for (uint32_t i = 0; i < 64; ++i) {
            // The BCPack rANS decoder: seeded random bytes, a seeded random
            // header (the format a bounded set, the block count small).
            std::vector<uint8_t> bytes(1u + rng.U32(256u));
            for (uint8_t& b : bytes) b = static_cast<uint8_t>(rng.Next());
            blackwall::io::BcPackHeader header;
            header.format = static_cast<blackwall::io::BcPackFormat>(rng.U32(8u));
            header.block_count = rng.U32(64u);
            std::vector<uint8_t> out;
            if (blackwall::io::DecodeBcPack(bytes.data(), bytes.size(), header,
                                            out)
                    .ok()) {
                ++accepted;
            } else {
                ++refused;
            }

            // The DirectStorage source decoders: every kind word including
            // the ones no kind names, random bytes, a bounded destination.
            const uint8_t kind = static_cast<uint8_t>(rng.U32(8u));
            std::vector<uint8_t> ds_out;
            const blackwall::Status ds = blackwall::io::DsDecodeSource(
                static_cast<blackwall::io::DsCompression>(kind),
                static_cast<uint8_t>(rng.U32(16u)), bytes.data(), bytes.size(),
                64u + rng.U32(4096u), ds_out);
            if (ds.Ok()) {
                ++accepted;
            } else {
                ++refused;
            }

            // The GDeflate tile stream and the zlib stream, each fed the
            // random bytes whole and a bit-flipped copy of them.
            std::vector<uint8_t> flipped = bytes;
            flipped[rng.U32(static_cast<uint32_t>(flipped.size()))] ^=
                static_cast<uint8_t>(1u << rng.U32(8u));
            std::vector<uint8_t> gd_out;
            if (blackwall::io::DsDecodeGDeflate(flipped.data(), flipped.size(),
                                                gd_out)
                    .ok()) {
                ++accepted;
            } else {
                ++refused;
            }
            std::vector<uint8_t> zlib_out;
            if (blackwall::io::DsInflateZlib(bytes.data(), bytes.size(),
                                             zlib_out)
                    .ok()) {
                ++accepted;
            } else {
                ++refused;
            }

            // The XG texture layout computer: seeded dimensions and a
            // format the small known set or a random byte names.
            XG_TEXTURE2D_DESC desc{};
            desc.Width = 1u + rng.U32(4096u);
            desc.Height = 1u + rng.U32(4096u);
            desc.MipLevels = rng.U32(17u);
            desc.ArraySize = 1u + rng.U32(4u);
            static const uint32_t kFormats[] = {28u, 61u, 71u, 74u, 77u, 87u,
                                                98u};
            desc.Format = rng.Chance(2)
                              ? kFormats[rng.U32(7u)]
                              : static_cast<uint32_t>(rng.U32(256u));
            desc.SampleDesc.Count = 1u + rng.U32(4u);
            desc.SwizzleMode = rng.U32(256u);
            XG_RESOURCE_LAYOUT layout{};
            blackwall::gpu::xg::ComputeTexture2DLayout(desc, &layout);
            ++accepted;  // the layout answers for every input it is given
        }
        std::cout << "[f70-fuzz] codec round 1: 320 runs, " << accepted
                  << " answered, " << refused << " refused, none crashed\n";
    }

    // The audio and container decoders, which live behind the shim DLLs.
    {
        FzRng rng;
        rng.state = 0xF704000000000000ull;
        uint32_t refused = 0;
        uint32_t accepted = 0;
        for (uint32_t i = 0; i < 32; ++i) {
            std::vector<uint8_t> bytes(1u + rng.U32(2047u));
            for (uint8_t& b : bytes) b = static_cast<uint8_t>(rng.Next());

            // The XMA2 packet bridge: a bounded PCM window per packet.
            float xma_pcm[256 * 2] = {};
            uint32_t xma_frames = 0xFFFFFFFFu;
            uint16_t xma_channels = 0;
            const int32_t xma = Xma2DecodePacket(
                bytes.data(), static_cast<uint32_t>(bytes.size()), xma_pcm,
                256u, &xma_frames, &xma_channels);
            if (xma >= 0) {
                FZ_CHECK(xma_frames <= 256u);
                ++accepted;
            } else {
                ++refused;
            }

            // The Opus packet decoder: the same bounded-PCM contract.
            float opus_pcm[5760 * 2] = {};
            XAPU_OPUS_INFO opus_info{};
            const int32_t opus = XApuDecodeOpusPacket(
                bytes.data(), static_cast<uint32_t>(bytes.size()), opus_pcm,
                5760u, &opus_info);
            if (opus == XAPU_STATUS_OK) {
                ++accepted;
            } else {
                ++refused;
            }
        }
        std::cout << "[f70-fuzz] audio: 64 packets, " << accepted
                  << " answered, " << refused << " refused, none crashed\n";
    }

    // The Bink 2 container opener: seeded malformed files the opener has to
    // refuse or open, never crash on.
    {
        const std::filesystem::path dir =
            std::filesystem::path(BLACKWALL_BINARY_DIR) / "f70-fuzz";
        std::filesystem::create_directories(dir);
        FzRng rng;
        rng.state = 0xF705000000000000ull;
        uint32_t refused = 0;
        uint32_t opened = 0;
        for (uint32_t i = 0; i < 32; ++i) {
            const std::filesystem::path file = dir / ("bink-" + std::to_string(i) + ".bik");
            std::vector<uint8_t> bytes(8u + rng.U32(504u));
            for (uint8_t& b : bytes) b = static_cast<uint8_t>(rng.Next());
            {
                std::ofstream out(file, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<std::streamsize>(bytes.size()));
                FZ_CHECK(out.good());
            }
            const uint32_t flags = rng.Chance(2) ? 0u : 0x00000001u;
            BINK* bink = BinkOpen(file.string().c_str(), flags);
            if (bink != nullptr) {
                ++opened;
                BinkClose(bink);
            } else {
                ++refused;
            }
        }
        std::cout << "[f70-fuzz] bink2: 32 files, " << opened << " opened, "
                  << refused << " refused, none crashed\n";
    }

    std::cout << "test_f70_rdna2_fuzz: OK\n";
    return 0;
}
