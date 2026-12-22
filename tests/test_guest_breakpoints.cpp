// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The i328 guest-code breakpoint watcher, exercised end to end in-process.
//
// The watcher patches a 0xCC over a named guest RVA, counts the hit in a
// vectored handler, restores the shipped byte for the re-execution and re-arms
// after one trap-flag step. Here the "guest image" is one RWX page the test
// allocates, and the site is a single `inc dword ptr [rip+d32]; ret`, so what
// the test pins is the machinery itself:
//
//   * the instruction behind the breakpoint executes exactly once per call,
//     and its effect lands;
//   * the hit is counted and reported under the RVA the list named;
//   * the shipped byte comes back on detach (RemoveGuestBreakpoints) and on
//     QuiesceGuestBreakpointBytes, and the watcher byte goes back on
//     RearmGuestBreakpointBytes;
//   * a second call through the site after the re-arm counts a second hit,
//     which is what makes the i328 spawn-site zeros meaningful.

#include "blackwall/runtime/guest_breakpoints.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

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

// One page holding the site: `inc dword ptr [rip+2]` (FF 05 02 00 00 00),
// `ret` (C3), one pad byte, then the 4-byte counter. The rip-relative
// displacement reaches the counter because the rip after the `inc` is site+6
// and the counter sits at site+8.
unsigned char* MakeSitePage(uint32_t** counter_out) {
    void* page = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT,
                              PAGE_EXECUTE_READWRITE);
    if (!page) return nullptr;
    unsigned char* code = static_cast<unsigned char*>(page);
    code[0] = 0xFF;
    code[1] = 0x05;
    code[2] = 0x02;
    code[3] = 0x00;
    code[4] = 0x00;
    code[5] = 0x00;
    code[6] = 0xC3;  // ret
    code[7] = 0x00;  // pad, so the counter is 4-byte aligned at site+8
    *counter_out = reinterpret_cast<uint32_t*>(code + 8);
    return code;
}

typedef void (*SiteFn)();

}  // namespace

