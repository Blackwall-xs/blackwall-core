// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #580: the commit-headroom valve and long-session memory smoother. The
// policy computes a target trim amount and selects cache, staging-buffer and
// spillable-shadow victims from the current commit charge and a configured
// ceiling; the valve accounts counters and logs one line per trim; the texture
// pressure wiring answers the staging pool's idle bytes and trims them on the
// valve's behalf. Every check is device-free.
#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/texture_pressure_wiring.h"
#include "blackwall/gpu/texture_stream_pressure.h"

namespace {

namespace gpu = blackwall::gpu;
namespace pressure = blackwall::gpu::pressure;

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;

void SetEnv(const char* name, const char* value) {
#if defined(_MSC_VER)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

gpu::CommitValveConfig CeilingConfig(uint64_t ceiling) {
    gpu::CommitValveConfig config;
    config.ceiling_bytes = ceiling;
    return config;
}

gpu::CommitValveCandidate Candidate(uint64_t id, gpu::CommitValveCategory category,
                                    uint64_t bytes, uint64_t last_used_ms,
                                    bool partial_allowed = false) {
    gpu::CommitValveCandidate candidate;
    candidate.id = id;
    candidate.category = category;
    candidate.bytes = bytes;
    candidate.last_used_ms = last_used_ms;
    candidate.partial_allowed = partial_allowed;
    return candidate;
}

std::vector<gpu::CommitValveCandidate> MixedCandidates() {
    return {
        Candidate(1, gpu::CommitValveCategory::kCache, 100 * kMiB, 10, true),
        Candidate(2, gpu::CommitValveCategory::kStaging, 100 * kMiB, 5, true),
        Candidate(3, gpu::CommitValveCategory::kSpillableShadow, 100 * kMiB, 1),
    };
}

// ---------------------------------------------------------------------------
// The switch, the ceiling parser and the category names
// ---------------------------------------------------------------------------

void TestSwitchAndParsing() {
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn(nullptr));
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn(""));
    SX_REQUIRE(gpu::CommitValveSwitchIsOn("1"));
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn("0"));
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn("true"));
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn("on"));
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn("11"));
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn(" 1"));
    SX_REQUIRE(!gpu::CommitValveSwitchIsOn("1 "));

    SX_REQUIRE(gpu::CommitValveCeilingFromValue(nullptr) == 0);
    SX_REQUIRE(gpu::CommitValveCeilingFromValue("") == 0);
    SX_REQUIRE(gpu::CommitValveCeilingFromValue("0") == 0);
    SX_REQUIRE(gpu::CommitValveCeilingFromValue("-1") == 0);
    SX_REQUIRE(gpu::CommitValveCeilingFromValue("12x") == 0);
    SX_REQUIRE(gpu::CommitValveCeilingFromValue(" 1024") == 0);
    SX_REQUIRE(gpu::CommitValveCeilingFromValue("4096") == 4096);
    SX_REQUIRE(gpu::CommitValveCeilingFromValue("1073741824") == kGiB);

    SX_REQUIRE(std::string(gpu::CommitValveStateName(gpu::CommitValveState::kBelowThreshold)) ==
               "below-threshold");
    SX_REQUIRE(std::string(gpu::CommitValveStateName(gpu::CommitValveState::kApproaching)) ==
               "approaching");
    SX_REQUIRE(std::string(gpu::CommitValveStateName(gpu::CommitValveState::kAtLimit)) ==
               "at-limit");
    SX_REQUIRE(std::string(gpu::CommitValveStateName(gpu::CommitValveState::kOverLimit)) ==
               "over-limit");
    SX_REQUIRE(std::string(gpu::CommitValveCategoryName(gpu::CommitValveCategory::kCache)) ==
               "cache");
    SX_REQUIRE(std::string(gpu::CommitValveCategoryName(gpu::CommitValveCategory::kStaging)) ==
               "staging");
    SX_REQUIRE(std::string(gpu::CommitValveCategoryName(
                   gpu::CommitValveCategory::kSpillableShadow)) == "spillable-shadow");
}

// ---------------------------------------------------------------------------
// The quarter-second throttle shared by the commit valve and the shed
// ---------------------------------------------------------------------------

