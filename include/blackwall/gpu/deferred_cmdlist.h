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
// rest are barriers to the pool.
enum class DeferredCallKind : uint8_t {
    kDraw = 0,
    kDispatch = 1,
    kBarrier = 2,
    kCopy = 3,
    kOther = 4,
};

// True when a call of this kind may be translated on a worker.
bool IsDeferrableCallKind(DeferredCallKind kind);

// One recorded command-list call, before translation. `object_id` is the object
// identity the call translates against (the pipeline state a draw or dispatch
// names, for instance); the two arguments are carried through untranslated.
struct DeferredCall {
    DeferredCallKind kind = DeferredCallKind::kOther;
    uint64_t object_id = 0;
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
};

// One translated command as the recording stream receives it. `list_id` and
// `index` are filled in by the pool, so a recorded command always names the
// list and the position inside it that produced it.
struct RecordedCommand {
    DeferredCallKind kind = DeferredCallKind::kOther;
    uint64_t object_id = 0;
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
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
    // nothing is deferred. Answers false when a call could not be translated;
    // the commands applied before that call stay applied.
    bool TranslateList(uint32_t list_id,
                       const DeferredCall* calls,
                       size_t count,
                       const Translator& translator,
                       const Applier& applier);

    DeferredCmdListStats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackwall::gpu
