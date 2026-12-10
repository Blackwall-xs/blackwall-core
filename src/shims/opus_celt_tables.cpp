// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "opus_celt_tables.h"

#include "opus_range.h"

namespace blackwall::audio::opus {
namespace celt {

// RFC 6716 section 4.3: the band edges in units of two bins at the 48 kHz
// sample rate. The final edge, 21, is 20 kHz.
const int16_t kEband5ms[kCeltBandCount + 1] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 20, 24, 28, 34, 40, 48, 60, 78, 100,
};

// log2 of the band width in units of four bins, rounded down: the coarse
// energy coder uses it to size its probability model.
const int16_t kLogN400[kCeltBandCount] = {
    0, 0, 0, 0, 0, 0, 0, 0, 8, 8, 8, 8, 16, 16, 16, 21, 21, 24, 29, 34, 36,
};

// Band allocation vectors (RFC 6716 section 4.3.3, Table 57). Each row is a
// static bit budget per band for one frame size and channel layout; the
// allocator interpolates between neighbouring rows.
const uint8_t kBandAllocation[11 * kCeltBandCount] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    90, 80, 75, 69, 63, 56, 49, 40, 34, 29, 20, 17, 10, 0, 0, 0, 0, 0, 0, 0, 0,
    110, 100, 90, 84, 78, 71, 65, 58, 51, 45, 39, 32, 26, 20, 12, 0, 0, 0, 0, 0, 0,
    118, 110, 103, 96, 90, 84, 78, 72, 66, 60, 54, 49, 43, 27, 20, 0, 0, 0, 0, 0, 0,
    126, 119, 112, 106, 100, 94, 88, 82, 76, 70, 64, 59, 44, 36, 28, 0, 0, 0, 0, 0, 0,
    134, 127, 120, 114, 108, 102, 96, 90, 84, 78, 72, 66, 60, 52, 44, 36, 28, 22, 16, 0, 0,
    144, 137, 130, 124, 118, 112, 106, 100, 94, 88, 82, 76, 70, 64, 58, 52, 46, 36, 28, 26, 16,
    153, 146, 139, 133, 127, 121, 115, 109, 103, 97, 91, 85, 79, 73, 67, 61, 55, 45, 37, 35, 25,
    162, 155, 148, 142, 136, 130, 124, 118, 112, 106, 100, 94, 88, 82, 76, 70, 64, 54, 46, 44, 34,
    172, 165, 158, 152, 146, 140, 134, 128, 122, 116, 110, 104, 98, 92, 86, 80, 74, 64, 56, 54, 44,
    200, 200, 200, 200, 200, 200, 200, 200, 198, 193, 188, 183, 178, 173, 168, 163, 158, 153, 148,
    129, 104,
};

// Mean energy per band in the log2 domain (RFC 6716 section 4.3.3, Table 59).
const float kEMeans[kCeltBandCount] = {
    6.437500f, 6.250000f, 5.750000f, 5.312500f, 5.062500f, 4.812500f, 4.500000f,
    4.375000f, 4.875000f, 4.687500f, 4.562500f, 4.437500f, 4.875000f, 4.625000f,
    4.312500f, 4.500000f, 4.375000f, 4.625000f, 4.750000f, 4.437500f, 3.750000f,
};

// Inter-frame energy prediction (0.8984375, 0.796875, 0.6484375, 0.5) and the
// matching leak coefficients, indexed by frame size.
const float kPredCoef[kCeltMaxLm + 1] = {
    29440.0f / 32768.0f, 26112.0f / 32768.0f, 21248.0f / 32768.0f, 16384.0f / 32768.0f,
};
const float kBetaCoef[kCeltMaxLm + 1] = {
    30147.0f / 32768.0f, 22282.0f / 32768.0f, 12124.0f / 32768.0f, 6554.0f / 32768.0f,
};
const float kBetaIntra = 4915.0f / 32768.0f;