void TestCommitThrottle() {
    int64_t sentinel = std::numeric_limits<int64_t>::min();
    int64_t interval = gpu::kCommitThrottleIntervalUs;
    SX_REQUIRE(gpu::kCommitThrottleNeverRunUs == sentinel);
    SX_REQUIRE(interval == 250000);
    // First call with a positive clock is always due; a signed sentinel delta
    // overflowed here and left the check inert forever.
    SX_REQUIRE(gpu::CommitThrottleDue(sentinel, 1000000));
    // Within the interval is throttled; at and after the interval is due.
    SX_REQUIRE(!gpu::CommitThrottleDue(1000000, 1000000));
    SX_REQUIRE(!gpu::CommitThrottleDue(1000000, 1249999));
    SX_REQUIRE(gpu::CommitThrottleDue(1000000, 1250000));
    SX_REQUIRE(gpu::CommitThrottleDue(1000000, 2000000));
    // A backwards clock is due rather than stalling the check.
    SX_REQUIRE(gpu::CommitThrottleDue(2000000, 1000000));
    // Huge positive timestamps do not overflow.
    SX_REQUIRE(gpu::CommitThrottleDue(0, std::numeric_limits<int64_t>::max()));
    SX_REQUIRE(!gpu::CommitThrottleDue(std::numeric_limits<int64_t>::max(),
                                       std::numeric_limits<int64_t>::max()));
    // A non-positive interval disables the throttle.
    SX_REQUIRE(gpu::CommitThrottleDue(1000000, 1000001, 0));

    // The shim pattern: sentinel, then the first positive call stores the
    // timestamp, the next call inside the window returns early, and the call
    // at the boundary runs again.
    int64_t last = sentinel;
    const int64_t first = 5000000;
    SX_REQUIRE(gpu::CommitThrottleDue(last, first));
    last = first;
    SX_REQUIRE(!gpu::CommitThrottleDue(last, first + 249999));
    SX_REQUIRE(gpu::CommitThrottleDue(last, first + 250000));
    last = first + 250000;
    SX_REQUIRE(!gpu::CommitThrottleDue(last, first + 499999));
}

// ---------------------------------------------------------------------------
// Below the approach threshold: nothing is selected at all
// ---------------------------------------------------------------------------

void TestBelowThreshold() {
    const gpu::CommitValvePlan plan =
        gpu::PlanCommitValve(800 * kMiB, CeilingConfig(kGiB), MixedCandidates());
    SX_REQUIRE(plan.state == gpu::CommitValveState::kBelowThreshold);
    SX_REQUIRE(plan.target_trim_bytes == 0);
    SX_REQUIRE(plan.victims.empty());
    SX_REQUIRE(plan.planned_trim_bytes == 0);
    SX_REQUIRE(plan.deferred_bytes == 0);
    SX_REQUIRE(!plan.deferred);
    SX_REQUIRE(!plan.refused);

    // The approach boundary is inclusive: one byte under it is still below.
    const uint64_t approach = (kGiB / 1000ull) * 850ull + ((kGiB % 1000ull) * 850ull) / 1000ull;
    const gpu::CommitValvePlan just_below =
        gpu::PlanCommitValve(approach - 1, CeilingConfig(kGiB), MixedCandidates());
    SX_REQUIRE(just_below.state == gpu::CommitValveState::kBelowThreshold);
    SX_REQUIRE(just_below.victims.empty());
    const gpu::CommitValvePlan at_approach =
        gpu::PlanCommitValve(approach, CeilingConfig(kGiB), MixedCandidates());
    SX_REQUIRE(at_approach.state == gpu::CommitValveState::kApproaching);
    SX_REQUIRE(!at_approach.victims.empty());
}

// ---------------------------------------------------------------------------
// Approaching: cache victims only, bounded by the step cap
// ---------------------------------------------------------------------------

