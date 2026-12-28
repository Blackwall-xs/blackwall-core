// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// DLL_THREAD_ATTACH / DLL_THREAD_DETACH delivery to manually mapped title
// DLLs.
//
// The host loader runs a loaded DLL's DllMain for every thread that starts
// or exits. A title DLL this runner mapped by hand never gets those calls:
// the loader does not know the image exists. A managed or GC-bearing runtime
// depends on them (a thread that never announces itself to the garbage
// collector is one the collector cannot stop), and plenty of native
// middleware keeps per-thread state behind DllMain too.
//
// The runner registers each mapped title DLL's entry point here after its
// `DLL_PROCESS_ATTACH` has run, and a TLS callback in the runner's own
// image - placed in `.CRT$XLX`, so the linker collects it into the process
// TLS callback array - forwards every `DLL_THREAD_ATTACH` and
// `DLL_THREAD_DETACH` the host loader raises to every registered DLL, in
// registration order.
//
// The delivery path is the same shape the thread lifecycle dispatch uses:
// readers on the hot path load a copy-on-write snapshot and never take a
// lock, because a TLS callback runs inside the host loader lock.

// TLS callbacks are stdcall; on every other platform the term is empty.
#if defined(_WIN32)
#  define BLACKWALL_TLS_CALLBACK_API __stdcall
#else
#  define BLACKWALL_TLS_CALLBACK_API
#endif

namespace blackwall::loader {

// Registers the manually mapped DLL at `image_base`, whose entry point is
// `dll_main`, for thread-attach and thread-detach delivery. Registering the
// same base twice replaces the entry. Call only after the DLL's
// `DLL_PROCESS_ATTACH` succeeded: a DLL that refused to start must not see
// threads.
bool RegisterThreadAttachDll(void* image_base, void* dll_main);

// Withdraws the registration. Call before the image is released, so a
// thread event cannot reach memory that is no longer mapped.
void UnregisterThreadAttachDll(void* image_base);

// How many title DLLs are registered right now.
size_t RegisteredThreadAttachDllCount();

// Delivers one thread event (2 = DLL_THREAD_ATTACH, 3 = DLL_THREAD_DETACH,
// as the loader passes them) to every registered DLL. This is what the
// `.CRT$XLX` TLS callback runs; tests call it directly to drive the
// registry without depending on the loader.
void ForwardThreadEventToTitleDlls(uint32_t reason);

// The TLS callback the build places in the runner image's `.CRT$XLX`
// section (MSVC; other toolchains keep the carrier-DLL path only). Testable
// directly.
extern "C" void BLACKWALL_TLS_CALLBACK_API TitleThreadAttachCallback(void* instance,
                                                                      uint32_t reason, void* reserved);

// For the report: how many thread events have been forwarded, split by
// direction.
uint64_t ForwardedAttachCount();
uint64_t ForwardedDetachCount();

// Issue #1205: how many attaching title threads were lowered to the host
// class priority ceiling.
uint64_t TitleThreadPriorityClampedCount();

}  // namespace blackwall::loader
