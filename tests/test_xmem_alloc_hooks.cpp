// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The runner binds a title's own allocators: a title that exports the GDK
// `__XMemAllocationHooks__` table (two function pointers) has that pair bound
// through `xgameruntime.dll!XMemSetAllocationHooks` for as long as the guest
// runs, and the runner's own defaults are back in charge on the way out.
//
// The title here is the iat_probe package, which exports the table; the pair
// the loader reads must be the one the shim holds while the guard lives, and
// the defaults again once it is gone. A title without the export resolves
// nothing and binds nothing.

#include "sx_check.h"

#include "blackwall/loader/pe_mapper.h"
#include "blackwall/runtime/xmem_alloc_hooks.h"

#include <windows.h>

#include <filesystem>
#include <iostream>
#include <string>

namespace {

using SetHooksFn = int32_t(__stdcall*)(void* alloc, void* free_fn);
using GetHooksFn = int32_t(__stdcall*)(void** alloc, void** free_fn);

}  // namespace

int main() {
    const std::filesystem::path build_dir = BLACKWALL_BINARY_DIR;
    const std::filesystem::path probe_dir = build_dir / "packages" / "iat_probe";
    const std::filesystem::path probe_dll = probe_dir / "iat_probe.dll";
    SX_REQUIRE(std::filesystem::exists(probe_dll));

    // The shim comes in through the loader helper's own search, so the CMake
    // links stay untouched; the test only needs it for what the shim reports.
    HMODULE xgr = LoadLibraryW((build_dir / L"xgameruntime.dll").c_str());
    if (!xgr) xgr = LoadLibraryW(L"xgameruntime.dll");
    SX_REQUIRE(xgr != nullptr);
    const auto set_hooks =
        reinterpret_cast<SetHooksFn>(GetProcAddress(xgr, "XMemSetAllocationHooks"));
    const auto get_hooks =
        reinterpret_cast<GetHooksFn>(GetProcAddress(xgr, "XMemGetAllocationHooks"));
    const auto default_alloc =
        reinterpret_cast<void*>(GetProcAddress(xgr, "XMemAllocDefault"));
    SX_REQUIRE(set_hooks != nullptr && get_hooks != nullptr);
    SX_REQUIRE(default_alloc != nullptr);

    // 1. A title without the export resolves nothing. The title image that does
    //    carry it is mapped with the loader's own machinery, relocations
    //    included, since the table holds absolute pointers.
    blackwall::DllRedirectionTable redirects;
    blackwall::HleSymbolRegistry hle_registry;
    blackwall::PeMapOptions opts;
    opts.force_relocate = true;
    opts.auto_stub_missing = true;
    opts.shim_directory = build_dir.string();
    opts.title_module_directory = probe_dir.string();

    blackwall::MappedPeImage no_hooks_image;
    const std::filesystem::path rt_exe =
        build_dir / "packages" / "rt_showcase" / "rt_showcase.exe";
    SX_REQUIRE(std::filesystem::exists(rt_exe));
    SX_REQUIRE(no_hooks_image.MapFile(rt_exe.string(), redirects, hle_registry, opts).ok());
    blackwall::runtime::XmemHookTable none{};
    SX_REQUIRE(!blackwall::runtime::ResolveTitleXmemHooks(no_hooks_image, &none));
    SX_REQUIRE(none.alloc_func == nullptr && none.free_func == nullptr);

    blackwall::MappedPeImage mapped;
    SX_REQUIRE(mapped.MapFile(probe_dll.string(), redirects, hle_registry, opts).ok());

    // 2. The export resolves to the title's own two function pointers.
    blackwall::runtime::XmemHookTable table{};
    SX_REQUIRE(blackwall::runtime::ResolveTitleXmemHooks(mapped, &table));
    SX_REQUIRE(table.alloc_func != nullptr && table.free_func != nullptr);
    SX_REQUIRE(table.alloc_func != table.free_func);

    // 3. The runner's own allocator is in charge before the bind.
    void* alloc = nullptr;
    void* free_fn = nullptr;
    SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
    SX_REQUIRE(alloc == default_alloc);

    // 4. Bind, and the shim holds the title's pair.
    std::string note;
    SX_REQUIRE(blackwall::runtime::BindXmemHooks(table, build_dir.string(), &note));
    SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
    SX_REQUIRE(alloc == table.alloc_func);
    SX_REQUIRE(free_fn == table.free_func);

    // 5. A reset of (nullptr, nullptr) hands the runner's defaults back.
    blackwall::runtime::ResetXmemHooks(build_dir.string(), &note);
    SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
    SX_REQUIRE(alloc == default_alloc);

    // 6. The guard binds on the way in and resets on the way out.
    {
        blackwall::runtime::XmemHooksGuard guard(mapped, build_dir.string());
        SX_REQUIRE(guard.bound());
        SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
        SX_REQUIRE(alloc == table.alloc_func && free_fn == table.free_func);
    }
    SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
    SX_REQUIRE(alloc == default_alloc);

    // 7. A title without the export binds nothing and leaves the defaults.
    {
        blackwall::runtime::XmemHooksGuard absent(no_hooks_image, build_dir.string());
        SX_REQUIRE(!absent.bound());
        SX_REQUIRE(get_hooks(&alloc, &free_fn) == 0);
        SX_REQUIRE(alloc == default_alloc);
    }

    std::printf("test_xmem_alloc_hooks: all checks passed\n");
    return 0;
}
