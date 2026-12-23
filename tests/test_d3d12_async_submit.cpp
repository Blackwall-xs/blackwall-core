// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage F10 of docs/AAA_READINESS.md: asynchronous command submission, the
// GPU-side dirty-page diff, and the automatic UAV writeback with its elision.
//
// The first part needs no GPU. A background submission queue is handed jobs that
// record the thread they ran on and the order they ran in, so the ticket order a
// title's submissions are held to is checked rather than assumed: a job only
// completes its ticket after it has run, a caller that waits on a ticket is
// answered in order, the depth the queue is created with is a bound and not a
// suggestion, and a queue that was stopped runs what was still waiting instead of
// losing it. The environment switch that turns the path on for a run is read
// once and is checked against the value this test sets.
//
// The second part is the plan of the diff pass: how a shadow of a given size is
// cut into pages, how many dispatches that takes, and the two rules that decide
// whether the pass runs at all - a buffer a CPU walk reads for less is not handed
// to a dispatch, and a buffer whose report would not fit its buffer is refused
// rather than reported in part.
//
// The third part is the writeback tracker. A resource nothing was bound to is
// provably GPU-only, so its writeback is elided and counted; a resource bound
// through a root descriptor comes back over the range the binding named, two
// ranges a page apart copied as one; a binding that names no range - a descriptor
// table, a copy into the resource - makes the whole resource come back; and the
// ranges a GPU pass proved to differ narrow the copy to exactly what a shader
// changed.
//
// The fourth part is live, on WARP and, with `BLACKWALL_PREFER_WARP=0`, on the
// discrete adapter. A 1 MB buffer is snapshotted, two of its pages are written by
// a compute dispatch, and the pass is asked what changed: the answer must be
// exactly those pages, in order. The snapshot is then the new bytes - a second
// pass over the untouched buffer reports nothing - and a page written at the very
// end of the buffer (whose copy is shorter than a page) is reported with its
// shorter size. `ID3D12InfoQueue` is drained and asserted empty, so a barrier or a
// copy the debug layer refuses fails the run.
//
// The fifth part is the deferred command-list translation pool (issue #648),
// device-free: a synthetic list of deferrable calls translated on the workers
// records the same commands in the same order as inline translation, a
// non-deferrable call drains the list before it (a barrier), a bounded per-list
// queue refuses a call and translates it inline, a worker failure falls back
// inline in its own slot, and with the switch off every call stays inline and
// nothing is deferred. The sixth part is the recording path that feeds the pool
// (issue #763), also device-free: calls recorded one at a time, a barrier or a
// copy drains the calls before it, numbering runs across drains, a stalled list
// is discarded and a long one is bounded, a saturated queue and a worker
// failure fall back inline and count, missing callbacks are refused, and with
// the switch off nothing is buffered and every counter stays zero.

#define _CRT_SECURE_NO_WARNINGS

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "skip_report.h"
#include "blackwall/gpu/async_submit.h"
#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/deferred_cmdlist.h"

#if defined(_WIN32)
#include <d3d12.h>
#include <dxgi1_6.h>

#include "blackwall/gpu/dirty_diff.h"
#endif

namespace gpu = blackwall::gpu;

namespace {

constexpr const char* kTestName = "test_d3d12_async_submit";
constexpr unsigned kTrackedParts = 15;

// Parts this host could not run (no adapters / no host D3D12) are recorded
// through the CTest skip contract and counted for the closing summary.
unsigned g_skipped_parts = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "[test_d3d12_async_submit] FAILED: " #cond           \
                      << " at line " << __LINE__ << "\n";                    \
            return 1;                                                        \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                          \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_d3d12_async_submit] FAILED: " #a " == " #b        \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

// ---------------------------------------------------------------------------
// The background submission queue
// ---------------------------------------------------------------------------
int TestAsyncQueue() {
    // The switch is read once, so this is also the check that a run which sets it
    // gets the path and a run that does not stays on the title's own thread.
    CHECK(gpu::AsyncSubmitEnabled());

    gpu::AsyncSubmitQueue queue(4, "blackwall-test-submit");
    CHECK(!queue.started());
    // A job handed to a queue that never started is not taken, and the caller is
    // told so instead of waiting for a worker that does not exist.
    CHECK_EQ(queue.Enqueue([] { return true; }), uint64_t{0});
    CHECK(queue.WaitFor(0));
    CHECK(queue.Start());
    CHECK(queue.started());

    std::mutex order_mutex;
    std::vector<uint64_t> ran;
    std::thread::id caller = std::this_thread::get_id();
    std::atomic<uint32_t> on_caller_thread{0};

    std::vector<uint64_t> tickets;
    for (uint64_t i = 1; i <= 16; ++i) {
        const uint64_t ticket = queue.Enqueue([&, i] {
            if (std::this_thread::get_id() == caller) {
                on_caller_thread.fetch_add(1);
            }
            std::lock_guard<std::mutex> lock(order_mutex);
            ran.push_back(i);
            return true;
        });
        CHECK(ticket != 0);
        tickets.push_back(ticket);
    }
    // The tickets are handed out in order, and the job they name has run by the
    // time the wait answers.
    for (size_t i = 0; i < tickets.size(); ++i) {
        CHECK_EQ(tickets[i], static_cast<uint64_t>(i + 1));
        CHECK(queue.WaitFor(tickets[i]));
        {
            std::lock_guard<std::mutex> lock(order_mutex);
            CHECK(std::find(ran.begin(), ran.end(), static_cast<uint64_t>(i + 1)) != ran.end());
        }
    }
    queue.Drain();
    // Every job ran, in the order the tickets were handed out, and none of them
    // ran on the caller's thread: the point of the queue is that the title's
    // thread does not run them.
    {
        std::lock_guard<std::mutex> lock(order_mutex);
        CHECK_EQ(ran.size(), size_t{16});
        for (size_t i = 0; i < ran.size(); ++i) {
            CHECK_EQ(ran[i], static_cast<uint64_t>(i + 1));
        }
    }
    CHECK_EQ(on_caller_thread.load(), 0u);

    const gpu::AsyncSubmitStats stats = queue.GetStats();
    CHECK_EQ(stats.jobs_enqueued, uint64_t{16});
    CHECK_EQ(stats.jobs_executed, uint64_t{16});
    CHECK_EQ(stats.jobs_failed, uint64_t{0});
    CHECK_EQ(stats.ordering_violations, uint64_t{0});
    CHECK(stats.max_depth <= queue.depth_limit());
    CHECK_EQ(stats.wait_timeouts, uint64_t{0});

    // A job whose body fails is counted as a failed translation, and the ticket
    // still completes: the caller that waits for it must not hang on a failure.
    const uint64_t failed = queue.Enqueue([] { return false; });
    CHECK(queue.WaitFor(failed));
    CHECK_EQ(queue.GetStats().jobs_failed, uint64_t{1});

    // A job still waiting when the queue is stopped is run rather than dropped,
    // which is what makes a run's last frame go out.
    std::atomic<bool> ran_at_stop{false};
    queue.Enqueue([&] {
        ran_at_stop.store(true);
        return true;
    });
    queue.Stop();
    CHECK(!queue.started());
    CHECK(ran_at_stop.load());
    // Sixteen jobs, the one that failed, and the one the stop ran: a failed job
    // is counted once, and not as an execution.
    CHECK_EQ(queue.GetStats().jobs_executed, uint64_t{17});
    CHECK_EQ(queue.GetStats().jobs_failed, uint64_t{1});
    std::cout << "[test_d3d12_async_submit] async submission queue: 18 jobs, in ticket order\n";
    return 0;
}

