// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/fp_state_guard.h"

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define BLACKWALL_HAS_MXCSR 1
#endif

namespace blackwall::gpu {

bool FpStateGuardSupported() {
#if defined(BLACKWALL_HAS_MXCSR)
    return true;
#else
    return false;
#endif
}

uint32_t ReadMxcsr() {
#if defined(BLACKWALL_HAS_MXCSR)
    return static_cast<uint32_t>(_mm_getcsr());
#else
    return kDefaultMxcsr;
#endif
}

void WriteMxcsr(uint32_t value) {
#if defined(BLACKWALL_HAS_MXCSR)
    _mm_setcsr(static_cast<unsigned int>(value));
#else
    (void)value;
#endif
}

FpStateGuard::FpStateGuard() : saved_(ReadMxcsr()) {
    WriteMxcsr(kDefaultMxcsr);
}

FpStateGuard::~FpStateGuard() {
    WriteMxcsr(saved_);
}

}  // namespace blackwall::gpu
