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

// Issue #1228: child guest job object containment.
//
// The bounded boot creates every child guest suspended, assigns it to a Win32
// Job Object configured with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE and resumes it.
// These tests re-run this binary as the child and check:
//
//   * closing the job handle terminates a child that is still sleeping;
//   * a normal child keeps its exit code and writes the same log evidence;
//   * the bounded-boot timeout path kills and reaps its child cleanly;
//   * an armed job setup failure names the refusal in the boot log and keeps
//     the child exit code on the bounded fallback path.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/runtime/bounded_boot.h"
#include "blackwall/runtime/child_run_state.h"
#include "blackwall/runtime/run_evidence.h"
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

#if defined(_WIN32)
using blackwall::runtime::BoundedBootOutcome;
using blackwall::runtime::BoundedBootRequest;
using blackwall::runtime::ChildJobArmStage;
using blackwall::runtime::ChildJobObject;

std::string TempFilePath(const std::string& name) {
    std::error_code error;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(error);
    const std::filesystem::path base = error ? std::filesystem::path(".") : dir;
    return (base / ("blackwall-child-job-" + std::to_string(_getpid()) + "-" + name))
        .string();
}

// Returns true when the process was started as a synthetic child by one of the
// tests below. The parent runs the same binary with one of these arguments.
bool RunSyntheticChild(int argc, char** argv, int* exit_code) {
    if (argc < 2) return false;
    if (std::strcmp(argv[1], "--sleep-child") == 0) {
        const unsigned long ms = argc >= 3 ? std::strtoul(argv[2], nullptr, 10) : 0;
        Sleep(ms);
        *exit_code = 0;
        return true;
    }
    if (std::strcmp(argv[1], "--exit-child") == 0) {
        const int code = argc >= 3 ? std::atoi(argv[2]) : 0;
        std::printf("[child] exiting code=%d\n", code);
        std::fflush(stdout);
        *exit_code = code;
        return true;
    }
    if (std::strcmp(argv[1], "--sleep-then-write") == 0) {
        const unsigned long ms = argc >= 3 ? std::strtoul(argv[2], nullptr, 10) : 0;
        const char* path = argc >= 4 ? argv[3] : "";
        Sleep(ms);
        if (path != nullptr && path[0] != '\0') {
            std::FILE* file = std::fopen(path, "wb");
            if (file != nullptr) {
                std::fputs("late\n", file);
                std::fclose(file);
            }
        }
        *exit_code = 0;
        return true;
    }
    return false;
}

// A child still sleeping is terminated when the job handle closes, so it can
// never outlive its runner.
void TestChildJobKillsOnClose() {
    const std::string executable = blackwall::runtime::CurrentExecutablePath();
    std::string command =
        blackwall::runtime::BuildCommandLine(executable, {"--sleep-child", "60000"});
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    SX_REQUIRE(CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                              CREATE_SUSPENDED, nullptr, nullptr, &startup, &process) != FALSE);

    ChildJobObject job;
    std::string refusal;
    SX_REQUIRE(job.Create(&refusal));
    SX_REQUIRE(job.open());
    SX_REQUIRE(job.Assign(process.hProcess, &refusal));
    SX_REQUIRE(ResumeThread(process.hThread) != static_cast<DWORD>(-1));

    // The child enters its 60 s sleep; closing the job must terminate it well
    // inside the wait below.
    Sleep(100);
    SX_REQUIRE(WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT);
    job.Close();
    SX_REQUIRE(!job.open());
    SX_REQUIRE(WaitForSingleObject(process.hProcess, 5000) == WAIT_OBJECT_0);
    DWORD exit_code = STILL_ACTIVE;
    SX_REQUIRE(GetExitCodeProcess(process.hProcess, &exit_code) != FALSE);
    SX_REQUIRE(exit_code != STILL_ACTIVE);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}

// A normal child exits with the same code and writes the same log evidence as
// before, and the boot reports it as job contained.
void TestBoundedBootNormalChildExit() {
    const std::string log_path = TempFilePath("normal.log");
    std::error_code error;
    std::filesystem::remove(log_path, error);

    BoundedBootRequest request;
    request.executable = blackwall::runtime::CurrentExecutablePath();
    request.args = {"--exit-child", "7"};
    request.timeout_seconds = 30;
    request.log_path = log_path;
    request.label = "child-job-test";
    const BoundedBootOutcome outcome = blackwall::runtime::RunBoundedBoot(request);

    SX_REQUIRE(outcome.ran);
    SX_REQUIRE(!outcome.timed_out);
    SX_REQUIRE(outcome.exit_code == 7);
    SX_REQUIRE(outcome.job_contained);
    SX_REQUIRE(outcome.job_containment_refusal.empty());
    const std::string log = blackwall::runtime::ReadWholeFile(log_path);
    SX_REQUIRE(log.find("[child] exiting code=7") != std::string::npos);
    SX_REQUIRE(log.find(blackwall::kRunEvidenceChildJobRefusalReason) == std::string::npos);
    std::filesystem::remove(log_path, error);
}