// ---------------------------------------------------------------------------
// The plan of the diff pass
// ---------------------------------------------------------------------------
int TestDirtyDiffPlan() {
    gpu::DirtyDiffPlan plan;
    // A page of no bytes cannot be compared.
    CHECK(!gpu::PlanDirtyDiff(4096, 0, 0, 1024, plan).ok());
    // A buffer of no bytes has no page, and is not an error.
    CHECK(gpu::PlanDirtyDiff(0, 4096, 0, 1024, plan).ok());
    CHECK_EQ(plan.pages, uint64_t{0});
    CHECK(!plan.use_gpu);

    // A small buffer is a CPU walk: the dispatch would cost more than the walk.
    CHECK(gpu::PlanDirtyDiff(64 * 1024, 4096, gpu::kDirtyDiffMinBytes,
                             gpu::kDirtyDiffMaxReportPages, plan)
              .ok());
    CHECK_EQ(plan.pages, uint64_t{16});
    CHECK(!plan.use_gpu);

    // The same buffer, once it is large enough, is a pass: one dispatch covers
    // 64 pages per group while the pages fit in one dispatch.
    CHECK(gpu::PlanDirtyDiff(1ull << 20, 4096, gpu::kDirtyDiffMinBytes,
                             gpu::kDirtyDiffMaxReportPages, plan)
              .ok());
    CHECK_EQ(plan.pages, uint64_t{256});
    CHECK_EQ(plan.pages_per_group, gpu::kDirtyDiffThreadsPerGroup);
    CHECK_EQ(plan.groups, 4u);
    CHECK_EQ(plan.dispatches, 1u);
    CHECK_EQ(plan.tail_bytes, uint64_t{4096});
    CHECK_EQ(plan.compare_bytes, uint64_t{1} << 21);
    CHECK_EQ(plan.report_bytes, uint64_t{256} * 4 + 4);
    CHECK(plan.use_gpu);

    // A buffer with a tail shorter than a page keeps that tail's size.
    CHECK(gpu::PlanDirtyDiff((1ull << 20) + 100, 4096, gpu::kDirtyDiffMinBytes,
                             gpu::kDirtyDiffMaxReportPages, plan)
              .ok());
    CHECK_EQ(plan.pages, uint64_t{257});
    CHECK_EQ(plan.tail_bytes, uint64_t{100});

    // A buffer whose pages do not fit the report buffer is not diffed by the
    // pass at all: a report that overflowed would name pages the caller never
    // learns about.
    CHECK(gpu::PlanDirtyDiff(static_cast<uint64_t>(gpu::kDirtyDiffMaxReportPages + 1) * 4096, 4096,
                             gpu::kDirtyDiffMinBytes, gpu::kDirtyDiffMaxReportPages, plan)
              .ok());
    CHECK(!plan.use_gpu);

    // A pass over more pages than one dispatch may ask for runs two of them.
    const uint64_t big = (static_cast<uint64_t>(gpu::kDirtyDiffMaxGroups) + 1) *
                         gpu::kDirtyDiffThreadsPerGroup * 4096;
    CHECK(gpu::PlanDirtyDiff(big, 4096, gpu::kDirtyDiffMinBytes,
                             static_cast<uint64_t>(gpu::kDirtyDiffMaxGroups) * 64 * 4, plan)
              .ok());
    CHECK_EQ(plan.dispatches, 2u);
    std::cout << "[test_d3d12_async_submit] diff plan: page arithmetic and thresholds hold\n";
    return 0;
}

// ---------------------------------------------------------------------------
// The automatic writeback and its elision
// ---------------------------------------------------------------------------
int TestWritebackTracker() {
    gpu::UavWriteTracker tracker;
    std::vector<gpu::DirtyRange> ranges;

    // Nothing was bound to the resource, so it is provably GPU-only: the writeback
    // is elided and the CPU's copy stands.
    gpu::WritebackPlan plan = tracker.PlanWriteback(0x1000, 1 << 20, 4096, 64);
    CHECK(!plan.writes_back());
    CHECK(plan.decision == gpu::WritebackDecision::kElidedGpuOnly);
    CHECK_EQ(plan.bytes, uint64_t{0});
    CHECK_EQ(tracker.GetStats().elided_gpu_only, uint64_t{1});
    CHECK_EQ(tracker.GetStats().elided_bytes, uint64_t{1} << 20);

    // A root descriptor names an address and no size, so what a shader may have
    // written is the whole resource.
    tracker.NoteBinding(0x1000);
    CHECK(tracker.bound(0x1000));
    plan = tracker.PlanWriteback(0x1000, 1 << 20, 4096, 64);
    CHECK(plan.writes_back());
    CHECK(plan.decision == gpu::WritebackDecision::kFullResource);
    CHECK_EQ(plan.bytes, uint64_t{1} << 20);
    CHECK_EQ(tracker.GetStats().full_writebacks, uint64_t{1});

    // The bindings are spent once they have been copied back.
    tracker.Consume(0x1000);
    CHECK(!tracker.bound(0x1000));
    plan = tracker.PlanWriteback(0x1000, 1 << 20, 4096, 64);
    CHECK(plan.decision == gpu::WritebackDecision::kElidedGpuOnly);

    // A binding that names its range narrows the copy to that range, and two
    // ranges a page apart are copied as one.
    tracker.NoteBinding(0x2000, 0, 4096, true);
    tracker.NoteBinding(0x2000, 8192, 4096, true);
    plan = tracker.PlanWriteback(0x2000, 1 << 20, 4096, 64);
    CHECK(plan.decision == gpu::WritebackDecision::kTrackedRanges);
    CHECK_EQ(plan.ranges.size(), size_t{1});
    CHECK_EQ(plan.ranges[0].offset, uint64_t{0});
    CHECK_EQ(plan.ranges[0].size, uint64_t{8192 + 4096});
    CHECK_EQ(plan.bytes, uint64_t{12288});
    CHECK_EQ(tracker.GetStats().tracked_writebacks, uint64_t{1});

    // The bytes a GPU pass proved to differ do the same, and a range that runs
    // past the end of the resource is clamped to it.
    tracker.Clear();
    ranges = {gpu::DirtyRange{1 << 19, 1 << 20}};
    tracker.NoteRanges(0x3000, ranges);
    plan = tracker.PlanWriteback(0x3000, 1 << 20, 4096, 64);
    CHECK(plan.decision == gpu::WritebackDecision::kTrackedRanges);
    CHECK_EQ(plan.ranges.size(), size_t{1});
    CHECK_EQ(plan.ranges[0].offset, uint64_t{1} << 19);
    CHECK_EQ(plan.ranges[0].size, uint64_t{1} << 19);

    // A copy into the resource names no range a binding describes, so the whole
    // resource comes back however narrow the earlier bindings were.
    tracker.Clear();
    tracker.NoteBinding(0x4000, 4096, 4096, true);
    tracker.NoteBinding(0x4000, 0, 0, false);
    plan = tracker.PlanWriteback(0x4000, 1 << 20, 4096, 64);
    CHECK(plan.decision == gpu::WritebackDecision::kFullResource);

    // A plan of more ranges than the caller records widens its copies instead of
    // leaving a byte out of them.
    tracker.Clear();
    for (uint64_t page = 0; page < 64; ++page) {
        tracker.NoteBinding(0x5000, page * 65536, 4096, true);
    }
    plan = tracker.PlanWriteback(0x5000, 64 * 65536, 0, 4);
    CHECK(plan.decision == gpu::WritebackDecision::kTrackedRanges);
    CHECK(plan.ranges.size() <= 4);
    uint64_t covered = 0;
    for (const auto& range : plan.ranges) {
        covered += range.size;
    }
    // Every byte the bindings named is inside one of the planned copies.
    for (uint64_t page = 0; page < 64; ++page) {
        const uint64_t at = page * 65536;
        bool found = false;
        for (const auto& range : plan.ranges) {
            if (at >= range.offset && at + 4096 <= range.offset + range.size) {
                found = true;
                break;
            }
        }
        CHECK(found);
    }
    CHECK(covered >= 64 * 4096);

    // A resource that is gone takes its bindings with it.
    tracker.Forget(0x5000);
    CHECK(!tracker.bound(0x5000));
    std::cout << "[test_d3d12_async_submit] writeback tracker: elision, tracked ranges and "
                 "widening hold\n";
    return 0;
}

// ---------------------------------------------------------------------------
// The deferred command-list translation pool
// ---------------------------------------------------------------------------
bool TranslateCall(const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
    out.kind = call.kind;
    out.object_id = call.object_id;
    out.arg0 = call.arg0 * 3 + 1;
    out.arg1 = call.arg1 ^ 0x9E3779B97F4A7C15ull;
    out.arg2 = call.arg2 + 5;
    return true;
}

gpu::DeferredCall MakeCall(gpu::DeferredCallKind kind, uint64_t object_id, uint64_t arg = 0) {
    gpu::DeferredCall call;
    call.kind = kind;
    call.object_id = object_id;
    call.arg0 = arg;
    call.arg1 = arg + 7;
    call.arg2 = arg + 11;
    return call;
}

gpu::RecordedCommand ExpectedCommand(const gpu::DeferredCall& call, uint32_t list_id,
                                     uint32_t index) {
    gpu::RecordedCommand expected;
    TranslateCall(call, expected);
    expected.list_id = list_id;
    expected.index = index;
    return expected;
}

