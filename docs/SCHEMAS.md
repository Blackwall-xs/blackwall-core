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

`"schema": "blackwall.doctor/1"` is always emitted as the **first** top-level
member on both Windows and non-Windows hosts.

| Top-level member | Type | Contents |
| :--- | :--- | :--- |
| `schema` | string | Always `"blackwall.doctor/1"`. |
| `gpu` | object | `present`, `vendor_id`, `device_id`, `dedicated_vram_bytes`, `shared_system_memory_bytes`, `is_uma`, `gpu_upload_heap_supported`, `recommended_profile`, `description`. |
| `agility_sdk` | object | `available`, `sdk_version`, `feature_tier`. |
| `os_memory` | object | `total_physical_bytes`, `available_physical_bytes`, `commit_headroom_bytes`, `pagefile_warning`. |
| `tdr` | object | `tdr_level`, `tdr_delay_seconds`, `tdr_warning`. |
| `summary` | object | `overall_pass`, `warnings` (array of strings). |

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

Parity, type/clamp consistency, drift detection, and CLI dispatch are verified
by [`tests/test_settings_catalog.cpp`](../tests/test_settings_catalog.cpp).

---

## 3. Related Versioned Schemas

| Schema tag | Producer | Reference |
| :--- | :--- | :--- |
| `blackwall.boot-report/1` | `blackwall boot --report <path>` | [`include/blackwall/runtime/boot_report.h`](../include/blackwall/runtime/boot_report.h) |
| `blackwall.playability.evidence/1` | `BLACKWALL_EVIDENCE_OUT=<path>` | [`include/blackwall/runtime/run_evidence.h`](../include/blackwall/runtime/run_evidence.h) |
| `blackwall.input-evidence/1` | `BLACKWALL_INPUT_EVIDENCE=<path>` | [`include/blackwall/input/input_evidence.h`](../include/blackwall/input/input_evidence.h) |
| `blackwall.av-sync.evidence/1` | `AudioVideoSyncHarness` | [`docs/AV_SYNC.md`](AV_SYNC.md) |
| `blackwall.bench.title/1` | Stage 4 benchmark harness | [`docs/BENCHMARKS.md`](BENCHMARKS.md) |
| `blackwall.frame-log` | `BLACKWALL_FRAME_LOG=1` | [`docs/FRAME_LOG.md`](FRAME_LOG.md) |
