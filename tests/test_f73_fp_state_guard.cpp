// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The MXCSR FpStateGuard (F73, issue #219).
//
// What has to hold:
//   * the guard is real on x64 and reports the architecture default;
//   * with DAZ and FTZ set and the divide exception unmasked - the state
//     guest code can leave behind - a division inside the guarded scope does
//     not fault and MXCSR reads back as the default;
//   * leaving the scope puts the guest's state back bit for bit;
//   * nesting restores in the right order.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstdio>
#include <cstdlib>

#include "blackwall/gpu/fp_state_guard.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f73-fp-guard] FAILED: %s at %s:%d\n",     \
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

// The poisoned state: DAZ (0x40) and FTZ (0x8000) set and the divide-by-zero
// exception unmasked (the ZM mask bit cleared). A division in this state
// faults on x64 unless the guard masked it again.
constexpr unsigned kPoisonedMxcsr = (0x1F80u & ~0x20u) | 0x40u | 0x8000u;

}  // namespace

int main() {
    using blackwall::gpu::FpStateGuard;
    using blackwall::gpu::kDefaultMxcsr;
    using blackwall::gpu::ReadMxcsr;
    using blackwall::gpu::WriteMxcsr;

    CHECK(blackwall::gpu::FpStateGuardSupported());

    const unsigned saved = ReadMxcsr();

    // The poisoned state is writable and reads back.
    WriteMxcsr(kPoisonedMxcsr);
    CHECK(ReadMxcsr() == kPoisonedMxcsr);

    // Inside the guard the state is the default and a division survives.
    {
        FpStateGuard guard;
        CHECK(guard.Applied() == kDefaultMxcsr);
        CHECK(ReadMxcsr() == kDefaultMxcsr);
        volatile float zero = 0.0f;
        volatile float one = 1.0f;
        const float quotient = one / zero;  // unmasked outside, masked inside
        // Reaching this line at all is the pass: with the divide exception
        // unmasked the division would have faulted. The masked result is the
        // infinity the default state produces, and the sticky exception-flag
        // bits (the low six MXCSR bits) show the division really executed:
        // the divide-by-zero flag is 0x04.
        CHECK(quotient > 1.0e30f);
        CHECK(ReadMxcsr() == (kDefaultMxcsr | 0x04u));
    }
    // Leaving the scope restored the guest's state bit for bit.
    CHECK(ReadMxcsr() == kPoisonedMxcsr);

    // Nesting: the inner guard saves the outer guard's state, and the
    // restores unwind in order.
    {
        FpStateGuard outer;
        CHECK(ReadMxcsr() == kDefaultMxcsr);
        WriteMxcsr(kPoisonedMxcsr);
        {
            FpStateGuard inner;
            CHECK(ReadMxcsr() == kDefaultMxcsr);
        }
        CHECK(ReadMxcsr() == kPoisonedMxcsr);  // inner restored outer's view
    }
    CHECK(ReadMxcsr() == kPoisonedMxcsr);      // outer restored the entry view

    WriteMxcsr(saved);
    CHECK(ReadMxcsr() == saved);

    if (g_failures != 0) {
        std::fprintf(stderr, "[f73-fp-guard] %d failure(s)\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "[f73-fp-guard] ok\n");
    return 0;
}