void TestApproaching() {
    // 950 MiB against a 1 GiB ceiling: the low water mark is 768 MiB, so the
    // target is 182 MiB and only the cache may be taken.
    gpu::CommitValvePlan plan =
        gpu::PlanCommitValve(950 * kMiB, CeilingConfig(kGiB), MixedCandidates());
    SX_REQUIRE(plan.state == gpu::CommitValveState::kApproaching);
    SX_REQUIRE(plan.target_trim_bytes == 182 * kMiB);
    SX_REQUIRE(plan.planned_trim_bytes == 100 * kMiB);
    SX_REQUIRE(plan.victims.size() == 1);
    SX_REQUIRE(plan.victims[0].category == gpu::CommitValveCategory::kCache);
    SX_REQUIRE(plan.victims[0].bytes == 100 * kMiB);
    SX_REQUIRE(plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 82 * kMiB);

    // Enough cache to meet the target exactly: the take is partial and the
    // staging and shadow pools stay untouched.
    std::vector<gpu::CommitValveCandidate> candidates = {
        Candidate(1, gpu::CommitValveCategory::kCache, 400 * kMiB, 0, true),
        Candidate(2, gpu::CommitValveCategory::kStaging, 400 * kMiB, 0, true),
        Candidate(3, gpu::CommitValveCategory::kSpillableShadow, 400 * kMiB, 0),
    };
    plan = gpu::PlanCommitValve(950 * kMiB, CeilingConfig(kGiB), candidates);
    SX_REQUIRE(plan.planned_trim_bytes == 182 * kMiB);
    SX_REQUIRE(plan.victims.size() == 1);
    SX_REQUIRE(plan.victims[0].bytes == 182 * kMiB);
    SX_REQUIRE(!plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 0);

    // The step cap bounds a pass even when the target is larger: with a 64 MiB
    // step the 182 MiB target takes one 64 MiB slice and defers the rest.
    std::vector<gpu::CommitValveCandidate> cache_only = {
        Candidate(1, gpu::CommitValveCategory::kCache, 400 * kMiB, 0, true),
    };
    gpu::CommitValveConfig capped = CeilingConfig(kGiB);
    capped.max_trim_bytes_per_pass = 64 * kMiB;
    plan = gpu::PlanCommitValve(950 * kMiB, capped, cache_only);
    SX_REQUIRE(plan.state == gpu::CommitValveState::kApproaching);
    SX_REQUIRE(plan.target_trim_bytes == 182 * kMiB);
    SX_REQUIRE(plan.planned_trim_bytes == 64 * kMiB);
    SX_REQUIRE(plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 118 * kMiB);

    // With no cap the whole target is taken in one pass.
    capped.max_trim_bytes_per_pass = 0;
    plan = gpu::PlanCommitValve(950 * kMiB, capped, cache_only);
    SX_REQUIRE(plan.planned_trim_bytes == 182 * kMiB);
    SX_REQUIRE(!plan.deferred);
}

// ---------------------------------------------------------------------------
// At the limit: caches then staging, never spillable shadows
// ---------------------------------------------------------------------------

void TestAtLimit() {
    gpu::CommitValvePlan plan =
        gpu::PlanCommitValve(kGiB, CeilingConfig(kGiB), MixedCandidates());
    SX_REQUIRE(plan.state == gpu::CommitValveState::kAtLimit);
    SX_REQUIRE(plan.target_trim_bytes == 256 * kMiB);
    // The cache and the staging pool together give 200 MiB; the 100 MiB shadow
    // is not eligible at the limit, so the missing 56 MiB is deferred.
    SX_REQUIRE(plan.planned_trim_bytes == 200 * kMiB);
    SX_REQUIRE(plan.victims.size() == 2);
    SX_REQUIRE(plan.victims[0].category == gpu::CommitValveCategory::kCache);
    SX_REQUIRE(plan.victims[1].category == gpu::CommitValveCategory::kStaging);
    SX_REQUIRE(plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 56 * kMiB);

    // A shadow alone cannot satisfy an at-limit trim.
    std::vector<gpu::CommitValveCandidate> shadow_only = {
        Candidate(9, gpu::CommitValveCategory::kSpillableShadow, 400 * kMiB, 0),
    };
    plan = gpu::PlanCommitValve(kGiB, CeilingConfig(kGiB), shadow_only);
    SX_REQUIRE(plan.victims.empty());
    SX_REQUIRE(plan.planned_trim_bytes == 0);
    SX_REQUIRE(plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 256 * kMiB);
}

// ---------------------------------------------------------------------------
// Over the limit: all three categories, and the step cap does not apply
// ---------------------------------------------------------------------------

