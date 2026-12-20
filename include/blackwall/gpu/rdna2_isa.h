// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::rdna2 {

enum class Encoding : uint8_t {
    Sop2,
    Sopk,
    Sop1,
    Sopc,
    Sopp,
    Smem,
    Vop2,
    Vop1,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ds,
    Mubuf,
    Mtbuf,
    Mimg,
    Exp,
    Flat,
    Global,
    Scratch,
};

struct Instruction {
    size_t offset = 0;
    Encoding encoding = Encoding::Sop1;
    uint16_t opcode = 0;
    std::vector<uint32_t> words;
    const char* name = nullptr;
};

const char* LookupOpcodeName(Encoding encoding, uint16_t opcode);

// Decodes all GFX10/RDNA2 instructions reachable via control flow from offset 0.
Status DecodeProgram(const uint8_t* code, size_t size, std::vector<Instruction>& out_insts);

// Operand code of `null` (no register; reads as 0).
inline constexpr uint8_t kOperandNull = 125;
inline constexpr uint8_t kOperandVcc = 106;
inline constexpr uint8_t kOperandExec = 126;

struct Operand {
    enum class Kind : uint8_t {
        Scalar,
        Vector,
        Const,
        Literal,
        Attr,
    };
    Kind kind = Kind::Const;
    uint8_t code = 0;     // Scalar code (0-127), Vector reg (0-255), Const code, or Attr index
    uint8_t dwords = 1;   // Register width in dwords (Scalar/Vector)
    uint8_t chan = 0;     // Attr channel (0-3 = x-w)
    bool high = false;    // Attr upper f16 half
    uint32_t literal = 0; // Literal 32-bit value

    static Operand Scalar(uint8_t c, uint8_t dw = 1) {
        Operand op{};
        op.kind = Kind::Scalar;
        op.code = c;
        op.dwords = dw;
        return op;
    }
    static Operand Vector(uint8_t r, uint8_t dw = 1) {
        Operand op{};
        op.kind = Kind::Vector;
        op.code = r;
        op.dwords = dw;
        return op;
    }
    static Operand Const(uint8_t c) {
        Operand op{};
        op.kind = Kind::Const;
        op.code = c;
        return op;
    }
    static Operand Literal(uint32_t lit) {
        Operand op{};
        op.kind = Kind::Literal;
        op.literal = lit;
        return op;
    }
    static Operand Attr(uint8_t index, uint8_t chan, bool high = false) {
        Operand op{};
        op.kind = Kind::Attr;
        op.code = index;
        op.chan = chan;
        op.high = high;
        return op;
    }
};

struct Cache {
    bool glc = false;
    bool slc = false;
    bool dlc = false;
};

struct Sdwa {
    uint8_t dst_sel = 6;
    uint8_t dst_unused = 0;
    std::array<uint8_t, 2> src_sel = {6, 6};
    uint8_t sext = 0;
};

struct DppRow {
    uint16_t ctrl = 0;
    uint8_t row_mask = 0xF;
    uint8_t bank_mask = 0xF;
    bool bound_ctrl = false;
    bool fi = false;
};

struct DppLanes {
    uint32_t sel = 0;
    bool fi = false;
};

using Dpp = std::variant<DppRow, DppLanes>;

// The lanes of a wave, as the cross-lane instructions name them.  A wave64 wave
// has lanes 0-63 and a wave32 wave lanes 0-31; a lane select the ISA stores in
// a register is masked to that width (`v_readlane_b32`, `v_writelane_b32`,
// `ds_bpermute_b32`).
inline constexpr uint32_t kWave64Lanes = 64;
inline constexpr uint32_t kWave32Lanes = 32;

uint32_t WaveLaneMask(uint8_t wave_size);

// What a data parallel primitive (DPP) control selects, as a table over the
// lanes of the group the control permutes within: a quad permute works within 4
// lanes, a DPP8 control within 8 and a row control within the 16 lanes of a row.
// A control the RDNA2 ISA does not define - the wave-wide shifts and the row
// broadcasts an earlier family had - has no table, and a lowering that meets
// one refuses instead of guessing.
struct DppLaneMap {
    uint8_t group = 0;        // lanes per group: 4, 8 or 16
    uint8_t offset[16] = {};  // source lane within the group, per position
    bool in_bounds[16] = {};  // false where the control reads past the group
};

std::optional<DppLaneMap> Dpp16LaneMap(uint16_t ctrl);
DppLaneMap Dpp8LaneMap(uint32_t sel);

// What a DPP control does to one destination lane: the lane it reads, whether
// the row and bank masks leave this destination lane alone, and whether the
// source lane is inside the group at all.
struct DppLane {
    uint32_t source = 0;
    bool written = false;
    bool in_bounds = false;
};

