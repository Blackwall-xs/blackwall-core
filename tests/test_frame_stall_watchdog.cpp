// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #617: the frame-stall watchdog state machine with an injected present
// counter and clock, the named wait-slot registry (including a concurrent
// snapshot that must never read a torn note), the report formatter and file
// output (including an unwritable report path), the switch default-off path,
// the lock-free frame counts the exit hook records, and the stall exit-class
// classification in the boot report and the diagnose report (emitted only for
// a stall exit while the switch is armed).
//
// Device-free, no sleep and no process exit: every exit is an injected
// callback, so the whole test runs on the cpu lane.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/child_run_state.h"
#include "blackwall/runtime/diagnose_report.h"
#include "blackwall/runtime/frame_stall_watchdog.h"
#include "sx_check.h"

namespace {

using blackwall::runtime::BootExitClass;
using blackwall::runtime::FrameStallConfig;
using blackwall::runtime::FrameStallConfigFromValues;
using blackwall::runtime::FrameStallReportInputs;
using blackwall::runtime::FrameStallWaitEntry;
using blackwall::runtime::FrameStallWatchdog;
using blackwall::runtime::StallWaitKind;

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

void SetEnv(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

void TestConfigAndSwitchDefaultOff() {
    const FrameStallConfig unset = FrameStallConfigFromValues(nullptr, nullptr, nullptr);
    SX_REQUIRE(!unset.Enabled());
    SX_REQUIRE(unset.stall_ms == 0);
    SX_REQUIRE(unset.grace_ms == 0);
    SX_REQUIRE(unset.poll_ms == 50);
    SX_REQUIRE(unset.report_path.empty());

    SX_REQUIRE(!FrameStallConfigFromValues("0", nullptr, nullptr).Enabled());
    SX_REQUIRE(!FrameStallConfigFromValues("off", nullptr, nullptr).Enabled());
    SX_REQUIRE(!FrameStallConfigFromValues("-5", nullptr, nullptr).Enabled());
    SX_REQUIRE(!FrameStallConfigFromValues("12x", nullptr, nullptr).Enabled());

    const FrameStallConfig armed = FrameStallConfigFromValues("250", "400", "report.txt", "25");
    SX_REQUIRE(armed.Enabled());
    SX_REQUIRE(armed.stall_ms == 250);
    SX_REQUIRE(armed.grace_ms == 400);
    SX_REQUIRE(armed.poll_ms == 25);
    SX_REQUIRE(armed.report_path == "report.txt");
    SX_REQUIRE(FrameStallConfigFromValues("999999999", "999999999", nullptr).stall_ms ==
               blackwall::runtime::kMaxFrameStallMs);
    SX_REQUIRE(FrameStallConfigFromValues("100", "999999999", nullptr).grace_ms ==
               blackwall::runtime::kMaxFrameStallGraceMs);
    SX_REQUIRE(FrameStallConfigFromValues("100", nullptr, nullptr, "0").poll_ms == 50);

    // The environment switch is off when unset and never triggers without a
    // positive threshold.
    blackwall::runtime::FrameStallStateResetForTest();
    SetEnv(blackwall::runtime::kFrameStallSwitchName, nullptr);
    SetEnv(blackwall::runtime::kFrameStallGraceSwitchName, nullptr);
    SetEnv(blackwall::runtime::kFrameStallReportSwitchName, nullptr);
    blackwall::runtime::FrameStallStateResetForTest();
    SX_REQUIRE(!blackwall::runtime::FrameStallWantedByEnvironment());
    SX_REQUIRE(!blackwall::runtime::FrameStallStateArmed());
    const FrameStallConfig from_env = blackwall::runtime::FrameStallConfigFromEnvironment();
    SX_REQUIRE(!from_env.Enabled());
    SX_REQUIRE(from_env.report_path.empty());
    blackwall::runtime::FrameStallNotePresented();
    SX_REQUIRE(blackwall::runtime::FrameStallPresentedCount() == 0);
    SX_REQUIRE(blackwall::runtime::FrameStallWaitEnter(StallWaitKind::FenceWait, 1, "x") ==
               blackwall::runtime::kInvalidFrameStallWaitSlot);

    SetEnv(blackwall::runtime::kFrameStallSwitchName, "300");
    SetEnv(blackwall::runtime::kFrameStallGraceSwitchName, "1200");
    SetEnv(blackwall::runtime::kFrameStallReportSwitchName, "stall-report.txt");
    SX_REQUIRE(blackwall::runtime::FrameStallWantedByEnvironment());
    const FrameStallConfig configured = blackwall::runtime::FrameStallConfigFromEnvironment();
    SX_REQUIRE(configured.Enabled());
    SX_REQUIRE(configured.stall_ms == 300);
    SX_REQUIRE(configured.grace_ms == 1200);
    SX_REQUIRE(configured.report_path == "stall-report.txt");
    SetEnv(blackwall::runtime::kFrameStallSwitchName, nullptr);
    SetEnv(blackwall::runtime::kFrameStallGraceSwitchName, nullptr);
    SetEnv(blackwall::runtime::kFrameStallReportSwitchName, nullptr);
    blackwall::runtime::FrameStallStateResetForTest();
}

void TestDisabledWatchdogNeverTriggers() {
    FrameStallConfig config;
    config.stall_ms = 0;
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    int exits = 0;
    unsigned reports = 0;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetPresentCounter([]() { return uint64_t{0}; });
    watchdog.SetReportSink([&](const std::string&) { ++reports; });
    watchdog.SetExitFn([&](int) { ++exits; });
    watchdog.Start();
    SX_REQUIRE(!watchdog.Enabled());
    for (int i = 0; i < 20; ++i) {
        clock += 100000;
        SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Idle);
    }
    SX_REQUIRE(reports == 0);
    SX_REQUIRE(exits == 0);
    SX_REQUIRE(!watchdog.ReportWritten());
    SX_REQUIRE(!watchdog.Exited());
}

void TestNoTriggerWhileCounterAdvances() {
    FrameStallConfig config;
    config.stall_ms = 1000;
    config.grace_ms = 0;
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    uint64_t presented = 0;
    int exits = 0;
    unsigned reports = 0;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetPresentCounter([&]() { return presented; });
    watchdog.SetReportSink([&](const std::string&) { ++reports; });
    watchdog.SetExitFn([&](int) { ++exits; });
    watchdog.Start();
    for (int i = 0; i < 50; ++i) {
        clock += 100;
        ++presented;
        SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Idle);
    }
    SX_REQUIRE(reports == 0);
    SX_REQUIRE(exits == 0);
    SX_REQUIRE(!watchdog.ReportWritten());
}

