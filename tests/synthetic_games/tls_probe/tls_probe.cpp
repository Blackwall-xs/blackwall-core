// A synthetic title module with real static TLS, mapped by this loader.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The epoch lives in the image's static TLS block, so its initial value is the
// template the loader has to redirect into runner memory and copy into every
// thread's block.
#include <cstdint>

namespace {

__declspec(thread) uint64_t g_tls_epoch = 0x5A17C0DEull;

}  // namespace

extern "C" __declspec(dllexport) uint64_t TlsProbeEpoch() { return g_tls_epoch; }

extern "C" __declspec(dllexport) void TlsProbeSetEpoch(uint64_t value) { g_tls_epoch = value; }
