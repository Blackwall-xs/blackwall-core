// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The MSVC ThrowInfo type decoder (F73, issue #219).
//
// What has to hold:
//   * type descriptor names demangle to readable forms, and malformed ones
//     are refused rather than guessed;
//   * a real thrown C++ exception caught first chance decodes to its type
//     name out of the exception record the runtime hands over (the record
//     names every catchable type, most derived first, so the thrown type
//     leads and its bases follow);
//   * a record that is not an MSVC C++ throw, or one with a broken ThrowInfo
//     pointer, decodes to nothing and reads nothing out of bounds.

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
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

#include "blackwall/runtime/throw_info.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f73-throw-info] FAILED: %s at %s:%d\n",   \
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

// The first-chance capture: one record of the next C++ throw that happens
// while the handler is up, copied out and the exception passed on so the
// normal catch still runs.
EXCEPTION_RECORD g_caught = {};
volatile LONG g_caught_ready = 0;

LONG WINAPI ThrowCatcher(EXCEPTION_POINTERS* info) {
    if (info && info->ExceptionRecord &&
        blackwall::runtime::IsMsvcCppException(
            info->ExceptionRecord->ExceptionCode) &&
        !InterlockedCompareExchange(&g_caught_ready, 1, 0)) {
        g_caught = *info->ExceptionRecord;
        InterlockedExchange(&g_caught_ready, 1);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

struct TitleSideError : std::runtime_error {
    explicit TitleSideError(const char* what) : std::runtime_error(what) {}
};

bool CheckDemangle(const char* raw, const char* expected) {
    std::string out;
    if (!blackwall::runtime::DemangleMsvcTypeName(raw, std::strlen(raw),
                                                  &out)) {
        return false;
    }
    return out == expected;
}

}  // namespace

int main() {
    using blackwall::runtime::DecodeMsvcThrowTypesFromRecord;
    using blackwall::runtime::IsMsvcCppException;

    // Demangling. The component order is the one MSVC actually emits:
    // name@scope@@, the type itself first (verified against a real throw's
    // type descriptor in the live case below).
    CHECK(CheckDemangle(".?AVruntime_error@std@@", "std::runtime_error"));
    CHECK(CheckDemangle(".?AUFramePatch@blackwall@@", "blackwall::FramePatch"));
    CHECK(CheckDemangle(".?AW4ColourSpace@@", "ColourSpace"));
    // Not a type descriptor name at all.
    std::string untouched = "keep";
    CHECK(!blackwall::runtime::DemangleMsvcTypeName("hello", 5, &untouched));
    CHECK(untouched == "keep");
    CHECK(!blackwall::runtime::DemangleMsvcTypeName(".?", 2, &untouched));
    CHECK(!blackwall::runtime::DemangleMsvcTypeName(".?AV", 4, &untouched));

    // The code predicate.
    CHECK(IsMsvcCppException(0xE06D7363u));
    CHECK(!IsMsvcCppException(0xC0000005u));

    // A real throw, caught first chance by the vectored handler above. The
    // second throw proves the handler kept the first and stayed silent for
    // the rest.
    PVOID handler = AddVectoredExceptionHandler(/*First*/ 1, &ThrowCatcher);
    CHECK(handler != nullptr);
    try {
        throw std::runtime_error("bring-up probe");
    } catch (const std::exception&) {
        // swallowed; the handler saw the record first
    }
    try {
        throw TitleSideError("title probe");
    } catch (const std::exception&) {
    }
    RemoveVectoredExceptionHandler(handler);

    CHECK(g_caught_ready == 1);
    CHECK(g_caught.NumberParameters >= 3);
    std::string names;
    CHECK(DecodeMsvcThrowTypesFromRecord(
        g_caught.ExceptionCode, g_caught.ExceptionInformation,
        g_caught.NumberParameters,
        reinterpret_cast<uint64_t>(g_caught.ExceptionAddress), &names));
    // The thrown type leads; the bases the runtime lists follow it.
    CHECK(names.rfind("std::runtime_error", 0) == 0);
    CHECK(names.find("std::exception") != std::string::npos);

    // Issue #774: the fixed-buffer decode the crash report's fault path uses
    // answers the same names.
    char fixed_names[1024] = {};
    CHECK(blackwall::runtime::DecodeMsvcThrowTypesFromRecordFixed(
        g_caught.ExceptionCode, g_caught.ExceptionInformation, g_caught.NumberParameters,
        reinterpret_cast<uint64_t>(g_caught.ExceptionAddress), fixed_names,
        sizeof(fixed_names)));
    CHECK(names == fixed_names);

    // A non-C++ code refuses before any read.
    CHECK(!DecodeMsvcThrowTypesFromRecord(0xC0000005u, nullptr, 0, 0, &names));

    // A C++ code with a broken ThrowInfo pointer refuses without faulting:
    // the RVA is out of any module, so the base lookup or the read fails.
    uintptr_t broken[3] = {0x19930520u, 0x7FFFFFFFu, 0x12345678u};
    CHECK(!DecodeMsvcThrowTypesFromRecord(0xE06D7363u, broken, 3,
                                          reinterpret_cast<uint64_t>(
                                              &ThrowCatcher),
                                          &names));

    // A C++ code with the wrong magic refuses.
    uintptr_t bad_magic[3] = {0x12345678u, 0x10u, 0x20u};
    CHECK(!DecodeMsvcThrowTypesFromRecord(0xE06D7363u, bad_magic, 3,
                                          reinterpret_cast<uint64_t>(
                                              &ThrowCatcher),
                                          &names));

    if (g_failures != 0) {
        std::fprintf(stderr, "[f73-throw-info] %d failure(s)\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "[f73-throw-info] ok\n");
    return 0;
}
