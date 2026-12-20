// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Deferred command-list translation pool (issue #648).
//
// A title records a command list as a stream of calls: draws, dispatches,
// barriers, copies and the rest. Some calls only read guest state and build no
// immediate driver object - draw and dispatch translation by object identity is
// the bulk of them - so their translation can run on a worker thread instead of
// on the thread that records the frame. This pool is that worker set.
//
// The rules it keeps:
//   - Classification: a call is deferrable when its kind only reads guest state
//     (a draw or a dispatch). Every other kind is opaque to the pool and acts
//     as a barrier.
//   - Per-list order: deferred calls are queued per list and applied to the
//     recording stream in the order the list recorded them, whatever order the
//     workers finish in. Nothing after a barrier is deferred past it: a
//     non-deferrable call drains the list before it is translated inline.
//   - Bounded queue per list: once a list has its queue depth of calls waiting,
//     the pool refuses the next deferrable call, translates it inline on the
//     calling thread and counts the refusal.
//   - Worker failure: a translator that answers false on a worker counts as a
//     worker failure; the call is translated inline on the calling thread in
//     its own ordered slot when its turn comes, and counted as a fallback.
//   - Off by default: the path is behind `BLACKWALL_DEFERRED_CMD_LISTS` (exact
//     `1`, read once per process). With the switch off the pool is not armed:
//     every call is translated inline on the calling thread in list order and
//     no worker is handed anything, which is what a run without the switch did.
//
// The existing asynchronous submission queue (`async_submit.h`) is untouched:
// this pool translates the calls inside one list, and the submission path keeps
// its own queue.
//
// The recording path that feeds it (issue #763) is `DeferredCmdListRecorder`,
// declared at the bottom of this header: a command list records one call at a
// time, the recorder buffers a list's deferrable calls and runs a batch through
// the pool at a barrier, a copy or the end of the list.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace blackwall::gpu {

// Whether a run asked for the deferred command-list pool. The environment
// variable is read once: a run that turns it on does so for its whole life.
bool DeferredCmdListEnabled();

// The switch parser: exact "1" arms the pool, everything else (including a null
// or empty value) leaves it off. Exposed so a caller or a test can check the
// spelling without touching the process environment.
bool DeferredCmdListSwitchIsOn(const char* value);

// A small worker set: two workers by default, never fewer than one and never
// more than six. The reference family's worker range is the upper bound; no
// throughput figure is claimed for any count.
inline constexpr uint32_t kDefaultDeferredWorkers = 2;
inline constexpr uint32_t kMaxDeferredWorkers = 6;

// The most deferrable calls one list may have waiting before the pool refuses
// the next one and translates it inline.
inline constexpr uint32_t kDefaultDeferredListDepth = 16;

// What kind of call the list recorded. Draw and dispatch only read guest state
// and build no immediate driver object, so they are the deferrable kinds; the
// rest are barriers to the pool. An indexed draw is a draw of its own kind so
// the applier knows which host call the command stands for.
enum class DeferredCallKind : uint8_t {
    kDraw = 0,
    kDispatch = 1,
    kBarrier = 2,
    kCopy = 3,
    kOther = 4,
    kDrawIndexed = 5,
};

// True when a call of this kind may be translated on a worker: the two draw
// forms (kDraw and kDrawIndexed) and the dispatch.
bool IsDeferrableCallKind(DeferredCallKind kind);

// One recorded command-list call, before translation. `object_id` is the object
// identity the call translates against (the pipeline state a draw or dispatch
// names, for instance); the two arguments are carried through untranslated.
struct DeferredCall {
    DeferredCallKind kind = DeferredCallKind::kOther;
    uint64_t object_id = 0;
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
    uint64_t arg2 = 0;
};

// One translated command as the recording stream receives it. `list_id` and
// `index` are filled in by the pool, so a recorded command always names the
// list and the position inside it that produced it.
struct RecordedCommand {
    DeferredCallKind kind = DeferredCallKind::kOther;
    uint64_t object_id = 0;
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
    uint64_t arg2 = 0;
    uint32_t list_id = 0;
    uint32_t index = 0;
};

// What one pool did, for a statistics call or a test.
struct DeferredCmdListStats {
    // Calls handed to TranslateList.
    uint64_t calls_seen = 0;
    // Deferrable calls handed to a worker thread.
    uint64_t calls_deferred = 0;
    // Commands applied to the recording stream, in list order.
    uint64_t calls_applied = 0;
    // Non-deferrable calls; each drains the list before it is translated.
    uint64_t barriers = 0;
    // Deferrable calls the bounded per-list queue declined.
    uint64_t refused = 0;
    // Worker translations that answered false.
    uint64_t worker_failures = 0;
    // Calls translated on the calling thread after a refusal or a worker
    // failure, or because the pool was unarmed or not started.
    uint64_t inline_fallbacks = 0;
    // The most deferred calls one list ever had waiting at once.
    uint64_t max_queue_depth = 0;
};

// One worker set and the bounded, per-list work queue it serves. The pool owns
// its threads: `Start` creates them, `Stop` drains the queue and joins them,
// and the destructor does the same. `TranslateList` is synchronous for the list
// it is handed - every call of that list is applied before it returns - so
// several lists may be translated concurrently, each keeping its own order.
class DeferredCmdListPool {
public:
    // Translates one recorded call into the command the stream records. Answers
    // false when the translation failed; the pool then falls back inline.
    using Translator = std::function<bool(const DeferredCall&, RecordedCommand&)>;
    // Receives the translated commands of one list, in list order, on the
    // thread that called `TranslateList`.
    using Applier = std::function<void(const RecordedCommand&)>;

