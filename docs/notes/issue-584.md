# Doc notes for issue 584

[[entry]]
title = Warm cache coverage report (Issue #584, n/warm-cache-coverage-report
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 38
text <<BLACKWALL_TEXT
- [x] **Warm cache coverage report ([Issue #584](https://github.com/Blackwall-xs/blackwall-core/issues/584), `n/warm-cache-coverage-report`):** `ComputeWarmCacheCoverage` and `FormatWarmCacheCoverageJson` (`include/blackwall/gpu/warm_manifest.h`, `src/gpu/warm_manifest.cpp`) walk a verified warm manifest and report how many of its recorded pipeline states are backed by present, digest-clean cache blobs, how many are missing and how many are corrupt, plus the valid bytes and `coverage_pct`. Missing and corrupt blobs are counted and named but never abort; coverage is computed by `prepare-shaders --coverage-json` (`src/main.cpp`) over the verified manifest, so a boot can report how much of its warm cache it can actually reuse. Covered by `tests/test_warm_cache_coverage.cpp` (LABELS cpu) and documented in `docs/WARM_CACHE.md`.

BLACKWALL_TEXT