DppLane Dpp16Lane(const DppRow& dpp, const DppLaneMap& map, uint32_t lane, uint8_t wave_size);
DppLane Dpp8Lane(const DppLanes& dpp, uint32_t lane, uint8_t wave_size);

// Whether the control leaves every lane of the wave reading its own value, so
// the lowering can keep the source operand instead of permuting it.
bool Dpp16IsIdentity(const DppRow& dpp, uint8_t wave_size);
bool Dpp8IsIdentity(const DppLanes& dpp, uint8_t wave_size);

// The lane `v_permlane16_b32` (`cross` false) or `v_permlanex16_b32` (`cross`
// true) reads for `lane`.  The selector is one nibble per lane of the 16-lane
// row: nibbles 0-7 come from the low dword of `selectors` and nibbles 8-15 from
// its high dword, so the pair the instruction names as {src2, src1} is the
// 64-bit value this takes.  The x16 form reads the other row of the same
// 32-lane half, never the other half.
//
// This is the reference statement of the ISA rule, computed over lane numbers
// the tests already know.  The lowering emits the same rule over the lane
// numbers it only knows at run time (the `v_permlane16_b32` branch in
// `src/gpu/rdna2_lifter.cpp`), so the two are the same arithmetic written twice
// and have to be changed together.
uint32_t PermLaneSource(uint64_t selectors, uint32_t lane, bool cross);

// A wave64 program run on 32-lane host waves is two host waves per guest wave
// in the split mapping of stage B4: the low half of the guest wave (lanes 0-31)
// and its high half (lanes 32-63).
// The guest lane is the host's lane index plus 32 for the high half, and a
// thread's half is its position in its group, so the emulation derives it from
// the group's flat thread index.
inline constexpr uint32_t kWave64HalfLanes = 32;

uint32_t GuestLaneIndex(uint32_t host_lane, uint32_t half);
// The host wave's own view of a guest lane: the low five bits, which is the
// lane the host wave holding that guest lane can address.
uint32_t HostLaneOf(uint32_t guest_lane);

// --- Stage F5: the paired Wave64-on-Wave32 mapping ------------------------
//
// The split above needs two host waves per guest wave, so a form that reads
// across the halves has no host wave that holds both of its operands.  The
// paired mapping does: one host wave of 32 threads covers a whole 64-lane guest
// wave, and each thread executes guest lane `n` and guest lane `n + 32`.  The
// two lanes a thread executes are its halves, half 0 (guest lanes 0-31) and
// half 1 (guest lanes 32-63); both halves' values are live in the thread at
// once, which is what makes a cross-half read one selection and not a refusal.
//
// The group is consequently half the guest's size: `threads[0] / 2` host
// threads per group, with the guest's flat thread `f` covered by host thread
// `f / 2`'s half `f % 2`.

inline constexpr uint32_t kPairedHalves = 2;

// The two guest lanes one host lane executes, in half order.
uint32_t PairedGuestLane(uint32_t host_lane, uint32_t half);
// The guest flat thread id the host thread `host_flat` runs `half` of.  A host
// wave is one guest wave, so the host wave's place in the group doubles when
// the guest's flat id is taken back out of it.
uint32_t PairedGuestFlatThread(uint32_t host_flat, uint32_t half);
// The host thread a guest flat thread id is run by, and the half of it.
uint32_t PairedHostThread(uint32_t guest_flat);
uint32_t PairedHalfOfGuestFlat(uint32_t guest_flat);
// Which half's copy of a register a cross-half form names when it names guest
// lane `guest_lane`, and the lane of that half's own 32-lane wave.
uint32_t PairedSourceHalf(uint32_t guest_lane);
uint32_t PairedSourceLane(uint32_t guest_lane);
// The first lane of a 64-lane execution mask, or 64 when no lane is active:
// the guest lane `v_readfirstlane_b32` answers with.  Its half is the copy the
// value comes from, which is all the lowering has to select on.
uint32_t PairedFirstActiveLane(uint64_t exec_mask);
uint32_t PairedFirstActiveHalf(uint64_t exec_mask);

// --- Stage B5: 64-bit integer, division and `_d16` reference rules --------
//
// A 64-bit value is a register pair, the low dword first.  These are the rules
// the lowering emits over register values it only knows at run time, written
// once over plain integers and floats so they can be checked against
// hand-computed answers.  The lowering in `src/gpu/rdna2_lifter.cpp` is the same
// arithmetic over DXIL values, so the two have to be changed together.

uint64_t JoinU64(uint32_t lo, uint32_t hi);
void SplitU64(uint64_t value, uint32_t& lo, uint32_t& hi);