void TestFirstTriggerReportAndGraceExit() {
    FrameStallConfig config;
    config.stall_ms = 1000;
    config.grace_ms = 500;
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    uint64_t presented = 3;
    int exits = 0;
    int exit_code = 0;
    unsigned reports = 0;
    std::string last_report;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetPresentCounter([&]() { return presented; });
    watchdog.SetCompilesInFlight([]() { return uint32_t{2}; });
    watchdog.SetShimRing([]() { return std::string("shim[0] api=x result=0\n"); });
    watchdog.SetThreadDump([]() { return std::string("thread 1 (1 frames):\n  #0 0x1000\n"); });
    watchdog.SetWaitSlots([]() {
        FrameStallWaitEntry entry;
        entry.slot = 0;
        entry.thread_id = 11;
        entry.kind = StallWaitKind::FenceWait;
        entry.key = 0x22;
        entry.started_ms = 0;
        entry.note = "fence wait";
        return std::vector<FrameStallWaitEntry>{entry};
    });
    watchdog.SetReportSink([&](const std::string& text) {
        ++reports;
        last_report = text;
    });
    watchdog.SetExitFn([&](int code) {
        ++exits;
        exit_code = code;
    });
    watchdog.Start();
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Idle);

    clock = 999;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Idle);
    SX_REQUIRE(!watchdog.ReportWritten());
    SX_REQUIRE(exits == 0);

    clock = 1000;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Reported);
    SX_REQUIRE(watchdog.ReportWritten());
    SX_REQUIRE(watchdog.ReportsWritten() == 1);
    SX_REQUIRE(watchdog.InGraceWindow());
    SX_REQUIRE(reports == 1);
    SX_REQUIRE(exits == 0);
    SX_REQUIRE(Contains(last_report, "[Blackwall][frame-stall] FRAME STALL"));
    SX_REQUIRE(Contains(last_report, "frames_presented=3"));
    SX_REQUIRE(Contains(last_report, "elapsed_since_last_present_ms=1000"));
    SX_REQUIRE(Contains(last_report, "pipeline_compiles_in_flight=2"));
    SX_REQUIRE(Contains(last_report, "wait_slots=1"));
    SX_REQUIRE(Contains(last_report, "kind=fence-wait"));
    SX_REQUIRE(Contains(last_report, "waited_ms=1000"));
    SX_REQUIRE(Contains(last_report, "shim[0] api=x result=0"));
    SX_REQUIRE(Contains(last_report, "thread 1 (1 frames):"));
    SX_REQUIRE(Contains(last_report, "[Blackwall][frame-stall] end"));

    // Still inside the grace window and still stalled: no second report.
    clock = 1499;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Idle);
    SX_REQUIRE(reports == 1);
    SX_REQUIRE(exits == 0);

    // Grace elapsed without a presented frame: exit with the stall code.
    clock = 1500;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Exited);
    SX_REQUIRE(exits == 1);
    SX_REQUIRE(exit_code == blackwall::runtime::kFrameStallExitCode);
    SX_REQUIRE(watchdog.LastExitCode() == blackwall::runtime::kFrameStallExitCode);
    SX_REQUIRE(reports == 1);
    SX_REQUIRE(watchdog.ReportsWritten() == 1);
    // A later poll never writes another report or exits again.
    clock = 5000;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Idle);
    SX_REQUIRE(reports == 1);
    SX_REQUIRE(exits == 1);
}

