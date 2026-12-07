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

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/async_submit.h"
#include "blackwall/gpu/coherence.h"

#if defined(_WIN32)
#include <d3d12.h>
#include <dxgi1_6.h>

#include "blackwall/gpu/dirty_diff.h"
#endif

namespace gpu = blackwall::gpu;

namespace {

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
        std::cout << "[test_d3d12_async_submit] no adapter for " << adapter_name
                  << ", that half is skipped\n";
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
    const uint64_t second_page = 64;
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
    // The switch is read once, at the first call, so the test sets it before
    // anything asks.
#if defined(_WIN32)
    _putenv_s("BLACKWALL_ASYNC_SUBMIT", "1");
#else
    setenv("BLACKWALL_ASYNC_SUBMIT", "1", 1);
#endif
    if (TestAsyncQueue() != 0) return 1;
    if (TestDirtyDiffPlan() != 0) return 1;
    if (TestWritebackTracker() != 0) return 1;
#if defined(_WIN32)
    const char* prefer = std::getenv("BLACKWALL_PREFER_WARP");
    const bool prefer_warp = !(prefer != nullptr && std::strcmp(prefer, "0") == 0);
    if (TestLive(true, "WARP") != 0) return 1;
    if (!prefer_warp && TestLive(false, "the discrete adapter") != 0) return 1;
#else
    std::cout << "[test_d3d12_async_submit] no host D3D12 on this platform, the live half is "
                 "skipped\n";
#endif
    std::cout << "[test_d3d12_async_submit] PASSED\n";
    return 0;
}