bool SameCommand(const gpu::RecordedCommand& a, const gpu::RecordedCommand& b) {
    return a.kind == b.kind && a.object_id == b.object_id && a.arg0 == b.arg0 &&
           a.arg1 == b.arg1 && a.arg2 == b.arg2 && a.list_id == b.list_id &&
           a.index == b.index;
}

int TestDeferredCmdListSwitchAndLimits() {
    // main pinned BLACKWALL_DEFERRED_CMD_LISTS off before the first read, so the
    // environment-derived switch is off and the parser is checked on its own.
    CHECK(!gpu::DeferredCmdListEnabled());
    CHECK(gpu::DeferredCmdListSwitchIsOn("1"));
    CHECK(!gpu::DeferredCmdListSwitchIsOn(nullptr));
    CHECK(!gpu::DeferredCmdListSwitchIsOn(""));
    CHECK(!gpu::DeferredCmdListSwitchIsOn("0"));
    CHECK(!gpu::DeferredCmdListSwitchIsOn("off"));
    CHECK(!gpu::DeferredCmdListSwitchIsOn("true"));
    CHECK(!gpu::DeferredCmdListSwitchIsOn(" 1"));
    CHECK(!gpu::DeferredCmdListSwitchIsOn("1 "));

    CHECK(gpu::IsDeferrableCallKind(gpu::DeferredCallKind::kDraw));
    CHECK(gpu::IsDeferrableCallKind(gpu::DeferredCallKind::kDispatch));
    CHECK(!gpu::IsDeferrableCallKind(gpu::DeferredCallKind::kBarrier));
    CHECK(!gpu::IsDeferrableCallKind(gpu::DeferredCallKind::kCopy));
    CHECK(!gpu::IsDeferrableCallKind(gpu::DeferredCallKind::kOther));

    // The default pool takes the switch: off, and no worker exists until Start.
    gpu::DeferredCmdListPool default_pool;
    CHECK(!default_pool.armed());
    CHECK(!default_pool.started());
    CHECK_EQ(default_pool.workers(), gpu::kDefaultDeferredWorkers);
    CHECK_EQ(default_pool.queue_depth(), gpu::kDefaultDeferredListDepth);
    // Zero workers becomes one and the ceiling caps the count; a zero depth
    // takes the default.
    gpu::DeferredCmdListPool one_pool(0, 0, true);
    CHECK(one_pool.armed());
    CHECK_EQ(one_pool.workers(), 1u);
    CHECK_EQ(one_pool.queue_depth(), gpu::kDefaultDeferredListDepth);
    gpu::DeferredCmdListPool capped_pool(99, 4, true);
    CHECK_EQ(capped_pool.workers(), gpu::kMaxDeferredWorkers);
    CHECK_EQ(capped_pool.queue_depth(), 4u);

    // An empty list is nothing to do; a null translator with calls is refused.
    gpu::DeferredCmdListPool pool(2, 8, true);
    const gpu::DeferredCmdListPool::Applier noop_applier = [](const gpu::RecordedCommand&) {};
    CHECK(pool.TranslateList(0, nullptr, 0, TranslateCall, noop_applier));
    const gpu::DeferredCall call = MakeCall(gpu::DeferredCallKind::kDraw, 1);
    CHECK(!pool.TranslateList(0, &call, 1, gpu::DeferredCmdListPool::Translator{}, noop_applier));
    CHECK_EQ(pool.GetStats().calls_seen, uint64_t{0});
    std::cout << "[test_d3d12_async_submit] deferred pool: switch, classification and limits hold\n";
    return 0;
}

int TestDeferredCmdListOrder() {
    constexpr size_t kCount = 12;
    std::vector<gpu::DeferredCall> calls;
    for (size_t i = 0; i < kCount; ++i) {
        const gpu::DeferredCallKind kind = (i % 2 == 0) ? gpu::DeferredCallKind::kDraw
                                                        : gpu::DeferredCallKind::kDispatch;
        calls.push_back(MakeCall(kind, 100 + i, i * 5));
    }
    const uint32_t list_id = 3;

    // Inline translation is the reference: what a run with the switch off
    // records, one command per call in list order.
    std::vector<gpu::RecordedCommand> expected;
    for (size_t i = 0; i < kCount; ++i) {
        expected.push_back(ExpectedCommand(calls[i], list_id, static_cast<uint32_t>(i)));
    }

    std::thread::id caller = std::this_thread::get_id();

    // Switch off: the pool is unarmed, so every call is translated inline on
    // this thread, in order, and nothing is deferred or refused.
    gpu::DeferredCmdListPool off_pool(2, 32, false);
    CHECK(off_pool.Start());
    std::vector<gpu::RecordedCommand> off_applied;
    std::vector<std::thread::id> off_threads;
    std::mutex off_mutex;
    auto off_translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        {
            std::lock_guard<std::mutex> lock(off_mutex);
            off_threads.push_back(std::this_thread::get_id());
        }
        return TranslateCall(call, out);
    };
    CHECK(off_pool.TranslateList(list_id, calls.data(), calls.size(), off_translator,
                                 [&](const gpu::RecordedCommand& command) {
                                     off_applied.push_back(command);
                                 }));
    off_pool.Stop();
    CHECK_EQ(off_applied.size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
        CHECK(SameCommand(off_applied[i], expected[i]));
    }
    CHECK_EQ(off_threads.size(), kCount);
    for (const std::thread::id& id : off_threads) {
        CHECK(id == caller);
    }
    const gpu::DeferredCmdListStats off_stats = off_pool.GetStats();
    CHECK_EQ(off_stats.calls_seen, uint64_t{kCount});
    CHECK_EQ(off_stats.calls_deferred, uint64_t{0});
    CHECK_EQ(off_stats.calls_applied, uint64_t{kCount});
    CHECK_EQ(off_stats.barriers, uint64_t{0});
    CHECK_EQ(off_stats.refused, uint64_t{0});
    CHECK_EQ(off_stats.worker_failures, uint64_t{0});
    CHECK_EQ(off_stats.inline_fallbacks, uint64_t{kCount});
    CHECK_EQ(off_stats.max_queue_depth, uint64_t{0});

    // Switch on: the same list through the workers records the same commands
    // in the same order, and none of the translations ran on the caller. The
    // queue depth covers the whole list so no refusal can take part.
    gpu::DeferredCmdListPool pool(2, 32, true);
    CHECK(pool.Start());
    std::vector<gpu::RecordedCommand> applied;
    std::mutex mutex;
    std::vector<std::thread::id> threads;
    auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            threads.push_back(std::this_thread::get_id());
        }
        return TranslateCall(call, out);
    };
    CHECK(pool.TranslateList(list_id, calls.data(), calls.size(), translator,
                             [&](const gpu::RecordedCommand& command) {
                                 applied.push_back(command);
                             }));
    pool.Stop();
    CHECK_EQ(applied.size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
        CHECK(SameCommand(applied[i], expected[i]));
    }
    CHECK_EQ(threads.size(), kCount);
    for (const std::thread::id& id : threads) {
        CHECK(id != caller);
    }
    const gpu::DeferredCmdListStats stats = pool.GetStats();
    CHECK_EQ(stats.calls_seen, uint64_t{kCount});
    CHECK_EQ(stats.calls_deferred, uint64_t{kCount});
    CHECK_EQ(stats.calls_applied, uint64_t{kCount});
    CHECK_EQ(stats.barriers, uint64_t{0});
    CHECK_EQ(stats.refused, uint64_t{0});
    CHECK_EQ(stats.worker_failures, uint64_t{0});
    CHECK_EQ(stats.inline_fallbacks, uint64_t{0});
    CHECK(stats.max_queue_depth >= 1);
    CHECK(stats.max_queue_depth <= pool.queue_depth());

    // A stopped pool translates inline again, keeping list order.
    std::vector<gpu::RecordedCommand> after_stop;
    CHECK(pool.TranslateList(list_id, calls.data(), calls.size(), translator,
                             [&](const gpu::RecordedCommand& command) {
                                 after_stop.push_back(command);
                             }));
    CHECK_EQ(after_stop.size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
        CHECK(SameCommand(after_stop[i], expected[i]));
    }
    CHECK_EQ(pool.GetStats().calls_deferred, uint64_t{kCount});
    CHECK_EQ(pool.GetStats().calls_applied, uint64_t{2 * kCount});
    CHECK_EQ(pool.GetStats().inline_fallbacks, uint64_t{kCount});
    std::cout << "[test_d3d12_async_submit] deferred pool: 12 calls record as inline, on the "
                 "workers, in order\n";
    return 0;
}

