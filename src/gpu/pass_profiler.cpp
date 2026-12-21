// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/pass_profiler.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#endif

namespace blackwall::gpu::passes {

const char* QueueKindName(QueueKind kind) {
    switch (kind) {
        case QueueKind::Direct: return "direct";
        case QueueKind::Compute: return "compute";
        case QueueKind::Copy: return "copy";
        case QueueKind::Unknown: return "unknown";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// The device-free half. Everything from here to the live half runs in a unit
// test with no D3D12 device in the process.
// ---------------------------------------------------------------------------

SlotRing::SlotRing(uint32_t query_capacity)
    : capacity_(query_capacity < 2 ? 0 : query_capacity) {
    // Pairs, not queries: a capacity that holds no whole pair allocates none.
    pair_free_.assign(capacity_ / 2, true);
}

bool SlotRing::Allocate(SlotPair* out) {
    if (out == nullptr) return false;
    *out = SlotPair{};
    for (uint32_t pair = 0; pair < pair_free_.size(); ++pair) {
        if (!pair_free_[pair]) continue;
        pair_free_[pair] = false;
        out->begin = pair * 2;
        out->end = pair * 2 + 1;
        used_ += 2;
        ++allocated_;
        return true;
    }
    return false;  // the heap is full; the caller journalls the pass untimed
}

void SlotRing::Release(const SlotPair& pair) {
    if (pair.begin == kNoQuerySlot || pair.end != pair.begin + 1) return;
    const uint32_t index = pair.begin / 2;
    if (index >= pair_free_.size() || pair_free_[index]) return;
    pair_free_[index] = true;
    used_ -= 2;
    --allocated_;
}

std::optional<SlotPair> ListPassJournal::BeginPass(const std::string& name, SlotRing* ring) {
    SlotPair pair;
    if (ring == nullptr || !ring->Allocate(&pair)) return std::nullopt;
    BeginPassWithSlots(name, pair);
    return pair;
}

void ListPassJournal::BeginPassWithSlots(const std::string& name, const SlotPair& pair) {
    open_.push_back(OpenPass{name, pair.begin, pair.end});
    ++opened_total_;
}

std::optional<PassInterval> ListPassJournal::ClosePass() {
    if (open_.empty()) {
        ++unbalanced_total_;
        return std::nullopt;
    }
    PassInterval interval;
    interval.name = std::move(open_.back().name);
    interval.begin_slot = open_.back().begin_slot;
    interval.end_slot = open_.back().end_slot;
    open_.pop_back();
    closed_.push_back(interval);
    return interval;
}

std::vector<PassInterval> ListPassJournal::TakeClosed() {
    std::vector<PassInterval> taken;
    taken.swap(closed_);
    return taken;
}

// Issue #757: the device-free half of the per-frame GPU execution time pair.
// The ticks are injected, so the conversion and the bounded pair are tested
// with no device and no clock.
std::optional<uint64_t> ResolveFrameGpuUs(uint64_t begin_ticks, uint64_t end_ticks,
                                          uint64_t frequency_hz) {
    if (frequency_hz == 0 || end_ticks <= begin_ticks) return std::nullopt;
    const uint64_t delta = end_ticks - begin_ticks;
    // A whole-second span is refused before any multiplication can overflow.
    const uint64_t seconds = delta / frequency_hz;
    if (seconds >= kFrameGpuMaxUs / 1000000) return std::nullopt;
    const uint64_t remainder = delta % frequency_hz;
    uint64_t remainder_us = 0;
    if (remainder <= UINT64_MAX / 1000000) {
        remainder_us = (remainder * 1000000) / frequency_hz;
    } else {
        remainder_us = static_cast<uint64_t>((static_cast<long double>(remainder) * 1000000.0L) /
                                             static_cast<long double>(frequency_hz));
    }
    const uint64_t us = seconds * 1000000 + remainder_us;
    if (us >= kFrameGpuMaxUs) return std::nullopt;
    return us;
}

bool FrameGpuTimestampPair::Begin(const FrameGpuTicks& tick) {
    if (open_ || tick.frequency_hz == 0) return false;
    SlotPair pair{};
    if (!ring_.Allocate(&pair)) return false;
    pair_ = pair;
    begin_ = tick;
    open_ = true;
    return true;
}

std::optional<uint64_t> FrameGpuTimestampPair::End(const FrameGpuTicks& tick) {
    if (!open_) return std::nullopt;
    open_ = false;
    ring_.Release(pair_);
    pair_ = SlotPair{};
    if (tick.frequency_hz != begin_.frequency_hz) return std::nullopt;
    return ResolveFrameGpuUs(begin_.ticks, tick.ticks, tick.frequency_hz);
}

// Issue #922: the device-free half of the live frame GPU tick adapter.
bool FrameGpuTickAdapter::SampleBegin(FrameGpuQueryPort* port, FrameGpuTicks* out) {
    has_pending_ = false;
    FrameGpuQueryResult result;
    const bool resolved = port != nullptr && port->TryReadPrevious(&result) && result.available;
    // Record the new frame's begin only after the previous pair was read, so
    // the two query slots are never overwritten while a pair is in flight.
    if (port != nullptr) port->RecordBegin();
    if (!resolved) {
        ++refused_total_;
        return false;
    }
    // The bounded pair answers the frequency, disjoint and ceiling refusals.
    if (!pair_.Begin(result.begin)) {
        ++refused_total_;
        return false;
    }
    if (!pair_.End(result.end).has_value()) {
        ++refused_total_;
        return false;
    }
    begin_ = result.begin;
    end_ = result.end;
    has_pending_ = true;
    ++resolved_total_;
    if (out != nullptr) *out = begin_;
    return true;
}

bool FrameGpuTickAdapter::SampleEnd(FrameGpuQueryPort* port, FrameGpuTicks* out) {
    if (port != nullptr) port->RecordEnd();
    if (!has_pending_) return false;
    has_pending_ = false;
    if (out != nullptr) *out = end_;
    return true;
}

namespace {

// A pass whose edges did not both come back is untimed, never a guess.
void AppendPass(std::vector<ResolvedPass>* out, const PassInterval& interval, QueueKind queue,
                uint64_t begin_ticks, uint64_t end_ticks, uint64_t frequency_hz) {
    ResolvedPass pass;
    pass.name = interval.name;
    pass.queue = queue;
    if (frequency_hz != 0 && end_ticks > begin_ticks) {
        pass.begin_ticks = begin_ticks;
        pass.end_ticks = end_ticks;
        pass.timed = true;
        const uint64_t ticks = end_ticks - begin_ticks;
        pass.duration_ms = static_cast<double>(ticks) / static_cast<double>(frequency_hz) * 1000.0;
    }
    out->push_back(std::move(pass));
}

std::string SecondsText(double ms) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%.3f", ms);
    return buffer;
}

}  // namespace

ResolveOutcome ResolvePassTimings(const std::vector<PassInterval>& intervals,
                                  const uint64_t* slot_values, size_t slot_count,
                                  uint64_t frequency_hz) {
    ResolveOutcome outcome;
    if (frequency_hz == 0) {
        outcome.refused = true;
        outcome.refusal = "no queue timestamp frequency";
    }
    for (const PassInterval& interval : intervals) {
        if (interval.begin_slot == kNoQuerySlot || interval.end_slot == kNoQuerySlot) {
            // Untimed by allocation: a copy list, or a heap that had no room.
            AppendPass(&outcome.passes, interval, QueueKind::Unknown, 0, 0, 0);
            ++outcome.untimed;
            continue;
        }
        const size_t begin = static_cast<size_t>(interval.begin_slot);
        const size_t end = static_cast<size_t>(interval.end_slot);
        if (slot_values == nullptr || end >= slot_count || begin >= slot_count) {
            // The resolve never answered for this pair: untimed, counted.
            AppendPass(&outcome.passes, interval, QueueKind::Unknown, 0, 0, 0);
            ++outcome.untimed;
            continue;
        }
        AppendPass(&outcome.passes, interval, QueueKind::Unknown, slot_values[begin],
                   slot_values[end], frequency_hz);
        if (slot_values[end] <= slot_values[begin] || frequency_hz == 0) ++outcome.untimed;
    }
    return outcome;
}

FrameSummary AggregatePasses(const std::vector<ResolvedPass>& passes) {
    FrameSummary summary;
    // One accumulator per queue kind, in the fixed order the summary reports.
    QueueAggregate accumulators[4] = {{QueueKind::Direct}, {QueueKind::Compute},
                                      {QueueKind::Copy}, {QueueKind::Unknown}};
    std::unordered_map<std::string, size_t> name_index;
    for (const ResolvedPass& pass : passes) {
        size_t queue_slot = 3;
        if (pass.queue == QueueKind::Direct) queue_slot = 0;
        else if (pass.queue == QueueKind::Compute) queue_slot = 1;
        else if (pass.queue == QueueKind::Copy) queue_slot = 2;
        QueueAggregate& agg = accumulators[queue_slot];
        ++agg.pass_count;
        if (pass.timed) {
            ++agg.timed_count;
            agg.total_ms += pass.duration_ms;
            agg.max_ms = std::max(agg.max_ms, pass.duration_ms);
            summary.total_ms += pass.duration_ms;
        } else {
            ++summary.untimed_count;
        }
        auto found = name_index.find(pass.name);
        if (found == name_index.end()) {
            name_index.emplace(pass.name, summary.passes.size());
            summary.passes.push_back(NameAggregate{pass.name, 1, pass.timed ? pass.duration_ms : 0.0});
        } else {
            NameAggregate& named = summary.passes[found->second];
            ++named.count;
            if (pass.timed) named.total_ms += pass.duration_ms;
        }
    }
    for (int i = 0; i < 4; ++i) {
        if (accumulators[i].pass_count != 0) summary.queues.push_back(accumulators[i]);
    }
    std::stable_sort(summary.passes.begin(), summary.passes.end(),
                     [](const NameAggregate& a, const NameAggregate& b) {
                         return a.total_ms > b.total_ms;
                     });
    return summary;
}

std::string FormatPassTimingsText(const FrameSummary& summary,
                                  const std::vector<ResolvedPass>& passes) {
    std::string out = "GPU pass timings";
    if (summary.untimed_count != 0) {
        out += " (" + std::to_string(summary.untimed_count) + " untimed)";
    }
    out += ": total " + SecondsText(summary.total_ms) + " ms";
    for (const QueueAggregate& queue : summary.queues) {
        out += "\n  " + std::string(QueueKindName(queue.queue));
        out += ": passes " + std::to_string(queue.pass_count);
        out += ", timed " + std::to_string(queue.timed_count);
        out += ", total " + SecondsText(queue.total_ms) + " ms";
        out += ", max " + SecondsText(queue.max_ms) + " ms";
    }
    for (const NameAggregate& named : summary.passes) {
        out += "\n  " + named.name;
        out += ": x" + std::to_string(named.count);
        out += " " + SecondsText(named.total_ms) + " ms";
    }
    // The per-pass detail, oldest structure order first, so a report names the
    // frame's shape and not only its totals.
    for (const ResolvedPass& pass : passes) {
        out += "\n  [";
        out += QueueKindName(pass.queue);
        out += "] ";
        out += pass.timed ? SecondsText(pass.duration_ms) + " ms" : std::string("untimed");
        out += " " + pass.name;
    }
    return out;
}

std::string FormatPassTimingsJson(const FrameSummary& summary,
                                  const std::vector<ResolvedPass>& passes) {
    std::string out = "{\"total_ms\":";
    out += SecondsText(summary.total_ms);
    out += ",\"untimed\":";
    out += std::to_string(summary.untimed_count);
    out += ",\"queues\":[";
    for (size_t i = 0; i < summary.queues.size(); ++i) {
        const QueueAggregate& queue = summary.queues[i];
        if (i != 0) out += ",";
        out += "{\"queue\":\"" + std::string(QueueKindName(queue.queue)) + "\"";
        out += ",\"pass_count\":" + std::to_string(queue.pass_count);
        out += ",\"timed\":" + std::to_string(queue.timed_count);
        out += ",\"total_ms\":" + SecondsText(queue.total_ms);
        out += ",\"max_ms\":" + SecondsText(queue.max_ms) + "}";
    }
    out += "],\"passes\":[";
    for (size_t i = 0; i < summary.passes.size(); ++i) {
        const NameAggregate& named = summary.passes[i];
        if (i != 0) out += ",";
        out += "{\"name\":\"" + named.name + "\"";
        out += ",\"count\":" + std::to_string(named.count);
        out += ",\"total_ms\":" + SecondsText(named.total_ms) + "}";
    }
    out += "],\"resolved\":[";
    for (size_t i = 0; i < passes.size(); ++i) {
        const ResolvedPass& pass = passes[i];
        if (i != 0) out += ",";
        out += "{\"name\":\"" + pass.name + "\"";
        out += ",\"queue\":\"" + std::string(QueueKindName(pass.queue)) + "\"";
        out += ",\"timed\":" + std::string(pass.timed ? "true" : "false");
        if (pass.timed) {
            out += ",\"duration_ms\":" + SecondsText(pass.duration_ms);
            out += ",\"begin_ticks\":" + std::to_string(pass.begin_ticks);
            out += ",\"end_ticks\":" + std::to_string(pass.end_ticks);
        }
        out += "}";
    }
    out += "]}";
    return out;
}

// ---------------------------------------------------------------------------
// The live half. One query heap, one readback buffer, one resolve list and one
// fence per host device, created the first timed pass asks for them; the
// resolve runs on the queue the submission reached, after that submission's
// own commands.
// ---------------------------------------------------------------------------

#if defined(_WIN32)

namespace {

// 2048 bracketed passes before a resolve returns their pairs; a frame that
// labels more waits for the resolve the submission behind it makes.
constexpr uint32_t kQueryCapacity = 4096;
// The bounded wait for the GPU to answer the resolve. A slower answer than
// this reports the frame's passes untimed rather than stalling the submitter.
constexpr DWORD kResolveWaitMs = 250;

}  // namespace

struct GpuPassProfiler::Impl {
    // One resolve channel per command-list type that records queries: the
    // list a queue executes must be made to match the queue's own type, so a
    // COMPUTE queue resolves through a COMPUTE list, never through the
    // DIRECT one. A COPY queue records no queries and resolves nothing.
    struct ResolveChannel {
        ID3D12CommandAllocator* alloc = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
    };
    struct DeviceState {
        ID3D12Device* device = nullptr;
        ID3D12QueryHeap* heap = nullptr;
        ID3D12Resource* readback = nullptr;
        ResolveChannel channels[2] = {};  // 0 direct, 1 compute
        ID3D12Fence* fence = nullptr;
        HANDLE resolve_event = nullptr;
        uint64_t fence_value = 0;
        SlotRing ring{kQueryCapacity};
        // The highest slot the ring ever handed out, so the resolve reads only
        // the range the run has actually used.
        uint32_t high_water = 0;
        // The readback copy of the resolved slots, read under the profiler's
        // own mutex.
        uint64_t values[kQueryCapacity] = {};
        // The device's pieces are made once, on the first timed pass.
        bool attempted = false;
        bool resolve_failed = false;
    };

    std::mutex mutex;
    std::unordered_map<const void*, DeviceState> devices;
    std::unordered_map<const void*, ListPassJournal> journals;
    FrameSummary totals;
    std::vector<ResolvedPass> last_passes;
    uint32_t refused_submissions = 0;

    DeviceState* Find(const void* key) {
        auto found = devices.find(key);
        return found == devices.end() ? nullptr : &found->second;
    }

    // The query heap, readback buffer, resolve list and fence are made the
    // first timed pass asks for them, not at attach: a title that never labels
    // a pass never pays for them.
    bool EnsureCreated(DeviceState* state) {
        if (state->attempted) return !state->resolve_failed;
        state->attempted = true;
        ID3D12Device* device = state->device;

        D3D12_QUERY_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        heap_desc.Count = kQueryCapacity;
        heap_desc.NodeMask = 0;
        if (FAILED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&state->heap)))) {
            state->heap = nullptr;
        }