void TestOverLimit() {
    // 1300 MiB against a 1 GiB ceiling: target is 1300 - 768 = 532 MiB, above
    // the 256 MiB step cap, and the emergency pass ignores the cap.
    gpu::CommitValvePlan plan =
        gpu::PlanCommitValve(1300 * kMiB, CeilingConfig(kGiB), MixedCandidates());
    SX_REQUIRE(plan.state == gpu::CommitValveState::kOverLimit);
    SX_REQUIRE(plan.target_trim_bytes == 532 * kMiB);
    SX_REQUIRE(plan.planned_trim_bytes == 300 * kMiB);
    SX_REQUIRE(plan.victims.size() == 3);
    SX_REQUIRE(plan.victims[0].category == gpu::CommitValveCategory::kCache);
    SX_REQUIRE(plan.victims[1].category == gpu::CommitValveCategory::kStaging);
    SX_REQUIRE(plan.victims[2].category == gpu::CommitValveCategory::kSpillableShadow);
    SX_REQUIRE(plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 232 * kMiB);

    // Enough spillable shadows to carry the plan past the 256 MiB step: every
    // byte of the target is planned in one emergency pass.
    std::vector<gpu::CommitValveCandidate> candidates = {
        Candidate(1, gpu::CommitValveCategory::kCache, 100 * kMiB, 0, true),
        Candidate(2, gpu::CommitValveCategory::kStaging, 100 * kMiB, 0, true),
    };
    for (uint64_t i = 0; i < 5; ++i) {
        candidates.push_back(Candidate(10 + i, gpu::CommitValveCategory::kSpillableShadow,
                                       100 * kMiB, i));
    }
    plan = gpu::PlanCommitValve(1300 * kMiB, CeilingConfig(kGiB), candidates);
    SX_REQUIRE(plan.planned_trim_bytes == 600 * kMiB);
    SX_REQUIRE(plan.planned_trim_bytes > gpu::kCommitValveTrimStepBytes);
    SX_REQUIRE(!plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 0);
    SX_REQUIRE(plan.victims.size() == 6);
    // The shadows are freed whole, so the last one carries the plan past the
    // 532 MiB target rather than being cut in half.
    SX_REQUIRE(plan.victims.back().category == gpu::CommitValveCategory::kSpillableShadow);
    SX_REQUIRE(plan.victims.back().bytes == 100 * kMiB);
}

// ---------------------------------------------------------------------------
// No ceiling configured: the consult is refused and nothing is selected
// ---------------------------------------------------------------------------

void TestRefusedWithoutCeiling() {
    const gpu::CommitValvePlan plan =
        gpu::PlanCommitValve(4 * kGiB, CeilingConfig(0), MixedCandidates());
    SX_REQUIRE(plan.refused);
    SX_REQUIRE(plan.victims.empty());
    SX_REQUIRE(plan.target_trim_bytes == 0);
    SX_REQUIRE(plan.planned_trim_bytes == 0);
    SX_REQUIRE(!plan.deferred);

    // A zero-byte candidate is never a victim.
    std::vector<gpu::CommitValveCandidate> empty_bytes = {
        Candidate(1, gpu::CommitValveCategory::kCache, 0, 0, true),
    };
    const gpu::CommitValvePlan empty =
        gpu::PlanCommitValve(950 * kMiB, CeilingConfig(kGiB), empty_bytes);
    SX_REQUIRE(empty.victims.empty());
    SX_REQUIRE(empty.deferred);
}

// ---------------------------------------------------------------------------
// Victim ordering: category first, then least recently used, then id
// ---------------------------------------------------------------------------

