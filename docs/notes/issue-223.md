# Doc notes for issue 223

[[entry]]
title = F77 - Unified XMem 64 KiB/4 KiB Buddy Arena & Content-Addressed Mip Upload Deduplication Store (Issue #223, n/f77-xmem-buddy-arena-allocator
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 17
text <<BLACKWALL_TEXT
- [x] **F77 - Unified XMem 64 KiB/4 KiB Buddy Arena & Content-Addressed Mip Upload Deduplication Store ([Issue #223](https://github.com/Blackwall-xs/blackwall-core/issues/223), `n/f77-xmem-buddy-arena-allocator`):** a page hand-out paid a host view map and unmap each, and a repeated mip upload paid the same CPU detile and GPU staging copy every frame. Two opt-in layers: **the unified buddy arena** (`XMemBuddyArena`, `src/kernel/xmem_mapping.cpp`) suballocates one caller-owned range with a 64 KiB/4 KiB buddy tree, commits the pages a hand-out covers, decommits a page its last live reference left, coalesces releases back to whole pages, and guards late reads with a per-hand-out lease generation plus the decommit fault; the host supplies only the two calls (`XMemArenaHost`), so the component stays portable, behind `BLACKWALL_XMEM_BUDDY_ARENA=1`. **The mip deduplication store** (`MipDedupStore`, `src/gpu/mip_dedup.cpp`, wired into the `d3d12_xs` upload batch) keys a whole-subresource write by the FNV-1a hash of its linear rows plus dimensions, format and staging shape, verifies a hash hit row by row before reuse, serves the hit from the kept staging footprint, and keeps misses in an LRU-trimmed store capped by `BLACKWALL_KEPT_MIPS_MB` with an optional F48 `VramBudgetTracker` charge in `kCache`; behind `BLACKWALL_KEPT_MIPS=1`, off by default, `[STATS]` carries `dedup/f`. Verified in `test_xmem_buddy_arena` and `test_f77_mip_dedup`. *Honest gaps:* no runner path maps pages through the arena yet and the shim passes no tracker to the store (the tracker integration is the API, unit-tested); only whole-subresource writes deduplicate; no retail title has been run.

BLACKWALL_TEXT