        D3D12_HEAP_PROPERTIES readback_heap{};
        readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC readback_desc{};
        readback_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        readback_desc.Width = static_cast<uint64_t>(kQueryCapacity) * sizeof(uint64_t);
        readback_desc.Height = 1;
        readback_desc.DepthOrArraySize = 1;
        readback_desc.MipLevels = 1;
        readback_desc.SampleDesc.Count = 1;
        readback_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(
                &readback_heap, D3D12_HEAP_FLAG_NONE, &readback_desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&state->readback)))) {
            state->readback = nullptr;
        }

        for (int channel_index = 0; channel_index < 2; ++channel_index) {
            const D3D12_COMMAND_LIST_TYPE type = channel_index == 0
                                                     ? D3D12_COMMAND_LIST_TYPE_DIRECT
                                                     : D3D12_COMMAND_LIST_TYPE_COMPUTE;
            ResolveChannel& channel = state->channels[channel_index];
            if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&channel.alloc)))) {
                channel.alloc = nullptr;
            }
            if (channel.alloc != nullptr &&
                FAILED(device->CreateCommandList(0, type, channel.alloc, nullptr,
                                                 IID_PPV_ARGS(&channel.list)))) {
                channel.list = nullptr;
            } else if (channel.list != nullptr) {
                // The list is born recording; close it until a resolve opens it.
                channel.list->Close();
            }
        }

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence)))) {
            state->fence = nullptr;
        }
        state->resolve_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        // A device whose pieces did not all come up still serves the journal:
        // the passes are decoded and named, and timed out of the aggregate. The
        // direct channel is the one the pieces are required for; a compute
        // channel that did not come up refuses compute resolves untimed.
        state->resolve_failed = state->heap == nullptr || state->readback == nullptr ||
                                state->channels[0].alloc == nullptr ||
                                state->channels[0].list == nullptr ||
                                state->fence == nullptr || state->resolve_event == nullptr;
        return !state->resolve_failed;
    }

    void Destroy(DeviceState* state) {
        for (int channel_index = 0; channel_index < 2; ++channel_index) {
            if (state->channels[channel_index].list) state->channels[channel_index].list->Release();
            if (state->channels[channel_index].alloc) {
                state->channels[channel_index].alloc->Release();
            }
        }
        if (state->readback) state->readback->Release();
        if (state->heap) state->heap->Release();
        if (state->fence) state->fence->Release();
        if (state->resolve_event) CloseHandle(state->resolve_event);
        if (state->device) state->device->Release();
    }
};

