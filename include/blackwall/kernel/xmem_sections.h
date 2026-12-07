// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace blackwall {

// Where the console's physical memory lives on the host.
//
// A console title treats its physical memory as one pool the CPU and the GPU
// both read. The host backs that pool with sections: a pagefile-backed
// section by default, because it needs no file and disappears with the
// process, and a file-backed section when the title's physical memory is
// larger than the pagefile can serve or when its bytes have to survive being
// trimmed. The choice is a runtime one, so a run can be made with either
// backing without a rebuild.
//
// The dirty-page watch is the other half. The host's `MEM_WRITE_WATCH` is
// refused for a section view (VirtualAlloc owns that flag, and a view of a
// section is not an allocation), so a title's writes through an aliased
// physical page are invisible to `GetWriteWatch`. With the watch enabled the
// views of physical pages are mapped read-only and a write faults into a
// vectored exception handler that records the page and lets the write
// continue, which is the same "what changed since the last time I asked"
// answer `MEM_WRITE_WATCH` gives for private memory.
struct XMemSectionOptions {
    // The sections that back a physical region are files in `directory`
    // rather than pagefile-backed sections.
    bool file_backed_sections = false;
    // Where those files live. Empty selects the system temporary directory.
    std::string directory;
    // Track the writes through the views of physical pages with a read-only
    // exception handler, so a caller can ask which pages the title wrote.
    bool dirty_page_tracking = false;
};

// The options a run asked for on the command line, read from the environment:
//
//   BLACKWALL_XMEM_SECTION_DIR=<path>  file-backed sections in that directory
//   BLACKWALL_XMEM_FILEBACKED=0|1     turn file-backed sections off or on
//                                     (a directory alone turns them on)
//   BLACKWALL_XMEM_VEH_WATCH=0|1      turn the read-only dirty-page watch on
//
// The default is the pagefile-backed, unwatched behaviour, so a host without
// a usable directory behaves exactly as before. An unusable directory is not
// silently replaced by the temporary one: the option stays on and the section
// call fails, because a run that asked for file-backed memory and got the
// pagefile would be measuring something else.
XMemSectionOptions XMemSectionOptionsFromEnvironment();

// The name of the backing the options select, for a log or a test.
const char* XMemSectionBackingName(const XMemSectionOptions& options) noexcept;

}  // namespace blackwall
