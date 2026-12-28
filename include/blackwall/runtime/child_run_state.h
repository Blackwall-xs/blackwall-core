// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #747: the child-published run-state page.
//
// `--mode child` runs the guest in its own process, where the parent cannot
// reach the shim's present counters. One named page, created by the parent for
// the child boot and named in the child environment, carries what the child
// observed: frames presented, frames refused, the steady-clock tick of the
// last present and a ready marker.
//
// The switch is the page name in the environment (`BLACKWALL_CHILD_RUN_STATE`),
// a class B switch: the parent creates the page and publishes the name only
// for a child boot, and a process with no page name set maps nothing and writes
// nothing, so the child path behaves as before. The parent polls the page in
// its frame-stall watchdog thread so the stall watchdog covers a child boot,
// and reads it at child exit to fill `frames` in the boot report.
//
// A page the child never marked ready is reported absent (`present` false) and
// is never read as a zero measurement: a child that never loaded the shim has
// not measured zero frames, it has measured nothing. A child that loaded the
// shim and presented no frame marks the page ready with zero frames, which is
// a measured zero.
//
// The page layout is one struct of lock-free atomics inside the mapping. It is
// an internal detail of child_run_state.cpp; no header consumer sees it.
//
// Issue #926: the page also carries the guest process's input counters and a
// fixed save-counter block, so a child boot's evidence record can be finalized
// by the parent after the child is reaped. The guest input and save paths
// mirror their counters into the page whenever the page is armed, and the
// parent's input and save evidence guards read the same snapshot for a child
// boot. A page whose layout version does not match this build still reads as
// absent, so an older or newer child module can never publish a mismatched
// block.

#include <cstddef>
#include <cstdint>
#include <string>

namespace blackwall::runtime {

// The page name in the child environment: the parent publishes it before it
// creates the child process, and the child's module maps that named page.
inline constexpr char kChildRunStateSwitchName[] = "BLACKWALL_CHILD_RUN_STATE";

// Monotonic steady clock in milliseconds, the same epoch
// `FrameStallSteadyNowMs` uses (the Windows steady clock epoch is shared by
// every process on the host).
int64_t ChildRunStateSteadyNowMs() noexcept;

// The input device kinds the guest input counters track (the three virtual
// devices the GameInput shim serves, in input_evidence.h order).
inline constexpr uint32_t kChildRunStateInputKindCount = 3;

// Issue #926: the fixed save-counter block the guest save path mirrors into
// the child run-state page. `key` is the generated redacted save key of the
// save evidence producer; it holds at most kChildRunStateSaveKeyCapacity - 1
// characters. The block is fixed-size so the page layout stays one flat struct
// of atomics.
inline constexpr size_t kChildRunStateSaveKeyCapacity = 24;
struct ChildSaveCounters {
    std::string key;
    bool present = false;
    uint64_t write_count = 0;
    uint64_t readback_count = 0;
    uint64_t bytes_written = 0;
    uint64_t sequence = 0;
    bool readback_ok = false;
    bool restart_ok = false;
    bool restart_cross_process = false;
    uint64_t ledger_ignored = 0;
};

// What the parent reads from one child run-state page. `present` is true only
// when the page exists, carries this build's layout and the child published
// its ready marker.
struct ChildRunStateSnapshot {
    bool present = false;
    uint64_t frames_presented = 0;
    uint64_t frames_refused = 0;
    int64_t last_present_tick_ms = 0;
    // Issue #834: maximum-frames cap stops the child shim requested.
    uint64_t max_frames_stops = 0;
    // Issue #1110: device-removal stops the child shim raised behind the class
    // B switch, and the removal reason the first one carried.
    uint64_t device_lost_stops = 0;
    int32_t device_lost_hresult = 0;
    // Issue #926: the guest input counters the input evidence snapshot reads.
    uint64_t input_devices_connected[kChildRunStateInputKindCount] = {};
    uint64_t input_disconnects[kChildRunStateInputKindCount] = {};
    uint64_t input_polls[kChildRunStateInputKindCount] = {};
    uint64_t input_readings[kChildRunStateInputKindCount] = {};
    uint64_t input_changes[kChildRunStateInputKindCount] = {};
    uint64_t input_presented_frames = 0;
    uint64_t input_changes_recorded = 0;
    // Issue #926: the fixed save-counter block the guest save path wrote.
    ChildSaveCounters save;
};

// Child-side producers. Each is inert (one cached switch check, no page write)
// when `BLACKWALL_CHILD_RUN_STATE` is unset or names no page this build wrote.
// The first call in a module opens and maps the named page once.
//
// Marks the page ready at module load. The shim calls it when its module
// loads, so a child that loaded the shim and presented nothing leaves a ready
// page with zero frames, while a child that never loaded the shim leaves the
// page not ready.
void ChildRunStateMarkReady();
// One presented frame: increments frames presented and stamps the last present
// tick. The shim present paths and the input evidence counter call it.
void ChildRunStateNotePresented();
// One refused present: increments frames refused.
void ChildRunStateNoteRefused();
// Issue #834: one clean stop the maximum-frames cap requested.
void ChildRunStateNoteFrameCapStop();
// Issue #1110: one device-removal stop the shim's removal latch raised. The
// parent reads it to finish the child boot with the device-lost exit class and
// the mapped reason even when the child's exit code names nothing.
void ChildRunStateNoteDeviceLostStop(int32_t hresult);

// Issue #926: guest input producers. Each mirrors one input evidence counter
// into the page while it is armed (one cached switch check and no page write
// when the page name is unset). `kind` is the input kind index in [0, 3).
void ChildRunStateNoteInputDeviceConnected(uint32_t kind);
void ChildRunStateNoteInputDeviceDisconnected(uint32_t kind);
void ChildRunStateNoteInputReading(uint32_t kind, bool changed);
void ChildRunStateNoteInputPresentedFrame();

// Issue #926: guest save producers for the fixed save-counter block. The
// provider open records the redacted key once, each write and read-back moves
// the sequence and its own counter, and the read verdicts are sticky.
void ChildRunStateNoteSaveProviderOpened(const char* key);
void ChildRunStateNoteSaveBlobWritten(uint64_t bytes);
void ChildRunStateNoteSaveBlobRead(bool readback_ok, bool restart_ok,
                                   bool restart_cross_process);
void ChildRunStateNoteSaveLedgerIgnored(uint64_t ignored);

// Issue #926: true when this process has an armed child run-state page mapped.
// The guest save path asks it so its counters still reach the page when the
// save evidence switch itself is unset.
bool ChildRunStateAttached();

// Clears this module's cached switch answer and closes the page it opened, so
// a test can set the switch and open again. Test-only.
void ChildRunStateResetForTest();

// The parent-side page for one child boot. `Create` makes a fresh named
// mapping whose name is unique to the parent process; the parent publishes
// `name()` to the child environment and closes the page when the boot returns.
// When `Create` answers false (a refused mapping, or a host without the named
// mapping API) the boot continues without a page and the child path behaves as
// before.
class ChildRunStatePage {
public:
    ChildRunStatePage();
    ~ChildRunStatePage();
    ChildRunStatePage(const ChildRunStatePage&) = delete;
    ChildRunStatePage& operator=(const ChildRunStatePage&) = delete;