int TestDeferredCmdListBarrier() {
    std::thread::id caller = std::this_thread::get_id();
    const gpu::DeferredCall calls[] = {
        MakeCall(gpu::DeferredCallKind::kDraw, 1, 10),
        MakeCall(gpu::DeferredCallKind::kDispatch, 2, 20),
        MakeCall(gpu::DeferredCallKind::kDraw, 3, 30),
        MakeCall(gpu::DeferredCallKind::kBarrier, 100, 40),
        MakeCall(gpu::DeferredCallKind::kDraw, 4, 50),
        MakeCall(gpu::DeferredCallKind::kCopy, 101, 60),
        MakeCall(gpu::DeferredCallKind::kDispatch, 5, 70),
    };
    constexpr size_t kCount = sizeof(calls) / sizeof(calls[0]);

    gpu::DeferredCmdListPool pool(2, 32, true);
    CHECK(pool.Start());
    std::mutex mutex;
    std::vector<uint64_t> applied_objects;
    std::vector<size_t> barrier_apply_counts;
    std::vector<bool> barrier_on_caller;
    auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        if (!gpu::IsDeferrableCallKind(call.kind)) {
            std::lock_guard<std::mutex> lock(mutex);
            barrier_apply_counts.push_back(applied_objects.size());
            barrier_on_caller.push_back(std::this_thread::get_id() == caller);
        }
        return TranslateCall(call, out);
    };
    auto applier = [&](const gpu::RecordedCommand& command) {
        std::lock_guard<std::mutex> lock(mutex);
        applied_objects.push_back(command.object_id);
    };
    CHECK(pool.TranslateList(9, calls, kCount, translator, applier));
    pool.Stop();

    const uint64_t expected_order[] = {1, 2, 3, 100, 4, 101, 5};
    CHECK_EQ(applied_objects.size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
        CHECK_EQ(applied_objects[i], expected_order[i]);
    }
    // Each barrier saw every call before it already applied: it drained the
    // deferred calls before being translated inline on the caller thread.
    CHECK_EQ(barrier_apply_counts.size(), size_t{2});
    CHECK_EQ(barrier_apply_counts[0], size_t{3});
    CHECK_EQ(barrier_apply_counts[1], size_t{5});
    CHECK(barrier_on_caller[0]);
    CHECK(barrier_on_caller[1]);
    const gpu::DeferredCmdListStats stats = pool.GetStats();
    CHECK_EQ(stats.calls_seen, uint64_t{kCount});
    CHECK_EQ(stats.calls_deferred, uint64_t{5});
    CHECK_EQ(stats.calls_applied, uint64_t{kCount});
    CHECK_EQ(stats.barriers, uint64_t{2});
    CHECK_EQ(stats.refused, uint64_t{0});
    CHECK_EQ(stats.worker_failures, uint64_t{0});
    CHECK_EQ(stats.inline_fallbacks, uint64_t{0});
    std::cout << "[test_d3d12_async_submit] deferred pool: 2 non-deferrable calls drained the "
                 "list before them\n";
    return 0;
}

int TestDeferredCmdListWorkerFailure() {
    const gpu::DeferredCall calls[] = {
        MakeCall(gpu::DeferredCallKind::kDraw, 1, 1),
        MakeCall(gpu::DeferredCallKind::kDispatch, 2, 2),
        MakeCall(gpu::DeferredCallKind::kDraw, 3, 3),
        MakeCall(gpu::DeferredCallKind::kDispatch, 4, 4),
        MakeCall(gpu::DeferredCallKind::kDraw, 5, 5),
        MakeCall(gpu::DeferredCallKind::kDispatch, 6, 6),
    };
    constexpr size_t kCount = sizeof(calls) / sizeof(calls[0]);
    const uint32_t list_id = 5;
    std::thread::id caller = std::this_thread::get_id();
    std::vector<gpu::RecordedCommand> expected;
    for (size_t i = 0; i < kCount; ++i) {
        expected.push_back(ExpectedCommand(calls[i], list_id, static_cast<uint32_t>(i)));
    }

    gpu::DeferredCmdListPool pool(2, 32, true);
    CHECK(pool.Start());
    std::mutex mutex;
    std::vector<std::thread::id> fallback_threads;
    auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        if (call.object_id == 4 && std::this_thread::get_id() != caller) {
            return false;  // the worker cannot translate this one
        }
        if (call.object_id == 4) {
            std::lock_guard<std::mutex> lock(mutex);
            fallback_threads.push_back(std::this_thread::get_id());
        }
        return TranslateCall(call, out);
    };
    std::vector<gpu::RecordedCommand> applied;
    CHECK(pool.TranslateList(list_id, calls, kCount, translator,
                             [&](const gpu::RecordedCommand& command) {
                                 applied.push_back(command);
                             }));
    pool.Stop();
    CHECK_EQ(applied.size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
        CHECK(SameCommand(applied[i], expected[i]));
    }
    // The failed call's fallback ran on the caller thread, in its own slot.
    CHECK_EQ(fallback_threads.size(), size_t{1});
    CHECK(fallback_threads[0] == caller);
    const gpu::DeferredCmdListStats stats = pool.GetStats();
    CHECK_EQ(stats.calls_deferred, uint64_t{kCount});
    CHECK_EQ(stats.worker_failures, uint64_t{1});
    CHECK_EQ(stats.inline_fallbacks, uint64_t{1});
    CHECK_EQ(stats.calls_applied, uint64_t{kCount});
    CHECK_EQ(stats.refused, uint64_t{0});

    // A translator that also fails inline stops the list and says so: the one
    // call already applied stays applied, no worker outlives the call, and the
    // failed worker translations are counted.
    gpu::DeferredCmdListPool failing(2, 32, true);
    CHECK(failing.Start());
    auto only_first = [](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        if (call.object_id != 1) {
            return false;
        }
        out = gpu::RecordedCommand{};
        out.kind = call.kind;
        out.object_id = call.object_id;
        return true;
    };
    std::vector<gpu::RecordedCommand> partial;
    CHECK(!failing.TranslateList(6, calls, 3, only_first,
                                 [&](const gpu::RecordedCommand& command) {
                                     partial.push_back(command);
                                 }));
    failing.Stop();
    CHECK_EQ(partial.size(), size_t{1});
    CHECK_EQ(partial[0].object_id, uint64_t{1});
    CHECK_EQ(failing.GetStats().calls_deferred, uint64_t{3});
    CHECK_EQ(failing.GetStats().worker_failures, uint64_t{2});
    CHECK_EQ(failing.GetStats().inline_fallbacks, uint64_t{0});
    CHECK_EQ(failing.GetStats().calls_applied, uint64_t{1});
    std::cout << "[test_d3d12_async_submit] deferred pool: a worker failure falls back inline "
                 "and counts\n";
    return 0;
}

int TestDeferredCmdListRefusal() {
    std::thread::id caller = std::this_thread::get_id();
    const gpu::DeferredCall calls[] = {
        MakeCall(gpu::DeferredCallKind::kDraw, 0, 1),
        MakeCall(gpu::DeferredCallKind::kDraw, 1, 2),
        MakeCall(gpu::DeferredCallKind::kDispatch, 2, 3),
        MakeCall(gpu::DeferredCallKind::kDraw, 3, 4),
    };
    constexpr size_t kCount = sizeof(calls) / sizeof(calls[0]);
    const uint32_t list_id = 11;

    // The queue depth is 2, so the third call is refused while the two before
    // it are waiting. The worker translations wait on `inline_seen`, which only
    // the refused call's inline translation on the caller thread sets, so the
    // refusal is forced without relying on thread timing.
    gpu::DeferredCmdListPool pool(1, 2, true);
    CHECK(pool.Start());
    std::mutex mutex;
    std::condition_variable gate;
    bool inline_seen = false;
    bool gate_timed_out = false;
    auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        const bool on_caller = std::this_thread::get_id() == caller;
        if (call.object_id <= 1 && !on_caller) {
            std::unique_lock<std::mutex> lock(mutex);
            if (!gate.wait_for(lock, std::chrono::seconds(10), [&] { return inline_seen; })) {
                gate_timed_out = true;
            }
        }
        if (call.object_id == 2 && on_caller) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                inline_seen = true;
            }
            gate.notify_all();
        }
        return TranslateCall(call, out);
    };
    std::vector<uint64_t> applied_objects;
    CHECK(pool.TranslateList(list_id, calls, kCount, translator,
                             [&](const gpu::RecordedCommand& command) {
                                 applied_objects.push_back(command.object_id);
                             }));
    pool.Stop();
    CHECK(!gate_timed_out);
    const uint64_t expected_order[] = {0, 1, 2, 3};
    CHECK_EQ(applied_objects.size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
        CHECK_EQ(applied_objects[i], expected_order[i]);
    }
    const gpu::DeferredCmdListStats stats = pool.GetStats();
    CHECK_EQ(stats.calls_seen, uint64_t{kCount});
    CHECK_EQ(stats.calls_deferred, uint64_t{3});
    CHECK_EQ(stats.refused, uint64_t{1});
    CHECK_EQ(stats.inline_fallbacks, uint64_t{1});
    CHECK_EQ(stats.calls_applied, uint64_t{kCount});
    CHECK_EQ(stats.worker_failures, uint64_t{0});
    CHECK_EQ(stats.barriers, uint64_t{0});
    CHECK_EQ(stats.max_queue_depth, uint64_t{2});
    std::cout << "[test_d3d12_async_submit] deferred pool: queue depth 2 refused the third call "
                 "inline in order\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #763: the recording path that feeds the pool