// The predicate `v_cmp_*_i64` and `v_cmp_*_u64` name, in the order the VOPC
// encoding numbers them (the always-false and always-true forms included).
enum class I64Compare : uint8_t {
    kFalse = 0,
    kLt = 1,
    kEq = 2,
    kLe = 3,
    kGt = 4,
    kNe = 5,
    kGe = 6,
    kTrue = 7,
};

// The predicate a `v_cmp_*_i64`/`v_cmp_*_u64`/`v_cmpx_*_i64`/`v_cmpx_*_u64`
// name carries, or nothing when the name is not one of them.
std::optional<I64Compare> I64CompareOf(std::string_view name);

// Whether the compare orders its operands as signed.  `_i64` is signed and
// `_u64` unsigned, which is the whole difference between the two families: the
// same two pairs answer `-1 < 1` one way and `-1 > 1` the other.
bool I64CompareIsSigned(std::string_view name);

bool CompareI64(uint64_t a, uint64_t b, I64Compare pred, bool is_signed);

// The three 64-bit shifts: `v_lshlrev_b64` shifts left, `v_lshrrev_b64` shifts
// the bits in from the right and `v_ashrrev_i64` copies the sign bit.
enum class I64Shift : uint8_t { kShl = 0, kLshr = 1, kAshr = 2 };

uint64_t ShiftI64(uint64_t value, uint32_t amount, I64Shift kind);

// `v_mad_u64_u32` (`is_signed` off) and `v_mad_i64_i32` (on): a 32 x 32-bit
// product widened to 64 bits and added to the 64-bit accumulator the form's
// third source names.  `carry_out` is whether that addition wrapped.
uint64_t MadI64(uint32_t a, uint32_t b, uint64_t addend, bool is_signed, bool& carry_out);

// `s_absdiff_i32`: `SDST = ABS(SSRC0 - SSRC1)` over the two sources read as
// signed integers, with the wrapping 32-bit difference the ALU forms, so
// (1, -1) is 2 and (-1, 2) is 3.  The unsigned reading of the same bits, which
// is the wrong instruction, answers 0xFFFFFFFE and 0xFFFFFFFD for those pairs.
int32_t AbsDiffI32(uint32_t a, uint32_t b);

// `s_flbit_i32_b32` and `s_ff0_i32_b32`: the two bit scans of the opcode tail,
// both reported with an SCC bit.  `FlbitI32B32` counts the leading zero bits of
// the source and `Ff0I32B32` the trailing one bits; either answers -1, with
// `found` clear, when there is no such bit, which is the whole of the
// difference between them and the `_i32` form that masks with the sign bit.
struct BitScan {
    int32_t value = -1;
    bool found = false;
};

BitScan FlbitI32B32(uint32_t value);
BitScan Ff0I32B32(uint32_t value);

// How each bit scan is reached through the DXIL `unaryBits` operation, which is
// the one place the lowering may read it from: `op` is the operation number the
// call is made with (31 counts the set bits, 32 finds the first set bit from
// the low end, 33 from the high end, which is the leading-zero count, and 34
// does the same over the bits that differ from the sign) and `invert` says
// whether the source is inverted first.  The scans of the two families share
// the table, so `s_flbit_i32_b32` and `v_ffbh_u32` cannot drift apart: both are
// op 33 over the source as it stands.  A name with no bit scan gets nothing.
struct BitScanLowering {
    uint32_t op = 0;
    bool invert = false;
};

std::optional<BitScanLowering> BitScanLoweringOf(std::string_view name);

// The rule of `s_brev_b32`/`v_bfrev_b32`: the source's bits in the opposite
// order, which the lowering repeats as the five halving swaps the ISA states.
uint32_t BitReverse32(uint32_t value);

// The rule of the `v_frexp_exp_*`/`v_frexp_mant_*` pair: a float or a half
// split into the exponent it carries and a mantissa whose exponent field is
// the format's one, the two parts the hardware's own `frexp` step produces.  A
// denormal is normalized first, by the leading-zero count of its mantissa, and
// a zero keeps its sign with an exponent of zero.  The exponent is the plain
// integer the form reports and the mantissa its own bit pattern, so the two
// halves of the test read the same rule the lowering emits.
struct FrexpSplit {
    int32_t exponent = 0;
    uint32_t mantissa = 0;
};

FrexpSplit FrexpSplitF32(uint32_t bits);
FrexpSplit FrexpSplitF16(uint32_t half);

// The rule of `v_msad_u8`: the third source plus the sum of the four byte
// distances, each counted only where the second source's byte is not zero.
// The mask is the second source, not the third, and the third is the
// accumulator the sum is added to, which is what the ISA's own description of
// the form states.
uint32_t MsadU8(uint32_t a, uint32_t b, uint32_t addend);

