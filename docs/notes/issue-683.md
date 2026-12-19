# Doc notes for issue 683

[[entry]]
title = VirtualQuery region cache for XMem hot paths (Issue #683, n/xmem-virtualquery-region-cache
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 24
text <<BLACKWALL_TEXT
- [x] **VirtualQuery region cache for XMem hot paths ([Issue #683](https://github.com/Blackwall-xs/blackwall-core/issues/683), `n/xmem-virtualquery-region-cache`):** the VEH and XMem page-walk query paths ask the host for a region's layout on hot paths, and each miss is a kernel `VirtualQuery` under the process's VAD lock. **The cache** (`include/blackwall/kernel/virtual_query_cache.h`, `src/kernel/virtual_query_cache.cpp`): a portable, device-free 16-slot LRU cache of host region-query answers, keyed by the backend function, the `ctx` pointer and address containment, with overflow-safe arithmetic, that answers hits without a kernel round-trip, evicts the least-recently-used slot past 16 entries, and supports `InvalidateRange`/`InvalidateAll` with inclusive-last-byte clamping. The header states the caller-locked contract: the caller owns the lock, or uses one cache per thread. Covered by `test_virtual_query_cache` (miss-then-hit, bounded LRU eviction, backend and ctx isolation, top-of-space ranges, hit-refreshed LRU order, range and all invalidation, invalid-argument failure). The call-site wiring this issue left open landed in issue #697. *(~2% of Phase D)*

BLACKWALL_TEXT
