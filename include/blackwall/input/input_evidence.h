// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #620: the input evidence record and its producer for the playability
// `input_present` criterion.
//
// The Stage 4 playability record's `input` member carries a `present` boolean
// (include/blackwall/bench/playability.h, docs/TITLE_BRINGUP.md section 9),
// and no path in the tree produced the evidence behind it. This module counts
// what the GameInput shim served during a run and writes one
// `blackwall.input-evidence/1` JSON document at run end, when the switch
// BLACKWALL_INPUT_EVIDENCE names a path.
//
// A shim is a DLL with its own copy of this module (blackwall_core is a static
// library), so the counters live in one page every module of the process maps,
// keyed by the process id, the same shape av_trace.cpp uses. The evidence
// counters in the input reading path allocate nothing: the path adds one
// relaxed add for a reading served and one relaxed load of the pending-change
// flag, and a poll that observes a state change or closes a pending one also
// takes the page spin lock, so the lock is taken at most once per change. The
// change-event ring and the snapshot take the same small spin lock, because
// they are rare: a state change and the end of the run. This holds for the
// evidence counters only: the shim's scripted C keyboard path copies its key
// vector on each keyboard poll while the switch is armed, and that copy can
// allocate.
//
// The switch is unset or empty by default, and the path is then inert: nothing
// is counted beyond one cached armed check per reading path and no document is
// written. The first input call in a process maps the page once to read the
// armed flag, which the runner publishes at run start; the environment value
// is process-wide, so every module reads the same answer.
//
// The document carries:
//   schema           "blackwall.input-evidence/1"
//   present          true when any input device was connected during the run;
//                    it is the boolean the playability record's `input.present`
//                    reads, so the whole document works as that record's
//                    `input` member (the verifier ignores unknown members)
//   counts           per device kind: devices_connected, polls, readings,
//                    changes, disconnects. polls and readings share one
//                    64-bit word per kind as two 32-bit halves (polls low,
//                    readings high), so each counter wraps at 2^32 (about 828
//                    days at one poll per frame and 60 fps); at the wrap a
//                    carry out of the poll half advances the readings half
//   totals           the same five counters summed over the kinds
//   high_water       presented_frames (the shared present counter),
//                    changes_recorded (total state-change events ever, the
//                    ring keeps the most recent kInputEvidenceChangeRingCapacity),
//                    events_in_ring, ring_capacity, max_latency_frames
//   latency_sample_count, latency_samples   one {kind, sequence, frames} per
//                    change event whose consumer frame was observed, where
//                    frames is consumer_frame - read_frame
//   change_events    the ring, oldest first: kind, sequence, detail, read_frame
//                    and consumer_frame (null until the first poll after the
//                    change observed it)
//
// Nothing here reads game data, a title, a package or a user path: a record
// carries counters, frame indices and generic kind names only.

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/runtime/child_run_state.h"

