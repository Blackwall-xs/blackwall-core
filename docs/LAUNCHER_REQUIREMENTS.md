# Blackwall Launcher Requirements and Runner-Published Contracts

Status: design requirements, class A documentation. No launcher exists in this
tree on this commit. This document states what Blackwall's own Windows launcher
must do and which contracts the runner must publish, so the runner-side
prerequisites exist before any launcher UI work starts.

Blackwall is a title runner: it maps a title's own x64 code and replaces console
libraries. The launcher starts the runner, prepares its environment, keeps user
settings and collects evidence. It holds no title data, no guest offsets and no
per-title option tables.

Owner legend used in every requirement:

- `[launcher]` the future launcher component.
- `[runner]` the runner binary in this repository (`blackwall`).
- `[packaging]` the release and installer tooling around both.

Sources: a read-only design survey of kept reference launcher trees (see the
workspace notes kept outside this repository), paraphrased here in our own
words. Nothing in this document is copied from those trees, no project is
named, and no value from any title is recorded. Where the survey's design
conflicts with Blackwall's own runner contracts, the runner contract wins.

---

## 1. Scope and non-goals

In scope:

- the requirements a launcher must satisfy and the runner-side facts it reads;
- the environment mapping, run stages, evidence collection, cache ownership,
  presets, migration steps and packaging rules;
- small runner-side deliverables this implies, listed in section 13.

Out of scope: the UI toolkit, the visual design, and the first self-updater
(section 10.2). None of those is needed to fix the contracts.

Each requirement below names the side that owns it. A requirement marked
`[runner]` is the runner's obligation because only the runner knows its own
switches, adapters and cache layout. A requirement marked `[launcher]` is the
launcher's obligation because it concerns user settings, process control or
evidence packaging.

---

## 2. Typed launcher configuration `[launcher]`

| ID | Requirement |
| :--- | :--- |
| LC-1 | The configuration is a typed object with a version number and a per-field default. A missing key takes its default. An unknown key is kept in memory but ignored on load, so a newer file still opens on an older launcher. Unknown keys must never break a start. |
| LC-2 | A UTF-8 BOM is tolerated and stripped before parsing. |
| LC-3 | Clamp on load. Every out-of-range, retired or unsupported value is corrected to its nearest valid value on load. The file is rewritten only when at least one value actually changed, so a clean start never touches the file. |
| LC-4 | Validate before save. Validation checks enum-like strings against their allowed sets, numeric ranges against their bounds, and path fields for existence, absolute form, extension and writability. A failed validation returns human-readable errors and writes nothing. |
| LC-5 | Atomic write. A save stages a temporary file in the same folder, flushes it, then replaces the destination with bounded retries. A scanner briefly holding the destination must not fail the save or leave a half-written file. A failed save keeps the previous file intact. |
| LC-6 | One ordered table holds every key, its type, default, clamp bounds and validator. Nothing else in the launcher defines a key. |
| LC-7 | A rename of a launcher executable or a retired key migrates on load through a small compatibility shim, and a test reads an old file through it. |

Paths that matter for a launch are validated before spawn `[launcher]`:

| Path | Rule |
| :--- | :--- |
| runner executable | exists, absolute, `.exe`, and its canonical target is not the launcher itself and not a file inside the title package |
| title package folder | exists, is a folder, and holds the package manifest the runner expects |
| cache and data roots | absolute, writable, and never the runner's own program folder |
| save root | absolute, writable; the default is the runner's own default when unset |

---

## 3. Settings-to-environment contract `[launcher]` with `[runner]` source

One mapping table is the only place the launcher turns settings into
environment variables. Its rows are derived from the runner's own switch list
(`docs/ENV_SWITCHES.md` today, the versioned settings catalog of section 13
later). The launcher does not hand-maintain a second list of switch names.

Table columns:

| Column | Meaning |
| :--- | :--- |
| setting key | the launcher's typed setting name |
| runner switch | the `BLACKWALL_*` variable that carries it |
| type | bool, enum, integer, decimal or path |
| default | the value when the setting is at its default (omit the variable) |
| accepted values | the exact spellings or range the runner documents |
| launch effect | play, warm-up, diagnostics or more than one |

Illustrative rows (existing documented switches only, not an exhaustive list):

