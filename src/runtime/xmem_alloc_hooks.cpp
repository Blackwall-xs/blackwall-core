// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/xmem_alloc_hooks.h"

#include <cstdint>
#include <cstdio>
#include <iostream>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall::runtime {
namespace {

#if defined(_WIN32)

using SetHooksFn = int32_t(STDMETHODCALLTYPE*)(void* alloc_func, void* free_func);
using GetHooksFn = int32_t(STDMETHODCALLTYPE*)(void** alloc_func, void** free_func);

// True when the host has the page committed and readable, so reading the two
// pointers the export names cannot fault. A table that straddles a page
// boundary is checked at both of its halves.
bool IsReadable(const void* address) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(address, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    constexpr DWORD kUnreadable = PAGE_NOACCESS | PAGE_GUARD;
    return (mbi.Protect & kUnreadable) == 0;
}

// Reads the two function pointers the export table carries. False unless both
// are readable non-null addresses, which is the only shape a usable table has.
bool ReadHookTable(void* table, void** out_alloc, void** out_free) {
    if (!table || !IsReadable(table) ||
        !IsReadable(static_cast<const char*>(table) + sizeof(void*) * 2 - 1)) {
        return false;
    }
    const auto* slots = static_cast<void* const*>(table);
    void* alloc_func = slots[0];
    void* free_func = slots[1];
    if (!alloc_func || !free_func || !IsReadable(alloc_func) || !IsReadable(free_func)) {
        return false;
    }
    *out_alloc = alloc_func;
    *out_free = free_func;
    return true;
}

// Loads the shim's module: the one the process already has, else the copy in
// the shim directory the run was given.
HMODULE LoadXgameruntime(const std::string& shim_dir) {
    if (HMODULE loaded = GetModuleHandleW(L"xgameruntime.dll")) {
        return loaded;
    }
    if (!shim_dir.empty()) {
        const std::wstring dir(shim_dir.begin(), shim_dir.end());
        if (HMODULE from_dir = LoadLibraryW((dir + L"\\xgameruntime.dll").c_str())) {
            return from_dir;
        }
    }
    return LoadLibraryW(L"xgameruntime.dll");
}

// Binds one pair, or the (nullptr, nullptr) reset, through the shim's
// XMemSetAllocationHooks. False with a reason when the shim or the entry point
// is missing or refuses the pair.
bool CallSetHooks(const std::string& shim_dir, void* alloc_func, void* free_func,
                  std::string* note) {
    HMODULE module = LoadXgameruntime(shim_dir);
    if (!module) {
        if (note) *note = "xgameruntime.dll is not loaded";
        return false;
    }
    const auto set_hooks =
        reinterpret_cast<SetHooksFn>(GetProcAddress(module, "XMemSetAllocationHooks"));
    if (!set_hooks) {
        if (note) *note = "XMemSetAllocationHooks is missing from xgameruntime.dll";
        return false;
    }
    const int32_t result = set_hooks(alloc_func, free_func);
    if (result != 0) {
        if (note) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "XMemSetAllocationHooks returned 0x%08x",
                          static_cast<uint32_t>(result));
            *note = buf;
        }
        return false;
    }
    return true;
}

#endif  // defined(_WIN32)

}  // namespace

bool ResolveTitleXmemHooks(const MappedPeImage& image, XmemHookTable* out) {
#if defined(_WIN32)
    if (!out || !image.IsMapped()) return false;
    void* table = image.GetExportAddress(kXmemAllocationHooksExport);
    void* alloc_func = nullptr;
    void* free_func = nullptr;
    if (!table || !ReadHookTable(table, &alloc_func, &free_func)) return false;
    out->alloc_func = alloc_func;
    out->free_func = free_func;
    return true;
#else
    (void)image;
    (void)out;
    return false;
#endif
}

bool BindXmemHooks(const XmemHookTable& hooks, const std::string& shim_dir,
                   std::string* note) {
#if defined(_WIN32)
    if (!hooks.alloc_func || !hooks.free_func) {
        if (note) *note = "no hook pair to bind";
        return false;
    }
    return CallSetHooks(shim_dir, hooks.alloc_func, hooks.free_func, note);
#else
    (void)hooks;
    (void)shim_dir;
    (void)note;
    return false;
#endif
}

void ResetXmemHooks(const std::string& shim_dir, std::string* note) {
#if defined(_WIN32)
    CallSetHooks(shim_dir, nullptr, nullptr, note);
#else
    (void)shim_dir;
    (void)note;
#endif
}

#if defined(_WIN32)
XmemHooksGuard::XmemHooksGuard(const MappedPeImage& image, const std::string& shim_dir)
    : shim_dir_(shim_dir) {
    XmemHookTable table{};
    if (ResolveTitleXmemHooks(image, &table)) {
        std::string note;
        bound_ = BindXmemHooks(table, shim_dir_, &note);
        if (!bound_ && !note.empty()) {
            std::cerr << "[Blackwall][loader] Title __XMemAllocationHooks__ not bound: "
                      << note << std::endl;
        }
    }
}

XmemHooksGuard::~XmemHooksGuard() {
    if (!bound_) return;
    std::string note;
    ResetXmemHooks(shim_dir_, &note);
    if (!note.empty()) {
        std::cerr << "[Blackwall][loader] Title __XMemAllocationHooks__ not reset: "
                  << note << std::endl;
    }
}
#else
XmemHooksGuard::XmemHooksGuard(const MappedPeImage&, const std::string&) = default;
XmemHooksGuard::~XmemHooksGuard() = default;
#endif

}  // namespace blackwall::runtime
