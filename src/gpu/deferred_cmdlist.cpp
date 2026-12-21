// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/deferred_cmdlist.h"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blackwall::gpu {

bool DeferredCmdListSwitchIsOn(const char* value) {
    if (!value) return false;
    return value[0] == '1' && value[1] == '\0';
}

bool DeferredCmdListEnabled() {
    static const bool enabled = DeferredCmdListSwitchIsOn(std::getenv("BLACKWALL_DEFERRED_CMD_LISTS"));
    return enabled;
}

bool IsDeferrableCallKind(DeferredCallKind kind) {
    switch (kind) {
        case DeferredCallKind::kDraw:
        case DeferredCallKind::kDrawIndexed:
        case DeferredCallKind::kDispatch:
            return true;
        default:
            return false;
    }
}

struct DeferredCmdListPool::Impl {
    using Translator = DeferredCmdListPool::Translator;

    // One deferrable call waiting for its translated command to be applied.
    struct Slot {
        uint32_t index = 0;
        DeferredCall call;
        RecordedCommand result;
        bool done = false;
        bool ok = false;
    };

    // One unit of work in the shared queue. The slot and the translator both
    // outlive the task because TranslateList waits for every slot before it
    // returns.
    struct Task {
        uint32_t list_id = 0;
        Slot* slot = nullptr;
        const Translator* translator = nullptr;
    };

    Impl(uint32_t requested_workers, uint32_t requested_depth, bool is_armed)
        : workers(requested_workers == 0
                      ? 1
                      : (requested_workers > kMaxDeferredWorkers ? kMaxDeferredWorkers
                                                                 : requested_workers)),
          queue_depth(requested_depth == 0 ? kDefaultDeferredListDepth : requested_depth),
          armed(is_armed) {}

    uint32_t workers = kDefaultDeferredWorkers;
    uint32_t queue_depth = kDefaultDeferredListDepth;
    bool armed = false;

    mutable std::mutex mutex;
    std::condition_variable work_ready;
    std::condition_variable slot_done;
    std::deque<Task> queue;
    std::vector<std::thread> threads;
    bool started = false;
    bool stopping = false;
    DeferredCmdListStats stats;

    void Work() {
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(mutex);
                work_ready.wait(lock, [this] { return stopping || !queue.empty(); });
                if (queue.empty()) {
                    // Stopping with nothing left: the worker is done.
                    return;
                }
                task = queue.front();
                queue.pop_front();
            }
            RecordedCommand result;
            const bool ok = task.translator && *task.translator &&
                            (*task.translator)(task.slot->call, result);
            if (ok) {
                result.list_id = task.list_id;
                result.index = task.slot->index;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                task.slot->result = result;
                task.slot->ok = ok;
                task.slot->done = true;
                if (!ok) {
                    ++stats.worker_failures;
                }
            }
            slot_done.notify_all();
        }
    }
};

DeferredCmdListPool::DeferredCmdListPool(uint32_t workers, uint32_t queue_depth, bool armed)
    : impl_(std::make_unique<Impl>(workers, queue_depth, armed)) {}

DeferredCmdListPool::~DeferredCmdListPool() {
    Stop();
}

bool DeferredCmdListPool::Start() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->started) {
        return true;
    }
    impl_->stopping = false;
    impl_->started = true;
    for (uint32_t i = 0; i < impl_->workers; ++i) {
        impl_->threads.emplace_back([this] { impl_->Work(); });
    }
    return true;
}

void DeferredCmdListPool::Stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->started) {
            return;
        }
        impl_->stopping = true;
    }
    impl_->work_ready.notify_all();
    for (std::thread& thread : impl_->threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->threads.clear();
        impl_->started = false;
    }
}

bool DeferredCmdListPool::started() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->started;
}

bool DeferredCmdListPool::armed() const {
    return impl_->armed;
}

uint32_t DeferredCmdListPool::workers() const {
    return impl_->workers;
}

