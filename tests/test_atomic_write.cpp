// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1015: the atomic writer's open retry path and attempt accounting.
//
// `std::fopen` reports a failed temporary-file open through errno (EACCES is
// 13, EBUSY is 16), while IsTransientReplaceError on Windows switches on Win32
// codes (ERROR_ACCESS_DENIED is 5, ERROR_SHARING_VIOLATION is 32). This test
// makes the temporary path a directory (fopen refuses it with EACCES) and
// checks that:
//
//   * a refused temporary open is classified as transient and spends the retry
//     budget, with outcome.attempts counting every open attempt and
//     outcome.last_error naming the Win32 code;
//   * the same refusal clearing mid-call lets a later open succeed and the
//     call reports the attempts it spent on the open plus the replace;
//   * a non-transient open failure (a missing parent directory) stops after
//     one attempt and reports ERROR_FILE_NOT_FOUND;
//   * a successful write of a new file reports one attempt and the payload.
//
// The temporary name is the final path plus `.tmp<counter>`, and the counter
// starts at zero in a fresh test process, so each call below knows the exact
// temporary path it must obstruct.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "blackwall/core/atomic_write.h"
#include "skip_report.h"
#include "sx_check.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

std::string MakeTempRoot() {
    static int counter = 0;
    std::filesystem::path base(BLACKWALL_BINARY_DIR);
    const std::filesystem::path root =
        base / ("bw-atomic-write-" + std::to_string(++counter));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root);
    return root.string();
}

std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::string text;
    in.seekg(0, std::ios::end);
    text.resize(static_cast<size_t>(in.tellg()));
    in.seekg(0, std::ios::beg);
    if (!text.empty()) in.read(&text[0], static_cast<std::streamsize>(text.size()));
    return text;
}

void TestAtomicWriteSuccess() {
    const std::string root = MakeTempRoot();
    const std::string target = root + "/plain.bin";
    const std::string payload = "blackwall-atomic-write";
    const blackwall::AtomicWriteOutcome outcome =
        blackwall::WriteFileAtomicWithRetry(target, payload.data(), payload.size());
    SX_REQUIRE(outcome.ok);
    SX_REQUIRE(outcome.attempts == 1u);
    SX_REQUIRE(outcome.last_error == 0u);
    SX_REQUIRE(ReadFile(target) == payload);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

#if defined(_WIN32)
// The transient open classification and attempt accounting of issue #1015.
// Runs in its own process so the temporary-file counter starts at zero.
void TestTransientOpenRetryAccounting() {
    const std::string root = MakeTempRoot();
    const blackwall::AtomicWriteOptions quick{3u, 1u};

    // Call 0: obstruct `final.tmp0` with a directory so fopen fails with EACCES
    // (13). The transient Win32 classification must recognise it and spend the
    // whole retry budget, counting all three open attempts.
    {
        const std::string target = root + "/denied.bin";
        const std::string temp = target + ".tmp0";
        std::error_code ec;
        std::filesystem::create_directories(temp, ec);
        SX_REQUIRE(std::filesystem::is_directory(temp));
        const blackwall::AtomicWriteOutcome outcome =
            blackwall::WriteFileAtomicWithRetry(target, "abc", 3, quick);
        SX_REQUIRE(!outcome.ok);
        SX_REQUIRE(outcome.attempts == quick.max_attempts);
        SX_REQUIRE(outcome.last_error == ERROR_ACCESS_DENIED);
        SX_REQUIRE(blackwall::IsTransientReplaceError(outcome.last_error));
        std::filesystem::remove_all(temp, ec);
    }

    // Call 1: the same refusal clears while the writer still has budget. The
    // first two opens fail transiently, the third succeeds and the replace
    // lands: attempts is the two failed opens plus the one replace attempt.
    {
        const std::string target = root + "/recovers.bin";
        const std::string temp = target + ".tmp1";
        std::error_code ec;
        std::filesystem::create_directories(temp, ec);
        SX_REQUIRE(std::filesystem::is_directory(temp));
        std::thread releaser([temp] {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            std::error_code remove_ec;
            std::filesystem::remove_all(temp, remove_ec);
        });
        const blackwall::AtomicWriteOptions patient{20u, 40u};
        const std::string payload = "payload-after-open-retry";
        const blackwall::AtomicWriteOutcome outcome =
            blackwall::WriteFileAtomicWithRetry(target, payload.data(), payload.size(),
                                                patient);
        releaser.join();
        SX_REQUIRE(outcome.ok);
        SX_REQUIRE(outcome.attempts >= 3u);
        SX_REQUIRE(outcome.attempts < patient.max_attempts);
        SX_REQUIRE(outcome.last_error == 0u);
        SX_REQUIRE(ReadFile(target) == payload);
        SX_REQUIRE(!std::filesystem::exists(temp));
    }

    // Call 2: a missing parent directory is a non-transient open failure: one
    // attempt, the mapped ERROR_FILE_NOT_FOUND, and no invented retries.
    {
        const std::string target = root + "/missing-dir/never.bin";
        const blackwall::AtomicWriteOutcome outcome =
            blackwall::WriteFileAtomicWithRetry(target, "abc", 3, quick);
        SX_REQUIRE(!outcome.ok);
        SX_REQUIRE(outcome.attempts == 1u);
        SX_REQUIRE(outcome.last_error == ERROR_FILE_NOT_FOUND);
        SX_REQUIRE(!blackwall::IsTransientReplaceError(outcome.last_error));
    }

    // The transient replacement codes the open mapping relies on.
    SX_REQUIRE(blackwall::IsTransientReplaceError(ERROR_ACCESS_DENIED));
    SX_REQUIRE(blackwall::IsTransientReplaceError(ERROR_SHARING_VIOLATION));
    SX_REQUIRE(blackwall::IsTransientReplaceError(ERROR_LOCK_VIOLATION));

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}
#endif

}  // namespace

int main() {
#if defined(_WIN32)
    // First, so the temporary-file counter this process shares starts at zero
    // and the obstructed `.tmp0` and `.tmp1` names are the ones the writer picks.
    TestTransientOpenRetryAccounting();
#else
    blackwall::test::ReportSkippedPart("test_atomic_write", "windows-open-retry",
                                       "Windows open-retry checks skipped on this host");
    blackwall::test::ReportSkipSummary("test_atomic_write", 1u, 1u);
#endif
    TestAtomicWriteSuccess();
    std::printf("[atomic-write] all checks passed\n");
    return 0;
}
