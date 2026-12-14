// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The i338 register-capture probe, exercised end to end in-process.
//
// The probe patches a 0xCC over one named guest RVA and, from a chosen hit on,
// captures the hit thread's registers through the vectored handler's CONTEXT
// and prints one line per capture. Here the "guest image" is one RWX page the
// test allocates and the site is a `mov ecx, imm32; mov edx, imm32; ret`
// sequence with the patch on the `ret`, so every captured hit carries both
// immediates in rcx and rdx. What the test pins is the machinery itself:
//
//   * the instruction behind the breakpoint executes exactly once per call,
//     and the process survives five trap-and-step cycles;
//   * the captured lines name the registers the site set (rcx=0x11111111,
//     rdx=0x22222222) and the guarded-read miss marker on the deref of a
//     pointer no page backs ([rdx]=?0x0), read back from the raw stderr
//     handle the probe writes;
//   * the probe's report names the RVA with the full hit count, while the
//     from-hit threshold captured only the hits it was asked for;
//   * without the env var the probe stays passive;
//   * the dump quiesce puts the shipped byte back for the write and the
//     re-arm puts the probe byte back, without detaching, and a call in the
//     quiesced window goes uncounted;
//   * the shipped bytes come back on RemoveGuestRegProbe and the site keeps
//     running with no watcher in the way.

#include "blackwall/runtime/guest_reg_probe.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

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
// `mov edx, 0x22222222` (BA 22 22 22 22), `ret` (C3) at site+10. The patch
// lands on the `ret`, so the capture happens with both immediates already in
// rcx and rdx.
unsigned char* MakeSitePage() {
    void* page = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT,
                              PAGE_EXECUTE_READWRITE);
    if (!page) return nullptr;
    unsigned char* code = static_cast<unsigned char*>(page);
    code[0] = 0xB9;
    std::memset(code + 1, 0x11, 4);
    code[5] = 0xBA;
    std::memset(code + 6, 0x22, 4);
    code[10] = 0xC3;  // ret, the patched site
    return code;
}

typedef void (*SiteFn)();

// Runs `run` with stderr redirected into a temp file and returns what it
// wrote. The probe writes through the raw stderr handle re-read per call, so
// swapping the std handle captures it. A temp file, not a pipe: a pipe's
// buffer fills while the probe writes and nobody has started reading yet.
template <typename Fn>
std::string CaptureStderr(Fn&& run) {
    char dir[MAX_PATH] = {};
    char path[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, dir);
    GetTempFileNameA(dir, "grp", 0, path);
    HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        run();  // still run it; the output goes to the real stderr
        return "<capture-open-failed>";
    }
    HANDLE old_err = GetStdHandle(STD_ERROR_HANDLE);
    SetStdHandle(STD_ERROR_HANDLE, file);
    run();
    SetStdHandle(STD_ERROR_HANDLE, old_err);
    CloseHandle(file);
    HANDLE read_back = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    std::string captured;
    if (read_back != INVALID_HANDLE_VALUE) {
        char chunk[4096];
        DWORD got = 0;
        while (ReadFile(read_back, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
            captured.append(chunk, got);
        }
        CloseHandle(read_back);
    }
    DeleteFileA(path);
    return captured;
}

}  // namespace

int main() {
    unsigned char* code = MakeSitePage();
    SX_REQUIRE(code != nullptr);

    // Without the env var the probe stays passive, even when the site is real.
    SX_REQUIRE(blackwall::runtime::InstallGuestRegProbe(
                   reinterpret_cast<uintptr_t>(code)) == false);
    SX_REQUIRE(code[0] == 0xB9);
    SX_REQUIRE(code[5] == 0xBA);
    SX_REQUIRE(code[10] == 0xC3);

    // The list: one site at RVA 0x12345678 of a fake guest base the RVA
    // subtracts back onto the patched `ret` at code+10; capture from hit 3 on.
    const uintptr_t site_rva = 0x12345678ull;
    const uintptr_t base = reinterpret_cast<uintptr_t>(code + 10) - site_rva;
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=12345678:3") == 0);
    bool installed = false;
    const std::string armed_line = CaptureStderr([&] {
        installed = blackwall::runtime::InstallGuestRegProbe(base);
    });
    SX_REQUIRE(installed);
    SX_REQUIRE(armed_line.find("[Blackwall][grp] armed guest+0x12345678 from=3") !=
               std::string::npos);
    // The env var is consumed at install; clear it so nothing else sees it.
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=") == 0);
    // The site is armed: the probe byte is on the ret.
    SX_REQUIRE(code[10] == 0xCC);

    const std::string hits_text = CaptureStderr([&] {
        for (int i = 0; i < 5; ++i) {
            reinterpret_cast<SiteFn>(code)();
        }
    });

    // Every trap stepped the site's own instruction, the report names the RVA
    // with all five hits, and the from-hit threshold captured the last three.
    SX_REQUIRE(code[10] == 0xCC);
    char report[256] = {};
    const size_t used =
        blackwall::runtime::FormatGuestRegProbeReport(report, sizeof(report));
    SX_REQUIRE(used > 0);
    const std::string text(report);
    SX_REQUIRE(text.find("guest+0x12345678") != std::string::npos);
    SX_REQUIRE(text.find("hits=5") != std::string::npos);
    SX_REQUIRE(text.find("captured=3") != std::string::npos);

    // The captured lines pin the registers the site set before the patched
    // byte: rcx and rdx carry the two immediates on every hit, and the deref
    // of rdx (no page backs 0x22222222) prints as a guarded miss, 0 with the
    // pointer kept raw earlier on the line, instead of faulting the host.
    SX_REQUIRE(hits_text.find("[Blackwall][grp] hit guest+0x12345678") !=
               std::string::npos);
    SX_REQUIRE(hits_text.find("rcx=0x11111111") != std::string::npos);
    SX_REQUIRE(hits_text.find("rdx=0x22222222") != std::string::npos);
    SX_REQUIRE(hits_text.find("[rdx]=?0x0") != std::string::npos);

    // The dump quiesce: the shipped byte comes back without detaching, a call
    // in the window runs untouched and goes uncounted, and the re-arm puts
    // the probe byte back.
    blackwall::runtime::QuiesceGuestRegProbeBytes();
    SX_REQUIRE(code[10] == 0xC3);
    reinterpret_cast<SiteFn>(code)();
    blackwall::runtime::RearmGuestRegProbeBytes();
    SX_REQUIRE(code[10] == 0xCC);
    reinterpret_cast<SiteFn>(code)();
    char report2[256] = {};
    blackwall::runtime::FormatGuestRegProbeReport(report2, sizeof(report2));
    const std::string text2(report2);
    SX_REQUIRE(text2.find("hits=6") != std::string::npos);
    SX_REQUIRE(text2.find("captured=4") != std::string::npos);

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