// The rule of `v_qsad_pk_u16_u8`: the form's first source is eight bytes wide
// and its second four, and the four windows it compares slide one byte at a
// time from the first source's low end: window `k` is bits `8k+31` down to
// `8k`.  Each window's four byte distances are summed into one 16-bit field and
// added to that field of the 64-bit accumulator the third source names.
uint64_t QsadPkU16U8(uint64_t a, uint32_t b, uint64_t addend);

// The rule of `v_mqsad_pk_u16_u8`: the same four sliding windows and the same
// 16-bit fields as `QsadPkU16U8`, with `MsadU8`'s masking - a byte whose second
// source byte is zero is left out of its window's sum.
uint64_t MqsadPkU16U8(uint64_t a, uint32_t b, uint64_t addend);

// The rule of `v_mqsad_u32_u8`: the same four sliding windows and the same
// masking, each sum a whole 32-bit field added to its own dword of the 128-bit
// accumulator the third source names.
std::array<uint32_t, 4> MqsadU32U8(uint64_t a, uint32_t b,
                                   const std::array<uint32_t, 4>& addend);

// The 2/pi table `v_trig_preop_f64` reads: bit `index` of the constant's binary
// fraction, `index` 1200 being the leading bit and 17 the last one the table
// carries.  A bit past either end of the table is zero, which is how the
// hardware's own table ends.
bool TwoOverPiBit(int index);

// The rule of `v_trig_preop_f64`: the 53-bit segment of 2/pi that starts
// `shift` bits below the constant's leading bit, scaled by 2^(-53-shift), where
// `shift` is the second source's low five bits times 53, plus - for a first
// source whose exponent field is above 1077 - the exponent above that.  An
// exponent field of 1968 or above gets one more 2^128 scale, which is the
// hardware's own statement and what keeps its window out of the denormal range.
// Only the first source's exponent field is read: its sign, its mantissa, an
// infinity and a NaN all take the same path.
uint64_t TrigPreopF64Bits(uint64_t s0_bits, uint32_t s1);

// The rule of the conformance runner's `lds_atomics` case (issue #572), one
// lane's four dwords in its own UAV slot: the lane first writes its own number
// into its shared-memory slot, then adds one (the returning add reads the lane
// number it wrote), then compare-exchanges the incremented value for 9 (the
// returning compare-exchange reads `lane + 1`), reads the slot back (9), writes
// the lane number over it again and reads that back (the lane number). The
// program initializes the slot itself, because shared memory is not
// zero-initialized between dispatches.
std::array<uint32_t, 4> LdsAtomicsLaneDwords(uint32_t lane);

// The rule of the conformance runner's `global_atomic` case (issue #572): each
// of `lanes` lanes adds `lane + 1` to one device counter, so after the barrier
// the counter reads the sum of the first `lanes` positive integers, which
// every lane records in its own four-dword slot. The sum wraps in 32 bits.
uint32_t GlobalAtomicCounter(uint32_t lanes);

// The rule of `v_lerp_u8`: `(s0.u8 * s1.u8 + (s2.u8 << 8) + 0x80) >> 8`.
uint32_t LerpU8(uint32_t a, uint32_t b, uint32_t c);

// The rule of `v_sat_pk_u8_i16`: the source's two signed 16-bit halves, each
// saturated into the range a byte holds, packed low half first.
uint32_t SatPkU8I16(uint32_t value);

// The division sequence.  `v_div_scale_*` is handed the numerator, the
// denominator and the numerator again as its third source: a non-zero fourth
// value asks for the special path, and either way the quotient is returned with
// an exponent inside the format's normal range, `scaled` saying whether it had
// to be pulled there.  Only an exponent field of 0, 1 or one of the format's
// top two values is pulled, so a non-zero third source with an in-range
// quotient sets `scaled` and leaves the value alone, and the `F32` rule runs
// over single precision throughout - the same division, test and scaling the
// lifted module emits.  `v_div_fmas_*` multiplies the two sources and adds the
// third, undoing a scale of 2^64 when the form's clamp bit carries the scale
// the first step applied.  `v_div_fixup_*` takes the refined quotient, the
// denominator and the numerator, gives the result the numerator's less the
// denominator's exponent, and applies the quotient's sign - an IEEE result
// where one of the two is zero, infinite or not a number.
struct ScaledQuotient {
    double value = 0.0;
    bool scaled = false;
};

ScaledQuotient DivScaleF32(float numerator, float denominator, float special);
ScaledQuotient DivScaleF64(double numerator, double denominator, double special);
float DivFmasF32(float a, float b, float c, bool undo_scale);
double DivFmasF64(double a, double b, double c, bool undo_scale);
float DivFixupF32(float quotient, float denominator, float numerator);
double DivFixupF64(double quotient, double denominator, double numerator);

