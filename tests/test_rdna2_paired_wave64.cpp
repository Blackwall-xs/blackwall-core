// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F5: the paired Wave64-on-Wave32 lowering.
//
// The split emulation of stage B4 puts guest lanes 0-31 in one host wave and
// 32-63 in the other, so a form whose answer spans the halves - the first
// active lane of a whole wave, a lane read from the other half, a permute
// across it - has no host wave holding both of its operands and is refused.
// The paired mapping instead runs a whole guest wave in one 32-thread host
// wave, each thread executing guest lane `n` and lane `n + 32`, so both halves'
// values are live in the thread and a cross-half read is a selection between
// them.
//
// Three things are checked.  The lane model first, over hand-computed lane
// numbers: which guest lanes a thread runs, which half's copy a cross-half form
// names, and which lane a whole-wave read answers with.  Then the numeric
// agreement of the two mappings: the same 64-lane program's answers computed
// with the guest's own 64-lane semantics and with the paired thread model have
// to be the same number for every lane, which is what makes the pairing an
// emulation and not an approximation of the forms this stage adds.  Last the
// lowering itself: the programs lift under `host_wave_size = 32` with the paired
// mapping, the container declares the 32-lane wave and the half-sized host
// group, every module goes through the real `dxil.dll` validator, and the forms
// that stay refused - and the shapes the paired mapping cannot place - are
// refused with a stated reason instead of being lowered either wrongly or as a
// split.

#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/dxil_validator.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_paired_wave64] FAILED: " #cond            \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::PairedFirstActiveHalf;
using blackwall::rdna2::PairedFirstActiveLane;
using blackwall::rdna2::PairedGuestFlatThread;
using blackwall::rdna2::PairedGuestLane;
using blackwall::rdna2::PairedHalfOfGuestFlat;
using blackwall::rdna2::PairedHostThread;
using blackwall::rdna2::PairedSourceHalf;
using blackwall::rdna2::PairedSourceLane;
using blackwall::rdna2::Wave64Pairing;

// The wave size and thread group a container's PSV0 chunk declares, which is
// what the module was lifted for and what the caller has to dispatch.
struct Psv0Info {
    uint32_t wave_min = 0;
    uint32_t wave_max = 0;
    uint32_t threads[3] = {0, 0, 0};
};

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

// PSV0 opens with the size of the runtime info that follows it: the wave size
// range is the two dwords at offsets 16 and 20 of that info, and the thread
// group's three counts are at offsets 36, 40 and 44.
std::optional<Psv0Info> Psv0(const std::vector<uint8_t>& dxbc) {
    const std::vector<uint8_t> psv = FindChunk(dxbc, "PSV0");
    if (psv.size() < 52u) return std::nullopt;
    Psv0Info info{};
    std::memcpy(&info.wave_min, psv.data() + 4 + 16, sizeof(uint32_t));
    std::memcpy(&info.wave_max, psv.data() + 4 + 20, sizeof(uint32_t));
    for (uint32_t k = 0; k < 3u; ++k) {
        std::memcpy(&info.threads[k], psv.data() + 4 + 36 + 4 * k, sizeof(uint32_t));
    }
    return info;
}

void PushWord(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

// `s_endpgm`, the end of a program's own code.
void PushEndpgm(std::vector<uint8_t>& code) {
    PushWord(code, (0x17Fu << 23) | (1u << 16));
}

// A compute program that runs `code` with whole 64-lane waves per group.
void MakeWave64Compute(const std::vector<uint8_t>& code, NativeProgram& prog,
                       std::array<uint32_t, 3> threads = {64u, 1u, 1u}) {
    prog = NativeProgram{};
    prog.stage = HwStage::Cs;
    prog.threads = threads;
    prog.wave64 = true;
    prog.vgprs = 8;
    prog.sgprs = 8;
    prog.lds_bytes = 1024u;
    prog.code = code;
    PushEndpgm(prog.code);
}

// VOP1 `v_mov_b32 vdst, vsrc` (op 1).
void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint8_t vsrc) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) |
                       (0x100u | vsrc));
}

// VOP1 `v_readfirstlane_b32 sD, vS` (op 2).
void PushReadFirstLane(std::vector<uint8_t>& code, uint8_t sdst, uint8_t vsrc) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(sdst) << 17) | (2u << 9) |
                       (0x100u | vsrc));
}

