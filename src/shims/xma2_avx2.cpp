// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "xma2_avx2.h"

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#define BW_XMA_X86 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

#if !defined(_MSC_VER) && (defined(__GNUC__) || defined(__clang__))
#define BW_AVX2_TARGET __attribute__((target("avx2")))
#else
#define BW_AVX2_TARGET
#endif

#if defined(_MSC_VER)
#pragma fp_contract(off)
#endif

namespace blackwall::xma2::avx2 {

bool CpuSupportsAvx2() {
    static const bool supported = [] {
#if defined(BW_XMA_X86) && defined(_MSC_VER)
        int regs[4] = {0, 0, 0, 0};
        __cpuid(regs, 0);
        if (regs[0] < 7) return false;
        __cpuidex(regs, 1, 0);
        const bool osxsave = (regs[2] & (1 << 27)) != 0;
        if (!osxsave) return false;
        __cpuidex(regs, 7, 0);
        const bool avx2 = (regs[1] & (1 << 5)) != 0;
        if (!avx2) return false;
        const unsigned long long xcr0 = _xgetbv(0);
        return (xcr0 & 0x6ull) == 0x6ull;
#elif defined(BW_XMA_X86)
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
#else
        return false;
#endif
    }();
    return supported;
}

BW_AVX2_TARGET void WindowOverlap(float* block, size_t block_len, const float* window) {
    const size_t half = block_len / 2;
    if (half == 0) return;
    size_t k = 0;
#if defined(BW_XMA_X86)
    const __m256i reverse = _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0);
    for (; k + 8 <= half; k += 8) {
        const size_t i = k;
        const size_t j_low = 2 * half - 1 - (k + 7);
        const __m256 s0 = _mm256_loadu_ps(block + i);
        const __m256 s1_reversed = _mm256_loadu_ps(block + j_low);
        const __m256 s1 = _mm256_permutevar8x32_ps(s1_reversed, reverse);
        const __m256 wi = _mm256_loadu_ps(window + i);
        const __m256 wj_reversed = _mm256_loadu_ps(window + j_low);
        const __m256 wj = _mm256_permutevar8x32_ps(wj_reversed, reverse);
        const __m256 out_i = _mm256_sub_ps(_mm256_mul_ps(s0, wj), _mm256_mul_ps(s1, wi));
        const __m256 out_j = _mm256_add_ps(_mm256_mul_ps(s0, wi), _mm256_mul_ps(s1, wj));
        _mm256_storeu_ps(block + i, out_i);
        _mm256_storeu_ps(block + j_low, _mm256_permutevar8x32_ps(out_j, reverse));
    }
#endif
    for (; k < half; ++k) {
        const size_t i = k;
        const size_t j = 2 * half - 1 - k;
        const float s0 = block[i];
        const float s1 = block[j];
        const float wi = window[i];
        const float wj = window[j];
        block[i] = s0 * wj - s1 * wi;
        block[j] = s0 * wi + s1 * wj;
    }
}

BW_AVX2_TARGET void Butterflies(double* re, double* im, size_t m, const double* twiddle_re,
                                const double* twiddle_im) {
    for (size_t len = 2; len <= m; len <<= 1) {
        const size_t half = len / 2;
        const double* wr = twiddle_re + (half - 1);
        const double* wi = twiddle_im + (half - 1);
        for (size_t start = 0; start < m; start += len) {
            size_t k = 0;
#if defined(BW_XMA_X86)
            for (; k + 4 <= half; k += 4) {
                const size_t a = start + k;
                const size_t b = a + half;
                const __m256d re_b = _mm256_loadu_pd(re + b);
                const __m256d im_b = _mm256_loadu_pd(im + b);
                const __m256d re_a = _mm256_loadu_pd(re + a);
                const __m256d im_a = _mm256_loadu_pd(im + a);
                const __m256d wrv = _mm256_loadu_pd(wr + k);
                const __m256d wiv = _mm256_loadu_pd(wi + k);
                const __m256d tr = _mm256_sub_pd(_mm256_mul_pd(re_b, wrv), _mm256_mul_pd(im_b, wiv));
                const __m256d ti = _mm256_add_pd(_mm256_mul_pd(re_b, wiv), _mm256_mul_pd(im_b, wrv));
                _mm256_storeu_pd(re + b, _mm256_sub_pd(re_a, tr));
                _mm256_storeu_pd(im + b, _mm256_sub_pd(im_a, ti));
                _mm256_storeu_pd(re + a, _mm256_add_pd(re_a, tr));
                _mm256_storeu_pd(im + a, _mm256_add_pd(im_a, ti));
            }
#endif
            for (; k < half; ++k) {
                const size_t a = start + k;
                const size_t b = a + half;
                const double tr = re[b] * wr[k] - im[b] * wi[k];
                const double ti = re[b] * wi[k] + im[b] * wr[k];
                re[b] = re[a] - tr;
                im[b] = im[a] - ti;
                re[a] += tr;
                im[a] += ti;
            }
        }
    }
}

}  // namespace blackwall::xma2::avx2
