// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F71 - XMem dynamic section promotion.
//
// The identity mapping backs every guest page with a view of the page store's
// own per-cluster sections. `ID3D12Device3::OpenExistingHeapFromAddress` opens
// a heap over such a range whole (rung 3 of ADR 0004), but the heap it opens
// is `SHARED_CROSS_ADAPTER` and closed to a second open, and a range the host
// refuses is served by a staging copy. There is a third way: promote the span
// into a dedicated section of its own - `CreateFileMapping2`, `SEC_COMMIT` -
// and open the heap over that section with
// `ID3D12Device3::OpenExistingHeapFromFileMapping`, the same zero-copy rung
// over a backing the runner named itself.
//
// Promotion has to be safe against the title writing the pages while the copy
// runs, and it has to leave the identity mapping whole when anything fails.
// The protocol, in order:
//
//   1. every page of the span, primary views and aliased views alike, is
//      protected `PAGE_READONLY`;
//   2. a vectored exception handler installed for the promotion stalls a
//      writing thread on a page whose copy has not finished yet - the writer
//      waits until that page has been copied into the section and its views
//      swapped, so no write is lost and no read of the copy sees a torn page;
//   3. each page's bytes are copied into the section, and then the views at
//      the primary address and at every alias are swapped atomically:
//      `UnmapViewOfFile2` hands the placeholder back and `MapViewOfFile3`
//      with `MEM_REPLACE_PLACEHOLDER` maps the promoted section's own view
//      into it, so the address the title holds keeps meaning the same bytes;
//   4. a page is released to its writers only after its own swap is done, so
//      a write that landed during the copy lands in the promoted section
//      itself - from then on the identity view and the heap are the same
//      pages, and no further sync between them exists to get wrong.
//
// A failure at any step rolls the pages that were already swapped back to the
// page store's views and closes the section, so a refused promotion is exactly
// the state the caller started in and the rung falls back to
// `OpenExistingHeapFromAddress` as before.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/kernel/xmem_mapping.h"

namespace blackwall {

// One 64 KiB page of a span the caller wants promoted. `va` is the primary
// identity address the page store's view stands at; `alias_vas` names other
// identity addresses whose views show the same frame, which are swapped to
// the promoted section's view of the same offset so every alias keeps
// aliasing after the promotion.
struct XMemPromotionPage {
    uint64_t va = 0;
    XMemPfn pfn = kXMemInvalidPfn;
    std::vector<uint64_t> alias_vas;
};

// The span a caller wants promoted: the pages in ascending VA order, one
// entry per 64 KiB page, covering the span whole.
struct XMemPromotionRequest {
    std::vector<XMemPromotionPage> pages;
};

// The decision over a request, made without touching a single page. A plan
// that says no carries the reason, and the caller serves the range the way it
// would have without the promotion.
struct XMemPromotionPlan {
    bool ok = false;
    std::string reason;
    uint64_t section_bytes = 0;
    uint32_t page_count = 0;
    uint32_t alias_count = 0;
};

// The pure half of the promotion: shape, alignment, size ceiling and the
// at-most-one-view-per-address rule, checked over plain values.
XMemPromotionPlan PlanXMemSectionPromotion(const XMemPromotionRequest& request);

// The host calls the promoter needs on the failure paths. `remap_identity`
// drops whatever view stands at `va` and maps the page store's view of `pfn`
// back into its placeholder, which is how a rolled-back page returns to the
// exact state the promotion found it in.
struct XMemPromotionHost {
    std::function<Status(XMemPfn pfn, void* va)> remap_identity;
};

struct XMemPromotionStats {
    uint64_t promotions = 0;
    uint64_t promotion_failures = 0;
    uint64_t releases = 0;
    uint64_t promoted_bytes = 0;
    // Writes the stall handler held until their page's copy was done.
    uint64_t stalled_writes = 0;
};

// The process-wide promoter. The section handles it holds live as long as the
// heaps opened over them; `Release` closes one after the caller has released
// the heap that stood on it, and `Unpromote` swaps the pages back to the page
// store's views and closes the section, for a promotion the heap open refused.
class XMemSectionPromoter {
public:
    static XMemSectionPromoter& Instance();

    XMemSectionPromoter(const XMemSectionPromoter&) = delete;
    XMemSectionPromoter& operator=(const XMemSectionPromoter&) = delete;

    // Runs the protocol above. On success *out_section holds the section
    // handle (as `HANDLE*`, kept alive by the promoter until `Release`) and
    // the span's pages are backed by it. On failure the caller's state is
    // restored whole and the error says what refused.
    Status Promote(const XMemPromotionRequest& request, const XMemPromotionHost& host,
                   void** out_section);

    // Closes the section of a promoted span. The views the swap left at the
    // span's addresses keep the pages alive on their own reference, so a
    // caller releases after the heap is gone without the bytes going away
    // under a live view.
    Status Release(uint64_t span_base);

    // Swaps every page of a promoted span back to the page store's views and
    // closes the section. For a promotion whose heap open failed: the caller
    // is left exactly where it started.
    Status Unpromote(uint64_t span_base, const XMemPromotionHost& host);

    bool IsPromoted(uint64_t span_base) const;
    XMemPromotionStats Stats() const;

private:
    XMemSectionPromoter() = default;
    struct Impl;
    static Impl& impl();
};

// The run-time switch, read from the environment once:
//
//   BLACKWALL_XMEM_PROMOTION=0|1   promotion of heap spans into dedicated
//                                  sections; on by default, because it only
//                                  engages where `BLACKWALL_XMEM_OPEN_HEAP`
//                                  already asked for a heap over the page
//                                  store.
bool XMemSectionPromotionEnabled();

// Issue #1014: stats and promoted-span state as a fresh view of the
// process-scoped promoter mapping reads them. Test seam only.
XMemPromotionStats ReadXMemSectionPromoterStatsFromFreshViewForTest();
bool ReadXMemSectionPromoterIsPromotedFromFreshViewForTest(uint64_t span_base);

}  // namespace blackwall