void TestRecoveryInsideGraceAndSecondTriggerExits() {
    FrameStallConfig config;
    config.stall_ms = 1000;
    config.grace_ms = 1000;
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    uint64_t presented = 0;
    int exits = 0;
    int exit_code = 0;
    unsigned reports = 0;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetPresentCounter([&]() { return presented; });
    watchdog.SetReportSink([&](const std::string&) { ++reports; });
    watchdog.SetExitFn([&](int code) {
        ++exits;
        exit_code = code;
    });
    watchdog.Start();

    clock = 1000;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Reported);
    SX_REQUIRE(reports == 1);

    // A frame inside the grace window recovers the title once.
    clock = 1100;
    presented = 1;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Recovered);
    SX_REQUIRE(watchdog.RecoveredOnce());
    SX_REQUIRE(!watchdog.InGraceWindow());
    SX_REQUIRE(exits == 0);
    SX_REQUIRE(watchdog.LastPresentMs() == 1100);

    // A short stall below the threshold still does not exit.
    clock = 1500;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Idle);
    SX_REQUIRE(exits == 0);

    // The second trigger exits with no second report.
    clock = 2100;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Exited);
    SX_REQUIRE(exits == 1);
    SX_REQUIRE(exit_code == blackwall::runtime::kFrameStallExitCode);
    SX_REQUIRE(reports == 1);
    SX_REQUIRE(watchdog.ReportsWritten() == 1);
    SX_REQUIRE(watchdog.StallWindows() == 2);
}

void TestGraceZeroExitsAtFirstTrigger() {
    FrameStallConfig config;
    config.stall_ms = 500;
    config.grace_ms = 0;
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    int exits = 0;
    unsigned reports = 0;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetPresentCounter([]() { return uint64_t{0}; });
    watchdog.SetReportSink([&](const std::string&) { ++reports; });
    watchdog.SetExitFn([&](int) { ++exits; });
    watchdog.Start();
    clock = 500;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Exited);
    SX_REQUIRE(reports == 1);
    SX_REQUIRE(exits == 1);
    SX_REQUIRE(watchdog.ReportsWritten() == 1);
}

void TestReportFileOutput() {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "blackwall_frame_stall_report_test.txt";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    FrameStallConfig config;
    config.stall_ms = 100;
    config.grace_ms = 0;
    config.report_path = path.string();
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetPresentCounter([]() { return uint64_t{4}; });
    watchdog.SetCompilesInFlight([]() { return uint32_t{1}; });
    watchdog.SetShimRing([]() { return std::string("shim[1] api=y result=1\n"); });
    watchdog.SetThreadDump([]() { return std::string("thread 2 (0 frames):\n"); });
    watchdog.SetWaitSlots([]() { return std::vector<FrameStallWaitEntry>{}; });
    int exits = 0;
    watchdog.SetExitFn([&](int) { ++exits; });
    watchdog.Start();
    clock = 100;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Exited);
    SX_REQUIRE(exits == 1);
    std::ifstream in(path, std::ios::binary);
    SX_REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    SX_REQUIRE(Contains(text, "[Blackwall][frame-stall] FRAME STALL"));
    SX_REQUIRE(Contains(text, "frames_presented=4"));
    SX_REQUIRE(Contains(text, "pipeline_compiles_in_flight=1"));
    SX_REQUIRE(Contains(text, "shim[1] api=y result=1"));
    SX_REQUIRE(Contains(text, "thread 2 (0 frames):"));
    SX_REQUIRE(Contains(text, "[Blackwall][frame-stall] end"));
    // The report block carries no personal path.
    SX_REQUIRE(!Contains(text, ":\\"));
    SX_REQUIRE(!Contains(text, "/Users/"));
    SX_REQUIRE(!Contains(text, "/home/"));
    std::filesystem::remove(path, ec);
}