int main() {
    uint32_t* counter = nullptr;
    unsigned char* code = MakeSitePage(&counter);
    SX_REQUIRE(code != nullptr);
    SX_REQUIRE(counter != nullptr);
    const uintptr_t site_base = reinterpret_cast<uintptr_t>(code);
    SX_REQUIRE(*counter == 0);

    // The list: one site at RVA 0 of the page the test calls the guest base.
    SX_REQUIRE(_putenv("BLACKWALL_GUEST_BP=0") == 0);
    SX_REQUIRE(blackwall::runtime::InstallGuestBreakpoints(site_base));
    SX_REQUIRE(blackwall::runtime::GuestBreakpointsInstalled());
    // The site is armed: the watcher byte is in place.
    SX_REQUIRE(code[0] == 0xCC);

    // The call hits the watcher: the instruction runs, the counter moves, and
    // the site re-arms for the next execution.
    reinterpret_cast<SiteFn>(code)();
    SX_REQUIRE(*counter == 1);
    SX_REQUIRE(code[0] == 0xCC);
    char report[1024];
    unsigned hit_sites = 0;
    blackwall::runtime::FormatGuestBreakpointReport(report, sizeof(report), &hit_sites);
    SX_REQUIRE(hit_sites == 1);
    const std::string text(report);
    SX_REQUIRE(text.find("guest+0x0 hits=1") != std::string::npos);

    // A second call counts a second hit: the re-arm is what keeps the counts
    // meaningful across repeated executions.
    reinterpret_cast<SiteFn>(code)();
    SX_REQUIRE(*counter == 2);
    hit_sites = 0;
    blackwall::runtime::FormatGuestBreakpointReport(report, sizeof(report), &hit_sites);
    SX_REQUIRE(hit_sites == 1);
    SX_REQUIRE(std::string(report).find("hits=2") != std::string::npos);

    // The dump quiesce: the shipped byte comes back without detaching, and
    // the re-arm puts the watcher byte back.
    blackwall::runtime::QuiesceGuestBreakpointBytes();
    SX_REQUIRE(code[0] == 0xFF);
    blackwall::runtime::RearmGuestBreakpointBytes();
    SX_REQUIRE(code[0] == 0xCC);

    // Detach: the shipped byte is back in place and stays there, the handler
    // is gone, and the counts survive in the report.
    blackwall::runtime::RemoveGuestBreakpoints();
    SX_REQUIRE(!blackwall::runtime::GuestBreakpointsInstalled());
    SX_REQUIRE(code[0] == 0xFF);
    reinterpret_cast<SiteFn>(code)();
    SX_REQUIRE(*counter == 3);
    SX_REQUIRE(code[0] == 0xFF);

    SX_REQUIRE(VirtualFree(code, 0, MEM_RELEASE));

    // Issue #1015: two threads hit two separate sites at once, so the shared
    // pending table and the WriteByte VirtualProtect cycles run concurrently.
    // Each thread owns its site's page, so every call traps and the counts are
    // exact; the watcher stays installed, re-arms and restores cleanly.
    {
        auto* const pages = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        SX_REQUIRE(pages != nullptr);
        unsigned char* const first = pages;
        unsigned char* const second = pages + 4096;
        for (unsigned char* const site : {first, second}) {
            site[0] = 0xFF;
            site[1] = 0x05;
            site[2] = 0x02;
            site[3] = 0x00;
            site[4] = 0x00;
            site[5] = 0x00;
            site[6] = 0xC3;
            site[7] = 0x00;
        }
        uint32_t* const first_counter = reinterpret_cast<uint32_t*>(first + 8);
        uint32_t* const second_counter = reinterpret_cast<uint32_t*>(second + 8);
        *first_counter = 0;
        *second_counter = 0;
        const uintptr_t page_base = reinterpret_cast<uintptr_t>(pages);
        SX_REQUIRE(_putenv("BLACKWALL_GUEST_BP=0,1000") == 0);
        SX_REQUIRE(blackwall::runtime::InstallGuestBreakpoints(page_base));
        SX_REQUIRE(first[0] == 0xCC);
        SX_REQUIRE(second[0] == 0xCC);

        constexpr int kCalls = 200;
        std::atomic<bool> failed{false};
        std::thread one([&]() {
            for (int i = 0; i < kCalls; ++i) {
                reinterpret_cast<SiteFn>(first)();
            }
        });
        std::thread two([&]() {
            for (int i = 0; i < kCalls; ++i) {
                reinterpret_cast<SiteFn>(second)();
            }
        });
        one.join();
        two.join();
        if (*first_counter != static_cast<uint32_t>(kCalls) ||
            *second_counter != static_cast<uint32_t>(kCalls)) {
            failed.store(true);
        }
        SX_REQUIRE(!failed.load());

        char concurrent_report[1024];
        unsigned concurrent_sites = 0;
        blackwall::runtime::FormatGuestBreakpointReport(concurrent_report,
                                                        sizeof(concurrent_report),
                                                        &concurrent_sites);
        SX_REQUIRE(concurrent_sites == 2u);
        const std::string concurrent_text(concurrent_report);
        // The first site's slot was used by the earlier single-site run in this
        // process, so its hit count carries that base; both sites count every
        // concurrent call on top of it.
        SX_REQUIRE(concurrent_text.find("guest+0x0 hits=") != std::string::npos);
        SX_REQUIRE(concurrent_text.find("guest+0x1000 hits=200") != std::string::npos);

        blackwall::runtime::RemoveGuestBreakpoints();
        SX_REQUIRE(!blackwall::runtime::GuestBreakpointsInstalled());
        SX_REQUIRE(first[0] == 0xFF);
        SX_REQUIRE(second[0] == 0xFF);
        SX_REQUIRE(VirtualFree(pages, 0, MEM_RELEASE));
    }

    // The handle-filter seam: a guest breakpoint on site 0x1000 filtered to
    // the waited handle 0x2000. rcx is the guest's first argument, the handle
    // being waited on at a poll site.
    SX_REQUIRE(blackwall::runtime::SiteHandleMatch(0x2000, true, 0x2000));
    SX_REQUIRE(!blackwall::runtime::SiteHandleMatch(0x2000, true, 0xDEADBEEFu));
    SX_REQUIRE(blackwall::runtime::SiteHandleMatch(0, false, 0));
    SX_REQUIRE(blackwall::runtime::SiteHandleMatch(0x2000, false, 0));
#endif  // _MSC_VER

    return 0;
}
