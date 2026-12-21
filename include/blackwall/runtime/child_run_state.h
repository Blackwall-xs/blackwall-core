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

private:
    void* mapping_ = nullptr;  // HANDLE on Windows
    void* view_ = nullptr;     // mapped page, nullptr when not created
    std::string name_;
};

}  // namespace blackwall::runtime