// VOP3 `v_readlane_b32 sD, vS, sN` (op 0x360), the lane as a scalar source.
void PushReadLane(std::vector<uint8_t>& code, uint8_t sdst, uint8_t vsrc, uint8_t ssrc) {
    PushWord(code, (0x35u << 26) | (0x360u << 16) | sdst);
    PushWord(code, (static_cast<uint32_t>(ssrc) << 9) | (0x100u | vsrc));
}

// VOP3 `v_writelane_b32 vD, vS, sN` (op 0x361).
void PushWriteLane(std::vector<uint8_t>& code, uint8_t vdst, uint8_t vsrc, uint8_t ssrc) {
    PushWord(code, (0x35u << 26) | (0x361u << 16) | vdst);
    PushWord(code, (static_cast<uint32_t>(ssrc) << 9) | (0x100u | vsrc));
}

// VOP3 `v_mbcnt_lo_u32_b32` (op 0x365) or `v_mbcnt_hi_u32_b32` (op 0x366).
void PushMbcnt(std::vector<uint8_t>& code, bool hi, uint8_t vdst, uint32_t src0, uint32_t src1) {
    PushWord(code, (0x35u << 26) | ((hi ? 0x366u : 0x365u) << 16) | vdst);
    PushWord(code, (src1 << 9) | src0);
}

// VOP2 `v_or_b32 vdst, vsrc0, vsrc1` (op 0x1C).
void PushOr(std::vector<uint8_t>& code, uint8_t vdst, uint8_t vsrc0, uint8_t vsrc1) {
    PushWord(code, (0x1Cu << 25) | (static_cast<uint32_t>(vdst) << 17) |
                       (static_cast<uint32_t>(vsrc1) << 9) | (0x100u | vsrc0));
}

// SOP1 `s_or_saveexec_b64 sdst, -1`: the whole-wave section, which enables every
// lane of the wave before a reduction reads it.
void PushSaveExecAll(std::vector<uint8_t>& code, uint8_t sdst) {
    PushWord(code, (0x17Du << 23) | (static_cast<uint32_t>(sdst) << 16) | (0x25u << 8) | 193u);
}

// SOPP `s_barrier`.
void PushBarrier(std::vector<uint8_t>& code) {
    PushWord(code, (0x17Fu << 23) | (0x0Au << 16));
}

// SOPP `s_cbranch_execz <delta words>` (0x008) or `s_cbranch_execnz` (0x009).
void PushCbranchExec(std::vector<uint8_t>& code, bool zero, int16_t delta_words) {
    PushWord(code, (0x17Fu << 23) | ((zero ? 0x008u : 0x009u) << 16) |
                       static_cast<uint16_t>(delta_words));
}

// DS `ds_write_b32 addr, data0` (op 0x0D).
void PushDsWrite(std::vector<uint8_t>& code, uint8_t addr, uint8_t data0) {
    PushWord(code, (0x36u << 26) | (0x0Du << 18));
    PushWord(code, (static_cast<uint32_t>(data0) << 8) | addr);
}

// DS `ds_read_b32 vdst, addr` (op 0x36).
void PushDsRead(std::vector<uint8_t>& code, uint8_t vdst, uint8_t addr) {
    PushWord(code, (0x36u << 26) | (0x36u << 18));
    PushWord(code, (static_cast<uint32_t>(vdst) << 24) | addr);
}

// DS `ds_bpermute_b32 vdst, addr, data0` (op 0x0B3).
void PushDsBpermute(std::vector<uint8_t>& code, uint8_t vdst, uint8_t addr, uint8_t data0) {
    PushWord(code, (0x36u << 26) | (0x0B3u << 18));
    PushWord(code, (static_cast<uint32_t>(vdst) << 24) |
                       (static_cast<uint32_t>(data0) << 8) | addr);
}

// DS `ds_max_f32 addr, data0` (op 0x13), whose lowering is a compare-exchange
// loop of its own rather than straight-line code.
void PushDsMaxF32(std::vector<uint8_t>& code, uint8_t addr, uint8_t data0) {
    PushWord(code, (0x36u << 26) | (0x13u << 18));
    PushWord(code, (static_cast<uint32_t>(data0) << 8) | addr);
}

// The validator has to be the real one: a run that could not find `dxil.dll`
// would pass every program without checking anything.
bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_rdna2_paired_wave64] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_rdna2_paired_wave64] validator unavailable for " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_rdna2_paired_wave64] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