uint32_t DeferredCmdListPool::queue_depth() const {
    return impl_->queue_depth;
}

bool DeferredCmdListPool::TranslateList(uint32_t list_id,
                                        const DeferredCall* calls,
                                        size_t count,
                                        const Translator& translator,
                                        const Applier& applier,
                                        uint32_t first_index) {
    if (count == 0) {
        return true;
    }
    if (!calls || !translator || !applier) {
        return false;
    }

    Impl& impl = *impl_;
    bool use_workers = false;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        use_workers = impl.armed && impl.started && !impl.stopping;
    }

    // Deferred calls of this list that have not been applied yet, oldest first.
    std::list<Impl::Slot> slots;
    DeferredCmdListStats local;

    auto translate_inline = [&](const DeferredCall& call, uint32_t index,
                                RecordedCommand* out) {
        RecordedCommand command;
        if (!translator(call, command)) {
            return false;
        }
        command.list_id = list_id;
        command.index = index;
        *out = command;
        return true;
    };

    auto front_done = [&]() -> bool {
        std::lock_guard<std::mutex> lock(impl.mutex);
        return !slots.empty() && slots.front().done;
    };

    // Applies the slot at the front of the list. Its worker has already
    // finished, so a slot whose worker answered false falls back to inline
    // translation here, on the calling thread and in its own ordered place.
    auto apply_front = [&]() -> bool {
        Impl::Slot& slot = slots.front();
        RecordedCommand command;
        if (slot.ok) {
            command = slot.result;
        } else {
            if (!translate_inline(slot.call, slot.index, &command)) {
                return false;
            }
            ++local.inline_fallbacks;
        }
        applier(command);
        slots.pop_front();
        ++local.calls_applied;
        return true;
    };

    auto apply_ready = [&]() -> bool {
        while (front_done()) {
            if (!apply_front()) {
                return false;
            }
        }
        return true;
    };

    auto drain_blocking = [&]() -> bool {
        while (!slots.empty()) {
            {
                std::unique_lock<std::mutex> lock(impl.mutex);
                Impl::Slot& slot = slots.front();
                impl.slot_done.wait(lock, [&slot] { return slot.done; });
            }
            if (!apply_front()) {
                return false;
            }
        }
        return true;
    };

    bool ok = true;
    for (size_t i = 0; i < count && ok; ++i) {
        const DeferredCall& call = calls[i];
        ++local.calls_seen;

        if (!IsDeferrableCallKind(call.kind)) {
            // The barrier: every deferred call before this one reaches the
            // stream before the barrier is translated and applied inline.
            if (use_workers) {
                ++local.barriers;
            }
            if (!drain_blocking()) {
                ok = false;
                break;
            }
            RecordedCommand command;
            if (!translate_inline(call, first_index + static_cast<uint32_t>(i), &command)) {
                ok = false;
                break;
            }
            applier(command);
            ++local.calls_applied;
            continue;
        }

        if (!use_workers) {
            // Switch off, or the pool was never started: every call is
            // translated inline on the calling thread in list order.
            RecordedCommand command;
            if (!translate_inline(call, first_index + static_cast<uint32_t>(i), &command)) {
                ok = false;
                break;
            }
            ++local.inline_fallbacks;
            applier(command);
            ++local.calls_applied;
            continue;
        }

        if (slots.size() >= impl.queue_depth) {
            // The per-list queue is full: this call falls back to inline
            // translation now and is applied behind the calls already waiting,
            // so the stream keeps the order the list recorded.
            RecordedCommand command;
            if (!translate_inline(call, first_index + static_cast<uint32_t>(i), &command)) {
                ok = false;
                break;
            }
            ++local.refused;
            ++local.inline_fallbacks;
            if (!drain_blocking()) {
                ok = false;
                break;
            }
            applier(command);
            ++local.calls_applied;
            continue;
        }

        slots.emplace_back();
        Impl::Slot& slot = slots.back();
        slot.index = first_index + static_cast<uint32_t>(i);
        slot.call = call;
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            if (impl.started && !impl.stopping) {
                impl.queue.push_back(Impl::Task{list_id, &slot, &translator});
                ++local.calls_deferred;
                local.max_queue_depth =
                    std::max<uint64_t>(local.max_queue_depth, slots.size());
                queued = true;
            }
        }
        if (!queued) {
            // The pool stopped between the first check and this enqueue. Undo
            // the slot and take the inline path behind the calls already
            // waiting, so the stream keeps list order.
            slots.pop_back();
            RecordedCommand command;
            if (!translate_inline(call, first_index + static_cast<uint32_t>(i), &command)) {
                ok = false;
                break;
            }
            ++local.inline_fallbacks;
            if (!drain_blocking()) {
                ok = false;
                break;
            }
            applier(command);
            ++local.calls_applied;
            continue;
        }
        impl.work_ready.notify_one();
        if (!apply_ready()) {
            ok = false;
            break;
        }
    }
    if (ok) {
        ok = drain_blocking();
    }

    // Every slot handed to a worker must finish before this list goes out of
    // scope: a worker still holds a pointer into `slots`. A failed translation
    // can leave later slots in flight even though nothing more is applied.
    if (!slots.empty()) {
        std::unique_lock<std::mutex> lock(impl.mutex);
        impl.slot_done.wait(lock, [&slots] {
            for (const Impl::Slot& slot : slots) {
                if (!slot.done) {
                    return false;
                }
            }
            return true;
        });
    }

    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        impl.stats.calls_seen += local.calls_seen;
        impl.stats.calls_deferred += local.calls_deferred;
        impl.stats.calls_applied += local.calls_applied;
        impl.stats.barriers += local.barriers;
        impl.stats.refused += local.refused;
        impl.stats.inline_fallbacks += local.inline_fallbacks;
        impl.stats.max_queue_depth = std::max(impl.stats.max_queue_depth, local.max_queue_depth);
    }
    return ok;
}

