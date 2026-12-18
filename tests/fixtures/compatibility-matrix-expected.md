# Compatibility Matrix

Schema: `blackwall.compatibility-matrix/1`. Rows: 2. Conflicts: 1.

| title_id | host_class | adapter | tier | memory_band | boot | first_frame | sustained_frame_rate | no_fatal_fault | input_present | audio_present | memory_headroom | evidence_completeness | verdict | evidence | runner_version | date |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| synthetic-alpha | windows-warp | warp-basic-render-driver | 60fps | under-4gib | pass | pass | pass | pass | pass | pass | pass | pass | pass | synthetic-60fps-2026-12-18 | 0.1.0 | 2026-12-18 |
| synthetic-beta | windows-warp | warp-basic-render-driver | 30fps | 4to6gib | pass | pass | pass | pass | pass | fail | pass | pass | fail | synthetic-30fps-2026-12-18 | 0.1.1 | 2026-12-18 |

## Conflicts

| title_id | host_class | adapter | tier | memory_band | kept | replaced | reason | verdict | date |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| synthetic-alpha | windows-warp | warp-basic-render-driver | 60fps | under-4gib | synthetic-60fps-2026-12-18 | synthetic-60fps-2026-12-17 | superseded by newer date | fail | 2026-12-17 |
