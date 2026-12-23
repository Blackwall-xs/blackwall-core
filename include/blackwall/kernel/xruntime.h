// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>

#include "blackwall/core/status.h"
#include "blackwall/core/types.h"

namespace blackwall {

struct XUserProfile {
    uint64_t xuid = 0;
    std::string gamertag;
    bool signed_in = false;
};

class XTaskQueueHle {
public:
    void SubmitWork(std::function<void()> fn);
    void SubmitCompletion(std::function<void()> fn);
    size_t DispatchWork(size_t max_items = 0);
    size_t DispatchCompletion(size_t max_items = 0);
    size_t PendingWorkCount() const;
    size_t PendingCompletionCount() const;

private:
    mutable std::mutex mutex_;
    std::queue<std::function<void()>> work_queue_;
    std::queue<std::function<void()>> completion_queue_;
};

class XGameRuntimeHle {
public:
    static XGameRuntimeHle& Instance();

    Status Initialize(DeviceType device_type = DeviceType::XboxScarlettAnaconda);
    void Shutdown();
    bool IsInitialized() const noexcept;

    DeviceType GetDeviceType() const noexcept;
    std::string GetConsoleOsVersion() const;

    Status SignInDefaultUser(XUserProfile& out_user);
    bool GetDefaultUser(XUserProfile& out_user) const;

    XHandle CreateTaskQueue();
    XTaskQueueHle* GetTaskQueue(XHandle handle);
    void CloseTaskQueue(XHandle handle);

private:
    XGameRuntimeHle() = default;

    mutable std::mutex mutex_;
    bool initialized_ = false;
    DeviceType device_type_ = DeviceType::XboxScarlettAnaconda;
    XUserProfile default_user_{};
    XHandle next_handle_ = 1;
    std::unordered_map<XHandle, std::unique_ptr<XTaskQueueHle>> queues_;
};

// Issue #1074: Linux SYS_futex_waitv multi-wait helper with an ENOSYS
// fallback for older kernels. The boundary rules (null waits, zero count,
// count above kXFutexWaitvMax, null address, already-changed value and zero
// timeout) are handled before the platform call and are unit-testable through
// the injectable ops table.
inline constexpr uint32_t kXFutexWaitvMax = 128;

struct XFutexWait {
    uint32_t* address = nullptr;
    uint32_t expected = 0;
};

enum class XFutexWaitStatus : uint32_t {
    Woken = 0,
    TimedOut,
    ValueChanged,
    Unsupported,
    Error,
};

struct XFutexWaitResult {
    XFutexWaitStatus status = XFutexWaitStatus::Error;
    uint32_t index = 0;
    int error = 0;
    bool used_fallback = false;
};

struct XFutexWaitvOps {
    void* context = nullptr;
    // Answers the woken waiter index on success, or -1 with the host error in
    // out_error. A null callback means the platform has no waitv call.
    int (*waitv)(void* context, const XFutexWait* waits, uint32_t count, uint64_t timeout_ns,
                 int* out_error) = nullptr;
    // ENOSYS fallback for a kernel without SYS_futex_waitv. Same return shape.
    int (*fallback)(void* context, const XFutexWait* waits, uint32_t count, uint64_t timeout_ns,
                    int* out_error) = nullptr;
};

XFutexWaitvOps HostFutexWaitvOps();
XFutexWaitResult FutexWaitMultiple(const XFutexWait* waits, uint32_t count, uint64_t timeout_ns,
                                   const XFutexWaitvOps& ops);

}  // namespace blackwall