DeferredCmdListStats DeferredCmdListPool::GetStats() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stats;
}

// ---------------------------------------------------------------------------
// The recording path (issue #763)
// ---------------------------------------------------------------------------

struct DeferredCmdListRecorder::Impl {
    // One open list: the deferrable calls waiting for its next drain and the
    // position the next call of the list holds. `pending` is swapped out before
    // the pool sees it, so the pool never holds a pointer into this table.
    struct ListState {
        std::vector<DeferredCall> pending;
        uint32_t next_index = 0;
    };

    Impl(uint32_t workers, uint32_t queue_depth, bool is_armed)
        : pool(workers, queue_depth, is_armed), armed(is_armed) {}

    DeferredCmdListPool pool;
    bool armed = false;
    bool workers_started = false;
    mutable std::mutex mutex;
    std::unordered_map<uint32_t, ListState> lists;

    // Starts the workers the first time an armed recorder needs them. Called
    // without `mutex` held; `workers_started` keeps the pool's own lock off
    // the per-call path.
    bool EnsureStarted() {
        if (!armed) {
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (!workers_started) {
            workers_started = true;
            return pool.Start();
        }
        return true;
    }

    // Reserves the next position of `list_id` and takes the calls waiting in
    // its buffer, leaving the buffer empty. Called with `mutex` held.
    std::vector<DeferredCall> TakePending(uint32_t list_id, uint32_t* first_index) {
        std::vector<DeferredCall> batch;
        ListState& state = lists[list_id];
        batch.swap(state.pending);
        *first_index = state.next_index;
        state.next_index += static_cast<uint32_t>(batch.size());
        return batch;
    }
};

DeferredCmdListRecorder::DeferredCmdListRecorder(uint32_t workers, uint32_t queue_depth,
                                                 bool armed)
    : impl_(std::make_unique<Impl>(workers, queue_depth, armed)) {}

DeferredCmdListRecorder::~DeferredCmdListRecorder() {
    Stop();
}

bool DeferredCmdListRecorder::armed() const {
    return impl_->armed;
}

bool DeferredCmdListRecorder::working() const {
    return impl_->armed && impl_->pool.started();
}

void DeferredCmdListRecorder::Stop() {
    impl_->pool.Stop();
}

bool DeferredCmdListRecorder::Record(uint32_t list_id,
                                     const DeferredCall& call,
                                     const Translator& translator,
                                     const Applier& applier) {
    if (!translator || !applier) {
        return false;
    }
    Impl& impl = *impl_;

    if (!impl.armed) {
        // Switch off: the call is translated and applied inline on the calling
        // thread, and the pool is never touched, so its counters stay zero.
        RecordedCommand command;
        if (!translator(call, command)) {
            return false;
        }
        uint32_t index = 0;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            Impl::ListState& state = impl.lists[list_id];
            index = state.next_index++;
        }
        command.list_id = list_id;
        command.index = index;
        applier(command);
        return true;
    }

