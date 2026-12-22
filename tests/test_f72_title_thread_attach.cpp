// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// DLL_THREAD_ATTACH / DLL_THREAD_DETACH delivery to manually mapped title
// DLLs (F72, issue #218).
//
// What has to hold:
//   * a registered DLL hears DLL_THREAD_ATTACH and DLL_THREAD_DETACH when
//     the delivery function runs, and nothing for any other reason;
//   * registering the same image base again replaces the entry instead of
//     doubling it;
//   * an unregistered DLL hears nothing, and unregistering an unknown base
//     changes nothing;
//   * a real new thread in this process reaches a registered title DLL
//     through the runner image's own .CRT$XLX TLS callback - the delivery
//     path the loader raises on every thread start.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdio>

#include "blackwall/loader/thread_lifecycle.h"
#include "blackwall/loader/title_thread_attach.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f72-thread-attach] FAILED: %s at %s:%d\n",\
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

std::atomic<int> g_fake_attach{0};
std::atomic<int> g_fake_detach{0};

// The shape a title DLL's entry point has, standing in for one here.
BOOL WINAPI FakeDllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_THREAD_ATTACH) {
        g_fake_attach.fetch_add(1);
    } else if (reason == DLL_THREAD_DETACH) {
        g_fake_detach.fetch_add(1);
    }
    return TRUE;
}

char g_image_a[64];
char g_image_b[64];

std::atomic<int> g_lifecycle_attach{0};
std::atomic<int> g_lifecycle_detach{0};
std::atomic<void*> g_lifecycle_module{nullptr};
std::atomic<uint32_t> g_lifecycle_reason{0};
char g_lifecycle_image[64];

void LifecycleCallback(void* module, uint32_t reason, void*) {
    g_lifecycle_module.store(module);
    g_lifecycle_reason.store(reason);
    if (reason == DLL_THREAD_ATTACH) {
        g_lifecycle_attach.fetch_add(1);
    } else if (reason == DLL_THREAD_DETACH) {
        g_lifecycle_detach.fetch_add(1);
    }
}

}  // namespace

