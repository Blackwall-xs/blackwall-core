// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The CTest skip contract (issue #634). A test whose live half cannot run on
// this host reports it through this header instead of returning 0, so CTest
// lists the target as Skipped and never as Passed. The contract is:
//
//   * Exit code kSkipReturnCode (77), registered as `SKIP_RETURN_CODE 77` on
//     every test that can skip in CMakeLists.txt. CTest reports such a test as
//     Skipped and the suite still exits 0.
//   * One machine-readable line on stdout naming the test and the reason:
//
//       [blackwall-skip] test=<name> reason=<reason>
//
//     `tools/generate_status.py` reads that line from the build tree's
//     LastTest.log to count the skips.
//
// A test that ran its live half and skipped only some cases records each
// skipped part with the `-part` line and closes with the `-summary` line; a
// test whose live half did not run at all returns `ReportSkip` (77). A failure
// is always returned as 1 and wins over a skip.

#pragma once

#include <iostream>
#include <string>

namespace blackwall::test {

inline constexpr int kSkipReturnCode = 77;

// The machine-readable lines are one line each, so a reason from a driver or a
// library message cannot split the record.
inline std::string SingleLine(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back((c == '\n' || c == '\r') ? ' ' : c);
    }
    return out;
}

// Prints the one machine-readable skip line for `test_name` and returns the
// CTest skip return code. Use as `return blackwall::test::ReportSkip(...)`.
inline int ReportSkip(const char* test_name, const std::string& reason) {
    std::cout << "[blackwall-skip] test=" << test_name
              << " reason=" << SingleLine(reason) << "\n";
    std::cout.flush();
    return kSkipReturnCode;
}

// Records one skipped part of a test whose live half ran, naming the adapter
// or case and the reason. Does not change the exit code on its own.
inline void ReportSkippedPart(const char* test_name, const std::string& part,
                              const std::string& reason) {
    std::cout << "[blackwall-skip-part] test=" << test_name
              << " part=" << SingleLine(part) << " reason=" << SingleLine(reason)
              << "\n";
    std::cout.flush();
}

// Closes a run that skipped some live cases with the counts that ran and that
// were skipped, so the log carries the same figure the human summary prints.
inline void ReportSkipSummary(const char* test_name, unsigned ran, unsigned skipped) {
    std::cout << "[blackwall-skip-summary] test=" << test_name << " ran=" << ran
              << " skipped=" << skipped << "\n";
    std::cout.flush();
}

}  // namespace blackwall::test
