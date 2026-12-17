// Issue #526 - the split-module cushion check. blackwall_core is a static
// library linked into both the runner executable and each shim DLL, so this
// test reserves the real low-4 GiB cushion through a separate DLL and releases
// it through the executable's own copy of the cushion code. Both sides must see
// one process-wide state: the same base, one release, and no re-reserve.
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "blackwall/runtime/low4g_cushion.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define BLACKWALL_TEST_IMPORT __declspec(dllimport)
#else
#define BLACKWALL_TEST_IMPORT
#endif

extern "C" BLACKWALL_TEST_IMPORT int BlackwallTestCushionReserve();
extern "C" BLACKWALL_TEST_IMPORT void* BlackwallTestCushionBase();
extern "C" BLACKWALL_TEST_IMPORT int BlackwallTestCushionRelease(uint64_t bytes);

using blackwall::runtime::EnsureLow4gCushionBeforeDevice;
using blackwall::runtime::kLow4gCushionLimitBytes;
using blackwall::runtime::ProcessLow4gCushionBase;
using blackwall::runtime::ReleaseLow4gCushionOnNoRoom;

int main() {
#if defined(_WIN32)
    // A clean switch value keeps the test independent of the caller's
    // environment; the previous value is put back at the end.
    char* previous = nullptr;
    size_t previous_length = 0;
    _dupenv_s(&previous, &previous_length, "BLACKWALL_LOW4G_CUSHION");
    const bool had_previous = previous != nullptr;
    const std::string saved(previous != nullptr ? previous : "");
    std::free(previous);
    _putenv_s("BLACKWALL_LOW4G_CUSHION", "");
#endif

    // A fresh process starts with nothing held in either module.
    SX_REQUIRE(ProcessLow4gCushionBase() == nullptr);
    SX_REQUIRE(BlackwallTestCushionBase() == nullptr);

    // The shim side reserves the real cushion below 4 GiB.
    SX_REQUIRE(BlackwallTestCushionReserve() == 1);
    void* const dll_base = BlackwallTestCushionBase();
    SX_REQUIRE(dll_base != nullptr);
    const auto address = reinterpret_cast<uintptr_t>(dll_base);
    SX_REQUIRE(address >= 0x10000ull);
    SX_REQUIRE(address < kLow4gCushionLimitBytes);

    // The runner side links its own copy of the cushion code and must still
    // see the very same held base.
    SX_REQUIRE(ProcessLow4gCushionBase() == dll_base);

    // Release from the runner module frees the DLL's reservation.
    SX_REQUIRE(ReleaseLow4gCushionOnNoRoom(64ull * 1024ull));
    SX_REQUIRE(ProcessLow4gCushionBase() == nullptr);
    SX_REQUIRE(BlackwallTestCushionBase() == nullptr);
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION after{};
    SX_REQUIRE(VirtualQuery(dll_base, &after, sizeof(after)) == sizeof(after));
    SX_REQUIRE(after.State == MEM_FREE);
#endif

    // The release is shared too: neither module holds or re-reserves the
    // cushion after it has been given back.
    SX_REQUIRE(BlackwallTestCushionRelease(64ull * 1024ull) == 0);
    SX_REQUIRE(ProcessLow4gCushionBase() == nullptr);
    SX_REQUIRE(BlackwallTestCushionReserve() == 0);
    SX_REQUIRE(!EnsureLow4gCushionBeforeDevice());

#if defined(_WIN32)
    _putenv_s("BLACKWALL_LOW4G_CUSHION", had_previous ? saved.c_str() : "");
#endif
    std::printf("test_low4g_cushion_split: all checks passed\n");
    return 0;
}
