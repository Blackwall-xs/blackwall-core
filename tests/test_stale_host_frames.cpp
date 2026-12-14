// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The fault tracer's stack walk at the terminating fault picks up stale host
// frames (d3d12_xs, D3D12Core, ucrtbase and the like left by earlier shim
// calls) that pollute attribution. Once the walk leaves the guest image, the
// remaining frames are stale leftovers and are eliminated. This test holds
// that behavior synthetically: a mapped guest module plus host addresses
// (this test binary's own code) below them.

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
#include <cstring>
#include <string>

#include "blackwall/loader/pe_mapper.h"
#include "blackwall/runtime/crash_symbolizer.h"
#include "sx_check.h"

using namespace blackwall;

namespace {

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

}  // namespace

static void MarkHostFrameA() {}  // a host address inside this test binary
static void MarkHostFrameB() {}  // another host address inside this test binary
static void MarkHostFrameC() {}  // a third host address inside this test binary

void TestStaleHostFramesEliminated() {
    const std::string path =
        std::string(BLACKWALL_BINARY_DIR) + "/packages/iat_probe/xtitleside.dll";
    DllRedirectionTable redirects;
    HleSymbolRegistry hle;
    MappedPeImage image;
    Status st = image.MapFile(path, redirects, hle);
    SX_REQUIRE(st.ok());

    const uint64_t export_address =
        reinterpret_cast<uint64_t>(image.GetExportAddress("XTitleSideValue"));
    SX_REQUIRE(export_address != 0);

    // A guest frame chain, then two host frames left by earlier shim calls.
    const uint64_t stack[] = {export_address + 10, export_address + 15,
                              reinterpret_cast<uint64_t>(&MarkHostFrameA),
                              reinterpret_cast<uint64_t>(&MarkHostFrameB)};
    const CrashSymbol crash = SymbolizeCrash(0xC0000005u, export_address + 5,
                                             stack, 8);

    SX_REQUIRE(crash.code_name == "ACCESS_VIOLATION (0xC0000005)");
    SX_REQUIRE(crash.fault_address == export_address + 5);
    // The faulting address plus the two guest frames; both host frames are
    // eliminated below the first host frame after guest code.
    SX_REQUIRE(crash.frames.size() == 3);
    SX_REQUIRE(crash.frames[0].guest_module);
    SX_REQUIRE(Contains(crash.frames[0].module, "xtitleside.dll"));
    SX_REQUIRE(crash.frames[1].guest_module);
    SX_REQUIRE(Contains(crash.frames[1].module, "xtitleside.dll"));
    SX_REQUIRE(crash.frames[2].guest_module);
    SX_REQUIRE(Contains(crash.frames[2].module, "xtitleside.dll"));
    SX_REQUIRE(Contains(crash.Text(), "(guest)"));

    image.Unmap();
}

void TestAllGuestStackKept() {
    const std::string path =
        std::string(BLACKWALL_BINARY_DIR) + "/packages/iat_probe/xtitleside.dll";
    DllRedirectionTable redirects;
    HleSymbolRegistry hle;
    MappedPeImage image;
    Status st = image.MapFile(path, redirects, hle);
    SX_REQUIRE(st.ok());

    const uint64_t export_address =
        reinterpret_cast<uint64_t>(image.GetExportAddress("XTitleSideValue"));
    SX_REQUIRE(export_address != 0);

    const uint64_t stack[] = {export_address + 10, export_address + 15};
    const CrashSymbol crash = SymbolizeCrash(0xC0000005u, export_address + 5,
                                             stack, 2);

    // No host frames to eliminate: everything is kept, deduplicated as before.
    SX_REQUIRE(crash.frames.size() == 3);
    for (const auto& frame : crash.frames) {
        SX_REQUIRE(frame.guest_module);
        SX_REQUIRE(Contains(frame.module, "xtitleside.dll"));
    }

    image.Unmap();
}

void TestHostOnlyStackKept() {
    // No guest code on this stack: nothing is eliminated, no false positive.
    const uint64_t stack[] = {reinterpret_cast<uint64_t>(&MarkHostFrameB),
                              reinterpret_cast<uint64_t>(&MarkHostFrameC)};
    const CrashSymbol crash = SymbolizeCrash(0xC0000005u, 0, stack, 3);

    // No guest code on this stack: nothing is eliminated, no false positive.
    SX_REQUIRE(crash.frames.size() == 2);
    for (const auto& frame : crash.frames) {
        SX_REQUIRE(frame.guest_module == false);
    }
}

int main() {
    TestStaleHostFramesEliminated();
    TestAllGuestStackKept();
    TestHostOnlyStackKept();
    std::printf("[test_stale_host_frames] all checks passed\n");
    return 0;
}
