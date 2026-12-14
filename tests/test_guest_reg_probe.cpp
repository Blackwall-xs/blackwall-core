// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The i338 register-capture probe, exercised end to end in-process.
//
// The probe patches a 0xCC over one named guest RVA and, from a chosen hit on,
// captures the hit thread's registers through the vectored handler's CONTEXT
// and prints one line per capture. Here the "guest image" is one RWX page the
// test allocates and the site is a `mov ecx, imm32; mov edx, imm32; ret`
// sequence, so what the test pins is the machinery itself:
//
//   * the instruction behind the breakpoint executes exactly once per call,
//     and the process survives five trap-and-step cycles;
//   * the probe's report names the RVA with the full hit count, while the
//     from-hit threshold captured only the hits it was asked for;
//   * without the env var the probe stays passive;
//   * the shipped bytes come back on RemoveGuestRegProbe and the site keeps
//     running with no watcher in the way.

#include "blackwall/runtime/guest_reg_probe.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "sx_check.h"

#if defined(_MSC_VER)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

// One page holding the site: `mov ecx, 0x11111111` (B9 11 11 11 11),
// `mov edx, 0x22222222` (BA 22 22 22 22), `ret` (C3).
unsigned char* MakeSitePage() {
    void* page = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT,
                              PAGE_EXECUTE_READWRITE);
    if (!page) return nullptr;
    unsigned char* code = static_cast<unsigned char*>(page);
    code[0] = 0xB9;
    std::memset(code + 1, 0x11, 4);
    code[5] = 0xBA;
    std::memset(code + 6, 0x22, 4);
    code[10] = 0xC3;  // ret
    return code;
}

typedef void (*SiteFn)();

}  // namespace

int main() {
    unsigned char* code = MakeSitePage();
    SX_REQUIRE(code != nullptr);

    // Without the env var the probe stays passive, even when the site is real.
    SX_REQUIRE(blackwall::runtime::InstallGuestRegProbe(
                   reinterpret_cast<uintptr_t>(code)) == false);
    SX_REQUIRE(code[0] == 0xB9);

    // The list: one site at RVA 0x12345678 of a fake guest base the RVA
    // subtracts back onto the page.
    const uintptr_t site_rva = 0x12345678ull;
    const uintptr_t base = reinterpret_cast<uintptr_t>(code) - site_rva;
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=12345678:3") == 0);
    SX_REQUIRE(blackwall::runtime::InstallGuestRegProbe(base));
    // The env var is consumed at install; clear it so nothing else sees it.
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=") == 0);
    // The site is armed: the probe byte is in place.
    SX_REQUIRE(code[0] == 0xCC);

    for (int i = 0; i < 5; ++i) {
        reinterpret_cast<SiteFn>(code)();
    }

    // Every trap stepped the site's own instruction, the report names the RVA
    // with all five hits, and the from-hit threshold captured the last three.
    SX_REQUIRE(code[0] == 0xCC);
    char report[256] = {};
    const size_t used =
        blackwall::runtime::FormatGuestRegProbeReport(report, sizeof(report));
    SX_REQUIRE(used > 0);
    const std::string text(report);
    SX_REQUIRE(text.find("guest+0x12345678") != std::string::npos);
    SX_REQUIRE(text.find("hits=5") != std::string::npos);
    SX_REQUIRE(text.find("captured=3") != std::string::npos);

    // Detach: the shipped bytes are back in place and the site keeps running
    // with no watcher in the way.
    blackwall::runtime::RemoveGuestRegProbe();
    SX_REQUIRE(code[0] == 0xB9);
    SX_REQUIRE(code[5] == 0xBA);
    SX_REQUIRE(code[10] == 0xC3);
    reinterpret_cast<SiteFn>(code)();
    reinterpret_cast<SiteFn>(code)();

    VirtualFree(code, 0, MEM_RELEASE);
    return 0;
}

#else

int main() { return 0; }

#endif