void TestVictimOrdering() {
    std::vector<gpu::CommitValveCandidate> candidates = {
        Candidate(12, gpu::CommitValveCategory::kSpillableShadow, 16 * kMiB, 5),
        Candidate(10, gpu::CommitValveCategory::kSpillableShadow, 16 * kMiB, 30),
        Candidate(2, gpu::CommitValveCategory::kCache, 16 * kMiB, 40),
        Candidate(3, gpu::CommitValveCategory::kStaging, 16 * kMiB, 1),
        Candidate(11, gpu::CommitValveCategory::kSpillableShadow, 16 * kMiB, 30),
        Candidate(1, gpu::CommitValveCategory::kCache, 16 * kMiB, 90),
    };
    // Far over the ceiling so every candidate is selected.
    const gpu::CommitValvePlan plan =
        gpu::PlanCommitValve(2000 * kMiB, CeilingConfig(kGiB), candidates);
    SX_REQUIRE(plan.state == gpu::CommitValveState::kOverLimit);
    SX_REQUIRE(plan.victims.size() == candidates.size());
    const std::vector<uint64_t> expected = {2, 1, 3, 12, 10, 11};
    for (size_t i = 0; i < expected.size(); ++i) {
        SX_REQUIRE(plan.victims[i].id == expected[i]);
    }
    SX_REQUIRE(plan.victims[0].category == gpu::CommitValveCategory::kCache);
    SX_REQUIRE(plan.victims[2].category == gpu::CommitValveCategory::kStaging);
    SX_REQUIRE(plan.victims[3].category == gpu::CommitValveCategory::kSpillableShadow);
    SX_REQUIRE(plan.planned_trim_bytes == 6 * 16 * kMiB);
    // The target is 2000 - 768 = 1232 MiB and the whole candidate set is 96
    // MiB, so the rest of the target is deferred.
    SX_REQUIRE(plan.target_trim_bytes == 1232 * kMiB);
    SX_REQUIRE(plan.deferred);
    SX_REQUIRE(plan.deferred_bytes == 1232 * kMiB - 6 * 16 * kMiB);
}

// ---------------------------------------------------------------------------
// Repeat trim stability: deterministic plans and no second trim after the
// commit has come down
// ---------------------------------------------------------------------------

void TestRepeatTrimStability() {
    std::vector<gpu::CommitValveCandidate> candidates = {
        Candidate(1, gpu::CommitValveCategory::kCache, 400 * kMiB, 0, true),
    };
    const gpu::CommitValvePlan first =
        gpu::PlanCommitValve(950 * kMiB, CeilingConfig(kGiB), candidates);
    const gpu::CommitValvePlan second =
        gpu::PlanCommitValve(950 * kMiB, CeilingConfig(kGiB), candidates);
    SX_REQUIRE(first.victims.size() == 1 && second.victims.size() == 1);
    SX_REQUIRE(first.victims[0].id == second.victims[0].id);
    SX_REQUIRE(first.victims[0].bytes == second.victims[0].bytes);
    SX_REQUIRE(first.planned_trim_bytes == second.planned_trim_bytes);

    // Apply the trim: the pool shrinks by what was taken and the commit drops
    // by the same bytes. The next consult finds nothing left to do.
    const uint64_t commit_after = 950 * kMiB - first.planned_trim_bytes;
    candidates[0].bytes -= first.planned_trim_bytes;
    const gpu::CommitValvePlan after =
        gpu::PlanCommitValve(commit_after, CeilingConfig(kGiB), candidates);
    SX_REQUIRE(after.state == gpu::CommitValveState::kBelowThreshold);
    SX_REQUIRE(after.victims.empty());
    SX_REQUIRE(after.target_trim_bytes == 0);
    SX_REQUIRE(!after.deferred);

    // A pool with nothing left cannot be trimmed twice running.
    candidates[0].bytes = 0;
    const gpu::CommitValvePlan nothing =
        gpu::PlanCommitValve(950 * kMiB, CeilingConfig(kGiB), candidates);
    SX_REQUIRE(nothing.victims.empty());
    SX_REQUIRE(nothing.planned_trim_bytes == 0);
}

// ---------------------------------------------------------------------------
// The smoother: approaching the ceiling trims a bounded step per pass and
// stops once the commit is back under the approach threshold
// ---------------------------------------------------------------------------

