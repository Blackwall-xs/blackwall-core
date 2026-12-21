// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #751: the ray tracing unbuilt-structure policy, its build generation
// record, its switch, its counters, its one-time log line and the empty, valid
// root a dropped call answers. Device-free: no device, no host API, no shader.
//
// The policy value type is pure, so the switch spellings, the resolved policy
// and the decision for an unbuilt, held and built structure are pinned first.
// The process-wide record is then driven directly: a build raises the
// generation and counts a build seen, a dispatch that names an address with no
// build generation is dropped and counted, the first drop of the process logs
// exactly one line, the outputs it clears are counted, and the record forgets,
// re-records and evicts its oldest generation when the table fills.
//
// Issue #929 then pins the per-command-list visibility of a build: a build on
// the same list binds at once, a build on another list that has not submitted
// is refused to a trace on another list (counted in unsubmitted_refusals) and
// binds after its list is submitted, and an in-place rebuild keeps the earlier
// version for a trace already bound to it (counted in earlier_version_binds).

#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "blackwall/gpu/rt_bvh.h"

namespace {

std::vector<std::string> g_log_lines;

void CaptureLogLine(const std::string& line) {
    g_log_lines.push_back(line);
}

bool Contains(const std::string& text, const char* token) {
    return text.find(token) != std::string::npos;
}

void ResetAll() {
    blackwall::SetRtUnbuiltLogSink(CaptureLogLine);
    g_log_lines.clear();
    blackwall::ResetRtUnbuiltPolicyState();
}

void TestSwitchSpellings() {
    using blackwall::RtUnbuiltPolicyMode;
    SX_REQUIRE(blackwall::ResolveRtUnbuiltPolicyMode(nullptr) == RtUnbuiltPolicyMode::kForward);
    for (const char* value : {"", "0", "off", "false", "no", "forward", "OFF", "FaLsE",
                              "garbage", "1off", "dropx"}) {
        SX_REQUIRE(blackwall::ResolveRtUnbuiltPolicyMode(value) == RtUnbuiltPolicyMode::kForward);
    }
    for (const char* value : {"1", "on", "true", "yes", "drop", "ON", "TRUE", "Drop", "DROP"}) {
        SX_REQUIRE(blackwall::ResolveRtUnbuiltPolicyMode(value) == RtUnbuiltPolicyMode::kDrop);
    }
    SX_REQUIRE(std::strcmp(blackwall::RtUnbuiltPolicyModeName(RtUnbuiltPolicyMode::kForward),
                           "forward") == 0);
    SX_REQUIRE(std::strcmp(blackwall::RtUnbuiltPolicyModeName(RtUnbuiltPolicyMode::kDrop),
                           "drop") == 0);

    // The policy value type resolves from the raw value: forward leaves every
    // decision off and drop arms both halves and the output clear.
    const blackwall::RtUnbuiltPolicy forward = blackwall::ResolveRtUnbuiltPolicy("off");
    SX_REQUIRE(forward.mode == RtUnbuiltPolicyMode::kForward);
    SX_REQUIRE(!forward.drop_unbuilt_builds);
    SX_REQUIRE(!forward.drop_unbuilt_dispatches);
    SX_REQUIRE(!forward.clear_written_outputs);
    SX_REQUIRE(forward.hold_frames == blackwall::kRtUnbuiltDefaultHoldFrames);

    const blackwall::RtUnbuiltPolicy drop = blackwall::ResolveRtUnbuiltPolicy("drop");
    SX_REQUIRE(drop.mode == RtUnbuiltPolicyMode::kDrop);
    SX_REQUIRE(drop.drop_unbuilt_builds);
    SX_REQUIRE(drop.drop_unbuilt_dispatches);
    SX_REQUIRE(drop.clear_written_outputs);
    SX_REQUIRE(drop.hold_frames == 0u);

    // Both sides of the policy are reachable through the environment switch.
    _putenv_s(blackwall::kRtUnbuiltPolicyEnv, "drop");
    SX_REQUIRE(blackwall::ResolveRtUnbuiltPolicyFromEnvironment().mode ==
               RtUnbuiltPolicyMode::kDrop);
    _putenv_s(blackwall::kRtUnbuiltPolicyEnv, "forward");
    SX_REQUIRE(blackwall::ResolveRtUnbuiltPolicyFromEnvironment().mode ==
               RtUnbuiltPolicyMode::kForward);
    _putenv_s(blackwall::kRtUnbuiltPolicyEnv, "");
    SX_REQUIRE(blackwall::ResolveRtUnbuiltPolicyFromEnvironment().mode ==
               RtUnbuiltPolicyMode::kForward);
}

void TestEmptyValidRoot() {
    const blackwall::RtAabb root = blackwall::EmptyRtRootBounds();
    const volatile size_t root_bytes = sizeof(root);
    SX_REQUIRE(root_bytes == 24u);
    float values[6] = {root.min.x, root.min.y, root.min.z, root.max.x, root.max.y, root.max.z};
    uint32_t bits[6] = {};
    std::memcpy(bits, values, sizeof(bits));
    // The empty axis-aligned box: min +1e30 on every axis, max -1e30.
    SX_REQUIRE(bits[0] == 0x7149F2CAu);
    SX_REQUIRE(bits[1] == 0x7149F2CAu);
    SX_REQUIRE(bits[2] == 0x7149F2CAu);
    SX_REQUIRE(bits[3] == 0xF149F2CAu);
    SX_REQUIRE(bits[4] == 0xF149F2CAu);
    SX_REQUIRE(bits[5] == 0xF149F2CAu);

    // The same bytes a default-constructed tree's root answers, and the box
    // no ray intersects.
    const blackwall::RtAabb default_box{};
    SX_REQUIRE(std::memcmp(&default_box, &root, sizeof(root)) == 0);
    const blackwall::BvhAccelerationStructure unbuilt;
    const blackwall::RtAabb unbuilt_root = unbuilt.RootBounds();
    SX_REQUIRE(std::memcmp(&unbuilt_root, &root, sizeof(root)) == 0);
    blackwall::RtRay ray{};
    ray.origin = {0.0f, 0.0f, -2.0f};
    ray.direction = {0.0f, 0.0f, 1.0f};
    blackwall::RtHit hit{};
    SX_REQUIRE(!unbuilt.TraceRay(ray, hit));

    // A decision that passes still carries the empty root for the caller.
    const blackwall::RtUnbuiltDecision passed = blackwall::EvaluateRtUnbuiltStructure(
        blackwall::ResolveRtUnbuiltPolicy("forward"), false, 0, 0);
    SX_REQUIRE(std::memcmp(&passed.empty_root, &root, sizeof(root)) == 0);
}

void TestEvaluate() {
    using blackwall::RtUnbuiltDecision;
    const blackwall::RtUnbuiltPolicy forward = blackwall::ResolveRtUnbuiltPolicy(nullptr);
    const blackwall::RtUnbuiltPolicy drop = blackwall::ResolveRtUnbuiltPolicy("1");

    // Forward: nothing is ever dropped, built or not, held or not.
    RtUnbuiltDecision d = blackwall::EvaluateRtUnbuiltStructure(forward, false, 0, 0);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.clear_outputs);
    SX_REQUIRE(d.unbuilt);
    SX_REQUIRE(!d.held);
    d = blackwall::EvaluateRtUnbuiltStructure(forward, true, 0, 0);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.clear_outputs);

    // Armed: an unbuilt structure is dropped on both halves and its written
    // outputs are cleared.
    d = blackwall::EvaluateRtUnbuiltStructure(drop, false, 0, 0);
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.clear_outputs);
    SX_REQUIRE(d.unbuilt);
    SX_REQUIRE(d.generation == 0u);
    SX_REQUIRE(d.frames_since_build == 0u);
    d = blackwall::EvaluateRtUnbuiltStructure(drop, true, 0, 0);
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.clear_outputs);
    SX_REQUIRE(d.unbuilt);

    // Armed: a build generation passes at once with the default hold of zero.
    d = blackwall::EvaluateRtUnbuiltStructure(drop, false, 1, 0);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.clear_outputs);
    SX_REQUIRE(!d.unbuilt);
    SX_REQUIRE(!d.held);
    SX_REQUIRE(d.generation == 1u);

    // A hold window holds a fresh build for that many frames since the build.
    blackwall::RtUnbuiltPolicy held = drop;
    held.hold_frames = 2;
    d = blackwall::EvaluateRtUnbuiltStructure(held, false, 3, 0);
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.held);
    SX_REQUIRE(!d.unbuilt);
    SX_REQUIRE(d.clear_outputs);
    SX_REQUIRE(d.frames_since_build == 0u);
    d = blackwall::EvaluateRtUnbuiltStructure(held, false, 3, 1);
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.held);
    d = blackwall::EvaluateRtUnbuiltStructure(held, false, 3, 2);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.held);
    SX_REQUIRE(!d.clear_outputs);

    // Each half of the policy can be turned off on its own.
    blackwall::RtUnbuiltPolicy dispatch_only = drop;
    dispatch_only.drop_unbuilt_builds = false;
    d = blackwall::EvaluateRtUnbuiltStructure(dispatch_only, true, 0, 0);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.clear_outputs);
    SX_REQUIRE(d.unbuilt);
    d = blackwall::EvaluateRtUnbuiltStructure(dispatch_only, false, 0, 0);
    SX_REQUIRE(d.drop);
    blackwall::RtUnbuiltPolicy no_clear = drop;
    no_clear.clear_written_outputs = false;
    d = blackwall::EvaluateRtUnbuiltStructure(no_clear, false, 0, 0);
    SX_REQUIRE(d.drop);
    SX_REQUIRE(!d.clear_outputs);
}