GpuPassProfiler& GpuPassProfiler::Global() {
    static GpuPassProfiler profiler;
    return profiler;
}

void GpuPassProfiler::AttachDevice(const void* device_key, void* id3d12_device) {
    if (device_key == nullptr || id3d12_device == nullptr) return;
    auto* device = static_cast<ID3D12Device*>(id3d12_device);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto found = impl_->devices.find(device_key);
    if (found != impl_->devices.end()) {
        found->second.device->Release();
        found->second.device = device;
        device->AddRef();
        return;
    }
    Impl::DeviceState state;
    state.device = device;
    device->AddRef();
    impl_->devices.emplace(device_key, std::move(state));
}

void GpuPassProfiler::DetachDevice(const void* device_key) {
    if (device_key == nullptr) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto found = impl_->devices.find(device_key);
    if (found == impl_->devices.end()) return;
    // Pairs still out with a resolve in flight are abandoned with the device.
    impl_->Destroy(&found->second);
    impl_->devices.erase(found);
}

SlotPair GpuPassProfiler::BeginTimedPass(const void* device_key, const std::string& /*name*/,
                                         bool list_takes_queries) {
    SlotPair refused;
    if (!list_takes_queries) return refused;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    Impl::DeviceState* state = impl_->Find(device_key);
    if (state == nullptr || !impl_->EnsureCreated(state)) return refused;
    SlotPair pair;
    if (!state->ring.Allocate(&pair)) return refused;  // the heap is full
    state->high_water = std::max(state->high_water, pair.end + 1);
    return pair;
}