void TestSmoothingSteps() {
    gpu::CommitValveConfig config = CeilingConfig(kGiB);
    config.max_trim_bytes_per_pass = 64 * kMiB;
    uint64_t commit = 1000 * kMiB;
    uint64_t cache = 2048 * kMiB;
    uint64_t total_trimmed = 0;
    int passes = 0;
    while (passes < 20) {
        std::vector<gpu::CommitValveCandidate> candidates = {
            Candidate(1, gpu::CommitValveCategory::kCache, cache, 0, true),
        };
        const gpu::CommitValvePlan plan =
            gpu::PlanCommitValve(commit, config, candidates);
        if (plan.victims.empty()) {
            break;
        }
        SX_REQUIRE(plan.planned_trim_bytes <= config.max_trim_bytes_per_pass);
        SX_REQUIRE(plan.victims.size() == 1);
        SX_REQUIRE(plan.victims[0].category == gpu::CommitValveCategory::kCache);
        cache -= plan.planned_trim_bytes;
        commit -= plan.planned_trim_bytes;
        total_trimmed += plan.planned_trim_bytes;
        ++passes;
    }
    SX_REQUIRE(passes >= 2);
    SX_REQUIRE(passes <= 4);
    SX_REQUIRE(total_trimmed == 1000 * kMiB - commit);
    // It never overshoots the low water mark and it always stops.
    SX_REQUIRE(commit >= 768 * kMiB);
    const uint64_t approach =
        (kGiB / 1000ull) * gpu::kCommitValveApproachPermille +
        ((kGiB % 1000ull) * gpu::kCommitValveApproachPermille) / 1000ull;
    SX_REQUIRE(commit < approach);
    std::vector<gpu::CommitValveCandidate> remaining = {
        Candidate(1, gpu::CommitValveCategory::kCache, cache, 0, true),
    };
    const gpu::CommitValvePlan settled = gpu::PlanCommitValve(commit, config, remaining);
    SX_REQUIRE(settled.state == gpu::CommitValveState::kBelowThreshold);
    SX_REQUIRE(settled.victims.empty());
}

// ---------------------------------------------------------------------------
// The valve wrapper: counters and one log line per trim
// ---------------------------------------------------------------------------

void TestValveCountersAndLog() {
    gpu::CommitValve valve(CeilingConfig(kGiB));
    std::vector<std::string> lines;
    valve.SetLogSink([&lines](const std::string& line) { lines.push_back(line); });

    // Below the threshold: a check, no trim, no line.
    gpu::CommitValvePlan plan = valve.Consult(800 * kMiB, MixedCandidates());
    SX_REQUIRE(plan.state == gpu::CommitValveState::kBelowThreshold);
    gpu::CommitValveStats stats = valve.GetStats();
    SX_REQUIRE(stats.checks == 1);
    SX_REQUIRE(stats.trims == 0);
    SX_REQUIRE(stats.trimmed_bytes == 0);
    SX_REQUIRE(stats.deferred_trims == 0);
    SX_REQUIRE(stats.refusals == 0);
    SX_REQUIRE(lines.empty());

    // Approaching with only the cache available: one trim, one line, and the
    // part of the target that could not be met is a deferred trim.
    std::vector<gpu::CommitValveCandidate> cache_only = {
        Candidate(1, gpu::CommitValveCategory::kCache, 100 * kMiB, 0, true),
    };
    plan = valve.Consult(950 * kMiB, cache_only);
    SX_REQUIRE(plan.victims.size() == 1);
    SX_REQUIRE(plan.planned_trim_bytes == 100 * kMiB);
    stats = valve.GetStats();
    SX_REQUIRE(stats.checks == 2);
    SX_REQUIRE(stats.trims == 1);
    SX_REQUIRE(stats.trimmed_bytes == 100 * kMiB);
    SX_REQUIRE(stats.victims_trimmed == 1);
    SX_REQUIRE(stats.deferred_trims == 1);
    SX_REQUIRE(stats.deferred_bytes == 82 * kMiB);
    SX_REQUIRE(stats.refusals == 0);
    SX_REQUIRE(lines.size() == 1);
    SX_REQUIRE(lines[0].find("state=approaching") != std::string::npos);
    SX_REQUIRE(lines[0].find("cache_victims=1") != std::string::npos);
    SX_REQUIRE(lines[0].find("staging_victims=0") != std::string::npos);
    SX_REQUIRE(lines[0].find("shadow_victims=0") != std::string::npos);

    // Over the limit with nothing left to trim: no line, but the counters move.
    plan = valve.Consult(1300 * kMiB, {});
    SX_REQUIRE(plan.victims.empty());
    SX_REQUIRE(plan.deferred);
    stats = valve.GetStats();
    SX_REQUIRE(stats.checks == 3);
    SX_REQUIRE(stats.trims == 1);
    SX_REQUIRE(stats.deferred_trims == 2);
    SX_REQUIRE(lines.size() == 1);

    // A valve with no ceiling refuses and logs nothing.
    gpu::CommitValve refused(CeilingConfig(0));
    std::vector<std::string> refused_lines;
    refused.SetLogSink([&refused_lines](const std::string& line) { refused_lines.push_back(line); });
    plan = refused.Consult(4 * kGiB, MixedCandidates());
    SX_REQUIRE(plan.refused);
    stats = refused.GetStats();
    SX_REQUIRE(stats.checks == 1);
    SX_REQUIRE(stats.refusals == 1);
    SX_REQUIRE(stats.trims == 0);
    SX_REQUIRE(stats.trimmed_bytes == 0);
    SX_REQUIRE(refused_lines.empty());

    // The formatter names every field the line carries.
    std::vector<gpu::CommitValveCandidate> staged = {
        Candidate(1, gpu::CommitValveCategory::kCache, 100 * kMiB, 0, true),
        Candidate(2, gpu::CommitValveCategory::kStaging, 100 * kMiB, 0, true),
    };
    const gpu::CommitValvePlan at_limit =
        gpu::PlanCommitValve(kGiB, CeilingConfig(kGiB), staged);
    const std::string line = gpu::FormatCommitValveTrimLine(at_limit, kGiB, kGiB);
    SX_REQUIRE(line.find("state=at-limit") != std::string::npos);
    SX_REQUIRE(line.find("target=268435456") != std::string::npos);
    SX_REQUIRE(line.find("planned=209715200") != std::string::npos);
    SX_REQUIRE(line.find("deferred=58720256") != std::string::npos);
    SX_REQUIRE(line.find("staging_victims=1") != std::string::npos);
}

