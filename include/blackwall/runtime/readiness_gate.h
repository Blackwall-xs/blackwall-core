// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/core/status.h"

// N6 - pipeline readiness gate before input.
//
// Today there is nothing between "booted" and "running", so a title can be
// handed input while its pipeline is still being built and the first frames
// are whatever the driver happened to finish. This is the named state machine
// that makes the wait explicit:
//
//     cold -> compiling -> ready
//       \        \           \  (fault)
//        +--------+-----------+--> faulted
//
// The gate owns the state, the bounded queue that holds input offered before
// `ready`, and the counters. It owns nothing else: it does not translate input
// (that is the input/HLE path), it does not build the pipeline (N3/V1 drive
// `compiling` and `ready`), and it does not instrument the queue for the
// profiler (V4 reads ReadinessGate::Snapshot() instead of keeping a second
// copy of the state).
namespace blackwall {

enum class ReadinessState : uint8_t {
    Cold = 0,       // booted, the pipeline has not been asked to build yet
    Compiling = 1,  // the pipeline is being built
    Ready = 2,      // the pipeline is built; input is accepted
    Faulted = 3,    // the pipeline failed; input is refused, and the subsystem is named
};

const char* ReadinessStateName(ReadinessState state) noexcept;

// What happened to one offered input event. Every outcome is counted, so
// nothing is dropped silently in either direction.
enum class ReadinessOfferOutcome : uint8_t {
    Accepted = 0,   // `ready`: the caller hands the event to the title now
    Held = 1,       // `cold` or `compiling`: queued, released on ReleaseHeld()
    Refused = 2,    // `faulted`: refused, with a log line naming the subsystem
    QueueFull = 3,  // `cold`/`compiling` with the queue full: refused and counted as dropped
    Disabled = 4,   // the switch is off: the caller is not gated at all
};

const char* ReadinessOfferOutcomeName(ReadinessOfferOutcome outcome) noexcept;

// The gate sees an input event as opaque: holding it never becomes input
// translation, and the gate needs no device knowledge.
struct ReadinessInputEvent {
    uint64_t sequence = 0;
    uint32_t kind = 0;
    uint64_t offered_ns = 0;
};

// The readiness counter. `frames_to_ready` and `ms_to_ready` are sampled once,
// on the transition into `ready`, and keep their value afterwards so a slow
// start stays attributable after the run has moved on.
struct ReadinessCounters {
    uint64_t frames = 0;             // frame ticks since the gate was built
    uint64_t frames_to_ready = 0;    // frames from boot to the `ready` transition
    double ms_to_ready = 0.0;        // milliseconds from boot to the `ready` transition
    uint32_t peak_held = 0;          // highest held count ever observed
    uint64_t held_offers = 0;        // events queued because the pipeline was not ready
    uint64_t accepted_offers = 0;    // events accepted in `ready`
    uint64_t refused_offers = 0;     // events refused in `faulted`
    uint64_t dropped_offers = 0;     // events lost to a full queue or an explicit discard
    uint64_t released_events = 0;    // held events handed back on ReleaseHeld()
    uint64_t passthrough_offers = 0; // events offered while the switch was off
    uint64_t transitions = 0;        // accepted state transitions
};

// One read of the whole gate for a consumer such as V4: state, faulted
// subsystem, held count and counters, taken under the gate's own lock.
struct ReadinessSnapshot {
    bool enabled = false;
    bool ready_reached = false;
    ReadinessState state = ReadinessState::Cold;
    std::string faulted_subsystem;  // empty unless the state is `faulted`
    uint32_t held = 0;
    uint32_t capacity = 0;
    ReadinessCounters counters;
};

// Milliseconds since the gate was built. Injectable so a test can drive a
// synthetic pipeline on a synthetic clock instead of sleeping.
using ReadinessClock = std::function<double()>;
// One line per transition, per refused offer and per frame that had held
// input. Injectable so a test can assert the lines the runner would print.
using ReadinessLog = std::function<void(const std::string& line)>;

// The only edges of the state machine. Anything else is refused with a
// message that names both states, so a bad caller is visible rather than
// silently ignored.
bool ReadinessTransitionAllowed(ReadinessState from, ReadinessState to) noexcept;

class ReadinessGate {
public:
    // Bounded so a title that never becomes ready cannot grow the queue
    // without limit; a full queue is refused and counted, never dropped
    // silently.
    static constexpr uint32_t kDefaultCapacity = 256;

    // A default-constructed configuration has the switch off, so this
    // constructs an inert gate on purpose: it stays `cold`, accepts nothing
    // into the queue, logs nothing, and refuses transitions.
    explicit ReadinessGate(const EmulatorConfig& config,
                           ReadinessClock clock = {},
                           ReadinessLog log = {});

    ReadinessGate(bool enabled,
                  uint32_t capacity = kDefaultCapacity,
                  ReadinessClock clock = {},
                  ReadinessLog log = {});

    bool enabled() const noexcept;
    ReadinessState state() const;
    uint32_t held_count() const;
    std::string faulted_subsystem() const;

    // The single transition function: every state change in the runner and in
    // the tests goes through it. `detail` names the subsystem on a transition
    // into `faulted` and is required there.
    Status Transition(ReadinessState next, std::string_view detail = {});

    // Offer one input event. `cold` and `compiling` hold it, `ready` accepts
    // it, `faulted` refuses it with a log line naming the subsystem.
    ReadinessOfferOutcome Offer(uint32_t kind, uint64_t now_ns = 0);

    // Hand the held events back, in the order they were offered. Only valid in
    // `ready`: the point of the gate is that held input is delivered once the
    // pipeline can act on it. The events are appended to `out`, not inserted at
    // the front, so a caller that already has events in the vector keeps them
    // first. A caller must call this before offering more input in `ready`, or
    // the newest event is handed to the title ahead of the older held ones;
    // `Offer` itself does not enforce that order.
    Status ReleaseHeld(std::vector<ReadinessInputEvent>& out);

    // Drop the held events explicitly, counted and logged. A transition into
    // `faulted` already drops and counts whatever was held, so this is for a
    // caller that gives up on the wait without faulting. The count lands in
    // `dropped_offers` so the loss is never silent.
    uint32_t DiscardHeld();

    // Advance the frame counter by one frame. When input is held, the held
    // count is reported for that frame.
    void OnFrame();

    // The single copy of the state, for V4 and for the runner's own report.
    ReadinessSnapshot Snapshot() const;

private:
    // Calls the log sink. Every caller calls this with `mutex_` released, so a
    // sink that reads the gate cannot re-enter the non-recursive mutex. A sink
    // must not call a mutating entry point (`Transition`, `Offer`, `ReleaseHeld`,
    // `DiscardHeld`, `OnFrame`): that would re-enter `Publish` from inside its own
    // line. Reading through `Snapshot`, `state`, `held_count` or
    // `faulted_subsystem` is safe. Sink calls are not serialised against each
    // other, so a sink shared between threads must tolerate concurrent calls, and
    // the gate itself is single-threaded by design.
    void Publish(const std::vector<std::string>& lines) const;

    bool enabled_ = false;
    uint32_t capacity_ = kDefaultCapacity;
    ReadinessClock clock_;
    ReadinessLog log_;

    mutable std::mutex mutex_;
    ReadinessState state_ = ReadinessState::Cold;
    std::string faulted_subsystem_;
    std::deque<ReadinessInputEvent> held_;
    uint64_t next_sequence_ = 0;
    bool ready_reached_ = false;
    ReadinessCounters counters_;
};

}  // namespace blackwall
