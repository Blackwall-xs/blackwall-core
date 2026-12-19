# Doc notes for issue 637

[[entry]]
title = Copy XMem fallback page contents back to the store before allocator teardown (Issue #637, n/copy-xmem-fallback-page-contents-back-to-the-store-before
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 22
text <<BLACKWALL_TEXT
- [x] **Copy XMem fallback page contents back to the store before allocator teardown ([Issue #637](https://github.com/Blackwall-xs/blackwall-core/issues/637), `n/copy-xmem-fallback-page-contents-back-to-the-store-before`):** on a host without the exact-host-VA path a bound page's contents live in a private identity page and `CopyPageToStore` ran only in `UnbindPage`, so `XMemVirtualAllocator::~XMemVirtualAllocator` dropped each remaining fallback view through `DropPageView` without copying and bytes a title wrote to a still-bound page were lost. **The teardown copy.** Before dropping each page view, the destructor copies every still-bound fallback page back to the store through the same `CopyPageToStore` call `UnbindPage` uses, after taking the address out o…
BLACKWALL_TEXT

[[entry]]
title = Issue #637 (n/copy-xmem-fallback-page-contents-back-to-the-store-before
doc = docs/HANDOFF.md
section = handoff/milestones
order = 20
text <<BLACKWALL_TEXT
* **Issue #637 (`n/copy-xmem-fallback-page-contents-back-to-the-store-before`):** `XMemVirtualAllocator::~XMemVirtualAllocator` now copies every still-bound fallback page back to the store through the same `CopyPageToStore` path `UnbindPage` uses before dropping the view, records the copied bytes in `XMemMetrics`, and keeps the exact-host-VA path unchanged. Already unbound pages are not copied twice; a refused or throwing copy is recorded in `XMemMetrics` (`failed_copies_total`) and the teardown continues. Covered by three new functions in `test_xmem_mapping` (also run by `test_xmem_mapping_host`), with an A/B probe on `origin/main` at `18e8022f` (evidence beyond the class B requirement) showing the control losing the bytes and the head returning the pattern. Merged with `origin/main` at `2d05fd98` (PR #672, issue #641, adding `test_xaudio2_extensible` as target 209): baseline is 209/209 Windows CTest targets and 217 managed targets, and this slice adds no CTest target.
BLACKWALL_TEXT
