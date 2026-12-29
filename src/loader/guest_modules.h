// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Loader services a manually mapped guest image needs from the host process:
// Windows-managed implicit TLS, a registry of guest modules for the module
// queries the OS loader cannot answer, and import overrides built on it.

#include <cstddef>
#include <cstdint>
#include <string>

#if defined(_WIN32)
#  include <windows.h>
#endif

#include "blackwall/core/status.h"

namespace blackwall {
namespace guest {

struct TlsBinding {
    void* helper_module = nullptr;  // generated carrier DLL that owns the TLS index
    std::wstring helper_path;
    uint32_t index = 0;
    int slot = -1;
};

// Gives the image at `image_base` real implicit TLS. `tls_directory` points at its
// IMAGE_TLS_DIRECTORY64 inside the mapped (and relocated) image. The image's index
// variable is patched, so the page holding it must still be writable.
// is_exe: also point TLS slot 0 of every thread at the image block, because
// executables are compiled to read slot 0 without consulting _tls_index.
Status AttachTls(uint8_t* image_base, const void* tls_directory, bool is_exe, TlsBinding* out,
                 uint32_t image_size = 0);
// Lets new and exiting threads run the image's TLS callbacks. Call once the
// image is executable and its process-attach callbacks have run.
void EnableTlsCallbacks(TlsBinding* binding);
void DetachTls(TlsBinding* binding);

void RegisterModule(uint8_t* base, uint32_t size, const std::string& path, bool is_exe);
void UnregisterModule(uint8_t* base);

// Records what mapping did about the image's exception function table: the
// RUNTIME_FUNCTION array and whether `RtlAddFunctionTable` accepted it. The
// guest C++ throw hook re-reads this as a safety net for an image whose
// table mapping did not register.
void SetModuleUnwindState(void* image_base, void* runtime_functions, uint32_t count,
                          bool registered);

// True when the image containing `pc` unwinds: its function table is
// registered with the OS unwinder, or the image carries no exception
// directory at all. Registers a table that mapping skipped (bounded PE
// reads, the directory validated against the image size). False when no
// guest module contains `pc`.
bool EnsureModuleUnwindRegistered(const void* pc);

// Deletes the exception function table recorded for the image, when one is
// recorded and it is not the table `mapping_table` names (the caller deletes
// that one itself). A table the safety net registered on demand is named
// nowhere else, and one left registered over released memory outlives the
// image it describes.
void RemoveModuleUnwindTable(void* image_base, void* mapping_table);

// How many guest modules are registered right now, and how many implicit TLS
// slots are held for them. Both drop back to zero when every mapped image has
// been unmapped; a non-zero count after a teardown is a leaked registration
// that names freed memory.
size_t RegisteredModuleCount();
size_t ActiveTlsSlotCount();

// Base of the guest module containing `address`, or null.
void* FindModuleBase(const void* address);

// What the guest registry knows about the module containing `address`: its base,
// its size, the path it was mapped from and whether it is the title's
// executable. False when no registered module contains the address.
struct ModuleDescription {
    void* base = nullptr;
    uint32_t size = 0;
    std::string path;
    bool is_exe = false;
};
bool DescribeModule(const void* address, ModuleDescription* out);

// Issue #774: the same description copied into fixed buffers, for the
// allocation-free crash path. Takes the registry lock without waiting: a thread
// that faulted while holding it gets false instead of a deadlock.
struct FixedModuleDescription {
    void* base = nullptr;
    uint32_t size = 0;
    char path[260] = {};
    bool is_exe = false;
};
bool DescribeModuleFixed(const void* address, FixedModuleDescription* out);

// Replacement for a host import the guest (or a host CRT acting for it) must not
// call directly. `target_dll_lower` is the resolved host DLL name in lower case.
void* LookupImportOverride(const std::string& target_dll_lower, const std::string& symbol);

#if defined(_WIN32)
// Guest window-title overrides so a guest-created or guest-updated host window
// displays Blackwall's own title instead of the guest's internal window name.
HWND WINAPI GuestCreateWindowExW(DWORD ex_style, LPCWSTR class_name, LPCWSTR window_name,
                                 DWORD style, int x, int y, int width, int height,
                                 HWND parent, HMENU menu, HINSTANCE instance, LPVOID param);
int WINAPI GuestSetWindowTextA(HWND window, LPCSTR text);
int WINAPI GuestSetWindowTextW(HWND window, LPCWSTR text);
#endif

// The console-shape VirtualFree: a release with a nonzero size
// and console bits is the placeholder-split/decommit shape the console
// answers with, which the host rejects. Both the routed import and the HLE
// kernel32!VirtualFree answer go through this shape. Nonzero when the console
// answer is success.
int GuestVirtualFreeShape(void* lpAddress, size_t dwSize, uint32_t dwFreeType);

// The guest's own view of `gs:[0x58]` for the calling thread: an array whose
// slot 0 and whose slot for every attached guest image point at that image's
// block for this thread, and whose other slots mirror the host's. A title that
// reads TLS slot 0 directly (every executable does) reaches guest memory through
// it while the host's slot 0 is left alone. Null only when this thread has no
// TLS array at all; the array is built once per thread and thread and remains
// valid until the thread exits.
void* GuestTlsArrayForCurrentThread();
// The same view for the guest module containing `guest_rip`. Executables that
// take over slot 0 each keep their own slot-0 block, so the array is replayed
// per module range instead of letting one global slot-0 block answer for all
// of them. An unknown or zero RIP uses the shared fallback array.
void* GuestTlsArrayForCurrentThread(uintptr_t guest_rip);
// Frees the calling thread's guest TLS arrays. Called from the runner's
// thread-detach TLS callback after guest DllMain and TLS callbacks have run;
// those callbacks still read the guest TLS array, so it must outlive the
// thread_local destructor pass that runs before the callback.
void ReleaseGuestTlsArraysForCurrentThread();
// Issue #1066 test seam: fills the calling thread's guest TLS array from
// `host_array` as if `committed_slots` entries of it were committed, without
// querying the TEB. Used to drive the late-growing host TLS array path.
void* GuestTlsArrayFromHostArrayForTest(void** host_array, size_t committed_slots);

// Looks an export up in a PE32+ image held in memory: name or ordinal, with the
// export directory, its three tables and every name bounded inside
// [image, image + image_size). A forwarder export (its "address" is a string in
// the export directory) is not followed and reports nullptr. This is what
// answers GetProcAddress for a manually mapped module, which the host loader
// knows nothing about.
void* FindExportInImage(const uint8_t* image, size_t image_size, const char* name,
                        uint16_t ordinal, bool by_ordinal);

// `GetProcAddress`, answered from the guest registry first: a module handle the
// registry owns is looked up in its mapped image, and anything else - a host
// module, a data-file handle - is passed to the host's own function.
void* GuestGetProcAddress(void* module, const char* name);

// Redirects `RtlPcToFileHeader` in the import table of a host module, so MSVC C++
// exception throw info inside guest images resolves to the guest's base.
void PatchHostModuleForGuests(void* host_module);

}  // namespace guest
}  // namespace blackwall
