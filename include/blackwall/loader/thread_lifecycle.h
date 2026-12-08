// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Thread lifecycle dispatch for mapped guest modules.
//
// The host loader only sends DLL_THREAD_ATTACH and DLL_THREAD_DETACH to modules
// it loaded itself. A title mapped by this loader is not one of those, so its
// per-thread notifications have to be delivered by the runner: this module is
// the one place that knows which mapped images asked for them, and the one
// place that walks their callback arrays.
//
// Two rules come out of where a delivery happens:
//
//   * A delivery runs on the attaching or detaching thread, inside the host
//     loader lock (that is where the carrier DLL receives its notification), so
//     the dispatch path takes no lock, allocates nothing, and keeps no
//     per-thread state. The last one is not a style choice: for an executable
//     the guest's static TLS block replaces the process's TLS slot 0, so a host
//     thread_local would be written into the guest's own template.
//   * One thread event reaches a module once. The host loader already notifies
//     every mapped image through its own carrier module (see guest_modules), so
//     this module's Dispatch is for an event the runner raises itself -- a
//     thread the runner starts or tears down -- and delivers to every enabled
//     subscription, in registration order. A caller that also lets the OS
//     notification run would deliver twice; the registry is what makes that
//     visible instead of invisible.

#include <cstddef>
#include <cstdint>
#include <string>

#include "blackwall/core/status.h"

namespace blackwall {

enum class ThreadLifecycleEvent : uint32_t {
    Attach = 0,  // the thread now runs and joins the process
    Detach = 1,  // the thread is leaving the process
};

// `IMAGE_TLS_CALLBACK` without <windows.h>: the second argument carries the
// loader's DLL_THREAD_ATTACH / DLL_THREAD_DETACH reason code.
using ThreadLifecycleCallback = void (*)(void* module, uint32_t reason, void* reserved);

// DLL_THREAD_ATTACH and DLL_THREAD_DETACH, as the loader passes them.
uint32_t ThreadLifecycleReasonCode(ThreadLifecycleEvent event) noexcept;

// What one delivery did.
struct ThreadLifecycleDispatchResult {
    size_t modules = 0;            // subscribed modules the event was offered to
    size_t callbacks_invoked = 0;  // callback entries that ran
};

// The process-wide registry of mapped images that want thread notifications.
class ThreadLifecycleDispatch {
public:
    // Entries are fixed at construction: a title maps a bounded number of
    // images, and a fixed table keeps the delivery path allocation-free.
    static constexpr size_t kMaxModules = 64;

    static ThreadLifecycleDispatch& Instance();

    ThreadLifecycleDispatch(const ThreadLifecycleDispatch&) = delete;
    ThreadLifecycleDispatch& operator=(const ThreadLifecycleDispatch&) = delete;

    // Subscribes the image at `image_base`, whose `callbacks` is the image's
    // null-terminated IMAGE_TLS_DIRECTORY64::AddressOfCallBacks array. A
    // subscription starts enabled; call EnableModule to turn delivery off
    // again while the image is not yet executable. Registering the same base
    // twice replaces the entry, so a re-mapped image does not collect duplicate
    // notifications.
    Status RegisterModule(void* image_base, const ThreadLifecycleCallback* callbacks,
                          std::string name);
    void UnregisterModule(void* image_base);
    void EnableModule(void* image_base, bool enabled);
    bool Contains(void* image_base) const;
    size_t ModuleCount() const;

    // Delivers `event` to every enabled module, once per callback entry. The
    // caller owns the event: see the note above on delivering one thread event
    // exactly once.
    ThreadLifecycleDispatchResult Dispatch(ThreadLifecycleEvent event);

    uint64_t AttachDispatchCount() const noexcept;
    uint64_t DetachDispatchCount() const noexcept;
    uint64_t CallbackCount() const noexcept;
    void ResetStats();

private:
    ThreadLifecycleDispatch();
    ~ThreadLifecycleDispatch();

    struct Impl;
    Impl* impl_;
};

}  // namespace blackwall
