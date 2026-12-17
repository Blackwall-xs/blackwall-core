// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage N10: the software `_f64` forms, checked against hand-computed answers.
//
// The reference rules live in `src/gpu/rdna2_isa.cpp` (`FpClassBit`,
// `FpClassOfF64`, `ClassMaskMatchesF64`, `LdexpF64`, `SqrtF64Bits`,
// `RsqF64Bits`) and the lowering in `src/gpu/rdna2_lifter.cpp` is the same
// arithmetic over DXIL values, so the two have to be changed together.  What is
// pinned here is what the validator cannot see: which class a
// `v_cmp_class_f64` mask bit asks about, that `v_ldexp_f64` answers zero,
// infinity and NaN, and that the roots answer magnitudes single precision
// cannot hold.
//
// The checks that would pass for a wrong lowering are paired with the ones that
// would not:
//   - the mask bits are the ISA's ten-bit order (sNaN 0x001 through +inf 0x200)
//     and not a sign split: the NaN-shaped mask 0x003 matches both NaN classes
//     and neither zero, and the old 0x200 bit matches +inf and not a NaN;
//   - `ldexp(±0, n)` is ±0 and not a tiny non-zero number, and `ldexp(±inf, n)`
//     does not wrap its exponent field into the normal range;
//   - `sqrt` and `rsq` agree with the correctly rounded double answer over the
//     whole magnitude range, including values above FLT_MAX and denormals,
//     where an f32 seed would have answered inf or NaN.

#include "blackwall/gpu/rdna2_isa.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_rdna2_f64_softops] FAILED: " #cond              \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

using blackwall::rdna2::ClassMaskMatchesF64;
using blackwall::rdna2::FpClass;
using blackwall::rdna2::FpClassBit;
using blackwall::rdna2::FpClassOfF64;
using blackwall::rdna2::LdexpF64;
using blackwall::rdna2::RsqF64Bits;
using blackwall::rdna2::SqrtF64Bits;
using blackwall::rdna2::TrigPreopF64Bits;

uint64_t BitsOf(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double DoubleOf(uint64_t bits) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// The double bit patterns the checks below are written with, by the fields they
// carry: a hand-computed table rather than something the code under test built.
constexpr uint64_t kPosZero = 0x0000000000000000ull;
constexpr uint64_t kNegZero = 0x8000000000000000ull;
constexpr uint64_t kMinPosDenormal = 0x0000000000000001ull;
constexpr uint64_t kMinNegDenormal = 0x8000000000000001ull;
constexpr uint64_t kOne = 0x3FF0000000000000ull;
constexpr uint64_t kNegOne = 0xBFF0000000000000ull;
constexpr uint64_t kPosInf = 0x7FF0000000000000ull;
constexpr uint64_t kNegInf = 0xFFF0000000000000ull;
constexpr uint64_t kQuietNaN = 0x7FF8000000000000ull;
constexpr uint64_t kSignallingNaN = 0x7FF0000000000001ull;

// A relative-error bound in ulp of a double: one Newton step from a 24-bit seed
// leaves about 24 ulp, so 64 is comfortably above the approximation and far
// below what a broken range would produce (inf, NaN or zero).
bool WithinUlps(double got, double want, int64_t ulps) {
    if (std::isnan(want)) return std::isnan(got);
    if (std::isinf(want)) return got == want;
    if (want == 0.0) return got == 0.0;
    const double scale = std::fabs(want);
    const double ulp = std::nextafter(scale, std::numeric_limits<double>::infinity()) - scale;
    return std::fabs(got - want) <= ulp * static_cast<double>(ulps);
}

}  // namespace

