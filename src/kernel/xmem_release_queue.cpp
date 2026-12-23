// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#include "blackwall/kernel/xmem_release_queue.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall {

struct XMemReleaseQueue::Impl {
    std::mutex mutex;
    std::condition_variable work_cv;
    std::condition_variable idle_cv;
    std::deque<QueuedTask> tasks;
    std::thread worker;
    bool stopping = false;
    bool worker_started = false;
    size_t active_count = 0;
    std::atomic<size_t> pending_bytes{0};
    std::atomic<size_t> pending_count{0};
    std::atomic<size_t> cap_bytes{kPendingCapBytes};
    std::atomic<uint64_t> completed{0};
    std::atomic<uint64_t> bypassed{0};
    std::atomic<uint64_t> bypassed_bytes{0};
    std::atomic<int> pressure_override{-1};  // -1 system, 0 off, 1 on
};

#if defined(_WIN32)
namespace {
// Issue #1065: blackwall_core is linked into several modules of one process,
// so the queue pointer lives in one PID-scoped named mapping. The first module
// to call Instance publishes its queue; every module afterwards shares it.
struct SharedQueueSlot {
    PVOID instance;
};

SharedQueueSlot* SharedQueueSlotForProcess() {
    static SharedQueueSlot* slot = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallXMemReleaseQueue-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedQueueSlot), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedQueueSlot));
            if (view != nullptr) {
                slot = static_cast<SharedQueueSlot*>(view);
            }
        }
    });
    static SharedQueueSlot local{};
    return slot != nullptr ? slot : &local;
}
}  // namespace
#endif

XMemReleaseQueue& XMemReleaseQueue::Instance() {
    // Deliberately never destroyed: allocators and stores owned by other static
    // objects may enqueue teardown while they are destroyed at process exit,
    // and a worker that outlives them is harmless while a destroyed queue is
    // not. Explicit Flush() drains it when a caller needs the work done.
#if defined(_WIN32)
    SharedQueueSlot& slot = *SharedQueueSlotForProcess();
    PVOID existing = InterlockedCompareExchangePointer(&slot.instance, nullptr, nullptr);
    if (existing != nullptr) {
        return *static_cast<XMemReleaseQueue*>(existing);
    }
    XMemReleaseQueue* created = new XMemReleaseQueue();
    PVOID prior = InterlockedCompareExchangePointer(&slot.instance, created, nullptr);
    if (prior != nullptr) {
        delete created;
        return *static_cast<XMemReleaseQueue*>(prior);
    }
    return *created;
#else
    static XMemReleaseQueue* queue = new XMemReleaseQueue();
    return *queue;
#endif
}

XMemReleaseQueue::XMemReleaseQueue() : impl_(new Impl()) {
    impl_->worker = std::thread(&XMemReleaseQueue::WorkerLoop, this);
    impl_->worker_started = true;
}

XMemReleaseQueue::~XMemReleaseQueue() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->work_cv.notify_all();
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    delete impl_;
    impl_ = nullptr;
}

void XMemReleaseQueue::RunInline(std::function<void()> task, size_t bytes) {
    if (task) {
        task();
    }
    impl_->bypassed.fetch_add(1, std::memory_order_relaxed);
    impl_->bypassed_bytes.fetch_add(bytes, std::memory_order_relaxed);
}

bool XMemReleaseQueue::SystemUnderMemoryPressure() noexcept {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) {
        return false;
    }
    if (status.ullAvailPhys < kDefaultPressureFreeBytes) {
        return true;
    }
    return status.dwMemoryLoad >= kDefaultPressureLoadPercent;
#else
    return false;
#endif
}

bool XMemReleaseQueue::UnderMemoryPressure() const noexcept {
    const int override_value = impl_->pressure_override.load(std::memory_order_relaxed);
    if (override_value >= 0) {
        return override_value != 0;
    }
    return SystemUnderMemoryPressure();
}

void XMemReleaseQueue::SetPressureOverride(bool under_pressure) noexcept {
    impl_->pressure_override.store(under_pressure ? 1 : 0, std::memory_order_relaxed);
}

void XMemReleaseQueue::ClearPressureOverride() noexcept {
    impl_->pressure_override.store(-1, std::memory_order_relaxed);
}

