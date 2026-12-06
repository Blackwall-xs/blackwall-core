// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/readiness_gate.h"

#include <chrono>
#include <cstdio>
#include <sstream>
#include <utility>

namespace blackwall {

namespace {

double SteadyClockMilliseconds() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point origin = clock::now();
    return std::chrono::duration<double, std::milli>(clock::now() - origin).count();
}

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
        clock_ = SteadyClockMilliseconds;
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
                             std::string("readiness cannot move from ") + ReadinessStateName(from) +
                                 " to " + ReadinessStateName(next));
    }
    if (next == ReadinessState::Faulted && detail.empty()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "a faulted transition must name the subsystem that failed");
    }

    const double elapsed_ms = clock_();
    state_ = next;
    ++counters_.transitions;

    if (next == ReadinessState::Ready) {
        // Sampled once, on the edge, and kept afterwards.
        ready_reached_ = true;
        counters_.frames_to_ready = counters_.frames;
        counters_.ms_to_ready = elapsed_ms;
    } else if (next == ReadinessState::Faulted) {
        faulted_subsystem_ = std::string(detail);
    }

    std::ostringstream line;
    line << "[Blackwall][readiness] transition from=" << ReadinessStateName(from)
         << " state=" << ReadinessStateName(next)
         << " elapsed_ms=" << FormatMilliseconds(elapsed_ms)
         << " frames=" << counters_.frames
         << " held=" << held_.size();
    if (next == ReadinessState::Faulted) {
        line << " subsystem=" << faulted_subsystem_;
    }
    LogLocked(line.str());
    return Status::Ok();
}

ReadinessOfferOutcome ReadinessGate::Offer(uint32_t kind, uint64_t now_ns) {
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
            LogLocked(line.str());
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
        LogLocked(line.str());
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
}

Status ReadinessGate::ReleaseHeld(std::vector<ReadinessInputEvent>& out) {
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
    LogLocked(line.str());
    return Status::Ok();
}

uint32_t ReadinessGate::DiscardHeld() {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t discarded = static_cast<uint32_t>(held_.size());
    if (discarded == 0) {
        return 0;
    }
    counters_.dropped_offers += discarded;
    held_.clear();

    std::ostringstream line;
    line << "[Blackwall][readiness] discarded=" << discarded
         << " state=" << ReadinessStateName(state_)
         << " dropped=" << counters_.dropped_offers;
    LogLocked(line.str());
    return discarded;
}

void ReadinessGate::OnFrame() {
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
    LogLocked(line.str());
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

void ReadinessGate::LogLocked(const std::string& line) const {
    if (log_) {
        log_(line);
    }
}

}  // namespace blackwall
