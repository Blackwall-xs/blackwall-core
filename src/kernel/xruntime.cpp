// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/kernel/xruntime.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <system_error>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifndef FUTEX_32
#define FUTEX_32 2
#endif
#endif

namespace blackwall {

void XTaskQueueHle::SubmitWork(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    work_queue_.push(std::move(fn));
}

void XTaskQueueHle::SubmitCompletion(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    completion_queue_.push(std::move(fn));
}

size_t XTaskQueueHle::DispatchWork(size_t max_items) {
    size_t count = 0;
    while (max_items == 0 || count < max_items) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (work_queue_.empty()) {
                break;
            }
            fn = std::move(work_queue_.front());
            work_queue_.pop();
        }
        if (fn) {
            fn();
        }
        ++count;
    }
    return count;
}

size_t XTaskQueueHle::DispatchCompletion(size_t max_items) {
    size_t count = 0;
    while (max_items == 0 || count < max_items) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (completion_queue_.empty()) {
                break;
            }
            fn = std::move(completion_queue_.front());
            completion_queue_.pop();
        }
        if (fn) {
            fn();
        }
        ++count;
    }
    return count;
}

size_t XTaskQueueHle::PendingWorkCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return work_queue_.size();
}

size_t XTaskQueueHle::PendingCompletionCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return completion_queue_.size();
}

XGameRuntimeHle& XGameRuntimeHle::Instance() {
    static XGameRuntimeHle instance;
    return instance;
}

Status XGameRuntimeHle::Initialize(DeviceType device_type) {
    std::lock_guard<std::mutex> lock(mutex_);
    device_type_ = device_type;
    initialized_ = true;
    default_user_.xuid = 0x00090000005CA001ull;
    default_user_.gamertag = "BlackwallUser";
    default_user_.signed_in = true;
    return Status::Ok();
}

void XGameRuntimeHle::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    queues_.clear();
    default_user_ = XUserProfile{};
    initialized_ = false;
}

bool XGameRuntimeHle::IsInitialized() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return initialized_;
}

DeviceType XGameRuntimeHle::GetDeviceType() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_type_;
}

std::string XGameRuntimeHle::GetConsoleOsVersion() const {
    return "10.0.26100.2499 (Blackwall-HLE)";
}

Status XGameRuntimeHle::SignInDefaultUser(XUserProfile& out_user) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return Status::Error(StatusCode::DeviceError, "XGameRuntime not initialized");
    }
    default_user_.signed_in = true;
    out_user = default_user_;
    return Status::Ok();
}

bool XGameRuntimeHle::GetDefaultUser(XUserProfile& out_user) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !default_user_.signed_in) {
        return false;
    }
    out_user = default_user_;
    return true;
}

XHandle XGameRuntimeHle::CreateTaskQueue() {
    std::lock_guard<std::mutex> lock(mutex_);
    const XHandle h = next_handle_++;
    queues_[h] = std::make_unique<XTaskQueueHle>();
    return h;
}

XTaskQueueHle* XGameRuntimeHle::GetTaskQueue(XHandle handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = queues_.find(handle);
    return it == queues_.end() ? nullptr : it->second.get();
}

void XGameRuntimeHle::CloseTaskQueue(XHandle handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    queues_.erase(handle);
}

namespace {

int StdErrc(std::errc code) { return static_cast<int>(std::make_error_code(code).value()); }

uint32_t ReadAtomicValue(uint32_t* address) {
    std::atomic_ref<uint32_t> ref(*address);
    return ref.load(std::memory_order_acquire);
}

#if defined(__linux__)

struct LinuxFutexWaitvEntry {
    uint64_t val;
    uint64_t uaddr;
    uint32_t flags;
    uint32_t reserved;
};

int LinuxFutexWaitv(void* /*context*/, const XFutexWait* waits, uint32_t count,
                    uint64_t timeout_ns, int* out_error) {
#if defined(SYS_futex_waitv)
    std::vector<LinuxFutexWaitvEntry> entries(count);
    for (uint32_t i = 0; i < count; ++i) {
        entries[i].val = waits[i].expected;
        entries[i].uaddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(waits[i].address));
        entries[i].flags = FUTEX_32;
        entries[i].reserved = 0;
    }
    // SYS_futex_waitv takes an absolute CLOCK_MONOTONIC deadline, so add the
    // relative timeout the caller supplied to the current monotonic time.
    struct timespec now {};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        if (out_error != nullptr) *out_error = errno;
        return -1;
    }
    const uint64_t deadline_ns =
        static_cast<uint64_t>(now.tv_sec) * 1000000000ull +
        static_cast<uint64_t>(now.tv_nsec) + timeout_ns;
    struct timespec timeout {};
    timeout.tv_sec = static_cast<time_t>(deadline_ns / 1000000000ull);
    timeout.tv_nsec = static_cast<long>(deadline_ns % 1000000000ull);
    errno = 0;
    const long result = syscall(SYS_futex_waitv, entries.data(), static_cast<unsigned int>(count),
                                0u, &timeout, CLOCK_MONOTONIC);
    if (result >= 0) {
        if (out_error != nullptr) *out_error = 0;
        return static_cast<int>(result);
    }
    if (out_error != nullptr) *out_error = errno;
    return -1;
