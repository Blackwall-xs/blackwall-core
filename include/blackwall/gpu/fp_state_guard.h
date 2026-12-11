// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

// The x64 floating-point state guard around in-process shader compilation.
//
// The guest code this process runs may leave MXCSR in any state: DAZ and FTZ
// set flush denormals to zero, and a cleared exception mask makes the next
// denormal or division fault with an FP exception. LLVM in dxil.dll and
// dxcompiler.dll assumes the default state (all exceptions masked, denormals
// kept), so one lift after guest code touched MXCSR can crash the host for a
// reason that has nothing to do with the shader being lifted. The guard is
// applied around every in-process dxil.dll and dxcompiler.dll entry point this
// repository calls, so the tools always run on the default state and the
// guest's state is put back afterwards, whatever the tool call does.

namespace blackwall::gpu {

/// The MXCSR value the architecture's software default is: every FP exception
/// masked, DAZ and FTZ clear. The guard sets exactly this.
constexpr uint32_t kDefaultMxcsr = 0x1F80u;

/// True on an x86/x64 host, where MXCSR exists and the guard does real work.
bool FpStateGuardSupported();

/// The live MXCSR, or `kDefaultMxcsr` on a host without it.
uint32_t ReadMxcsr();

/// Writes MXCSR, or nothing on a host without it.
void WriteMxcsr(uint32_t value);

/// Saves MXCSR on construction, applies `kDefaultMxcsr`, and restores the
/// saved value on destruction - including through an early return, and
/// including when the guarded call threw. Nesting is correct: each instance
/// restores what it saw on entry.
class FpStateGuard {
public:
    FpStateGuard();
    ~FpStateGuard();

    FpStateGuard(const FpStateGuard&) = delete;
    FpStateGuard& operator=(const FpStateGuard&) = delete;

    /// The MXCSR the guard set for the duration of its scope.
    uint32_t Applied() const { return kDefaultMxcsr; }

private:
    uint32_t saved_;
};

}  // namespace blackwall::gpu