| setting key | runner switch | type | default |
| :--- | :--- | :--- | :--- |
| gpu_backend | `BLACKWALL_GPU_BACKEND` | enum (`d3d12`, `vulkan`) | d3d12 (unset) |
| frame_cap | `BLACKWALL_FCAP` | integer | -1 (unset) |
| pipeline_workers | `BLACKWALL_PIPELINE_WORKERS` | integer, clamped | machine sizing |
| save_root | `BLACKWALL_SAVE_ROOT` | path | runner default |
| safe_mode | `BLACKWALL_SAFE_MODE` | bool | off (unset) |

Rules for building the child environment `[launcher]`:

| ID | Requirement |
| :--- | :--- |
| ENV-1 | The launcher reserves an environment prefix of its own for variables it exports to its helpers. It is never `BLACKWALL_`. Every inherited variable carrying that launcher prefix is removed from the child environment before spawn. |
| ENV-2 | For the runner switches, the mapping table is the complete managed set. Before spawn, the launcher removes every variable in the managed set and writes back the value the current settings plan. A switch at its default is left unset, not written as an empty string. |
| ENV-3 | Any `BLACKWALL_*` variable the user defined outside the managed set passes through untouched. A stale value the launcher itself wrote on an earlier launch cannot leak in, because the managed set is cleared first. |
| ENV-4 | Every spawned process is created from the same one environment-builder function, used by play, warm-up and diagnostics. The exact same environment hash is used for warm-up and for the following play, so the driver cache key matches. |
| ENV-5 | Child stdin is null, stdout and stderr are piped, and colour is turned off. Creation uses no console window. |
| ENV-6 | The child is placed in a job object so Stop ends the whole process tree. A graceful stop asks the title window to close first and terminates the job only after a bounded grace period. |
| ENV-7 | A headless flag set (`--dry-run`, `--print-plan`) prints the planned stage, the resolved environment and the full command line without starting anything. Secrets never appear in that output. Implemented for the play stage (issue #777): `blackwall boot <package_dir> --print-plan` resolves the title profile, the four mode flags, the safe-mode set, the requested and available package drive and the effective switches, prints one `blackwall.boot-plan/1` JSON document (documented in [SCHEMAS.md](SCHEMAS.md)) carrying the reconstructed command line, and exits 0 without mapping the image, mapping a drive letter, reserving the console address space or creating a window. The profile path is printed only when `--profile` was given explicitly. `--dry-run` on `warm-pipeline-cache` and `prepare-shaders` prints its summary without compiling; neither prints a full command line yet. |

---

## 4. Runner-published facts the launcher consumes `[runner]` with `[launcher]` renderer

The launcher renders and validates against runner-published facts. It does not
re-detect hardware with its own adapter calls and does not duplicate the switch
documentation.

| Fact | Available today | Contract the launcher consumes |
| :--- | :--- | :--- |
| Host capability report | `blackwall --doctor --json` prints one JSON object with `gpu`, `agility_sdk`, `os_memory`, `tdr` and `summary` sections, plus `"schema": "blackwall.doctor/1"` as its first member (implemented, follow-up 13.1). The launcher refuses an unknown schema tag and tolerates unknown members. The standalone mirror `tools/preflight_doctor.py [--json]` emits the same `blackwall.doctor/1` member lists without a build, probes the GPU through DXGI and D3D12 COM vtable calls, checks the same colocated and System32 `D3D12Core.dll` locations, and refuses an unknown or missing schema tag with a named error; `--native-json FILE` validates a saved native report and `--prefer-native` runs a built runner when one exists. | The launcher reads `gpu.vendor_id`, `gpu.dedicated_vram_bytes`, `gpu.is_uma`, `gpu.gpu_upload_heap_supported`, `gpu.recommended_profile`, `agility_sdk.feature_tier`, `os_memory.commit_headroom_bytes`, `os_memory.pagefile_warning`, `tdr.tdr_warning` and `summary.overall_pass` for its first-run page, VRAM band and warnings. |
| Runtime version | `blackwall --version` prints the runner version banner and, on the next line, `commit <short> clean` or `commit <short> dirty` from the configure-time build identity (issue #1105) | the launcher caches the answer keyed by the runner file's hash and rejects a runner whose version banner does not start with the expected product identity. A replaced runner file invalidates the cache. |
| Boot plan | implemented (issue #777): `blackwall boot <package_dir> --print-plan` prints one `blackwall.boot-plan/1` document (planned stage, resolved profile source, mode flags, safe-mode set, requested and available package drive, effective switches and the command line) and exits 0 without mapping or starting anything | the launcher refuses an unknown schema tag and tolerates unknown members; it reads the plan to show the resolved launch before spawning the runner (ENV-7) |
| Boot report | implemented (issue #569): `blackwall boot --report <path>` writes the boot-wide report on every boot exit path (`include/blackwall/runtime/boot_report.h`, `src/runtime/boot_report.cpp`); the old import-routing run report is `--run-report` | `blackwall.boot-report/1` (follow-up 13.2, implemented): one JSON object per boot with `schema`, `runner_version`, `exit_class` (`clean`, `guest-fault`, `host-fault`, `guest-exit-nonzero`, `timeout`, `boot-error`), frame counts (`frames_presented`, `frames_refused`, `frames_missed`, `frames_late`), `fault_class`, `fault`, `fault_code`, `device_lost`, `device_lost_reason`, the `warm_cache` counters, the `stages` timings and the `switches` in effect, plus the optional `audio_silent_fallback` object (`occurred`, `count`, issue #768) written only when the run fell back to the silent XAudio2 output, the optional `max_frames_stops` counter (issue #834) written only when the maximum-frames cap stopped the run cleanly and the additive `build` object (issue #1105: `commit`, `dirty`, `build_type`, `compiler`, `date`). A reader (`ParseBootReportJson`) refuses another schema tag and tolerates new members. Since issue #848 `blackwall diagnose` and `blackwall matrix` pass `--report` to every bounded boot they run and the diagnose report carries the parsed fields in a `boot_report` object (see [docs/SCHEMAS.md](SCHEMAS.md) section 9). |
| Option catalog | `docs/ENV_SWITCHES.md` is the single source table; `blackwall settings-catalog` prints `blackwall.settings-catalog/1` (implemented, follow-up 13.3, documented in [docs/SCHEMAS.md](SCHEMAS.md)): one row per switch with name, type, default, accepted spellings or range, clamp, stage applicability and reader site. | The launcher validates every setting edit against this catalog and refuses a catalog whose format tag is not `blackwall.settings-catalog/1`. |
| Title profile | implemented (issue #860): `blackwall profile validate <path>` validates one profile file offline through the parser a boot uses, prints one result line and exits 0 valid, 1 refused with the parser reason, 2 usage error, never booting and never reading a package; `docs/SCHEMAS.md` section 10 publishes the `blackwall.title-profile/1` tag, the full version 1 key list and the checked-in examples `tests/fixtures/title-profile/valid-v1.json` and `tests/fixtures/title-profile/legacy-v0.json` | the launcher validates a profile before saving it (LC-4) instead of discovering a refusal when a boot begins; an unknown version, unknown key, duplicate key or wrong value type is shown with the parser's own reason |

Rules the launcher applies to these facts:

| ID | Requirement |
| :--- | :--- |
| FAC-1 | A doctor report is display and input data, never a gate. A failing doctor summary shows warnings and still allows a launch the user confirms. |
| FAC-2 | Hardware facts used by presets come only from the doctor report. Adapter-name string matching may exist only as a display hint and never changes a setting or refuses a launch. |
| FAC-3 | A malformed report is a named failure of the stage that requested it, not a crash. |

---

## 5. Named run stages `[launcher]` with `[runner]` commands

Every launch is one of three named stages. Each stage owns its own argument
list, built in one function per stage, and its own success contract.

| Stage | Runner command | Purpose |
| :--- | :--- | :--- |
| play | `blackwall boot <package_dir>` with the documented flags for movement, rendering and debug options | run the title |
| warm-up | `blackwall warm-pipeline-cache <book_dir> [--workers N] [--wait-ms N] [--shard I/N] [--processes N] [--dry-run]` | translate the shaders a recorded pipeline book names so the next boot finds them cached |
| diagnostics | `blackwall --doctor --json`, `blackwall settings-catalog`, `blackwall diagnose <package_dir>`, `blackwall matrix <package_dir>`, `blackwall inspect <package_dir>` | host report, settings catalog, bounded diagnostic boot and subsystem isolation matrix |

Stage rules:

| ID | Requirement |
| :--- | :--- |
| STG-1 | Play starts at a normal-or-higher priority. Warm-up starts below normal priority so it never competes with an interactive run. The priority choice is launcher-side policy and does not change the command line. |
| STG-2 | The warm-up success summary is the runner's `[warmup]` line. The launcher parses it strictly as its known key set (`dir`, `shard`, `entries`, `unique`, `warmed`, `failed`, `skipped_bad`, `deferred`, `deferred_bytes`, `preload_stop`, `no_blob`, `shaders`, `bytes`, `slow`, `elapsed_ms`). A missing line, a missing key, a malformed number or an unknown summary shape is a named failure. |
| STG-3 | A warm-up with `failed` above zero is a named failure (`warmup-failed`). A completing warm-up with `entries` above zero and `warmed` at zero, not in `--dry-run`, is a named failure (`warmup-no-progress`). A quiet zero-result warm-up is never shown as success. |
| STG-4 | A warm-up needs a recorded pipeline book, written by an earlier run with `BLACKWALL_PIPELINE_BOOK` set. A fresh install with no book cannot warm; that is a named outcome (`no-book`), not an error the launcher hides, and the launcher never fabricates a book. |
| STG-5 | Warm-up and play use the same runner executable path and the same environment hash. The launcher records the last warm-up's driver version, runner build, translator identity, environment hash and date in its own configuration and compares them before offering the next launch. |
| STG-6 | Each stage writes its own per-run log (section 7) and reports a single terminal outcome. The launcher surfaces the named failure text, not only an exit code. |

**Diagnostic stage launch flags (implemented, issue #769).** `blackwall diagnose
<package_dir>` and `blackwall matrix <package_dir>` accept `--safe-mode`,
`--profile <path>`, `--package-drive <letter>` and `--frames N` beside their own
options, print them in their usage text and pass them to every bounded boot the
command runs. `--package-drive` accepts one letter A to Z, with or without a
trailing colon and in either case, and the resolved value is the uppercase
letter. A malformed package drive, an empty profile path or a missing option
value is a usage error with exit status 2 and no boot. The diagnose JSON report
carries the resolved flags in a `boot_flags` object (`safe_mode`, `profile`,
`package_drive`, `frames`) and the Markdown header names them; the matrix JSON
and text carry the same object and header line. `--frames` was already a
diagnose and matrix option and now also appears in `boot_flags`.

**Diagnostic boot report input (implemented, issue #848).** `blackwall diagnose`
and `blackwall matrix` pass `--report` to every bounded boot they run, at
`boot-report.json` beside the run's artifacts (one per matrix configuration),
so the bounded boot writes the same `blackwall.boot-report/1` document a play
run does. The diagnose report parses it with `ParseBootReportJson`, emits the
additive `boot_report` object (`state`, and for a parsed document `exit_class`,
`fault_class`, `fault_code`, `device_lost`, `device_lost_reason`) and a
`- Boot report: ...` Markdown line, and feeds those fields to the crash
classifier in preference to the bounded outcome and the log scrape. A missing
document and a malformed document are each named as a ranked `boot-report`
finding and fall back to the prior log scrape; a fixture that names no report
path keeps the earlier report shape. `docs/SCHEMAS.md` section 9 documents the
members.

---

## 6. Safe-mode retry `[launcher]` with `[runner]` switch

| ID | Requirement |
| :--- | :--- |
| SAFE-1 | A play run that exits non-zero is retried once, in the same session, with the safe-mode configuration applied. Never more than one retry. A user setting disables the retry. |
| SAFE-2 | Both runs write their own log. The launcher names both log paths in the failure it shows, with the safe-mode log identifiable by name. |
| SAFE-3 | `[runner]` Safe mode needs a runner-side switch or minimal profile that turns off the risky defaults the runner owns. Implemented (issue #588): `BLACKWALL_SAFE_MODE` (or the `safe_mode` title profile key, or `--safe-mode`) turns off the enumerated class B mechanisms listed in the safe-mode set of `docs/ENV_SWITCHES.md`, the switch is a row in that table, and the mapping table above carries its `safe_mode` row. The launcher must not emulate safe mode by inventing undocumented variables. |
| SAFE-4 | `[runner]` A runner run terminated abnormally leaves a marker the runner can read on the next start, so a forced end also offers the safe-mode run once. Implemented (issue #759): with `BLACKWALL_UNCLEAN_END_DIR` set, the runner writes one `blackwall-unclean-end.marker` record (`schema=blackwall.unclean-end/1`, a per-boot id token, the UTC start time and the resolved safe-mode state, no title name and no path) before the guest starts and deletes it only on a clean exit, including the frame-stall watchdog's controlled exit. A stale marker found at start is reported once in the `unclean_end` members of `blackwall.boot-report/1` and, when its run was not already a safe-mode run, arms the one-time `BLACKWALL_SAFE_MODE_RETRY` flag; an explicit `--no-safe-mode` or `BLACKWALL_SAFE_MODE=0` still wins. A marker write or delete failure is logged and never aborts the boot. |

---

## 7. Per-run log and crash or freeze evidence `[launcher]` with `[runner]` data

Per-run log:

| ID | Requirement |
| :--- | :--- |
| LOG-1 | Every stage writes one log per run named with a UTC timestamp in a launcher-owned logs folder. The log's last line is an exit-code line, written even when the child ended abnormally. The launcher reads that line back to classify the run as clean, crashed, stopped by the user, or unrecorded. |
| LOG-2 | Child output is read line by line with a bounded per-line cap held in one launcher constant. A longer line is truncated to the cap and the rest of that line is drained and counted, so a chatty child cannot exhaust memory and the next line starts clean. |
| LOG-3 | Each line is tagged with its source stream. The launcher keeps a bounded in-memory history for its own log view, and the on-disk log is the record of truth. |
| LOG-4 | User name, machine name and profile folder path are replaced with fixed placeholders before the log leaves the machine in a support zip, and in the visible log where practical. |
| LOG-5 | A support zip is built locally from the newest run logs and the launcher's own configuration. It is never uploaded automatically and there is no webhook or network share path in the launcher. The user attaches it by hand. |

Crash and freeze evidence:

| ID | Requirement |
| :--- | :--- |
| CRASH-1 | The launcher writes an unclean-end marker beside the run log when a run starts and clears it when the run ends cleanly. A marker left on disk at the next start means the machine lost power or the process died without the exit path, which the launcher reports as one run that ended uncleanly. |
| CRASH-2 | On a failed run, the launcher asks Windows for display-driver reset, hardware and live-kernel event records covering the run's time window with a margin on both sides. It keeps the event time, event number and event code only, runs the query once per run on a background thread with a time limit, and puts the newest few of each class in the support zip. The query never blocks the failure message. |
| CRASH-3 | `[runner]` `BLACKWALL_DRED` already exists as the expensive breadcrumb switch. After a device-lost failure the launcher turns it on for the next few starts (a bounded count it stores in its own configuration), resets the count on each further loss, and turns it off after a clean exit. |
| CRASH-4 | `[runner]` The runner's own crash report, self-written minidump and crash evidence record stay the runner's job. Each crash writes `blackwall-minidump-<pid>-<tick>-<phase>.dmp` and, beside it under the same `<pid>-<tick>-<phase>` stamp, one `blackwall.crash-evidence/1` JSON record named `blackwall-crash-evidence-<pid>-<tick>-<phase>.json` (phase `guest` or `unhandled`, exception code and name, faulting module and offset class, frames, boot-trace snapshot fields and the switches in effect, with no title name and no host user path). The runner keeps the newest `BLACKWALL_MINIDUMP_KEEP` dump and record groups (default 8, capped at 64) and deletes older groups, both files together, only by its own exact file names; any other file in the folder is left alone. The launcher only collects and packages them, reading the minidump folder the runner documents. |
| CRASH-5 | Crash evidence is classified by a first-match rule table over the collected evidence classes (device removed, out of memory or commit limit, access violation, hang or watchdog, no boot, clean exit). Each match carries a confidence label (high, medium, low). Rules name evidence classes and codes, never a title, a store, or a per-title pattern. |
| CRASH-6 | The launcher reports a lost card or a repeated failure class as a warning the user can act on, such as lowering a preset band or rerunning diagnostics. It never silently changes the title's own files. |

**Local support bundle assembler (implemented, issue #853).**
[`tools/support_bundle.py`](../tools/support_bundle.py) is the local reference
assembler over the log redaction contract and the bundle layout of
`docs/CRASH_EVIDENCE.md`: `python tools/support_bundle.py RUNS_DIR --out
BUNDLE_DIR [--include-dump]` keeps the newest three runs, redacts every
collected text file, enforces the per-file and bundle caps, writes the
`blackwall.support-bundle-manifest/1` manifest and refuses the bundle on a
residual match. The minidump is opt-in only and the tool never uploads
anything, so the LOG-5 local, hand-attached support archive has a runner-side
tool with no network path.

---

## 8. Cache ownership and translator-identity retirement `[runner]` cache, `[launcher]` policy

| ID | Requirement |
| :--- | :--- |
| CACHE-1 | Cache folders belong to one Blackwall install. The launcher never points the runner at another install's cache folder and never reads or writes another install's cache. A portable configuration moved to another machine finds its own cache root through the runner's default or the user's explicit path. |
| CACHE-2 | `[runner]` Cache entries are partitioned by adapter and driver, so an entry compiled on one card and driver is not served to another. The launcher displays cache size and the age of the last warm-up from the folder structure the runner documents. |
| CACHE-3 | `[runner]` The runner computes a translator identity from its own sources or build. A different translator retires old translated shaders and driver blobs: it renames each old entry aside first (a rename, never an empty-in-place delete when a rename is possible), writes the new translator mark last, and only then lets an aside sweep remove the retired entries with bounded retries. |
| CACHE-4 | `[runner]` A crashed retirement cannot make the next start delete new data, because the new mark is written last. The aside sweep never follows junctions or symbolic links. An oversized decoded-data folder is retired together with the shaders it belongs to. |
| CACHE-5 | The launcher and the runner remove only files Blackwall itself wrote. A foreign file in a cache or override folder is reported as a warning, never deleted. |
| CACHE-6 | There is no download of shader packs, runtime file sets or any third-party binary on the launch or warm-up path. All cache content is produced locally. |

---

## 9. VRAM-band presets and vendor normalization `[launcher]`, facts from `[runner]`

| ID | Requirement |
| :--- | :--- |
| PRESET-1 | Presets are bands over the dedicated VRAM figure from the doctor report, with an explicit safe floor for each band (for example a band that assumes overlay headroom below the card's total). Thresholds are launcher policy, stated in one table and easy to change. |
| PRESET-2 | Unknown memory has a defined answer: an absent, UMA or unreadable VRAM figure selects the lowest band with a visible warning, never the highest band. A tier clamped down from the user's choice is shown as clamped. |
| PRESET-3 | A preset writes a bounded set of launch options. Applying a band is not a reset of the user's non-launch settings. The user may override a clamp explicitly, and the override is labelled. |
| PRESET-4 | Vendor normalization runs per launch on the computed launch plan, using `gpu.vendor_id` from the doctor report: options only one vendor's driver honors are turned off for another vendor's card in the plan. Saved choices are never rewritten, so one portable configuration launches cleanly on another machine. |
| PRESET-5 | No adapter-name list and no minimum driver version act as a gate. A name match is a display hint only. Driver version and age are shown as information and may raise a warning, never a refusal. |
| PRESET-6 | Cards with unified memory or shared memory handle VRAM bands through the doctor report's `is_uma` and `shared_system_memory_bytes` figures, not through a separate probe of the launcher's own. |

---

## 10. Update and migration steps `[launcher]` with `[packaging]`

### 10.1 Configuration migration steps

| ID | Requirement |
| :--- | :--- |
| MIG-1 | The launcher keeps a compiled-in, ordered list of migration steps. Any jump from an older version runs every step newer than the stored version once, in order. |
| MIG-2 | Each step touches launcher-owned files only. It is idempotent and crash-safe, keeps unknown keys and comments in any text configuration it edits, and is never modified after the release that introduced it. |
| MIG-3 | A per-step record in the launcher's own configuration is written whole before the step and after it. The files a step may change are copied once per update, and the last few copies are kept. |
| MIG-4 | A failing step puts the copied files back, is retried across a bounded number of starts, and is then left out with a visible notice. A step finishes in seconds and uses no network, no registry, no elevation and no child programs. |
| MIG-5 | Tests replay the step list from real configuration files of the first and each later release, so an old file is proven to open on the current launcher. |

### 10.2 Self-update

The first launcher ships no self-updater. Replacing files can wait until a
first launcher exists and can be replaced by hand. When an updater is added,
the minimum contract is:

| ID | Requirement |
| :--- | :--- |
| UPD-1 | Compare versions only (ordered version numbers including a pre-release channel). Download from one allowlisted host and one allowed asset prefix. |
| UPD-2 | Read size and SHA-256 from release metadata, verify both before extraction, and refuse a mismatched file. |
| UPD-3 | Extract with a member allowlist that rejects parent and absolute paths and never writes outside the program's own folders. |
| UPD-4 | Refuse to update while a run is active. Move the old files aside and restore them on failure. Hand over only after the old process has exited. Never replace the running executable in place. |
| UPD-5 | Install no third-party binaries and no title content. |

---

## 11. Packaging and version rules `[packaging]`

| ID | Requirement |
| :--- | :--- |
| PKG-1 | One version number is shared by the launcher and the runner. The packager refuses a version mismatch between them. |
| PKG-2 | The packager refuses a dirty runner checkout. The translator identity is derived from the runner sources at package time and recorded in the package, so the shipped launcher and runner agree on it. |
| PKG-3 | The package records a checksum manifest of its own files and the installer verifies it. |
| PKG-4 | The launcher needs no browser runtime. If a future UI choice adds a runtime dependency, the launcher checks for it before opening a window and exits with a readable message when it is absent. |
| PKG-5 | A first run means no launcher configuration file. A broken or unreadable configuration file is a named error with the recover option, never silently treated as a first run. |
| PKG-6 | Only one launcher instance runs at a time. A close request is held while a run or an update is in progress. |
| PKG-7 | The launcher refuses to run elevated and installs no global hooks. |
| PKG-8 | At open and on Play, the launcher shows a low-disk-space notice when the cache drive is under its stated floor. The floor is packaging policy and documented where the user sees it. |
| PKG-9 | The title folder check is fast and a missing expected file is a warning, not a refusal; the runner decides whether a package is usable. |
| PKG-10 | Saves from an older install are copied from the old location read-only into the new one. The old install's files are never modified. |

---

## 12. Top traps to avoid

1. **Per-title tables in the launcher.** No title option lists, store
   identifiers, title settings keys or title language lists. The launcher is
   title-agnostic; title settings belong to the title and the user, and
   Blackwall records no title-specific values anywhere.
2. **Downloads at launch or warm-up.** No remote shader packs, no runtime file
   sets, no third-party binaries fetched while the user waits.
3. **Automatic log upload.** No webhook, no automatic upload, no on-by-default
   sharing switch. The support zip is local and attached by hand.
4. **Adapter-name lists and minimum driver versions as gates.** They rot with
   each hardware generation. Use them as display hints with a safe unknown path.
5. **In-place replacement of the running executable.** Swap a directory or
   move files aside; never overwrite the running binary.
6. **Rewriting title-owned config files at every launch.** Prefer the
   launcher-owned environment table and leave the title's own menus to the user.
7. **Non-atomic configuration writes without retry.** A scanner holding the
   file turns a save into a lost configuration.
8. **Strict unknown-field rejection without a schema number.** Unknown keys must
   be ignored so an older launcher still opens a newer file.
9. **Unbounded child output or evidence parsed from a truncated line.**
   Bound the line, drain the rest, and never parse a cut line.
10. **An untracked browser runtime dependency.** Check it before opening a
    window or ship a single native binary.

---

## 13. Runner-side follow-ups

These are the runner-side deliverables the requirements above depend on.
Items 13.1, 13.2, 13.3, 13.4, 13.5, 13.6 and 13.7 are implemented.

| ID | Deliverable | Owner | Status & Why |
| :--- | :--- | :--- | :--- |
| 13.1 | `"schema": "blackwall.doctor/1"` as the first member of `blackwall --doctor --json` output, documented in [docs/SCHEMAS.md](SCHEMAS.md) | `[runner]` | Implemented (`FormatPreflightDoctorReportJson`, `src/runtime/preflight_doctor.cpp`); the launcher refuses an unknown format tag and tolerates unknown members |
| 13.2 | A boot report JSON with schema `blackwall.boot-report/1`, written by `--report` on every boot exit path (implemented by issue #569; the import-routing report is `--run-report`) | `[runner]` | Implemented; the launcher reads exit class, frames, device-lost flag, fault line and warm statistics instead of scraping stdout |
| 13.3 | A settings catalog source of truth: the switch table stays `docs/ENV_SWITCHES.md`, plus `blackwall settings-catalog` printing `blackwall.settings-catalog/1` (documented in [docs/SCHEMAS.md](SCHEMAS.md)) | `[runner]` | Implemented (`FormatSettingsCatalogJson`, `src/runtime/settings_catalog.cpp`, wired in `src/main.cpp`); one source for validation, so the launcher cannot drift from the runner's switch list |
| 13.4 | The safe-mode switch `[runner]` needs, plus its row in `docs/ENV_SWITCHES.md` and the launch mapping table | `[runner]` | Implemented (issue #588): `BLACKWALL_SAFE_MODE` (profile key `safe_mode`, CLI `--safe-mode`/`--no-safe-mode`), its row and the documented safe-mode set in `docs/ENV_SWITCHES.md`, and the `safe_mode` row of the mapping table above; verified by `test_i588_safe_mode_profile` |
| 13.5 | A test (`tests/test_settings_catalog.cpp`) that runs `blackwall settings-catalog` and checks every row against `docs/ENV_SWITCHES.md` | `[runner]` | Implemented; keeps the single source honest |
| 13.6 | The runner-owned unclean-end marker SAFE-4 needs, the `BLACKWALL_UNCLEAN_END_DIR` directory switch (default unset, marker off) and the one-time `BLACKWALL_SAFE_MODE_RETRY` flag, both rows in `docs/ENV_SWITCHES.md` | `[runner]` | Implemented (issue #759): `include/blackwall/runtime/unclean_end_marker.h`, `src/runtime/unclean_end_marker.cpp`, wired in `src/runtime/emulator.cpp`; a stale marker is reported in the `unclean_end` members of `blackwall.boot-report/1` and arms safe mode once; verified by `test_unclean_end_marker` and `test_boot_report` |
| 13.7 | The headless boot-plan printer of ENV-7: `blackwall boot <package_dir> --print-plan` prints one `blackwall.boot-plan/1` JSON document with the planned stage, the resolved profile source, the four mode flags, the safe-mode set, the requested and available package drive, the effective switches and the reconstructed command line, exits 0 and maps nothing (issue #777) | `[runner]` | Implemented (`ResolveBootPlan` and `FormatBootPlanJson`, `include/blackwall/runtime/boot_plan.h`, `src/runtime/boot_plan.cpp`, wired in `src/main.cpp`); verified by `test_boot_report`, which resolves a plan in process and runs the built runner with and without `--profile`, with an unknown switch value and with a malformed profile |

The safe-mode switch of 13.4 has its `BLACKWALL_SAFE_MODE` row and the
documented safe-mode set in `docs/ENV_SWITCHES.md`.

---

## 14. Honest limits

- No launcher exists and nothing here was built or run. The requirements are
  design statements for future work.
- `blackwall --doctor --json` exists and emits `"schema": "blackwall.doctor/1"`
  as its first member (13.1, documented in [docs/SCHEMAS.md](SCHEMAS.md)).
- The standalone mirror `tools/preflight_doctor.py` emits the same
  `blackwall.doctor/1` member lists on Windows and the same `schema` plus
  `error` shape on non-Windows hosts, probes the GPU through DXGI and D3D12
  COM vtable calls at the native Gen9 thresholds, and checks the same colocated
  and System32 `D3D12Core.dll` locations. Its answers are still a second
  implementation checked by schema parity and host runs, not proven identical
  to the native doctor on every driver; the launcher can consume a native
  report through `--native-json` or `--prefer-native` when a build is present.
  The launcher-side call is not coded anywhere because no launcher exists yet.
- A boot-wide report JSON exists since issue #569 (13.2): `blackwall boot
  --report <path>` writes `blackwall.boot-report/1` on every exit path, and
  the import-routing journal is now `--run-report`. A child-process boot with
  the child run-state page (`BLACKWALL_CHILD_RUN_STATE`, issue #747) fills the
  boot report `frames_presented` and `frames_refused` from the page the child
  shim publishes, and the frame-stall watchdog covers the child boot; a child
  that never marked the page ready is reported absent and leaves the frames
  zero rather than a measured zero. An in-process fast-fail never reaches the
  last-chance crash filter.
- `blackwall boot <package_dir> --print-plan` exists (issue #777, 13.7) and
  prints `blackwall.boot-plan/1`. It describes the play stage only, the
  available package drive is the first free host letter above the preference
  from the drive mask (not a mapping attempt), and `--dry-run` on the warm-up
  stages still prints only its summary line rather than a full command line.
- `blackwall profile validate <path>` exists (issue #860) and validates one
  title profile file offline through the parser, with the schema tag and the
  full version 1 key list published in [docs/SCHEMAS.md](SCHEMAS.md) section
  10; the launcher-side validation call and the save gate are not coded
  anywhere because no launcher exists yet.
- `blackwall settings-catalog` exists and emits `blackwall.settings-catalog/1`
  (13.3, verified against `docs/ENV_SWITCHES.md` by `test_settings_catalog`,
  13.5). The safe-mode switch (13.4) exists as `BLACKWALL_SAFE_MODE` and is
  documented in `docs/ENV_SWITCHES.md`; the launcher retry loop of SAFE-1 and
  SAFE-2 is not coded anywhere because no launcher exists yet.
- The warm-up stage exists as `blackwall warm-pipeline-cache` and its `[warmup]`
  summary line is the contract; the strict parser and the named failures are
  launcher requirements not yet coded anywhere.
- The VRAM band floors, the low-disk floor, the event window margins and the
  retry counts are launcher policy to be chosen and measured in implementation.
  This document does not fix their numbers.
- The rule table, presets and evidence classes were read as design from the
  survey; none was validated against a running launcher.
- Reference trees were read only; no binary, installer or launcher from them
  was executed.
