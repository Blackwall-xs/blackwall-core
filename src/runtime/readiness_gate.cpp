// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/readiness_gate.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <sstream>
#include <utility>
#include <vector>

namespace blackwall {

namespace {

std::string FormatMilliseconds(double value) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%.3f", value);
    return std::string(buffer);
}

}  // namespace

const char* ReadinessStateName(ReadinessState state) noexcept {
    switch (state) {
        case ReadinessState::Cold:
            return "cold";
        case ReadinessState::Compiling:
            return "compiling";
        case ReadinessState::Ready:
            return "ready";
        case ReadinessState::Faulted:
            return "faulted";
    }
    return "unknown";
}

const char* ReadinessOfferOutcomeName(ReadinessOfferOutcome outcome) noexcept {
    switch (outcome) {
        case ReadinessOfferOutcome::Accepted:
            return "accepted";
        case ReadinessOfferOutcome::Held:
            return "held";
        case ReadinessOfferOutcome::Refused:
            return "refused";
        case ReadinessOfferOutcome::QueueFull:
            return "queue_full";
        case ReadinessOfferOutcome::Disabled:
            return "disabled";
    }
    return "unknown";
}

bool ReadinessTransitionAllowed(ReadinessState from, ReadinessState to) noexcept {
    // `faulted` is reachable from every live state and is terminal: a faulted
    // pipeline is not restarted under a title's feet, and nothing moves out of
    // it. `ready` is only reachable from `compiling`, so a caller cannot skip
    // the build; `cold` goes to `compiling` when the build starts.
    switch (from) {
        case ReadinessState::Cold:
            return to == ReadinessState::Compiling || to == ReadinessState::Faulted;
        case ReadinessState::Compiling:
            return to == ReadinessState::Ready || to == ReadinessState::Faulted;
        case ReadinessState::Ready:
            return to == ReadinessState::Faulted;
        case ReadinessState::Faulted:
            return false;
    }
    return false;
}

ReadinessGate::ReadinessGate(const EmulatorConfig& config, ReadinessClock clock, ReadinessLog log)
    : ReadinessGate(config.enable_readiness_gate, kDefaultCapacity, std::move(clock), std::move(log)) {}

ReadinessGate::ReadinessGate(bool enabled, uint32_t capacity, ReadinessClock clock, ReadinessLog log)
    : enabled_(enabled),
      capacity_(capacity == 0 ? 1u : capacity),
      clock_(std::move(clock)),
      log_(std::move(log)) {
    if (!clock_) {
        // The default clock is relative to this gate's construction, not to the
        // process. A function-local static origin would start the count at the
        // first Transition() call instead, so the interval from boot to the first
        // transition - exactly the part of the wait the counter exists to make
        // attributable - would be excluded, and a second gate in the same process
        // would inherit the first gate's origin.
        auto origin = std::make_shared<const std::chrono::steady_clock::time_point>(
            std::chrono::steady_clock::now());
        clock_ = [origin]() {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                            *origin)
                .count();
        };
    }
}

bool ReadinessGate::enabled() const noexcept { return enabled_; }

ReadinessState ReadinessGate::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

uint32_t ReadinessGate::held_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint32_t>(held_.size());
}

std::string ReadinessGate::faulted_subsystem() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return faulted_subsystem_;
}

Status ReadinessGate::Transition(ReadinessState next, std::string_view detail) {
    // Every mutating entry point renders its lines under the lock and calls the
    // sink after releasing it: a sink that reads the gate - the obvious thing for
    // a consumer such as V4 to do - would otherwise re-enter this non-recursive
    // mutex and hang the caller.
    std::vector<std::string> pending;
    const Status status = [&]() -> Status {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            return Status::Error(StatusCode::NotImplemented,
                                 "the pipeline readiness gate is off; no state transition is recorded");
        }
        const ReadinessState from = state_;
        if (next == from) {
            return Status::Error(StatusCode::InvalidArgument,
                                 std::string("readiness is already ") + ReadinessStateName(next));
        }
        if (!ReadinessTransitionAllowed(from, next)) {
            return Status::Error(StatusCode::InvalidArgument,
                                 std::string("readiness cannot move from ") +
                                     ReadinessStateName(from) + " to " + ReadinessStateName(next));
        }
        if (next == ReadinessState::Faulted && detail.empty()) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "a faulted transition must name the subsystem that failed");
        }

        const double elapsed_ms = clock_();
        const size_t held_before = held_.size();
        uint64_t dropped_on_fault = 0;
        state_ = next;
        ++counters_.transitions;

        if (next == ReadinessState::Ready) {
            // Sampled once, on the edge, and kept afterwards.
            ready_reached_ = true;
            counters_.frames_to_ready = counters_.frames;
            counters_.ms_to_ready = elapsed_ms;
        } else if (next == ReadinessState::Faulted) {
            faulted_subsystem_ = std::string(detail);
            // Input held when the pipeline faults can never be delivered:
            // `ReleaseHeld` is refused in `faulted`, so leaving these events in
            // the queue would report a held count for input that is lost and
            // never counted as lost. Drop them here and count them.
            dropped_on_fault = held_before;
            counters_.dropped_offers += dropped_on_fault;
            held_.clear();
        }

        std::ostringstream line;
        line << "[Blackwall][readiness] transition from=" << ReadinessStateName(from)
             << " state=" << ReadinessStateName(next)
             << " elapsed_ms=" << FormatMilliseconds(elapsed_ms)
             << " frames=" << counters_.frames
             << " held=" << held_before;
        if (next == ReadinessState::Faulted) {
            line << " subsystem=" << faulted_subsystem_;
            if (dropped_on_fault != 0) {
                line << " dropped=" << dropped_on_fault;
            }
        }
        pending.push_back(line.str());
        return Status::Ok();
    }();
    Publish(pending);
    return status;
}

