// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Guest TLS slot-0 redirection.
//
// Guest code reaches its thread-local storage through the host's TLS array:
// `mov reg, gs:[0x58]` loads the array pointer, and the next instruction indexes
// it with the image's `_tls_index`. An executable image's own `_tls_index` is 0,
// so the title reads slot 0 of that array - the slot the host's CRT and the C++
// runtime (MSVCP140's `_Mtx_lock`, the CRT's static-init epoch) keep their own
// block in. Writing guest TLS into slot 0 therefore corrupts host state on every
// thread, which is exactly the failure this redirection removes.
//
// Instead of shadowing slot 0, every `mov reg, gs:[0x58]` in the image's
// executable sections is rewritten to `call <thunk>`; the thunk loads the
// calling thread's guest TLS array (see guest::GuestTlsArrayForCurrentThread,
// whose slot 0 and guest index point at the guest block) into the register the
// original instruction wrote, and returns. The host's array and its slot 0 are
// never touched, so guest and host TLS coexist on any thread, including the
// worker threads a title creates after the image is mapped.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {

// One `mov r64, gs:[0x58]` found in an executable range.
struct TlsArrayLoadSite {
    uint32_t offset = 0;          // byte offset of the instruction inside the range
    uint8_t target_register = 0;  // 0 = rax ... 15 = r15
};

// Finds every `mov r64, gs:[0x58]` in [code, code + size). `out` may be null to
// only count. The scan is a byte walk, so a pattern that starts past the end of
// a range is not a site and is not counted.
size_t FindTlsArrayLoads(const uint8_t* code, size_t size, std::vector<TlsArrayLoadSite>* out);

// An image range the scan may rewrite.
struct TlsCodeRange {
    const uint8_t* start = nullptr;
    size_t size = 0;
};

// Decodes a mapped PE32+ image's `.pdata` exception directory
// (IMAGE_DIRECTORY_ENTRY_EXCEPTION) into its RUNTIME_FUNCTION ranges. Entries
// with an empty range or a range outside [image, image + image_size) are
// skipped. Returns the number of ranges decoded; `out` may be null to count.
size_t DecodeRuntimeFunctionRanges(const uint8_t* image, size_t image_size,
                                   std::vector<TlsCodeRange>* out);

// Finds every `mov r64, gs:[0x58]` inside the given function ranges of `image`,
// rather than in every byte of a section. Each site offset is relative to
// `image`. Ranges outside the image are skipped.
size_t FindTlsArrayLoadsInFunctions(const uint8_t* image, size_t image_size,
                                    const std::vector<TlsCodeRange>& functions,
                                    std::vector<TlsArrayLoadSite>* out);

// How one image's redirection scans and rewrites its code.
struct TlsSlot0Options {
    // Restrict the scan to decoded `.pdata` RUNTIME_FUNCTION ranges when the
    // image has them, so inline data and jump tables are never mistaken for a
    // code boundary.
    bool use_pdata = true;
    // Elide a `gs:[0x58]` load whose target register already holds the thread's
    // guest TLS array pointer along the function's straight-line dominance.
    bool elide_redundant_loads = false;
};

// What one image's redirection found and changed.
struct TlsSlot0Stats {
    size_t sites_found = 0;
    size_t sites_patched = 0;
    size_t sites_elided = 0;
    size_t functions_scanned = 0;
    bool thunks_allocated = false;
};

// The redirection of one mapped image. Install() rewrites the image's
// `gs:[0x58]` loads; Remove() puts the original bytes back and releases the
// thunk page. Both are safe to call twice and safe when nothing was installed.
class TlsSlot0Redirect {
public:
    TlsSlot0Redirect() = default;
    ~TlsSlot0Redirect();

    TlsSlot0Redirect(const TlsSlot0Redirect&) = delete;
    TlsSlot0Redirect& operator=(const TlsSlot0Redirect&) = delete;

    // `[image_base, image_base + image_size)` is the image the ranges belong to;
    // it is only used to place the thunk page within a 32-bit call of the patched
    // instructions. Fails with Unsupported when no thunk page can be placed near
    // the image; a range that contains no `gs:[0x58]` load is not an error.
    Status Install(uint8_t* image_base, uint32_t image_size,
                   const std::vector<TlsCodeRange>& ranges,
                   const TlsSlot0Options& options = TlsSlot0Options{});

    void Remove();

    bool IsInstalled() const noexcept { return !patched_.empty(); }
    const TlsSlot0Stats& Stats() const noexcept { return stats_; }
    // Address of the generated thunk page, for a report or a test. Null when
    // nothing was installed.
    void* ThunkPage() const noexcept { return thunks_; }

private:
    struct PatchedSite {
        uint8_t* address = nullptr;
        uint8_t original[9] = {};
    };

    void* thunks_ = nullptr;
    void* thunk_table_ = nullptr;
    std::vector<PatchedSite> patched_;
    TlsSlot0Stats stats_;
};

}  // namespace blackwall