ListPassJournal* GpuPassProfiler::JournalFor(const void* list_key) {
    if (list_key == nullptr) return nullptr;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return &impl_->journals[list_key];
}

void* GpuPassProfiler::QueryHeapFor(const void* device_key) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    Impl::DeviceState* state = impl_->Find(device_key);
    if (state == nullptr || !impl_->EnsureCreated(state)) return nullptr;
    return state->heap;
}

void GpuPassProfiler::DropJournal(const void* list_key) {
    if (list_key == nullptr) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->journals.erase(list_key);
}

void GpuPassProfiler::AdoptAndResolve(const void* device_key, void* id3d12_queue, QueueKind kind,
                                      uint64_t frequency_hz, std::vector<PassInterval> intervals) {
    if (intervals.empty()) return;
    std::vector<ResolvedPass> resolved;
    ResolveOutcome outcome;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        Impl::DeviceState* state = impl_->Find(device_key);
        auto* queue = static_cast<ID3D12CommandQueue*>(id3d12_queue);
        const bool can_resolve = state != nullptr && queue != nullptr && frequency_hz != 0 &&
                                 impl_->EnsureCreated(state);
        if (!can_resolve) {
            // No device, no queue frequency or no heap: every pass is named and
            // untimed, and the pairs were never allocated, so nothing is released.
            outcome.refused = state == nullptr || frequency_hz == 0;
            outcome.refusal = state == nullptr ? "no attached device" : "no queue timestamp frequency";
            for (const PassInterval& interval : intervals) {
                ResolvedPass pass;
                pass.name = interval.name;
                pass.queue = kind;
                resolved.push_back(std::move(pass));
            }
            ++impl_->refused_submissions;
        } else {
            // The channel the queue's own type resolves through, and whether
            // any interval the submission carried actually holds a pair: a
            // copy submission journals untimed and resolves nothing.
            Impl::ResolveChannel* channel = nullptr;
            if (kind == QueueKind::Direct) channel = &state->channels[0];
            else if (kind == QueueKind::Compute) channel = &state->channels[1];
            ID3D12GraphicsCommandList* list = channel != nullptr ? channel->list : nullptr;
            bool have_slots = false;
            for (const PassInterval& interval : intervals) {
                if (interval.begin_slot != kNoQuerySlot && interval.end_slot != kNoQuerySlot) {
                    have_slots = true;
                    break;
                }
            }
            auto journal_untimed = [&]() {
                for (const PassInterval& interval : intervals) {
                    ResolvedPass pass;
                    pass.name = interval.name;
                    pass.queue = kind;
                    resolved.push_back(std::move(pass));
                }
                outcome.untimed += static_cast<uint32_t>(intervals.size());
            };
            if (list == nullptr) {
                // No resolve list for this queue's kind: every pass is named
                // and untimed, and the pairs come back for the next frame.
                outcome.refused = true;
                outcome.refusal = "no resolve list for this queue kind";
                journal_untimed();
            } else if (!have_slots) {
                outcome.refused = true;
                outcome.refusal = "no queries recorded";
                journal_untimed();
            } else if (FAILED(list->Reset(channel->alloc, nullptr))) {
                // The allocator is still in flight from a resolve whose wait
                // timed out: untimed this round, never a device removal.
                outcome.refused = true;
                outcome.refusal = "resolve list not ready";
                journal_untimed();
            } else {
                // Resolve every slot the run has ever handed out; the pairs a
                // pass released keep stale values that no live pair reads.
                list->ResolveQueryData(state->heap, D3D12_QUERY_TYPE_TIMESTAMP, 0,
                                       state->high_water, state->readback, 0);
                list->Close();
                ID3D12CommandList* lists[] = {list};
                queue->ExecuteCommandLists(1, lists);
                // The fence is signalled from the GPU side, on the queue the
                // resolve ran on, so the wait below waits for the resolve list
                // to have run: Fence::Signal answers at once from the CPU and
                // the readback would map over unfinished work.
                ++state->fence_value;
                state->fence->SetEventOnCompletion(state->fence_value, state->resolve_event);
                if (FAILED(queue->Signal(state->fence, state->fence_value)) ||
                    WaitForSingleObject(state->resolve_event, kResolveWaitMs) != WAIT_OBJECT_0) {
                    // The GPU did not answer in time: the frame's passes are named
                    // and untimed, and the pairs still come back for the next frame.
                    journal_untimed();
                } else {
                    D3D12_RANGE mapped{0, static_cast<SIZE_T>(state->high_water * sizeof(uint64_t))};
                    void* data = nullptr;
                    HRESULT hr = state->readback->Map(0, &mapped, &data);
                    if (SUCCEEDED(hr) && data != nullptr) {
                        std::memcpy(state->values, data, mapped.End);
                        D3D12_RANGE unmapped_none{0, 0};
                        state->readback->Unmap(0, &unmapped_none);
                    }
                    // ResolvePassTimings answers the queue kind Unknown because it
                    // is device-free; the kind the resolve ran under is the queue
                    // these passes belong to, so it is stamped here.
                    outcome = ResolvePassTimings(intervals, SUCCEEDED(hr) ? state->values : nullptr,
                                                 SUCCEEDED(hr) ? state->high_water : 0, frequency_hz);
                    for (ResolvedPass& pass : outcome.passes) pass.queue = kind;
                    resolved = outcome.passes;
                }
            }
            // Every pair the intervals carried is back in the ring now: the
            // resolve has run, so the next frame can bracket the same passes.
            for (const PassInterval& interval : intervals) {
                if (interval.begin_slot != kNoQuerySlot && interval.end_slot != kNoQuerySlot) {
                    state->ring.Release(SlotPair{interval.begin_slot, interval.end_slot});
                }
            }
        }

        // The run's totals accumulate under the same lock that reads them.
        FrameSummary summary = AggregatePasses(resolved);
        impl_->totals.untimed_count += summary.untimed_count;
        impl_->totals.total_ms += summary.total_ms;
        for (const QueueAggregate& queue : summary.queues) {
            bool merged = false;
            for (QueueAggregate& total : impl_->totals.queues) {
                if (total.queue == queue.queue) {
                    total.pass_count += queue.pass_count;
                    total.timed_count += queue.timed_count;
                    total.total_ms += queue.total_ms;
                    total.max_ms = std::max(total.max_ms, queue.max_ms);
                    merged = true;
                    break;
                }
            }
            if (!merged) impl_->totals.queues.push_back(queue);
        }
        for (const NameAggregate& named : summary.passes) {
            bool merged = false;
            for (NameAggregate& total : impl_->totals.passes) {
                if (total.name == named.name) {
                    total.count += named.count;
                    total.total_ms += named.total_ms;
                    merged = true;
                    break;
                }
            }
            if (!merged) impl_->totals.passes.push_back(named);
        }
        impl_->last_passes.insert(impl_->last_passes.end(), resolved.begin(), resolved.end());
        if (impl_->last_passes.size() > 4096) {
            impl_->last_passes.erase(
                impl_->last_passes.begin(),
                impl_->last_passes.begin() + (impl_->last_passes.size() - 4096));
        }
    }
}