// --- Stage N10: the software `_f64` forms -----------------------------------
//
// DXIL's unary maths is declared for half and float only, so the `_f64`
// rounding, root, classify and `ldexp` forms are lowered in software over their
// IEEE-754 bits.  These are those rules over plain integers, so they can be
// checked against hand-computed answers; `src/gpu/rdna2_lifter.cpp` is the same
// arithmetic over DXIL values, so the two have to be changed together.

// The class a `v_cmp_class_f64` mask bit asks about, numbered the way the ISA
// numbers the mask: bit 0 names sNaN and bit 9 names +inf.  The f32 form shares
// the same ten-bit order.
enum class FpClass : uint8_t {
    kSnan = 0,
    kQnan = 1,
    kNegInf = 2,
    kNegNormal = 3,
    kNegDenormal = 4,
    kNegZero = 5,
    kPosZero = 6,
    kPosDenormal = 7,
    kPosNormal = 8,
    kPosInf = 9,
};

// The mask bit `cls` names: one shifted by its ISA position, so sNaN is 0x001
// and +inf is 0x200.
uint32_t FpClassBit(FpClass cls);

// The class the IEEE-754 double bit pattern `bits` falls in.  A NaN is sNaN or
// qNaN by the quiet bit of its mantissa (bit 51), not by its sign: the two NaN
// classes are not the two signs.
FpClass FpClassOfF64(uint64_t bits);

// The reference rule for `v_cmp_class_f64`/`v_cmpx_class_f64`: whether the class
// mask `mask` names the class of `bits`.  A zero mask matches nothing.
bool ClassMaskMatchesF64(uint64_t bits, uint32_t mask);

// `v_ldexp_f64`: the double `bits` scaled by 2^exponent.  An operand whose
// exponent field is 0 (a zero or a denormal) or 0x7FF (an infinity or a NaN)
// comes back as it stands, and a scale that runs off the format's range answers
// the infinity or the zero it overflows or underflows to.  A denormal result is
// flushed to zero, which is the approximation the lowering names.
uint64_t LdexpF64(uint64_t bits, int32_t exponent);

// `v_sqrt_f64` and `v_rsq_f64`: one Newton-Raphson step from the f32 seed, run
// after the operand is renormalized into single precision's range and the
// result scaled back, so a magnitude f32 cannot hold is still answered.  One
// step from a 24-bit seed leaves about 24 ulp of a double, not a correctly
// rounded result.
uint64_t SqrtF64Bits(uint64_t bits);
uint64_t RsqF64Bits(uint64_t bits);

// The `_d16` forms: a 16-bit access that writes one half of a dword and keeps
// the half it does not write.  `high` is the `_d16_hi` suffix.
uint32_t D16MergeHalf(uint32_t old_dword, uint32_t value, bool high);

// The bits a `store_*_d16_hi` form takes from its source register: the high
// half of the dword, truncated to the store's width (`bytes` is 1 or 2).  A
// store without the suffix takes the low half, which is the plain form.
uint32_t D16StoreBits(uint32_t source, uint32_t bytes, bool high);

// --- Stage F39: wave mode, relative indexing and the hardware registers ----
//
// Three families the tracker counts and the lifter used to name in
// `LiftReport::unsupported_opcodes`: the wave-mode scalars, the relative-index
// moves and the register-file scalars.  The rules with a bit pattern to get
// right live here over plain integers, and `src/gpu/rdna2_lifter.cpp` repeats
// them over DXIL values, so a test can check the rule against a hand-computed
// answer and `dxil.dll` against the module.

// `s_quadmask_b32`: one bit per quad, set when any of the four bits that quad
// holds is set, so bit `i` answers bits `4i`..`4i+3` of the source.
// `s_quadmask_b64` is this rule over each dword of the pair.
uint32_t QuadMask32(uint32_t value);

// `s_bitreplicate_b64_b32`: every one of the source's 32 bits repeated into a
// 64-bit result, bit `i` landing in bits `2i` and `2i+1`.
uint64_t BitReplicateB64B32(uint32_t value);

// `s_flbit_i32`: the leading bits of the source that hold the sign bit's
// value, reported the way the other bit scans are (`value` is -1 with `found`
// clear when every bit holds it, which is a source of all zeros or all ones).
BitScan FlbitI32(uint32_t value);

// The hardware registers a `s_getreg_b32`/`s_setreg_b32` can name.  The console
// has no D3D-sized equivalent for most of them, so the lifter models the ones
// a shader can usefully read: the allocation it was launched with and the
// mode its float operations run in.
enum class HwReg : uint32_t {
    kMemBases = 0,
    kMode = 1,
    kStatus = 2,
    kTrapSts = 3,
    kHwId = 4,
    kGprAlloc = 5,
    kLdsAlloc = 6,
    kIbSts = 7,
    kShMemBases = 9,
};

