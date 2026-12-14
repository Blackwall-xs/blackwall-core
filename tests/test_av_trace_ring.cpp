// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #319: the shim's AV trace records and the runner's reader must meet in
// the shared `Local\BlackwallAvTrace-<pid>` page. A shim is a DLL with its own
// copy of `av_trace.cpp`, so the probe below records into the shared page, and
// this test (the runner's reader) must see that record there.
//
// The test loads a real shim DLL (`av_trace_probe.dll`) built from
// `src/shims/av_trace_probe.cpp`, arms the trace from inside that DLL, records
// one result, then reads the ring back in this process. The record must survive
// the module boundary: if the shim and runner did not meet in the shared page,
// the snapshot is empty.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdio>
#include <cstring>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "blackwall/runtime/av_trace.h"

#include "sx_check.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "[av-trace-ring] FAILED: %s at %s:%d\n", #cond, \
                         __FILE__, __LINE__);                                     \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_CONTAINS(haystack, needle)                                          \
    do {                                                                          \
        const std::string hay = (haystack);                                       \
        const std::string need = (needle);                                        \
        if (hay.find(need) == std::string::npos) {                                \
            std::fprintf(stderr,                                                  \
                         "[av-trace-ring] FAILED: %s does not contain '%s'\n"     \
                         "  actual:\n%s\n",                                       \
                         #haystack, need.c_str(), hay.c_str());                   \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

// Probe DLL entry points. `av_trace_probe.dll` is a separate module with its
// own copy of av_trace.cpp: its records only reach the shared page through the
// fix under test.
typedef void (*AvTraceProbeArmFn)(bool);
typedef void (*AvTraceProbeRecordFn)(const char*, const char*, uint64_t);

#if defined(_WIN32)

// The directory the probe DLL is built into, next to this test's executable.
std::string ProbeDllPath() {
    char exe[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exe, MAX_PATH) == 0) {
        return std::string();
    }
    std::string dir = exe;
    dir = dir.substr(0, dir.find_last_of("\\/"));
    return dir + "\\av_trace_probe.dll";
}

#endif

}  // namespace

int main() {
#if defined(_WIN32)
    // Disarm first: the runner must not have armed anything, so any record the
    // snapshot shows came from the probe DLL publishing armed into the shared
    // page.
    blackwall::AvTraceSetArmedForTest(false);
    CHECK(blackwall::AvTraceRecordedCount() == 0);
    CHECK(blackwall::AvTraceSnapshot().empty());

    // Load the probe shim DLL, a real module with its own av_trace copy.
    const std::string dll_path = ProbeDllPath();
    CHECK(!dll_path.empty());
    HMODULE probe = LoadLibraryA(dll_path.c_str());
    CHECK(probe != nullptr);
    if (!probe) {
        std::fprintf(stderr, "[av-trace-ring] could not load %s\n",
                     dll_path.c_str());
        return 1;
    }

    auto probe_arm =
        reinterpret_cast<AvTraceProbeArmFn>(GetProcAddress(probe, "AvTraceProbeArm"));
    auto probe_record = reinterpret_cast<AvTraceProbeRecordFn>(
        GetProcAddress(probe, "AvTraceProbeRecord"));
    CHECK(probe_arm != nullptr);
    CHECK(probe_record != nullptr);

    // Arm from inside the probe: it publishes `armed` into the shared page,
    // which this process's copy reads.
    probe_arm(true);
    CHECK(blackwall::AvTraceArmed());

    // The probe records into the shared page.
    probe_record("XMemAlloc", "size=0x100", 0xAA00ull);
    probe_record("stub", "GetResourceAllocationInfo2",
                 0xFFFFFFFFFFFFFFFFull);

    // The runner's reader must see both records in the shared page.
    CHECK(blackwall::AvTraceRecordedCount() == 2);
    const std::string snapshot = blackwall::AvTraceSnapshot();
    CHECK_CONTAINS(snapshot, "api=XMemAlloc");
    CHECK_CONTAINS(snapshot, "detail=size=0x100");
    CHECK_CONTAINS(snapshot, "result=0xAA00");
    CHECK_CONTAINS(snapshot, "api=stub");
    CHECK_CONTAINS(snapshot, "detail=GetResourceAllocationInfo2");
    CHECK_CONTAINS(snapshot, "result=0xFFFFFFFFFFFFFFFF");

    // Disarm from inside the probe: nothing more is recorded.
    probe_arm(false);
    CHECK(!blackwall::AvTraceArmed());
    probe_record("XMemAlloc", "must-not-record", 0x1234ull);
    CHECK(blackwall::AvTraceRecordedCount() == 2);

    FreeLibrary(probe);
#endif

    if (g_failures != 0) {
        std::fprintf(stderr, "[av-trace-ring] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[av-trace-ring] all checks passed\n");
    return 0;
}