#else
    (void)waits;
    (void)count;
    (void)timeout_ns;
    if (out_error != nullptr) *out_error = StdErrc(std::errc::function_not_supported);
    return -1;
#endif
}

int LinuxFutexFallback(void* /*context*/, const XFutexWait* waits, uint32_t count,
                       uint64_t timeout_ns, int* out_error) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline =
        Clock::now() + std::chrono::duration_cast<Clock::duration>(
                           std::chrono::nanoseconds(timeout_ns));
    for (;;) {
        for (uint32_t i = 0; i < count; ++i) {
            if (ReadAtomicValue(waits[i].address) != waits[i].expected) {
                if (out_error != nullptr) *out_error = 0;
                return static_cast<int>(i);
            }
        }
        const Clock::time_point now = Clock::now();
        if (now >= deadline) {
            if (out_error != nullptr) *out_error = StdErrc(std::errc::timed_out);
            return -1;
        }
        uint64_t remaining_ns =
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now)
                                      .count());
        uint64_t slice_ns = std::min<uint64_t>(remaining_ns, 1000000ull);
        if (slice_ns == 0) slice_ns = 1;
        struct timespec slice {};
        slice.tv_sec = static_cast<time_t>(slice_ns / 1000000000ull);
        slice.tv_nsec = static_cast<long>(slice_ns % 1000000000ull);
#if defined(SYS_futex)
        const uint32_t first_value = ReadAtomicValue(waits[0].address);
        errno = 0;
        (void)syscall(SYS_futex, waits[0].address, FUTEX_WAIT, first_value, &slice, nullptr, 0);
#else
        std::this_thread::sleep_for(std::chrono::nanoseconds(slice_ns));
#endif
    }
}

#endif

uint32_t FirstChangedIndex(const XFutexWait* waits, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        if (ReadAtomicValue(waits[i].address) != waits[i].expected) return i;
    }
    return 0;
}

XFutexWaitResult TranslateWaitvResult(int return_code, int error, bool used_fallback,
                                      const XFutexWait* waits, uint32_t count) {
    XFutexWaitResult result;
    result.used_fallback = used_fallback;
    if (return_code >= 0) {
        result.status = XFutexWaitStatus::Woken;
        result.index = static_cast<uint32_t>(return_code);
        result.error = 0;
        return result;
    }
    result.error = error;
    if (error == StdErrc(std::errc::timed_out)) {
        result.status = XFutexWaitStatus::TimedOut;
    } else if (error == StdErrc(std::errc::resource_unavailable_try_again)) {
        result.status = XFutexWaitStatus::ValueChanged;
        result.index = FirstChangedIndex(waits, count);
    } else if (error == StdErrc(std::errc::function_not_supported)) {
        result.status = XFutexWaitStatus::Unsupported;
    } else {
        result.status = XFutexWaitStatus::Error;
    }
    return result;
}

}  // namespace

XFutexWaitvOps HostFutexWaitvOps() {
    XFutexWaitvOps ops;
#if defined(__linux__)
    ops.context = nullptr;
    ops.waitv = &LinuxFutexWaitv;
    ops.fallback = &LinuxFutexFallback;
#endif
    return ops;
}

XFutexWaitResult FutexWaitMultiple(const XFutexWait* waits, uint32_t count, uint64_t timeout_ns,
                                   const XFutexWaitvOps& ops) {
    XFutexWaitResult result;
    if (waits == nullptr || count == 0 || count > kXFutexWaitvMax) {
        result.status = XFutexWaitStatus::Error;
        result.error = StdErrc(std::errc::invalid_argument);
        return result;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (waits[i].address == nullptr) {
            result.status = XFutexWaitStatus::Error;
            result.error = StdErrc(std::errc::invalid_argument);
            return result;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (ReadAtomicValue(waits[i].address) != waits[i].expected) {
            result.status = XFutexWaitStatus::ValueChanged;
            result.index = i;
            result.error = StdErrc(std::errc::resource_unavailable_try_again);
            return result;
        }
    }
    if (timeout_ns == 0) {
        result.status = XFutexWaitStatus::TimedOut;
        result.error = StdErrc(std::errc::timed_out);
        return result;
    }

    if (ops.waitv != nullptr) {
        int error = 0;
        const int return_code = ops.waitv(ops.context, waits, count, timeout_ns, &error);
        const bool unsupported =
            return_code < 0 && error == StdErrc(std::errc::function_not_supported);
        if (!unsupported) return TranslateWaitvResult(return_code, error, false, waits, count);
        if (ops.fallback != nullptr) {
            error = 0;
            const int fallback_code = ops.fallback(ops.context, waits, count, timeout_ns, &error);
            return TranslateWaitvResult(fallback_code, error, true, waits, count);
        }
        result.status = XFutexWaitStatus::Unsupported;
        result.error = StdErrc(std::errc::function_not_supported);
        return result;
    }
    if (ops.fallback != nullptr) {
        int error = 0;
        const int fallback_code = ops.fallback(ops.context, waits, count, timeout_ns, &error);
        return TranslateWaitvResult(fallback_code, error, true, waits, count);
    }
    result.status = XFutexWaitStatus::Unsupported;
    result.error = StdErrc(std::errc::function_not_supported);
    return result;
}

}  // namespace blackwall