    if (!IsDeferrableCallKind(call.kind)) {
        // A barrier (a barrier, a copy, anything else the pool cannot defer):
        // every call the list deferred before it reaches the applier first,
        // and then the call itself is translated inline in its own place.
        if (!Drain(list_id, translator, applier)) {
            return false;
        }
        if (!impl.EnsureStarted()) {
            return false;
        }
        uint32_t index = 0;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            index = impl.lists[list_id].next_index++;
        }
        return impl.pool.TranslateList(list_id, &call, 1, translator, applier, index);
    }

    bool batch_full = false;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (!impl.workers_started) {
            // Started under the same lock that publishes the flag, so a
            // concurrent Drain never sees the flag set before the workers
            // exist and falls back inline by accident.
            impl.workers_started = true;
            impl.pool.Start();
        }
        Impl::ListState& state = impl.lists[list_id];
        state.pending.push_back(call);
        batch_full = state.pending.size() >= kDefaultDeferredPendingBatch;
    }
    if (batch_full) {
        // The buffer is bounded: the call that filled it makes the list drain,
        // so a recording with no barrier between its draws cannot grow it.
        return Drain(list_id, translator, applier);
    }
    return true;
}

bool DeferredCmdListRecorder::Drain(uint32_t list_id,
                                    const Translator& translator,
                                    const Applier& applier) {
    if (!translator || !applier) {
        return false;
    }
    Impl& impl = *impl_;
    std::vector<DeferredCall> batch;
    uint32_t first_index = 0;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        auto it = impl.lists.find(list_id);
        if (it == impl.lists.end() || it->second.pending.empty()) {
            return true;
        }
        batch = impl.TakePending(list_id, &first_index);
    }
    if (!impl.EnsureStarted()) {
        return false;
    }
    // The batch is the recorder's own copy now, so the mutex is dropped and
    // other lists record and drain while this one waits for its workers.
    return impl.pool.TranslateList(list_id, batch.data(), batch.size(), translator, applier,
                                   first_index);
}

void DeferredCmdListRecorder::Discard(uint32_t list_id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->lists.erase(list_id);
}

void DeferredCmdListRecorder::DiscardAll() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->lists.clear();
}

size_t DeferredCmdListRecorder::pending_calls(uint32_t list_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->lists.find(list_id);
    return it == impl_->lists.end() ? 0u : it->second.pending.size();
}

size_t DeferredCmdListRecorder::pending_lists() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    size_t count = 0;
    for (const auto& entry : impl_->lists) {
        if (!entry.second.pending.empty()) {
            ++count;
        }
    }
    return count;
}

DeferredCmdListStats DeferredCmdListRecorder::GetStats() const {
    if (!impl_->armed) {
        return DeferredCmdListStats{};
    }
    return impl_->pool.GetStats();
}

}  // namespace blackwall::gpu