void TestBuildGenerationRecord() {
    ResetAll();
    SX_REQUIRE(blackwall::RtBuildGeneration(0x1000) == 0u);
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x1000) == 1u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0x1000) == 1u);
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x1000) == 2u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0x1000) == 2u);
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == 2u);

    // Address 0 is not a structure address and is never recorded.
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0) == 0u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0) == 0u);
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == 2u);

    // Frames since the build age with the frame counter.
    SX_REQUIRE(blackwall::RtBuildFrame() == 0u);
    SX_REQUIRE(blackwall::RtBuildFramesSinceBuild(0x1000) == 0u);
    blackwall::AdvanceRtBuildFrame();
    blackwall::AdvanceRtBuildFrame();
    SX_REQUIRE(blackwall::RtBuildFrame() == 2u);
    SX_REQUIRE(blackwall::RtBuildFramesSinceBuild(0x1000) == 2u);
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == 2u);

    // A forget empties the record, and the address can be recorded again.
    SX_REQUIRE(blackwall::ForgetRtBuildGeneration(0x1000));
    SX_REQUIRE(!blackwall::ForgetRtBuildGeneration(0x1000));
    SX_REQUIRE(blackwall::RtBuildGeneration(0x1000) == 0u);
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x1000) == 1u);

    // A tombstone a forget left is reused, so the table does not fill with
    // forgotten addresses.
    SX_REQUIRE(blackwall::ForgetRtBuildGeneration(0x1000));
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x5001) == 1u);
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x1000) == 1u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0x1000) == 1u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0x5001) == 1u);
}