void TestReportFileWriteFailure() {
    // Issue #617 review: an unwritable BLACKWALL_FRAME_STALL_REPORT path still
    // writes the stderr block and never stops the exit.
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "blackwall_frame_stall_report_dir";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(std::filesystem::is_directory(dir));
    FrameStallConfig config;
    config.stall_ms = 100;
    config.grace_ms = 0;
    config.report_path = dir.string();  // a directory cannot be opened as a file
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    int exits = 0;
    int exit_code = 0;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetPresentCounter([]() { return uint64_t{1}; });
    watchdog.SetExitFn([&](int code) {
        ++exits;
        exit_code = code;
    });
    watchdog.Start();
    clock = 100;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Exited);
    SX_REQUIRE(watchdog.ReportsWritten() == 1);
    SX_REQUIRE(exits == 1);
    SX_REQUIRE(exit_code == blackwall::runtime::kFrameStallExitCode);
    std::filesystem::remove_all(dir, ec);
}

void TestWaitSlotSnapshotNeverTorn() {
    // Issue #617 review: a slot's note is written under a per-slot seqlock, so
    // a snapshot taken while another thread repeatedly enters and leaves the
    // same slot never sees a partial note.
    blackwall::runtime::FrameStallStateResetForTest();
    blackwall::runtime::FrameStallStateSetArmedForTest(true);
    const char* note = "compile-pool-note";
    std::atomic<bool> stop{false};
    std::thread writer([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            const uint32_t slot = blackwall::runtime::FrameStallWaitEnter(
                StallWaitKind::CompilePoolWait, 0x44, note);
            blackwall::runtime::FrameStallWaitLeave(slot);
        }
    });
    for (int i = 0; i < 4000; ++i) {
        const std::vector<FrameStallWaitEntry> slots =
            blackwall::runtime::FrameStallSnapshotWaitSlots();
        for (const FrameStallWaitEntry& entry : slots) {
            SX_REQUIRE(entry.note.empty() || entry.note == note);
            SX_REQUIRE(entry.kind == StallWaitKind::CompilePoolWait);
            SX_REQUIRE(entry.key == 0x44);
        }
    }
    stop.store(true, std::memory_order_release);
    writer.join();
    blackwall::runtime::FrameStallStateResetForTest();
}

void TestExitHookFrameCountsLockFree() {
    // Issue #617 review: the exit hook records the presented count from the
    // lock-free shared page (FrameStallExitFrameCounts), never from the shim's
    // present-pacing query that takes the mutex a stalled presenter holds.
    blackwall::runtime::FrameStallStateResetForTest();
    blackwall::runtime::FrameStallStateSetArmedForTest(true);
    for (int i = 0; i < 5; ++i) blackwall::runtime::FrameStallNotePresented();
    const blackwall::runtime::BootFrameCounts counts =
        blackwall::runtime::FrameStallExitFrameCounts();
    SX_REQUIRE(counts.presented == 5);
    SX_REQUIRE(counts.refused == 0);
    SX_REQUIRE(counts.missed == 0);
    SX_REQUIRE(counts.late == 0);

    // The watchdog's exit hook runs on the reporting thread and returns without
    // waiting on anything but the atomic page load.
    FrameStallConfig config;
    config.stall_ms = 50;
    config.grace_ms = 0;
    FrameStallWatchdog watchdog(config);
    int64_t clock = 0;
    watchdog.SetClock([&]() { return clock; });
    watchdog.SetReportSink([&](const std::string&) {});
    uint64_t hook_presented = 0;
    bool hook_ran = false;
    watchdog.SetExitHook([&]() {
        hook_ran = true;
        hook_presented = blackwall::runtime::FrameStallExitFrameCounts().presented;
    });
    watchdog.SetExitFn([&](int) {});
    watchdog.Start();
    clock = 50;
    SX_REQUIRE(watchdog.Poll() == FrameStallWatchdog::Step::Exited);
    SX_REQUIRE(hook_ran);
    SX_REQUIRE(hook_presented == 5);
    blackwall::runtime::FrameStallStateResetForTest();
}