// Two Laplace parameters per band: the frequency of the zero symbol and the
// decay of the tail, both in Q8. Rows are [frame size][intra/inter].
const uint8_t kEProbModel[kCeltMaxLm + 1][2][2 * kCeltBandCount] = {
    {
        // 120-sample frames, inter.
        {72, 127, 65, 129, 66, 128, 65, 128, 64, 128, 62, 128, 64, 128,
         64, 128, 92, 78, 92, 79, 92, 78, 90, 79, 116, 41, 115, 40,
         114, 40, 132, 26, 132, 26, 145, 17, 161, 12, 176, 10, 177, 11},
        // 120-sample frames, intra.
        {24, 179, 48, 138, 54, 135, 54, 132, 53, 134, 56, 133, 55, 132,
         55, 132, 61, 114, 70, 96, 74, 88, 75, 88, 87, 74, 89, 66,
         91, 67, 100, 59, 108, 50, 120, 40, 122, 37, 97, 43, 78, 50},
    },
    {
        // 240-sample frames, inter.
        {83, 78, 84, 81, 88, 75, 86, 74, 87, 71, 90, 73, 93, 74,
         93, 74, 109, 40, 114, 36, 117, 34, 117, 34, 143, 17, 145, 18,
         146, 19, 162, 12, 165, 10, 178, 7, 189, 6, 190, 8, 177, 9},
        // 240-sample frames, intra.
        {23, 178, 54, 115, 63, 102, 66, 98, 69, 99, 74, 89, 71, 91,
         73, 91, 78, 89, 86, 80, 92, 66, 93, 64, 102, 59, 103, 60,
         104, 60, 117, 52, 123, 44, 138, 35, 133, 31, 97, 38, 77, 45},
    },
    {
        // 480-sample frames, inter.
        {61, 90, 93, 60, 105, 42, 107, 41, 110, 45, 116, 38, 113, 38,
         112, 38, 124, 26, 132, 27, 136, 19, 140, 20, 155, 14, 159, 16,
         158, 18, 170, 13, 177, 10, 187, 8, 192, 6, 175, 9, 159, 10},
        // 480-sample frames, intra.
        {21, 178, 59, 110, 71, 86, 75, 85, 84, 83, 91, 66, 88, 73,
         87, 72, 92, 75, 98, 72, 105, 58, 107, 54, 115, 52, 114, 55,
         112, 56, 129, 51, 132, 40, 150, 33, 140, 29, 98, 35, 77, 42},
    },
    {
        // 960-sample frames, inter.
        {42, 121, 96, 66, 108, 43, 111, 40, 117, 44, 123, 32, 120, 36,
         119, 33, 127, 33, 134, 34, 139, 21, 147, 23, 152, 20, 158, 25,
         154, 26, 166, 21, 173, 16, 184, 13, 184, 10, 150, 13, 139, 15},
        // 960-sample frames, intra.
        {22, 178, 63, 114, 74, 82, 84, 83, 92, 82, 103, 62, 96, 72,
         96, 67, 101, 73, 107, 72, 113, 55, 118, 52, 125, 52, 118, 52,
         117, 55, 135, 49, 137, 39, 157, 32, 145, 29, 97, 33, 77, 40},
    },
};

// The 120-sample overlap window: a Kaiser-Bessel-derived window that satisfies
// w[n]*w[n] + w[N-1-n]*w[N-1-n] == 1, so the two overlapped halves of an MDCT
// reconstruct to unity gain.
const float kWindow[kCeltOverlap] = {
    6.7286966e-05f, 0.00060551348f, 0.0016815970f, 0.0032947962f, 0.0054439943f,
    0.0081276923f, 0.011344001f, 0.015090633f, 0.019364886f, 0.024163635f,
    0.029483315f, 0.035319905f, 0.041668911f, 0.048525347f, 0.055883718f,
    0.063737999f, 0.072081616f, 0.080907428f, 0.090207705f, 0.099974111f,
    0.11019769f, 0.12086883f, 0.13197729f, 0.14351214f, 0.15546177f,
    0.16781389f, 0.18055550f, 0.19367290f, 0.20715171f, 0.22097682f,
    0.23513243f, 0.24960208f, 0.26436860f, 0.27941419f, 0.29472040f,
    0.31026818f, 0.32603788f, 0.34200931f, 0.35816177f, 0.37447407f,
    0.39092462f, 0.40749142f, 0.42415215f, 0.44088423f, 0.45766484f,
    0.47447104f, 0.49127978f, 0.50806798f, 0.52481261f, 0.54149077f,
    0.55807973f, 0.57455701f, 0.59090049f, 0.60708841f, 0.62309951f,
    0.63891306f, 0.65450896f, 0.66986776f, 0.68497077f, 0.69980010f,
    0.71433873f, 0.72857055f, 0.74248043f, 0.75605424f, 0.76927895f,
    0.78214257f, 0.79463430f, 0.80674445f, 0.81846456f, 0.82978733f,
    0.84070669f, 0.85121779f, 0.86131698f, 0.87100183f, 0.88027111f,
    0.88912479f, 0.89756398f, 0.90559094f, 0.91320904f, 0.92042270f,
    0.92723738f, 0.93365955f, 0.93969656f, 0.94535671f, 0.95064907f,
    0.95558353f, 0.96017067f, 0.96442171f, 0.96834849f, 0.97196334f,
    0.97527906f, 0.97830883f, 0.98106616f, 0.98356480f, 0.98581869f,
    0.98784191f, 0.98964856f, 0.99125274f, 0.99266849f, 0.99390969f,
    0.99499004f, 0.99592297f, 0.99672162f, 0.99739874f, 0.99796667f,
    0.99843728f, 0.99882195f, 0.99913147f, 0.99937606f, 0.99956527f,
    0.99970802f, 0.99981248f, 0.99988613f, 0.99993565f, 0.99996697f,
    0.99998518f, 0.99999457f, 0.99999859f, 0.99999982f, 1.0000000f,
};

