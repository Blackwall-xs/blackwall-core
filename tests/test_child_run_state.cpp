// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1015: the child run-state page's sequence lock.
//
// The parent reads one snapshot of the shared child run-state page while the
// child keeps publishing multi-field input and save blocks and the
// variable-length redacted save key. Without a sequence lock around those
// writes a parent read can see a half-updated block: the new save sequence
// beside the old write count, a save marked present before its key bytes are
// visible, or a changed-reading count that disagrees with the poll and reading
// counters. This test runs the producers on one thread while another thread
// reads snapshots and checks the invariants that every consistent block keeps:
//
//   * `save.sequence - 1 == save.write_count` and
//     `save.bytes_written == save.write_count` after the provider open and one
//     byte written per call;
//   * `save.key` is either empty or the complete redacted key once
//     `save.present` is set;
//   * every changed input reading counts one poll, one reading and one change,
//     so `input_polls[0] == input_changes[0]`,
//     `input_readings[0] == input_changes[0]` and
//     `input_changes[0] == input_changes_recorded`.
//
// A snapshot that breaks any invariant is counted as torn and fails the test.

#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "blackwall/runtime/child_run_state.h"
#include "sx_check.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using blackwall::runtime::ChildRunStatePage;
using blackwall::runtime::ChildRunStateSnapshot;

constexpr char kSaveKey[] = "redacted-save-key-0001";

void SetChildRunStateEnvironment(const std::string& value) {
#if defined(_WIN32)
    _putenv_s(blackwall::runtime::kChildRunStateSwitchName, value.c_str());
#else
    if (value.empty()) {
        unsetenv(blackwall::runtime::kChildRunStateSwitchName);
    } else {
        setenv(blackwall::runtime::kChildRunStateSwitchName, value.c_str(), 1);
    }
#endif
}

ChildRunStateSnapshot ReadSnapshot(const ChildRunStatePage& page) {
    return page.Read();
}

void TestChildRunStatePageRoundTrip() {
    ChildRunStatePage page;
    SX_REQUIRE(page.Create());
    const std::string previous =
        std::getenv(blackwall::runtime::kChildRunStateSwitchName) != nullptr
            ? std::getenv(blackwall::runtime::kChildRunStateSwitchName)
            : "";
    SetChildRunStateEnvironment(page.name());
    blackwall::runtime::ChildRunStateResetForTest();

    // An unready page reads absent, never a zero measurement. Attaching the
    // child side publishes the ready marker, so this is checked first.
    SX_REQUIRE(!ReadSnapshot(page).present);
    SX_REQUIRE(blackwall::runtime::ChildRunStateAttached());
    SX_REQUIRE(ReadSnapshot(page).present);

    blackwall::runtime::ChildRunStateNotePresented();
    blackwall::runtime::ChildRunStateNoteRefused();
    blackwall::runtime::ChildRunStateNoteInputReading(0, true);
    blackwall::runtime::ChildRunStateNoteSaveProviderOpened(kSaveKey);
    blackwall::runtime::ChildRunStateNoteSaveBlobWritten(7);
    blackwall::runtime::ChildRunStateNoteInputReading(0, true);

    const ChildRunStateSnapshot snapshot = ReadSnapshot(page);
    SX_REQUIRE(snapshot.present);
    SX_REQUIRE(snapshot.frames_presented == 1u);
    SX_REQUIRE(snapshot.frames_refused == 1u);
    SX_REQUIRE(snapshot.input_polls[0] == 2u);
    SX_REQUIRE(snapshot.input_readings[0] == 2u);
    SX_REQUIRE(snapshot.input_changes[0] == 2u);
    SX_REQUIRE(snapshot.input_changes_recorded == 2u);
    SX_REQUIRE(snapshot.save.present);
    SX_REQUIRE(snapshot.save.key == kSaveKey);
    SX_REQUIRE(snapshot.save.sequence == 2u);
    SX_REQUIRE(snapshot.save.write_count == 1u);
    SX_REQUIRE(snapshot.save.bytes_written == 7u);

    blackwall::runtime::ChildRunStateResetForTest();
    SetChildRunStateEnvironment(previous);
}