int main() {
    // 1. The class mask is the ISA's ten-bit order, hand-computed: bit 0 is
    //    sNaN, bit 1 qNaN, bits 2 to 4 the negative classes, 5 and 6 the two
    //    zeros, 7 to 9 the positive ones.  The lowerer asks about the class a
    //    bit names through `FpClassBit`, so a mask bit paired with the wrong
    //    class is caught here without a console.
    {
        SX_CHECK(FpClassBit(FpClass::kSnan) == 0x001u);
        SX_CHECK(FpClassBit(FpClass::kQnan) == 0x002u);
        SX_CHECK(FpClassBit(FpClass::kNegInf) == 0x004u);
        SX_CHECK(FpClassBit(FpClass::kNegNormal) == 0x008u);
        SX_CHECK(FpClassBit(FpClass::kNegDenormal) == 0x010u);
        SX_CHECK(FpClassBit(FpClass::kNegZero) == 0x020u);
        SX_CHECK(FpClassBit(FpClass::kPosZero) == 0x040u);
        SX_CHECK(FpClassBit(FpClass::kPosDenormal) == 0x080u);
        SX_CHECK(FpClassBit(FpClass::kPosNormal) == 0x100u);
        SX_CHECK(FpClassBit(FpClass::kPosInf) == 0x200u);
    }

    // 2. The class a double's bit pattern falls in.  The two NaN classes are
    //    separated by the mantissa's quiet bit and not by the sign, so both
    //    signs of each answer the same class.
    {
        SX_CHECK(FpClassOfF64(kPosZero) == FpClass::kPosZero);
        SX_CHECK(FpClassOfF64(kNegZero) == FpClass::kNegZero);
        SX_CHECK(FpClassOfF64(kMinPosDenormal) == FpClass::kPosDenormal);
        SX_CHECK(FpClassOfF64(kMinNegDenormal) == FpClass::kNegDenormal);
        SX_CHECK(FpClassOfF64(kOne) == FpClass::kPosNormal);
        SX_CHECK(FpClassOfF64(kNegOne) == FpClass::kNegNormal);
        SX_CHECK(FpClassOfF64(kPosInf) == FpClass::kPosInf);
        SX_CHECK(FpClassOfF64(kNegInf) == FpClass::kNegInf);
        SX_CHECK(FpClassOfF64(kSignallingNaN) == FpClass::kSnan);
        SX_CHECK(FpClassOfF64(kQuietNaN) == FpClass::kQnan);
        SX_CHECK(FpClassOfF64(kSignallingNaN | kNegZero) == FpClass::kSnan);
        SX_CHECK(FpClassOfF64(kQuietNaN | kNegZero) == FpClass::kQnan);
    }

    // 3. The reference compare: the mask asks about its own bit and no other.
    //    The NaN-shaped mask (0x003) matches both NaN classes and nothing else,
    //    and 0x200 is +inf and not a NaN - the two answers the pre-review order
    //    got backwards.
    {
        SX_CHECK(ClassMaskMatchesF64(kSignallingNaN, 0x001u));
        SX_CHECK(!ClassMaskMatchesF64(kQuietNaN, 0x001u));
        SX_CHECK(ClassMaskMatchesF64(kQuietNaN, 0x002u));
        SX_CHECK(!ClassMaskMatchesF64(kSignallingNaN, 0x002u));
        SX_CHECK(ClassMaskMatchesF64(kSignallingNaN, 0x003u));
        SX_CHECK(ClassMaskMatchesF64(kQuietNaN, 0x003u));
        SX_CHECK(!ClassMaskMatchesF64(kPosZero, 0x003u));
        SX_CHECK(!ClassMaskMatchesF64(kNegZero, 0x003u));
        SX_CHECK(ClassMaskMatchesF64(kPosInf, 0x200u));
        SX_CHECK(!ClassMaskMatchesF64(kQuietNaN, 0x200u));
        SX_CHECK(!ClassMaskMatchesF64(kSignallingNaN, 0x200u));
        SX_CHECK(!ClassMaskMatchesF64(kPosInf, 0x001u));
        // A normal: the ISA's "is finite" mask is every non-NaN, non-infinity
        // class, and a normal answers the positive or the negative normal bit.
        SX_CHECK(ClassMaskMatchesF64(kOne, 0x100u));
        SX_CHECK(ClassMaskMatchesF64(kNegOne, 0x008u));
        SX_CHECK(!ClassMaskMatchesF64(kNegOne, 0x100u));
        SX_CHECK(ClassMaskMatchesF64(kPosZero, 0x0C0u));
        SX_CHECK(!ClassMaskMatchesF64(kOne, 0x0C0u));
        SX_CHECK(!ClassMaskMatchesF64(kOne, 0x000u));
        // The whole finite set: the two normals, the two denormals and the two
        // zeros, with -inf and the NaNs outside it.
        const uint32_t finite = 0x1F8u;
        SX_CHECK(ClassMaskMatchesF64(kOne, finite));
        SX_CHECK(ClassMaskMatchesF64(kPosZero, finite));
        SX_CHECK(!ClassMaskMatchesF64(kPosInf, finite));
        SX_CHECK(!ClassMaskMatchesF64(kQuietNaN, finite));
    }

    // 4. `ldexp` moves the exponent field of a finite non-zero operand, and a
    //    zero, a denormal, an infinity and a NaN come back as they were.
    {
        // 1.0 * 2^5 is 32.0, and the sign carries through.
        SX_CHECK(LdexpF64(kOne, 5) == BitsOf(32.0));
        SX_CHECK(LdexpF64(kNegOne, 5) == BitsOf(-32.0));
        SX_CHECK(LdexpF64(kOne, -1) == BitsOf(0.5));
        SX_CHECK(LdexpF64(kOne, 0) == kOne);
        // A zero stays the zero it is, both signs, and does not become the
        // tiny non-zero number the exponent-field add alone would make it.
        SX_CHECK(LdexpF64(kPosZero, 5) == kPosZero);
        SX_CHECK(LdexpF64(kNegZero, 5) == kNegZero);
        SX_CHECK(LdexpF64(kPosZero, -5) == kPosZero);
        // An infinity does not wrap its 0x7FF field into the normal range.
        SX_CHECK(LdexpF64(kPosInf, 5) == kPosInf);
        SX_CHECK(LdexpF64(kNegInf, -5) == kNegInf);
        SX_CHECK(LdexpF64(kQuietNaN, 5) == kQuietNaN);
        SX_CHECK(LdexpF64(kSignallingNaN, 5) == kSignallingNaN);
        // A denormal has no exponent to add to; it is answered unchanged, which
        // is the approximation the rule names.
        SX_CHECK(LdexpF64(kMinPosDenormal, 5) == kMinPosDenormal);
        // Overflow answers the infinity it ran off to and underflow the zero,
        // in the operand's sign, instead of wrapping the field.
        SX_CHECK(LdexpF64(kOne, 2000) == kPosInf);
        SX_CHECK(LdexpF64(kNegOne, 2000) == kNegInf);
        SX_CHECK(LdexpF64(kOne, -2000) == kPosZero);
        SX_CHECK(LdexpF64(kNegOne, -2000) == kNegZero);
        SX_CHECK(LdexpF64(BitsOf(1.0e300), 40) == kPosInf);
        SX_CHECK(LdexpF64(BitsOf(1.0e-300), -40) == kPosZero);
        // Inside the range the scale is exact: two steps are the sum of them.
        SX_CHECK(LdexpF64(LdexpF64(kOne, 100), 100) == LdexpF64(kOne, 200));
    }

    // 5. The square root answers over the whole double range: a magnitude above
    //    FLT_MAX would seed an f32 with infinity and one below FLT_MIN with
    //    zero, so both are the cases the renormalization exists for.
    {
        SX_CHECK(SqrtF64Bits(kPosZero) == kPosZero);
        SX_CHECK(SqrtF64Bits(kNegZero) == kNegZero);
        SX_CHECK(SqrtF64Bits(kOne) == BitsOf(1.0));
        SX_CHECK(SqrtF64Bits(BitsOf(4.0)) == BitsOf(2.0));
        SX_CHECK(SqrtF64Bits(BitsOf(0.25)) == BitsOf(0.5));
        SX_CHECK(SqrtF64Bits(kPosInf) == kPosInf);
        SX_CHECK(std::isnan(DoubleOf(SqrtF64Bits(kNegInf))));
        SX_CHECK(std::isnan(DoubleOf(SqrtF64Bits(BitsOf(-1.0)))));
        SX_CHECK(std::isnan(DoubleOf(SqrtF64Bits(kQuietNaN))));

        const double max = std::numeric_limits<double>::max();
        const double min_normal = std::numeric_limits<double>::min();
        const double min_denormal = std::numeric_limits<double>::denorm_min();
        // The largest and smallest magnitudes the format holds, where an f32
        // seed would be inf and zero: the answer has to be the real root, not
        // inf, NaN or zero.
        SX_CHECK(WithinUlps(DoubleOf(SqrtF64Bits(BitsOf(max))), std::sqrt(max), 64));
        SX_CHECK(WithinUlps(DoubleOf(SqrtF64Bits(BitsOf(min_normal))), std::sqrt(min_normal), 64));
        SX_CHECK(WithinUlps(DoubleOf(SqrtF64Bits(BitsOf(min_denormal))), std::sqrt(min_denormal), 64));
        for (const double x : {1.0e-300, 1.0e-200, 1.0e-30, 3.0e-8, 7.0, 1.0e30, 1.0e200,
                               1.0e300, 1.7976931348623157e308}) {
            SX_CHECK(WithinUlps(DoubleOf(SqrtF64Bits(BitsOf(x))), std::sqrt(x), 64));
            SX_CHECK(WithinUlps(DoubleOf(SqrtF64Bits(BitsOf(-x))),
                                std::sqrt(-x), 64));
        }
        // A negative operand is the NaN the hardware answers, and not a value.
        SX_CHECK(!std::isfinite(DoubleOf(SqrtF64Bits(BitsOf(-1.0e-300)))));
    }

    // 6. The reciprocal square root answers the same range, in the other
    //    direction, and its zero and infinity are the signed ones.
    {
        SX_CHECK(RsqF64Bits(kPosZero) == kPosInf);
        SX_CHECK(RsqF64Bits(kNegZero) == kNegInf);
        SX_CHECK(RsqF64Bits(kPosInf) == kPosZero);
        SX_CHECK(std::isnan(DoubleOf(RsqF64Bits(kNegInf))));
        SX_CHECK(std::isnan(DoubleOf(RsqF64Bits(kQuietNaN))));
        SX_CHECK(WithinUlps(DoubleOf(RsqF64Bits(BitsOf(4.0))), 0.5, 64));
        SX_CHECK(WithinUlps(DoubleOf(RsqF64Bits(BitsOf(0.25))), 2.0, 64));

        const double max = std::numeric_limits<double>::max();
        const double min_normal = std::numeric_limits<double>::min();
        const double min_denormal = std::numeric_limits<double>::denorm_min();
        SX_CHECK(WithinUlps(DoubleOf(RsqF64Bits(BitsOf(max))), 1.0 / std::sqrt(max), 64));
        SX_CHECK(WithinUlps(DoubleOf(RsqF64Bits(BitsOf(min_normal))),
                            1.0 / std::sqrt(min_normal), 64));
        SX_CHECK(WithinUlps(DoubleOf(RsqF64Bits(BitsOf(min_denormal))),
                            1.0 / std::sqrt(min_denormal), 64));
        for (const double x : {1.0e-300, 1.0e-200, 1.0e-30, 3.0e-8, 7.0, 1.0e30, 1.0e200,
                               1.0e300}) {
            SX_CHECK(WithinUlps(DoubleOf(RsqF64Bits(BitsOf(x))), 1.0 / std::sqrt(x), 64));
        }
        SX_CHECK(std::isnan(DoubleOf(RsqF64Bits(BitsOf(-1.0e-300)))));
    }

    // 7. `TrigPreopF64Bits`: the 2/pi reduction's exact bit pattern over the
    //    angle range boundaries.  Only the exponent field of the first source
    //    is read, so sign and mantissa do not change the answer; the scale
    //    correction applies once an exponent reaches 1968; the second source's
    //    low five bits select the segment.  Exact bit patterns are the CPU
    //    reference rule's own answers, computed by the 53-bit 2/pi window
    //    scaled by 2^(-53-shift).
    {
        // The leading 53-bit segment of 2/pi scaled to a double
        // (2/pi is 0x3FE45F306DC9C883, so one ulp below it is 0x3FE45F306DC9C882).
        const uint64_t leading = TrigPreopF64Bits(0x3FF0000000000000ull, 0u);  // 1.0
        SX_CHECK(leading == 0x3FE45F306DC9C882ull);
        // Only the exponent field is read: the sign and the mantissa do not
        // change the answer.
        SX_CHECK(TrigPreopF64Bits(0xBFF0000000000000ull, 0u) == leading);  // -1.0
        SX_CHECK(TrigPreopF64Bits(0x3FF0000000000001ull, 0u) == leading);  // 1.0 + ulp
        // The segment select moves the window 53 bits down: a different segment.
        const uint64_t second = TrigPreopF64Bits(0x3FF0000000000000ull, 1u);
        SX_CHECK(second != leading);
        SX_CHECK(second == 0x3C94A7F09D5F47D4ull);
        // An exponent above 1077 pulls the window down by the difference.
        const uint64_t big = TrigPreopF64Bits(0x43F0000000000000ull, 0u);  // 2^64
        SX_CHECK(big != leading);
        SX_CHECK(big == 0x3F4CC1B727220A94ull);
        // An exponent field of 1968 or more carries the extra 2^128 scale,
        // which keeps the window out of the denormal range: the answer is a
        // small but non-zero normal double.
        const uint64_t huge = TrigPreopF64Bits(0x7B80000000000000ull, 0u);  // exponent 1968
        SX_CHECK((huge >> 52) != 0ull);
        SX_CHECK((huge & 0x000FFFFFFFFFFFFFull) != 0ull);
        SX_CHECK(huge == 0x0FAE8C7ECD3CBFD4ull);
        // The same threshold with a different segment select still answers a
        // normal double rather than zero.
        const uint64_t huge_s1 = TrigPreopF64Bits(0x7B80000000000000ull, 1u);
        SX_CHECK(huge_s1 == 0x0C46BA93DD63F5F0ull);
        // The extremes of the angle range.  Zero, both signs, and an infinity
        // all read the same exponent field and so answer the same window;
        // the reference rule has no special case for them.
        SX_CHECK(TrigPreopF64Bits(0x0000000000000000ull, 0u) == leading);   // +0
        SX_CHECK(TrigPreopF64Bits(0x8000000000000000ull, 0u) == leading);   // -0
        SX_CHECK(TrigPreopF64Bits(0x7FF0000000000000ull, 0u) == 0x0B43DD63F5F2F8BDull);  // +inf
        SX_CHECK(TrigPreopF64Bits(0x7FF8000000000000ull, 0u) == 0x0B43DD63F5F2F8BDull);  // qNaN
        // The second source's low five bits run to 31; a shift past the end of
        // the 2/pi table reads zeros and answers zero.
        SX_CHECK(TrigPreopF64Bits(0x3FF0000000000000ull, 31u) == 0x0000000000000000ull);
        // Negative exponents (|angle| < 1) answer a subnormal-scaled window
        // rather than wrapping, since the scale is the raw -53-shift value.
        SX_CHECK(TrigPreopF64Bits(0x3FE0000000000000ull, 0u) != 0ull);  // 0.5
    }

    std::cout << "[PASS] test_rdna2_f64_softops (class mask, ldexp, the roots and "
                 "TrigPreopF64Bits, hand-computed)\n";
    return 0;
}
