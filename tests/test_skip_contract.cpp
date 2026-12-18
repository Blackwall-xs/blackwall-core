// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #634: proves the CTest skip contract in `tests/skip_report.h`.
//
// 1. Format: `ReportSkip` prints exactly one machine-readable line,
//    `[blackwall-skip] test=<name> reason=<reason>`, and returns 77. A newline
//    inside the reason is flattened so the record stays on one line.
// 2. Part and summary records have the documented shape the status generator
//    and a log reader expect.
// 3. Return code path: this test re-runs itself with `--simulate-skip`,
//    captures the child's stdout and exit code, and requires exit code 77 and
//    the one skip line. The test itself never skips, so CTest lists it as
//    Passed and the suite keeps a guard on the contract.

#include "skip_report.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <process.h>
#endif

#define SKIP_CHECK_EQ(actual, expected)                                        \
    do {                                                                       \
        if (!((actual) == (expected))) {                                       \
            std::cerr << "[test_skip_contract] FAILED at line " << __LINE__   \
                      << ": '" << (actual) << "' != '" << (expected) << "'\n"; \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

namespace {

using blackwall::test::kSkipReturnCode;
using blackwall::test::ReportSkip;
using blackwall::test::ReportSkippedPart;
using blackwall::test::ReportSkipSummary;

// Captures stdout while `emit` runs.
template <typename Emit>
std::string CaptureStdout(Emit emit) {
    std::ostringstream capture;
    std::streambuf* previous = std::cout.rdbuf(capture.rdbuf());
    emit();
    std::cout.rdbuf(previous);
    return capture.str();
}

void CheckFormat() {
    int skip_code = kSkipReturnCode;
    SKIP_CHECK_EQ(skip_code, 77);
    int rc = 0;
    const std::string skip_text = CaptureStdout([&rc]() {
        rc = ReportSkip("test_skip_contract", "two words\nand a newline");
    });
    SKIP_CHECK_EQ(rc, kSkipReturnCode);
    const std::string expected_skip =
        "[blackwall-skip] test=test_skip_contract reason=two words and a newline\n";
    SKIP_CHECK_EQ(skip_text, expected_skip);
    SKIP_CHECK_EQ(skip_text.find('\n'), skip_text.size() - 1);

    const std::string part_text = CaptureStdout([]() {
        ReportSkippedPart("test_skip_contract", "case=x", "not on this host");
    });
    SKIP_CHECK_EQ(part_text,
                  std::string("[blackwall-skip-part] test=test_skip_contract part=case=x "
                              "reason=not on this host\n"));

    const std::string summary_text = CaptureStdout([]() {
        ReportSkipSummary("test_skip_contract", 7u, 2u);
    });
    SKIP_CHECK_EQ(summary_text,
                  std::string("[blackwall-skip-summary] test=test_skip_contract ran=7 "
                              "skipped=2\n"));
}

#if defined(_WIN32)
void CheckChildReturnCode(const char* self) {
    namespace fs = std::filesystem;
    const fs::path out_path =
        fs::temp_directory_path() /
        ("blackwall_skip_contract_" + std::to_string(_getpid()) + ".log");
    std::cout.flush();
    std::fflush(stdout);
    const int saved = _dup(_fileno(stdout));
    SX_REQUIRE(saved >= 0);
    FILE* redirected = nullptr;
    SX_REQUIRE(freopen_s(&redirected, out_path.string().c_str(), "w", stdout) == 0);
    SX_REQUIRE(redirected != nullptr);
    char arg0[1024];
    std::snprintf(arg0, sizeof(arg0), "%s", self);
    char arg1[] = "--simulate-skip";
    char* const args[] = {arg0, arg1, nullptr};
    const intptr_t rc = _spawnv(_P_WAIT, arg0, args);
    std::fflush(stdout);
    const int restored = _dup2(saved, _fileno(stdout));
    _close(saved);
    std::cout.clear();
    SX_REQUIRE(restored == 0);
    std::ifstream in(out_path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    in.close();
    std::error_code ignored;
    fs::remove(out_path, ignored);
    SKIP_CHECK_EQ(static_cast<int>(rc), kSkipReturnCode);
    SKIP_CHECK_EQ(buffer.str(),
                  std::string("[blackwall-skip] test=test_skip_contract "
                              "reason=simulated skip from the child run\n"));
}
#endif

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--simulate-skip") == 0) {
        return ReportSkip("test_skip_contract", "simulated skip from the child run");
    }
    CheckFormat();
#if defined(_WIN32)
    SX_REQUIRE(argc >= 1);
    CheckChildReturnCode(argv[0]);
#endif
    std::cout << "[test_skip_contract] the skip helper prints one machine-readable "
                 "line and returns the skip return code 77\n";
    return 0;
}