void TestChildRunStateConcurrentConsistency() {
    ChildRunStatePage page;
    SX_REQUIRE(page.Create());
    const std::string previous =
        std::getenv(blackwall::runtime::kChildRunStateSwitchName) != nullptr
            ? std::getenv(blackwall::runtime::kChildRunStateSwitchName)
            : "";
    SetChildRunStateEnvironment(page.name());
    blackwall::runtime::ChildRunStateResetForTest();
    SX_REQUIRE(blackwall::runtime::ChildRunStateAttached());

    // Arm the page with the provider open and the key published, so the
    // concurrent writers bump the save and input blocks from a known state.
    blackwall::runtime::ChildRunStateMarkReady();
    blackwall::runtime::ChildRunStateNoteSaveProviderOpened(kSaveKey);

    std::atomic<bool> committed{false};
    std::atomic<bool> torn{false};
    std::atomic<int> torn_save{0};
    std::atomic<int> torn_input{0};
    std::atomic<int> torn_key{0};
    constexpr int kIterations = 200000;

    std::thread writer([&]() {
        for (int i = 0; i < kIterations; ++i) {
            blackwall::runtime::ChildRunStateNoteSaveBlobWritten(1);
            blackwall::runtime::ChildRunStateNoteInputReading(0, true);
        }
        committed.store(true, std::memory_order_release);
    });

    std::thread reader([&]() {
        for (;;) {
            const ChildRunStateSnapshot snapshot = page.Read();
            if (!snapshot.present) {
                torn.store(true, std::memory_order_relaxed);
                break;
            }
            // Save block: one provider open incremented the sequence before the
            // writes, so sequence is one above the write count.
            if (snapshot.save.sequence - 1u != snapshot.save.write_count ||
                snapshot.save.bytes_written != snapshot.save.write_count) {
                torn_save.fetch_add(1, std::memory_order_relaxed);
                torn.store(true, std::memory_order_relaxed);
            }
            if (snapshot.save.present && snapshot.save.key != kSaveKey) {
                torn_key.fetch_add(1, std::memory_order_relaxed);
                torn.store(true, std::memory_order_relaxed);
            }
            if (snapshot.input_polls[0] != snapshot.input_changes[0] ||
                snapshot.input_readings[0] != snapshot.input_changes[0] ||
                snapshot.input_changes_recorded != snapshot.input_changes[0]) {
                torn_input.fetch_add(1, std::memory_order_relaxed);
                torn.store(true, std::memory_order_relaxed);
            }
            if (committed.load(std::memory_order_acquire)) break;
        }
    });

    writer.join();
    reader.join();

    SX_REQUIRE(torn_save.load() == 0);
    SX_REQUIRE(torn_input.load() == 0);
    SX_REQUIRE(torn_key.load() == 0);
    SX_REQUIRE(!torn.load());

    const ChildRunStateSnapshot final_snapshot = page.Read();
    SX_REQUIRE(final_snapshot.present);
    SX_REQUIRE(final_snapshot.save.sequence ==
               static_cast<uint64_t>(kIterations) + 1u);
    SX_REQUIRE(final_snapshot.save.write_count == static_cast<uint64_t>(kIterations));
    SX_REQUIRE(final_snapshot.save.bytes_written == static_cast<uint64_t>(kIterations));
    SX_REQUIRE(final_snapshot.input_polls[0] == static_cast<uint64_t>(kIterations));
    SX_REQUIRE(final_snapshot.input_readings[0] == static_cast<uint64_t>(kIterations));
    SX_REQUIRE(final_snapshot.input_changes[0] == static_cast<uint64_t>(kIterations));
    SX_REQUIRE(final_snapshot.input_changes_recorded == static_cast<uint64_t>(kIterations));
    SX_REQUIRE(final_snapshot.save.key == kSaveKey);

    blackwall::runtime::ChildRunStateResetForTest();
    SetChildRunStateEnvironment(previous);
}

// A mismatched layout version reads absent and a producer refuses to write it.
void TestChildRunStateVersionMismatch() {
    ChildRunStatePage page;
    SX_REQUIRE(page.Create());
    const std::string previous =
        std::getenv(blackwall::runtime::kChildRunStateSwitchName) != nullptr
            ? std::getenv(blackwall::runtime::kChildRunStateSwitchName)
            : "";
    SetChildRunStateEnvironment(page.name());
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateNotePresented();
    SX_REQUIRE(page.Read().present);
    page.SetVersionForTest(2);
    SX_REQUIRE(!page.Read().present);
    blackwall::runtime::ChildRunStateResetForTest();
    SX_REQUIRE(!blackwall::runtime::ChildRunStateAttached());
    SetChildRunStateEnvironment(previous);
}

#if !defined(_WIN32)
void TestChildRunStatePosixCleanup() {
    std::string name;
    {
        ChildRunStatePage page;
        SX_REQUIRE(page.Create());
        name = page.name();
        SX_REQUIRE(!name.empty() && name[0] == '/');
        SetChildRunStateEnvironment(name);
        blackwall::runtime::ChildRunStateResetForTest();
        blackwall::runtime::ChildRunStateNotePresented();
        SX_REQUIRE(page.Read().present);
        SX_REQUIRE(page.Read().frames_presented == 1u);
        blackwall::runtime::ChildRunStateResetForTest();
        SetChildRunStateEnvironment("");
    }
    const int fd = shm_open(name.c_str(), O_RDWR, 0600);
    SX_REQUIRE(fd < 0);
    if (fd >= 0) close(fd);
}
#endif

}  // namespace

int main() {
    TestChildRunStatePageRoundTrip();
    TestChildRunStateConcurrentConsistency();
    TestChildRunStateVersionMismatch();
#if !defined(_WIN32)
    TestChildRunStatePosixCleanup();
#endif
    std::printf("[child-run-state] all checks passed\n");
    return 0;
}