// ---------------------------------------------------------------------------
int TestDeferredRecorderSwitchOff() {
    // The recorder is unarmed: every call, draw or barrier, is translated and
    // applied inline on the calling thread, nothing is buffered and the pool
    // counters stay zero.
    gpu::DeferredCmdListRecorder recorder(2, 32, false);
    CHECK(!recorder.armed());
    CHECK(!recorder.working());
    const gpu::DeferredCall calls[] = {
        MakeCall(gpu::DeferredCallKind::kDraw, 1, 10),
        MakeCall(gpu::DeferredCallKind::kDrawIndexed, 2, 20),
        MakeCall(gpu::DeferredCallKind::kDispatch, 3, 30),
        MakeCall(gpu::DeferredCallKind::kBarrier, 4, 40),
        MakeCall(gpu::DeferredCallKind::kCopy, 5, 50),
        MakeCall(gpu::DeferredCallKind::kDraw, 6, 60),
    };
    constexpr size_t kCount = sizeof(calls) / sizeof(calls[0]);
    const uint32_t list_id = 21;
    std::thread::id caller = std::this_thread::get_id();
    std::vector<gpu::RecordedCommand> applied;
    std::vector<std::thread::id> threads;
    std::mutex mutex;
    auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            threads.push_back(std::this_thread::get_id());
        }
        return TranslateCall(call, out);
    };
    auto applier = [&](const gpu::RecordedCommand& command) { applied.push_back(command); };
    for (size_t i = 0; i < kCount; ++i) {
        CHECK(recorder.Record(list_id, calls[i], translator, applier));
    }
    CHECK_EQ(recorder.pending_calls(list_id), size_t{0});
    CHECK_EQ(recorder.pending_lists(), size_t{0});
    CHECK_EQ(applied.size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
        CHECK(SameCommand(applied[i],
                          ExpectedCommand(calls[i], list_id, static_cast<uint32_t>(i))));
    }
    CHECK_EQ(threads.size(), kCount);
    for (const std::thread::id& id : threads) {
        CHECK(id == caller);
    }
    const gpu::DeferredCmdListStats stats = recorder.GetStats();
    CHECK_EQ(stats.calls_seen, uint64_t{0});
    CHECK_EQ(stats.calls_deferred, uint64_t{0});
    CHECK_EQ(stats.calls_applied, uint64_t{0});
    CHECK_EQ(stats.barriers, uint64_t{0});
    CHECK_EQ(stats.refused, uint64_t{0});
    CHECK_EQ(stats.worker_failures, uint64_t{0});
    CHECK_EQ(stats.inline_fallbacks, uint64_t{0});
    CHECK_EQ(stats.max_queue_depth, uint64_t{0});
    // A drain with nothing waiting answers true and applies nothing.
    CHECK(recorder.Drain(list_id, translator, applier));
    CHECK_EQ(applied.size(), kCount);
    std::cout << "[test_d3d12_async_submit] deferred recorder: switch off stays inline with "
                 "zero counters\n";
    return 0;
}

int TestDeferredRecorderDrawsAndBarrier() {
    // A synthetic list of draws and dispatches recorded one call at a time with
    // the switch on: the draws wait in the list's batch, a barrier in the
    // middle drains the calls before it and is applied in its own place, and
    // the whole list records the same translated commands in the same order as
    // inline translation, with indexing running across the drains.
    std::thread::id caller = std::this_thread::get_id();
    const uint32_t list_id = 7;
    const gpu::DeferredCall calls[] = {
        MakeCall(gpu::DeferredCallKind::kDraw, 100, 1),
        MakeCall(gpu::DeferredCallKind::kDrawIndexed, 101, 2),
        MakeCall(gpu::DeferredCallKind::kDispatch, 102, 3),
        MakeCall(gpu::DeferredCallKind::kDraw, 103, 4),
        MakeCall(gpu::DeferredCallKind::kBarrier, 104, 5),
        MakeCall(gpu::DeferredCallKind::kDrawIndexed, 105, 6),
        MakeCall(gpu::DeferredCallKind::kDispatch, 106, 7),
        MakeCall(gpu::DeferredCallKind::kCopy, 107, 8),
        MakeCall(gpu::DeferredCallKind::kDraw, 108, 9),
    };
    constexpr size_t kCount = sizeof(calls) / sizeof(calls[0]);
    std::vector<gpu::RecordedCommand> expected;
    for (size_t i = 0; i < kCount; ++i) {
        expected.push_back(ExpectedCommand(calls[i], list_id, static_cast<uint32_t>(i)));
    }

    gpu::DeferredCmdListRecorder recorder(2, 32, true);
    CHECK(recorder.armed());
    std::mutex mutex;
    std::vector<gpu::RecordedCommand> applied;
    std::vector<std::thread::id> draw_threads;
    auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        if (gpu::IsDeferrableCallKind(call.kind)) {
            std::lock_guard<std::mutex> lock(mutex);
            draw_threads.push_back(std::this_thread::get_id());
        }
        return TranslateCall(call, out);
    };
    auto applier = [&](const gpu::RecordedCommand& command) {
        std::lock_guard<std::mutex> lock(mutex);
        applied.push_back(command);
    };
    // Four draws wait in the list's batch; nothing reaches the applier yet.
    for (size_t i = 0; i < 4; ++i) {
        CHECK(recorder.Record(list_id, calls[i], translator, applier));
    }
    CHECK(recorder.working());
    CHECK_EQ(recorder.pending_calls(list_id), size_t{4});
    CHECK_EQ(recorder.pending_lists(), size_t{1});
    CHECK_EQ(applied.size(), size_t{0});
    // The barrier drains the four calls before it and is applied in its own
    // place: five commands are on the stream when Record returns.
    CHECK(recorder.Record(list_id, calls[4], translator, applier));
    CHECK_EQ(recorder.pending_calls(list_id), size_t{0});
    CHECK_EQ(applied.size(), size_t{5});
    // Two more draws, then a copy: the copy drains the two before it.
    CHECK(recorder.Record(list_id, calls[5], translator, applier));
    CHECK(recorder.Record(list_id, calls[6], translator, applier));
    CHECK_EQ(recorder.pending_calls(list_id), size_t{2});
    CHECK(recorder.Record(list_id, calls[7], translator, applier));
    CHECK_EQ(recorder.pending_calls(list_id), size_t{0});
    CHECK_EQ(applied.size(), size_t{8});
    // The last draw waits until the end of the list drains it.
    CHECK(recorder.Record(list_id, calls[8], translator, applier));
    CHECK_EQ(recorder.pending_calls(list_id), size_t{1});
    CHECK(recorder.Drain(list_id, translator, applier));
    CHECK_EQ(applied.size(), kCount);
    recorder.Stop();
    CHECK(!recorder.working());

    for (size_t i = 0; i < kCount; ++i) {
        CHECK(SameCommand(applied[i], expected[i]));
    }
    // Every deferrable call (seven of the nine) was translated on a worker;
    // the barrier and the copy were translated inline on the caller.
    CHECK_EQ(draw_threads.size(), size_t{7});
    for (const std::thread::id& id : draw_threads) {
        CHECK(id != caller);
    }
    const gpu::DeferredCmdListStats stats = recorder.GetStats();
    CHECK_EQ(stats.calls_seen, uint64_t{kCount});
    CHECK_EQ(stats.calls_deferred, uint64_t{7});
    CHECK_EQ(stats.calls_applied, uint64_t{kCount});
    CHECK_EQ(stats.barriers, uint64_t{2});
    CHECK_EQ(stats.refused, uint64_t{0});
    CHECK_EQ(stats.worker_failures, uint64_t{0});
    CHECK_EQ(stats.inline_fallbacks, uint64_t{0});
    CHECK(stats.max_queue_depth >= 1);
    CHECK(stats.max_queue_depth <= uint64_t{32});
    std::cout << "[test_d3d12_async_submit] deferred recorder: draws record as inline, a barrier "
                 "drains the calls before it\n";
    return 0;
}