// The field an instruction's SIMM16 names: the register's id in the low four
// bits, the field's offset in the next six, the field's width less one in the
// five above those, and whether the answer is sign-extended in the top bit.
struct HwRegField {
    uint32_t id = 0;
    uint32_t offset = 0;
    uint32_t size = 1;
    bool sign_extend = false;
};

HwRegField DecodeHwRegField(uint16_t simm);

// The field `field` of the register value `reg`, shifted down and sign-extended
// when the encoding asks for it, and the value `reg` becomes once the field is
// written with `value`.  A field wider than the register is read as the whole
// register, which is what the encoding's own masking states.
uint32_t ReadHwRegField(uint32_t reg, const HwRegField& field);
uint32_t WriteHwRegField(uint32_t reg, const HwRegField& field, uint32_t value);

// The value the model starts each hardware register at, from what the program
// declares: the allocation it was launched with, its mode register's reset
// state, and zero for the registers the console does not state to the lifter.
uint32_t InitialHwReg(HwReg reg, uint32_t sgprs, uint32_t vgprs, uint32_t lds_bytes);

// The register number a relative move reaches: the base register the operand
// names plus the index in M0, scaled by the form's stride (`2` for the 64-bit
// and `_2` forms, whose index counts register pairs, and `1` otherwise).  An
// answer at or past `regs` names nothing in the file, and the lowering answers
// such a move with a zero rather than reads a register the program does not own.
uint32_t RelativeRegIndex(uint32_t base, uint32_t m0, uint32_t stride, uint32_t regs);
// --- Stage F40: the remaining group-shared forms ---------------------------
//
// The rules these forms state over plain integers, which `tests/test_rdna2_lds_tail`
// checks against hand-computed answers before it asks `dxil.dll` to accept the
// modules the lowering emits.

// `ds_wrap_rtn_b32`: the atomic count that wraps back into range.  The value in
// the block comes down by `down` where it is not below it and up by `up` where
// it is, so the answer is always inside [0, down + up) once the value is.
uint32_t DsWrapRtnB32(uint32_t old_bits, uint32_t down, uint32_t up);

// `ds_append`/`ds_consume`: the queue counter moves by the number of active
// lanes, up for `ds_append` and down for `ds_consume`.  A counter that would
// pass either end of the dword stops there instead of wrapping.
uint32_t DsAppendCount(uint32_t old_bits, uint32_t active, bool append);

