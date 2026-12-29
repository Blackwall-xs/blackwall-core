// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/title_thread_attach.h"

#include "blackwall/core/thread_priority.h"
#include "blackwall/loader/thread_lifecycle.h"
#include "guest_modules.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace blackwall::loader {
namespace {

// DLL_THREAD_ATTACH and DLL_THREAD_DETACH, as the loader passes them.
constexpr uint32_t kThreadAttachReason = 2;
constexpr uint32_t kThreadDetachReason = 3;

struct RegisteredDll {
    void* image_base = nullptr;
    void* dll_main = nullptr;  // BOOL(WINAPI*)(HINSTANCE, DWORD, LPVOID)
};

// Copy-on-write registry: writers replace the whole vector under the mutex,
// readers on the TLS-callback path load the snapshot and never lock. The
// callback runs inside the host loader lock, so the reader side must not
// touch it.
std::mutex& RegistryMutex() {
    static std::mutex m;
    return m;
}

std::atomic<std::shared_ptr<const std::vector<RegisteredDll>>>& Snapshot() {
    static std::atomic<std::shared_ptr<const std::vector<RegisteredDll>>> snapshot{
        std::make_shared<const std::vector<RegisteredDll>>()};
    return snapshot;
}

std::atomic<uint64_t> g_forwarded_attach{0};
std::atomic<uint64_t> g_forwarded_detach{0};

}  // namespace

bool RegisterThreadAttachDll(void* image_base, void* dll_main) {
    if (image_base == nullptr || dll_main == nullptr) {
        return false;
    }
    std::vector<RegisteredDll> next;
    {
        std::lock_guard<std::mutex> lock(RegistryMutex());
        const auto current = Snapshot().load(std::memory_order_acquire);
        next = *current;
        const auto existing = std::find_if(
            next.begin(), next.end(),
            [&](const RegisteredDll& entry) { return entry.image_base == image_base; });
        if (existing != next.end()) {
            existing->dll_main = dll_main;
        } else {
            next.push_back(RegisteredDll{image_base, dll_main});
        }
        // The store happens under the mutex: two concurrent writers each
        // copy the snapshot and modify their own copy, and a store outside
        // the mutex would let the second writer's copy overwrite the first
        // writer's entry. Readers still never lock.
        Snapshot().store(std::make_shared<const std::vector<RegisteredDll>>(std::move(next)),
                         std::memory_order_release);
    }
    return true;
}

void UnregisterThreadAttachDll(void* image_base) {
    {
        std::lock_guard<std::mutex> lock(RegistryMutex());
        const auto current = Snapshot().load(std::memory_order_acquire);
        if (std::none_of(current->begin(), current->end(), [&](const RegisteredDll& entry) {
                return entry.image_base == image_base;
            })) {
            return;
        }
        std::vector<RegisteredDll> next;
        next.reserve(current->size());
        for (const auto& entry : *current) {
            if (entry.image_base != image_base) {
                next.push_back(entry);
            }
        }
        Snapshot().store(std::make_shared<const std::vector<RegisteredDll>>(std::move(next)),
                         std::memory_order_release);
    }
}

size_t RegisteredThreadAttachDllCount() {
    return Snapshot().load(std::memory_order_acquire)->size();
}

void ForwardThreadEventToTitleDlls(uint32_t reason) {
    if (reason != kThreadAttachReason && reason != kThreadDetachReason) {
        return;
    }
    // Issue #1205: a title thread that attaches above its host class ceiling is
    // lowered once before any guest code runs on it. The call is a no-op on a
    // non-clamping host, for the switch off, and for a thread the runner itself
    // raised or a recording thread.
    if (reason == kThreadAttachReason) {
        (void)ApplyTitleThreadPriorityCeilingToCurrentThread();
    }
    // Guest images with TLS callbacks subscribe to the lifecycle registry; the
    // runner's TLS callback is the one delivery path that reaches them even
    // though their carrier modules are not known to the title DLL registry.
    ThreadLifecycleDispatch::Instance().Dispatch(reason == kThreadAttachReason
                                                     ? ThreadLifecycleEvent::Attach
                                                     : ThreadLifecycleEvent::Detach);
#if defined(_WIN32)
    const auto current = Snapshot().load(std::memory_order_acquire);
    using DllMainFn = int(__stdcall*)(void*, uint32_t, void*);
    for (const auto& entry : *current) {
        const auto main = reinterpret_cast<DllMainFn>(entry.dll_main);
        if (main != nullptr) {
            // The loader ignores a thread notification's return value.
            (void)main(entry.image_base, reason, nullptr);
        }
    }
    if (reason == kThreadAttachReason) {
        g_forwarded_attach.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_forwarded_detach.fetch_add(1, std::memory_order_relaxed);
        // This callback sits in .CRT$XLX, after the CRT's thread_local
        // destructor pass. Guest detach code reads the guest TLS array, so free
        // it only now, once no guest callback can still touch it.
        guest::ReleaseGuestTlsArraysForCurrentThread();
    }
#endif
}

extern "C" void BLACKWALL_TLS_CALLBACK_API TitleThreadAttachCallback(void* instance,
                                                                     uint32_t reason,
                                                                     void* reserved) {
    (void)instance;
    (void)reserved;
    if (reason != kThreadAttachReason && reason != kThreadDetachReason) {
        return;
    }
    ForwardThreadEventToTitleDlls(reason);
}

uint64_t ForwardedAttachCount() {
    return g_forwarded_attach.load(std::memory_order_relaxed);
}

uint64_t ForwardedDetachCount() {
    return g_forwarded_detach.load(std::memory_order_relaxed);
}

uint64_t TitleThreadPriorityClampedCount() {
    return TitleThreadPriorityClampStatsSnapshot().clamped;
}

// The `.CRT$XLX` placement: the linker collects this section into the
// process TLS callback array when the TLS directory is emitted, and the
// `/INCLUDE:_tls_used` directive keeps that directory even though the
// runner has no thread-local data of its own. MSVC only - the other
// toolchains keep the carrier-DLL delivery path this process already has,
// and no platform this repository builds on CI lacks MSVC.
#if defined(_WIN32) && defined(_MSC_VER)
#pragma section(".CRT$XLX", long, read)
extern "C" __declspec(allocate(".CRT$XLX")) const PIMAGE_TLS_CALLBACK
    kBlackwallTitleThreadAttachEntry =
        reinterpret_cast<PIMAGE_TLS_CALLBACK>(&TitleThreadAttachCallback);
#pragma comment(linker, "/INCLUDE:_tls_used")
#endif

}  // namespace blackwall::loader
