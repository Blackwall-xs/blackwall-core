// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The numbers the CELT layer of RFC 6716 cannot be decoded without: the band
// layout, the static allocation vectors, the coarse-energy probability model,
// the overlap window and the various inverse-CDF tables the bitstream indexes
// by context.
//
// RFC 6716 sections 4.3 and 4.3.3 declare these values normative: they are
// constants of the format, not of any one implementation, and a decoder that
// used different ones would decode a different signal. They are reproduced
// here from the RFC's tables. Everything derived from them - the pulse cache
// the allocator binary-searches, the CWRS code-word counts - is computed at
// start-up by this module, not pasted in, so the derivation stays visible.

#pragma once

#include <cstdint>

namespace blackwall::audio::opus {

class RangeDecoder;

// CELT's frequency bands at 48 kHz. Band i covers
// [kEband5ms[i], kEband5ms[i + 1]) * 2**lm bins; the last edge is 100 bins of
// the shortest (120-bin) frame, so the coded band reaches 20 kHz at the 48 kHz
// sample rate.
inline constexpr int kCeltBandCount = 21;
inline constexpr int kCeltMaxLm = 3;
inline constexpr int kCeltShortMdct = 120;
inline constexpr int kCeltOverlap = 120;

namespace celt {

extern const int16_t kEband5ms[kCeltBandCount + 1];
extern const int16_t kLogN400[kCeltBandCount];
extern const uint8_t kBandAllocation[11 * kCeltBandCount];

// Mean energy of each band (log2 domain), indexed by band.
extern const float kEMeans[kCeltBandCount];

// Inter/intra frame prediction of the coarse band energy.
extern const float kPredCoef[kCeltMaxLm + 1];
extern const float kBetaCoef[kCeltMaxLm + 1];
extern const float kBetaIntra;

// Two Laplace parameters (probability of zero, decay) per frame size, frame
// type and band: kEProbModel[lm][intra][band * 2 + 0/1], Q8.
extern const uint8_t kEProbModel[kCeltMaxLm + 1][2][2 * kCeltBandCount];

// The 120-sample overlap window (a Kaiser-Bessel-derived window), rising from
// near zero to one. Applied with its mirror image on the opposite side of the
// MDCT, it satisfies w[n]^2 + w[N-1-n]^2 == 1 so overlap-add reconstructs.
extern const float kWindow[kCeltOverlap];

// Inverse CDFs indexed by the range decoder (icdf[k] = ft - fh[k], ending 0).
extern const uint8_t kTrimIcdf[11];
extern const uint8_t kSpreadIcdf[4];
extern const uint8_t kTapsetIcdf[3];

// Time-frequency resolution change per band, indexed by
// [lm][4 * transient + 2 * select + change].
extern const int8_t kTfSelectTable[kCeltMaxLm + 1][8];

enum SpreadMode : int {
    kSpreadNone = 0,
    kSpreadLight = 1,
    kSpreadNormal = 2,
    kSpreadAggressive = 3,
};

// The allocator's pulse cache, derived from the band layout exactly as RFC
// 6716 requires: for each (frame size, band) pair a row of the cost in 1/8
// bits of coding each pseudo-pulse count, plus the maximum useful rate per
// band for each channel count.
struct PulseCache {
    static constexpr int kMaxEntries = 512;
    static constexpr int kIndexCount = (kCeltMaxLm + 2) * kCeltBandCount;
    static constexpr int kCapCount = (kCeltMaxLm + 1) * 2 * kCeltBandCount;

    int16_t index[kIndexCount];
    uint8_t bits[kMaxEntries];
    uint8_t caps[kCapCount];
    int size;
};

const PulseCache& PulseCacheFor48k();

// get_pulses(): the pseudo-pulse count a cache index stands for. It grows
// slowly so the cache stays small while still reaching 128 pulses.
int GetPulses(int q);
// bits2pulses()/pulses2bits() over the derived cache; `band` is the absolute
// band index and `lm` the frame's log2 size.
int BitsToPulses(int band, int lm, int bits);
int PulsesToBits(int band, int lm, int pulses);
// The cost of the most expensive code in a band's cache row, i.e. the point
// past which splitting the band becomes cheaper than one big PVQ code.
int CacheMaxBits(int band, int lm);
// log2(V(n, k)) in 1/frac bits, rounded up: the exact cost of a PVQ code word.
int RequiredBits(int n, int k, int frac);
// V(n, k): the number of distinct sign-carrying pulse vectors of n
// coefficients with k pulses.
uint32_t VecCount(int n, int k);
// Decodes one PVQ code word into `n` integer pulses, in the exact order RFC
// 6716 numbers the code book. Kept beside the code-word arithmetic it inverts.
void DecodePulses(int* y, int n, int k, RangeDecoder& decoder);

}  // namespace celt
}  // namespace blackwall::audio::opus