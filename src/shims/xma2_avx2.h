// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// AVX2 forms of the two floating-point stages of the XMA2 decoder: the
// sine-window overlap-add and the complex FFT butterflies. Both keep the exact
// per-element operation order of the scalar code (no fused multiply-add), so
// the two paths produce bit-identical samples and the scalar path stays the
// reference the accelerated one is checked against.

#include <cstddef>

namespace blackwall::xma2::avx2 {

// True when the host CPU and OS support the AVX2 instructions and state.
bool CpuSupportsAvx2();

// Sine-window overlap-add over a block of `block_len` samples (even).
void WindowOverlap(float* block, size_t block_len, const float* window);

// Complex butterflies for an FFT of size `m`; `twiddle_re`/`twiddle_im` carry
// the stage twiddles starting at the half-size minus one, the same layout the
// scalar Rotations table uses.
void Butterflies(double* re, double* im, size_t m, const double* twiddle_re,
                 const double* twiddle_im);

}  // namespace blackwall::xma2::avx2