// Trim, spreading and post-filter tapset inverse CDFs (RFC 6716 sections
// 4.3.3 and 4.4.2). Each table is stored inverted: icdf[k] = ft - fh[k].
const uint8_t kTrimIcdf[11] = {126, 124, 119, 109, 87, 41, 19, 9, 4, 2, 0};
const uint8_t kSpreadIcdf[4] = {25, 23, 2, 0};
const uint8_t kTapsetIcdf[3] = {2, 1, 0};

// Time-frequency resolution change per band. `select` picks one of the two
// resolutions the encoder signalled; the row is [frame size][4*transient +
// 2*select + change] and a value of 0 means "no change".
const int8_t kTfSelectTable[kCeltMaxLm + 1][8] = {
    {0, -1, 0, -1, 0, -1, 0, -1},
    {0, -1, 0, -2, 1, 0, 1, -1},
    {0, -2, 0, -3, 2, 0, 1, -1},
    {0, -2, 0, -3, 3, 0, 1, -1},
};

namespace {

constexpr int kBitRes = 3;
constexpr int kMaxPseudo = 40;
constexpr int kMaxPulses = 128;

// U(n, k) is the number of unsigned pulse vectors of n coefficients and k
// pulses; V(n, k) = U(n, k) + U(n, k + 1) counts sign combinations too. Both
// obey U(n, k) = U(n-1, k) + U(n, k-1) + U(n-1, k-1), which is cheapest to
// evaluate a row at a time.
void UNext(uint32_t* row, int len, uint32_t base) {
    for (int j = 1; j < len; ++j) {
        const uint32_t next = row[j] + row[j - 1] + base;
        row[j - 1] = base;
        base = next;
    }
    row[len - 1] = base;
}

void UPrev(uint32_t* row, int len, uint32_t base) {
    for (int j = 1; j < len; ++j) {
        const uint32_t next = row[j] - row[j - 1] - base;
        row[j - 1] = base;
        base = next;
    }
    row[len - 1] = base;
}

// Fills row[0..k+1] with U(n, 0..k+1).
void URow(int n, int k, uint32_t* row) {
    row[0] = 0;
    row[1] = 1;
    for (int j = 2; j <= k + 1; ++j) {
        row[j] = static_cast<uint32_t>(2 * j - 1);
    }
    for (int i = 2; i < n; ++i) {
        UNext(row + 1, k + 1, 1);
    }
}

// log2(val) in 1/frac bits, conservatively rounded up (RFC 6716's log2_frac).
int Log2Frac(uint32_t val, int frac) {
    int l = static_cast<int>(ILog(val));
    if ((val & (val - 1)) != 0) {
        if (l > 16) {
            val = (val >> (l - 16)) +
                  (((val & ((1u << (l - 16)) - 1u)) + (1u << (l - 16)) - 1u) >> (l - 16));
        } else {
            val <<= 16 - l;
        }
        l = (l - 1) << frac;
        do {
            const int b = static_cast<int>(val >> 16);
            l += b << frac;
            val = (val + static_cast<uint32_t>(b)) >> b;
            val = (val * val + 0x7fff) >> 15;
        } while (frac-- > 0);
        return l + (val > 0x8000 ? 1 : 0);
    }
    return (l - 1) << frac;
}

// Whether V(n, k) fits in 32 bits; the RFC's own bounds table.
bool FitsIn32(int n, int k) {
    static const int16_t kMaxN[15] = {
        32767, 32767, 32767, 1476, 283, 109, 60, 40,
        29,    24,    20,    18,   16,  14,  13,
    };
    static const int16_t kMaxK[15] = {
        32767, 32767, 32767, 32767, 1172, 238, 95, 53,
        36,    27,    22,    18,    16,   15,  13,
    };
    if (n >= 14) {
        return k < 14 && n <= kMaxN[k];
    }
    return k <= kMaxK[n];
}

void RequiredBitsTable(int16_t* bits, int n, int maxk, int frac) {
    bits[0] = 0;
    if (n == 1) {
        for (int k = 1; k <= maxk; ++k) {
            bits[k] = static_cast<int16_t>(1 << frac);
        }
        return;
    }
    uint32_t u[kMaxPulses + 2];
    URow(n, maxk, u);
    for (int k = 1; k <= maxk; ++k) {
        bits[k] = static_cast<int16_t>(Log2Frac(u[k] + u[k + 1], frac));
    }
}

// The allocator's "how many bits can this band actually use" figure, from
// RFC 6716 rate.c's derivation.
int ComputeCap(int lm, int channels, int band, const PulseCache& cache) {
    const int width0 = kEband5ms[band + 1] - kEband5ms[band];
    int max_bits = 0;

    if ((width0 << lm) == 1) {
        // A one-coefficient band only has a sign bit and fine bits.
        max_bits = channels * (1 + 8) << kBitRes;
    } else {
        int n0 = width0;
        int lm0 = 0;
        if (n0 > 2) {
            n0 >>= 1;
            lm0 = -1;
        } else if (n0 <= 1) {
            lm0 = lm < 1 ? lm : 1;
            n0 <<= lm0;
        }

        const uint8_t* row = cache.bits + cache.index[(lm0 + 1) * kCeltBandCount + band];
        max_bits = row[row[0]] + 1;

        int n = n0;
        for (int k = 0; k < lm - lm0; ++k) {
            max_bits <<= 1;
            const int offset = ((kLogN400[band] + ((lm0 + k) << kBitRes)) >> 1) - 4;
            const int num = 459 * ((2 * n - 1) * offset + max_bits);
            const int den = ((2 * n - 1) << 9) - 459;
            int qb = (num + (den >> 1)) / den;
            if (qb > 57) {
                qb = 57;
            }
            max_bits += qb;
            n <<= 1;
        }

        if (channels == 2) {
            max_bits <<= 1;
            const int offset =
                ((kLogN400[band] + (lm << kBitRes)) >> 1) - (n == 2 ? 16 : 4);
            const int ndof = 2 * n - 1 - (n == 2 ? 1 : 0);
            const int step = (n == 2) ? 512 : 487;
            const int num = step * (max_bits + ndof * offset);
            const int den = (ndof << 9) - step;
            int qb = (num + (den >> 1)) / den;
            const int limit = (n == 2) ? 64 : 61;
            if (qb > limit) {
                qb = limit;
            }
            max_bits += qb;
        }

        const int ndof = channels * n + ((channels == 2 && n > 2) ? 1 : 0);
        int offset = ((kLogN400[band] + (lm << kBitRes)) >> 1) - 21;
        if (n == 2) {
            offset += 2;
        }
        const int num = max_bits + ndof * offset;
        const int den = (ndof - 1) << kBitRes;
        int qb = (num + (den >> 1)) / den;
        if (qb > 8) {
            qb = 8;
        }
        max_bits += channels * qb << kBitRes;
    }

    const int denominator = channels * ((kEband5ms[band + 1] - kEband5ms[band]) << lm);
    return (4 * max_bits / denominator) - 64;
}

PulseCache BuildPulseCache() {
    PulseCache cache{};
    int entry_n[128];
    int entry_k[128];
    int entry_offset[128];
    int entry_count = 0;
    int size = 0;

    for (int lm = 0; lm <= kCeltMaxLm + 1; ++lm) {
        for (int band = 0; band < kCeltBandCount; ++band) {
            const int n = (kEband5ms[band + 1] - kEband5ms[band]) << lm >> 1;
            int index = -1;
            bool found = false;

            // Bands with the same coefficient count share one cache row.
            for (int k = 0; k <= lm && !found; ++k) {
                const int limit = (k == lm) ? band : kCeltBandCount;
                for (int m = 0; m < limit; ++m) {
                    const int other = (kEband5ms[m + 1] - kEband5ms[m]) << k >> 1;
                    if (other == n) {
                        index = cache.index[k * kCeltBandCount + m];
                        found = true;
                        break;
                    }
                }
            }

            if (index == -1 && n != 0) {
                int q = 0;
                while (q < kMaxPseudo && FitsIn32(n, GetPulses(q + 1))) {
                    ++q;
                }
                entry_n[entry_count] = n;
                entry_k[entry_count] = q;
                entry_offset[entry_count] = size;
                index = size;
                size += q + 1;
                ++entry_count;
            }
            cache.index[lm * kCeltBandCount + band] = static_cast<int16_t>(index);
        }
    }
    cache.size = size;

    for (int e = 0; e < entry_count; ++e) {
        uint8_t* row = cache.bits + entry_offset[e];
        int16_t required[kMaxPulses + 1];
        RequiredBitsTable(required, entry_n[e], GetPulses(entry_k[e]), kBitRes);
        for (int q = 1; q <= entry_k[e]; ++q) {
            // One bit below the true cost: index 0 is the pseudo-pulse count,
            // not a code, and the caller adds the +1 back when it spends bits.
            row[q] = static_cast<uint8_t>(required[GetPulses(q)] - 1);
        }
        row[0] = static_cast<uint8_t>(entry_k[e]);
    }

    for (int lm = 0; lm <= kCeltMaxLm; ++lm) {
        for (int channels = 1; channels <= 2; ++channels) {
            for (int band = 0; band < kCeltBandCount; ++band) {
                const int slot = kCeltBandCount * (2 * lm + channels - 1) + band;
                cache.caps[slot] = static_cast<uint8_t>(ComputeCap(lm, channels, band, cache));
            }
        }
    }
    return cache;
}

}  // namespace