void XMemReleaseQueue::Enqueue(std::function<void()> task, size_t bytes) {
    if (!task) {
        return;
    }
    if (UnderMemoryPressure()) {
        RunInline(std::move(task), bytes);
        return;
    }
    bool bypass = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping) {
            bypass = true;
        } else {
            const size_t cap = impl_->cap_bytes.load(std::memory_order_relaxed);
            const size_t pending = impl_->pending_bytes.load(std::memory_order_relaxed);
            if (bytes > cap || pending > cap - bytes) {
                bypass = true;
            } else {
                QueuedTask queued;
                queued.run = std::move(task);
                queued.bytes = bytes;
                impl_->tasks.push_back(std::move(queued));
                impl_->pending_bytes.fetch_add(bytes, std::memory_order_relaxed);
                impl_->pending_count.fetch_add(1, std::memory_order_relaxed);
                impl_->work_cv.notify_one();
            }
        }
    }
    if (bypass) {
        RunInline(std::move(task), bytes);
    }
}

void XMemReleaseQueue::WorkerLoop() {
    for (;;) {
        QueuedTask task;
        {
            std::unique_lock<std::mutex> lock(impl_->mutex);
            impl_->work_cv.wait(lock, [this] {
                return impl_->stopping || !impl_->tasks.empty();
            });
            if (impl_->tasks.empty()) {
                if (impl_->stopping) {
                    return;
                }
                continue;
            }
            task = std::move(impl_->tasks.front());
            impl_->tasks.pop_front();
            ++impl_->active_count;
        }
        if (task.run) {
            task.run();
        }
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            --impl_->active_count;
            impl_->pending_bytes.fetch_sub(task.bytes, std::memory_order_relaxed);
            impl_->pending_count.fetch_sub(1, std::memory_order_relaxed);
            impl_->completed.fetch_add(1, std::memory_order_relaxed);
        }
        impl_->idle_cv.notify_all();
    }
}

void XMemReleaseQueue::Flush() {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->idle_cv.wait(lock, [this] {
        return impl_->tasks.empty() && impl_->active_count == 0;
    });
}

void XMemReleaseQueue::SetPendingCapForTest(size_t cap_bytes) {
    impl_->cap_bytes.store(cap_bytes, std::memory_order_relaxed);
}

void XMemReleaseQueue::ResetPendingCapForTest() {
    impl_->cap_bytes.store(kPendingCapBytes, std::memory_order_relaxed);
}

size_t XMemReleaseQueue::PendingCapBytes() const noexcept {
    return impl_->cap_bytes.load(std::memory_order_relaxed);
}

size_t XMemReleaseQueue::PendingBytes() const noexcept {
    return impl_->pending_bytes.load(std::memory_order_relaxed);
}

size_t XMemReleaseQueue::PendingCount() const noexcept {
    return impl_->pending_count.load(std::memory_order_relaxed);
}

uint64_t XMemReleaseQueue::CompletedCount() const noexcept {
    return impl_->completed.load(std::memory_order_relaxed);
}

uint64_t XMemReleaseQueue::BypassedCount() const noexcept {
    return impl_->bypassed.load(std::memory_order_relaxed);
}

uint64_t XMemReleaseQueue::BypassedBytes() const noexcept {
    return impl_->bypassed_bytes.load(std::memory_order_relaxed);
}

const XMemReleaseQueue* ReadXMemReleaseQueueSharedPointerForTest() {
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallXMemReleaseQueue-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedQueueSlot), name.c_str());
    if (mapping == nullptr) {
        return nullptr;
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedQueueSlot));
    if (view == nullptr) {
        CloseHandle(mapping);
        return nullptr;
    }
    SharedQueueSlot& slot = *static_cast<SharedQueueSlot*>(view);
    const XMemReleaseQueue* pointer =
        static_cast<const XMemReleaseQueue*>(InterlockedCompareExchangePointer(&slot.instance,
                                                                              nullptr, nullptr));
    UnmapViewOfFile(view);
    CloseHandle(mapping);
    return pointer;
#else
    return &XMemReleaseQueue::Instance();
#endif
}

}  // namespace blackwall
