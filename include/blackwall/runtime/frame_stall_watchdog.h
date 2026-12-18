// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #617: the frame-stall watchdog on the play path.
//
// A play run either returns or hangs, and a hang used to leave no report, no
// thread dump and no exit class. This module watches the present counter the
// play path feeds and, when no frame has been presented for a bounded window,
// writes one named report block with the elapsed time since the last present,
// the frames presented, the named wait kinds parked threads recorded, the last
// shim-result ring entries, the all-thread dump and whether pipeline compiles
// are in flight, then exits the process with its own exit code so `diagnose`
// and the boot report classify the run as `stall`.
//
// The switch is class B: `BLACKWALL_FRAME_STALL_MS` defaults to 0 (off). With
// it off no watchdog thread starts, no shared page is mapped and every hook is
// one cached false check, so a boot without the switch behaves as before.
// `BLACKWALL_FRAME_STALL_REPORT` optionally names a file the report block is
// also written to, and `BLACKWALL_FRAME_STALL_GRACE_MS` sets the window a
// stalled title has to recover once before the exit (default 0: report and
// exit at the first stall window). The trigger rate is bounded to one report
// per run; a recovered title that stalls a second time exits with no second
// report.
//
// The present counter, the in-flight compile count and the wait-slot table
// live in one page every module of the process maps, keyed by the process id,
// the same shape `av_trace.cpp` and `input_evidence.cpp` use: a shim is a DLL
// with its own copy of this code, and a count made in its own statics would
// never reach the runner's watchdog. The watchdog itself takes an injectable
// present counter and clock, so the state machine is tested with no device, no
// sleep and no process exit.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "blackwall/runtime/boot_report.h"