    // `armed` defaults to the environment switch, read once. `workers` is
    // clamped to [1, kMaxDeferredWorkers]; a zero `queue_depth` takes the
    // default. The pool starts unarmed when the switch is off, and a caller
    // that constructs it armed must still call `Start` before workers exist.
    explicit DeferredCmdListPool(uint32_t workers = kDefaultDeferredWorkers,
                                 uint32_t queue_depth = kDefaultDeferredListDepth,
                                 bool armed = DeferredCmdListEnabled());
    ~DeferredCmdListPool();
    DeferredCmdListPool(const DeferredCmdListPool&) = delete;
    DeferredCmdListPool& operator=(const DeferredCmdListPool&) = delete;

    // Creates the worker threads. A second call is a no-op that answers true.
    bool Start();
    // Joins the workers. A list must not be in flight while this runs; a pool
    // that was never started is left alone.
    void Stop();

    bool started() const;
    bool armed() const;
    uint32_t workers() const;
    uint32_t queue_depth() const;

    // Translates one command list in the order the calls were recorded and
    // applies each translated command to `applier` in that same order. A
    // deferrable call is translated on a worker while the calling thread keeps
    // feeding the list; a non-deferrable call drains the pending calls first
    // and is translated inline, so it acts as a barrier. With the pool unarmed
    // or not started every call is translated inline on the calling thread and
    // nothing is deferred. `first_index` is the position the first call of
    // `calls` holds in the whole list (zero for a list translated in one
    // batch), so a batch that is one slice of a longer recording still stamps
    // every command with its position inside the list. Answers false when a
    // call could not be translated; the commands applied before that call stay
    // applied.
    bool TranslateList(uint32_t list_id,
                       const DeferredCall* calls,
                       size_t count,
                       const Translator& translator,
                       const Applier& applier,
                       uint32_t first_index = 0);

    DeferredCmdListStats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The most recorded calls one list buffers before the recorder drains it on its
// own, so a list that records draws without a barrier between them cannot grow
// its buffer without bound.
inline constexpr uint32_t kDefaultDeferredPendingBatch = 64;

// The recording path that feeds the pool (issue #763).
//
// A command list records its calls one at a time (a draw proxy, a dispatch
// proxy); the pool translates a batch. The recorder is the seam between the
// two: it keeps the waiting calls of every list open at the shim, runs a
// list's batch through the pool when a barrier, a copy or the end of the list
// arrives, and drops a list's waiting calls when the list is reset or released
// before its batch went through.
//
// The rules it keeps:
//   - Switch off: nothing is buffered and the pool is never called. Every call
//     is translated and applied inline on the calling thread, the same commands
//     in the same order the list recorded, and every pool counter stays zero.
//   - Switch on: the pool is started on the first call and its workers are
//     stopped when the recorder is destroyed. A deferrable call (draw,
//     indexed draw or dispatch) waits in its list's buffer; every other kind
//     drains the buffer first and is then translated inline in its own place.
//   - Per-list order: `index` is the position inside the list and runs across
//     drains, so a list drained at a barrier keeps numbering its calls.
//   - Bounded: a list buffer holds at most `kDefaultDeferredPendingBatch`
//     calls; the next deferrable call drains it first. Queue-depth refusals and
//     worker failures are the pool's own inline fallbacks and are counted in
//     its stats.
//   - Thread safety and lifetime: the table of lists is guarded by the
//     recorder's mutex, a list's batch is swapped out under the mutex and
//     translated outside it, so several lists on several threads translate at
//     once and each keeps its own order. A list's buffer is only touched by the
//     thread that records that list.
class DeferredCmdListRecorder {
public:
    using Translator = DeferredCmdListPool::Translator;
    using Applier = DeferredCmdListPool::Applier;

    // `armed` defaults to the environment switch, read once. A recorder that
    // is not armed never starts a worker and never touches the pool.
    explicit DeferredCmdListRecorder(uint32_t workers = kDefaultDeferredWorkers,
                                     uint32_t queue_depth = kDefaultDeferredListDepth,
                                     bool armed = DeferredCmdListEnabled());
    ~DeferredCmdListRecorder();
    DeferredCmdListRecorder(const DeferredCmdListRecorder&) = delete;
    DeferredCmdListRecorder& operator=(const DeferredCmdListRecorder&) = delete;

    bool armed() const;
    // True when the switch is on and the workers are running.
    bool working() const;
    // Stops the workers. A list must not be in flight while this runs. A
    // recorder that was stopped translates inline from then on.
    void Stop();

    // Records one call of `list_id`. A deferrable call (draw, indexed draw or
    // dispatch) waits for the list's next drain. Any other kind drains the
    // waiting calls first and is translated inline in its own place, so it
    // acts as a barrier. With the switch off the call is translated and
    // applied inline on the calling thread and no counter moves. Answers false
    // when a translator or an applier is missing or a call could not be
    // translated.
    bool Record(uint32_t list_id,
                const DeferredCall& call,
                const Translator& translator,
                const Applier& applier);

    // Runs the waiting calls of `list_id` through the pool and applies them in
    // list order. Answers true when nothing was waiting.
    bool Drain(uint32_t list_id, const Translator& translator, const Applier& applier);

    // Drops the waiting calls of `list_id` without applying them (a list reset
    // or released before its batch went through) and restarts its index.
    void Discard(uint32_t list_id);
    // Drops every waiting list.
    void DiscardAll();

    // Calls waiting in one list's buffer, and lists with a non-empty buffer.
    size_t pending_calls(uint32_t list_id) const;
    size_t pending_lists() const;
    // The pool's counters. All zero while the switch is off.
    DeferredCmdListStats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackwall::gpu