FrameSummary GpuPassProfiler::TakeSummary() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    FrameSummary taken = impl_->totals;
    impl_->totals = FrameSummary{};
    impl_->last_passes.clear();
    return taken;
}

GpuPassProfiler::GpuPassProfiler() : impl_(new Impl) {}
GpuPassProfiler::~GpuPassProfiler() {
    for (auto& entry : impl_->devices) impl_->Destroy(&entry.second);
    delete impl_;
}

#else  // !defined(_WIN32)

// The live half is Windows-only. Off Windows the switch answers, the journal
// still keeps the pass names, and every pass is untimed.
struct GpuPassProfiler::Impl {
    std::mutex mutex;
    FrameSummary totals;
};

GpuPassProfiler& GpuPassProfiler::Global() {
    static GpuPassProfiler profiler;
    return profiler;
}
void GpuPassProfiler::AttachDevice(const void*, void*) {}
void GpuPassProfiler::DetachDevice(const void*) {}
SlotPair GpuPassProfiler::BeginTimedPass(const void*, const std::string&, bool) { return {}; }
void* GpuPassProfiler::QueryHeapFor(const void*) { return nullptr; }
ListPassJournal* GpuPassProfiler::JournalFor(const void*) { return nullptr; }
void GpuPassProfiler::DropJournal(const void*) {}
void GpuPassProfiler::AdoptAndResolve(const void*, void*, QueueKind, uint64_t,
                                      std::vector<PassInterval> intervals) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->totals.untimed_count += static_cast<uint32_t>(intervals.size());
}
FrameSummary GpuPassProfiler::TakeSummary() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    FrameSummary taken = impl_->totals;
    impl_->totals = FrameSummary{};
    return taken;
}
GpuPassProfiler::GpuPassProfiler() : impl_(new Impl) {}
GpuPassProfiler::~GpuPassProfiler() { delete impl_; }

#endif

}  // namespace blackwall::gpu::passes