namespace blackwall::runtime {

// The environment switches. `BLACKWALL_FRAME_STALL_MS`: positive decimal arms
// the watchdog, 0/unset/other keeps it off. `BLACKWALL_FRAME_STALL_REPORT`:
// optional file the report block is also written to.
// `BLACKWALL_FRAME_STALL_GRACE_MS`: how long a stalled title has to present a
// frame again before the exit (0 exits at the first stall window).
inline constexpr char kFrameStallSwitchName[] = "BLACKWALL_FRAME_STALL_MS";
inline constexpr char kFrameStallReportSwitchName[] = "BLACKWALL_FRAME_STALL_REPORT";
inline constexpr char kFrameStallGraceSwitchName[] = "BLACKWALL_FRAME_STALL_GRACE_MS";

inline constexpr uint32_t kDefaultFrameStallMs = 0;
inline constexpr uint32_t kDefaultFrameStallGraceMs = 0;
inline constexpr uint32_t kDefaultFrameStallPollMs = 50;
inline constexpr uint32_t kMaxFrameStallMs = 3600000;
inline constexpr uint32_t kMaxFrameStallGraceMs = 3600000;

// The distinct process exit code of a stall exit. Small and outside the
// runner's boot exit codes (1 boot error, 2 report write failure) and outside
// every NTSTATUS exception or DXGI device-removal code, so the child-process
// classification can tell it apart from a guest fault.
inline constexpr int kFrameStallExitCode = 86;

// One resolved configuration. `stall_ms` 0 leaves the watchdog off.
struct FrameStallConfig {
    uint32_t stall_ms = kDefaultFrameStallMs;
    uint32_t grace_ms = kDefaultFrameStallGraceMs;
    uint32_t poll_ms = kDefaultFrameStallPollMs;
    std::string report_path;
    bool Enabled() const noexcept { return stall_ms > 0; }
};

// Reads the three switches from the environment. A malformed, zero or
// out-of-range value keeps its default (off for the threshold, 0 for the
// grace, no file for the report path). `BLACKWALL_FRAME_STALL_MS` above
// kMaxFrameStallMs is clamped to the ceiling.
FrameStallConfig FrameStallConfigFromEnvironment();
// The same parse over explicit values, for tests.
FrameStallConfig FrameStallConfigFromValues(const char* stall_ms, const char* grace_ms,
                                            const char* report_path,
                                            const char* poll_ms = nullptr);
bool FrameStallWantedByEnvironment();

// The named wait kinds a parked thread records before it blocks. Plain
// identifiers and names only: no title, address or path.
enum class StallWaitKind : uint32_t {
    None = 0,
    FenceWait,         // a sliced fence wait (fence_wait.cpp)
    CompilePoolWait,   // a pooled compile wait (pipeline_pool.cpp)
    CompileGateWait,   // the in-flight compile-job gate (pipeline_pool.cpp)
    PresentWait,       // the present schedule wait (present_pacing.cpp)
    CommandQueueWait,  // a command-queue wait (d3d12_xs_shim.cpp)
    GuestCall,         // the in-process guest call itself
};
const char* StallWaitKindName(StallWaitKind kind) noexcept;
bool StallWaitKindFromName(const std::string& name, StallWaitKind* out) noexcept;

inline constexpr uint32_t kMaxFrameStallWaitSlots = 32;
inline constexpr uint32_t kInvalidFrameStallWaitSlot = 0xFFFFFFFFu;

// One active wait slot as the report sees it. `started_ms` is the steady
// millisecond timestamp the wait began on (FrameStallSteadyNowMs).
struct FrameStallWaitEntry {
    uint32_t slot = 0;
    uint32_t thread_id = 0;
    StallWaitKind kind = StallWaitKind::None;
    uint64_t key = 0;
    int64_t started_ms = 0;
    std::string note;
};

// Monotonic steady clock in milliseconds, shared by every module of the
// process (the Windows steady clock epoch is system-wide).
int64_t FrameStallSteadyNowMs() noexcept;

// The shared page and its producers. With the switch off every call is inert:
// `FrameStallStateArmed` caches the environment answer once and no page is
// mapped. `FrameStallStateSetArmedForTest` overrides the answer and
// `FrameStallStateResetForTest` clears the page, the override and the cache.
bool FrameStallStateArmed();
void FrameStallStateSetArmedForTest(bool armed);
void FrameStallStateResetForTest();

// Play path producers. The present counter is incremented on each presented
// frame (the shim's PresentPacingEndFrame and the Vulkan present path); the
// compile count follows the in-flight pipeline compile-job gate.
void FrameStallNotePresented();
uint64_t FrameStallPresentedCount();
void FrameStallNoteCompileInFlight(int delta) noexcept;
uint32_t FrameStallCompilesInFlight();

// Issue #617: the frame counts the watchdog's exit hook records in the boot
// report. The presented count is read from the lock-free shared page the shim's
// present path already increments; the refused, missed and late counters stay
// zero. The hook must never call the shim's present-pacing query, which takes
// the pacing mutex the stalled presenter thread holds across its vblank wait.
BootFrameCounts FrameStallExitFrameCounts() noexcept;

// Wait-slot helpers. Enter claims a free slot and records the thread id, the
// kind, the key, the start timestamp and a short note; it answers the slot
// index or kInvalidFrameStallWaitSlot when the table is full or the watchdog
// is off. Leave releases the slot; it is safe on an invalid slot. Both are
// inert (one cached armed check) while the switch is off.
uint32_t FrameStallWaitEnter(StallWaitKind kind, uint64_t key, const char* note,
                             int64_t started_ms);
uint32_t FrameStallWaitEnter(StallWaitKind kind, uint64_t key, const char* note);
void FrameStallWaitLeave(uint32_t slot) noexcept;
std::vector<FrameStallWaitEntry> FrameStallSnapshotWaitSlots();

// RAII helper around the enter/leave pair. With the watchdog off the
// constructor's enter answers kInvalidFrameStallWaitSlot and the destructor
// does nothing.
class FrameStallWaitScope {
public:
    FrameStallWaitScope(StallWaitKind kind, uint64_t key, const char* note)
        : slot_(FrameStallWaitEnter(kind, key, note)) {}
    ~FrameStallWaitScope() { FrameStallWaitLeave(slot_); }
    FrameStallWaitScope(const FrameStallWaitScope&) = delete;
    FrameStallWaitScope& operator=(const FrameStallWaitScope&) = delete;
    uint32_t slot() const noexcept { return slot_; }

private:
    uint32_t slot_;
};

// Everything one report block carries. The formatter is pure, so the report
// text is tested directly.
struct FrameStallReportInputs {
    uint32_t stall_ms = 0;
    uint32_t grace_ms = 0;
    uint64_t frames_presented = 0;
    int64_t elapsed_since_last_present_ms = 0;
    int64_t started_ms = 0;
    int64_t last_present_ms = 0;
    uint32_t compiles_in_flight = 0;
    std::string shim_ring;
    std::string thread_dump;
    std::vector<FrameStallWaitEntry> wait_slots;
    int64_t now_ms = 0;
};

// The named report block:
//   [Blackwall][frame-stall] FRAME STALL ...
// with the elapsed time since the last present, frames presented, in-flight
// pipeline compiles, one line per parked wait slot (kind, key, waited ms,
// note), the shim-result ring entries and the all-thread dump, closed by
// `[Blackwall][frame-stall] end`. Carries no personal path and no guest RVA.
std::string FormatFrameStallReport(const FrameStallReportInputs& inputs);

// The watchdog state machine. The default providers read the shared page,
// the stable clock, the shim-result ring (`AvTraceSnapshot`) and the
// all-thread dump (`DumpAllThreadsText`), and the default sink writes the
// report to stderr and to `report_path` when one is configured; a test
// replaces any of them before `Start`.
class FrameStallWatchdog {
public:
    using PresentCountFn = std::function<uint64_t()>;
    using ClockMsFn = std::function<int64_t()>;
    using WaitSlotsFn = std::function<std::vector<FrameStallWaitEntry>()>;
    using CompilesFn = std::function<uint32_t()>;
    using ShimRingFn = std::function<std::string()>;
    using ThreadDumpFn = std::function<std::string()>;
    using ReportSink = std::function<void(const std::string&)>;
    using ExitHookFn = std::function<void()>;
    using ExitFn = std::function<void(int)>;