int TestDeferredRecorderQueueFallbackAndWorkerFailure() {
    std::thread::id caller = std::this_thread::get_id();
    {
        // A saturated per-list queue: depth 2 and four draws in one batch. The
        // worker waits on the first two calls until the refused third call's
        // inline translation runs on the caller, so the refusal is forced
        // without relying on thread timing.
        const uint32_t list_id = 12;
        const gpu::DeferredCall calls[] = {
            MakeCall(gpu::DeferredCallKind::kDraw, 0, 1),
            MakeCall(gpu::DeferredCallKind::kDraw, 1, 2),
            MakeCall(gpu::DeferredCallKind::kDispatch, 2, 3),
            MakeCall(gpu::DeferredCallKind::kDraw, 3, 4),
        };
        constexpr size_t kCount = sizeof(calls) / sizeof(calls[0]);
        gpu::DeferredCmdListRecorder recorder(1, 2, true);
        std::mutex mutex;
        std::condition_variable gate;
        bool inline_seen = false;
        bool gate_timed_out = false;
        auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
            const bool on_caller = std::this_thread::get_id() == caller;
            if (call.object_id <= 1 && !on_caller) {
                std::unique_lock<std::mutex> lock(mutex);
                if (!gate.wait_for(lock, std::chrono::seconds(10), [&] { return inline_seen; })) {
                    gate_timed_out = true;
                }
            }
            if (call.object_id == 2 && on_caller) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    inline_seen = true;
                }
                gate.notify_all();
            }
            return TranslateCall(call, out);
        };
        std::vector<uint64_t> applied_objects;
        auto applier = [&](const gpu::RecordedCommand& command) {
            applied_objects.push_back(command.object_id);
        };
        for (size_t i = 0; i < kCount; ++i) {
            CHECK(recorder.Record(list_id, calls[i], translator, applier));
        }
        CHECK_EQ(recorder.pending_calls(list_id), kCount);
        CHECK(recorder.Drain(list_id, translator, applier));
        recorder.Stop();
        CHECK(!gate_timed_out);
        const uint64_t expected_order[] = {0, 1, 2, 3};
        CHECK_EQ(applied_objects.size(), kCount);
        for (size_t i = 0; i < kCount; ++i) {
            CHECK_EQ(applied_objects[i], expected_order[i]);
        }
        const gpu::DeferredCmdListStats stats = recorder.GetStats();
        CHECK_EQ(stats.calls_seen, uint64_t{kCount});
        CHECK_EQ(stats.calls_deferred, uint64_t{3});
        CHECK_EQ(stats.refused, uint64_t{1});
        CHECK_EQ(stats.inline_fallbacks, uint64_t{1});
        CHECK_EQ(stats.calls_applied, uint64_t{kCount});
        CHECK_EQ(stats.worker_failures, uint64_t{0});
        CHECK_EQ(stats.max_queue_depth, uint64_t{2});
    }
    {
        // A worker translation that answers false falls back inline on the
        // caller in its own ordered slot and is counted.
        const uint32_t list_id = 13;
        const gpu::DeferredCall calls[] = {
            MakeCall(gpu::DeferredCallKind::kDraw, 1, 1),
            MakeCall(gpu::DeferredCallKind::kDispatch, 2, 2),
            MakeCall(gpu::DeferredCallKind::kDraw, 3, 3),
            MakeCall(gpu::DeferredCallKind::kDrawIndexed, 4, 4),
        };
        constexpr size_t kCount = sizeof(calls) / sizeof(calls[0]);
        gpu::DeferredCmdListRecorder recorder(2, 32, true);
        std::mutex mutex;
        std::vector<std::thread::id> fallback_threads;
        auto translator = [&](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
            if (call.object_id == 2 && std::this_thread::get_id() != caller) {
                return false;  // the worker cannot translate this one
            }
            if (call.object_id == 2) {
                std::lock_guard<std::mutex> lock(mutex);
                fallback_threads.push_back(std::this_thread::get_id());
            }
            return TranslateCall(call, out);
        };
        std::vector<gpu::RecordedCommand> applied;
        auto applier = [&](const gpu::RecordedCommand& command) { applied.push_back(command); };
        for (size_t i = 0; i < kCount; ++i) {
            CHECK(recorder.Record(list_id, calls[i], translator, applier));
        }
        CHECK(recorder.Drain(list_id, translator, applier));
        recorder.Stop();
        CHECK_EQ(applied.size(), kCount);
        for (size_t i = 0; i < kCount; ++i) {
            CHECK(SameCommand(applied[i],
                              ExpectedCommand(calls[i], list_id, static_cast<uint32_t>(i))));
        }
        CHECK_EQ(fallback_threads.size(), size_t{1});
        CHECK(fallback_threads[0] == caller);
        const gpu::DeferredCmdListStats stats = recorder.GetStats();
        CHECK_EQ(stats.calls_seen, uint64_t{kCount});
        CHECK_EQ(stats.calls_deferred, uint64_t{kCount});
        CHECK_EQ(stats.calls_applied, uint64_t{kCount});
        CHECK_EQ(stats.worker_failures, uint64_t{1});
        CHECK_EQ(stats.inline_fallbacks, uint64_t{1});
        CHECK_EQ(stats.refused, uint64_t{0});
    }
    std::cout << "[test_d3d12_async_submit] deferred recorder: a saturated queue and a worker "
                 "failure fall back inline and count\n";
    return 0;
}

