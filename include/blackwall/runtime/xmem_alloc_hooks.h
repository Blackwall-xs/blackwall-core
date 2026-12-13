// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

#include "blackwall/loader/pe_mapper.h"

namespace blackwall::runtime {

// The export a title that installs its own graphics/pool allocators carries.
inline constexpr char kXmemAllocationHooksExport[] = "__XMemAllocationHooks__";

// The two function pointers the export table holds, read out of the image.
struct XmemHookTable {
    void* alloc_func = nullptr;
    void* free_func = nullptr;
};

// Reads the title's `__XMemAllocationHooks__` export and answers the pair of
// function pointers it carries. False when the title does not export it or the
// table is not two readable non-null pointers.
bool ResolveTitleXmemHooks(const MappedPeImage& image, XmemHookTable* out);

// Binds the pair through `xgameruntime.dll!XMemSetAllocationHooks`, loading the
// shim from `shim_dir` when the process does not have it yet. False with a
// reason in `note` when the shim or the entry point is missing or refuses.
bool BindXmemHooks(const XmemHookTable& hooks, const std::string& shim_dir,
                   std::string* note);

// Resets the hooks to (nullptr, nullptr), which puts the runner's own defaults
// back in charge.
void ResetXmemHooks(const std::string& shim_dir, std::string* note);

// Binds the title's hooks for as long as the guest runs and resets them on the
// way out, so no run leaves the title's allocator in charge of the runner's
// own memory.
class XmemHooksGuard {
 public:
    XmemHooksGuard(const MappedPeImage& image, const std::string& shim_dir);
    ~XmemHooksGuard();
    XmemHooksGuard(const XmemHooksGuard&) = delete;
    XmemHooksGuard& operator=(const XmemHooksGuard&) = delete;
    bool bound() const noexcept { return bound_; }

 private:
    std::string shim_dir_;
    bool bound_ = false;
};

}  // namespace blackwall::runtime