    // Creates and maps one page. Answers true when the page is ready for the
    // child to open; answers false and leaves the object empty otherwise.
    bool Create();
    bool created() const noexcept { return view_ != nullptr; }
    const std::string& name() const noexcept { return name_; }

    // Reads the page. For a page that was not created, or that the child never
    // marked ready, answers a snapshot with `present` false.
    ChildRunStateSnapshot Read() const noexcept;

    // Issue #926: test-only. Rewrites the page layout version so a test can
    // check that a mismatched version reads as absent and is refused by a
    // child producer. An uncreated page ignores it.
    void SetVersionForTest(uint32_t version) noexcept;

private:
    void* mapping_ = nullptr;  // HANDLE on Windows
    void* view_ = nullptr;     // mapped page, nullptr when not created
    std::string name_;
#if !defined(_WIN32)
    int descriptor_ = -1;      // POSIX shared-memory descriptor
#endif
};

// Issue #1228: child guest job object containment.
//
// Every child guest process the bounded boot spawns is created suspended and
// assigned to a Win32 Job Object configured with
// JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE before it is resumed. The job handle stays
// open for the child's lifetime and closing it terminates any process still
// assigned to it, so a child cannot outlive the runner.
//
// The job setup has three named stages. When a stage fails the boot names the
// refusal and continues on the bounded fallback path (the child runs without
// job containment), so the child exit code and the existing evidence layout
// stay unchanged.
inline constexpr char kChildJobRefusalCreate[] = "create";
inline constexpr char kChildJobRefusalConfigure[] = "configure";
inline constexpr char kChildJobRefusalAssign[] = "assign";

// One Win32 Job Object configured with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.
// Off Windows the object is inert and `Create` answers false with a refusal.
class ChildJobObject {
public:
    ChildJobObject();
    ~ChildJobObject();
    ChildJobObject(const ChildJobObject&) = delete;
    ChildJobObject& operator=(const ChildJobObject&) = delete;

    // Creates the job and applies the kill-on-close limit. Answers false and
    // names the refusal in `refusal` and refusal() when a step fails.
    bool Create(std::string* refusal);
    // Assigns one process handle (HANDLE on Windows) to the open job. Answers
    // false and names the refusal when the assignment fails.
    bool Assign(void* process_handle, std::string* refusal);
    // Terminates every process assigned to the job with `exit_code`.
    bool Terminate(unsigned long exit_code);
    // Closes the job handle, terminating any process still assigned to it.
    void Close() noexcept;
    bool open() const noexcept { return handle_ != nullptr; }
    void* native_handle() const noexcept { return handle_; }
    // The named refusal of the last failed call, empty when none failed.
    const std::string& refusal() const noexcept { return refusal_; }
    // The Win32 error code of the last failed call, 0 when none failed.
    unsigned long last_error() const noexcept { return last_error_; }

private:
    void* handle_ = nullptr;  // HANDLE on Windows
    std::string refusal_;
    unsigned long last_error_ = 0;
};

// Issue #1228: test-only arm hook. Forces one job setup stage to fail so the
// named refusal path can be exercised without a real kernel failure. The arm
// persists until it is reset or replaced.
enum class ChildJobArmStage {
    kNone = 0,
    kCreate = 1,
    kConfigure = 2,
    kAssign = 3,
};
void ChildJobArmFailureForTest(ChildJobArmStage stage);
void ChildJobResetFailureForTest();

}  // namespace blackwall::runtime