void TestConsultCountersAndLogLine() {
    ResetAll();
    const blackwall::RtUnbuiltPolicy drop = blackwall::ResolveRtUnbuiltPolicy("drop");
    const blackwall::RtUnbuiltPolicy forward = blackwall::ResolveRtUnbuiltPolicy(nullptr);

    blackwall::RtUnbuiltCounters counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.drops == 0u);
    SX_REQUIRE(counters.clears == 0u);
    SX_REQUIRE(counters.builds_seen == 0u);

    // A dispatch naming an address with no build generation is dropped, its
    // written outputs are cleared, and the first drop logs one line.
    blackwall::RtUnbuiltDecision d =
        blackwall::ConsultRtUnbuiltPolicy(0x2000, false, drop, "TestDispatch");
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.clear_outputs);
    SX_REQUIRE(d.unbuilt);
    SX_REQUIRE(d.generation == 0u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.drops == 1u);
    SX_REQUIRE(counters.clears == 1u);
    SX_REQUIRE(counters.builds_seen == 0u);
    SX_REQUIRE(g_log_lines.size() == 1u);
    SX_REQUIRE(Contains(g_log_lines[0], "[Blackwall][rt-unbuilt]"));
    SX_REQUIRE(Contains(g_log_lines[0], "entry=TestDispatch"));
    SX_REQUIRE(Contains(g_log_lines[0], "structure=0x2000"));
    SX_REQUIRE(Contains(g_log_lines[0], "kind=dispatch"));
    SX_REQUIRE(Contains(g_log_lines[0], "reason=unbuilt"));
    SX_REQUIRE(Contains(g_log_lines[0], "drops=1"));
    SX_REQUIRE(Contains(g_log_lines[0], "clears=1"));
    SX_REQUIRE(Contains(g_log_lines[0], "builds_seen=0"));

    // The line is one-time: a second drop counts but logs nothing.
    d = blackwall::ConsultRtUnbuiltPolicy(0x2001, false, drop, "TestDispatch");
    SX_REQUIRE(d.drop);
    SX_REQUIRE(g_log_lines.size() == 1u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.drops == 2u);
    SX_REQUIRE(counters.clears == 2u);

    // A build naming an unbuilt input is dropped too, with the build kind.
    d = blackwall::ConsultRtUnbuiltPolicy(0x2002, true, drop, "TestBuild");
    SX_REQUIRE(d.drop);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.drops == 3u);
    SX_REQUIRE(counters.clears == 3u);
    SX_REQUIRE(g_log_lines.size() == 1u);

    // A build records a generation, and the later dispatch naming it passes.
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x2000) == 1u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.builds_seen == 1u);
    d = blackwall::ConsultRtUnbuiltPolicy(0x2000, false, drop, "TestDispatch");
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.clear_outputs);
    SX_REQUIRE(!d.unbuilt);
    SX_REQUIRE(d.generation == 1u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.drops == 3u);
    SX_REQUIRE(counters.clears == 3u);
    SX_REQUIRE(counters.builds_seen == 1u);

    // Forward forces the other side: an unbuilt address passes and counts
    // nothing.
    d = blackwall::ConsultRtUnbuiltPolicy(0x3000, false, forward, "TestForward");
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.clear_outputs);
    SX_REQUIRE(d.unbuilt);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.drops == 3u);
    SX_REQUIRE(counters.clears == 3u);

    // A held build is dropped by the hold window and counted as a drop.
    blackwall::RtUnbuiltPolicy held = drop;
    held.hold_frames = 1;
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x2100) == 1u);
    d = blackwall::ConsultRtUnbuiltPolicy(0x2100, false, held, "TestHeld");
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.held);
    SX_REQUIRE(d.clear_outputs);
    blackwall::AdvanceRtBuildFrame();
    d = blackwall::ConsultRtUnbuiltPolicy(0x2100, false, held, "TestHeld");
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(d.frames_since_build == 1u);
}