// The bounded-boot timeout path kills and reaps its child cleanly: the child
// never reaches its late write and the timeout exit code stays the same.
void TestBoundedBootTimeoutKillsAndReaps() {
    const std::string marker = TempFilePath("late-marker.txt");
    const std::string log_path = TempFilePath("timeout.log");
    std::error_code error;
    std::filesystem::remove(marker, error);
    std::filesystem::remove(log_path, error);

    BoundedBootRequest request;
    request.executable = blackwall::runtime::CurrentExecutablePath();
    request.args = {"--sleep-then-write", "60000", marker};
    request.timeout_seconds = 1;
    request.log_path = log_path;
    request.label = "child-job-timeout-test";
    const BoundedBootOutcome outcome = blackwall::runtime::RunBoundedBoot(request);

    SX_REQUIRE(outcome.ran);
    SX_REQUIRE(outcome.timed_out);
    SX_REQUIRE(outcome.exit_code == 0xDEAD);
    SX_REQUIRE(outcome.job_contained);
    SX_REQUIRE(!std::filesystem::exists(marker, error));
    std::filesystem::remove(log_path, error);
}

// Being armed to fail at a job setup stage names the refusal in the boot log
// evidence and keeps the child exit code on the bounded fallback path.
void TestChildJobRefusalNamedInEvidence() {
    struct StageCase {
        ChildJobArmStage stage;
        const char* name;
    };
    const StageCase cases[] = {
        {ChildJobArmStage::kCreate, blackwall::runtime::kChildJobRefusalCreate},
        {ChildJobArmStage::kConfigure, blackwall::runtime::kChildJobRefusalConfigure},
        {ChildJobArmStage::kAssign, blackwall::runtime::kChildJobRefusalAssign},
    };
    for (const StageCase& item : cases) {
        const std::string log_path =
            TempFilePath(std::string("refusal-") + item.name + ".log");
        std::error_code error;
        std::filesystem::remove(log_path, error);

        blackwall::runtime::ChildJobArmFailureForTest(item.stage);
        BoundedBootRequest request;
        request.executable = blackwall::runtime::CurrentExecutablePath();
        request.args = {"--exit-child", "5"};
        request.timeout_seconds = 30;
        request.log_path = log_path;
        request.label = "child-job-refusal-test";
        const BoundedBootOutcome outcome = blackwall::runtime::RunBoundedBoot(request);
        blackwall::runtime::ChildJobResetFailureForTest();

        SX_REQUIRE(outcome.ran);
        SX_REQUIRE(!outcome.timed_out);
        // The fallback path preserves the child exit code.
        SX_REQUIRE(outcome.exit_code == 5);
        SX_REQUIRE(!outcome.job_contained);
        SX_REQUIRE(outcome.job_containment_refusal == item.name);
        const std::string log = blackwall::runtime::ReadWholeFile(log_path);
        SX_REQUIRE(log.find(blackwall::kRunEvidenceChildJobRefusalReason) != std::string::npos);
        SX_REQUIRE(log.find(std::string("stage=") + item.name) != std::string::npos);
        SX_REQUIRE(log.find("[child] exiting code=5") != std::string::npos);
        std::filesystem::remove(log_path, error);
    }
}
#endif

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    int synthetic_exit_code = 0;
    if (RunSyntheticChild(argc, argv, &synthetic_exit_code)) {
        return synthetic_exit_code;
    }
#else
    (void)argc;
    (void)argv;
#endif
    TestChildRunStatePageRoundTrip();
    TestChildRunStateConcurrentConsistency();
    TestChildRunStateVersionMismatch();
#if defined(_WIN32)
    TestChildJobKillsOnClose();
    TestBoundedBootNormalChildExit();
    TestBoundedBootTimeoutKillsAndReaps();
    TestChildJobRefusalNamedInEvidence();
#else
    TestChildRunStatePosixCleanup();
#endif
    std::printf("[child-run-state] all checks passed\n");
    return 0;
}
