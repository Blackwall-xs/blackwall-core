// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <string>

#include "blackwall/core/status.h"
#include "blackwall/kernel/xmem_sections.h"

namespace blackwall::detail {

// One section that backs physical memory: the handle the views are mapped
// from and, when the run asked for file-backed sections, the file that holds
// the bytes (empty for a pagefile-backed section).
struct XMemSectionBacking {
    void* section = nullptr;
    std::string path;
};

// Makes a section of exactly `bytes`. The handle is owned by the caller and is
// what `MapViewOfFile3`/`MapViewOfFile` are given; `path` is the file behind
// it when the options select file-backed sections, and stays empty otherwise.
Status CreateSectionBacking(size_t bytes, const XMemSectionOptions& options,
                            XMemSectionBacking& out);

// Closes the section. A file-backed section's file is deleted with it, so a
// cluster that is freed gives its space back to the host and not only to the
// process.
void CloseSectionBacking(XMemSectionBacking& backing) noexcept;

}  // namespace blackwall::detail
