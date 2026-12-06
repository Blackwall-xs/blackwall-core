// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// N6 - the pipeline readiness gate, proven on a synthetic pipeline.
//
// No title, asset, offset or capture is read here: the test builds the pipeline
// itself, on a synthetic clock, so the state edges, the held queue, the refusal
// path and the boot-to-ready counter are all exercised deterministically.

#include "sx_check.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/readiness_gate.h"

namespace {

using blackwall::Emulator;
using blackwall::EmulatorConfig;
using blackwall::ReadinessGate;
using blackwall::ReadinessOfferOutcome;
using blackwall::ReadinessSnapshot;
using blackwall::ReadinessState;

constexpr double kFrameMs = 16.667;

// A clock the test advances by hand: no sleeping, and the boot-to-ready value
// is exact instead of timing-dependent.
struct FakeClock {
    double ms = 0.0;
};

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

size_t CountContaining(const std::vector<std::string>& lines, const std::string& needle) {
    size_t count = 0;
    for (const std::string& line : lines) {
        if (Contains(line, needle)) {
            ++count;
        }
    }
    return count;
}

const std::string& LastLine(const std::vector<std::string>& lines) {
    SX_REQUIRE(!lines.empty());
    return lines.back();
}

// The synthetic pipeline the task asks for: it ticks frames, builds for a fixed
// number of frames and then reports ready. It offers input every frame it is
// building, so the gate has to hold it.
class SyntheticPipeline {
public:
    SyntheticPipeline(ReadinessGate& gate, FakeClock& clock) : gate_(gate), clock_(clock) {}

    // One frame of a pipeline that is still `cold`: nothing is built yet.
    void ColdFrame() {
        clock_.ms += kFrameMs;
        gate_.OnFrame();
    }

    void StartBuild() { SX_REQUIRE(gate_.Transition(ReadinessState::Compiling).ok()); }

    // One frame of the build, with input offered half-way through it.
    void BuildFrame() {
        clock_.ms += kFrameMs;
        gate_.OnFrame();
        offered_outcomes_.push_back(gate_.Offer(1, static_cast<uint64_t>(clock_.ms * 1000.0)));
    }

    void FinishBuild() { SX_REQUIRE(gate_.Transition(ReadinessState::Ready).ok()); }

