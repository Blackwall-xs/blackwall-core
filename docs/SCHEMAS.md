# Blackwall Runner JSON & Output Schemas

Stable contract reference for machine-readable JSON schemas emitted by the
`blackwall` runner.

> **Versioning rule:** Every JSON document carries `"schema": "<id>/<major>"`
> as a top-level string member. Consumers MUST refuse an unknown or missing
> schema tag and SHOULD tolerate unknown additive members within the same
> major version.

---

## 1. `blackwall.doctor/1` (`blackwall --doctor --json`)

Emitted by `FormatPreflightDoctorReportJson`
([`include/blackwall/runtime/preflight_doctor.h`](../include/blackwall/runtime/preflight_doctor.h),
[`src/runtime/preflight_doctor.cpp`](../src/runtime/preflight_doctor.cpp)).
Validated via `IsKnownPreflightDoctorSchemaTag`.

The standalone mirror [`tools/preflight_doctor.py`](../tools/preflight_doctor.py)
(`python tools/preflight_doctor.py [--json]`) emits the same member lists in
the same order on Windows and the same `schema` plus `error` shape on
non-Windows hosts. It enumerates DXGI adapters and probes the D3D12 device
through COM vtable calls at the native doctor's Gen9 thresholds, and checks the
same colocated and System32 `D3D12Core.dll` locations. `--native-json FILE`
reads a saved native report, `--prefer-native` runs a built
`build/blackwall.exe --doctor --json` when one exists, and `--runner-dir DIR`
sets the directory searched for the colocated runtime. An unknown or missing
schema tag, a non-object top level, a schema that is not the first member or a
missing section member is refused with a named `DoctorReportError` on stderr
and exit code 2 instead of a report.

`"schema": "blackwall.doctor/1"` is always emitted as the **first** top-level
member on both Windows and non-Windows hosts.

### Windows output

Every top-level member and every object member below is emitted in the order
listed, exactly as `FormatPreflightDoctorReportJson` writes it. The member list
of each object row is the backticked names in its Members column.

| Top-level member | Type | Members |
| :--- | :--- | :--- |
| `schema` | string | Always `"blackwall.doctor/1"`. |
| `gpu` | object | `has_discrete_gpu`, `is_warp`, `adapter_description`, `vendor_id`, `device_id`, `dedicated_vram_bytes`, `shared_system_memory_bytes`, `is_uma`, `feature_level`, `shader_model`, `resource_binding_tier`, `raytracing_tier`, `mesh_shader_tier`, `gpu_upload_heap_supported`, `recommended_profile`, `warnings`, `errors`. |
| `agility_sdk` | object | `colocated_found`, `colocated_path`, `colocated_version`, `system32_loaded`, `system32_path`, `system32_version`, `feature_tier`, `has_device15`, `has_enhanced_barriers`, `has_byte_offset_srvs`, `warnings`, `errors`. |
| `os_memory` | object | `virtual_alloc2_available`, `mem_reserve_placeholder_supported`, `create_file_mapping2_available`, `total_physical_ram_bytes`, `available_ram_bytes`, `pagefile_size_bytes`, `commit_limit_bytes`, `commit_headroom_bytes`, `commit_headroom_warning`, `pagefile_warning`, `timer_resolution_1ms_available`, `warnings`, `errors`. |
| `tdr` | object | `tdr_level_present`, `tdr_level`, `tdr_delay_present`, `tdr_delay`, `tdr_ddi_delay_present`, `tdr_ddi_delay`, `tdr_warning`, `warnings`, `errors`. |
| `summary` | object | `overall_pass`, `has_warnings`, `has_errors`. |

The `warnings` and `errors` members are arrays of strings. Boolean members are
JSON booleans (`has_discrete_gpu`, `is_warp`, `is_uma`,
`gpu_upload_heap_supported`, `colocated_found`, `system32_loaded`,
`has_device15`, `has_enhanced_barriers`, `has_byte_offset_srvs`,
`virtual_alloc2_available`, `mem_reserve_placeholder_supported`,
`create_file_mapping2_available`, `commit_headroom_warning`, `pagefile_warning`,
`timer_resolution_1ms_available`, `tdr_level_present`, `tdr_delay_present`,
`tdr_ddi_delay_present`, `tdr_warning`, `overall_pass`, `has_warnings`,
`has_errors`). `vendor_id`, `device_id`, `dedicated_vram_bytes`,
`shared_system_memory_bytes`, `feature_level`, `total_physical_ram_bytes`,
`available_ram_bytes`, `pagefile_size_bytes`, `commit_limit_bytes`,
`commit_headroom_bytes`, `tdr_level`, `tdr_delay` and `tdr_ddi_delay` are JSON
numbers. `colocated_version` and `system32_version` are
`"major.minor.build.revision"` strings; `adapter_description`,
`recommended_profile`, `colocated_path`, `colocated_version`, `system32_path`,
`system32_version`, `feature_tier`, `shader_model`, `resource_binding_tier`,
`raytracing_tier` and `mesh_shader_tier` are JSON strings.

### Non-Windows output

On a non-Windows host only these two top-level members are emitted:

| Top-level member | Type | Contents |
| :--- | :--- | :--- |
| `schema` | string | Always `"blackwall.doctor/1"`. |
| `error` | string | `"Preflight doctor only available on Windows"`. |

---

## 2. `blackwall.settings-catalog/1` (`blackwall settings-catalog`)

Emitted by `FormatSettingsCatalogJson`
([`include/blackwall/runtime/settings_catalog.h`](../include/blackwall/runtime/settings_catalog.h),
[`src/runtime/settings_catalog.cpp`](../src/runtime/settings_catalog.cpp)),
wired to `blackwall settings-catalog` in [`src/main.cpp`](../src/main.cpp).
Validated via `SettingsCatalog::IsKnownSchemaTag`.

Each element of `rows` corresponds 1-to-1, in table order, to a runner switch
row in [`docs/ENV_SWITCHES.md`](ENV_SWITCHES.md) with raw Markdown backticks
stripped.

| Top-level member | Type | Contents |
| :--- | :--- | :--- |
| `schema` | string | Always `"blackwall.settings-catalog/1"`. |
| `rows` | array of objects | Ordered list of runner switch descriptors. |

Each object in `rows` has seven string fields:

| Field | Allowed values / contract |
| :--- | :--- |
| `name` | Switch environment variable name (`BLACKWALL_*`). |
| `type` | One of `bool`, `enum`, `int`, `uint`, `bytes`, `path`, `hex`, `string`. |
| `default` | Effective default when unset, matching `docs/ENV_SWITCHES.md` (backticks stripped). |
| `accepted` | Accepted spellings or range, matching `docs/ENV_SWITCHES.md` (backticks stripped). |
| `clamp` | `"none"` for unclamped switches, or an explicit bound description (e.g. `"[1, 64]"`, `"ceiling 300000 ms"`, `"floor 64"`). Never bare `"clamped"`. |
| `stage` | When in the run the switch is consulted (e.g. `"read at use"`, `"read once per process"`, `"published by the runner"`, `"resolved at device creation"`). |
| `reader` | Reader/publisher source file(s), matching `docs/ENV_SWITCHES.md` (backticks stripped). |

[`tests/test_settings_catalog.cpp`](../tests/test_settings_catalog.cpp) verifies
row-by-row parity with `docs/ENV_SWITCHES.md`, each row's `type` and non-`none`
`clamp` against a reader-derived expected table held in the test, per-type
syntax invariants on the default, accepted and clamp wording, type-swap and
clamp-swap drift regressions, the `blackwall.doctor/1` member names above
against the emitter output, and CLI dispatch of both subcommands. The C++
reader code itself is neither parsed nor executed by the test.

---

## 3. `blackwall.compatibility-matrix/1` (`tools/compatibility_matrix.py`)

