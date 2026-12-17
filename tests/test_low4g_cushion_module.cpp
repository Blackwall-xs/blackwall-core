// Test-only module that links the same static core as the runner executable,
// so the low-4 GiB cushion state has to be shared across a real module
// boundary. Mirrors the shim DLL that reserves the cushion for the runner's
// release path.
#include "blackwall/runtime/low4g_cushion.h"

#include <cstdint>

#if defined(_WIN32)
#define BLACKWALL_TEST_EXPORT __declspec(dllexport)
#else
#define BLACKWALL_TEST_EXPORT __attribute__((visibility("default")))
#endif

extern "C" BLACKWALL_TEST_EXPORT int BlackwallTestCushionReserve() {
    return blackwall::runtime::EnsureLow4gCushionBeforeDevice() ? 1 : 0;
}

extern "C" BLACKWALL_TEST_EXPORT void* BlackwallTestCushionBase() {
    return blackwall::runtime::ProcessLow4gCushionBase();
}

extern "C" BLACKWALL_TEST_EXPORT int BlackwallTestCushionRelease(uint64_t bytes) {
    return blackwall::runtime::ReleaseLow4gCushionOnNoRoom(bytes) ? 1 : 0;
}