// --- Issue #461: the four LDS BVH stack forms ------------------------------
//
// These instructions keep a per-lane BVH traversal stack in LDS.  `ADDR` is
// both a source and a destination: it packs the lane's stack base and the
// moving stack index, and the instruction writes the updated address back.
// `VDST` takes the returned node pointer (two dwords for the two-pop form).
//
// The RDNA2 specification copy lists no BVH stack form.  The opcode slots and
// the operand shapes are the ones the later ISA documents assign them: 0xad
// for the RDNA3 push-4/pop-1 form (called `ds_bvh_stack_rtn_b32` there) and
// 0xe0-0xe2 for the RDNA4 push/pop forms, where the two-pop form returns a
// 64-bit pair and is named `ds_bvh_stack_push8_pop2_rtn_b64`.  The four slots
// are free in the DS table, and the decoding repeats the DS pattern the rest
// of the family uses: VDST, ADDR (in-out), DATA0 (one dword) and DATA1 (four
// dwords on the push-4 forms, eight on the push-8 forms).  OFFSET0/OFFSET1
// carry the stack size and the flags rather than a byte offset, so the
// lowering does not add them to the LDS address.
//
// The rule below is stated over plain integers so `tests/test_rdna2_lds_tail`
// can check it against hand-computed answers; `src/gpu/rdna2_lifter.cpp`
// repeats the same arithmetic over DXIL values and has to be changed with it.
//
// Modelled:
//   * the stack address decode, in the two layouts the later ISAs state:
//       - RDNA3 `ds_bvh_stack_rtn_b32`: base is ADDR[31:18] (a dword index in
//         LDS), the index is modelled as ADDR[15:0] in bytes (bits 1:0 zero),
//         so the dword slot is (ADDR & 0xFFFF) >> 2, and bits 17:16 are
//         carried through untouched.  The short-stack size comes from
//         OFFSET1[5:4]: 0 is 8 dwords, 1 is 16, 2 is 32 and 3 is 64;
//       - RDNA4 push forms: base is ADDR[28:15] (a dword index in LDS), the
//         rolling slot is ADDR[14:10] (five bits, one dword per slot), the
//         status fields are ADDR[9:0] and ADDR[31:29] (below), and the short
//         stack size comes from OFFSET0[4:0] entries.  A stack size of zero is
//         the degenerate unconfigured case and selects the full 32-slot ring;
//   * the short-stack wrap: the decoded slot is taken modulo the capacity, a
//     push stores at the slot and advances it modulo the capacity, and a pop
//     retreats the slot modulo the capacity (from 0 to capacity - 1) before it
//     reads and clears the slot.  A stack therefore overwrites its oldest
//     entries once it is full instead of running past the ring;
//   * pushing the DATA1 dwords that are valid, in order, at consecutive stack
//     slots;
//   * the DATA_VALID rule: `INVALID_NODE` (0xFFFFFFFF) is never pushed, and
//     neither is an entry equal to DATA0 (the last visited node), where an
//     entry equal to DATA0 also ends the push run.  The end-of-run test is
//     not gated on DATA0 being valid, so a DATA0 of INVALID_NODE makes an
//     INVALID_NODE entry end the push run as well;
//   * after the pushes, returning the last DATA1 dword when it is valid, or
//     popping the stack otherwise: the popped slot is read, overwritten with
//     INVALID_NODE and the stack index retreats by one;
//   * the second pop of the two-pop form: the next slot is popped only when
//     its value is itself valid, and the upper dword answers INVALID_NODE
//     when the pop does not happen (the ISA leaves that dword unspecified);
//   * writing the updated stack index back into ADDR, preserving the base
//     bits and the RDNA3 size bits;
//   * the RDNA4 status fields, rewritten with the updated address:
//       - `valid_entries` (ADDR[4:0]) counts the entries the ring holds: each
//         push adds one up to the capacity (the five-bit field saturates at
//         31), and each pop takes one off while the count is above zero;
//       - `entries_to_tlas` (ADDR[9:5]) is the shader-carried countdown of
//         entries above the TLAS boundary: each pop takes one off while it is
//         above zero, pushes leave it unchanged, and it is clamped so it never
//         exceeds `valid_entries`;
//       - `has_tlas_in_stack` (ADDR[29]) is written from `entries_to_tlas`
//         being non-zero;
//       - `has_overflowed` (ADDR[30]) is sticky: it is set when a push lands
//         with `valid_entries` already at the capacity (the push overwrites
//         an older entry) and keeps its set bit afterwards;
//       - `blas_to_tlas_pop` (ADDR[31]) describes the last pop: when a pop
//         runs it is 1 if that pop took `entries_to_tlas` from 1 to 0 and 0
//         otherwise, and it keeps its incoming bit when no pop runs.  On the
//         two-pop form the second pop, when it happens, is the last pop.
//     The model carries no node-type tags, so the TLAS fields follow this
//     countdown rule rather than classifying the pushed node pointers.
//
// Deferred (stated here so the model is not read as the whole instruction):
//   * the triangle-pair and primitive-range flags in OFFSET1;
//   * the sorted order of the node pointers the hardware returns.
enum class DsBvhStackForm : uint8_t {
    kRtnB32,        // ds_bvh_stack_rtn_b32
    kPush4Pop1B32,  // ds_bvh_stack_push4_pop1_rtn_b32
    kPush8Pop1B32,  // ds_bvh_stack_push8_pop1_rtn_b32
    kPush8Pop2B64,  // ds_bvh_stack_push8_pop2_rtn_b64
};

inline constexpr uint32_t kDsBvhInvalidNode = 0xFFFFFFFFu;

struct DsBvhStackResult {
    uint32_t returned0 = kDsBvhInvalidNode;
    uint32_t returned1 = kDsBvhInvalidNode;
    uint32_t new_addr = 0;
};

// One execution of a BVH stack form over a lane's `ADDR`, `DATA0` and
// `DATA1` dwords.  `offset0` and `offset1` are the instruction's OFFSET0 and
// OFFSET1 bytes, which carry the short-stack size (`offset0[4:0]` on the RDNA4
// forms, `offset1[5:4]` on the RDNA3 form).  `lds` is the group-shared block
// as dwords: a slot at or past `lds_dwords` answers zero on a read and is
// dropped on a write, so an out-of-range access never lands in dword 0.  That
// is the same rule the lowering applies (`src/gpu/rdna2_lifter.cpp`).
// `data1_count` is 4 for the push-4 forms and 8 for the push-8 forms.
DsBvhStackResult DsBvhStackStep(DsBvhStackForm form, uint32_t addr, uint32_t data0,
                                const uint32_t* data1, uint8_t data1_count,
                                uint8_t offset0, uint8_t offset1,
                                uint32_t* lds, uint32_t lds_dwords);