ReadinessOfferOutcome ReadinessGate::Offer(uint32_t kind, uint64_t now_ns) {
    std::vector<std::string> pending;
    const ReadinessOfferOutcome outcome = [&]() -> ReadinessOfferOutcome {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            // With the switch off the runner must behave exactly as before N6:
            // input is not held, not refused and not counted as either.
            ++counters_.passthrough_offers;
            return ReadinessOfferOutcome::Disabled;
        }
        switch (state_) {
            case ReadinessState::Ready:
                ++counters_.accepted_offers;
                return ReadinessOfferOutcome::Accepted;
            case ReadinessState::Faulted: {
                ++counters_.refused_offers;
                std::ostringstream line;
                line << "[Blackwall][readiness] refused state=faulted"
                     << " subsystem=" << (faulted_subsystem_.empty() ? "unknown" : faulted_subsystem_)
                     << " held=" << held_.size();
                pending.push_back(line.str());
                return ReadinessOfferOutcome::Refused;
            }
            case ReadinessState::Cold:
            case ReadinessState::Compiling:
                break;
        }

        if (held_.size() >= capacity_) {
            // The queue is bounded on purpose. The loss is reported, and the
            // caller is given an outcome it cannot mistake for acceptance.
            ++counters_.dropped_offers;
            std::ostringstream line;
            line << "[Blackwall][readiness] queue_full state=" << ReadinessStateName(state_)
                 << " capacity=" << capacity_ << " held=" << held_.size()
                 << " dropped=" << counters_.dropped_offers;
            pending.push_back(line.str());
            return ReadinessOfferOutcome::QueueFull;
        }

        ReadinessInputEvent event;
        event.sequence = next_sequence_++;
        event.kind = kind;
        event.offered_ns = now_ns;
        held_.push_back(event);
        ++counters_.held_offers;
        if (static_cast<uint32_t>(held_.size()) > counters_.peak_held) {
            counters_.peak_held = static_cast<uint32_t>(held_.size());
        }
        return ReadinessOfferOutcome::Held;
    }();
    Publish(pending);
    return outcome;
}

Status ReadinessGate::ReleaseHeld(std::vector<ReadinessInputEvent>& out) {
    std::vector<std::string> pending;
    const Status status = [&]() -> Status {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            return Status::Error(StatusCode::NotImplemented,
                                 "the pipeline readiness gate is off; there is no held input");
        }
        if (state_ != ReadinessState::Ready) {
            return Status::Error(StatusCode::InvalidArgument,
                                 std::string("held input is released only in ready, state=") +
                                     ReadinessStateName(state_));
        }
        out.insert(out.end(), held_.begin(), held_.end());
        const uint64_t released = held_.size();
        counters_.released_events += released;
        held_.clear();

        std::ostringstream line;
        line << "[Blackwall][readiness] released=" << released << " state=ready held=0";
        pending.push_back(line.str());
        return Status::Ok();
    }();
    Publish(pending);
    return status;
}

uint32_t ReadinessGate::DiscardHeld() {
    std::vector<std::string> pending;
    const uint32_t discarded = [&]() -> uint32_t {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            return 0;
        }
        const uint32_t held = static_cast<uint32_t>(held_.size());
        if (held == 0) {
            return 0;
        }
        counters_.dropped_offers += held;
        held_.clear();

        std::ostringstream line;
        line << "[Blackwall][readiness] discarded=" << held
             << " state=" << ReadinessStateName(state_)
             << " dropped=" << counters_.dropped_offers;
        pending.push_back(line.str());
        return held;
    }();
    Publish(pending);
    return discarded;
}

void ReadinessGate::OnFrame() {
    std::vector<std::string> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            return;
        }
        ++counters_.frames;
        if (held_.empty()) {
            return;
        }
        // The held count is reported per frame, so a consumer watching the log can
        // tell a title waiting on input from one waiting on us.
        std::ostringstream line;
        line << "[Blackwall][readiness] frame=" << counters_.frames
             << " state=" << ReadinessStateName(state_) << " held=" << held_.size();
        pending.push_back(line.str());
    }
    Publish(pending);
}

ReadinessSnapshot ReadinessGate::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ReadinessSnapshot snapshot;
    snapshot.enabled = enabled_;
    snapshot.ready_reached = ready_reached_;
    snapshot.state = state_;
    snapshot.faulted_subsystem = faulted_subsystem_;
    snapshot.held = static_cast<uint32_t>(held_.size());
    snapshot.capacity = capacity_;
    snapshot.counters = counters_;
    return snapshot;
}

void ReadinessGate::Publish(const std::vector<std::string>& lines) const {
    // Called with `mutex_` released, so a sink may read the gate.
    if (!log_) {
        return;
    }
    for (const std::string& line : lines) {
        log_(line);
    }
}

}  // namespace blackwall