int GetPulses(int q) {
    return q < 8 ? q : (8 + (q & 7)) << ((q >> 3) - 1);
}

const PulseCache& PulseCacheFor48k() {
    static const PulseCache cache = BuildPulseCache();
    return cache;
}

int BitsToPulses(int band, int lm, int bits) {
    const PulseCache& cache = PulseCacheFor48k();
    const uint8_t* row = cache.bits + cache.index[(lm + 1) * kCeltBandCount + band];

    int lo = 0;
    int hi = row[0];
    --bits;
    for (int i = 0; i < 6; ++i) {
        const int mid = (lo + hi + 1) >> 1;
        if (row[mid] >= bits) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    const int lo_bits = (lo == 0) ? -1 : row[lo];
    return (bits - lo_bits <= row[hi] - bits) ? lo : hi;
}

int PulsesToBits(int band, int lm, int pulses) {
    const PulseCache& cache = PulseCacheFor48k();
    const uint8_t* row = cache.bits + cache.index[(lm + 1) * kCeltBandCount + band];
    return pulses == 0 ? 0 : row[pulses] + 1;
}

int CacheMaxBits(int band, int lm) {
    const PulseCache& cache = PulseCacheFor48k();
    const uint8_t* row = cache.bits + cache.index[(lm + 1) * kCeltBandCount + band];
    return row[row[0]];
}

int RequiredBits(int n, int k, int frac) {
    if (n == 1) {
        return 1 << frac;
    }
    uint32_t u[kMaxPulses + 2];
    URow(n, k, u);
    return Log2Frac(u[k] + u[k + 1], frac);
}

uint32_t VecCount(int n, int k) {
    if (n == 1) {
        return 2;
    }
    uint32_t u[kMaxPulses + 2];
    URow(n, k, u);
    return u[k] + u[k + 1];
}

void DecodePulses(int* y, int n, int k, RangeDecoder& decoder) {
    if (n == 1) {
        y[0] = decoder.DecodeBits(1) ? -k : k;
        return;
    }

    uint32_t u[kMaxPulses + 2];
    URow(n, k, u);
    const uint32_t total = u[k] + u[k + 1];
    uint32_t i = decoder.DecodeUInt(total);

    // Walk the code book in the same order the encoder counted it: the sign of
    // each pulse is folded into the recursion by subtracting the "no sign" half
    // of the remaining code space first.
    for (int j = 0; j < n; ++j) {
        uint32_t p = u[k + 1];
        const int sign = -static_cast<int>(i >= p);
        i -= p & static_cast<uint32_t>(sign);

        int position = k;
        p = u[k];
        while (p > i) {
            p = u[--k];
        }
        i -= p;
        position -= k;
        y[j] = (position + sign) ^ sign;
        UPrev(u, k + 2, 0);
    }
}

}  // namespace celt
}  // namespace blackwall::audio::opus