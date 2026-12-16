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
//     running with no watcher in the way;
//   * the i409 offset-list mode reads what it was asked for at a hit (live
//     qwords through a real base register), prints the guard miss as `?0x0`
//     with the pointer raw when the read crosses into uncommitted memory,
//     refuses a malformed list or spec at install time without patching a
//     byte, and leaves the three historical forms parsing as they did;
//   * the fixed-layout dumps are retired (#497): a spec with the dump field
//     on prints the hit line and no manager lines, and the offset list is the
//     only structure read path.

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

    // ---------------------------------------------------------------------
    // i409: the offset-list read mode.
    //
    // A second site: `mov r8, imm64` then `ret`, patched on the ret, so a hit
    // carries r8 as a real page pointer the test chose. The region is two
    // pages, only the first committed, and r8 aims at its last qwords, so the
    // list can read two live qwords and one that crosses into reserved memory.
    // That is the guard-failure shape a mis-based read produces in a boot.
    void* region = VirtualAlloc(nullptr, 8192, MEM_RESERVE, PAGE_NOACCESS);
    SX_REQUIRE(region != nullptr);
    unsigned char* page2 = static_cast<unsigned char*>(
        VirtualAlloc(region, 4096, MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    SX_REQUIRE(page2 != nullptr);
    const uintptr_t r8_value = reinterpret_cast<uintptr_t>(page2 + 0xFF0);
    page2[0] = 0x49;  // mov r8, imm64
    page2[1] = 0xB8;
    std::memcpy(page2 + 2, &r8_value, sizeof(r8_value));
    page2[10] = 0xC3;  // ret, the patched site
    *reinterpret_cast<uint64_t*>(page2 + 0xFF0) = 0xAABBCCDDEEFF0011ull;
    *reinterpret_cast<uint64_t*>(page2 + 0xFF8) = 0x1122334455667788ull;

    const uintptr_t site2_rva = 0x22334455ull;
    const uintptr_t base2 = reinterpret_cast<uintptr_t>(page2 + 10) - site2_rva;
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=22334455:1:0:r8+0x0;r8+0x8;r8+0x10") == 0);
    const std::string list_line = CaptureStderr([&] {
        SX_REQUIRE(blackwall::runtime::InstallGuestRegProbe(base2));
    });
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=") == 0);
    // The arm line states the read set the probe actually took, one line per
    // pair, so a boot cannot run with reads the caller did not send.
    SX_REQUIRE(list_line.find("[Blackwall][grp] armed guest+0x22334455 from=1 dump=0 reads=3") !=
               std::string::npos);
    SX_REQUIRE(list_line.find("[Blackwall][grp] read 1: r8+0x0") != std::string::npos);
    SX_REQUIRE(list_line.find("[Blackwall][grp] read 2: r8+0x8") != std::string::npos);
    SX_REQUIRE(list_line.find("[Blackwall][grp] read 3: r8+0x10") != std::string::npos);
    SX_REQUIRE(page2[10] == 0xCC);

    const std::string rd_text = CaptureStderr([&] { reinterpret_cast<SiteFn>(page2)(); });
    // Live reads through the base register.
    SX_REQUIRE(rd_text.find("r8+0x0=0xAABBCCDDEEFF0011") != std::string::npos);
    SX_REQUIRE(rd_text.find("r8+0x8=0x1122334455667788") != std::string::npos);
    // Guard failure: the value prints as a marked 0 and the pointer stays raw.
    SX_REQUIRE(rd_text.find("r8+0x10=?0x0 ptr=") != std::string::npos);
    // The reads print even with the dump flag off: they are their own mode.
    SX_REQUIRE(rd_text.find("[Blackwall][grp] mgr=") == std::string::npos);
    blackwall::runtime::RemoveGuestRegProbe();
    SX_REQUIRE(page2[10] == 0xC3);

    // A bare offset continues the previous entry's register, so the same two
    // live reads are expressible as one register plus two offsets.
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=22334455::0:r8+0x0,+0x8") == 0);
    const std::string shorthand = CaptureStderr([&] {
        SX_REQUIRE(blackwall::runtime::InstallGuestRegProbe(base2));
        reinterpret_cast<SiteFn>(page2)();
    });
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=") == 0);
    SX_REQUIRE(shorthand.find("reads=2") != std::string::npos);
    SX_REQUIRE(shorthand.find("r8+0x0=0xAABBCCDDEEFF0011") != std::string::npos);
    SX_REQUIRE(shorthand.find("r8+0x8=0x1122334455667788") != std::string::npos);
    blackwall::runtime::RemoveGuestRegProbe();
    SX_REQUIRE(page2[10] == 0xC3);

    // Parse refusals. Each one must refuse the install, name the reason, and
    // leave the byte shipped: validation runs before the patch, so a bad spec
    // can never arm a site with half a read set.
    struct BadSpec {
        const char* spec;
        const char* reason;
    };
    const BadSpec bad[] = {
        {"zzz", "RVA field is missing or not hex"},
        {"22334455:1:1:r9+0x10,qtx+0x20", "unknown register"},
        {"22334455:1:1:r9+0x10,,r9+0x18", "empty entry"},
        {"22334455:1:2", "dump field is not 0 or 1"},
        {"22334455:1:1:r8+0x1000000", "past the 0x100000 cap"},
        {"22334455:1:1:r8+0xZZ", "is not hex"},
        {"22334455:1:1:0x10", "has no register"},
        {"22334455:1:1:r8+0x10:extra", "at most"},
        {"22334455:1:1:r8+0x10,r8+0x10,r8+0x10,r8+0x10,r8+0x10,r8+0x10,r8+0x10,"
         "r8+0x10,r8+0x10,r8+0x10,r8+0x10,r8+0x10,r8+0x10,r8+0x10,r8+0x10,"
         "r8+0x10,r8+0x10",
         "more than 16 entries"},
    };
    for (const BadSpec& b : bad) {
        std::string assignment = "BLACKWALL_GUEST_REGPROBE=";
        assignment += b.spec;
        // _putenv takes a mutable buffer; the copy dies with this iteration.
        std::string mutable_copy = assignment;
        SX_REQUIRE(_putenv(&mutable_copy[0]) == 0);
        bool refused_install = true;
        const std::string refusal = CaptureStderr([&] {
            refused_install = blackwall::runtime::InstallGuestRegProbe(base2);
        });
        SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=") == 0);
        SX_REQUIRE(refused_install == false);
        SX_REQUIRE(refusal.find("[Blackwall][grp] refused: ") != std::string::npos);
        SX_REQUIRE(refusal.find(b.reason) != std::string::npos);
        SX_REQUIRE(page2[10] == 0xC3);
    }

    // Backward compatibility of the historical forms on a real site.
    // Form 1, <rva> alone: the dump field defaults on, no reads, capture from
    // hit 1.
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=22334455") == 0);
    const std::string form1 = CaptureStderr([&] {
        SX_REQUIRE(blackwall::runtime::InstallGuestRegProbe(base2));
        reinterpret_cast<SiteFn>(page2)();
    });
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=") == 0);
    SX_REQUIRE(form1.find("armed guest+0x22334455 from=1 dump=1 reads=0") !=
               std::string::npos);
    // The fixed-layout dumps are retired: the dump field still parses, the
    // hit line is written, and no manager lines follow it.
    SX_REQUIRE(form1.find("[Blackwall][grp] hit guest+0x22334455") !=
               std::string::npos);
    SX_REQUIRE(form1.find("[Blackwall][grp] mgr=") == std::string::npos);
    blackwall::runtime::RemoveGuestRegProbe();

    // Form 3, <rva>:<from-hit>:<dump> with the dump flag off.
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=22334455:1:0") == 0);
    const std::string form3 = CaptureStderr([&] {
        SX_REQUIRE(blackwall::runtime::InstallGuestRegProbe(base2));
        reinterpret_cast<SiteFn>(page2)();
    });
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_REGPROBE=") == 0);
    SX_REQUIRE(form3.find("armed guest+0x22334455 from=1 dump=0 reads=0") !=
               std::string::npos);
    SX_REQUIRE(form3.find("[Blackwall][grp] mgr=") == std::string::npos);
    blackwall::runtime::RemoveGuestRegProbe();
    SX_REQUIRE(page2[10] == 0xC3);

    VirtualFree(region, 0, MEM_RELEASE);
    VirtualFree(code, 0, MEM_RELEASE);
    return 0;
}

#else

int main() { return 0; }

#endif