    ReadinessGate& gate() { return gate_; }
    const std::vector<ReadinessOfferOutcome>& offered_outcomes() const { return offered_outcomes_; }

private:
    ReadinessGate& gate_;
    FakeClock& clock_;
    std::vector<ReadinessOfferOutcome> offered_outcomes_;
};

// An inert gate built from a default configuration, which is how the runner
// builds it while the switch is off.
EmulatorConfig DefaultConfig() { return EmulatorConfig{}; }

void TestSwitchOffByDefault() {
    // Acceptance: the switch is off by default and the default is asserted.
    const EmulatorConfig config = DefaultConfig();
    SX_REQUIRE(!config.enable_readiness_gate);

    // The runner builds no gate at all while the switch is off.
    Emulator emulator(config);
    SX_REQUIRE(emulator.Readiness() == nullptr);

    // And a gate built from that configuration is inert: it does not move, it
    // holds nothing and it logs nothing.
    std::vector<std::string> lines;
    auto log = [&lines](const std::string& line) { lines.push_back(line); };
    ReadinessGate gate(config, {}, log);
    SX_REQUIRE(!gate.enabled());
    SX_REQUIRE(gate.state() == ReadinessState::Cold);

    const auto transition = gate.Transition(ReadinessState::Compiling);
    SX_REQUIRE(!transition.ok());
    SX_REQUIRE(gate.state() == ReadinessState::Cold);

    // Off means "not gated": the caller is told so and nothing is queued.
    SX_REQUIRE(gate.Offer(1) == ReadinessOfferOutcome::Disabled);
    SX_REQUIRE(gate.held_count() == 0);
    SX_REQUIRE(gate.Snapshot().counters.passthrough_offers == 1);

    // The switch being off keeps the runner's output identical to before N6.
    SX_REQUIRE(lines.empty());
    std::cout << "[test] default switch off: gate_output_lines=" << lines.size() << "\n";
}

void TestEveryEdge() {
    // One test per edge of the state machine. Allowed edges first.
    struct Edge {
        ReadinessState from;
        ReadinessState to;
    };
    const Edge allowed[] = {
        {ReadinessState::Cold, ReadinessState::Compiling},
        {ReadinessState::Compiling, ReadinessState::Ready},
        {ReadinessState::Cold, ReadinessState::Faulted},
        {ReadinessState::Compiling, ReadinessState::Faulted},
        {ReadinessState::Ready, ReadinessState::Faulted},
    };
    for (const Edge& edge : allowed) {
        SX_REQUIRE(blackwall::ReadinessTransitionAllowed(edge.from, edge.to));
        ReadinessGate gate(true);
        // Walk to `from` along the only path there is.
        if (edge.from == ReadinessState::Compiling) {
            SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
        } else if (edge.from == ReadinessState::Ready) {
            SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
            SX_REQUIRE(gate.Transition(ReadinessState::Ready).ok());
        }
        SX_REQUIRE(gate.state() == edge.from);
        const auto st = gate.Transition(edge.to, edge.to == ReadinessState::Faulted
                                                    ? "synthetic-subsystem"
                                                    : std::string_view{});
        SX_REQUIRE(st.ok());
        SX_REQUIRE(gate.state() == edge.to);
        SX_REQUIRE(gate.Snapshot().counters.transitions ==
                   (edge.from == ReadinessState::Cold ? 1u
                                                      : (edge.from == ReadinessState::Compiling ? 2u : 3u)));
    }

    // Refused edges. Each leaves the state exactly where it was.
    struct Refused {
        ReadinessState from;
        ReadinessState to;
        bool name_subsystem;
    };
    const Refused refused[] = {
        {ReadinessState::Cold, ReadinessState::Ready, false},      // cannot skip the build
        {ReadinessState::Cold, ReadinessState::Cold, false},       // no self transition
        {ReadinessState::Compiling, ReadinessState::Cold, false},  // no going back
        {ReadinessState::Compiling, ReadinessState::Compiling, false},
        {ReadinessState::Ready, ReadinessState::Compiling, false},  // no tearing down ready
        {ReadinessState::Ready, ReadinessState::Cold, false},
        {ReadinessState::Compiling, ReadinessState::Faulted, false},  // a fault must name its cause
        {ReadinessState::Faulted, ReadinessState::Cold, false},       // faulted is terminal
        {ReadinessState::Faulted, ReadinessState::Compiling, false},
        {ReadinessState::Faulted, ReadinessState::Ready, false},
        {ReadinessState::Faulted, ReadinessState::Faulted, false},
    };
    for (const Refused& edge : refused) {
        ReadinessGate gate(true);
        if (edge.from != ReadinessState::Cold) {
            SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
        }
        if (edge.from == ReadinessState::Ready || edge.from == ReadinessState::Faulted) {
            SX_REQUIRE(gate.Transition(ReadinessState::Ready).ok());
        }
        if (edge.from == ReadinessState::Faulted) {
            SX_REQUIRE(gate.Transition(ReadinessState::Faulted, "synthetic-subsystem").ok());
        }
        SX_REQUIRE(gate.state() == edge.from);
        const auto st = gate.Transition(edge.to, edge.name_subsystem ? "synthetic-subsystem"
                                                                    : std::string_view{});
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(!st.message.empty());
        SX_REQUIRE(gate.state() == edge.from);
    }

    // The table itself has to agree with the edges the gate accepts.
    SX_REQUIRE(!blackwall::ReadinessTransitionAllowed(ReadinessState::Cold, ReadinessState::Ready));
    SX_REQUIRE(!blackwall::ReadinessTransitionAllowed(ReadinessState::Cold, ReadinessState::Cold));
    SX_REQUIRE(!blackwall::ReadinessTransitionAllowed(ReadinessState::Faulted, ReadinessState::Ready));
    std::cout << "[test] edges: allowed=5 refused=11\n";
}

void TestHeldInputBeforeReady() {
    std::vector<std::string> lines;
    auto log = [&lines](const std::string& line) { lines.push_back(line); };
    ReadinessGate gate(true, ReadinessGate::kDefaultCapacity, {}, log);

    // Held in `cold`, then still held in `compiling`: never dropped.
    SX_REQUIRE(gate.Offer(7) == ReadinessOfferOutcome::Held);
    SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
    SX_REQUIRE(gate.Offer(7) == ReadinessOfferOutcome::Held);
    SX_REQUIRE(gate.Offer(9) == ReadinessOfferOutcome::Held);
    SX_REQUIRE(gate.held_count() == 3);
    SX_REQUIRE(gate.Snapshot().held == 3);

    // The held count is reported for every frame that has held input.
    const size_t before_held = CountContaining(lines, "held=");
    gate.OnFrame();
    gate.OnFrame();
    SX_REQUIRE(CountContaining(lines, "frame=") == 2);
    SX_REQUIRE(CountContaining(lines, "held=") == before_held + 2);
    SX_REQUIRE(Contains(LastLine(lines), "held=3"));

    // Released in the order offered, once.
    SX_REQUIRE(gate.Transition(ReadinessState::Ready).ok());
    std::vector<blackwall::ReadinessInputEvent> released;
    SX_REQUIRE(gate.ReleaseHeld(released).ok());
    SX_REQUIRE(released.size() == 3);
    SX_REQUIRE(released[0].sequence == 0);
    SX_REQUIRE(released[1].sequence == 1);
    SX_REQUIRE(released[2].sequence == 2);
    SX_REQUIRE(released[0].kind == 7);
    SX_REQUIRE(released[2].kind == 9);
    SX_REQUIRE(gate.held_count() == 0);
    SX_REQUIRE(gate.Snapshot().counters.released_events == 3);

    // Nothing is released twice.
    std::vector<blackwall::ReadinessInputEvent> again;
    SX_REQUIRE(gate.ReleaseHeld(again).ok());
    SX_REQUIRE(again.empty());
    SX_REQUIRE(gate.Snapshot().counters.released_events == 3);

    // Input in `ready` is accepted, not held.
    SX_REQUIRE(gate.Offer(1) == ReadinessOfferOutcome::Accepted);
    SX_REQUIRE(gate.held_count() == 0);
    SX_REQUIRE(gate.Snapshot().counters.accepted_offers == 1);
    SX_REQUIRE(gate.Snapshot().counters.dropped_offers == 0);
    std::cout << "[test] held before ready: held_offers="
              << gate.Snapshot().counters.held_offers << "\n";
}

void TestBoundedQueue() {
    std::vector<std::string> lines;
    auto log = [&lines](const std::string& line) { lines.push_back(line); };
    ReadinessGate gate(true, 2, {}, log);

    SX_REQUIRE(gate.Offer(1) == ReadinessOfferOutcome::Held);
    SX_REQUIRE(gate.Offer(1) == ReadinessOfferOutcome::Held);
    // The bound is refusal with a report, not a silent drop.
    SX_REQUIRE(gate.Offer(1) == ReadinessOfferOutcome::QueueFull);
    SX_REQUIRE(gate.held_count() == 2);
    auto snapshot = gate.Snapshot();
    SX_REQUIRE(snapshot.capacity == 2);
    SX_REQUIRE(snapshot.held == 2);
    SX_REQUIRE(snapshot.counters.peak_held == 2);
    SX_REQUIRE(snapshot.counters.dropped_offers == 1);
    SX_REQUIRE(Contains(LastLine(lines), "queue_full"));
    SX_REQUIRE(Contains(LastLine(lines), "dropped=1"));

    // A discarded queue is counted too, so a fault that strands held input is
    // visible rather than quiet.
    SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
    SX_REQUIRE(gate.DiscardHeld() == 2);
    SX_REQUIRE(gate.held_count() == 0);
    SX_REQUIRE(gate.Snapshot().counters.dropped_offers == 3);
    SX_REQUIRE(Contains(LastLine(lines), "discarded=2"));
    SX_REQUIRE(gate.DiscardHeld() == 0);
    std::cout << "[test] bounded queue: capacity=2 dropped="
              << gate.Snapshot().counters.dropped_offers << "\n";
}

void TestFaultedRefusalNamesSubsystem() {
    std::vector<std::string> lines;
    auto log = [&lines](const std::string& line) { lines.push_back(line); };
    ReadinessGate gate(true, ReadinessGate::kDefaultCapacity, {}, log);

    SX_REQUIRE(gate.Offer(1) == ReadinessOfferOutcome::Held);
    SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
    SX_REQUIRE(gate.Transition(ReadinessState::Faulted, "d3d12-pipeline").ok());
    SX_REQUIRE(gate.faulted_subsystem() == "d3d12-pipeline");
    SX_REQUIRE(Contains(LastLine(lines), "subsystem=d3d12-pipeline"));

    // The one event held when the pipeline faulted can never be delivered, so it
    // is dropped and counted on the fault edge rather than stranded in the queue
    // with a held count that no longer describes anything.
    SX_REQUIRE(Contains(LastLine(lines), "held=1"));
    SX_REQUIRE(Contains(LastLine(lines), "dropped=1"));
    SX_REQUIRE(gate.held_count() == 0);
    SX_REQUIRE(gate.Snapshot().counters.dropped_offers == 1);

    // Refused, and the line a user reads names what failed.
    const size_t before = lines.size();
    SX_REQUIRE(gate.Offer(1) == ReadinessOfferOutcome::Refused);
    SX_REQUIRE(lines.size() == before + 1);
    SX_REQUIRE(Contains(LastLine(lines), "refused"));
    SX_REQUIRE(Contains(LastLine(lines), "state=faulted"));
    SX_REQUIRE(Contains(LastLine(lines), "subsystem=d3d12-pipeline"));
    SX_REQUIRE(gate.Snapshot().counters.refused_offers == 1);

    // Held input cannot be released into a faulted pipeline, and the states are
    // not resurrected.
    std::vector<blackwall::ReadinessInputEvent> released;
    SX_REQUIRE(!gate.ReleaseHeld(released).ok());
    SX_REQUIRE(released.empty());
    SX_REQUIRE(!gate.Transition(ReadinessState::Ready).ok());
    SX_REQUIRE(gate.state() == ReadinessState::Faulted);
    SX_REQUIRE(gate.Snapshot().faulted_subsystem == "d3d12-pipeline");
    std::cout << "[test] faulted refusal: subsystem=d3d12-pipeline refused_offers=1\n";
}

void TestSyntheticPipelineCounter() {
    // Acceptance: boot to ready measured in frames and milliseconds on the
    // synthetic pipeline. Three cold frames, five build frames, then ready.
    std::vector<std::string> lines;
    auto log = [&lines](const std::string& line) { lines.push_back(line); };
    // The gate runs on the pipeline's synthetic clock, so ms_to_ready is exact.
    FakeClock clock;
    ReadinessGate gate(true, ReadinessGate::kDefaultCapacity, [&clock]() { return clock.ms; }, log);
    SyntheticPipeline pipeline(gate, clock);

    constexpr uint32_t kColdFrames = 3;
    constexpr uint32_t kBuildFrames = 5;
    for (uint32_t i = 0; i < kColdFrames; ++i) {
        pipeline.ColdFrame();
    }
    pipeline.StartBuild();
    for (uint32_t i = 0; i < kBuildFrames; ++i) {
        pipeline.BuildFrame();
    }
    pipeline.FinishBuild();

    const ReadinessSnapshot snapshot = gate.Snapshot();
    SX_REQUIRE(snapshot.enabled);
    SX_REQUIRE(snapshot.ready_reached);
    SX_REQUIRE(snapshot.state == ReadinessState::Ready);
    SX_REQUIRE(snapshot.counters.frames == kColdFrames + kBuildFrames);
    SX_REQUIRE(snapshot.counters.frames_to_ready == kColdFrames + kBuildFrames);
    const double expected_ms = static_cast<double>(kColdFrames + kBuildFrames) * kFrameMs;
    SX_REQUIRE(std::fabs(snapshot.counters.ms_to_ready - expected_ms) < 0.01);
    SX_REQUIRE(snapshot.counters.peak_held == kBuildFrames);
    SX_REQUIRE(snapshot.counters.held_offers == kBuildFrames);
    SX_REQUIRE(snapshot.held == kBuildFrames);
    for (ReadinessOfferOutcome outcome : pipeline.offered_outcomes()) {
        SX_REQUIRE(outcome == ReadinessOfferOutcome::Held);
    }

    // The counter is sampled on the edge and kept: later frames do not move it.
    gate.OnFrame();
    gate.OnFrame();
    const ReadinessSnapshot later = gate.Snapshot();
    SX_REQUIRE(later.counters.frames == kColdFrames + kBuildFrames + 2);
    SX_REQUIRE(later.counters.frames_to_ready == kColdFrames + kBuildFrames);
    SX_REQUIRE(later.counters.ms_to_ready == snapshot.counters.ms_to_ready);

    // One log line per transition, each with the state, the elapsed time and
    // the held count.
    std::vector<std::string> transition_lines;
    for (const std::string& line : lines) {
        if (!Contains(line, "transition")) {
            continue;
        }
        SX_REQUIRE(Contains(line, "state="));
        SX_REQUIRE(Contains(line, "elapsed_ms="));
        SX_REQUIRE(Contains(line, "held="));
        transition_lines.push_back(line);
    }
    SX_REQUIRE(transition_lines.size() == 2);
    SX_REQUIRE(Contains(transition_lines[0], "state=compiling"));
    SX_REQUIRE(Contains(transition_lines[1], "state=ready"));
    SX_REQUIRE(Contains(transition_lines[1], "held=5"));

    // And the events come back in the order they were offered.
    std::vector<blackwall::ReadinessInputEvent> released;
    SX_REQUIRE(gate.ReleaseHeld(released).ok());
    SX_REQUIRE(released.size() == kBuildFrames);
    for (size_t i = 0; i < released.size(); ++i) {
        SX_REQUIRE(released[i].sequence == i);
    }

    std::cout << "[test] synthetic pipeline: frames_to_ready="
              << snapshot.counters.frames_to_ready
              << " ms_to_ready=" << snapshot.counters.ms_to_ready
              << " peak_held=" << snapshot.counters.peak_held << "\n";
}

void TestV4ReadsOneTruth() {
    // Acceptance: V4 reads the state and the counters without a copy of the
    // state machine or a second truth. Two reads of the same gate agree, and
    // the accessors agree with the snapshot.
    ReadinessGate gate(true);
    SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
    SX_REQUIRE(gate.Offer(3) == ReadinessOfferOutcome::Held);

    const ReadinessSnapshot first = gate.Snapshot();
    const ReadinessSnapshot second = gate.Snapshot();
    SX_REQUIRE(first.state == second.state);
    SX_REQUIRE(first.held == second.held);
    SX_REQUIRE(first.counters.held_offers == second.counters.held_offers);
    SX_REQUIRE(first.state == gate.state());
    SX_REQUIRE(first.held == gate.held_count());
    SX_REQUIRE(first.enabled == gate.enabled());

    // A change made through the gate is what the next read reports.
    SX_REQUIRE(gate.Transition(ReadinessState::Ready).ok());
    const ReadinessSnapshot third = gate.Snapshot();
    SX_REQUIRE(third.state == ReadinessState::Ready);
    SX_REQUIRE(third.ready_reached);
    SX_REQUIRE(third.counters.frames_to_ready == first.counters.frames_to_ready);
    SX_REQUIRE(third.counters.transitions == first.counters.transitions + 1);
    std::cout << "[test] v4 read path: single snapshot, no second state machine\n";
}

void TestDefaultClockCountsFromConstruction() {
    // The default clock must be relative to this gate, not to the process and not
    // to the first Transition() call. The interval between the gate being armed
    // (boot) and the pipeline build starting is part of the wait the counter
    // exists to make attributable, so it has to be counted. A function-local
    // static origin put the zero point at the first transition and reported
    // roughly 0 ms for a boot that really took the whole sleep below.
    ReadinessGate gate(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    SX_REQUIRE(gate.Transition(ReadinessState::Ready).ok());

    const ReadinessSnapshot snapshot = gate.Snapshot();
    SX_REQUIRE(snapshot.ready_reached);
    // Loose bounds: the two sleeps total 60 ms and a loaded machine only makes
    // the interval longer, never shorter. The upper bound only catches a value
    // that is not monotonic milliseconds.
    SX_REQUIRE(snapshot.counters.ms_to_ready >= 55.0);
    SX_REQUIRE(snapshot.counters.ms_to_ready < 60000.0);

    // A second gate has its own origin. Sharing one would inflate the second
    // gate's boot-to-ready by the first gate's whole age.
    ReadinessGate second(true);
    SX_REQUIRE(second.Transition(ReadinessState::Compiling).ok());
    SX_REQUIRE(second.Transition(ReadinessState::Ready).ok());
    SX_REQUIRE(second.Snapshot().counters.ms_to_ready < 55.0);

    std::cout << "[test] default clock: ms_to_ready=" << snapshot.counters.ms_to_ready
              << " second_gate_ms_to_ready=" << second.Snapshot().counters.ms_to_ready << "\n";
}

void TestLogSinkMayReadTheGate() {
    // The sink is called with the gate's mutex released, so a consumer that reads
    // the gate from inside its own log line - the obvious thing for V4 to do -
    // does not re-enter the non-recursive mutex and hang.
    size_t sink_calls = 0;
    uint64_t transitions_seen = 0;
    ReadinessGate* gate_ptr = nullptr;
    auto log = [&](const std::string&) {
        ++sink_calls;
        transitions_seen = gate_ptr->Snapshot().counters.transitions;
    };
    ReadinessGate gate(true, ReadinessGate::kDefaultCapacity, {}, log);
    gate_ptr = &gate;

    SX_REQUIRE(gate.Transition(ReadinessState::Compiling).ok());
    SX_REQUIRE(sink_calls == 1);
    SX_REQUIRE(transitions_seen == 1);
    SX_REQUIRE(gate.Offer(7) == ReadinessOfferOutcome::Held);
    gate.OnFrame();
    SX_REQUIRE(gate.Transition(ReadinessState::Ready).ok());
    std::vector<blackwall::ReadinessInputEvent> released;
    SX_REQUIRE(gate.ReleaseHeld(released).ok());
    SX_REQUIRE(released.size() == 1);
    std::cout << "[test] log sink: " << sink_calls << " calls, none under the lock\n";
}

}  // namespace

int main() {
    TestSwitchOffByDefault();
    TestEveryEdge();
    TestHeldInputBeforeReady();
    TestBoundedQueue();
    TestFaultedRefusalNamesSubsystem();
    TestSyntheticPipelineCounter();
    TestV4ReadsOneTruth();
    TestDefaultClockCountsFromConstruction();
    TestLogSinkMayReadTheGate();
    std::cout << "[test_readiness_gate] all checks passed\n";
    return 0;
}