// ---------------------------------------------------------------------------
// The staging pool side of the valve in the texture pressure wiring
// ---------------------------------------------------------------------------

void TestStagingTrimWiring() {
    SetEnv(pressure::kWiringSwitchEnvVar, "1");
    pressure::TexturePressureWiring wiring;
    SX_REQUIRE(wiring.ObserveSwitch());

    std::vector<pressure::TexturePressureWiring::ArenaLease> leases;
    wiring.LeaseWaveArenas(3, 4, 1000, leases);
    SX_REQUIRE(leases.size() == 3);
    SX_REQUIRE(wiring.IdleArenaBytes() == 0);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 3 * gpu::kDetileArenaBytes);

    // Idle stamps: leases[0] at 1002, leases[1] at 1000, leases[2] at 1002.
    wiring.ReleaseArena(leases[0].id, 1002);
    wiring.ReleaseArena(leases[1].id, 1000);
    wiring.ReleaseArena(leases[2].id, 1002);
    SX_REQUIRE(wiring.IdleArenaBytes() == 3 * gpu::kDetileArenaBytes);

    // A one-byte request frees only the least recently idle arena, not the
    // whole idle pool; the answer is the whole arena that actually left.
    uint64_t freed = wiring.TrimArenasForCommitValve(1, 1003);
    SX_REQUIRE(freed == gpu::kDetileArenaBytes);
    SX_REQUIRE(wiring.IdleArenaBytes() == 2 * gpu::kDetileArenaBytes);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 2 * gpu::kDetileArenaBytes);
    std::vector<uint64_t> dropped;
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1);
    SX_REQUIRE(dropped[0] == leases[1].id);
    SX_REQUIRE(wiring.GetCounts().arenas_trimmed_idle == 1);

    // A repeat one-byte request frees one more; the tie on idle time goes by
    // the arena id.
    freed = wiring.TrimArenasForCommitValve(1, 1004);
    SX_REQUIRE(freed == gpu::kDetileArenaBytes);
    SX_REQUIRE(wiring.IdleArenaBytes() == gpu::kDetileArenaBytes);
    dropped.clear();
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1);
    SX_REQUIRE(dropped[0] == leases[0].id);
    SX_REQUIRE(wiring.GetCounts().arenas_trimmed_idle == 2);

    // Exact boundary: one arena left, a request of one arena frees it.
    freed = wiring.TrimArenasForCommitValve(gpu::kDetileArenaBytes, 1005);
    SX_REQUIRE(freed == gpu::kDetileArenaBytes);
    SX_REQUIRE(wiring.IdleArenaBytes() == 0);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 0);
    dropped.clear();
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1 && dropped[0] == leases[2].id);
    SX_REQUIRE(wiring.GetCounts().arenas_trimmed_idle == 3);

    // Zero idle: a repeat request frees nothing and reports nothing.
    SX_REQUIRE(wiring.TrimArenasForCommitValve(gpu::kDetileArenaBytes, 1006) == 0);
    dropped.clear();
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.empty());
    SX_REQUIRE(wiring.TrimArenasForCommitValve(0, 1007) == 0);

    // A partial multi-arena request frees only the needed arenas (two for a
    // request one byte past one arena), and an over-budget request frees only
    // what is idle.
    std::vector<pressure::TexturePressureWiring::ArenaLease> more;
    wiring.LeaseWaveArenas(3, 4, 2000, more);
    SX_REQUIRE(more.size() == 3);
    wiring.ReleaseArena(more[0].id, 2000);
    wiring.ReleaseArena(more[1].id, 2001);
    wiring.ReleaseArena(more[2].id, 2002);
    freed = wiring.TrimArenasForCommitValve(gpu::kDetileArenaBytes + 1, 2003);
    SX_REQUIRE(freed == 2 * gpu::kDetileArenaBytes);
    SX_REQUIRE(wiring.IdleArenaBytes() == gpu::kDetileArenaBytes);
    dropped.clear();
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 2);
    SX_REQUIRE(dropped[0] == more[0].id && dropped[1] == more[1].id);
    SX_REQUIRE(wiring.GetCounts().arenas_trimmed_idle == 5);
    freed = wiring.TrimArenasForCommitValve(100 * kMiB, 2004);
    SX_REQUIRE(freed == gpu::kDetileArenaBytes);
    SX_REQUIRE(wiring.IdleArenaBytes() == 0);
    SX_REQUIRE(wiring.ArenaPoolBytes() == 0);
    dropped.clear();
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1 && dropped[0] == more[2].id);
    SX_REQUIRE(wiring.GetCounts().arenas_trimmed_idle == 6);

    // An in-use arena is never a victim, even when the request is far past the
    // idle bytes.
    std::vector<pressure::TexturePressureWiring::ArenaLease> pair;
    wiring.LeaseWaveArenas(2, 4, 3000, pair);
    SX_REQUIRE(pair.size() == 2);
    wiring.ReleaseArena(pair[0].id, 3000);
    freed = wiring.TrimArenasForCommitValve(100 * kMiB, 3001);
    SX_REQUIRE(freed == gpu::kDetileArenaBytes);
    SX_REQUIRE(wiring.IdleArenaBytes() == 0);
    SX_REQUIRE(wiring.ArenaPoolBytes() == gpu::kDetileArenaBytes);
    dropped.clear();
    wiring.TakeDroppedArenas(dropped);
    SX_REQUIRE(dropped.size() == 1 && dropped[0] == pair[0].id);
    SX_REQUIRE(wiring.GetCounts().arenas_trimmed_idle == 7);

    // A single large arena: a request below one arena frees the whole arena and
    // the answer is the actual bytes freed, not the requested bytes.
    gpu::DetileArenaConfig large;
    large.arena_bytes = 64 * kMiB;
    pressure::TexturePressureWiring large_wiring(large);
    SX_REQUIRE(large_wiring.ObserveSwitch());
    std::vector<pressure::TexturePressureWiring::ArenaLease> large_leases;
    large_wiring.LeaseWaveArenas(1, 4, 4000, large_leases);
    SX_REQUIRE(large_leases.size() == 1);
    large_wiring.ReleaseArena(large_leases[0].id, 4000);
    SX_REQUIRE(large_wiring.IdleArenaBytes() == 64 * kMiB);
    SX_REQUIRE(large_wiring.TrimArenasForCommitValve(1, 4001) == 64 * kMiB);
    SX_REQUIRE(large_wiring.IdleArenaBytes() == 0);

    // A wiring with the switch off exposes no idle bytes and trims nothing.
    SetEnv(pressure::kWiringSwitchEnvVar, nullptr);
    pressure::TexturePressureWiring off;
    SX_REQUIRE(!off.ObserveSwitch());
    SX_REQUIRE(off.IdleArenaBytes() == 0);
    SX_REQUIRE(off.TrimArenasForCommitValve(kMiB, 0) == 0);
}

}  // namespace

int main() {
    TestSwitchAndParsing();
    TestCommitThrottle();
    TestBelowThreshold();
    TestApproaching();
    TestAtLimit();
    TestOverLimit();
    TestRefusedWithoutCeiling();
    TestVictimOrdering();
    TestRepeatTrimStability();
    TestSmoothingSteps();
    TestValveCountersAndLog();
    TestStagingTrimWiring();
    std::printf("[test_i580_commit_valve] all checks passed\n");
    return 0;
}