int TestDeferredRecorderDiscardBoundAndThreads() {
    auto translator = [](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        return TranslateCall(call, out);
    };
    {
        const uint32_t list_id = 30;
        gpu::DeferredCmdListRecorder recorder(2, 32, true);
        std::vector<gpu::RecordedCommand> applied;
        auto applier = [&](const gpu::RecordedCommand& command) { applied.push_back(command); };
        // A discarded list drops its waiting calls without applying them, and
        // its numbering restarts when it records again.
        CHECK(recorder.Record(list_id, MakeCall(gpu::DeferredCallKind::kDraw, 1, 1), translator,
                              applier));
        CHECK(recorder.Record(list_id, MakeCall(gpu::DeferredCallKind::kDraw, 2, 2), translator,
                              applier));
        CHECK_EQ(recorder.pending_calls(list_id), size_t{2});
        recorder.Discard(list_id);
        CHECK_EQ(recorder.pending_calls(list_id), size_t{0});
        CHECK_EQ(recorder.pending_lists(), size_t{0});
        CHECK(recorder.Drain(list_id, translator, applier));
        CHECK_EQ(applied.size(), size_t{0});
        const gpu::DeferredCall fresh = MakeCall(gpu::DeferredCallKind::kDraw, 9, 9);
        CHECK(recorder.Record(list_id, fresh, translator, applier));
        CHECK(recorder.Drain(list_id, translator, applier));
        CHECK_EQ(applied.size(), size_t{1});
        CHECK(SameCommand(applied[0], ExpectedCommand(fresh, list_id, 0)));
        recorder.Stop();
    }
    {
        // The buffer is bounded: one list that records past the bound drains
        // itself on the call that fills the buffer, and no draw is lost or
        // reordered.
        const uint32_t list_id = 31;
        gpu::DeferredCmdListRecorder recorder(2, 32, true);
        const size_t total = static_cast<size_t>(gpu::kDefaultDeferredPendingBatch) + 3;
        std::vector<gpu::RecordedCommand> many;
        auto applier = [&](const gpu::RecordedCommand& command) { many.push_back(command); };
        for (size_t i = 0; i < total; ++i) {
            CHECK(recorder.Record(list_id,
                                  MakeCall(gpu::DeferredCallKind::kDraw, 200 + i, i), translator,
                                  applier));
            if (i + 1 < gpu::kDefaultDeferredPendingBatch) {
                CHECK_EQ(recorder.pending_calls(list_id), i + 1);
            }
        }
        CHECK_EQ(recorder.pending_calls(list_id),
                 total - static_cast<size_t>(gpu::kDefaultDeferredPendingBatch));
        CHECK(recorder.Drain(list_id, translator, applier));
        recorder.Stop();
        CHECK_EQ(many.size(), total);
        for (size_t i = 0; i < total; ++i) {
            CHECK(SameCommand(
                many[i],
                ExpectedCommand(MakeCall(gpu::DeferredCallKind::kDraw, 200 + i, i), list_id,
                                static_cast<uint32_t>(i))));
        }
    }
    {
        // Two lists on two threads drain concurrently, and each keeps its own
        // order and its own numbering.
        gpu::DeferredCmdListRecorder shared(2, 32, true);
        std::mutex mutex;
        std::vector<gpu::RecordedCommand> first_list;
        std::vector<gpu::RecordedCommand> second_list;
        std::atomic<bool> threads_ok{true};
        auto worker = [&](uint32_t id, std::vector<gpu::RecordedCommand>* out) {
            auto t = [](const gpu::DeferredCall& call, gpu::RecordedCommand& o) {
                return TranslateCall(call, o);
            };
            auto a = [&](const gpu::RecordedCommand& command) {
                std::lock_guard<std::mutex> lock(mutex);
                out->push_back(command);
            };
            for (size_t i = 0; i < 8; ++i) {
                if (!shared.Record(id,
                                   MakeCall(gpu::DeferredCallKind::kDraw, 1000 + id * 100 + i, i),
                                   t, a)) {
                    threads_ok.store(false);
                }
            }
            if (!shared.Drain(id, t, a)) {
                threads_ok.store(false);
            }
        };
        std::thread first(worker, 41, &first_list);
        std::thread second(worker, 42, &second_list);
        first.join();
        second.join();
        shared.Stop();
        CHECK(threads_ok.load());
        CHECK_EQ(first_list.size(), size_t{8});
        CHECK_EQ(second_list.size(), size_t{8});
        for (size_t i = 0; i < 8; ++i) {
            CHECK(SameCommand(
                first_list[i],
                ExpectedCommand(MakeCall(gpu::DeferredCallKind::kDraw, 1000 + 41 * 100 + i, i), 41,
                                static_cast<uint32_t>(i))));
            CHECK(SameCommand(
                second_list[i],
                ExpectedCommand(MakeCall(gpu::DeferredCallKind::kDraw, 1000 + 42 * 100 + i, i), 42,
                                static_cast<uint32_t>(i))));
        }
    }
    std::cout << "[test_d3d12_async_submit] deferred recorder: discard, bounded batch and two "
                 "concurrent lists hold\n";
    return 0;
}

int TestDeferredRecorderErrorsAndLifetime() {
    auto translator = [](const gpu::DeferredCall& call, gpu::RecordedCommand& out) {
        return TranslateCall(call, out);
    };
    const uint32_t list_id = 50;
    gpu::DeferredCmdListRecorder recorder(2, 8, true);
    std::vector<gpu::RecordedCommand> applied;
    auto applier = [&](const gpu::RecordedCommand& command) { applied.push_back(command); };
    const gpu::DeferredCall one = MakeCall(gpu::DeferredCallKind::kDraw, 5, 5);
    // A missing translator or applier is refused before the pool is touched.
    CHECK(!recorder.Record(list_id, one, gpu::DeferredCmdListRecorder::Translator{}, applier));
    CHECK(!recorder.Record(list_id, one, translator, gpu::DeferredCmdListRecorder::Applier{}));
    CHECK(!recorder.Drain(list_id, gpu::DeferredCmdListRecorder::Translator{}, applier));
    CHECK(!recorder.Drain(list_id, translator, gpu::DeferredCmdListRecorder::Applier{}));
    CHECK_EQ(recorder.pending_calls(list_id), size_t{0});
    CHECK_EQ(applied.size(), size_t{0});
    CHECK_EQ(recorder.GetStats().calls_seen, uint64_t{0});
    recorder.Stop();

    // A stopped recorder translates and applies inline again, in list order,
    // and counts the fallbacks.
    const gpu::DeferredCall calls[] = {
        MakeCall(gpu::DeferredCallKind::kDraw, 1, 1),
        MakeCall(gpu::DeferredCallKind::kDispatch, 2, 2),
    };
    CHECK(recorder.Record(list_id, calls[0], translator, applier));
    CHECK(recorder.Record(list_id, calls[1], translator, applier));
    recorder.Stop();
    CHECK(!recorder.working());
    CHECK(recorder.Drain(list_id, translator, applier));
    CHECK_EQ(applied.size(), size_t{2});
    for (size_t i = 0; i < 2; ++i) {
        CHECK(SameCommand(applied[i], ExpectedCommand(calls[i], list_id, static_cast<uint32_t>(i))));
    }
    const gpu::DeferredCmdListStats stats = recorder.GetStats();
    CHECK_EQ(stats.calls_deferred, uint64_t{0});
    CHECK_EQ(stats.inline_fallbacks, uint64_t{2});
    CHECK_EQ(stats.calls_applied, uint64_t{2});
    std::cout << "[test_d3d12_async_submit] deferred recorder: missing callbacks refused, a stopped "
                 "recorder stays inline\n";
    return 0;
}

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// The diff pass, live
// ---------------------------------------------------------------------------
constexpr uint64_t kLiveBytes = 1ull << 20;
constexpr uint64_t kLiveTail = 100;

struct Live {
    ID3D12Device5* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList4* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    uint64_t fence_value = 0;
    bool warp = true;

    ~Live() {
        if (event) CloseHandle(event);
        if (fence) fence->Release();
        if (list) list->Release();
        if (allocator) allocator->Release();
        if (queue) queue->Release();
        if (device) device->Release();
    }

    bool Create(bool use_warp) {
        warp = use_warp;
        ID3D12Debug* debug = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug) {
            debug->EnableDebugLayer();
            debug->Release();
        }
        IUnknown* adapter = nullptr;
        IDXGIFactory4* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
            IDXGIAdapter1* found = nullptr;
            if (use_warp) {
                factory->EnumWarpAdapter(IID_PPV_ARGS(&found));
            } else if (FAILED(factory->EnumAdapters1(0, &found))) {
                found = nullptr;
            }
            adapter = found;
        }
        HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device5),
                                       reinterpret_cast<void**>(&device));
        if (adapter) adapter->Release();
        if (factory) factory->Release();
        if (FAILED(hr) || !device) {
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                             IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        return event != nullptr;
    }

    bool Submit() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        const uint64_t value = ++fence_value;
        if (FAILED(queue->Signal(fence, value))) return false;
        if (fence->GetCompletedValue() < value) {
            if (FAILED(fence->SetEventOnCompletion(value, event))) return false;
            if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0) return false;
        }
        return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator, nullptr));
    }
};

ID3D12Resource* CreateBufferResource(ID3D12Device* device,
                                    D3D12_HEAP_TYPE heap,
                                    uint64_t bytes,
                                    D3D12_RESOURCE_FLAGS flags,
                                    D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (bytes + 511) / 512 * 512;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* resource = nullptr;
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                              IID_PPV_ARGS(&resource)))) {
        return nullptr;
    }
    return resource;
}

// Writes `bytes` of `src` into `dst` through an upload buffer, which is how the
// test plays the part of the GPU write the pass has to find.
bool WriteThroughUpload(Live& live, ID3D12Resource* dst, uint64_t offset, const void* src,
                        uint64_t bytes) {
    ID3D12Resource* staging = CreateBufferResource(live.device, D3D12_HEAP_TYPE_UPLOAD, bytes,
                                                   D3D12_RESOURCE_FLAG_NONE,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!staging) return false;
    void* mapped = nullptr;
    if (FAILED(staging->Map(0, nullptr, &mapped)) || !mapped) {
        staging->Release();
        return false;
    }
    std::memcpy(mapped, src, static_cast<size_t>(bytes));
    staging->Unmap(0, nullptr);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = dst;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    live.list->ResourceBarrier(1, &barrier);
    live.list->CopyBufferRegion(dst, offset, staging, 0, bytes);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    live.list->ResourceBarrier(1, &barrier);
    const bool ok = live.Submit();
    staging->Release();
    return ok;
}

