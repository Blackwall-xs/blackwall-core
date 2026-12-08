// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/thread_lifecycle.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace blackwall {

namespace {

// DLL_THREAD_ATTACH and DLL_THREAD_DETACH. Spelled out here because the loader
// is the only thing that consumes them as numbers and this file must compile
// without <windows.h> (the host test for it does).
constexpr uint32_t kThreadAttachReason = 2;
constexpr uint32_t kThreadDetachReason = 3;

struct Subscription {
    void* image_base = nullptr;
    const ThreadLifecycleCallback* callbacks = nullptr;
    std::string name;
    bool enabled = false;
};

}  // namespace

uint32_t ThreadLifecycleReasonCode(ThreadLifecycleEvent event) noexcept {
    return event == ThreadLifecycleEvent::Attach ? kThreadAttachReason : kThreadDetachReason;
}

struct ThreadLifecycleDispatch::Impl {
    // Readers on the delivery path load the snapshot and never touch the
    // mutex; writers replace the whole vector. A delivery holds the host
    // loader lock, so a writer must never block on it while holding the
    // mutex -- registration happens outside the loader lock, which keeps the
    // two orders from crossing.
    std::atomic<std::shared_ptr<const std::vector<Subscription>>> snapshot;
    mutable std::mutex write_mutex;
    std::atomic<uint64_t> attach_dispatches{0};
    std::atomic<uint64_t> detach_dispatches{0};
    std::atomic<uint64_t> callbacks{0};
};

ThreadLifecycleDispatch::ThreadLifecycleDispatch() : impl_(new Impl()) {
    impl_->snapshot.store(std::make_shared<const std::vector<Subscription>>(),
                          std::memory_order_release);
}

ThreadLifecycleDispatch::~ThreadLifecycleDispatch() {
    impl_->snapshot.store(nullptr, std::memory_order_release);
    delete impl_;
}

ThreadLifecycleDispatch& ThreadLifecycleDispatch::Instance() {
    static ThreadLifecycleDispatch instance;
    return instance;
}

Status ThreadLifecycleDispatch::RegisterModule(void* image_base,
                                               const ThreadLifecycleCallback* callbacks,
                                               std::string name) {
    if (image_base == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A thread lifecycle subscription needs an image base");
    }
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    const auto current = impl_->snapshot.load(std::memory_order_acquire);
    std::vector<Subscription> next = *current;
    const auto existing = std::find_if(
        next.begin(), next.end(),
        [&](const Subscription& s) { return s.image_base == image_base; });
    if (existing != next.end()) {
        existing->callbacks = callbacks;
        existing->name = std::move(name);
        existing->enabled = false;
    } else {
        if (next.size() >= kMaxModules) {
            return Status::Error(StatusCode::OutOfMemory,
                                 "Too many images subscribing to thread lifecycle events");
        }
        Subscription subscription;
        subscription.image_base = image_base;
        subscription.callbacks = callbacks;
        subscription.name = std::move(name);
        subscription.enabled = false;
        next.push_back(std::move(subscription));
    }
    impl_->snapshot.store(std::make_shared<const std::vector<Subscription>>(std::move(next)),
                          std::memory_order_release);
    return Status::Ok();
}

void ThreadLifecycleDispatch::UnregisterModule(void* image_base) {
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    const auto current = impl_->snapshot.load(std::memory_order_acquire);
    if (std::none_of(current->begin(), current->end(), [&](const Subscription& s) {
            return s.image_base == image_base;
        })) {
        return;
    }
    std::vector<Subscription> next;
    next.reserve(current->size());
    for (const auto& subscription : *current) {
        if (subscription.image_base != image_base) {
            next.push_back(subscription);
        }
    }
    impl_->snapshot.store(std::make_shared<const std::vector<Subscription>>(std::move(next)),
                          std::memory_order_release);
}

void ThreadLifecycleDispatch::EnableModule(void* image_base, bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    const auto current = impl_->snapshot.load(std::memory_order_acquire);
    std::vector<Subscription> next = *current;
    bool changed = false;
    for (auto& subscription : next) {
        if (subscription.image_base == image_base && subscription.enabled != enabled) {
            subscription.enabled = enabled;
            changed = true;
        }
    }
    if (!changed) {
        return;
    }
    impl_->snapshot.store(std::make_shared<const std::vector<Subscription>>(std::move(next)),
                          std::memory_order_release);
}

bool ThreadLifecycleDispatch::Contains(void* image_base) const {
    const auto current = impl_->snapshot.load(std::memory_order_acquire);
    return std::any_of(current->begin(), current->end(), [&](const Subscription& s) {
        return s.image_base == image_base;
    });
}

size_t ThreadLifecycleDispatch::ModuleCount() const {
    return impl_->snapshot.load(std::memory_order_acquire)->size();
}

ThreadLifecycleDispatchResult ThreadLifecycleDispatch::Dispatch(ThreadLifecycleEvent event) {
    ThreadLifecycleDispatchResult result;
    const auto current = impl_->snapshot.load(std::memory_order_acquire);
    if (!current) {
        return result;
    }
    const uint32_t reason = ThreadLifecycleReasonCode(event);
    result.modules = current->size();
    for (const auto& subscription : *current) {
        if (!subscription.enabled || subscription.callbacks == nullptr) {
            continue;
        }
        for (const ThreadLifecycleCallback* entry = subscription.callbacks; *entry != nullptr;
             ++entry) {
            (*entry)(subscription.image_base, reason, nullptr);
            ++result.callbacks_invoked;
        }
    }
    impl_->callbacks.fetch_add(result.callbacks_invoked, std::memory_order_relaxed);
    if (event == ThreadLifecycleEvent::Attach) {
        impl_->attach_dispatches.fetch_add(1, std::memory_order_relaxed);
    } else {
        impl_->detach_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

uint64_t ThreadLifecycleDispatch::AttachDispatchCount() const noexcept {
    return impl_->attach_dispatches.load(std::memory_order_relaxed);
}

uint64_t ThreadLifecycleDispatch::DetachDispatchCount() const noexcept {
    return impl_->detach_dispatches.load(std::memory_order_relaxed);
}

uint64_t ThreadLifecycleDispatch::CallbackCount() const noexcept {
    return impl_->callbacks.load(std::memory_order_relaxed);
}

void ThreadLifecycleDispatch::ResetStats() {
    impl_->attach_dispatches.store(0, std::memory_order_relaxed);
    impl_->detach_dispatches.store(0, std::memory_order_relaxed);
    impl_->callbacks.store(0, std::memory_order_relaxed);
}

}  // namespace blackwall