    enum class Step : uint8_t {
        Idle,       // nothing to do
        Reported,   // first stall window: the one report was written, grace armed
        Recovered,  // the title presented a frame inside the grace window
        Exited,     // the exit decision was taken (exit hook and exit fn ran)
    };

    explicit FrameStallWatchdog(FrameStallConfig config = {});

    void SetPresentCounter(PresentCountFn fn);
    void SetClock(ClockMsFn fn);
    void SetWaitSlots(WaitSlotsFn fn);
    void SetCompilesInFlight(CompilesFn fn);
    void SetShimRing(ShimRingFn fn);
    void SetThreadDump(ThreadDumpFn fn);
    void SetReportSink(ReportSink fn);
    void SetExitHook(ExitHookFn fn);
    void SetExitFn(ExitFn fn);

    // Takes the starting timestamp and the current present count as the
    // baseline. A disabled watchdog never triggers.
    void Start();
    // One observation: reads the clock and the present count, advances the
    // state machine and answers what happened. The caller loops at the poll
    // interval until it sees Exited or stops the watchdog.
    Step Poll();

    bool Enabled() const noexcept { return config_.Enabled(); }
    bool Started() const noexcept { return started_; }
    bool ReportWritten() const noexcept { return reports_written_ != 0; }
    unsigned ReportsWritten() const noexcept { return reports_written_; }
    unsigned StallWindows() const noexcept { return stall_windows_; }
    bool RecoveredOnce() const noexcept { return recovered_once_; }
    bool InGraceWindow() const noexcept { return in_grace_; }
    bool Exited() const noexcept { return exited_; }
    int LastExitCode() const noexcept { return last_exit_code_; }
    int64_t LastPresentMs() const noexcept { return last_present_ms_; }
    const FrameStallConfig& Config() const noexcept { return config_; }

private:
    void WriteReport(int64_t now_ms, int64_t elapsed_ms);
    void ExitNow();

    FrameStallConfig config_;
    PresentCountFn present_count_;
    ClockMsFn clock_;
    WaitSlotsFn wait_slots_;
    CompilesFn compiles_;
    ShimRingFn shim_ring_;
    ThreadDumpFn thread_dump_;
    ReportSink report_sink_;
    ExitHookFn exit_hook_;
    ExitFn exit_fn_;
    bool started_ = false;
    bool in_grace_ = false;
    bool recovered_once_ = false;
    bool exited_ = false;
    unsigned reports_written_ = 0;
    unsigned stall_windows_ = 0;
    int last_exit_code_ = 0;
    int64_t started_ms_ = 0;
    int64_t last_present_ms_ = 0;
    int64_t grace_deadline_ms_ = 0;
    uint64_t last_count_ = 0;
};

// One armed watchdog thread around the in-process guest call. The runner uses
// these in `src/runtime/emulator.cpp`: `FrameStallConfigFromEnvironment` says
// whether to arm, the exit hook updates the boot report, and the process exits
// with kFrameStallExitCode from the watchdog thread itself.
void FrameStallDefaultExit(int code);

}  // namespace blackwall::runtime