int main() {
    using namespace blackwall::loader;

    // 1. Registration and delivery.
    g_fake_attach = 0;
    g_fake_detach = 0;
    const uint64_t attach_before = ForwardedAttachCount();
    const uint64_t detach_before = ForwardedDetachCount();
    CHECK(RegisterThreadAttachDll(g_image_a, reinterpret_cast<void*>(&FakeDllMain)));
    CHECK(RegisteredThreadAttachDllCount() == 1);

    ForwardThreadEventToTitleDlls(DLL_THREAD_ATTACH);
    CHECK(g_fake_attach.load() == 1);
    CHECK(ForwardedAttachCount() == attach_before + 1);

    ForwardThreadEventToTitleDlls(DLL_THREAD_DETACH);
    CHECK(g_fake_detach.load() == 1);
    CHECK(ForwardedDetachCount() == detach_before + 1);

    // 2. Reasons the loader never forwards to thread callbacks are ignored.
    ForwardThreadEventToTitleDlls(DLL_PROCESS_DETACH);
    ForwardThreadEventToTitleDlls(DLL_PROCESS_ATTACH);
    ForwardThreadEventToTitleDlls(0);
    ForwardThreadEventToTitleDlls(99);
    CHECK(g_fake_attach.load() == 1);
    CHECK(g_fake_detach.load() == 1);

    // 3. Re-registering the same base replaces the entry, it does not double
    // it - a DLL whose entry point was patched in place must not hear a
    // thread event twice.
    const size_t before_replace = RegisteredThreadAttachDllCount();
    CHECK(RegisterThreadAttachDll(g_image_a, reinterpret_cast<void*>(&FakeDllMain)));
    CHECK(RegisteredThreadAttachDllCount() == before_replace);
    ForwardThreadEventToTitleDlls(DLL_THREAD_ATTACH);
    CHECK(g_fake_attach.load() == 2);
    CHECK(ForwardedAttachCount() == attach_before + 2);

    // 4. A second DLL gets its own delivery, in registration order.
    CHECK(RegisterThreadAttachDll(g_image_b, reinterpret_cast<void*>(&FakeDllMain)));
    CHECK(RegisteredThreadAttachDllCount() == before_replace + 1);
    ForwardThreadEventToTitleDlls(DLL_THREAD_ATTACH);
    CHECK(g_fake_attach.load() == 4);  // both registered entries heard it

    // 5. Unregistering removes exactly the one DLL.
    UnregisterThreadAttachDll(g_image_a);
    CHECK(RegisteredThreadAttachDllCount() == before_replace);
    const int attach_after_removal = g_fake_attach.load();
    ForwardThreadEventToTitleDlls(DLL_THREAD_ATTACH);
    CHECK(g_fake_attach.load() == attach_after_removal + 1);  // only B hears it

    // Unregistering an unknown base changes nothing.
    UnregisterThreadAttachDll(nullptr);
    UnregisterThreadAttachDll(g_image_a);
    CHECK(RegisteredThreadAttachDllCount() == before_replace);

    // 6. A real new thread: the runner image's TLS callback (the .CRT$XLX
    // entry this build places) runs inside the host loader's thread start
    // and forwards the event to the registered title DLL.
    {
        UnregisterThreadAttachDll(g_image_b);
        g_fake_attach = 0;
        CHECK(RegisterThreadAttachDll(g_image_a, reinterpret_cast<void*>(&FakeDllMain)));
        const uint64_t real_attach_before = ForwardedAttachCount();
        HANDLE thread = CreateThread(nullptr, 0,
                                     [](LPVOID) -> DWORD {
                                         Sleep(10);
                                         return 0;
                                     },
                                     nullptr, 0, nullptr);
        CHECK(thread != nullptr);
        CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
        CloseHandle(thread);
        CHECK(ForwardedAttachCount() > real_attach_before);
        CHECK(g_fake_attach.load() >= 1);
    }
    UnregisterThreadAttachDll(g_image_a);
    CHECK(RegisteredThreadAttachDllCount() == 0);

    // 7. The runner's TLS callback drives ThreadLifecycleDispatch for thread
    // attach and detach, and leaves process reasons alone.
    {
        auto& dispatch = blackwall::ThreadLifecycleDispatch::Instance();
        static const blackwall::ThreadLifecycleCallback kCallbacks[] = {&LifecycleCallback,
                                                                        nullptr};
        CHECK(dispatch.RegisterModule(g_lifecycle_image, kCallbacks, "lifecycle").ok());
        dispatch.EnableModule(g_lifecycle_image, true);
        dispatch.ResetStats();
        g_lifecycle_attach = 0;
        g_lifecycle_detach = 0;
        g_lifecycle_module = nullptr;
        g_lifecycle_reason = 0;

        TitleThreadAttachCallback(nullptr, DLL_THREAD_ATTACH, nullptr);
        CHECK(g_lifecycle_attach.load() == 1);
        CHECK(g_lifecycle_detach.load() == 0);
        CHECK(g_lifecycle_module.load() == static_cast<void*>(g_lifecycle_image));
        CHECK(g_lifecycle_reason.load() == DLL_THREAD_ATTACH);
        CHECK(dispatch.AttachDispatchCount() == 1);

        TitleThreadAttachCallback(nullptr, DLL_THREAD_DETACH, nullptr);
        CHECK(g_lifecycle_attach.load() == 1);
        CHECK(g_lifecycle_detach.load() == 1);
        CHECK(g_lifecycle_reason.load() == DLL_THREAD_DETACH);
        CHECK(dispatch.DetachDispatchCount() == 1);
        CHECK(dispatch.CallbackCount() == 2);

        TitleThreadAttachCallback(nullptr, DLL_PROCESS_ATTACH, nullptr);
        TitleThreadAttachCallback(nullptr, DLL_PROCESS_DETACH, nullptr);
        CHECK(g_lifecycle_attach.load() == 1 && g_lifecycle_detach.load() == 1);
        CHECK(dispatch.AttachDispatchCount() == 1 && dispatch.DetachDispatchCount() == 1);

        dispatch.UnregisterModule(g_lifecycle_image);
        TitleThreadAttachCallback(nullptr, DLL_THREAD_ATTACH, nullptr);
        CHECK(g_lifecycle_attach.load() == 1);
    }

    // 8. Refusals: a null base and a null entry point register nothing.
    CHECK(!RegisterThreadAttachDll(nullptr, reinterpret_cast<void*>(&FakeDllMain)));
    CHECK(!RegisterThreadAttachDll(g_image_a, nullptr));
    CHECK(RegisteredThreadAttachDllCount() == 0);

    if (g_failures != 0) {
        std::fprintf(stderr, "[f72-thread-attach] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f72-thread-attach] all checks passed\n");
    return 0;
}