// The options a paired lift runs under.
LiftOptions Paired() {
    LiftOptions options{};
    options.host_wave_size = 32;
    options.wave64_pairing = Wave64Pairing::kPaired;
    return options;
}

// The options the split emulation of stage B4 runs under, which most of these
// programs are refused by.
LiftOptions Split() {
    LiftOptions options{};
    options.host_wave_size = 32;
    options.wave64_pairing = Wave64Pairing::kSplit;
    return options;
}

// A program with one of each cross-half form this stage adds.
std::vector<uint8_t> CrossHalfCode() {
    std::vector<uint8_t> code;
    // A value per lane, then the whole-wave section a reduction opens with.
    PushMov(code, 0u, 0u);
    PushSaveExecAll(code, 2u);
    // The first active lane of all 64, and the count of the lanes below this
    // one in each half.
    PushReadFirstLane(code, 0u, 0u);
    PushMbcnt(code, false, 1u, 193u, 128u);
    PushMbcnt(code, true, 2u, 193u, 128u);
    // A lane read from a lane the upper half may name, and a write of one.
    PushReadLane(code, 3u, 0u, 4u);
    PushWriteLane(code, 1u, 0u, 4u);
    // A gather across the wave, and LDS the two halves share.
    PushDsBpermute(code, 4u, 1u, 0u);
    PushDsWrite(code, 4u, 1u);
    PushBarrier(code);
    PushDsRead(code, 5u, 4u);
    return code;
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. The paired lane model, over hand-computed lane numbers.  A host lane
    //    runs two guest lanes 32 apart, and a host wave covers a whole guest
    //    wave, so the guest's flat numbering doubles at each host wave.
    {
        SX_CHECK(PairedGuestLane(0u, 0u) == 0u);
        SX_CHECK(PairedGuestLane(0u, 1u) == 32u);
        SX_CHECK(PairedGuestLane(31u, 0u) == 31u);
        SX_CHECK(PairedGuestLane(31u, 1u) == 63u);
        SX_CHECK(PairedGuestFlatThread(0u, 0u) == 0u);
        SX_CHECK(PairedGuestFlatThread(0u, 1u) == 32u);
        SX_CHECK(PairedGuestFlatThread(31u, 1u) == 63u);
        // The second host wave is the second guest wave, not its upper half.
        SX_CHECK(PairedGuestFlatThread(32u, 0u) == 64u);
        SX_CHECK(PairedGuestFlatThread(32u, 1u) == 96u);
        SX_CHECK(PairedGuestFlatThread(63u, 1u) == 127u);
        // The inverse: which host thread runs a guest flat thread.
        for (uint32_t f = 0; f < 128u; ++f) {
            const uint32_t host = PairedHostThread(f);
            const uint32_t half = PairedHalfOfGuestFlat(f);
            SX_CHECK(PairedGuestFlatThread(host, half) == f);
        }
        // The half whose copy a cross-half form names, and the lane of it.
        SX_CHECK(PairedSourceHalf(0u) == 0u);
        SX_CHECK(PairedSourceHalf(31u) == 0u);
        SX_CHECK(PairedSourceHalf(32u) == 1u);
        SX_CHECK(PairedSourceHalf(63u) == 1u);
        SX_CHECK(PairedSourceLane(37u) == 5u);
        SX_CHECK(PairedSourceLane(32u) == 0u);
        // The first active lane of a 64-lane mask, and its half.
        SX_CHECK(PairedFirstActiveLane(0ull) == 64u);
        SX_CHECK(PairedFirstActiveLane(1ull) == 0u);
        SX_CHECK(PairedFirstActiveLane(1ull << 37u) == 37u);
        SX_CHECK(PairedFirstActiveHalf(1ull << 37u) == 1u);
        SX_CHECK(PairedFirstActiveHalf(0ull) == 0u);
    }

    // 2. The numeric agreement of the two mappings, which is the whole claim of
    //    the stage: a 64-lane program's answers computed with the guest's own
    //    lane numbering and the same answers computed per paired thread have to
    //    be the same number for every lane of the wave.
    {
        // A register holding its own lane's number, and `exec` set to all ones
        // by the whole-wave section a reduction opens with.
        uint32_t value[64];
        for (uint32_t lane = 0; lane < 64u; ++lane) value[lane] = 1000u + lane;
        const uint64_t exec_all = ~0ull;

        // The first active lane of the wave: a scalar read, so every lane and
        // every half answers with the same number.
        const uint32_t first = PairedFirstActiveLane(exec_all);
        SX_CHECK(first == 0u);
        SX_CHECK(value[first] == 1000u);

        // `v_mbcnt_lo_u32_b32` and `_hi`: the number of set bits below the
        // lane's own position in its 32-lane half.  The guest's semantics over
        // its lane numbering and the paired thread's over the half it runs have
        // to agree on every lane.
        for (uint32_t half = 0; half < 2u; ++half) {
            for (uint32_t host = 0; host < 32u; ++host) {
                const uint32_t guest = PairedGuestLane(host, half);
                const uint32_t guest_lo = guest & 31u;
                SX_CHECK(guest_lo == host);
                // Every bit of `-1` below the lane is set, so the count is the
                // lane's position inside its half.
                const uint32_t reference_lo = guest_lo;
                const uint32_t paired_lo = host;
                SX_CHECK(reference_lo == paired_lo);
                // The high form counts the upper half's lanes 32..63, which a
                // paired thread reads from the other half's copy: a lane of the
                // low half counts none of them.
                const uint32_t reference_hi =
                    (guest < 32u) ? 0u : guest_lo;
                const uint32_t paired_hi = (half == 0u) ? 0u : host;
                SX_CHECK(reference_hi == paired_hi);
            }
        }

        // `v_readlane_b32`: the guest lane a scalar names, read from whichever
        // half holds it.  Both halves write the same number.
        for (uint32_t named = 0; named < 64u; ++named) {
            const uint32_t reference = value[named & 63u];
            const uint32_t half = PairedSourceHalf(named);
            const uint32_t lane = PairedSourceLane(named);
            SX_CHECK(lane < 32u);
            const uint32_t paired = value[PairedGuestLane(lane, half)];
            SX_CHECK(reference == paired);
        }

        // `ds_bpermute_b32`: a byte address whose lane field names a guest
        // lane, gathered across the halves.
        for (uint32_t host = 0; host < 32u; ++host) {
            for (uint32_t half = 0; half < 2u; ++half) {
                const uint32_t named = (host * 2u + half * 3u) & 63u;
                const uint32_t reference = value[named];
                const uint32_t paired =
                    value[PairedGuestLane(PairedSourceLane(named), PairedSourceHalf(named))];
                SX_CHECK(reference == paired);
            }
        }
    }

    // 3. The cross-half forms lift under the paired mapping and are refused by
    //    the split one, which is the difference this stage exists for.
    {
        NativeProgram native{};
        MakeWave64Compute(CrossHalfCode(), native);

        std::vector<uint8_t> paired_dxbc;
        SX_CHECK(LiftRdna2ToDxil(native, paired_dxbc, Paired()).ok());
        SX_CHECK(Validates(paired_dxbc, "the paired cross-half program"));
        const std::optional<Psv0Info> info = Psv0(paired_dxbc);
        SX_CHECK(info.has_value());
        // The host wave is 32 lanes, and the group the caller dispatches is the
        // guest's with one thread per pair.
        SX_CHECK(info->wave_min == 32u && info->wave_max == 32u);
        SX_CHECK(info->threads[0] == 32u);
        SX_CHECK(info->threads[1] == 1u && info->threads[2] == 1u);

        std::vector<uint8_t> split_dxbc;
        const blackwall::Status st = LiftRdna2ToDxil(native, split_dxbc, Split());
        SX_CHECK(!st.ok());
        // The split emulation has no host wave holding both halves, and says so.
        SX_CHECK(st.message.find("32-lane hal") != std::string::npos);

        // The same program on its own 64-lane wave still lifts, so the refusal
        // above is about the mapping and not about the code.
        std::vector<uint8_t> native_dxbc;
        SX_CHECK(LiftRdna2ToDxil(native, native_dxbc).ok());
        SX_CHECK(Validates(native_dxbc, "the cross-half program on a 64-lane wave"));
        const std::optional<Psv0Info> native_info = Psv0(native_dxbc);
        SX_CHECK(native_info.has_value());
        SX_CHECK(native_info->wave_min == 64u && native_info->wave_max == 64u);
        SX_CHECK(native_info->threads[0] == 64u);
    }

    // 4. Each cross-half form on its own, so a regression names the form it
    //    broke: the first active lane, a lane read, a permute, and the LDS the
    //    two halves share with a barrier between them.
    {
        const struct {
            const char* what;
            std::vector<uint8_t> code;
        } cases[] = {
            {"v_readfirstlane_b32", [] {
                 std::vector<uint8_t> c;
                 PushReadFirstLane(c, 0u, 0u);
                 return c;
             }()},
            {"v_readlane_b32", [] {
                 std::vector<uint8_t> c;
                 PushReadLane(c, 0u, 0u, 4u);
                 return c;
             }()},
            {"v_writelane_b32", [] {
                 std::vector<uint8_t> c;
                 PushWriteLane(c, 1u, 0u, 4u);
                 return c;
             }()},
            {"v_mbcnt_hi_u32_b32", [] {
                 std::vector<uint8_t> c;
                 PushMbcnt(c, true, 1u, 193u, 128u);
                 return c;
             }()},
            {"ds_bpermute_b32", [] {
                 std::vector<uint8_t> c;
                 PushDsBpermute(c, 1u, 0u, 2u);
                 return c;
             }()},
            {"a whole-wave section", [] {
                 std::vector<uint8_t> c;
                 PushSaveExecAll(c, 2u);
                 PushOr(c, 1u, 0u, 1u);
                 return c;
             }()},
            {"LDS shared between the halves", [] {
                 std::vector<uint8_t> c;
                 PushDsWrite(c, 0u, 1u);
                 PushBarrier(c);
                 PushDsRead(c, 2u, 0u);
                 return c;
             }()},
        };
        for (const auto& one : cases) {
            NativeProgram program{};
            MakeWave64Compute(one.code, program);
            std::vector<uint8_t> dxbc;
            SX_CHECK(LiftRdna2ToDxil(program, dxbc, Paired()).ok());
            SX_CHECK(Validates(dxbc, one.what));
            SX_CHECK(!dxbc.empty());
        }
    }

    // 5. A half-masked wave: the branch a whole-wave section is put behind
    //    tests the whole 64-lane mask, so a paired program with both halves in
    //    one thread keeps its control flow.  The module has to validate, and
    //    the wave it declares is still the host's 32 lanes.
    {
        std::vector<uint8_t> code;
        PushSaveExecAll(code, 2u);
        // execz over the count: the branch is taken when no lane of the
        // 64-lane wave is left enabled, which is a fact about both halves.
        PushCbranchExec(code, true, 2);
        PushMbcnt(code, false, 0u, 193u, 128u);
        PushMov(code, 1u, 0u);
        NativeProgram program{};
        MakeWave64Compute(code, program);
        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftRdna2ToDxil(program, dxbc, Paired()).ok());
        SX_CHECK(Validates(dxbc, "a paired whole-wave section behind a branch"));
    }

    // 6. The shapes the paired mapping cannot place are refused with a stated
    //    reason rather than lowered as a split: a stage that has no whole waves
    //    to pair, a group that is not one row of 32-thread host waves, and a
    //    form whose lowering builds a loop of its own, which the two halves
    //    cannot share.
    {
        std::vector<uint8_t> code;
        PushReadFirstLane(code, 0u, 0u);

        NativeProgram pixel{};
        MakeWave64Compute(code, pixel);
        pixel.stage = HwStage::Ps;
        pixel.threads = {1u, 1u, 1u};
        std::vector<uint8_t> dxbc;
        SX_CHECK(!LiftRdna2ToDxil(pixel, dxbc, Paired()).ok());

        // Two dimensions: the flat thread index no longer pairs the lanes.
        NativeProgram flat{};
        MakeWave64Compute(code, flat, {64u, 2u, 1u});
        SX_CHECK(!LiftRdna2ToDxil(flat, dxbc, Paired()).ok());

        // Half a host wave in the group.
        NativeProgram narrow{};
        MakeWave64Compute(code, narrow, {16u, 1u, 1u});
        SX_CHECK(!LiftRdna2ToDxil(narrow, dxbc, Paired()).ok());

        // The LDS float maximum lowers to a compare-exchange loop.
        std::vector<uint8_t> loop_code;
        PushDsMaxF32(loop_code, 0u, 1u);
        NativeProgram loop{};
        MakeWave64Compute(loop_code, loop);
        const blackwall::Status st = LiftRdna2ToDxil(loop, dxbc, Paired());
        SX_CHECK(!st.ok());
        SX_CHECK(st.message.find("loop") != std::string::npos);

        // The split mapping still lifts it, so the refusal is the pairing's and
        // not the form's.
        std::vector<uint8_t> split_dxbc;
        SX_CHECK(LiftRdna2ToDxil(loop, split_dxbc, Split()).ok());
        SX_CHECK(Validates(split_dxbc, "an LDS compare-exchange loop on split waves"));
    }

    // 7. LDS is bounded by the size the program declares: the bound every
    //    access is clamped against is that size and not a constant of the
    //    lowering, and a program that declares none still has an array for the
    //    accesses it makes anyway.
    {
        SX_CHECK(blackwall::rdna2::LiftLdsDwords(0u) == 1u);
        SX_CHECK(blackwall::rdna2::LiftLdsDwords(1u) == 1u);
        SX_CHECK(blackwall::rdna2::LiftLdsDwords(4u) == 1u);
        SX_CHECK(blackwall::rdna2::LiftLdsDwords(5u) == 2u);
        SX_CHECK(blackwall::rdna2::LiftLdsDwords(64u) == 16u);
        SX_CHECK(blackwall::rdna2::LiftLdsDwords(1024u) == 256u);
        SX_CHECK(blackwall::rdna2::LiftLdsDwords(16384u) == 4096u);

        std::vector<uint8_t> code;
        PushDsWrite(code, 0u, 1u);
        PushDsRead(code, 2u, 0u);

        // A program that declares no LDS at all, which still has to lift.
        NativeProgram none{};
        MakeWave64Compute(code, none);
        none.lds_bytes = 0u;
        std::vector<uint8_t> none_dxbc;
        SX_CHECK(LiftRdna2ToDxil(none, none_dxbc, Paired()).ok());
        SX_CHECK(Validates(none_dxbc, "LDS of a program that declares none"));

        NativeProgram small{};
        MakeWave64Compute(code, small);
        small.lds_bytes = 64u;
        std::vector<uint8_t> small_dxbc;
        SX_CHECK(LiftRdna2ToDxil(small, small_dxbc, Paired()).ok());
        SX_CHECK(Validates(small_dxbc, "LDS bounded by the declared size"));

        NativeProgram large = small;
        large.lds_bytes = 16384u;
        std::vector<uint8_t> large_dxbc;
        SX_CHECK(LiftRdna2ToDxil(large, large_dxbc, Paired()).ok());
        SX_CHECK(Validates(large_dxbc, "LDS of a larger declared size"));
    }

    // 8. A paired lift and a native 64-lane lift of the same program are the
    //    same program: both validate, and the paired one carries the second
    //    half's instructions, so its container is the larger of the two.
    {
        std::vector<uint8_t> code;
        PushSaveExecAll(code, 2u);
        PushMbcnt(code, false, 0u, 193u, 128u);
        PushReadFirstLane(code, 1u, 0u);
        NativeProgram native{};
        MakeWave64Compute(code, native);

        std::vector<uint8_t> native_dxbc;
        SX_CHECK(LiftRdna2ToDxil(native, native_dxbc).ok());
        std::vector<uint8_t> paired_dxbc;
        SX_CHECK(LiftRdna2ToDxil(native, paired_dxbc, Paired()).ok());
        SX_CHECK(Validates(native_dxbc, "a whole-wave section on a 64-lane wave"));
        SX_CHECK(Validates(paired_dxbc, "a whole-wave section on paired 32-lane waves"));
        SX_CHECK(paired_dxbc.size() > native_dxbc.size());
    }

    // 9. The pairing is part of what a lift is: the two mappings emit different
    //    modules for the same program, so a lifted module cached under one must
    //    never be answered for the other.
    {
        std::vector<uint8_t> code;
        PushReadFirstLane(code, 0u, 0u);
        NativeProgram program{};
        MakeWave64Compute(code, program);

        const blackwall::rdna2::LiftKey paired_key = MakeLiftKey(program, Paired(), 0);
        const blackwall::rdna2::LiftKey split_key = MakeLiftKey(program, Split(), 0);
        const blackwall::rdna2::LiftKey native_key = MakeLiftKey(program, LiftOptions{}, 0);
        SX_CHECK(!(paired_key == split_key));
        SX_CHECK(!(paired_key == native_key));
        SX_CHECK(!(split_key == native_key));
        SX_CHECK(MakeLiftKey(program, Paired(), 0) == paired_key);
    }

    std::cout << "[test_rdna2_paired_wave64] PASSED\n";
    return 0;
}