// --- Issue #630: the un-packed multi-element image forms --------------------
//
// The eight `_by2`/`_by4` image forms, each with a plain and a `_mip` load and
// store, read or write `N` horizontal elements (2 for `_by2`, 4 for `_by4`) at
// consecutive texture coordinates.  Every element carries the components the
// DMASK selects, in ascending channel order, one dword each, so the data
// operand spans `N x popcount(DMASK)` dwords in element-major order.  The two
// rules below state that mapping over plain numbers: `MimgDataDwords` sums the
// span, `src/gpu/rdna2_lifter.cpp` reads and writes VDATA through the same slot
// rule, and a test checks both against hand-computed answers.

// The number of horizontal elements the form handles: 2 for the `_by2` and
// `_pck2` forms, 4 for the `_by4` and `_pck4` forms and 1 for every other image
// form.
uint8_t MimgElementCount(std::string_view name);

// The data-operand dword one component of one element occupies.  `element` is
// the element's position from the access's base coordinate (0 to
// `MimgElementCount` less one) and `selected` the component's position among
// the DMASK-selected channels in ascending order (0 to popcount(DMASK) less
// one).  An empty DMASK selects no channel; the span the form declares still
// counts one component, which is the `comps` floor `MimgDataDwords` applies.
uint32_t MimgElementSlot(uint8_t dmask, uint32_t element, uint32_t selected);

struct SopFields {
    std::optional<Operand> dst;
    std::vector<Operand> src;
    std::optional<uint16_t> imm;
};

struct SoppFields {
    uint16_t imm = 0;
};

struct SmemFields {
    std::optional<Operand> data;
    Operand base{};
    int32_t offset = 0;
    Operand soffset{};
    Cache cache{};
};

struct ValuFields {
    std::optional<Operand> dst;
    std::vector<Operand> src;
    std::optional<Operand> carry;
    uint8_t abs = 0;
    uint8_t neg = 0;
    uint8_t neg_hi = 0;
    uint8_t opsel = 0;
    uint8_t opsel_hi = 0;
    uint8_t omod = 0;
    bool clamp = false;
    std::optional<Sdwa> sdwa;
    std::optional<Dpp> dpp;
};

struct VintrpFields {
    Operand dst{};
    Operand src{};
    Operand attr{};
};

struct DsFields {
    std::optional<Operand> dst;
    std::optional<Operand> addr;
    std::vector<Operand> data;
    uint8_t offset0 = 0;
    uint8_t offset1 = 0;
    bool gds = false;
};

struct BufferFields {
    std::optional<Operand> data;
    Operand addr{};
    Operand rsrc{};
    Operand soffset{};
    uint16_t offset = 0;
    bool offen = false;
    bool idxen = false;
    std::optional<uint8_t> format;
    bool lds = false;
    bool tfe = false;
    Cache cache{};
};

struct ImageFields {
    Operand data{};
    std::vector<Operand> addr;
    Operand rsrc{};
    std::optional<Operand> sampler;
    uint8_t dmask = 0;
    uint8_t dim = 0;
    bool unorm = false;
    bool r128 = false;
    bool a16 = false;
    bool d16 = false;
    bool tfe = false;
    bool lwe = false;
    Cache cache{};
};

struct FlatFields {
    std::optional<Operand> dst;
    std::optional<Operand> addr;
    std::optional<Operand> data;
    std::optional<Operand> saddr;
    int16_t offset = 0;
    bool lds = false;
    Cache cache{};
};

struct ExpFields {
    uint8_t target = 0;
    std::array<std::optional<Operand>, 4> src;
    bool compr = false;
    bool done = false;
    bool vm = false;
};

using DecodedFields = std::variant<
    SopFields,
    SoppFields,
    SmemFields,
    ValuFields,
    VintrpFields,
    DsFields,
    BufferFields,
    ImageFields,
    FlatFields,
    ExpFields>;

// Decodes operand fields for a decoded GFX10/RDNA2 instruction.
DecodedFields DecodeFields(const Instruction& inst, uint8_t wave_size = 64);

// Whether `op`, a source operand of the instruction whose fields are `fields`,
// is the one a DPP modifier rewrites.  The modifier permutes the instruction's
// first source and nothing else, so a second source that names the same VGPR -
// `v_mul_f32 v2, v0, v0` or `v_sub_f32 v2, v0, v0` under a DPP control, or a
// form whose destination is also its first source - still reads the thread's
// own lane.  The answer is decided by the operand's position, not by its
// register number: matching on the operands' fields instead would answer yes
// for every one of those reads and compute `perm(v0) * perm(v0)` where the ISA
// asks for `perm(v0) * v0`.
bool DppPermutesOperand(const DecodedFields& fields, const Operand& op);

}  // namespace blackwall::rdna2