Emitted by [`tools/compatibility_matrix.py`](../tools/compatibility_matrix.py)
(issue #760), an offline standard-library tool that merges a folder of paired
`blackwall.playability.evidence/1` records and `blackwall.playability.verdict/1`
verdicts and renders the same document as Markdown. Validated via
`validate_matrix`. This tag is not the subsystem isolation matrix tag
`blackwall.matrix/1` of `blackwall matrix`, and the tool accepts neither as the
other. The full contract, input folder convention and Markdown fixture are in
[`COMPATIBILITY_MATRIX.md`](COMPATIBILITY_MATRIX.md).

`"schema": "blackwall.compatibility-matrix/1"` is always the first top-level
member. Every top-level member follows:

| Top-level member | Type | Members |
| :--- | :--- | :--- |
| `schema` | string | Always `"blackwall.compatibility-matrix/1"`. |
| `criteria` | array of strings | The criterion columns in order: the eight Stage 4 criteria `boot`, `first_frame`, `sustained_frame_rate`, `no_fatal_fault`, `input_present`, `audio_present`, `memory_headroom`, `evidence_completeness`, then any extra criteria that verdicts carried, sorted by name. |
| `matrix` | object | Keyed by `title_id`, then `host_class`, then `adapter`, then `tier` (`30fps` or `60fps`), then `memory_band`. Each leaf cell holds `verdict`, `criteria`, `evidence`, `runner_version` and `date`. |
| `conflicts` | array of objects | One entry per losing record of a duplicated cell: `key` (`title_id`, `host_class`, `adapter`, `tier`, `memory_band`), `kept` (winning evidence stem), `replaced` (losing evidence stem), `reason`, and `row` (the losing cell row kept whole). |

Each cell row:

| Cell member | Type | Contract |
| :--- | :--- | :--- |
| `verdict` | string | `pass` or `fail`. The cell verdict rule: `pass` only when every criterion column the verdict carries is `pass`, one failed criterion makes the cell `fail`; the verdict's own `status` and `passed` must agree with its criteria or the record is refused. |
| `criteria` | object | Criterion name to `pass` or `fail`, from the verdict rows. All eight required criteria are present; an extra criterion column is present on cells whose verdict carried it (older records render `n/a` in Markdown). |
| `evidence` | string | The evidence file stem. |
| `runner_version` | string | The runner version the evidence record states, or `unknown`. |
| `date` | string | The record date as `YYYY-MM-DD`. |

The update rule: two records that share one cell key resolve by newest `date`
(a greater evidence stem breaks a same-date tie), and the losing row is kept in
`conflicts` with its `kept`, `replaced`, `reason` and `row`. A folder missing a
required verdict, missing one of the eight required criteria, carrying another
schema tag, an unknown tier, an inconsistent verdict, a missing key member or a
path-like identifier is refused with exit status `1`. No title name, personal
path or guest offset is read or written. `tests/test_compatibility_matrix.py`
covers the rules with standard library `unittest` only.

---

## 3.1 `blackwall.crash-evidence/1` additive members `av_trace` and `dred`

Issue #766 adds two objects to the crash evidence record written by
`WriteCrashEvidence`
([`include/blackwall/runtime/crash_report.h`](../include/blackwall/runtime/crash_report.h),
[`src/runtime/crash_report.cpp`](../src/runtime/crash_report.cpp)). Both are
additive members of the existing `blackwall.crash-evidence/1` tag: a consumer
that does not know them still reads every earlier member, and an older record
without them still parses. Both are copied inside the fault path from fixed
snapshots (`ReadAvTraceFixed`, `ReadDredCaptureStateFixed`) that allocate
nothing and use a try-lock, so a lock the faulting thread holds leaves the
section `readable: false` instead of waiting. Neither object carries a host
path, a title name or a guest address.

`av_trace` is the bounded tail of the AV trace ring:

| Member | Type | Contract |
| :--- | :--- | :--- |
| `enabled` | bool | True when the AV trace switch was armed (`BLACKWALL_AV_TRACE` or its alias `BLACKWALL_TRACE_AV`). |
| `readable` | bool | False when the ring lock was held at the read; the entries are then absent and not trustworthy. |
| `recorded` | number | Total records the ring had taken at the read, not the bounded entry count. |
| `count` | number | Number of entries present, at most 16. |
| `entries` | array of objects | Oldest first, the last `count` records: `seq` (number, the ring's record number), `api` (string, the call token the producer recorded, at most 31 characters), `detail` (string, short detail, at most 55 characters, path-like text reduced to its file name), `result` (string, `"0x..."` hex of the returned value). |

`dred` is the DRED capture state published at device creation:

| Member | Type | Contract |
| :--- | :--- | :--- |
| `armed` | bool | True when `BLACKWALL_DRED=1` armed the deep breadcrumb-context capture. |
| `capture_requested` | bool | True when a device creation applied the DRED settings object and forced auto-breadcrumbs and page-fault reporting on. |
| `readable` | bool | False when the published state's lock was held at the read; the fields below are then false and not trustworthy. |
| `settings` | bool | The `ID3D12DeviceRemovedExtendedDataSettings` object was present. |
| `settings1` | bool | The `ID3D12DeviceRemovedExtendedDataSettings1` object was present. |
| `auto_breadcrumbs` | bool | Auto-breadcrumbs were forced on. |
| `page_fault` | bool | Page-fault reporting was forced on. |
| `breadcrumb_context` | bool | Breadcrumb context capture was forced on (`BLACKWALL_DRED=1`). |

`blackwall diagnose` folds both objects into the `crash_evidence` object of
`blackwall.diagnose/1` as `av_trace` and `dred` with the same members, and the
Markdown prints one line for each: `- AV trace: ...` (not armed, unreadable, or
the entry count with the newest call token and result) and `- DRED: ...` (armed
or not armed, capture requested or not, and the settings summary). Both are
emitted only when the record carried the object, so an older or malformed
record keeps the pre-#766 diagnose JSON and Markdown unchanged. A member of
another type folds nothing; an `av_trace.entries` element that is not an object
is skipped, and at most 16 entries are kept.

---

## 4. Related Versioned Schemas

Section 3 above is the compatibility matrix; this related-schema table is
section 4, the playability pacing member section is section 5, the
save evidence document section 6, the boot-report silent-fallback
member section 7, the boot-plan section 8, the diagnose boot-report
member section 9, the title profile document section 10 and the conformance
findings summary section 11. Every
versioned schema tag emitted in the source tree has one row here: the tag,
the producer, the reader or schema document location, and the first-member
rule. A JSON row states the tag declared by the schema constant or literal in
its producer, and the rule lists the first top-level member and every required
top-level member after it in declared order (`optional` marks a member a
reader tolerates when absent). The `blackwall-frame-log` rows and the
`blackwall.unclean-end/1` row are the versioned text records: [FRAME_LOG.md](FRAME_LOG.md)
states its versions in the header line and in the session metadata `schema=`
token, and the unclean-end marker of
[LAUNCHER_REQUIREMENTS.md](LAUNCHER_REQUIREMENTS.md) SAFE-4 states its tag on
its first `key=value` line, rather than in a JSON `schema` member.

| Schema tag | Producer | Reader or schema document | First member rule |
| :--- | :--- | :--- | :--- |
| `blackwall.doctor/1` | `blackwall --doctor --json`, `tools/preflight_doctor.py`, `FormatPreflightDoctorReportJson` | [`SCHEMAS.md`](SCHEMAS.md) section 1, `IsKnownPreflightDoctorSchemaTag` | `schema` first, then `gpu`, `agility_sdk`, `os_memory`, `tdr`, `summary` (non-Windows: optional `error` only). |
| `blackwall.settings-catalog/1` | `blackwall settings-catalog`, `FormatSettingsCatalogJson` | [`SCHEMAS.md`](SCHEMAS.md) section 2, `SettingsCatalog::IsKnownSchemaTag` | `schema` first, then `rows`. |
| `blackwall.compatibility-matrix/1` | `tools/compatibility_matrix.py`, `build_matrix` | [`COMPATIBILITY_MATRIX.md`](COMPATIBILITY_MATRIX.md), `validate_matrix` | `schema` first, then `criteria`, `matrix`, `conflicts`. |
| `blackwall.stage4-gate-summary/1` | `tools/stage4_perf_gate.py --json-summary <path>`, `build_summary` | [`BENCHMARKS.md`](BENCHMARKS.md) section 6.6 | `schema` first, then `title_id`, `host_class`, `legacy_baseline`, `passed`, `exit_code`, `lines`, optional `adapter_pattern`, optional `cpu_count`, optional `ram_class`, optional `known_classes`, optional `error`, optional `report_only`. |
| `blackwall.stage4-report-diff/1` | `tools/stage4_report_diff.py --json <path>`, `build_diff` | [`BENCHMARKS.md`](BENCHMARKS.md) section 6.9 | `schema` first, then `title_id`, `host_class`, `build_before`, `build_after`, `rows`, `counts`. |
| `blackwall.boot-report/1` | `blackwall boot --report <path>`, `FormatBootReportJson` | [`LAUNCHER_REQUIREMENTS.md`](LAUNCHER_REQUIREMENTS.md) section 4, `ParseBootReportJson` | `schema` first, then `runner_version`, `exit_class`, `frames_presented`, `frames_refused`, `frames_missed`, `frames_late`, `fault_class`, `fault`, `fault_code`, `device_lost`, `device_lost_reason`, `warm_cache`, `stages`, `switches`, optional `max_frames_stops` (written only when the maximum-frames cap stopped the run), optional `build` (issue #1105: `commit`, `dirty`, `build_type`, `compiler`, `date`), optional `device_removal` (issue #1109: the memory and frame snapshot the first removal captured, written only when the first device removal published one; its object members are listed in section 9), optional `last_stage` (issue #1208: the last boot stage mark reached, written on every exit path and null when no stage was marked; an older document without the member parses unchanged), optional `swapchain` (issue #1207: the swapchain creation outcome and first present attempt, `created`, `result`, `width`, `height`, `format`, `present_attempted`, written only when a swapchain creation was attempted), optional `armed_env_switches` (issue #1201: the runner switches from the settings catalog that are set in the process environment, `count` and a sorted list of at most 32 `name` and `value` entries; a path-valued switch carries the value `set` and never the path), optional `probe_slots` (issue #1202: a bounded top-N array of unnamed probe slot hits, `descriptor` and `calls`, written only when at least one probe was called; the mechanical descriptor is `<interface>.probe[<slot>]`). |
| `blackwall.boot-plan/1` | `blackwall boot <package_dir> --print-plan`, `FormatBootPlanJson` | [`SCHEMAS.md`](SCHEMAS.md) section 8, [`include/blackwall/runtime/boot_plan.h`](../include/blackwall/runtime/boot_plan.h) | `schema` first, then `runner_version`, `stage`, `package_root`, `title_id`, `profile`, `mode`, `safe_mode`, `safe_mode_set`, `package_drive`, `switches`, `command_line`, optional `build`. |
| `blackwall.playability.evidence/1` | `BLACKWALL_EVIDENCE_OUT=<path>`, `RunEvidenceRecordJson` | [`TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section 10.1, section 5.1 below, `VerifyPlayabilityEvidence` | `schema` first, then `title_id`, `tier`, `boot_report`, `sustained`, optional `pacing`, `input`, `audio`, optional `save`, `memory`, optional `host_class`, optional `adapter`, optional `date`, optional `runner_version`, optional `build`, optional `probe_slots` (issue #1202: the bounded top-N unnamed probe slot hits `descriptor` and `calls`, written only when at least one probe was called). |
| `blackwall.playability.verdict/1` | `blackwall_playability_verify --json <path>`, `PlayabilityVerdictJson` | [`include/blackwall/bench/playability.h`](../include/blackwall/bench/playability.h), `VerifyPlayabilityEvidence` | `schema` first, then `passed`, `status`, optional `error`, `title_id`, `tier`, `tier_floor_fps`, `criteria`, `missing_fields`, `summary`. |
| `blackwall.run-evidence-dir/1` | `run.json` in a run evidence directory, read by `blackwall run-evidence` | [`TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section 10.1, `BuildRunEvidenceRecordFromDirectory` | `schema` first, then `title_id`. |
| `blackwall.run-memory/1` | `memory.json` in a run evidence directory, read by `blackwall run-evidence` | [`TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section 10.1, `BuildRunEvidenceRecordFromDirectory` | `schema` first, then `measured`, `peak_commit_bytes`, `budget_bytes`, optional `rss_bytes`, `peak_rss_bytes`, `commit_bytes`, `tracked_gpu_bytes`, `peak_tracked_gpu_bytes`, `dedicated_video_memory_bytes`, optional `growth`. |
| `blackwall.crash-evidence/1` | fault path beside the minidump, `WriteCrashEvidence` | [`CRASH_EVIDENCE.md`](CRASH_EVIDENCE.md), [`include/blackwall/runtime/crash_report.h`](../include/blackwall/runtime/crash_report.h) | `schema` first, then `phase`, `timestamp_utc`, `process_id`, `exception`, `fault`, `dump_written`, `frames`, `boot_trace`, `switches`. |
| `blackwall.support-bundle-manifest/1` | `tools/redaction_check.py --manifest-out <path>`, `build_manifest`; `tools/support_bundle.py`, `assemble` | [`CRASH_EVIDENCE.md`](CRASH_EVIDENCE.md) section "Log redaction rules and the local support bundle", [`tools/redaction_check.py`](../tools/redaction_check.py), [`tools/support_bundle.py`](../tools/support_bundle.py) | `schema` first, then `rules_version`, `dump_included`, `files`. |
| `blackwall.diagnose/1` | `blackwall diagnose <package>`, `FormatDiagnoseJson` | [`CRASH_EVIDENCE.md`](CRASH_EVIDENCE.md), [`include/blackwall/runtime/diagnose_report.h`](../include/blackwall/runtime/diagnose_report.h) | `schema` first, then `package`, `verdict`, `boot`, `artifacts`, `pso_cache_summary`, `stalled_compiles`, `fault`, `crash_evidence`, optional `boot_report`, optional `crash_classification`, optional `unclean_end`, `refusals`, `unreleased_sync`, `wait_chains`, `stubs`, `ranked_findings`. |
| `blackwall.matrix/1` | `blackwall matrix <package>`, `FormatMatrixJson` | [`include/blackwall/runtime/matrix_report.h`](../include/blackwall/runtime/matrix_report.h) | `schema` first, then `package`, `timeout_seconds`, `sample_interval_ms`, `frames`, `baseline`, `configs`, `diff`, `failure_mode_changing_toggles`, `progress_changing_toggles`. |
| `blackwall.input-evidence/1` | `BLACKWALL_INPUT_EVIDENCE=<path>`, `FormatInputEvidenceJson` | [`include/blackwall/input/input_evidence.h`](../include/blackwall/input/input_evidence.h) | `schema` first, then `present`, `counts`, `totals`, `high_water`, `latency_sample_count`, `latency_samples`, `change_events`. |
| `blackwall.save-evidence/1` | `BLACKWALL_SAVE_EVIDENCE_OUT=<path>`, `FormatSaveEvidenceJson` | [`include/blackwall/runtime/save_evidence.h`](../include/blackwall/runtime/save_evidence.h), [`SCHEMAS.md`](SCHEMAS.md) section 6, `VerifyPlayabilityEvidence` | `schema` first, then `key`, `present`, `write_count`, `readback_count`, `bytes_written`, `sequence`, `readback_ok`, `restart_ok`, optional `restart_scope`, optional `ledger_ignored`. |
| `blackwall.av-sync.evidence/1` | `AudioVideoSyncHarness`, `AvSyncEvidenceJson` (folded into the live record from `BLACKWALL_AUDIO_EVIDENCE=<path>`) | [`AV_SYNC.md`](AV_SYNC.md) | `schema` first, then `present`, `within_budget`, `video_hz`, `sample_rate`, `frames_per_audio_block`, `audio_clock_skew_ppm`, `frames_presented`, `audio_callbacks`, `samples_produced`, `samples_played`, `samples_dropped`, `samples_missing`, `underrun_events`, `overrun_events`, `max_queue_depth_samples`, `max_abs_drift_samples`, `worst_drift_samples`, `worst_drift_frame`, `worst_drift_sample`, `budgets`, `failure_count`, `failures`. |
| `blackwall.bench.title/1` | Stage 4 benchmark harness, `WriteTitleJson` | [`BENCHMARKS.md`](BENCHMARKS.md) section 4.1 | `schema` first, then `title_id`, `build`, `host`, `arms`, `adapters`, `arm_results`, `comparison`, optional `stage4`, optional `gpu_time`, optional `build_identity` (issue #1158: `commit`, `dirty`, `build_type`, `compiler`, `date`), `notes`; each adapter row optionally carries `driver_version`, `d3d12_core_version` and `agility_sdk_version`. |
| `blackwall-frame-log v3` | `BLACKWALL_FRAME_LOG=1`, `FrameLogWriter` | [`FRAME_LOG.md`](FRAME_LOG.md) | `blackwall-frame-log v3` on the first line, then `frame` records, optional `verdict` record, `session` summary last. |
| `blackwall-frame-log session schema=1` | `BLACKWALL_FRAME_LOG=1` with session metadata, `FrameLogSessionHeaderLine` | [`FRAME_LOG.md`](FRAME_LOG.md) | `schema=1` first after the fixed `blackwall-frame-log session` prefix, then `build_id`, `adapter`, `resolution`, `target_fps`, `switches`, `session_start_utc`. |
| `blackwall.unclean-end/1` | `blackwall-unclean-end.marker` in `BLACKWALL_UNCLEAN_END_DIR`, `FormatUncleanEndMarker` | [`LAUNCHER_REQUIREMENTS.md`](LAUNCHER_REQUIREMENTS.md) SAFE-4, [`include/blackwall/runtime/unclean_end_marker.h`](../include/blackwall/runtime/unclean_end_marker.h) | `schema=blackwall.unclean-end/1` first, then `boot_id`, `started_unix_ms`, `safe_mode`, one `key=value` line each. |
| `blackwall.warm-cache-coverage/1` | `prepare-shaders --coverage-json <path>`, `FormatWarmCacheCoverageJson` | [`WARM_CACHE.md`](WARM_CACHE.md) | `schema` first, then `recorded_states`, `hit_count`, `miss_count`, `corrupt_count`, `blob_bytes`, `coverage_pct`, `missing_or_corrupt`, optional `hotset_coverage`. |
| `blackwall.warm-cache-hotset-coverage/1` | `prepare-shaders --coverage-json <path>` with a hot set, `FormatHotsetCoverageJson` | [`WARM_CACHE.md`](WARM_CACHE.md) | `schema` first, then `drawn_states`, `covered_drawn_states`, `uncovered_drawn_states`, `absent_drawn_states`, `corrupt_drawn_states`, `missing_drawn_states`, `key_mismatch_drawn_states`, `coverage_pct`, `uncovered_hashes`. |
| `blackwall.memory_hotspots/1` | `--diag-mcp` `memory_hotspots` tool, `MemoryHotspotsJson` | [`include/blackwall/core/memory_hotspots.h`](../include/blackwall/core/memory_hotspots.h) | `schema` first, then `elapsed_ms`, `dirty_pages_total`, `dirty_takes_total`, `dirty_regions_tracked`, `dirty_regions_dropped`, `top_dirty_regions`, `copy`, `stalls`. |
| `blackwall.run-report.v1` | `blackwall boot --run-report <path>`, `WriteRunReportJson` | [`ARCHITECTURE.md`](ARCHITECTURE.md), [`include/blackwall/loader/import_router.h`](../include/blackwall/loader/import_router.h), [`SCHEMAS.md`](SCHEMAS.md) section 12 | `schema` first, then `import_routing`, `stub_calls`, `stub_hits_total`, optional `import_disagreements` (issue #1232: written only when a prediction disagreed with the bound route; its members are listed in section 12). |
| `blackwall.title-profile/1` | user-supplied `profiles/<title_id>.json`, read by `LoadTitleProfile` (no emitter; valid example `tests/fixtures/title-profile/valid-v1.json`) | [`SCHEMAS.md`](SCHEMAS.md) section 10, [`include/blackwall/runtime/title_profile.h`](../include/blackwall/runtime/title_profile.h) | `version` first, then `prefer_warp`, `gpu_backend`, `shader_override_dir`, `cache_dir`, `skip_bink`, `frame_rate`, `hdr10`, `present_vsync`, `in_process`, `import_routing`, `tls_slot0_redirect`, `headless`, `guest_cpu_topology`, `package_drive`, `require_drive`, `safe_mode`, `capture_frames`, `d3d12x_extended_slots`, `d3d12x_format_parity`, `d3d12x_translate`, `deferred_cmd_lists`, `deferred_release_queue`, `descriptor_mirror`, `frame_log_gpu_us`, `gpu_state_shadow`, `hud`, `input_device_slots`, `memory_wait_watcher`, `mip_residency_guard`, `net_host_sockets`, `pipeline_faulted_list`, `pso_evict`, `residency_priority_policy`, `shader_heap_ceiling`, `spill_arena`, `split_submissions`, `thread_placement`, `trim_spare_heap`, `vram_slabs`, `xmem_filebacked`, `xmem_open_heap`, `xmem_veh_watch`; every key is optional. |
| `blackwall.conformance-findings/1` | `tests/test_rdna2_gpu_conformance.cpp`, `FindingsSummaryJson` | [`SCHEMAS.md`](SCHEMAS.md) section 11, [`include/blackwall/gpu/conformance_findings.h`](../include/blackwall/gpu/conformance_findings.h), `ParseFindingsSummary` | `schema` first, then `adapters`. |
| `blackwall.ctest-skip-report/1` | `tools/check_ctest_skips.py --report <path>`, `check` | [`TESTING.md`](TESTING.md) section "The CTest skip budget and evidence (issue #858)" | `schema` first, then `logs`, `expected`, `blocks`, `skip_parts`, `skips`, `summaries`, `unexpected`, `missing`, `reason_mismatches`, `failures`, `verdict`. |
| `blackwall.ctest-duration-summary/1` | `tools/check_ctest_skips.py --durations <path>`, `build_duration_summary` | [`TESTING.md`](TESTING.md) section "The CTest skip budget and evidence (issue #858)" | `schema` first, then `factor`, `floor_seconds`, `count`, `tests`, `slowest`, `baseline`, `regressions`. |

[`tests/test_schema_docs.py`](../tests/test_schema_docs.py) is the drift test for
the table. It records the grep list it runs over `include/`, `src/` and
`tools/`, checks every row's tag against the declared schema constant or
literal and its required member list against the producer source and the
checked-in fixtures, and fails when a row is removed, a tag is misspelled or a
required member is dropped. The compatibility matrix and settings catalog rows
are also validated in `tests/test_settings_catalog.cpp` and
`tests/test_compatibility_matrix.py` respectively.

---

## 5. `blackwall.playability.evidence/1` pacing member

The run evidence record of [`docs/TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section
10.1 carries an optional `pacing` object with the run's frame-period
statistics. The verifier's `frame_pacing` criterion reads it.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `p95_us` | number | Nearest-rank 95th percentile of the frame period `cpu_us + gpu_wait_us`, in microseconds. |
| `p99_us` | number | Nearest-rank 99th percentile of the frame period, in microseconds. |
| `hitches` | number | Frames whose period is strictly over the frame log's hitch threshold (50000 us by default). |
| `frames` | number | The sampled frame count, a positive whole number. |
| `seconds` | number | The sampled window in seconds, positive. |
| `gpu_p95_us` | number | Optional (issue #952): nearest-rank 95th percentile of the per-frame GPU execution time in microseconds, a non-negative whole number. |

**Threshold rule.** `pacing.p95_us` and `pacing.p99_us` must not exceed the
selected tier's `frame_time_p95_ms` and `frame_time_p99_ms` ceilings from the
Stage 4 budget tiers ([`docs/BENCHMARKS.md`](BENCHMARKS.md) section 6.3.1,
`Stage4TierBudgetFor`), converted to microseconds. When the optional
`pacing.gpu_p95_us` member is present it must not exceed the tier's
`gpu_time_p95_ms` ceiling converted to microseconds (25000 us at 60fps and
50000 us at 30fps); a present value that is not a non-negative whole number is
named as an invalid field. A record without `gpu_p95_us` keeps the earlier
verdict. `pacing.hitches` must not exceed the hitch budget: at most 1 percent
of `pacing.frames`, rounded down (`frames / 100`).

An older record without `pacing` still parses and fails `frame_pacing`, naming
`pacing.p95_us`, `pacing.p99_us`, `pacing.hitches`, `pacing.frames` and
`pacing.seconds` as missing fields. The offline directory builder fills `pacing`
from `frame-log.txt` when the log has frame records; a log with none leaves the
member out rather than writing zeros.

---

## 5.1 `blackwall.playability.evidence/1` memory member (issue #756)

The run evidence record of [`docs/TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section
10.1 carries a `memory` object that the verifier's `memory_headroom` criterion
reads together with the sustained window duration. The criterion reads these
fields:

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `memory.measured` | boolean | Whether the run measured its memory. `false` fails `memory_headroom`. |
| `memory.peak_commit_bytes` | number | Peak private commit in bytes, non-negative. Compared against `memory.budget_bytes`. |
| `memory.budget_bytes` | number | The run's memory budget in bytes, positive. |
| `memory.budget_status` | string | The generic VRAM-band overall budget status: `pass`, `warn` or `fail`. `pass` and `warn` pass; `fail` fails `memory_headroom`. A missing, non-string or unknown value fails naming `memory.budget_status`. |
| `memory.growth.samples` | number | The number of memory samples the growth tracker saw, a non-negative whole number. Required when `memory.growth` is present or when the run is longer than 300 s. |
| `memory.growth.growth_detected` | boolean | The growth tracker's verdict over its samples. Required with `memory.growth.samples`; true at `samples` of at least 3 fails `memory_headroom`. |
| `memory.growth.rss_drift_bytes` | number | Optional signed drift of resident memory in bytes from the first to the last sample. Emitted by the live accumulator and carried from `memory.json` by the directory builder; not read by `memory_headroom`. |
| `memory.growth.commit_drift_bytes` | number | Optional signed drift of private commit in bytes. Emitted by the live accumulator and carried from `memory.json` by the directory builder; not read by `memory_headroom`. |
| `memory.growth.gpu_drift_bytes` | number | Optional signed drift of tracked video memory in bytes. Emitted by the live accumulator and carried from `memory.json` by the directory builder; not read by `memory_headroom`. |
| `memory.growth.window_seconds` | number | Optional non-negative window duration in seconds between the first and last memory sample. Emitted by the run-directory memory document of issue #935 and carried through by the builder; not read by `memory_headroom`. |
| `sustained.seconds` | number | The sustained measurement window in seconds. A run longer than 300 s (`kPlayabilityMemoryGrowthRequiredSeconds`) must carry `memory.growth` with both fields above. |

The growth sample minimum is 3 (`kPlayabilityMemoryGrowthMinSamples`, matching
`kMemoryGrowthMinSamples` in `include/blackwall/runtime/memory_telemetry.h`):
below 3 samples `growth_detected` is not a valid growth report and does not
fail `memory_headroom`. The emitted `band`, `rss_bytes`, `peak_rss_bytes`,
`commit_bytes`, `tracked_gpu_bytes`, `peak_tracked_gpu_bytes`, the ceilings,
the per-metric statuses, the drift byte fields and the window duration are not
read by this criterion. The `blackwall.run-memory/1` document of
[`docs/TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section 10.3 carries an optional
`growth` object with the same `samples`, `growth_detected`, drift byte fields
and `window_seconds` when the boot sampled its memory at least twice; the
directory builder carries it into the record's `memory.growth` member and a
single-sample document omits it. An older record without `memory.budget_status` still parses and
fails `memory_headroom` naming `memory.budget_status`; a long run without
`memory.growth` fails naming `memory.growth`, `memory.growth.samples` and
`memory.growth.growth_detected`. The criterion never refuses the record for
these memory fields.

---

## 5.2 `blackwall.playability.evidence/1` audio member (issue #948)

The run evidence record of [`docs/TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section
10.1 carries an `audio` object that the verifier's `audio_present` criterion
reads. It may be the whole `blackwall.av-sync.evidence/1` document of
[`docs/AV_SYNC.md`](AV_SYNC.md) (section 4 row), folded in by the live session
or the offline directory builder. The criterion judges the quality members
below when the object carries them:

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `audio.present` | boolean | Whether audio evidence was recorded. Required; false or absent fails `audio_present`. |
| `audio.within_budget` | boolean | The AV-sync budget verdict. Required when any quality member is present; the criterion requires it true. |
| `audio.failure_count` | number | Whole count of AV-sync budget failures, non-negative. Required with the quality members; the criterion requires zero. |
| `audio.underrun_events` | number | Whole count of contiguous audio starvation stretches, non-negative. Required with the quality members; named in the detail as `underruns`. |
| `audio.overrun_events` | number | Whole count of production overrun events, non-negative. Required with the quality members; named in the detail as `overruns`. |
| `audio.worst_drift_samples` | number | Optional signed whole number of samples at the worst drift point. Named in the detail when present; a non-whole or non-numeric value fails naming the field. |

**The `audio_present` rule.** When the `audio` object carries any of the
quality members above, `audio_present` requires `audio.within_budget` true and
`audio.failure_count` zero; the detail names the worst drift and the
starvation counts whether the criterion passes or fails. A quality member of
the wrong type, a fractional or negative count, or any missing required quality
member fails the criterion naming the field, and the field joins the verdict's
missing-fields union, so `evidence_completeness` fails with it. Allowed
underruns (an AV-sync budget above zero) still pass while `within_budget` is
true and `failure_count` is zero. A legacy record whose `audio` object carries
only `present` keeps the presence-only pass and names the absent quality fields
(`audio.within_budget`, `audio.failure_count`, `audio.underrun_events`,
`audio.overrun_events`, `audio.worst_drift_samples`) in the detail instead of
failing, so older records keep parsing. The criterion never refuses the record
for these audio fields, and unknown members are ignored.

---

## 5.3 `blackwall.playability.evidence/1` input member and the latency rule (issue #949)

The run evidence record of [`docs/TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section
10.1 carries an `input` object that the verifier's `input_present` criterion
reads. It may be the whole `blackwall.input-evidence/1` document of
`include/blackwall/input/input_evidence.h`, folded in by the live session or
the offline directory builder. The criterion judges the latency members below
when the object carries them:

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `input.present` | boolean | Whether input evidence was recorded. Required; false or absent fails `input_present`. |
| `input.latency_sample_count` | number | Whole count of change-to-consumer latency samples recorded. Required with `max_latency_frames`; 0 passes as no latency samples. |
| `input.max_latency_frames` | number | The worst observed change-to-consumer latency, in presented frames. Required with `latency_sample_count`; must not exceed the tier's input latency budget of 2 presented frames (`kMaxInputLatencyFrames`). May also appear under `input.high_water.max_latency_frames`. |

**The `input_present` rule.** When the `input` object carries
`latency_sample_count` and `max_latency_frames`, `max_latency_frames` must not
exceed the tier's input latency budget of 2 presented frames; the detail names
the measured value, the sample count and the budget whether the criterion
passes or fails. A latency member of the wrong type fails naming the field
(`input.latency_sample_count`, `input.max_latency_frames` or
`input.high_water.max_latency_frames`), and the field joins the verdict's
missing-fields union, so `evidence_completeness` fails with it. When neither
latency field is present the criterion keeps the legacy presence-only pass and
names latency as not judged in the detail; when `latency_sample_count` is 0 it
passes as no latency samples. A legacy record whose `input` object carries only
`present` keeps the presence-only pass and names the absent latency fields in
the detail instead of failing, so older records keep parsing. The criterion
never refuses the record for these latency fields, and unknown members are
ignored.

## 5.4 `blackwall.playability.evidence/1` matrix key members (issue #941)

The run evidence record of [`docs/TITLE_BRINGUP.md`](TITLE_BRINGUP.md) section
10.1 carries four optional top-level members the compatibility matrix tool of
[`docs/COMPATIBILITY_MATRIX.md`](COMPATIBILITY_MATRIX.md) keys cells by. Each
is emitted only when non-empty and known, so records without them remain valid
for `VerifyPlayabilityEvidence`:

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `host_class` | string | The Stage 4 host class this run's adapter classifies into (for example `windows-warp`). Generic identifier only: never a title name, path or address. |
| `adapter` | string | The adapter description the boot probe named (for example `warp-basic-render-driver`). Generic identifier only. |
| `date` | string | The UTC date the record was filed under, as `YYYY-MM-DD`. |
| `runner_version` | string | The runner version banner (`kVersionBanner`), read from `boot_report.runner_version` by the directory builder and stated by the live writer from `kVersionBanner`. |

**Emission rule.** Each member's `has_*` flag (or an empty value) keeps it out
of the document: a run that did not classify its adapter, state a date or name
a runner version omits the member rather than inventing one. A record lacking
any of them still parses and the verifier judges it on the members it carries.
The directory builder derives `host_class`, `adapter` and `runner_version`
from `boot_report.json` (additively, left absent when the file does not carry
them) and `date` likewise when `boot-report.json` states one; it never
zero-fills or guesses them. The live writer fills `host_class` and `adapter`
from the boot probe adapter description and Stage 4 host-class classifier, the
UTC date, and the runner version banner.

## 5.5 `build` object in the boot report, boot plan and playability evidence (issue #1105)

Issue #1105 stamps a configure-time build identity into a generated header,
`build/generated/blackwall/build_identity.hpp` (template
[`include/blackwall/build_identity.hpp.in`](../include/blackwall/build_identity.hpp.in),
filled by `CMakeLists.txt`), and emits it as the additive top-level `build`
object of three documents: `blackwall.boot-report/1` (written by the runner on
every boot exit path), `blackwall.boot-plan/1` (written by `--print-plan`) and
`blackwall.playability.evidence/1` (written by the live run-evidence writer and
passed through by the directory builder from `boot-report.json`). The generated
header records only the short commit, the dirty flag, the build type, the
compiler id and version and the UTC build date: no user path, machine name or
source path is written.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `commit` | string | Short commit (up to 12 lowercase hex digits) the binary was configured from, or `unknown` when git is absent or the tree is not a checkout. |
| `dirty` | boolean | True when git reported a modified or untracked worktree at configure time. |
| `build_type` | string | The configured `CMAKE_BUILD_TYPE` (`Release`, `Debug`, ...), or `unknown` when unset. |
| `compiler` | string | Compiler id and version, for example `MSVC 19.44.35230`. |
| `date` | string | UTC build date in `YYYY-MM-DDTHH:MM:SSZ` form, honoring `SOURCE_DATE_EPOCH` when set. |

**Compatibility.** The object is additive. The boot report, boot plan and
playability evidence writers keep every earlier member with its current value,
including the byte-identical `runner_version` string, and the readers tolerate
the `build` object absent: a checked-in evidence fixture or an older document
without it still parses. A boot report `build` member that is present but not
an object, or whose known members have the wrong type, is refused by
`ParseBootReportJson`. The frame-log session `build_id` is the sanitized commit
(with a `-dirty` suffix when dirty), and `blackwall --version` prints the
commit and clean or dirty marker after the unchanged version banner.

## 6. `blackwall.save-evidence/1` save evidence document and the `save` member

Written at run end when `BLACKWALL_SAVE_EVIDENCE_OUT` names a path
([`include/blackwall/runtime/save_evidence.h`](../include/blackwall/runtime/save_evidence.h),
[`src/runtime/save_roots.cpp`](../src/runtime/save_roots.cpp),
[`src/shims/xgameruntime_shim.cpp`](../src/shims/xgameruntime_shim.cpp)), and
folded whole into the `save` member of a `blackwall.playability.evidence/1`
record by the live session and, from `save.json`, by the offline directory
builder.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `schema` | string | Always `blackwall.save-evidence/1`. |
| `key` | string | Generated redacted key: `save-` followed by 16 lowercase hex digits of a 64-bit FNV-1a digest of the first save configuration id opened in the run. Never the configuration id, a title name or a user path. |
| `present` | boolean | True when the save shim served any provider open, committed blob write or blob read-back during the run. |
| `write_count` | number | Blobs committed by successful save updates. |
| `readback_count` | number | Blobs returned successfully by a save read-back. |
| `bytes_written` | number | Total bytes of the committed blobs. |
| `sequence` | number | Monotone event counter: each provider open, committed blob write and blob read-back increments it by one. |
| `readback_ok` | boolean | True when a blob read back matched the bytes recorded for the same root, container and blob, written by this run or by an earlier provider session in the ledger. |
| `restart_ok` | boolean | The restart round-trip verdict: true when a fresh provider opened on the same root read back a blob written through an earlier provider session with the same bytes, either in this process or in an earlier process through the ledger. |
| `restart_scope` | string | Optional, additive (issue #835): `process` (the baseline when the verdict is not proven across processes) or `cross_process` when a read-back matched a ledger entry written by an earlier provider session in a different process. |
| `ledger_ignored` | number | Optional, additive (issue #835): ledger entries or ledger files ignored because the ledger was truncated or malformed. |

**The save evidence ledger (issue #835).** Beside the save root marker, at
the save root path with the suffix `.blackwall-save-ledger`, the shim keeps one
small text ledger: a `blackwall-save-ledger v1` header line and one line per
committed blob with a redacted entry id, content hash, byte count and sequence
(16 lowercase hex digits each for the two digests, decimal for the count and
sequence). It holds no configuration id, container or blob name, title name,
user path or blob bytes, and it is best-effort: a ledger that cannot be written
never fails a save call. A provider open reads the ledger once per run; an
entry not already recorded by this process is a foreign entry from an earlier
process, so a read-back that matches it reports `restart_ok` true with
`restart_scope` `cross_process`. A same-process reopen keeps `restart_scope`
`process`. A ledger with a wrong or missing header is ignored whole and
counted, and a malformed or truncated line is ignored and counted, in
`ledger_ignored`. The offline directory builder accepts a `save.json` without
the two additive members (older records keep their meaning) and refuses one
whose `restart_scope` is not `process` or `cross_process` or whose
`ledger_ignored` is not a whole count.

**The `save_present` criterion.** `blackwall_playability_verify` passes
`save_present` only when `save.present` is true and both `save.readback_ok` and
`save.restart_ok` are true. A record without the `save` member still parses and
fails `save_present`, naming `save.present`, `save.readback_ok` and
`save.restart_ok` as missing fields; a member of the wrong type fails the same
way and never refuses the record. The offline directory builder requires
`save.json` and passes the document through whole as the record's `save`
member; a missing, truncated or malformed `save.json` is refused naming the
file and the criterion.

---

## 7. `blackwall.boot-report/1` `audio_silent_fallback` member (issue #768)

Emitted by `FormatBootReportJson`
([`include/blackwall/runtime/boot_report.h`](../include/blackwall/runtime/boot_report.h),
[`src/runtime/boot_report.cpp`](../src/runtime/boot_report.cpp)) only when the run
created a silent null XAudio2 output engine: the host audio output was
unavailable (`CreateMasteringVoice` fell back to silent output), the host
engine create failed, or `BLACKWALL_XAUDIO2_SILENT=1` forced silence. Every
sample such a run produced was discarded. The member is additive: a run with no
silent fallback writes the document unchanged, without the member, and the
reader `ParseBootReportJson` tolerates the member absent (reading a false, zero
fact) and refuses it when it is present but not an object or a known inner
member has the wrong type.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `occurred` | boolean | True when the silent fallback happened in this process. |
| `count` | number | Whole count of silent null engines created, at least one when `occurred` is true, from the xaudio2_9 shim's process-wide `BlackwallXAudio2SilentOutputStats` query (ordinal 26). |

The formatter reads the fact from the `xaudio2_9.dll` module already loaded in
the process at format time. A boot on the child-process path, where the parent
has no loaded shim, writes the member absent; the diagnosing log line
`[Blackwall][xaudio2_9] silent output fallback: no host audio device, every
sample is discarded` is what `blackwall diagnose` counts into its ranked
`audio` finding.

---

## 8. `blackwall.boot-plan/1` (`blackwall boot --print-plan`)

Emitted by `FormatBootPlanJson`
([`include/blackwall/runtime/boot_plan.h`](../include/blackwall/runtime/boot_plan.h),
[`src/runtime/boot_plan.cpp`](../src/runtime/boot_plan.cpp)), wired to
`blackwall boot <package_dir> --print-plan` in [`src/main.cpp`](../src/main.cpp).
It is the headless boot plan of [`docs/LAUNCHER_REQUIREMENTS.md`](LAUNCHER_REQUIREMENTS.md)
ENV-7 (follow-up 13.7, issue #777): the runner prints one document and exits 0
without mapping the guest image, mapping a package drive letter, reserving the
console address space, publishing a switch or creating a window.

`"schema": "blackwall.boot-plan/1"` is always the first top-level member. Every
top-level member follows, in emitted order:

| Top-level member | Type | Contents |
| :--- | :--- | :--- |
| `schema` | string | Always `"blackwall.boot-plan/1"`. A consumer refuses any other tag and tolerates unknown additive members. |
| `runner_version` | string | The runner version string (`blackwall::kVersionString`). |
| `build` | object | Optional, additive (issue #1105): configure-time build identity with `commit`, `dirty`, `build_type`, `compiler` and `date`, see section 5.5. |
| `stage` | string | The planned stage; `"play"` for `boot`. |
| `package_root` | string | Absolute package directory given on the command line. |
| `title_id` | string | The title id read from the package config; never a title name. |
| `profile` | object | Resolved title profile: `source` (`"explicit"` for `--profile`, `"title-id"` for the default per-title lookup), `loaded` (bool), `path` (string, present only when `--profile` was given explicitly) and `schema_version` (number, present only when a profile file was loaded). The default lookup path is never printed. |
| `mode` | object | The four resolved boot-mode switches: `headless`, `in_process`, `import_routing`, `tls_slot0_redirect` (booleans). |
| `safe_mode` | bool | The resolved safe mode, with precedence explicit flag > `BLACKWALL_SAFE_MODE` > profile key `safe_mode` > off. |
| `safe_mode_set` | array of strings | The enumerated class B switches a safe-mode run turns off, in `docs/ENV_SWITCHES.md` safe-mode set order. |
| `package_drive` | object | `requested` (letter or empty), `available` (first free host letter above the preference from the host drive mask, or empty), `collision` (bool, `available` differs from `requested`), `require_drive` (bool) and `would_refuse` (bool, `require_drive` with a collision). Nothing is mapped. |
| `switches` | object | The effective switches of `EffectiveBootSwitches` (`include/blackwall/runtime/boot_report.h`), same member names as the `switches` object of `blackwall.boot-report/1` section 4; `gpu_backend` is resolved without publishing `BLACKWALL_GPU_BACKEND`. The additive `warm_cache_dir` member (issue #1155) is written only when the caller's `BLACKWALL_PIPELINE_BOOK` value, the profile `cache_dir` key or the run directory resolves, and carries that resolved directory without publishing anything. |
| `command_line` | string | The invocation reconstructed as `blackwall` plus the arguments after the program name, with arguments that carry a space or a quote quoted and inner quotes escaped with a backslash. |

Any refusal keeps the runner's normal exit code 1 and error line: an unknown or
malformed switch value, a package that cannot be inspected and a title profile
the schema refuses (`[boot] Error: title profile rejected: ...`).
`tests/test_boot_report.cpp` resolves a plan in process and runs the built
runner with and without `--profile`, with an unknown switch value and with a
malformed profile.

---

## 9. `blackwall.diagnose/1` `boot_report` member and the bounded boot input (issue #848)

`blackwall diagnose <package_dir>` and `blackwall matrix <package_dir>` pass
`--report` to every bounded boot they run, at `boot-report.json` beside the
run's artifacts (`<output_dir>/boot-report.json` for diagnose and
`<output_dir>/<config.id>/boot-report.json` per matrix configuration), so the
bounded boot writes the same `blackwall.boot-report/1` document a play run does
(13.2 of [LAUNCHER_REQUIREMENTS.md](LAUNCHER_REQUIREMENTS.md)). The diagnose
aggregation parses the document with `ParseBootReportJson` and folds its
classification fields into the additive top-level `boot_report` object of
`blackwall.diagnose/1`; the object is emitted only when a report was requested
or found, so a fixture that names no report path keeps the earlier JSON and
Markdown unchanged.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `state` | string | `"parsed"` when the document parsed as `blackwall.boot-report/1`, `"missing"` when a report was requested and the bounded boot wrote none, `"malformed"` when the reader refused the document. |
| `error` | string | The refusal reason, present only when `state` is `"malformed"`. |
| `exit_class` | string | The report's exit class (`clean`, `guest-fault`, `host-fault`, `guest-exit-nonzero`, `timeout`, `boot-error` or `stall`), present only when `state` is `"parsed"`. |
| `fault_class` | string | The report's fault class (`access-violation`, `illegal-instruction`, `breakpoint`, `stack-overflow`, `fast-fail`, `other` or `none`), parsed state only. |
| `fault_code` | string | The report's own `0x%08X` fault code text, empty when the boot recorded no fault, parsed state only. |
| `last_stage` | string | The last boot stage mark the report carried (`inspect`, `prepare`, `map`, `guest`, `spawn`, `wait`, `first state` or `first present`), emitted only when the report carried one; an older document without it keeps the earlier shape. |
| `armed_env_switches` | object | The armed runner environment switches the boot report carried in its additive `armed_env_switches` object: `count`, the number of catalog switches the process environment set, and `switches`, at most 32 entries sorted by `name`, each with a short token `value`. A path-valued switch carries the value `set` and never its path. Emitted only when the boot report carried the object; an older document without it keeps the earlier shape. |
| `device_lost` | boolean | The report's device-lost flag, parsed state only. |
| `device_lost_reason` | string | The report's device-lost reason (`none`, `removed`, `hung`, `reset`, `driver-internal-error` or `unknown`), parsed state only. |
| `frames_presented` | number | The report's presented frame count, present only when the report carried a non-zero value. |
| `max_frames_stops` | number | The report's maximum-frames cap stop count, present only when the report carried a non-zero value. |
| `device_removal` | object | The memory and frame snapshot the first device removal captured (`tracked_gpu_bytes`, `gpu_budget_bytes`, `gpu_usage_bytes`, `peak_commit_bytes`, `rss_bytes`, `frames_presented`, `in_flight_compiles`, `ms_since_boot`, `compiles_created`, and the issue #1223 COM cache-record counters `com_created`, `com_reused`, `com_resident`, `com_swept`, `com_ceiling_refused`), emitted only when the boot report carried one. A report without the five issue #1223 keys parses unchanged and reads each of them as zero. |
| `unclean_end` | object | The unclean-end marker the previous boot left in `BLACKWALL_UNCLEAN_END_DIR`: `present`, `boot_id`, `started_unix_ms` and `safe_mode`, emitted only when the marker parsed as `blackwall.unclean-end/1`. |

When `state` is `"parsed"` the crash classifier reads its `boot_exit_class`,
`fault_class`, `fault_code`, `device_lost` and `device_lost_reason` input
fields from the report in preference to the bounded outcome and the log scrape;
the record fields and the commit memory class still come from the crash
evidence record and the log. A `fault_code` in another spelling reads as no
code (`ParseBootReportFaultCode`). A `"missing"` or `"malformed"` report falls
back to the prior log scrape and adds one ranked `boot-report` finding naming
the absence or the refusal, and the Markdown prints one `- Boot report: ...`
line beside the artifact line. The object carries no path, title name or guest
address. When the document carries the issue #1201 `armed_env_switches` object,
the diagnose `boot_report` object carries it too and the Markdown `- Boot
report:` line prints `armed env switches <count> (<name>=<value>, ...)`.

---

## 9.1 `blackwall.diagnose/1` `unclean_end` member (issue #954)

`blackwall diagnose` reads the marker file at `BLACKWALL_UNCLEAN_END_DIR` /
`blackwall-unclean-end.marker` when the switch names a directory. A marker
that parses as `blackwall.unclean-end/1` folds into the additive top-level
`unclean_end` object of `blackwall.diagnose/1`: `present` is true, `boot_id`,
`started_unix_ms` and `safe_mode` carry the marker's values, and the crash
classifier reads `unclean_previous_end` / `unclean_previous_boot_id` from it.
A missing marker folds nothing and a malformed marker is counted once and
emits nothing, so a run without a clean marker keeps the earlier JSON and
Markdown byte-identical.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `present` | boolean | True only when the marker existed and parsed as `blackwall.unclean-end/1`. |
| `boot_id` | string | The marker's `boot_id` token (`0x` plus hex digits), present state only. |
| `started_unix_ms` | number | The marker's UTC start time in whole milliseconds, present state only. |
| `safe_mode` | boolean | The marker's safe-mode state of the run that wrote it, present state only. |

When `present` is false (switch unset, marker missing or marker malformed) the
object is absent entirely, and the JSON and Markdown are byte-identical to the
pre-#954 output. The object carries no title name, package name or path.

## 10. `blackwall.title-profile/1` title profile document (`profiles/<title_id>.json`)

A title profile is a user-supplied JSON object read by `LoadTitleProfile`
([`include/blackwall/runtime/title_profile.h`](../include/blackwall/runtime/title_profile.h),
[`src/runtime/title_profile.cpp`](../src/runtime/title_profile.cpp)). The file
carries the integer `version` key instead of the shared `schema` string member,
because the profile was versioned before the tag rule of the top of this
document: `version` 1 is the current shape and carries the tag
`blackwall.title-profile/1` (`kTitleProfileSchema`), and `version` 0, explicit
or absent, is the legacy unversioned shape, accepted under the same version 1
key set. Any other version, a non-integer version or a non-number version is
refused naming the value and the accepted range `0 to 1`.

Every key is optional and absent means the compiled-in default. The parser
refuses malformed JSON, a document that is not an object, a duplicate key
(including a duplicate `version`), an unknown key and a value of the wrong type,
each naming the key or the value. A boolean key accepts a JSON boolean
`true`/`false`; the parser also accepts the JSON number or string spellings `1`,
`0`, `true` and `false` (case-insensitive) and refuses any other value. Several
keys are also CLI flags or environment switches; the boot precedence is
explicit CLI flag > existing environment value > profile key > default.

The version 1 key list, in parser declared order:

| Key | Type | Default (unset) | Effect |
| :--- | :--- | :--- | :--- |
| `version` | number | `0` (legacy) | `1` is this schema, tag `blackwall.title-profile/1`; `0` or the key absent is the accepted legacy shape; anything else is refused. |
| `prefer_warp` | boolean | off | Selects WARP instead of a hardware adapter; publishes `BLACKWALL_PREFER_WARP`. |
| `gpu_backend` | string | `d3d12` | Names the GPU backend (`d3d12` or `vulkan`); publishes `BLACKWALL_GPU_BACKEND`. |
| `shader_override_dir` | string | empty (off) | Directory of `<hash>.dxil` shader overrides; publishes `BLACKWALL_SHADER_OVERRIDE_DIR`. |
| `cache_dir` | string | empty (off) | Warm cache and pipeline book directory (issue #1155). Resolved with the caller's `BLACKWALL_PIPELINE_BOOK` value winning, then this key, then the boot run directory (`--run-dir`); the boot publishes the resolved directory to `BLACKWALL_PIPELINE_BOOK` only when the caller set no value, and reports it as `switches.warm_cache_dir` in the boot plan and boot report. |
| `skip_bink` | boolean | off | Skips Bink pixel decoding while keeping container metadata and timing; publishes `BLACKWALL_SKIP_BINK`. |
| `frame_rate` | number | title's own rate | Frame-rate cap in frames per second, `0` uncapped; publishes `BLACKWALL_FCAP`. |
| `hdr10` | boolean | off | Requests HDR10 presentation; publishes `BLACKWALL_HDR10`. |
| `present_vsync` | boolean | on | Holds presents on the display vblank when on; publishes `BLACKWALL_PRESENT_VSYNC`. |
| `in_process` | boolean | on in the interactive mode | Selects in-process mapping; publishes `BLACKWALL_IN_PROCESS`. |
| `import_routing` | boolean | on in the interactive mode | Arms import routing; publishes `BLACKWALL_IMPORT_ROUTING`. |
| `tls_slot0_redirect` | boolean | on in the interactive mode | Arms the guest TLS slot-0 redirect; publishes `BLACKWALL_TLS_SLOT0_REDIRECT`. |
| `headless` | boolean | off in the interactive mode | Hides the present window; publishes `BLACKWALL_HEADLESS`. |
| `guest_cpu_topology` | string | `console` | The console CPU topology the kernel32 hooks answer with; publishes `BLACKWALL_GUEST_CPU_TOPOLOGY`. |
| `package_drive` | string | `G` | The preferred package drive letter: one letter A to Z, optionally followed by a colon, in either case; publishes `BLACKWALL_PACKAGE_DRIVE`. |
| `require_drive` | boolean | off | Refuses to boot with a named failure when the preferred drive letter cannot be mapped (the `--require-drive` flag sets the same value). |
| `safe_mode` | boolean | off | The safe-mode key; publishes `BLACKWALL_SAFE_MODE` and turns off the documented safe-mode set. |
| `capture_frames` | boolean | off | Count switch `BLACKWALL_CAPTURE_FRAMES`: `true` publishes `1` (the first command-list submission), `false` publishes `0`. |
| `d3d12x_extended_slots` | boolean | off | Publishes `BLACKWALL_D3D12X_EXTENDED_SLOTS`. |
| `d3d12x_format_parity` | boolean | off | Publishes `BLACKWALL_D3D12X_FORMAT_PARITY`. |
| `d3d12x_translate` | boolean | off | Publishes `BLACKWALL_D3D12X_TRANSLATE`. |
| `deferred_cmd_lists` | boolean | off | Publishes `BLACKWALL_DEFERRED_CMD_LISTS`. |
| `deferred_release_queue` | boolean | off | Publishes `BLACKWALL_DEFERRED_RELEASE_QUEUE`. |
| `descriptor_mirror` | boolean | off | Publishes `BLACKWALL_DESCRIPTOR_MIRROR`. |
| `frame_log_gpu_us` | boolean | off | Publishes `BLACKWALL_FRAME_LOG_GPU_US`. |
| `gpu_state_shadow` | boolean | off | Publishes `BLACKWALL_GPU_STATE_SHADOW`. |
| `hud` | boolean | off | Count switch `BLACKWALL_HUD`: `true` publishes `1` (every frame), `false` publishes `0`. |
| `input_device_slots` | boolean | off | Publishes `BLACKWALL_INPUT_DEVICE_SLOTS`. |
| `memory_wait_watcher` | boolean | off | Publishes `BLACKWALL_MEMORY_WAIT_WATCHER`. |
| `mip_residency_guard` | boolean | off | Publishes `BLACKWALL_MIP_RESIDENCY_GUARD`. |
| `net_host_sockets` | boolean | off | Publishes `BLACKWALL_NET_HOST_SOCKETS`. |
| `pipeline_faulted_list` | boolean | off | Publishes `BLACKWALL_PIPELINE_FAULTED_LIST`. |
| `pso_evict` | boolean | off | Publishes `BLACKWALL_PSO_EVICT`. |
| `residency_priority_policy` | boolean | off | Publishes `BLACKWALL_RESIDENCY_PRIORITY_POLICY`. |
| `shader_heap_ceiling` | boolean | off | Publishes `BLACKWALL_SHADER_HEAP_CEILING`. |
| `spill_arena` | boolean | off | Publishes `BLACKWALL_SPILL_ARENA`. |
| `split_submissions` | boolean | off | Publishes `BLACKWALL_SPLIT_SUBMISSIONS`. |
| `thread_placement` | boolean | off | Publishes `BLACKWALL_THREAD_PLACEMENT`. |
| `trim_spare_heap` | boolean | off | Publishes `BLACKWALL_TRIM_SPARE_HEAP`. |
| `vram_slabs` | boolean | off | Publishes `BLACKWALL_VRAM_SLABS`. |
| `xmem_filebacked` | boolean | off | Publishes `BLACKWALL_XMEM_FILEBACKED`. |
| `xmem_open_heap` | boolean | off | Publishes `BLACKWALL_XMEM_OPEN_HEAP`. |
| `xmem_veh_watch` | boolean | off | Publishes `BLACKWALL_XMEM_VEH_WATCH`. |

Each class B key publishes `1` or `0` to its switch only when the environment
does not already set it, and safe mode overrides a class B key that arms a
switch in its disabled set. The two count switches (`capture_frames`,
`hud`) publish `1` or `0` the same way: `true` arms the switch at its smallest
count, and an environment value keeps precedence. The drift test in
`tests/test_title_profile.cpp` enumerates the boolean exact-1 switches from the
switch table and the settings catalog and fails when one has neither a binding
nor an explicit exemption. `docs/ENV_SWITCHES.md` is the source of the switch
effects and defaults.

**Checked-in examples and drift test (issue #860).**
[`tests/fixtures/title-profile/valid-v1.json`](../tests/fixtures/title-profile/valid-v1.json)
is a valid version 1 example carrying every key above, and
[`tests/fixtures/title-profile/legacy-v0.json`](../tests/fixtures/title-profile/legacy-v0.json)
is a legacy `"version": 0` example carrying a subset of the keys.
[`tests/test_schema_docs.py`](../tests/test_schema_docs.py) reads the key set
and its order from the parser source and requires the related-schema row, the
table above and the version 1 example to name the same keys in the same order;
[`tests/test_title_profile.cpp`](../tests/test_title_profile.cpp) parses both
examples through the parser and the verb.

**Validation verb (issue #860).** `blackwall profile validate <path>` validates
one profile file offline through the same parser a boot uses. It prints one
result line, never boots, never reads a package and publishes no switch. Exit
status `0` prints `[profile] valid: <path> schema=blackwall.title-profile/1
version=<n>` on stdout; exit status `1` prints `[profile] refused: <parser
reason>` on stderr for a file the parser refuses or cannot open; exit status
`2` prints `[profile] usage: blackwall profile validate <profile.json>` on
stderr for a usage error. The parser entry is `ValidateTitleProfileFile`; the
handler is `RunProfileValidateCli` in the same header, wired to
`blackwall profile` in [`src/main.cpp`](../src/main.cpp).

---

## 11. `blackwall.conformance-findings/1` conformance findings summary and baseline

The RDNA2 GPU conformance runner
([`tests/test_rdna2_gpu_conformance.cpp`](../tests/test_rdna2_gpu_conformance.cpp))
closes every live run with one machine-readable line beside its human log:

```
[blackwall-conformance-findings] {"schema":"blackwall.conformance-findings/1",...}
```

The document is produced by `FindingsSummaryJson` and read by
`ParseFindingsSummary`
([`include/blackwall/gpu/conformance_findings.h`](../include/blackwall/gpu/conformance_findings.h)).
The checked-in baseline
([`tests/fixtures/conformance/baseline.json`](../tests/fixtures/conformance/baseline.json))
is the same document shape recorded from a known adapter class, so one reader
parses both. The reader refuses a missing or unknown schema tag, a wrong member
type and an unknown outcome.

An adapter class is the triple `vendor` (the PCI vendor ID as lowercase
`0x%04x`), `device_family_class` (the generation the AMD and Intel PCI
classifiers name, `warp` for the software adapter, or the vendor class name)
and `driver_version_class` (the two most significant 16-bit fields of the DXGI
UMD version, `major.minor`, or `n/a` when the adapter answered no version). The
document carries no title data, title name, package path or user path.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `schema` | string | Always `blackwall.conformance-findings/1` and always first. |
| `adapters` | array | One object per adapter that offered a device, in run order. |
| `adapters[].vendor` | string | PCI vendor ID as lowercase `0x%04x` (WARP: `0x1414`). |
| `adapters[].device_family_class` | string | Device family class: `RDNA 2`, `RDNA 3`, `Xe-HPG`, `warp`, `nvidia`, `intel`, `amd`, `other` or `unknown`. |
| `adapters[].driver_version_class` | string | Driver version class `major.minor`, or `n/a` when the adapter answered no version. |
| `adapters[].cases` | array | One object per case the adapter offered an outcome for, in case order. |
| `adapters[].cases[].case` | string | The conformance case name. |
| `adapters[].cases[].outcome` | string | `pass`, `skip`, `finding` or `fail`. |

Triage mode (`BLACKWALL_CONFORMANCE_TRIAGE`) compares a recorded summary with
the baseline per adapter class: `known` is a recorded finding the baseline
records as a finding, `new` a recorded finding the baseline does not record for
that class (a class the baseline lacks included), `fixed` a baseline finding
the run records as a pass, and `changed` any other outcome difference. The
baseline update rule is in
[`RDNA2_GPU_CONFORMANCE.md`](RDNA2_GPU_CONFORMANCE.md#findings-baseline-and-triage).
Record-baseline mode (`BLACKWALL_CONFORMANCE_RECORD_BASELINE=<path>`) writes a
recorded summary in the checked-in baseline shape, keyed by adapter class, as
this same document: the same schema tag and the same members in the same
order, one adapter per block and one case per line. The shape adds no member
and changes no value, so `ParseFindingsSummary` reads a recorded baseline
unchanged.


---

## 12. `blackwall.run-report.v1` `import_disagreements` member

The import routing run report (`blackwall boot --run-report <path>` and
`WriteRunReportJson`) carries an optional additive `import_disagreements`
object. It is written only when at least one import's offline prediction
differed from the route the loader actually bound, so a report with no
disagreements keeps the older document shape and older reports without the
member stay valid.

The comparison uses the fixed class vocabulary `replacement`, `title_dll`,
`windows_dll`, `stub`, `missing` and `unverified`. `missing` is an import the
loader refused to bind and did not stub; `unverified` is an import where only
one side or neither side spoke, so the report records no comparison for it.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `total` | integer | Number of disagreeing imports before the row cap. |
| `cap` | integer | Maximum number of rows written (`32`). |
| `truncated` | boolean | True when `total` exceeds the number of rows written. |
| `pair_counts` | array | One object per distinct predicted and bound class pair, sorted by class order. |
| `pair_counts[].predicted` | string | Offline class from one of the six vocabulary tokens. |
| `pair_counts[].bound` | string | Bound class from one of the six vocabulary tokens. |
| `pair_counts[].count` | integer | Number of imports with this pair. |
| `rows` | array | First `cap` disagreeing imports sorted by module, symbol, predicted and bound. |
| `rows[].module` | string | Normalized imported module name. |
| `rows[].symbol` | string | Import symbol, or `#<ordinal>` for an ordinal import. |
| `rows[].predicted` | string | Offline class from the six vocabulary tokens. |
| `rows[].bound` | string | Bound class from the six vocabulary tokens. |

The `import_routing` object also carries additive `missing` and `unverified`
class counts, so every import is counted once across the six-class vocabulary.
A prediction miss on a required static import emits one named loader diagnostic
line: `[Blackwall][loader] import_routing_prediction_miss module=<name>
symbol=<name> predicted=<class> bound=<class>`.