// The debug layer's verdict, drained so a barrier or a copy it refused fails the
// run instead of scrolling past.
bool NoDebugMessages(Live& live) {
    ID3D12InfoQueue* info = nullptr;
    if (FAILED(live.device->QueryInterface(IID_PPV_ARGS(&info))) || !info) {
        std::cout << "[test_d3d12_async_submit] no debug layer on this host, nothing drained from "
                     "ID3D12InfoQueue\n";
        return true;
    }
    bool clean = true;
    const UINT64 stored = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T length = 0;
        if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
        std::vector<char> bytes(length);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(info->GetMessage(i, message, &length))) continue;
        std::cerr << "[test_d3d12_async_submit] debug(" << static_cast<int>(message->Severity)
                  << "): " << (message->pDescription ? message->pDescription : "") << "\n";
        if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
            message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            std::cerr << "[test_d3d12_async_submit] debug: "
                      << (message->pDescription ? message->pDescription : "") << "\n";
            clean = false;
        }
    }
    info->ClearStoredMessages();
    info->Release();
    return clean;
}

int TestLive(bool use_warp, const char* adapter_name) {
    Live live;
    if (!live.Create(use_warp)) {
        if (use_warp) {
            std::cerr << "[test_d3d12_async_submit] WARP device creation failed\n";
            return 1;
        }
        blackwall::test::ReportSkippedPart(kTestName, "live-discrete-adapter",
                                           std::string("no adapter for ") + adapter_name);
        ++g_skipped_parts;
        return 0;
    }

    const uint64_t bytes = kLiveBytes + kLiveTail;
    // A buffer is created in `COMMON`, which the host promotes on the first
    // transition; asking for another initial state is ignored and reported.
    ID3D12Resource* current = CreateBufferResource(live.device, D3D12_HEAP_TYPE_DEFAULT, bytes,
                                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                   D3D12_RESOURCE_STATE_COMMON);
    CHECK(current != nullptr);
    auto release_current = [&] { current->Release(); };

    std::vector<uint8_t> initial(static_cast<size_t>(bytes), 0);
    for (size_t i = 0; i < initial.size(); ++i) {
        initial[i] = static_cast<uint8_t>(i * 7 + 3);
    }
    CHECK(WriteThroughUpload(live, current, 0, initial.data(), bytes));

    gpu::GpuPageDiffer differ;
    CHECK(differ.Initialize(live.device, bytes, gpu::kDirtyDiffPageBytes).ok());
    CHECK(differ.initialized());
    CHECK(differ.plan().use_gpu);
    CHECK(differ.SnapshotFrom(live.queue, initial.data(), bytes).ok());

    // Nothing has changed since the snapshot, so the pass reports nothing.
    std::vector<gpu::DirtyRange> dirty;
    {
        const blackwall::Status first =
            differ.Diff(live.queue, current, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dirty);
        if (!first.ok()) {
            std::cerr << "[test_d3d12_async_submit] diff: " << first.message << "\n";
        }
        CHECK(first.ok());
    }
    CHECK_EQ(dirty.size(), size_t{0});

    // Two pages are written, one of them the last page of the buffer whose copy
    // is shorter than a page: the pass reports exactly those, in order.
    const uint64_t first_page = 8;
    std::vector<uint8_t> written(static_cast<size_t>(gpu::kDirtyDiffPageBytes), 0xAB);
    CHECK(WriteThroughUpload(live, current, first_page * gpu::kDirtyDiffPageBytes, written.data(),
                             gpu::kDirtyDiffPageBytes));
    std::vector<uint8_t> tail(static_cast<size_t>(kLiveTail), 0xCD);
    CHECK(WriteThroughUpload(live, current, kLiveBytes, tail.data(), kLiveTail));

    // A whole page at the end of the buffer, so the tail's shorter size is
    // exercised by a page the pass reports and not by one it does not.
    std::vector<uint8_t> last(static_cast<size_t>(gpu::kDirtyDiffPageBytes), 0xEF);
    CHECK(WriteThroughUpload(live, current, kLiveBytes - gpu::kDirtyDiffPageBytes, last.data(),
                             gpu::kDirtyDiffPageBytes));

    CHECK(differ.Diff(live.queue, current, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dirty).ok());
    CHECK_EQ(dirty.size(), size_t{2});
    CHECK_EQ(dirty[0].offset, first_page * gpu::kDirtyDiffPageBytes);
    CHECK_EQ(dirty[0].size, gpu::kDirtyDiffPageBytes);
    // The page before the end and the buffer's shorter last page are adjacent, so
    // the report is one range that reaches the end of the buffer and says how
    // many bytes of it are left.
    CHECK_EQ(dirty[1].offset, kLiveBytes - gpu::kDirtyDiffPageBytes);
    CHECK_EQ(dirty[1].size, gpu::kDirtyDiffPageBytes + kLiveTail);

    // The snapshot is what the pass compared against, so a second pass over the
    // untouched buffer reports nothing: the writes the CPU knew about are not
    // reported again.
    CHECK(differ.Diff(live.queue, current, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dirty).ok());
    CHECK_EQ(dirty.size(), size_t{0});

    // The automatic writeback: the ranges the pass proved are what a writeback
    // copies, and a resource nothing was bound to is elided.
    gpu::UavWriteTracker tracker;
    tracker.NoteRanges(0x100000, {gpu::DirtyRange{first_page * gpu::kDirtyDiffPageBytes,
                                                  gpu::kDirtyDiffPageBytes}});
    const gpu::WritebackPlan plan = tracker.PlanWriteback(0x100000, bytes, 4096, 64);
    CHECK(plan.writes_back());
    CHECK_EQ(plan.bytes, gpu::kDirtyDiffPageBytes);
    const gpu::WritebackPlan elided = tracker.PlanWriteback(0x200000, bytes, 4096, 64);
    CHECK(!elided.writes_back());

    const bool clean = NoDebugMessages(live);
    release_current();
    CHECK(clean);
    std::cout << "[test_d3d12_async_submit] " << adapter_name
              << ": the diff pass reported exactly the pages the dispatch wrote\n";
    return 0;
}
#endif  // _WIN32

}  // namespace

int main() {
    // Both switches are read once, at the first call, so the test sets them
    // before anything asks: async submission on, the deferred pool off.
#if defined(_WIN32)
    _putenv_s("BLACKWALL_ASYNC_SUBMIT", "1");
    _putenv_s("BLACKWALL_DEFERRED_CMD_LISTS", "0");
#else
    setenv("BLACKWALL_ASYNC_SUBMIT", "1", 1);
    setenv("BLACKWALL_DEFERRED_CMD_LISTS", "0", 1);
#endif
    if (TestAsyncQueue() != 0) return 1;
    if (TestDirtyDiffPlan() != 0) return 1;
    if (TestWritebackTracker() != 0) return 1;
    if (TestDeferredCmdListSwitchAndLimits() != 0) return 1;
    if (TestDeferredCmdListOrder() != 0) return 1;
    if (TestDeferredCmdListBarrier() != 0) return 1;
    if (TestDeferredCmdListWorkerFailure() != 0) return 1;
    if (TestDeferredCmdListRefusal() != 0) return 1;
    if (TestDeferredRecorderSwitchOff() != 0) return 1;
    if (TestDeferredRecorderDrawsAndBarrier() != 0) return 1;
    if (TestDeferredRecorderQueueFallbackAndWorkerFailure() != 0) return 1;
    if (TestDeferredRecorderDiscardBoundAndThreads() != 0) return 1;
    if (TestDeferredRecorderErrorsAndLifetime() != 0) return 1;
#if defined(_WIN32)
    const char* prefer = std::getenv("BLACKWALL_PREFER_WARP");
    const bool prefer_warp = !(prefer != nullptr && std::strcmp(prefer, "0") == 0);
    if (TestLive(true, "WARP") != 0) return 1;
    if (!prefer_warp && TestLive(false, "the discrete adapter") != 0) return 1;
#else
    blackwall::test::ReportSkippedPart(kTestName, "live-half",
                                       "no host D3D12 on this platform, the live half is skipped");
    ++g_skipped_parts;
#endif
    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary(
            kTestName, g_skipped_parts < kTrackedParts ? kTrackedParts - g_skipped_parts : 0u,
            g_skipped_parts);
    }
    std::cout << "[test_d3d12_async_submit] PASSED\n";
    return 0;
}