void TestWaitSlotRegistryAndNamedKinds() {
    blackwall::runtime::FrameStallStateResetForTest();
    blackwall::runtime::FrameStallStateSetArmedForTest(true);
    SX_REQUIRE(blackwall::runtime::FrameStallStateArmed());
    const int64_t now = blackwall::runtime::FrameStallSteadyNowMs();
    const uint32_t slot_a = blackwall::runtime::FrameStallWaitEnter(
        StallWaitKind::FenceWait, 0x11, "fence", now - 100);
    SX_REQUIRE(slot_a != blackwall::runtime::kInvalidFrameStallWaitSlot);
    const uint32_t slot_b = blackwall::runtime::FrameStallWaitEnter(
        StallWaitKind::PresentWait, 0x22, "present", now - 50);
    SX_REQUIRE(slot_b != blackwall::runtime::kInvalidFrameStallWaitSlot);
    SX_REQUIRE(slot_a != slot_b);
    std::vector<FrameStallWaitEntry> slots = blackwall::runtime::FrameStallSnapshotWaitSlots();
    SX_REQUIRE(slots.size() == 2);
    bool saw_fence = false;
    bool saw_present = false;
    for (const FrameStallWaitEntry& entry : slots) {
        SX_REQUIRE(entry.thread_id != 0);
        if (entry.kind == StallWaitKind::FenceWait) {
            saw_fence = true;
            SX_REQUIRE(entry.key == 0x11);
            SX_REQUIRE(entry.note == "fence");
            SX_REQUIRE(entry.started_ms == now - 100);
        } else if (entry.kind == StallWaitKind::PresentWait) {
            saw_present = true;
            SX_REQUIRE(entry.key == 0x22);
            SX_REQUIRE(entry.note == "present");
        }
    }
    SX_REQUIRE(saw_fence && saw_present);

    // A second thread's slot is distinguished from the main thread's.
    std::atomic<bool> parked{false};
    std::atomic<bool> release{false};
    uint32_t thread_slot = blackwall::runtime::kInvalidFrameStallWaitSlot;
    std::thread parked_thread([&]() {
        thread_slot = blackwall::runtime::FrameStallWaitEnter(
            StallWaitKind::CommandQueueWait, 0x33, "queue", now - 25);
        parked.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        blackwall::runtime::FrameStallWaitLeave(thread_slot);
    });
    while (!parked.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    slots = blackwall::runtime::FrameStallSnapshotWaitSlots();
    SX_REQUIRE(slots.size() == 3);
    bool saw_queue = false;
    for (const FrameStallWaitEntry& entry : slots) {
        if (entry.kind == StallWaitKind::CommandQueueWait) {
            saw_queue = true;
            SX_REQUIRE(entry.key == 0x33);
            SX_REQUIRE(entry.note == "queue");
        }
    }
    SX_REQUIRE(saw_queue);
    release.store(true, std::memory_order_release);
    parked_thread.join();
    blackwall::runtime::FrameStallWaitLeave(slot_a);
    blackwall::runtime::FrameStallWaitLeave(slot_b);
    SX_REQUIRE(blackwall::runtime::FrameStallSnapshotWaitSlots().empty());
    // Releasing an invalid slot is harmless.
    blackwall::runtime::FrameStallWaitLeave(blackwall::runtime::kInvalidFrameStallWaitSlot);

    StallWaitKind parsed = StallWaitKind::None;
    SX_REQUIRE(blackwall::runtime::StallWaitKindFromName("fence-wait", &parsed));
    SX_REQUIRE(parsed == StallWaitKind::FenceWait);
    SX_REQUIRE(std::string(blackwall::runtime::StallWaitKindName(StallWaitKind::PresentWait)) ==
               "present-wait");
    SX_REQUIRE(!blackwall::runtime::StallWaitKindFromName("bogus", &parsed));

    blackwall::runtime::FrameStallStateSetArmedForTest(false);
    SX_REQUIRE(blackwall::runtime::FrameStallWaitEnter(StallWaitKind::FenceWait, 1, "x") ==
               blackwall::runtime::kInvalidFrameStallWaitSlot);
    blackwall::runtime::FrameStallStateResetForTest();
}

void TestReportFormatter() {
    FrameStallReportInputs inputs;
    inputs.stall_ms = 250;
    inputs.grace_ms = 100;
    inputs.frames_presented = 7;
    inputs.elapsed_since_last_present_ms = 320;
    inputs.started_ms = 10;
    inputs.last_present_ms = 20;
    inputs.now_ms = 340;
    inputs.compiles_in_flight = 2;
    inputs.shim_ring = "shim[0] api=Test result=0\n";
    inputs.thread_dump = "thread 3 (1 frames):\n  #0 0x7ff700001000\n";
    FrameStallWaitEntry fence;
    fence.thread_id = 5;
    fence.kind = StallWaitKind::FenceWait;
    fence.key = 0x1234;
    fence.started_ms = 100;
    fence.note = "fence wait";
    FrameStallWaitEntry present;
    present.thread_id = 6;
    present.kind = StallWaitKind::PresentWait;
    present.key = 0;
    present.started_ms = 300;
    present.note = "present slot";
    inputs.wait_slots = {fence, present};
    const std::string text = blackwall::runtime::FormatFrameStallReport(inputs);
    SX_REQUIRE(Contains(text, "[Blackwall][frame-stall] FRAME STALL: no frame presented for 320 ms"));
    SX_REQUIRE(Contains(text, "(threshold 250 ms, grace 100 ms)"));
    SX_REQUIRE(Contains(text, "frames_presented=7"));
    SX_REQUIRE(Contains(text, "elapsed_since_last_present_ms=320"));
    SX_REQUIRE(Contains(text, "last_present_at_ms=20"));
    SX_REQUIRE(Contains(text, "started_at_ms=10"));
    SX_REQUIRE(Contains(text, "now_ms=340"));
    SX_REQUIRE(Contains(text, "pipeline_compiles_in_flight=2"));
    SX_REQUIRE(Contains(text, "wait_slots=2"));
    SX_REQUIRE(Contains(text, "thread=5 kind=fence-wait key=0x1234 waited_ms=240 note=fence wait"));
    SX_REQUIRE(Contains(text, "thread=6 kind=present-wait key=0x0 waited_ms=40 note=present slot"));
    SX_REQUIRE(Contains(text, "shim[0] api=Test result=0"));
    SX_REQUIRE(Contains(text, "thread 3 (1 frames):"));
    SX_REQUIRE(Contains(text, "[Blackwall][frame-stall] end"));

    FrameStallReportInputs empty = inputs;
    empty.shim_ring.clear();
    empty.thread_dump.clear();
    empty.wait_slots.clear();
    const std::string minimal = blackwall::runtime::FormatFrameStallReport(empty);
    SX_REQUIRE(Contains(minimal, "(ring empty)"));
    SX_REQUIRE(Contains(minimal, "(thread dump empty)"));
    SX_REQUIRE(Contains(minimal, "wait_slots=0"));
}

void TestExitClassStallClassification() {
    SX_REQUIRE(std::string(blackwall::runtime::BootExitClassName(BootExitClass::Stall)) == "stall");
    BootExitClass parsed = BootExitClass::Clean;
    SX_REQUIRE(blackwall::runtime::BootExitClassFromName("stall", &parsed));
    SX_REQUIRE(parsed == BootExitClass::Stall);
    SX_REQUIRE(!blackwall::runtime::BootExitClassFromName("bogus", &parsed));
    SX_REQUIRE(blackwall::runtime::BootCodeNamesFrameStall(
        static_cast<uint32_t>(blackwall::runtime::kFrameStallExitCode)));
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesFrameStall(0));
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesFrameStall(1));
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesFrameStall(2));
    SX_REQUIRE(!blackwall::runtime::BootCodeNamesFrameStall(85));
    SX_REQUIRE(blackwall::runtime::BootExitClassForProcessExit(false, 0) == BootExitClass::Clean);
    // Issue #617 review: exit code 86 names Stall only while the switch that
    // arms the watchdog is set; with the switch off it stays the pre-#617
    // guest-exit-nonzero class.
    SX_REQUIRE(blackwall::runtime::BootExitClassForProcessExit(false, 86) ==
               BootExitClass::GuestNonZero);
    SX_REQUIRE(blackwall::runtime::BootExitClassForProcessExit(false, 86, true) ==
               BootExitClass::Stall);
    SX_REQUIRE(blackwall::runtime::BootExitClassForProcessExit(true, 86, true) ==
               BootExitClass::Timeout);
    SX_REQUIRE(blackwall::runtime::BootExitClassForProcessExit(false, 1) ==
               BootExitClass::GuestNonZero);
    SX_REQUIRE(blackwall::runtime::BootExitClassForProcessExit(false, static_cast<int>(0xC0000005u)) ==
               BootExitClass::GuestFault);
    SX_REQUIRE(blackwall::runtime::BootExitClassForProcessExit(false, static_cast<int>(0x887A0005u)) ==
               BootExitClass::HostFault);

    // Diagnose classifies the stall exit code as `stall` and ranks it, but only
    // while the switch is armed: with the switch off a run that exits 86 leaves
    // the report byte-identical to the pre-#617 one (no exit_class key, no
    // finding, no verdict sentence).
    SetEnv("BLACKWALL_FRAME_STALL_MS", "250");
    SX_REQUIRE(blackwall::runtime::FrameStallWantedByEnvironment());
    blackwall::diagnose::DiagnoseOptions options;
    options.package = "synthetic";
    blackwall::diagnose::BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = blackwall::runtime::kFrameStallExitCode;
    outcome.wall_ms = 1234;
    outcome.log_path = "boot.log";
    const blackwall::diagnose::ArtifactSummary artifacts;
    const blackwall::diagnose::DiagnoseReport report =
        blackwall::diagnose::BuildDiagnoseReport(
            "[Blackwall][frame-stall] FRAME STALL: no frame presented for 320 ms\n", options,
            outcome, artifacts);
    SX_REQUIRE(report.boot_exit_class == "stall");
    bool saw_stall = false;
    for (const auto& finding : report.findings) {
        if (finding.kind == "stall") {
            saw_stall = true;
            SX_REQUIRE(finding.score == 900);
            SX_REQUIRE(Contains(finding.title, "frame stall watchd"));
            SX_REQUIRE(Contains(finding.detail, "exit class stall"));
        }
    }
    SX_REQUIRE(saw_stall);
    SX_REQUIRE(Contains(report.verdict, "frame stall watchdog"));
    SX_REQUIRE(Contains(report.verdict, "exit code 86"));
    const std::string json = blackwall::diagnose::FormatDiagnoseJson(report);
    SX_REQUIRE(Contains(json, "\"exit_class\":\"stall\""));
    const std::string markdown = blackwall::diagnose::FormatDiagnoseMarkdown(report);
    SX_REQUIRE(Contains(markdown, "exit class stall"));

    // With the switch off, an exit 86 gets no exit class and no stall finding.
    SetEnv("BLACKWALL_FRAME_STALL_MS", "");
    SX_REQUIRE(!blackwall::runtime::FrameStallWantedByEnvironment());
    const blackwall::diagnose::DiagnoseReport unarmed =
        blackwall::diagnose::BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(unarmed.boot_exit_class.empty());
    bool unarmed_stall = false;
    for (const auto& finding : unarmed.findings) {
        if (finding.kind == "stall") unarmed_stall = true;
    }
    SX_REQUIRE(!unarmed_stall);
    SX_REQUIRE(!Contains(blackwall::diagnose::FormatDiagnoseJson(unarmed), "exit_class"));
    SX_REQUIRE(!Contains(blackwall::diagnose::FormatDiagnoseMarkdown(unarmed), "exit class"));

    // A clean outcome names no exit class either, armed or not.
    outcome.exit_code = 0;
    const blackwall::diagnose::DiagnoseReport clean =
        blackwall::diagnose::BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(clean.boot_exit_class.empty());
    SX_REQUIRE(!Contains(blackwall::diagnose::FormatDiagnoseJson(clean), "exit_class"));
    SX_REQUIRE(!Contains(blackwall::diagnose::FormatDiagnoseMarkdown(clean), "exit class"));
    bool clean_stall = false;
    for (const auto& finding : clean.findings) {
        if (finding.kind == "stall") clean_stall = true;
    }
    SX_REQUIRE(!clean_stall);
}