namespace blackwall::input {

// The schema tag of the document this module writes. A reader refuses any
// other string.
inline constexpr char kInputEvidenceSchema[] = "blackwall.input-evidence/1";

// The environment switch: a non-empty value arms the counters and names the
// file the document is written to at run end.
inline constexpr char kInputEvidenceSwitchName[] = "BLACKWALL_INPUT_EVIDENCE";

// Issue #850: the GameInput reading-callback poll cadence switch. Unset, empty,
// zero or any non-decimal value leaves the background poll thread off and the
// synchronous GetCurrentReading path unchanged; a plain decimal in
// [1, kInputPollCadenceMaxMs] starts one poll thread per GameInput client on
// the first reading-callback registration and caps a larger value at the limit.
inline constexpr char kInputPollCadenceSwitchName[] = "BLACKWALL_INPUT_POLL_MS";
inline constexpr uint32_t kInputPollCadenceMaxMs = 1000;

// The input kinds the counters track: the three virtual devices the GameInput
// shim serves.
inline constexpr uint32_t kInputEvidenceKindCount = 3;

// How many of the most recent state-change events the ring keeps.
inline constexpr uint32_t kInputEvidenceChangeRingCapacity = 16;

// A consumer_frame value that says the first poll after the change has not
// happened yet.
inline constexpr uint64_t kInputEvidenceNoFrame = UINT64_MAX;

enum class InputKind : uint32_t { Gamepad = 0, Keyboard = 1, Mouse = 2 };

// `gamepad`, `keyboard` or `mouse`.
const char* InputKindName(InputKind kind) noexcept;

// True when BLACKWALL_INPUT_EVIDENCE is non-empty for this process, or the
// shared page says the runner or a test armed the record. An armed page is
// read first and also stores 1 in this module's armed cache; while the page
// is unarmed the environment is read once per module and cached.
bool InputEvidenceArmed();

// Starts a run: reads the page's armed flag and, while that flag is unset,
// the environment directly (a module's armed cache may say off from an earlier
// check made while the switch was unset). When either is armed it arms the
// page, sets this module's armed cache on and clears every counter and the
// ring for the run. A run that does not call this starts from the zeroed page
// a new process maps. Does nothing when the page is unarmed and the switch is
// unset.
void InputEvidenceBeginRun();

// Producers. Each is inert (one armed check, no page write) when the switch is
// unset.
//
// A virtual device became available to the title's GameInput client.
void InputEvidenceNoteDeviceConnected(InputKind kind);
// A device that had been connected is gone. The GameInput shim's virtual
// devices never disconnect, so the counter stays zero until a backend can lose
// one.
void InputEvidenceNoteDeviceDisconnected(InputKind kind);
// The reading path served one reading of `kind`. `changed` marks a reading
// whose state differs from the previous one served for that kind, `sequence`
// is the reading's sequence identity (the COM path's per-kind sequence number,
// or the scripted C path's reading handle) and `detail` is the state that
// changed: the button mask for a gamepad or mouse, the key count for a
// keyboard. A reading that observes a change records a change event at the
// shared present counter, and a reading that follows one closes that event's
// consumer frame.
void InputEvidenceNoteReading(InputKind kind, bool changed, uint64_t sequence, uint64_t detail);
// The present path published one presented frame into the shared counter the
// change events are stamped with.
void InputEvidenceNotePresentedFrame();

// One device kind's counters.
struct InputKindCounts {
    uint64_t devices_connected = 0;
    uint64_t polls = 0;
    uint64_t readings = 0;
    uint64_t changes = 0;
    uint64_t disconnects = 0;
};

// One state-change event: the shared present counter when the change was read
// (`read_frame`) and at the first poll of that kind after it (`consumer_frame`,
// kInputEvidenceNoFrame until observed), and the state that changed.
struct InputChangeEvent {
    InputKind kind = InputKind::Gamepad;
    uint64_t sequence = 0;
    uint64_t detail = 0;
    uint64_t read_frame = 0;
    uint64_t consumer_frame = kInputEvidenceNoFrame;
};

// A consistent copy of the record. Present is true when at least one device
// was connected during the run, so a title that read nothing still reports
// input evidence when its device layer existed, and a run with no device
// reports present false.
struct InputEvidenceSnapshot {
    bool present = false;
    InputKindCounts counts[kInputEvidenceKindCount];
    uint64_t presented_frames = 0;
    uint64_t changes_recorded = 0;
    std::vector<InputChangeEvent> change_events;
};

// The counters and the ring as one snapshot. Answers an all-zero snapshot when
// the switch is unset.
InputEvidenceSnapshot SnapshotInputEvidence();

// Issue #926: the input snapshot the parent's evidence guard writes for a
// child-process boot, built from the guest counters the child run-state page
// carried. An absent page answers an all-zero snapshot; the change-event ring
// stays empty because the page carries counters only.
InputEvidenceSnapshot SnapshotInputEvidenceForChild(
    const runtime::ChildRunStateSnapshot& child);

// One `blackwall.input-evidence/1` JSON document. Zero latency samples are
// written (an empty array and a count of zero) when no change event was
// observed past its read.
std::string FormatInputEvidenceJson(const InputEvidenceSnapshot& snapshot);

// One line for the run's stdout when the switch is on: the totals, the
// presented frame count, the latency sample count and the document path.
std::string FormatInputEvidenceStatsLine(const InputEvidenceSnapshot& snapshot,
                                         const std::string& document_path);

// Writes the document to `path`, replacing the file atomically. Answers false
// and names the reason in `error` when the file cannot be written.
bool WriteInputEvidenceDocument(const std::string& path, const InputEvidenceSnapshot& snapshot,
                                std::string* error);

}  // namespace blackwall::input
