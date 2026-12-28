# Doc notes for issue 1232

[[entry]]
title = Loader: predicted versus bound import routing disagreement rows in the run report
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 1232
text <<BLACKWALL_TEXT
- [x] **Loader: predicted versus bound import routing rows in the run report ([Issue #1232](https://github.com/Blackwall-xs/blackwall-core/issues/1232), `n/loader-import-routing-disagreement-rows`):** the import routing summary now carries the fixed class vocabulary `replacement`, `title_dll`, `windows_dll`, `stub`, `missing` and `unverified` and compares each import's offline predicted class with the class the loader bound. `ImportRoutingSummary` aggregates a count per predicted-and-bound pair and records deterministic disagreement rows, `MappedPeImage::RoutingSummary()` fills them from each resolution and one named `import_routing_prediction_miss` line is emitted for a miss on a required static import. `WriteRunReportJson` writes the additive `import_disagreements` member (pair counts plus the first 32 sorted rows, omitted when empty) and the `import_routing` object gains additive `missing` and `unverified` counts; older reports without the member stay valid. `tests/test_loader_import_router.cpp` covers the six classes, one deliberate disagreement with its named line, the absent member for a clean report, the cap and determinism, and the updated `docs/SCHEMAS.md` section 12 and `docs/COMPATIBILITY_MATRIX.md` note record the member. *Honest gaps:* the comparison is unit-tested through the summary and report writer; no retail title was run on this branch. *(Phase E stays at 100%; no new CTest target)*
BLACKWALL_TEXT