void TestTableEvictsOldestGeneration() {
    ResetAll();
    // Fill the record (1024 slots) with distinct addresses, each one frame
    // later than the last so the oldest is the first recorded.
    for (uint64_t i = 0; i < 1024; ++i) {
        blackwall::AdvanceRtBuildFrame();
        SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x10000 + i) == 1u);
    }
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == 1024u);
    for (uint64_t i = 0; i < 1024; ++i) {
        SX_REQUIRE(blackwall::RtBuildGeneration(0x10000 + i) == 1u);
    }

    // The next address evicts the oldest generation: an evicted structure
    // reads as unbuilt, the direction the policy drops rather than forwards.
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x20000) == 1u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0x20000) == 1u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0x10000) == 0u);
    SX_REQUIRE(blackwall::RtUnbuiltPolicyCounters().builds_seen == 1025u);

    // And a dispatch naming the evicted address is dropped as unbuilt.
    const blackwall::RtUnbuiltPolicy drop = blackwall::ResolveRtUnbuiltPolicy("drop");
    const blackwall::RtUnbuiltDecision d =
        blackwall::ConsultRtUnbuiltPolicy(0x10000, false, drop, "TestEvicted");
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.unbuilt);
}

// Issue #929: a structure record carries the build list token, a submitted
// flag and one earlier version. These tests drive the list-aware record and
// consultation directly with device-free tokens.
void TestPerListVisibility() {
    ResetAll();
    const blackwall::RtUnbuiltPolicy drop = blackwall::ResolveRtUnbuiltPolicy("drop");

    // A build on list A is visible at once to a trace on the same list A.
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x4000, 101) == 1u);
    blackwall::RtUnbuiltDecision d =
        blackwall::ConsultRtUnbuiltPolicy(0x4000, false, drop, "TestSameListTrace", 101);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.unbuilt);
    SX_REQUIRE(d.generation == 1u);

    // A trace on another list B does not see list A's unsubmitted build: the
    // structure is unbuilt to it, the trace is refused (dropped under the armed
    // policy), and the refusal is counted.
    blackwall::RtUnbuiltCounters counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.unsubmitted_refusals == 0u);
    SX_REQUIRE(counters.earlier_version_binds == 0u);
    d = blackwall::ConsultRtUnbuiltPolicy(0x4000, false, drop, "TestOtherListTrace", 202);
    SX_REQUIRE(d.drop);
    SX_REQUIRE(d.clear_outputs);
    SX_REQUIRE(d.unbuilt);
    SX_REQUIRE(d.generation == 0u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.drops == 1u);
    SX_REQUIRE(counters.clears == 1u);
    SX_REQUIRE(counters.unsubmitted_refusals == 1u);
    SX_REQUIRE(blackwall::RtVisibleBuildGeneration(0x4000, 202) == 0u);

    // After list A is submitted the trace on list B binds the submitted version.
    blackwall::MarkListSubmitted(101);
    d = blackwall::ConsultRtUnbuiltPolicy(0x4000, false, drop, "TestOtherListTrace", 202);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.unbuilt);
    SX_REQUIRE(d.generation == 1u);
    SX_REQUIRE(blackwall::RtVisibleBuildGeneration(0x4000, 202) == 1u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.unsubmitted_refusals == 1u);
    SX_REQUIRE(counters.earlier_version_binds == 0u);

    // An in-place rebuild on list A is unsubmitted again; list B keeps binding
    // the kept earlier version it was already bound to and counts the bind.
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x4000, 101) == 2u);
    SX_REQUIRE(blackwall::RtBuildGeneration(0x4000) == 2u);
    d = blackwall::ConsultRtUnbuiltPolicy(0x4000, false, drop, "TestOtherListTrace", 202);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.unbuilt);
    SX_REQUIRE(d.generation == 1u);
    SX_REQUIRE(blackwall::RtVisibleBuildGeneration(0x4000, 202) == 1u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.earlier_version_binds == 1u);
    SX_REQUIRE(counters.unsubmitted_refusals == 1u);

    // A trace on the rebuilding list A binds the new generation at once.
    d = blackwall::ConsultRtUnbuiltPolicy(0x4000, false, drop, "TestSameListTrace", 101);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(d.generation == 2u);

    // Once list A submits again, list B binds generation 2.
    blackwall::MarkListSubmitted(101);
    d = blackwall::ConsultRtUnbuiltPolicy(0x4000, false, drop, "TestOtherListTrace", 202);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(d.generation == 2u);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.earlier_version_binds == 1u);
    SX_REQUIRE(counters.unsubmitted_refusals == 1u);

    // A device-level build (list token 0) is visible at once to every list.
    SX_REQUIRE(blackwall::RecordRtBuildGeneration(0x4100) == 1u);
    d = blackwall::ConsultRtUnbuiltPolicy(0x4100, false, drop, "TestDeviceTrace", 303);
    SX_REQUIRE(!d.drop);
    SX_REQUIRE(!d.unbuilt);
    SX_REQUIRE(d.generation == 1u);
    SX_REQUIRE(blackwall::RtVisibleBuildGeneration(0x4100, 303) == 1u);

    // Forward counts neither new counter: the facts are answered but the
    // switch keeps the forward path.
    const blackwall::RtUnbuiltPolicy forward = blackwall::ResolveRtUnbuiltPolicy(nullptr);
    d = blackwall::ConsultRtUnbuiltPolicy(0x4000, false, forward, "TestForwardOtherList", 404);
    SX_REQUIRE(!d.drop);
    counters = blackwall::RtUnbuiltPolicyCounters();
    SX_REQUIRE(counters.earlier_version_binds == 1u);
    SX_REQUIRE(counters.unsubmitted_refusals == 1u);
}

}  // namespace

int main() {
    TestSwitchSpellings();
    TestEmptyValidRoot();
    TestEvaluate();
    TestBuildGenerationRecord();
    TestConsultCountersAndLogLine();
    TestTableEvictsOldestGeneration();
    TestPerListVisibility();
    ResetAll();
    std::fprintf(stdout, "[test_i751_rt_unbuilt_policy] PASSED\n");
    return 0;
}