void TestChildRunStatePage() {
    using blackwall::runtime::ChildRunStatePage;
    using blackwall::runtime::ChildRunStateSnapshot;

    // A page that was not created reads absent.
    ChildRunStatePage none;
    SX_REQUIRE(!none.created());
    SX_REQUIRE(none.name().empty());
    SX_REQUIRE(!none.Read().present);

#if defined(_WIN32)
    // The parent creates a page; until a child module marks it ready the page
    // reads absent, never a zero measurement.
    ChildRunStatePage page;
    SX_REQUIRE(page.Create());
    SX_REQUIRE(page.created());
    SX_REQUIRE(!page.name().empty());
    SX_REQUIRE(!page.Read().present);
    ChildRunStatePage second;
    SX_REQUIRE(second.Create());
    SX_REQUIRE(second.name() != page.name());

    // With the page name unset the child-side producers are inert.
    SetEnv("BLACKWALL_CHILD_RUN_STATE", "");
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateMarkReady();
    blackwall::runtime::ChildRunStateNotePresented();
    blackwall::runtime::ChildRunStateNoteRefused();
    SX_REQUIRE(!page.Read().present);

    // A child module that opens the named page marks it ready with zero
    // frames, which is a measured zero.
    SetEnv("BLACKWALL_CHILD_RUN_STATE", page.name().c_str());
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateMarkReady();
    ChildRunStateSnapshot ready = page.Read();
    SX_REQUIRE(ready.present);
    SX_REQUIRE(ready.frames_presented == 0);
    SX_REQUIRE(ready.frames_refused == 0);
    SX_REQUIRE(ready.last_present_tick_ms == 0);

    // Presented, refused frames and maximum-frames cap stops reach the page;
    // a present stamps the tick.
    for (int i = 0; i < 3; ++i) blackwall::runtime::ChildRunStateNotePresented();
    blackwall::runtime::ChildRunStateNoteRefused();
    blackwall::runtime::ChildRunStateNoteFrameCapStop();
    const ChildRunStateSnapshot counts = page.Read();
    SX_REQUIRE(counts.present);
    SX_REQUIRE(counts.frames_presented == 3);
    SX_REQUIRE(counts.frames_refused == 1);
    SX_REQUIRE(counts.max_frames_stops == 1);
    SX_REQUIRE(counts.last_present_tick_ms > 0);
    SX_REQUIRE(counts.last_present_tick_ms <=
               blackwall::runtime::ChildRunStateSteadyNowMs());
    SX_REQUIRE(!second.Read().present);

    // A producer that opens the page first also marks it ready.
    SetEnv("BLACKWALL_CHILD_RUN_STATE", second.name().c_str());
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateNotePresented();
    const ChildRunStateSnapshot opened = second.Read();
    SX_REQUIRE(opened.present);
    SX_REQUIRE(opened.frames_presented == 1);

    // A page name that maps no page is ignored and changes nothing.
    SetEnv("BLACKWALL_CHILD_RUN_STATE", "Local\\BlackwallChildRunState-0-0");
    blackwall::runtime::ChildRunStateResetForTest();
    blackwall::runtime::ChildRunStateMarkReady();
    blackwall::runtime::ChildRunStateNotePresented();
    const ChildRunStateSnapshot still_first = page.Read();
    SX_REQUIRE(still_first.present);
    SX_REQUIRE(still_first.frames_presented == 3);
    const ChildRunStateSnapshot still_second = second.Read();
    SX_REQUIRE(still_second.present);
    SX_REQUIRE(still_second.frames_presented == 1);

    SetEnv("BLACKWALL_CHILD_RUN_STATE", "");
    blackwall::runtime::ChildRunStateResetForTest();
#else
    ChildRunStatePage page;
    SX_REQUIRE(!page.Create());
    SX_REQUIRE(!page.Read().present);
#endif
}

}  // namespace

int main() {
    TestConfigAndSwitchDefaultOff();
    TestDisabledWatchdogNeverTriggers();
    TestNoTriggerWhileCounterAdvances();
    TestFirstTriggerReportAndGraceExit();
    TestRecoveryInsideGraceAndSecondTriggerExits();
    TestGraceZeroExitsAtFirstTrigger();
    TestReportFileOutput();
    TestReportFileWriteFailure();
    TestWaitSlotSnapshotNeverTorn();
    TestExitHookFrameCountsLockFree();
    TestWaitSlotRegistryAndNamedKinds();
    TestReportFormatter();
    TestExitClassStallClassification();
    TestChildRunStatePage();
    std::printf("[test_frame_stall_watchdog] all checks passed\n");
    return 0;
}
