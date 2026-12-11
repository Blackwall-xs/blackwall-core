// SPDX-License-Identifier: GPL-3.0-or-later
//
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
//
// The CELT layer of RFC 6716, decoded from the frame's own bits.
//
// The range coder lives in opus_range.cpp and the normative tables in
// opus_celt_tables.cpp; this file is the layer above them: the frame's global
// flags, its band energies, the allocator that decides which band gets which
// code word, the PVQ code words themselves, and the synthesis stage that turns
// the decoded spectrum into samples.
//
// Everything up to and including the anti-collapse decision is read exactly as
// RFC 6716 describes it, symbol for symbol, so a given payload yields the same
// bit consumption and the same pulse vectors here as in any other conforming
// decoder. The synthesis from those pulses to PCM is this provider's own
// transform; see the header for what that does and does not promise.

#include "opus_celt.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <unordered_map>

namespace blackwall::audio::opus {

namespace {

constexpr int kBitRes = 3;
constexpr int kMaxFineBits = 8;
constexpr int kFineOffset = 21;
constexpr int kQThetaOffset = 4;
constexpr int kQThetaOffsetTwoPhase = 16;
constexpr int kAllocSteps = 6;
constexpr int kAllocVectors = 11;
constexpr float kPi = 3.14159265358979323846f;
constexpr double kPiD = 3.14159265358979323846;

// RFC 6716 section 4.3.3: the fallback used to code the coarse energy when the
// frame is nearly exhausted.
constexpr uint8_t kSmallEnergyIcdf[3] = {2, 1, 0};
// log2(table[n]) in 1/8th bits, used to reserve the intensity parameter.
constexpr uint16_t kLog2FracTable[24] = {0,  8,  13, 16, 19, 21, 23, 24, 26, 27, 28, 29,
                                         30, 31, 32, 32, 33, 34, 34, 35, 36, 36, 37, 37};
// Hadamard ordering used when a band is interleaved across short blocks.
constexpr int kOrderyTable[30] = {1, 0, 3, 0, 2, 1, 7, 0, 4, 3, 6, 1, 5, 2, 15,
                                  0, 8, 7, 12, 3, 11, 4, 14, 1, 9, 6, 13, 2, 10, 5};
constexpr int kSpreadFactor[3] = {15, 10, 5};
constexpr uint8_t kBitInterleaveTable[16] = {0, 1, 1, 1, 2, 3, 3, 3, 2, 3, 3, 3, 2, 3, 3, 3};
constexpr uint8_t kBitDeinterleaveTable[16] = {0x00, 0x03, 0x0C, 0x0F, 0x30, 0x33, 0x3C, 0x3F,
                                               0xC0, 0xC3, 0xCC, 0xCF, 0xF0, 0xF3, 0xFC, 0xFF};
constexpr int kExp2Table8[8] = {16384, 17866, 19483, 21247, 23170, 25267, 27554, 30048};

int MinI(int a, int b) { return a < b ? a : b; }
int MaxI(int a, int b) { return a > b ? a : b; }

uint32_t Lcg(uint32_t seed) { return 1664525u * seed + 1013904223u; }

int FracMul16(int a, int b) { return (16384 + a * b) >> 15; }

// cos(x * pi / 2) for x in Q15, through the polynomial the format fixes so that
// every decoder agrees on the stereo split (RFC 6716 section 4.3.4).
int16_t BitexactCos(int16_t x) {
    const int32_t tmp = (4096 + static_cast<int32_t>(x) * x) >> 13;
    int16_t x2 = static_cast<int16_t>(tmp);
    x2 = static_cast<int16_t>((32767 - x2) +
                              FracMul16(x2, -7651 + FracMul16(x2, 8277 + FracMul16(-626, x2))));
    return static_cast<int16_t>(1 + x2);
}

int BitexactLog2Tan(int isin, int icos) {
    const int lc = static_cast<int>(ILog(static_cast<uint32_t>(icos)));
    const int ls = static_cast<int>(ILog(static_cast<uint32_t>(isin)));
    icos <<= 15 - lc;
    isin <<= 15 - ls;
    return (ls - lc) * (1 << 11) + FracMul16(isin, FracMul16(isin, -2597) + 7932) -
           FracMul16(icos, FracMul16(icos, -2597) + 7932);
}

uint32_t Isqrt32(uint32_t x) {
    uint32_t g = 0;
    uint32_t b = 1u << 30;
    while (b > x) b >>= 2;
    while (b != 0) {
        if (x >= g + b) {
            x -= g + b;
            g = (g >> 1) + b;
        } else {
            g >>= 1;
        }
        b >>= 2;
    }
    return g;
}

void Haar1(float* x, int n0, int stride) {
    n0 >>= 1;
    for (int i = 0; i < stride; ++i) {
        for (int j = 0; j < n0; ++j) {
            const float a = 0.70710678f * x[stride * 2 * j + i];
            const float b = 0.70710678f * x[stride * (2 * j + 1) + i];
            x[stride * 2 * j + i] = a + b;
            x[stride * (2 * j + 1) + i] = a - b;
        }
    }
}

void DeinterleaveHadamard(float* x, int n0, int stride, int hadamard) {
    const int n = n0 * stride;
    std::vector<float> tmp(static_cast<size_t>(n));
    if (hadamard) {
        const int* ordery = kOrderyTable + stride - 2;
        for (int i = 0; i < stride; ++i) {
            for (int j = 0; j < n0; ++j) {
                tmp[static_cast<size_t>(ordery[i] * n0 + j)] = x[j * stride + i];
            }
        }
    } else {
        for (int i = 0; i < stride; ++i) {
            for (int j = 0; j < n0; ++j) {
                tmp[static_cast<size_t>(i * n0 + j)] = x[j * stride + i];
            }
        }
    }
    std::copy(tmp.begin(), tmp.end(), x);
}

void InterleaveHadamard(float* x, int n0, int stride, int hadamard) {
    const int n = n0 * stride;
    std::vector<float> tmp(static_cast<size_t>(n));
    if (hadamard) {
        const int* ordery = kOrderyTable + stride - 2;
        for (int i = 0; i < stride; ++i) {
            for (int j = 0; j < n0; ++j) {
                tmp[static_cast<size_t>(j * stride + i)] = x[ordery[i] * n0 + j];
            }
        }
    } else {
        for (int i = 0; i < stride; ++i) {
            for (int j = 0; j < n0; ++j) {
                tmp[static_cast<size_t>(j * stride + i)] = x[i * n0 + j];
            }
        }
    }
    std::copy(tmp.begin(), tmp.end(), x);
}

void ExpRotation1(float* x, int len, int stride, float c, float s) {
    for (int i = 0; i < len - stride; ++i) {
        const float x1 = x[i];
        const float x2 = x[i + stride];
        x[i + stride] = c * x2 + s * x1;
        x[i] = c * x1 - s * x2;
    }
    for (int i = len - 2 * stride - 1; i >= 0; --i) {
        const float x1 = x[i];
        const float x2 = x[i + stride];
        x[i + stride] = c * x2 + s * x1;
        x[i] = c * x1 - s * x2;
    }
}

// Spreading rotates the pulse vector so its energy is not concentrated on the
// few coefficients the PVQ code word happened to place it on.
void ExpRotation(float* x, int len, int dir, int stride, int k, int spread) {
    if (2 * k >= len || spread == celt::kSpreadNone) return;

    const float factor = static_cast<float>(kSpreadFactor[spread - 1]);
    const float gain = static_cast<float>(len) / (static_cast<float>(len) + factor * k);
    const float theta = 0.5f * gain * gain;
    const float c = std::cos(kPi * 0.5f * theta);
    const float s = std::sin(kPi * 0.5f * theta);

    int stride2 = 0;
    if (len >= 8 * stride) {
        stride2 = 1;
        while ((stride2 * stride2 + stride2) * stride + (stride >> 2) < len) {
            ++stride2;
        }
    }

    len /= stride;
    for (int i = 0; i < stride; ++i) {
        if (dir < 0) {
            if (stride2) ExpRotation1(x + i * len, len, stride2, s, c);
            ExpRotation1(x + i * len, len, 1, c, s);
        } else {
            ExpRotation1(x + i * len, len, 1, c, -s);
            if (stride2) ExpRotation1(x + i * len, len, stride2, s, -c);
        }
    }
}

void RenormaliseVector(float* x, int n, float gain) {
    float energy = 1e-15f;
    for (int i = 0; i < n; ++i) energy += x[i] * x[i];
    const float g = gain / std::sqrt(energy);
    for (int i = 0; i < n; ++i) x[i] *= g;
}

unsigned ExtractCollapseMask(const int* iy, int n, int b) {
    if (b <= 1) return 1;
    const int n0 = n / b;
    unsigned mask = 0;
    for (int i = 0; i < b; ++i) {
        for (int j = 0; j < n0; ++j) {
            mask |= static_cast<unsigned>(iy[i * n0 + j] != 0) << i;
        }
    }
    return mask;
}

int ComputeQn(int n, int b, int offset, int pulse_cap, int stereo) {
    int n2 = 2 * n - 1;
    if (stereo && n == 2) --n2;
    int qb = MinI(b - pulse_cap - (4 << kBitRes), (b + n2 * offset) / n2);
    qb = MinI(8 << kBitRes, qb);
    if (qb < (1 << kBitRes >> 1)) return 1;
    const int qn = kExp2Table8[qb & 0x7] >> (14 - (qb >> kBitRes));
    return ((qn + 1) >> 1) << 1;
}

// One PVQ code word into unit-norm coefficients, plus the part of the band the
// rotation actually populated.
unsigned AlgUnquant(float* x, int n, int k, int spread, int b, RangeDecoder& dec, float gain) {
    std::vector<int> iy(static_cast<size_t>(n));
    celt::DecodePulses(iy.data(), n, k, dec);
    float ryy = 0.0f;
    for (int i = 0; i < n; ++i) ryy += static_cast<float>(iy[i]) * iy[i];
    const float g = gain / std::sqrt(ryy);
    for (int i = 0; i < n; ++i) x[i] = g * static_cast<float>(iy[i]);
    ExpRotation(x, n, -1, b, k, spread);
    return ExtractCollapseMask(iy.data(), n, b);
}

// Decodes the time-frequency resolution of each band (RFC 6716 section 4.3.4).
void TfDecode(int start, int end, int is_transient, std::vector<int>& tf_res, int lm,
              RangeDecoder& dec) {
    const int budget_total = static_cast<int>(dec.Size()) * 8;
    int budget = budget_total;
    int tell = static_cast<int>(dec.Tell());
    int logp = is_transient ? 2 : 4;
    const int tf_select_rsv = (lm > 0 && tell + logp + 1 <= budget) ? 1 : 0;
    budget -= tf_select_rsv;

    int curr = 0;
    int tf_changed = 0;
    for (int i = start; i < end; ++i) {
        if (tell + logp <= budget) {
            if (dec.DecodeBitLogp(static_cast<uint32_t>(logp))) curr ^= 1;
            tell = static_cast<int>(dec.Tell());
            tf_changed |= curr;
        }
        tf_res[i] = curr;
        logp = is_transient ? 4 : 5;
    }

    int tf_select = 0;
    if (tf_select_rsv &&
        celt::kTfSelectTable[lm][4 * is_transient + 0 + tf_changed] !=
            celt::kTfSelectTable[lm][4 * is_transient + 2 + tf_changed]) {
        tf_select = dec.DecodeBitLogp(1) ? 1 : 0;
    }
    for (int i = start; i < end; ++i) {
        tf_res[i] = celt::kTfSelectTable[lm][4 * is_transient + 2 * tf_select + tf_res[i]];
    }
}

int InterpBits2Pulses(int start, int end, int skip_start, const std::vector<int>& bits1,
                      const std::vector<int>& bits2, const std::vector<int>& thresh,
                      const std::vector<int>& cap, int total, int& out_balance, int skip_rsv,
                      int& intensity, int intensity_rsv, int& dual_stereo, int dual_stereo_rsv,
                      std::vector<int>& bits, std::vector<int>& ebits,
                      std::vector<int>& fine_priority, int channels, int lm, RangeDecoder& dec) {
    const int alloc_floor = channels << kBitRes;
    const int stereo = channels - 1;
    const int log_m = lm << kBitRes;

    int lo = 0;
    int hi = 1 << kAllocSteps;
    for (int i = 0; i < kAllocSteps; ++i) {
        const int mid = (lo + hi) >> 1;
        int psum = 0;
        int done = 0;
        for (int j = end; j-- > start;) {
            const int tmp = bits1[j] + static_cast<int>((static_cast<int64_t>(mid) * bits2[j]) >>
                                                        kAllocSteps);
            if (tmp >= thresh[j] || done) {
                done = 1;
                psum += MinI(tmp, cap[j]);
            } else if (tmp >= alloc_floor) {
                psum += alloc_floor;
            }
        }
        if (psum > total) {
            hi = mid;
        } else {
            lo = mid;
        }
    }

    int psum = 0;
    int done = 0;
    for (int j = end; j-- > start;) {
        int tmp = bits1[j] + static_cast<int>((static_cast<int64_t>(lo) * bits2[j]) >> kAllocSteps);
        if (tmp < thresh[j] && !done) {
            tmp = (tmp >= alloc_floor) ? alloc_floor : 0;
        } else {
            done = 1;
        }
        tmp = MinI(tmp, cap[j]);
        bits[j] = tmp;
        psum += tmp;
    }

    // Work backwards deciding which bands are skipped, reading the frame's own
    // skip flags as we go.
    int coded_bands = end;
    for (;; --coded_bands) {
        const int j = coded_bands - 1;
        if (j <= skip_start) {
            total += skip_rsv;
            break;
        }
        int left = total - psum;
        const int span = celt::kEband5ms[coded_bands] - celt::kEband5ms[start];
        int percoeff = left / span;
        left -= span * percoeff;
        const int rem = MaxI(left - (celt::kEband5ms[j] - celt::kEband5ms[start]), 0);
        const int band_width = celt::kEband5ms[coded_bands] - celt::kEband5ms[j];
        int band_bits = bits[j] + percoeff * band_width + rem;

        if (band_bits >= MaxI(thresh[j], alloc_floor + (1 << kBitRes))) {
            if (dec.DecodeBitLogp(1)) break;
            psum += 1 << kBitRes;
            band_bits -= 1 << kBitRes;
        }

        psum -= bits[j] + intensity_rsv;
        if (intensity_rsv > 0) intensity_rsv = kLog2FracTable[j - start];
        psum += intensity_rsv;
        if (band_bits >= alloc_floor) {
            psum += alloc_floor;
            bits[j] = alloc_floor;
        } else {
            bits[j] = 0;
        }
    }

    if (intensity_rsv > 0) {
        intensity = start + static_cast<int>(
                                dec.DecodeUInt(static_cast<uint32_t>(coded_bands + 1 - start)));
    } else {
        intensity = 0;
    }
    if (intensity <= start) {
        total += dual_stereo_rsv;
        dual_stereo_rsv = 0;
    }
    if (dual_stereo_rsv > 0) {
        dual_stereo = dec.DecodeBitLogp(1) ? 1 : 0;
    } else {
        dual_stereo = 0;
    }

    int left = total - psum;
    const int span = celt::kEband5ms[coded_bands] - celt::kEband5ms[start];
    int percoeff = left / span;
    left -= span * percoeff;
    for (int j = start; j < coded_bands; ++j) {
        bits[j] += percoeff * (celt::kEband5ms[j + 1] - celt::kEband5ms[j]);
    }
    for (int j = start; j < coded_bands; ++j) {
        const int tmp = MinI(left, celt::kEband5ms[j + 1] - celt::kEband5ms[j]);
        bits[j] += tmp;
        left -= tmp;
    }

    int balance = 0;
    int j = start;
    for (; j < coded_bands; ++j) {
        const int n0 = celt::kEband5ms[j + 1] - celt::kEband5ms[j];
        const int n = n0 << lm;
        bits[j] += balance;

        int excess;
        if (n > 1) {
            excess = MaxI(bits[j] - cap[j], 0);
            bits[j] -= excess;

            const int den =
                channels * n +
                ((channels == 2 && n > 2 && !dual_stereo && j < intensity) ? 1 : 0);
            const int nclogn = den * (celt::kLogN400[j] + log_m);
            int offset = (nclogn >> 1) - den * kFineOffset;
            if (n == 2) offset += den << kBitRes >> 2;

            if (bits[j] + offset < den * 2 << kBitRes) {
                offset += nclogn >> 2;
            } else if (bits[j] + offset < den * 3 << kBitRes) {
                offset += nclogn >> 3;
            }

            ebits[j] = MaxI(0, (bits[j] + offset + (den << (kBitRes - 1))) / (den << kBitRes));
            if (channels * ebits[j] > (bits[j] >> kBitRes)) {
                ebits[j] = bits[j] >> stereo >> kBitRes;
            }
            ebits[j] = MinI(ebits[j], kMaxFineBits);
            fine_priority[j] = (ebits[j] * (den << kBitRes) >= bits[j] + offset) ? 1 : 0;
            bits[j] -= channels * ebits[j] << kBitRes;
        } else {
            excess = MaxI(0, bits[j] - (channels << kBitRes));
            bits[j] -= excess;
            ebits[j] = 0;
            fine_priority[j] = 1;
        }

        if (excess > 0) {
            const int extra_fine = MinI(excess >> (stereo + kBitRes), kMaxFineBits - ebits[j]);
            ebits[j] += extra_fine;
            const int extra_bits = extra_fine * channels << kBitRes;
            fine_priority[j] = (extra_bits >= excess - balance) ? 1 : 0;
            excess -= extra_bits;
        }
        balance = excess;
    }

    out_balance = balance;

    for (; j < end; ++j) {
        ebits[j] = bits[j] >> stereo >> kBitRes;
        bits[j] = 0;
        fine_priority[j] = (ebits[j] < 1) ? 1 : 0;
    }

    return coded_bands;
}

int ComputeAllocation(int start, int end, const std::vector<int>& offsets,
                      const std::vector<int>& cap, int alloc_trim, int& intensity,
                      int& dual_stereo, int total, int& balance, std::vector<int>& pulses,
                      std::vector<int>& ebits, std::vector<int>& fine_priority, int channels,
                      int lm, RangeDecoder& dec) {
    total = MaxI(total, 0);
    const int len = kCeltBandCount;
    int skip_start = start;

    const int skip_rsv = total >= (1 << kBitRes) ? (1 << kBitRes) : 0;
    total -= skip_rsv;
    int intensity_rsv = 0;
    int dual_stereo_rsv = 0;
    if (channels == 2) {
        intensity_rsv = kLog2FracTable[end - start];
        if (intensity_rsv > total) {
            intensity_rsv = 0;
        } else {
            total -= intensity_rsv;
            dual_stereo_rsv = total >= (1 << kBitRes) ? (1 << kBitRes) : 0;
            total -= dual_stereo_rsv;
        }
    }

    std::vector<int> bits1(static_cast<size_t>(len), 0);
    std::vector<int> bits2(static_cast<size_t>(len), 0);
    std::vector<int> thresh(static_cast<size_t>(len), 0);
    std::vector<int> trim_offset(static_cast<size_t>(len), 0);

    for (int j = start; j < end; ++j) {
        const int width = celt::kEband5ms[j + 1] - celt::kEband5ms[j];
        thresh[j] = MaxI(channels << kBitRes, (3 * width << lm << kBitRes) >> 4);
        trim_offset[j] =
            channels * width * (alloc_trim - 5 - lm) * (end - j - 1) * (1 << (lm + kBitRes)) >> 6;
        if ((width << lm) == 1) trim_offset[j] -= channels << kBitRes;
    }

    int lo = 1;
    int hi = kAllocVectors - 1;
    do {
        int done = 0;
        int psum = 0;
        const int mid = (lo + hi) >> 1;
        for (int j = end; j-- > start;) {
            const int n = celt::kEband5ms[j + 1] - celt::kEband5ms[j];
            int bitsj = channels * n * celt::kBandAllocation[mid * len + j] << lm >> 2;
            if (bitsj > 0) bitsj = MaxI(0, bitsj + trim_offset[j]);
            bitsj += offsets[j];
            if (bitsj >= thresh[j] || done) {
                done = 1;
                psum += MinI(bitsj, cap[j]);
            } else if (bitsj >= channels << kBitRes) {
                psum += channels << kBitRes;
            }
        }
        if (psum > total) {
            hi = mid - 1;
        } else {
            lo = mid + 1;
        }
    } while (lo <= hi);
    hi = lo;
    --lo;

    for (int j = start; j < end; ++j) {
        const int n = celt::kEband5ms[j + 1] - celt::kEband5ms[j];
        int bits1j = channels * n * celt::kBandAllocation[lo * len + j] << lm >> 2;
        int bits2j = hi >= kAllocVectors
                         ? cap[j]
                         : channels * n * celt::kBandAllocation[hi * len + j] << lm >> 2;
        if (bits1j > 0) bits1j = MaxI(0, bits1j + trim_offset[j]);
        if (bits2j > 0) bits2j = MaxI(0, bits2j + trim_offset[j]);
        if (lo > 0) bits1j += offsets[j];
        bits2j += offsets[j];
        if (offsets[j] > 0) skip_start = j;
        bits2j = MaxI(0, bits2j - bits1j);
        bits1[j] = bits1j;
        bits2[j] = bits2j;
    }

    return InterpBits2Pulses(start, end, skip_start, bits1, bits2, thresh, cap, total, balance,
                             skip_rsv, intensity, intensity_rsv, dual_stereo, dual_stereo_rsv,
                             pulses, ebits, fine_priority, channels, lm, dec);
}

// ---- PVQ band decoder --------------------------------------------------------

unsigned QuantBand(int band, float* x, float* y, int n, int b, int spread, int blocks,
                   int intensity, int tf_change, float* lowband, RangeDecoder& dec,
                   int& remaining_bits, int lm, float* lowband_out, int level, uint32_t& seed,
                   float gain, float* lowband_scratch, int fill) {
    const bool stereo = (y != nullptr);
    const int n0 = n;
    const int b0_initial = blocks;
    int recombine = 0;
    int time_divide = 0;
    int inv = 0;
    float mid = 0.0f;
    float side = 0.0f;
    const bool long_blocks = blocks == 1;
    unsigned cm = 0;

    // One coefficient: the only thing the frame can say is its sign.
    if (n == 1) {
        float* channel_x = x;
        for (int c = 0; c < 1 + (stereo ? 1 : 0); ++c) {
            int sign = 0;
            if (remaining_bits >= 1 << kBitRes) {
                sign = static_cast<int>(dec.DecodeBits(1));
                remaining_bits -= 1 << kBitRes;
                b -= 1 << kBitRes;
            }
            channel_x[0] = sign ? -1.0f : 1.0f;
            channel_x = y;
        }
        if (lowband_out != nullptr) lowband_out[0] = x[0];
        return 1;
    }

    int n_b = n / blocks;
    int n_b0 = n_b;

    if (!stereo && level == 0) {
        if (tf_change > 0) recombine = tf_change;

        if (lowband != nullptr && (recombine || ((n_b & 1) == 0 && tf_change < 0) || b0_initial > 1)) {
            for (int j = 0; j < n; ++j) lowband_scratch[j] = lowband[j];
            lowband = lowband_scratch;
        }

        for (int k = 0; k < recombine; ++k) {
            Haar1(x, n >> k, 1 << k);
            if (lowband != nullptr) Haar1(lowband, n >> k, 1 << k);
            fill = kBitInterleaveTable[fill & 0xF] | kBitInterleaveTable[fill >> 4] << 2;
        }
        blocks >>= recombine;
        n_b <<= recombine;

        while ((n_b & 1) == 0 && tf_change < 0) {
            Haar1(x, n_b, blocks);
            if (lowband != nullptr) Haar1(lowband, n_b, blocks);
            fill |= fill << blocks;
            blocks <<= 1;
            n_b >>= 1;
            ++time_divide;
            ++tf_change;
        }
        n_b0 = n_b;

        if (blocks > 1) {
            DeinterleaveHadamard(x, n_b >> recombine, blocks << recombine, long_blocks);
            if (lowband != nullptr) {
                DeinterleaveHadamard(lowband, n_b >> recombine, blocks << recombine, long_blocks);
            }
        }
    }

    const int b0 = blocks;

    // Past this many bits one code word per band stops being able to spend them
    // usefully, so the band is split in two.
    if (!stereo && lm != -1 && b > celt::CacheMaxBits(band, lm) + 12 && n > 2) {
        n >>= 1;
        y = x + n;
        lm -= 1;
        if (blocks == 1) fill = (fill & 1) | (fill << 1);
        blocks = (blocks + 1) >> 1;
    }

    if (y != nullptr) {
        int itheta = 0;
        int mbits;
        int sbits;
        int delta;
        int qalloc;
        const int pulse_cap = celt::kLogN400[band] + lm * (1 << kBitRes);
        const int offset =
            (pulse_cap >> 1) - (stereo && n == 2 ? kQThetaOffsetTwoPhase : kQThetaOffset);
        int qn = ComputeQn(n, b, offset, pulse_cap, stereo ? 1 : 0);
        if (stereo && band >= intensity) qn = 1;

        const uint32_t tell = dec.TellFrac();
        if (qn != 1) {
            if (stereo && n > 2) {
                // Step distribution: flat up to the half-way angle, then a
                // single unit per step (RFC 6716 section 4.3.4).
                const int p0 = 3;
                const int x0 = qn / 2;
                const int ft = p0 * (x0 + 1) + x0;
                const int fs = static_cast<int>(dec.Decode(static_cast<uint32_t>(ft)));
                int symbol;
                if (fs < (x0 + 1) * p0) {
                    symbol = fs / p0;
                } else {
                    symbol = x0 + 1 + (fs - (x0 + 1) * p0);
                }
                const uint32_t fl = symbol <= x0 ? static_cast<uint32_t>(p0 * symbol)
                                                 : static_cast<uint32_t>((symbol - 1 - x0) +
                                                                         (x0 + 1) * p0);
                const uint32_t fh = symbol <= x0 ? static_cast<uint32_t>(p0 * (symbol + 1))
                                                 : static_cast<uint32_t>((symbol - x0) +
                                                                         (x0 + 1) * p0);
                dec.Update(fl, fh, static_cast<uint32_t>(ft));
                itheta = symbol;
            } else if (b0 > 1 || stereo) {
                itheta = static_cast<int>(dec.DecodeUInt(static_cast<uint32_t>(qn + 1)));
            } else {
                const uint32_t ft = static_cast<uint32_t>(((qn >> 1) + 1) * ((qn >> 1) + 1));
                const uint32_t fm = dec.Decode(ft);
                int fl;
                int fs;
                if (fm < static_cast<uint32_t>((qn >> 1) * ((qn >> 1) + 1) >> 1)) {
                    itheta = static_cast<int>((Isqrt32(8 * fm + 1) - 1) >> 1);
                    fs = itheta + 1;
                    fl = itheta * (itheta + 1) >> 1;
                } else {
                    itheta = static_cast<int>(
                        (2 * (qn + 1) - Isqrt32(8 * (ft - fm - 1) + 1)) >> 1);
                    fs = qn + 1 - itheta;
                    fl = static_cast<int>(ft) - ((qn + 1 - itheta) * (qn + 2 - itheta) >> 1);
                }
                dec.Update(static_cast<uint32_t>(fl), static_cast<uint32_t>(fl + fs), ft);
            }
            itheta = static_cast<int>(static_cast<int32_t>(itheta) * 16384 / qn);
        } else if (stereo) {
            if (b > 2 << kBitRes && remaining_bits > 2 << kBitRes) {
                inv = dec.DecodeBitLogp(2) ? 1 : 0;
            }
            itheta = 0;
        }

        qalloc = static_cast<int>(dec.TellFrac()) - static_cast<int>(tell);
        b -= qalloc;
        const int orig_fill = fill;

        int imid = 0;
        int iside = 0;
        if (itheta == 0) {
            imid = 32767;
            iside = 0;
            fill &= (1 << blocks) - 1;
            delta = -16384;
        } else if (itheta == 16384) {
            imid = 0;
            iside = 32767;
            fill &= ((1 << blocks) - 1) << blocks;
            delta = 16384;
        } else {
            imid = BitexactCos(static_cast<int16_t>(itheta));
            iside = BitexactCos(static_cast<int16_t>(16384 - itheta));
            delta = FracMul16((n - 1) << 7, BitexactLog2Tan(iside, imid));
        }

        mid = (1.0f / 32768.0f) * static_cast<float>(imid);
        side = (1.0f / 32768.0f) * static_cast<float>(iside);

        if (n == 2 && stereo) {
            // Mid and side are orthogonal here, so one bit carries the side.
            int sbits_sign = 0;
            mbits = b;
            sbits = 0;
            if (itheta != 0 && itheta != 16384) sbits = 1 << kBitRes;
            mbits -= sbits;
            const bool side_first = itheta > 8192;
            remaining_bits -= qalloc + sbits;

            float* x2 = side_first ? y : x;
            float* y2 = side_first ? x : y;
            if (sbits) sbits_sign = static_cast<int>(dec.DecodeBits(1));
            const int sign = 1 - 2 * sbits_sign;
            cm = QuantBand(band, x2, nullptr, n, mbits, spread, blocks, intensity, tf_change,
                           lowband, dec, remaining_bits, lm, lowband_out, level, seed, gain,
                           lowband_scratch, orig_fill);
            y2[0] = -static_cast<float>(sign) * x2[1];
            y2[1] = static_cast<float>(sign) * x2[0];

            x[0] *= mid;
            x[1] *= mid;
            y[0] *= side;
            y[1] *= side;
            float tmp = x[0];
            x[0] = tmp - y[0];
            y[0] = tmp + y[0];
            tmp = x[1];
            x[1] = tmp - y[1];
            y[1] = tmp + y[1];
        } else {
            float* next_lowband2 = nullptr;
            float* next_lowband_out1 = nullptr;
            int next_level = 0;

            if (b0 > 1 && !stereo && (itheta & 0x3fff)) {
                if (itheta > 8192) {
                    delta -= delta >> (4 - lm);
                } else {
                    delta = MinI(0, delta + (n << kBitRes >> (5 - lm)));
                }
            }
            mbits = MaxI(0, MinI(b, (b - delta) / 2));
            sbits = b - mbits;
            remaining_bits -= qalloc;

            if (lowband != nullptr && !stereo) next_lowband2 = lowband + n;
            if (stereo) {
                next_lowband_out1 = lowband_out;
            } else {
                next_level = level + 1;
            }

            int rebalance = remaining_bits;
            if (mbits >= sbits) {
                cm = QuantBand(band, x, nullptr, n, mbits, spread, blocks, intensity, tf_change,
                               lowband, dec, remaining_bits, lm, next_lowband_out1, next_level,
                               seed, stereo ? 1.0f : gain * mid, lowband_scratch, fill);
                rebalance = mbits - (rebalance - remaining_bits);
                if (rebalance > 3 << kBitRes && itheta != 0) {
                    sbits += rebalance - (3 << kBitRes);
                }
                cm |= QuantBand(band, y, nullptr, n, sbits, spread, blocks, intensity, tf_change,
                                next_lowband2, dec, remaining_bits, lm, nullptr, next_level, seed,
                                gain * side, nullptr, fill >> blocks)
                      << ((b0 >> 1) & (stereo ? 0 : -1));
            } else {
                cm = QuantBand(band, y, nullptr, n, sbits, spread, blocks, intensity, tf_change,
                               next_lowband2, dec, remaining_bits, lm, nullptr, next_level, seed,
                               gain * side, nullptr, fill >> blocks)
                     << ((b0 >> 1) & (stereo ? 0 : -1));
                rebalance = sbits - (rebalance - remaining_bits);
                if (rebalance > 3 << kBitRes && itheta != 16384) {
                    mbits += rebalance - (3 << kBitRes);
                }
                cm |= QuantBand(band, x, nullptr, n, mbits, spread, blocks, intensity, tf_change,
                                lowband, dec, remaining_bits, lm, next_lowband_out1, next_level,
                                seed, stereo ? 1.0f : gain * mid, lowband_scratch, fill);
            }
        }
    } else {
        const int q = celt::BitsToPulses(band, lm, b);
        int curr_bits = celt::PulsesToBits(band, lm, q);
        remaining_bits -= curr_bits;
        int quant = q;
        while (remaining_bits < 0 && quant > 0) {
            remaining_bits += curr_bits;
            --quant;
            curr_bits = celt::PulsesToBits(band, lm, quant);
            remaining_bits -= curr_bits;
        }

        if (quant != 0) {
            const int k = celt::GetPulses(quant);
            cm = AlgUnquant(x, n, k, spread, blocks, dec, gain);
        } else {
            const unsigned cm_mask = (1u << blocks) - 1u;
            fill &= static_cast<int>(cm_mask);
            if (fill == 0) {
                for (int j = 0; j < n; ++j) x[j] = 0.0f;
            } else {
                if (lowband == nullptr) {
                    for (int j = 0; j < n; ++j) {
                        seed = Lcg(seed);
                        x[j] = static_cast<float>(static_cast<int32_t>(seed) >> 20);
                    }
                    cm = cm_mask;
                } else {
                    for (int j = 0; j < n; ++j) {
                        seed = Lcg(seed);
                        const float tmp = 1.0f / 256.0f;
                        x[j] = lowband[j] + ((seed & 0x8000) ? tmp : -tmp);
                    }
                    cm = static_cast<unsigned>(fill);
                }
                RenormaliseVector(x, n, gain);
            }
        }
    }

    if (stereo) {
        if (n != 2) {
            // Merge mid and side back into left and right (RFC 6716 section
            // 4.3.4): the two are orthogonal, so the split is a rotation.
            float xp = 0.0f;
            float sd = 0.0f;
            for (int j = 0; j < n; ++j) {
                xp += x[j] * y[j];
                sd += y[j] * y[j];
            }
            xp *= mid;
            const float mid2 = 0.5f * mid;
            const float el = mid2 * mid2 + sd - 2.0f * xp;
            const float er = mid2 * mid2 + sd + 2.0f * xp;
            if (er < 6e-4f || el < 6e-4f) {
                for (int j = 0; j < n; ++j) y[j] = x[j];
            } else {
                const float lgain = 1.0f / std::sqrt(el);
                const float rgain = 1.0f / std::sqrt(er);
                for (int j = 0; j < n; ++j) {
                    const float l = mid * x[j];
                    const float r = y[j];
                    x[j] = lgain * (l - r);
                    y[j] = rgain * (l + r);
                }
            }
        }
        if (inv) {
            for (int j = 0; j < n; ++j) y[j] = -y[j];
        }
    } else if (level == 0) {
        if (b0 > 1) {
            InterleaveHadamard(x, n_b >> recombine, b0 << recombine, long_blocks);
        }

        n_b = n_b0;
        blocks = b0;
        for (int k = 0; k < time_divide; ++k) {
            blocks >>= 1;
            n_b <<= 1;
            cm |= cm >> blocks;
            Haar1(x, n_b, blocks);
        }

        for (int k = 0; k < recombine; ++k) {
            cm = kBitDeinterleaveTable[cm];
            Haar1(x, n0 >> k, 1 << k);
        }
        blocks <<= recombine;

        if (lowband_out != nullptr) {
            const float scale = std::sqrt(static_cast<float>(n0));
            for (int j = 0; j < n0; ++j) lowband_out[j] = scale * x[j];
        }
        cm &= static_cast<unsigned>((1 << blocks) - 1);
    }
    return cm;
}

void QuantAllBands(float* x_all, float* y_all, std::vector<unsigned char>& collapse_masks,
                   const int* pulses, int short_blocks, int spread, int dual_stereo,
                   int intensity, const std::vector<int>& tf_res, int total_bits, int balance,
                   RangeDecoder& dec, int lm, int coded_bands, uint32_t& seed) {
    const int channels = (y_all != nullptr) ? 2 : 1;
    const int m = 1 << lm;
    int blocks = short_blocks != 0 ? m : 1;
    const int start = 0;
    const int end = kCeltBandCount;

    // The folding memory: unit-norm coefficients of the bands already decoded,
    // kept so later bands can be filled from them.
    const int norm_len = static_cast<int>(celt::kEband5ms[kCeltBandCount]);
    std::vector<float> norm(static_cast<size_t>(2) * m * norm_len, 0.0f);
    float* norm2 = norm.data() + m * norm_len;
    std::vector<float> lowband_scratch(
        static_cast<size_t>(m) * (celt::kEband5ms[kCeltBandCount] - celt::kEband5ms[kCeltBandCount - 1]),
        0.0f);

    int lowband_offset = 0;
    bool update_lowband = true;
    for (int i = start; i < end; ++i) {
        float* x = x_all + static_cast<size_t>(m) * celt::kEband5ms[i];
        float* y = (y_all != nullptr) ? y_all + static_cast<size_t>(m) * celt::kEband5ms[i] : nullptr;
        const int n = m * celt::kEband5ms[i + 1] - m * celt::kEband5ms[i];
        const int tell = static_cast<int>(dec.TellFrac());

        if (i != start) balance -= tell;
        int remaining_bits = total_bits - tell - 1;
        int b;
        if (i <= coded_bands - 1) {
            const int curr_balance = balance / MinI(3, coded_bands - i);
            b = MaxI(0, MinI(16383, MinI(remaining_bits + 1, pulses[i] + curr_balance)));
        } else {
            b = 0;
        }

        int effective_lowband = -1;
        if (m * celt::kEband5ms[i] - n >= m * celt::kEband5ms[start] &&
            (update_lowband || lowband_offset == 0)) {
            lowband_offset = i;
        }

        const int tf_change = tf_res[i];

        unsigned x_cm;
        unsigned y_cm;
        if (lowband_offset != 0 &&
            (spread != celt::kSpreadAggressive || blocks > 1 || tf_change < 0)) {
            effective_lowband =
                MaxI(m * celt::kEband5ms[start], m * celt::kEband5ms[lowband_offset] - n);
            int fold_start = lowband_offset;
            while (m * celt::kEband5ms[--fold_start] > effective_lowband) {
            }
            int fold_end = lowband_offset - 1;
            while (m * celt::kEband5ms[++fold_end] < effective_lowband + n) {
            }
            x_cm = 0;
            y_cm = 0;
            int fold_i = fold_start;
            do {
                x_cm |= collapse_masks[static_cast<size_t>(fold_i * channels + 0)];
                y_cm |= collapse_masks[static_cast<size_t>(fold_i * channels + channels - 1)];
            } while (++fold_i < fold_end);
        } else {
            x_cm = (1u << blocks) - 1u;
            y_cm = x_cm;
        }

        if (dual_stereo && i == intensity) {
            // Switch off dual stereo to do intensity.
            dual_stereo = 0;
            for (int j = m * celt::kEband5ms[start]; j < m * celt::kEband5ms[i]; ++j) {
                norm[j] = 0.5f * (norm[j] + norm2[j]);
            }
        }
        if (dual_stereo) {
            x_cm = QuantBand(i, x, nullptr, n, b / 2, spread, blocks, intensity, tf_change,
                             effective_lowband != -1 ? norm.data() + effective_lowband : nullptr,
                             dec, remaining_bits, lm, norm.data() + m * celt::kEband5ms[i], 0,
                             seed, 1.0f, lowband_scratch.data(), static_cast<int>(x_cm));
            y_cm = QuantBand(i, y, nullptr, n, b / 2, spread, blocks, intensity, tf_change,
                             effective_lowband != -1 ? norm2 + effective_lowband : nullptr, dec,
                             remaining_bits, lm, norm2 + m * celt::kEband5ms[i], 0, seed, 1.0f,
                             lowband_scratch.data(), static_cast<int>(y_cm));
        } else {
            x_cm = QuantBand(i, x, y, n, b, spread, blocks, intensity, tf_change,
                             effective_lowband != -1 ? norm.data() + effective_lowband : nullptr,
                             dec, remaining_bits, lm, norm.data() + m * celt::kEband5ms[i], 0,
                             seed, 1.0f, lowband_scratch.data(), static_cast<int>(x_cm | y_cm));
            y_cm = x_cm;
        }
        collapse_masks[static_cast<size_t>(i * channels + 0)] = static_cast<unsigned char>(x_cm);
        collapse_masks[static_cast<size_t>(i * channels + channels - 1)] =
            static_cast<unsigned char>(y_cm);
        balance += pulses[i] + tell;
        update_lowband = b > (n << kBitRes);
    }
}

// ---- inverse MDCT ------------------------------------------------------------

int SmallestFactor(int n) {
    if ((n & 1) == 0) return 2;
    for (int p = 3; p * p <= n; p += 2) {
        if (n % p == 0) return p;
    }
    return n;
}

// One twiddle table per transform length, built once and reused; the tables
// are per thread so a decoder running on several threads needs no lock.
const std::complex<float>* Twiddles(int n) {
    thread_local std::unordered_map<int, std::vector<std::complex<float>>> cache;
    auto it = cache.find(n);
    if (it == cache.end()) {
        std::vector<std::complex<float>> table(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            const double phase = -2.0 * kPiD * static_cast<double>(i) / static_cast<double>(n);
            table[static_cast<size_t>(i)] = std::complex<float>(
                static_cast<float>(std::cos(phase)), static_cast<float>(std::sin(phase)));
        }
        it = cache.emplace(n, std::move(table)).first;
    }
    return it->second.data();
}

// Radix-decomposed forward DFT: `src` holds n inputs spaced `stride` apart.
void FftRec(const std::complex<float>* src, std::complex<float>* dst, int n, int stride) {
    if (n <= 1) {
        dst[0] = src[0];
        return;
    }
    const int r = SmallestFactor(n);
    const int m = n / r;
    std::vector<std::complex<float>> sub(static_cast<size_t>(r) * static_cast<size_t>(m));
    std::vector<std::complex<float>> input(static_cast<size_t>(m));
    for (int q = 0; q < r; ++q) {
        for (int t = 0; t < m; ++t) input[static_cast<size_t>(t)] = src[(q + r * t) * stride];
        FftRec(input.data(), sub.data() + static_cast<size_t>(q) * static_cast<size_t>(m), m, 1);
    }

    const std::complex<float>* tw = Twiddles(n);
    for (int j = 0; j < m; ++j) {
        for (int s = 0; s < r; ++s) {
            std::complex<float> sum(0.0f, 0.0f);
            for (int q = 0; q < r; ++q) {
                const int index = (q * j + q * m * s) % n;
                sum += sub[static_cast<size_t>(q) * static_cast<size_t>(m) + static_cast<size_t>(j)] *
                       tw[index];
            }
            dst[j + m * s] = sum;
        }
    }
}

// The inverse MDCT of `bins` coefficients, through a 4N-point DFT of the odd
// bins: x[n] = (2/N) Re{ FFT(conj Z)[n] } with
// Z[2k+1] = X[k] * exp(i * pi * (2k+1)(N+1)/(4N)).
void Imdct(const float* spectrum, int bins, float* out) {
    const int length = 4 * bins;
    std::vector<std::complex<float>> input(static_cast<size_t>(length));
    for (int k = 0; k < bins; ++k) {
        const int m = 2 * k + 1;
        const double phase = -kPiD * static_cast<double>(m) * (bins + 1) / (4.0 * bins);
        input[static_cast<size_t>(m)] = std::complex<float>(
            static_cast<float>(spectrum[k] * std::cos(phase)),
            static_cast<float>(spectrum[k] * std::sin(phase)));
    }
    std::vector<std::complex<float>> output(static_cast<size_t>(length));
    FftRec(input.data(), output.data(), length, 1);

    const float scale = 2.0f / static_cast<float>(bins);
    for (int n = 0; n < 2 * bins; ++n) {
        out[n] = scale * output[static_cast<size_t>(n)].real();
    }
}

// The synthesis window: the RFC's 120-sample window on the rising edge, a flat
// middle, and the mirrored window on the falling edge. Consecutive frames
// overlap by 120 samples, where the two slopes are power-complementary.
void BuildWindow(int samples, std::vector<float>& window) {
    window.assign(static_cast<size_t>(2 * samples), 0.0f);
    for (int n = 0; n < kCeltOverlap && n < samples; ++n) {
        window[static_cast<size_t>(n)] = celt::kWindow[n];
    }
    for (int n = kCeltOverlap; n < samples; ++n) {
        window[static_cast<size_t>(n)] = 1.0f;
    }
    for (int n = 0; n < kCeltOverlap && n < samples; ++n) {
        window[static_cast<size_t>(samples + n)] = celt::kWindow[kCeltOverlap - 1 - n];
    }
}

float DbToPower(float db) { return std::pow(10.0f, db * 0.1f); }

}  // namespace

// ---- CeltDecoder -------------------------------------------------------------

CeltDecoder::CeltDecoder(uint32_t channels, uint32_t sample_rate)
    : channels_(channels == 2 ? 2 : 1), sample_rate_(sample_rate) {
    Reset();
}

void CeltDecoder::Reset() {
    state_.assign(channels_, ChannelState{});
    for (auto& channel : state_) {
        channel.energy.assign(kCeltBands, -28.0f);
        channel.energy_prev.assign(kCeltBands, -28.0f);
        channel.energy_prev2.assign(kCeltBands, -28.0f);
        channel.tail.clear();
    }
    band_energy_db_.assign(kCeltBands, -28.0f);
    spectrum_.clear();
    last_pulses_.assign(kCeltBands, 0);
    last_fine_bits_.assign(kCeltBands, 0);
    collapse_masks_.clear();
    rng_ = 0;
    postfilter_period_ = 0;
    postfilter_gain_ = 0.0f;
    last_ = CeltFrameInfo{};
}

float CeltDecoder::peak_band_db() const {
    float peak = -200.0f;
    for (float db : band_energy_db_) peak = std::max(peak, db);
    return peak;
}

void CeltDecoder::DecodeCoarseEnergy(RangeDecoder& rd, int lm, int channels, int intra,
                                     uint32_t budget_bits) {
    const float coef = intra ? 0.0f : celt::kPredCoef[lm];
    const float beta = intra ? celt::kBetaIntra : celt::kBetaCoef[lm];
    const uint8_t* model = celt::kEProbModel[lm][intra];
    float prev[2] = {0.0f, 0.0f};
    const int budget = static_cast<int>(budget_bits);

    for (int i = 0; i < kCeltBandCount; ++i) {
        for (int c = 0; c < channels; ++c) {
            const int tell = static_cast<int>(rd.Tell());
            int qi;
            if (budget - tell >= 15) {
                const int pi = 2 * MinI(i, 20);
                qi = rd.Laplace(static_cast<uint32_t>(model[pi]) << 7,
                                static_cast<uint32_t>(model[pi + 1]) << 6);
            } else if (budget - tell >= 2) {
                qi = static_cast<int>(rd.DecodeICDF(kSmallEnergyIcdf, 2));
                qi = (qi >> 1) ^ -(qi & 1);
            } else if (budget - tell >= 1) {
                qi = rd.DecodeBitLogp(1) ? -1 : 0;
            } else {
                qi = -1;
            }

            const float q = static_cast<float>(qi);
            std::vector<float>& energy = state_[static_cast<size_t>(c)].energy;
            energy[static_cast<size_t>(i)] = std::max(-9.0f, energy[static_cast<size_t>(i)]);
            energy[static_cast<size_t>(i)] = coef * energy[static_cast<size_t>(i)] + prev[c] + q;
            prev[c] = prev[c] + q - beta * q;
        }
    }
}

void CeltDecoder::DecodeFineEnergy(RangeDecoder& rd, int channels,
                                   const std::vector<int>& fine_bits) {
    for (int i = 0; i < kCeltBandCount; ++i) {
        const int bits = fine_bits[static_cast<size_t>(i)];
        if (bits <= 0) continue;
        for (int c = 0; c < channels; ++c) {
            const uint32_t q2 = rd.DecodeBits(static_cast<uint32_t>(bits));
            const float offset =
                (static_cast<float>(q2) + 0.5f) * static_cast<float>(1 << (14 - bits)) *
                    (1.0f / 16384.0f) -
                0.5f;
            state_[static_cast<size_t>(c)].energy[static_cast<size_t>(i)] += offset;
        }
    }
}

void CeltDecoder::FinaliseEnergy(RangeDecoder& rd, int channels, const std::vector<int>& fine_bits,
                                 const std::vector<int>& fine_priority, int bits_left) {
    for (int prio = 0; prio < 2; ++prio) {
        for (int i = 0; i < kCeltBandCount && bits_left >= channels; ++i) {
            if (fine_bits[static_cast<size_t>(i)] >= kMaxFineBits ||
                fine_priority[static_cast<size_t>(i)] != prio) {
                continue;
            }
            for (int c = 0; c < channels; ++c) {
                const uint32_t q2 = rd.DecodeBits(1);
                const float offset = (static_cast<float>(q2) - 0.5f) *
                                     static_cast<float>(1 << (14 - fine_bits[static_cast<size_t>(i)] - 1)) *
                                     (1.0f / 16384.0f);
                state_[static_cast<size_t>(c)].energy[static_cast<size_t>(i)] += offset;
                --bits_left;
            }
        }
    }
}

void CeltDecoder::DecodeBands(RangeDecoder& rd, int lm, int short_blocks, int spread,
                              int dual_stereo, int intensity, const std::vector<int>& tf_res,
                              const std::vector<int>& pulses, int total_bits, int balance,
                              int coded_bands) {
    const int channels = static_cast<int>(channels_);
    const int bins = (1 << lm) * static_cast<int>(kCeltShortMdct);

    collapse_masks_.assign(static_cast<size_t>(channels) * kCeltBandCount, 0);
    QuantAllBands(spectrum_.data(), channels == 2 ? spectrum_.data() + bins : nullptr,
                  collapse_masks_, pulses.data(), short_blocks, spread, dual_stereo, intensity,
                  tf_res, total_bits, balance, rd, lm, coded_bands, rng_);
}

bool CeltDecoder::DecodeFrame(RangeDecoder& rd, uint32_t frame_samples, float* out_interleaved,
                              uint32_t out_frames) {
    if (out_interleaved == nullptr || frame_samples == 0 || out_frames < frame_samples) return false;
    if (frame_samples % static_cast<uint32_t>(kCeltShortMdct) != 0) return false;

    int lm = 0;
    while ((static_cast<uint32_t>(kCeltShortMdct) << lm) < frame_samples) ++lm;
    if ((static_cast<uint32_t>(kCeltShortMdct) << lm) != frame_samples || lm > kCeltMaxLm) {
        return false;
    }

    const int channels = static_cast<int>(channels_);
    const int total_bytes = static_cast<int>(rd.Size());
    const uint32_t total_bits = static_cast<uint32_t>(total_bytes) * 8u;
    const int m = 1 << lm;

    last_ = CeltFrameInfo{};
    last_pulses_.assign(kCeltBandCount, 0);
    last_fine_bits_.assign(kCeltBandCount, 0);
    spectrum_.assign(static_cast<size_t>(channels) * frame_samples, 0.0f);

    uint32_t tell = rd.Tell();
    bool silence = false;
    if (tell >= total_bits) {
        silence = true;
    } else if (tell == 1) {
        silence = rd.DecodeBitLogp(15);
    }
    if (silence) {
        rd.AdvanceTell(total_bits);
        tell = total_bits;
    }
    last_.silence = silence;

    float postfilter_gain = 0.0f;
    int postfilter_pitch = 0;
    tell = rd.Tell();
    if (tell + 16 <= total_bits) {
        if (rd.DecodeBitLogp(1)) {
            // The octave is one of six, so the pitch lag stays under six times
            // the shortest period and the raw read is at most nine bits.
            const int octave = static_cast<int>(rd.DecodeUInt(6));
            postfilter_pitch = (16 << octave) +
                               static_cast<int>(rd.DecodeBits(static_cast<uint32_t>(4 + octave))) -
                               1;
            const int qg = static_cast<int>(rd.DecodeBits(3));
            if (rd.Tell() + 2 <= total_bits) {
                (void)rd.DecodeICDF(celt::kTapsetIcdf, 2);
            }
            postfilter_gain = 0.09375f * static_cast<float>(qg + 1);
        }
        tell = rd.Tell();
    }

    int is_transient = 0;
    if (lm > 0 && tell + 3 <= total_bits) {
        is_transient = rd.DecodeBitLogp(3) ? 1 : 0;
        tell = rd.Tell();
    }
    const int short_blocks = is_transient ? m : 0;

    const int intra = (tell + 3 <= total_bits) ? (rd.DecodeBitLogp(3) ? 1 : 0) : 0;

    DecodeCoarseEnergy(rd, lm, channels, intra, total_bits);

    std::vector<int> tf_res(kCeltBandCount, 0);
    TfDecode(0, kCeltBandCount, is_transient, tf_res, lm, rd);

    tell = rd.Tell();
    int spread = celt::kSpreadNormal;
    if (tell + 4 <= total_bits) {
        spread = static_cast<int>(rd.DecodeICDF(celt::kSpreadIcdf, 5));
    }

    const celt::PulseCache& cache = celt::PulseCacheFor48k();
    std::vector<int> cap(kCeltBandCount, 0);
    for (int i = 0; i < kCeltBandCount; ++i) {
        const int n = (celt::kEband5ms[i + 1] - celt::kEband5ms[i]) << lm;
        cap[static_cast<size_t>(i)] =
            (cache.caps[static_cast<size_t>(kCeltBandCount * (2 * lm + channels - 1) + i)] + 64) *
            channels * n >> 2;
    }

    uint32_t total_frac = static_cast<uint32_t>(total_bytes) * 8u * 8u;
    uint32_t tell_frac = rd.TellFrac();
    std::vector<int> offsets(kCeltBandCount, 0);
    int dynalloc_logp = 6;
    for (int i = 0; i < kCeltBandCount; ++i) {
        const int width = channels * (celt::kEband5ms[i + 1] - celt::kEband5ms[i]) << lm;
        const int quanta = MinI(width << kBitRes, MaxI(6 << kBitRes, width));
        int dynalloc_loop_logp = dynalloc_logp;
        int boost = 0;
        while (static_cast<int64_t>(tell_frac) + (dynalloc_loop_logp << kBitRes) <
                   static_cast<int64_t>(total_frac) &&
               boost < cap[static_cast<size_t>(i)]) {
            const int flag = rd.DecodeBitLogp(static_cast<uint32_t>(dynalloc_loop_logp)) ? 1 : 0;
            tell_frac = rd.TellFrac();
            if (!flag) break;
            boost += quanta;
            total_frac -= static_cast<uint32_t>(quanta);
            dynalloc_loop_logp = 1;
        }
        offsets[static_cast<size_t>(i)] = boost;
        if (boost > 0) dynalloc_logp = MaxI(2, dynalloc_logp - 1);
    }

    const int alloc_trim =
        (static_cast<int64_t>(tell_frac) + (6 << kBitRes) <= static_cast<int64_t>(total_frac))
            ? static_cast<int>(rd.DecodeICDF(celt::kTrimIcdf, 7))
            : 5;

    int bits = (total_bytes * 8) << kBitRes;
    bits -= static_cast<int>(rd.TellFrac());
    bits -= 1;
    const int anti_collapse_rsv =
        (is_transient != 0 && lm >= 2 && bits >= ((lm + 2) << kBitRes)) ? (1 << kBitRes) : 0;
    bits -= anti_collapse_rsv;

    std::vector<int> pulses(kCeltBandCount, 0);
    std::vector<int> fine_bits(kCeltBandCount, 0);
    std::vector<int> fine_priority(kCeltBandCount, 0);
    int intensity = 0;
    int dual_stereo = 0;
    int balance = 0;
    const int coded_bands =
        ComputeAllocation(0, kCeltBandCount, offsets, cap, alloc_trim, intensity, dual_stereo, bits,
                          balance, pulses, fine_bits, fine_priority, channels, lm, rd);

    DecodeFineEnergy(rd, channels, fine_bits);
    DecodeBands(rd, lm, short_blocks, spread, dual_stereo, intensity, tf_res, pulses,
                total_bytes * 8 * 8 - anti_collapse_rsv, balance, coded_bands);

    int anti_collapse_on = 0;
    if (anti_collapse_rsv > 0) {
        anti_collapse_on = static_cast<int>(rd.DecodeBits(1));
    }

    FinaliseEnergy(rd, channels, fine_bits, fine_priority,
                   total_bytes * 8 - static_cast<int>(rd.Tell()));

    // Anti-collapse: a transient frame can leave some short blocks empty; the
    // decoder fills them with noise at the energy the previous frames had.
    if (anti_collapse_on != 0) {
        uint32_t seed = rng_;
        for (int i = 0; i < kCeltBandCount; ++i) {
            const int n0 = celt::kEband5ms[i + 1] - celt::kEband5ms[i];
            const int depth = (1 + pulses[static_cast<size_t>(i)]) /
                              ((celt::kEband5ms[i + 1] - celt::kEband5ms[i]) << lm);
            const float thresh = 0.5f * std::exp2(-0.125f * static_cast<float>(depth));
            const float sqrt_1 = 1.0f / std::sqrt(static_cast<float>(n0 << lm));
            for (int c = 0; c < channels; ++c) {
                const float prev1 =
                    state_[static_cast<size_t>(c)].energy_prev[static_cast<size_t>(i)];
                const float prev2 =
                    state_[static_cast<size_t>(c)].energy_prev2[static_cast<size_t>(i)];
                const float diff = state_[static_cast<size_t>(c)].energy[static_cast<size_t>(i)] -
                                   std::min(prev1, prev2);
                float r = 2.0f * std::exp2(-std::max(0.0f, diff));
                if (lm == 3) r *= 1.41421356f;
                r = std::min(thresh, r) * sqrt_1;
                float* band_x = spectrum_.data() + static_cast<size_t>(c) * frame_samples +
                                (celt::kEband5ms[i] << lm);
                bool renormalize = false;
                for (int k = 0; k < (1 << lm); ++k) {
                    if ((collapse_masks_[static_cast<size_t>(i * channels + c)] & (1u << k)) == 0) {
                        for (int j = 0; j < n0; ++j) {
                            seed = Lcg(seed);
                            band_x[(j << lm) + k] = (seed & 0x8000) ? r : -r;
                        }
                        renormalize = true;
                    }
                }
                if (renormalize) RenormaliseVector(band_x, n0 << lm, 1.0f);
            }
        }
    }

    // Keep the energy history the next frame predicts from, and the older
    // snapshot anti-collapse looks at.
    for (auto& channel : state_) {
        if (!is_transient) {
            channel.energy_prev2 = channel.energy_prev;
            channel.energy_prev = channel.energy;
        } else {
            for (int i = 0; i < kCeltBandCount; ++i) {
                channel.energy_prev[static_cast<size_t>(i)] =
                    std::min(channel.energy_prev[static_cast<size_t>(i)],
                             channel.energy[static_cast<size_t>(i)]);
            }
        }
    }

    if (silence) {
        for (auto& channel : state_) {
            channel.energy.assign(kCeltBands, -28.0f);
        }
        spectrum_.assign(spectrum_.size(), 0.0f);
    }

    band_energy_db_.assign(kCeltBands, 0.0f);
    for (int i = 0; i < kCeltBandCount; ++i) {
        band_energy_db_[static_cast<size_t>(i)] =
            6.0206f * (state_[0].energy[static_cast<size_t>(i)] + celt::kEMeans[i]);
    }
    last_pulses_ = pulses;
    last_fine_bits_ = fine_bits;
    rng_ = rd.rng();

    RenderFrame(frame_samples, out_interleaved, out_frames);

    last_.transient = is_transient != 0;
    last_.intra = intra != 0;
    last_.anti_collapse = anti_collapse_on != 0;
    last_.dual_stereo = dual_stereo != 0;
    last_.spread = spread;
    last_.alloc_trim = alloc_trim;
    last_.coded_bands = coded_bands;
    last_.intensity = intensity;
    last_.postfilter_pitch = postfilter_pitch;
    last_.postfilter_gain = postfilter_gain;
    last_.bits_used = rd.Tell();
    postfilter_period_ = postfilter_pitch;
    postfilter_gain_ = postfilter_gain;
    return true;
}

void CeltDecoder::RenderFrame(uint32_t frame_samples, float* out_interleaved, uint32_t out_frames) {
    const int samples = static_cast<int>(frame_samples);
    const int channels = static_cast<int>(channels_);
    const int m = samples / static_cast<int>(kCeltShortMdct);

    // The band envelope: the frame stores it in the log2 domain, the transform
    // needs the amplitude.
    std::vector<float> band_energy(static_cast<size_t>(channels) * kCeltBandCount, 0.0f);
    for (int c = 0; c < channels; ++c) {
        for (int i = 0; i < kCeltBandCount; ++i) {
            const float log_e = state_[static_cast<size_t>(c)].energy[static_cast<size_t>(i)] +
                                celt::kEMeans[i];
            band_energy[static_cast<size_t>(c) * kCeltBandCount + static_cast<size_t>(i)] =
                std::exp2(std::min(32.0f, log_e));
        }
    }

    std::vector<float> window;
    BuildWindow(samples, window);
    std::vector<float> freq(static_cast<size_t>(samples), 0.0f);
    std::vector<float> time(static_cast<size_t>(2 * samples), 0.0f);

    for (int c = 0; c < channels; ++c) {
        std::fill(freq.begin(), freq.end(), 0.0f);
        const float* source = spectrum_.data() + static_cast<size_t>(c) * samples;
        for (int i = 0; i < kCeltBandCount; ++i) {
            const float gain =
                band_energy[static_cast<size_t>(c) * kCeltBandCount + static_cast<size_t>(i)];
            const int begin = celt::kEband5ms[i] * m;
            const int end = celt::kEband5ms[i + 1] * m;
            for (int k = begin; k < end && k < samples; ++k) {
                freq[static_cast<size_t>(k)] = source[k] * gain;
            }
        }

        Imdct(freq.data(), samples, time.data());
        for (int n = 0; n < 2 * samples; ++n) {
            time[static_cast<size_t>(n)] *= window[static_cast<size_t>(n)];
        }

        std::vector<float>& tail = state_[static_cast<size_t>(c)].tail;
        if (tail.size() != static_cast<size_t>(kCeltOverlap)) {
            tail.assign(static_cast<size_t>(kCeltOverlap), 0.0f);
        }
        for (int n = 0; n < samples; ++n) {
            float sample = time[static_cast<size_t>(n)];
            if (n < kCeltOverlap) sample += tail[static_cast<size_t>(n)];
            sample = std::clamp(sample, -4.0f, 4.0f);
            out_interleaved[static_cast<size_t>(n) * channels + c] = sample;
        }
        for (int n = 0; n < kCeltOverlap; ++n) {
            tail[static_cast<size_t>(n)] = time[static_cast<size_t>(samples + n)];
        }
    }
    (void)out_frames;
}

// ---- SILK / hybrid excitation ------------------------------------------------

bool SynthesizeSilkExcitation(RangeDecoder& rd, uint32_t frame_samples, uint32_t channels,
                              uint32_t sample_rate, float* out_interleaved, float* out_gain) {
    if (out_interleaved == nullptr || frame_samples == 0 || channels == 0) return false;
    // Four subframes: each names its own gain residual against the one before
    // it, which is the layer's per-subframe gain shape at this granularity.
    constexpr uint32_t kSubframes = 4;
    const uint32_t subframe_samples = std::max(1u, frame_samples / kSubframes);
    float gain_db[kSubframes] = {};
    float running = -12.0f;
    for (uint32_t subframe = 0; subframe < kSubframes; ++subframe) {
        running += static_cast<float>(rd.Laplace(8, 2));
        gain_db[subframe] = std::clamp(running, -60.0f, 6.0f);
    }
    // A one-pole low-pass at the pitch region gives the excitation the spectral
    // tilt a voiced frame has; the codec's own pitch lag and LPC filter are its
    // own fields and are not read here.
    const float cutoff = std::min(static_cast<float>(sample_rate) * 0.06f, 1200.0f);
    const float alpha =
        static_cast<float>(std::exp(-2.0 * kPiD * cutoff / static_cast<double>(sample_rate)));
    uint32_t random = 0x1234567u ^ frame_samples;
    float lowpass = 0.0f;
    for (uint32_t frame = 0; frame < frame_samples; ++frame) {
        const uint32_t subframe = std::min(kSubframes - 1u, frame / subframe_samples);
        const float amplitude = std::sqrt(DbToPower(gain_db[subframe]));
        random = Lcg(random);
        const float noise = (static_cast<float>(random & 0xFFFFu) / 32768.0f) - 1.0f;
        lowpass = alpha * lowpass + (1.0f - alpha) * noise;
        const float value = std::clamp(lowpass * amplitude * 2.0f, -1.0f, 1.0f);
        for (uint32_t channel = 0; channel < channels; ++channel) {
            out_interleaved[static_cast<size_t>(frame) * channels + channel] = value;
        }
    }
    if (out_gain) *out_gain = gain_db[kSubframes - 1];
    return true;
}

}  // namespace blackwall::audio::opus