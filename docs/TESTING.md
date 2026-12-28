# Testing: the CTest label contract and the CI lanes

This page states the CTest label contract that issue #570 introduced, the local
command for each label set, and the CI lanes that run them. The build steps are
in [Building & Running Tests](../README.md#building--running-tests) in the
README; the contributing rules are in [CONTRIBUTING.md](../CONTRIBUTING.md).

## 1. The label contract

Every managed CTest target in [`CMakeLists.txt`](../CMakeLists.txt) carries
labels from one fixed vocabulary:

| Label | Meaning |
| :--- | :--- |
| `win32` | The target is built and runs on Windows only. `blackwall_core` is a Windows library, so every `blackwall_add_test` target and every runner `add_test` target is `win32`. A non-Windows configure still lists the CTest entry, but only the `linux-safe` host targets are buildable there. |
| `linux-safe` | The target is defined on a non-Windows host and passes there with no display and no GPU. |
| `cpu` | Audited to run and pass with no graphics adapter, no WARP device requirement and no `dxil.dll` dependency, and deterministic. |
| `gpu` | The GPU-capable lane: may create a D3D12 or Vulkan device, need a graphics adapter or WARP, or drive the Windows runner. |
| `vulkan` | Exercises the Vulkan backend, bridge, translation, quirk table, descriptor-heap gate or udmabuf path. |

The rules, checked by `python tools/check_gates.py` (G6) and by
`python tools/check_test_labels.py`:

- A managed target is one registered by `blackwall_add_test(<name> ...)` or by
  a literal `add_test(NAME <name> ...)` block.
- Every managed target carries exactly one platform label (`win32` or
  `linux-safe`) and exactly one lane label (`cpu` or `gpu`). `cpu` and `gpu`
  are never both on one target, and an unknown label fails the gate.
- `blackwall_add_test` applies the default labels `win32;gpu`. A target joins
  the `cpu` lane only when it is audited to the `cpu` rule above, and then the
  default is replaced explicitly, for example
  `set_tests_properties(test_name PROPERTIES LABELS "win32;cpu")`.
- A literal `add_test` block sets its labels with
  `set_tests_properties(<name> PROPERTIES LABELS "...")`; with none it fails
  G6.
- A `vulkan` target adds `vulkan` to its lane labels, for example
  `"win32;gpu;vulkan"`, `"win32;cpu;vulkan"` or
  `"linux-safe;cpu;vulkan"`.
- The number of `win32` targets equals the Windows target count in the
  generated baseline block of [`TIER3_PROGRESS.md`](TIER3_PROGRESS.md), because
  that count is recomputed from `CMakeLists.txt`. Adding a Windows target
  updates the labels and then runs `python tools/generate_status.py`, which
  rewrites the block; PRs do not hand-edit it.

Adding a non-Windows host target adds a `linux-safe` target and does not change
the Windows baseline. The Windows target count and the managed-target label
counts are stated in the generated baseline block at the top of
[`TIER3_PROGRESS.md`](TIER3_PROGRESS.md), which counts the four literal
`add_test` runner blocks (`test_boot_hello_scarlett`,
`test_warm_pipeline_cache`, `test_boot_rt_showcase`,
`test_boot_default_interactive`) among the Windows targets; run
`python tools/check_test_labels.py` for the current label counts, and PRs do
not hand-edit that block. Per-branch notes from earlier bases are frozen in
[`BASELINE_HISTORY.md`](BASELINE_HISTORY.md).

Run the audit alone with:

```sh
python tools/check_gates.py G6
python tools/check_test_labels.py
```

### The G4 registered-target count (issue #653)

Gate G4 also recomputes the registered CTest target count from `CMakeLists.txt`
without a CMake configure. The accounting rule is one target per unique
`blackwall_add_test(<name> ...)` name plus every literal `add_test(NAME <name> ...)`
line, indented or not, that does not carry the `linux-safe` label. The helper's own
`add_test(NAME ${name} ...)` template line is not a target, and the fourteen
`linux-safe` host targets are managed separately by the label contract above.
When the count differs from the generated baseline block in
[`TIER3_PROGRESS.md`](TIER3_PROGRESS.md), G4 fails with both numbers and names
the count to update, with the counted figure in the suggested `CTest baseline: **N/N**` replacement. The same counter supplies `test_count` when
`tools/generate_status.py --build-dir` renders from a build tree; a render without
a build tree uses the figure the generated baseline block states, recomputed
from `CMakeLists.txt`, so the generated artifacts and the shared baseline header
agree. G4 also fails when a committed baseline block differs from a fresh render
or a document adds a branch-specific `Base Branch:` or `Branch:` line (issue
#670). The other current-state wordings that state the same figure without the
generated block are checked too (issue #709): the `Test Baseline` line of
[`AAA_READINESS.md`](AAA_READINESS.md), the snapshot line of
[`HANDOFF.md`](HANDOFF.md), the branch line of
[`TIER3_PROGRESS.md`](TIER3_PROGRESS.md) and a bare target count in any other
markdown file (README, CONTRIBUTING, ARCHITECTURE and TESTING included). The
merged-tree baseline and its Windows and managed profile must match the tracker
and `CMakeLists.txt`; the tracker, handoff and readiness changelog entries keep
the count that was true at their own base, and the frozen figures in
[`BASELINE_HISTORY.md`](BASELINE_HISTORY.md) are never checked as current.

### The CTest skip contract (issue #634)

A test whose live half cannot run on the host reports it through
`tests/skip_report.h`: it exits with code 77 and prints one machine-readable
line `[blackwall-skip] test=<name> reason=<reason>`. Every target that can
skip sets `SKIP_RETURN_CODE 77` in `CMakeLists.txt` (`test_bcpack_gpu`,
`test_f70_validation_matrix`, `test_f70_torture_harness`,
`test_rdna2_gpu_conformance`, `test_warp_shader_compile`,
`test_d3d12_pipeline_library`, `test_d3d12_xs_linkage`,
`test_golden_frame_corpus`, `test_vulkan_backend`, `test_f73_watchdog`,
`test_dxr_gpu_sanitize`, `test_dstorage_guest`, `test_rdna2_ref_oracle`), so
`ctest` lists it as
Skipped, not Passed, and the suite still exits 0. A skipped part inside a test whose live half ran is
recorded with `[blackwall-skip-part] ...` and closed with
`[blackwall-skip-summary] test=... ran=N skipped=M`. `test_skip_contract`
(`win32;cpu`) pins the line format and the exit code path. On the default
`BLACKWALL_PREFER_WARP=1` run the skipped target is `test_bcpack_gpu`, which
exits 77 on the WARP software adapter (the pass and skip figures are recorded in
the tracker, not restated here). Issue #1023: `test_d3d12_pipeline_library`
now inspects its lifted module's declared wave range, so its wave-free COM
compute module runs on WARP and no longer whole-test skips there. With
`BLACKWALL_PREFER_WARP=0` the other live-GPU targets run and pass on the
hardware adapter while `test_bcpack_gpu` trips a pre-existing BC3 decode parity
mismatch on the Radeon RX 6750 XT bring-up host, reproduced on the pre-change
control. `python tools/generate_status.py --build-dir build` counts the skipped
targets from the `[blackwall-skip]` line, and the tracker states the skip
figure beside the baseline (`CTest skips on the default run (WARP preferred)`).
`test_golden_frame_corpus` (`win32;gpu`) renders the synthetic golden scenes on
the default software-raster adapter and compares them with the committed
manifest and fixtures; an entry marked `adapter=discrete` in the manifest is
reported through `ReportSkippedPart` on WARP and the run exits 0, and on a host
with no D3D12 adapter it reports the skip line and exits 77. Issue #1117 adds
the sRGB target, 4x MSAA resolve and 16-bit HDR10 PQ scenes beside the two
original 8-bit ones. The corpus, the comparator and the regeneration command
are in [FRAME_CAPTURE_REPLAY.md](FRAME_CAPTURE_REPLAY.md) section 8.

### The CTest skip budget and evidence (issue #858)

`tools/check_ctest_skips.py` parses the `Testing/Temporary/LastTest.log`
files of the two Windows CTest calls (`-L cpu` and `-L gpu`), collects the
`[blackwall-skip] test=<name> reason=<reason>` whole-test skip lines and the
`[blackwall-skip-summary] test=<name> ran=N skipped=M` partial-skip lines, and
compares the skip set with `EXPECTED_SKIPS`, the documented map of test name
to reason for the shared Windows runner:

| Test | Expected reason fragment |
| :--- | :--- |
| `test_bcpack_gpu` | `software adapter (WARP)` |
| `test_vulkan_backend` | `vkCreateInstance failed` |
| `test_f73_watchdog` | `this host's WCT answers no cycles` |
| `test_rdna2_ref_oracle` | `no adapter ran a dispatch on this host` |

An expected reason matches when its normalised text is a substring of the
reported reason. The tool exits non-zero on an unexpected skip (naming the
test and reason), a missing known skip, a changed skip reason, or a malformed
or empty log, and `--report` writes a small JSON skip report. Changing the
expected list is a deliberate edit to `EXPECTED_SKIPS` and this table in the
same pull request. The shared runner skips these targets. Issue #1071 moved the
informal return-0 skips onto the contract: `test_vulkan_backend` exits 77 when
no Vulkan instance can be created, `test_f73_watchdog` exits 77 on a host whose
WCT reports no cycles, and `test_rdna2_ref_oracle` exits 77 when no adapter ran
a dispatch (its device-free oracle and lift halves still run). Issue #1023 removed the
`test_d3d12_pipeline_library` entry: its wave-free COM compute module now runs
on WARP, so it only skips when the host has no D3D12 device or lacks the shader
model or wave range the lifted module declares. Issue #565: WARP
compiles the wave-free lifted containers, so `test_rdna2_gpu_conformance` now
runs its live half on the shared runner (three passes, the `trig_preop_f64`
finding and the thirteen skips on WARP's four-lane wave: the six wave-using
cases, `descriptor_table` and the six driver-miscompile shapes, carried as a
`[blackwall-skip-summary]` partial-skip line) instead of whole-test skipping. A
host where no adapter runs a live dispatch still reports the whole-test skip
`no adapter ran a live dispatch` and exits 77. The tool's `--partial` option
reports a missing known skip without failing for a single-label repeat sweep.

The `build-and-test` job runs both CTest calls with `--output-junit` and saves
each run's `LastTest.log` as `ctest-cpu.log` and `ctest-gpu.log`. CTest places
a relative `--output-junit` file in the build directory (`--test-dir build`),
so the step copies `build/ctest-cpu.xml` and `build/ctest-gpu.xml` to the
workspace root before upload. The skip budget step runs after both sets even
when they fail, and the `windows-ctest-evidence` artifact is uploaded with
`if: always()` carrying the workspace-root `ctest-cpu.xml` and `ctest-gpu.xml`,
both logs, `ctest-skip-report.json` and `ctest-durations.json`.

The duration summary records each test's elapsed time from the CTest log's
`Test time = <seconds> sec` line, prints the ten slowest tests, and with
`--duration-baseline` flags a test whose duration is more than 3.0 times its
baseline and at least 5.0 seconds longer. A flagged duration is printed and
recorded under `regressions`; it does not fail the skip budget.

The repeat-run sweep is opt-in with the `ctest_repeat_sweep` manual dispatch
input (default `false`). When it is set, the `build-and-test` job reruns the
`cpu` label set five times after the normal run, writes a JUnit XML and log
for each repeat (copying the XML out of `build/` to the workspace root like the
main run), checks each repeat with `--partial` (so the
shared-runner skip entries in `EXPECTED_SKIPS` are allowed to be absent) and compares its durations against
`ctest-durations.json` from the main run; any failing repeat fails the job. On
a push or pull request the repeat step is skipped.

### Conformance triage in CI

The shared Windows runner (`build-and-test`) also runs conformance triage of the
RDNA2 GPU conformance runner against the checked-in baseline. After the `cpu` and `gpu` CTest label
sets, the job runs `ctest --test-dir build -R test_rdna2_gpu_conformance
--output-on-failure` with `BLACKWALL_CONFORMANCE_TRIAGE=1` and
`BLACKWALL_CONFORMANCE_BASELINE=${{ github.workspace }}/tests/fixtures/conformance/baseline.json`.
The runner prints one machine-readable `[blackwall-conformance-findings]` line,
which the step captures to `conformance-findings.json` and uploads as the
`conformance-findings` artifact.
The live half's whole-test and partial skip lines are left intact, so the CTest
skip budget still matches `EXPECTED_SKIPS`. Triage classifies each recorded
outcome against the baseline as `known`, `new`, `fixed` or `changed` and exits
non-zero on a new finding; the allow-new switch is not set in CI.

The shared runner's conformance triage keeps `EXPECTED_SKIPS` intact; discrete-adapter triage stays a manual hardware step: the `live-gpu-windows` lane runs the same triage on the real discrete adapter only when a maintainer dispatches it (`workflow_dispatch` with `live_gpu_windows=true`), and its findings are uploaded with the `live-gpu-windows-evidence` artifact.

## 2. Running each label set locally

### Windows (the full suite family)

Configure and build once from the repository root, with the same flags CI uses
(see [Fresh clone](../README.md#fresh-clone) for the `vcvars64.bat` step):

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON
cmake --build build
```

List a set before running it; the counts move as targets are added, so ask the
build tree instead of assuming a number:

```bat
ctest --test-dir build -N -L cpu
ctest --test-dir build -N -L gpu
ctest --test-dir build -N -L vulkan
ctest --test-dir build -N -L win32
```

Run each set:

```bat
ctest --test-dir build -L cpu --output-on-failure
ctest --test-dir build -L gpu --output-on-failure
ctest --test-dir build -L vulkan --output-on-failure
ctest --test-dir build -L win32 --output-on-failure
```

- `cpu` is the audited no-GPU set. It must pass on a host with no graphics
  adapter reaching the process.
- `gpu` is every other Windows target: the complement of `cpu` by the `gpu`
  rule, which is what the `build-and-test` CI job runs after the `cpu` set.
- `vulkan` is the Vulkan-focused Windows targets: `test_vulkan_backend`,
  `test_vulkan_bridge`, `test_vulkan_sync2`, `test_vulkan_memory`,
  `test_vulkan_descriptor_buffer`, `test_vulkan_present_ext`,
  `test_vulkan_quirks`, `test_vulkan_descriptor_heap` and `test_udmabuf`.
- `win32` is the whole Windows suite.

The known host driver fault in `test_d3d12_spill_arena` is outside this
contract; the suite history for it is at the top of
[`TIER3_PROGRESS.md`](TIER3_PROGRESS.md).

### Linux host targets

The runner and `blackwall_core` are Windows-only, so a Linux configure builds
only the standalone host targets: the fourteen targets below are excluded from
the default build and built by name. (CMake still writes a CTest entry for every
target the file registers, so select the host ones by name or with
`-R '_host$'`.) They carry `linux-safe`; the six CPU host tests also carry
`cpu` and the eight Vulkan host tests also carry `vulkan`.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON

# The six CPU host targets (xmem mapping, the RDNA2 CPU hosts, the SPIR-V host and the placed shadow slab allocator)
cmake --build build --target test_xmem_mapping_host test_rdna2_cpu_host test_rdna2_cfg_host test_rdna2_isa_coverage_host test_rdna2_spirv_host test_placed_shadow_slab_allocator_host
ctest --test-dir build -L linux-safe -R '_host$' --output-on-failure

# The eight portable Vulkan host targets
cmake --build build --target test_vulkan_quirks_host test_vulkan_descriptor_heap_host test_udmabuf_host test_vulkan_bridge_host test_vulkan_sync2_host test_vulkan_memory_host test_vulkan_descriptor_buffer_host test_vulkan_present_ext_host
ctest --test-dir build -L vulkan -R '_host$' --output-on-failure --verbose
```

Build the targets before selecting them: an `EXCLUDE_FROM_ALL` host target that
was never built fails CTest as a missing executable. `DISPLAY` and
`WAYLAND_DISPLAY` may be empty: none of the fourteen CTest targets needs a display.
The `cpu-shader-linux` job also builds
`test_placed_shadow_slab_allocator_host` from issue #715 and runs it directly.
Since issue #1023 it is registered as a CTest target with the `linux-safe;cpu`
labels, so the `linux-safe` CTest selection (including the sanitizer lane's
`ctest -L linux-safe -R '_host$'`) covers the libstdc++ vector
move-assignment path as well. The quirks
table, the descriptor-heap gate, the udmabuf plan, the descriptor-buffer and
push-descriptor planners, the synchronization2 and timeline semaphore planning
helpers, the Vulkan slab/sparse arena bookkeeping, the HDR10 swapchain and
present wait/timing planning helpers
and the bridge translation half pass with no
Vulkan device; the live half of `test_vulkan_bridge_host`
records `[blackwall-skip-part] test=test_vulkan_bridge part=live-translated-frame
reason=<reason>` and closes with `[blackwall-skip-summary] test=test_vulkan_bridge
ran=10 skipped=1` in the log when the host has no loadable Vulkan device, and
`--verbose` keeps those lines visible on a passing run.

## 3. CI lanes

`.github/workflows/ci.yml` runs these jobs on every push to `main` and every
pull request:

| Job | Runner | What it runs |
| :--- | :--- | :--- |
| `gates` (display name `Gates G1-G4`) | `ubuntu-latest` | `python3 tools/check_gates.py` (G1 to G7, including the G4 registered-target count, the label audit and the G7 wording and switch reader-site check) and the Python unit tests, including `tests/test_test_labels.py`, `tests/test_isa_coverage_check.py` and the golden corpus comparator test `tests/test_frame_diff.py`. |
| `build-and-test` | `windows-latest` | Release configure and build with warnings as errors, then `ctest -L cpu` followed by `ctest -L gpu` with JUnit XML, the `tools/check_ctest_skips.py` skip budget and duration summary uploaded as `windows-ctest-evidence` even on failure, and the opt-in `ctest_repeat_sweep` repeat of the `cpu` set (issue #858). |
| `stage4-bench` (display name `Stage 4 bench report`) | `windows-latest` | The Stage 4 benchmark harness and its performance regression gate. |
| `cpu-shader-linux` | `ubuntu-latest` | The RDNA2 CPU host tests on Linux, plus the placed shadow slab allocator host test run directly (also a `linux-safe;cpu` CTest target since issue #1023). |
| `xmem-mapping-linux` | `ubuntu-latest` | `test_xmem_mapping_host` on Linux. |
| `vulkan-portable-linux` | `ubuntu-latest` | The eight portable Vulkan host targets, with an empty display, `--verbose` and the log and JUnit XML uploaded as `vulkan-portable-linux-log`. |
| `sanitizers-linux` (display name `Linux ASan and UBSan (portable host targets)`) | `ubuntu-latest` | Issue #775: the same portable Linux host targets in a separate `build-sanitize` tree configured with the address and undefined sanitizers, run with the documented sanitizer options and the log uploaded as `linux-sanitizers-log`. Not a required check. |
| `sanitizers-windows` (display name `Windows ASan (device-free runtime, loader and shim targets)`) | `windows-latest` | Issue #1231: a bounded named list of device-free runtime, loader and shim targets in a separate `build-sanitize-win` tree configured with the MSVC address sanitizer (`/fsanitize=address`), run with the documented sanitizer options and the log uploaded as `windows-sanitizers-log`. Not a required check. |

### Per-job `timeout-minutes`

Every job in `.github/workflows/ci.yml` sets `timeout-minutes` sized from observed healthy runtimes with generous headroom, so a stalled job is aborted instead of running until GitHub's default ceiling. A timeout is raised **only** when observed healthy runtime approaches the ceiling: the new limit keeps the observed maximum well below it with headroom, and the change is justified by a measured rerun, never by guesswork.

| Job | `timeout-minutes` | Rationale |
| :--- | :---: | :--- |
| `gates` | `10` | Runs only `check_gates.py` and the standard library unit tests on `ubuntu-latest`; well under ten minutes. |
| `build-and-test` | `30` | Windows configure, build, two CTest label sets, skip budget, evidence upload and optional frame-log probe; headroom for cache misses on the shared runner. |
| `stage4-bench` | `20` | Three bench attempts with retries, warm-cache coverage and sccache stats; the retry wrapper is bounded to three attempts. |
| `cpu-shader-linux` | `20` | Configure, four host targets, one directly-run host test; small Linux build. |
| `xmem-mapping-linux` | `15` | Single mapping-engine target build and run on `ubuntu-latest`. |
| `vulkan-portable-linux` | `15` | Four portable Vulkan host targets with no device; quick Linux build. |
| `sanitizers-linux` | `30` | ASan/UBSan build of fourteen host targets in a separate tree plus two runs under sanitizer instrumentation; keeps the existing `30`. |
| `sanitizers-windows` | `30` | MSVC ASan build of seven device-free runtime, loader and shim targets in a separate tree plus one CTest run under sanitizer instrumentation; headroom for a cold Windows runner. |
| `live-gpu-windows` | `30` | Manual hardware GPU lane; doctor, gpu CTest set, Stage 4 bench at 30 fps and frame-log probe on a self-hosted runner. |
| `live-vulkan-linux` | `30` | Manual Vulkan lane; eight portable Vulkan host targets run against the host device on a self-hosted runner. |

### Docs-only fast path and PR CTest selection (issues #1080 and #1217)

The heavy jobs call the shared `.github/actions/classify-docs-only` composite
action, which runs `tools/classify_docs_only.py` and sets `docs_only=true` when
every changed path is inside the allowlist: `docs/**`, `README.md`, PR report
markdown under `reports/` and the pure-Python gate tests the `gates` job runs.
With `docs_only=true` the `build-and-test`, `stage4-bench` and Linux build jobs
skip their configure, build, test and bench steps while the job status still
completes; the `gates` job always runs the gates and Python tests.

Issue #1217 extends the classifier to a pull request `synchronize` event whose
new head differs from its previous head only by allowlisted documentation (a
generated status block, a PR report or a merge-train docs conflict commit). The
classifier checks the head commit delta against its parent (for a merge commit,
the combined diff that lists the conflict resolution files) and accepts it only
when the previous head already has a completed successful `ci.yml` run for the
same pull request branch. Without that evidence, or when any changed file is
outside the allowlist, the full job runs, so a code change is never skipped.

In the `build-and-test` job, `tools/select_ctest_targets.py` narrows a pull
request run to the CTest targets affected by its changed files:

- a changed `tests/test_<name>.cpp` selects its own `test_<name>` target;
- a changed header or source under `src/gpu`, `src/bench`,
  `include/blackwall/gpu` or `include/blackwall/bench` selects the win32
  targets whose test source includes that header directly or transitively;
- documentation paths, PR reports and Python tests are ignored beside a code
  change (the gates job runs the Python gate tests);
- everything else falls back to the full suite: `CMakeLists.txt`, `.github/**`,
  `tools/**`, the shared core, runtime, shim, loader, kernel and io areas, test
  helpers and fixtures, an unknown path, a source whose header cannot be
  resolved, a header no target includes, or a selection larger than 80 targets.

`push`, `workflow_dispatch` and an unusable change set always run the full
suite. On a subset the job passes the selected targets to `ctest -L cpu -R`
and `ctest -L gpu -R` (only when that label set has selected targets), passes
`--partial` to `tools/check_ctest_skips.py` so an absent expected skip does not
fail the subset, and uploads `ctest-selection.json` in the
`windows-ctest-evidence` artifact. The selection is CI-only and adds no runner
switch, no settings catalog row and no warm cache row.

### Sanitizer lane (issue #775)

The `sanitizers-linux` job on `ubuntu-latest` builds the portable Linux host
targets in their own build tree with the address sanitizer and the undefined
behavior sanitizer, and runs them with documented options. It is a separate job
and a separate build directory, so the three non-sanitizer Linux jobs
(`cpu-shader-linux`, `xmem-mapping-linux` and `vulkan-portable-linux`) keep
their configure flags, behaviour and timing. The job is not a required check in
the `protect-main` ruleset until one clean run is recorded.

The configure step passes:

```sh
cmake -S . -B build-sanitize -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBLACKWALL_WARNINGS_AS_ERRORS=ON \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
```

`RelWithDebInfo` keeps a line table for sanitizer stack traces while still
optimizing. `-fno-sanitize-recover=all` turns every undefined behavior report
into a non-zero exit instead of a warning line.

The run step sets an empty `DISPLAY` and `WAYLAND_DISPLAY`, then runs the CTest
host targets through
`ctest --test-dir build-sanitize -L linux-safe -R '_host$' --output-on-failure --verbose`
(which includes `test_placed_shadow_slab_allocator_host` since issue #1023) and
also runs `test_placed_shadow_slab_allocator_host` directly, with these exact
sanitizer options:

| Variable | Value |
| :--- | :--- |
| `ASAN_OPTIONS` | `detect_leaks=1:abort_on_error=1` |
| `UBSAN_OPTIONS` | `print_stacktrace=1:halt_on_error=1` |

Both runs write to `linux-sanitizers-ctest.log`, uploaded with `if: always()`
as the `linux-sanitizers-log` artifact. A sanitizer report fails the job. A
pre-existing finding is filed as its own issue naming the target and is not
silenced by dropping an option.

First run (CI run 50433682132): seven of the eight CTest host targets and
`test_placed_shadow_slab_allocator_host` pass; `test_xmem_mapping_host` fails at
`tests/test_xmem_mapping.cpp:298`, where the copy-fallback `Reserve` at its
fixed identity hint fails against AddressSanitizer's reserved address space.
The pre-existing finding is filed as issue #806. The options stay as stated
and the target is not skipped.

To reproduce the lane locally on a Linux host:

```sh
cmake -S . -B build-sanitize -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBLACKWALL_WARNINGS_AS_ERRORS=ON \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-sanitize --target test_xmem_mapping_host test_rdna2_cpu_host test_rdna2_cfg_host test_rdna2_isa_coverage_host test_rdna2_spirv_host test_vulkan_quirks_host test_vulkan_descriptor_heap_host test_udmabuf_host test_vulkan_bridge_host test_vulkan_sync2_host test_vulkan_memory_host test_vulkan_descriptor_buffer_host test_vulkan_present_ext_host test_placed_shadow_slab_allocator_host
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 DISPLAY= WAYLAND_DISPLAY= \
  ctest --test-dir build-sanitize -L linux-safe -R '_host$' --output-on-failure --verbose
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ./build-sanitize/test_placed_shadow_slab_allocator_host
```

### Windows sanitizer lane (issue #1231)

The `sanitizers-windows` job on `windows-latest` builds a bounded named list of
device-free runtime, loader and shim targets in their own `build-sanitize-win`
build tree with the MSVC address sanitizer and runs them with documented
options. It is a separate job and a separate build directory, so
`build-and-test` keeps its configure flags, behaviour and timing. The job is
not a required check until one clean run is recorded.

The configure step passes:

```sh
cmake -S . -B build-sanitize-win -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBLACKWALL_WARNINGS_AS_ERRORS=ON \
  -DCMAKE_C_FLAGS="/fsanitize=address" \
  -DCMAKE_CXX_FLAGS="/fsanitize=address" \
  -DCMAKE_EXE_LINKER_FLAGS="/fsanitize=address"
```

`RelWithDebInfo` keeps a line table for sanitizer stack traces while still
optimizing. The named target list is `test_boot_status`, `test_frame_log`,
`test_pe_loader`, `test_loader_import_router`, `test_pe_mapper_contracts`,
`test_d3d12_xs_abi` and `test_xgameruntime_abi`.

The run step prepends the MSVC ASan runtime DLL directory to `PATH`, then runs
the named targets through
`ctest --test-dir build-sanitize-win -R '^(test_boot_status|test_frame_log|test_pe_loader|test_loader_import_router|test_pe_mapper_contracts|test_d3d12_xs_abi|test_xgameruntime_abi)$' --output-on-failure --verbose`,
with these exact sanitizer options:

| Variable | Value |
| :--- | :--- |
| `ASAN_OPTIONS` | `abort_on_error=1:detect_leaks=0:halt_on_error=1` |

The run writes to `windows-sanitizers-ctest.log`, uploaded with `if: always()`
as the `windows-sanitizers-log` artifact. A sanitizer report fails the job. A
pre-existing finding is filed as its own issue naming the target and is not
silenced by dropping an option.

To reproduce the lane locally on a Windows host:

```sh
MSYS_NO_PATHCONV=1 cmake -S . -B build-sanitize-win -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBLACKWALL_WARNINGS_AS_ERRORS=ON \
  -DCMAKE_C_FLAGS="/fsanitize=address" \
  -DCMAKE_CXX_FLAGS="/fsanitize=address" \
  -DCMAKE_EXE_LINKER_FLAGS="/fsanitize=address"
cmake --build build-sanitize-win --target test_boot_status test_frame_log test_pe_loader test_loader_import_router test_pe_mapper_contracts test_d3d12_xs_abi test_xgameruntime_abi
ASAN_OPTIONS=abort_on_error=1:detect_leaks=0:halt_on_error=1 \
  ctest --test-dir build-sanitize-win -R '^(test_boot_status|test_frame_log|test_pe_loader|test_loader_import_router|test_pe_mapper_contracts|test_d3d12_xs_abi|test_xgameruntime_abi)$' --output-on-failure --verbose
```

### Optional hardware GPU lanes

Two hardware lanes are defined as manual `workflow_dispatch` jobs. They never
run on a push or a pull request. Trigger one by hand with
`gh workflow run CI --ref <branch> -f live_gpu_windows=true` or
`-f live_gpu_linux_vulkan=true`.

| Job | Runner requirements | What it runs | Evidence artifact |
| :--- | :--- | :--- | :--- |
| `live-gpu-windows` (display name `Live GPU lane (Windows D3D12, manual)`) | A self-hosted Windows x64 runner with a D3D12-capable hardware adapter and the labels `self-hosted`, `windows`, `x64`, `gpu`. | Release configure and full tree build, `blackwall --doctor --json`, `ctest -L gpu --output-on-failure`, then the Stage 4 benchmark on the hardware adapter (issue #743), the armed frame log probe boot with `BLACKWALL_FRAME_LOG_GPU_US=1` and the report-only performance gate. | `live-gpu-windows-evidence`: `live-gpu-adapter.json`, `live-gpu-ctest.xml`, `live-gpu-ctest.log`, `stage4-hw-30fps.json`, `stage4-hw-bench.log`, `stage4-hw-frame-log.log`, `stage4-hw-gate.log`, `stage4-hw-gate-summary.json`. |
| `live-vulkan-linux` (display name `Live Vulkan lane (Linux, manual)`) | A self-hosted Linux x64 runner with a Vulkan device and loader (`libvulkan.so.1`) and the labels `self-hosted`, `linux`, `x64`, `vulkan`. | Configure, build the eight portable Vulkan host targets, then `ctest -L vulkan -R '_host$' --output-on-failure --verbose`. | `live-vulkan-linux-evidence`: `live-vulkan-ctest.log`, `live-vulkan-ctest.xml`. |

No runner with those labels is registered today, so a manual dispatch waits in
the queue until one exists. The evidence artifacts are uploaded with
`if: always()`, so a failed hardware run still leaves its log and JUnit report
for diagnosis.

On the Windows lane (issue #743) the Stage 4 benchmark runs on the hardware
adapter with `blackwall_bench.exe --present-swapchain --budget-tier 30fps
--require-targets --json stage4-hw-30fps.json`, after the full tree build step
`cmake --build build --config Release --parallel` (issue #1023: the full build
provides every test executable and shim the gpu label set and conformance
triage run). The frame log is armed on the probe boot on the hardware adapter
(`blackwall.exe boot ./build/packages/default_boot_probe --gpu --frames 120`
with `BLACKWALL_FRAME_LOG=1`, `BLACKWALL_FRAME_LOG_PATH=stage4-hw-frame-log.log`
and `BLACKWALL_FRAME_LOG_GPU_US=1` to match `build-and-test`),
because the frame log writer lives in the runner's present path. The
performance gate then runs `python tools/stage4_perf_gate.py --report
stage4-hw-30fps.json --baseline tools/stage4_baseline.json
--expect-budget-tier 30fps --report-only --json-summary
stage4-hw-gate-summary.json`. Until a hardware host-class baseline row is
recorded the threshold step is report-only (docs/BENCHMARKS.md section 6.6):
the gate logs the `REPORT-ONLY` banner and exits 0 even when a threshold fails
or the adapter matches no baseline host class, while a malformed report still
exits 1. The lane never uses the WARP ceiling to fail a hardware run. The
lane's full verification needs a self-hosted Windows runner with a GPU; the
workflow and artifact wiring is the worker-verifiable half. On the Linux Vulkan lane a device turns the bridge skip into the
live half, whose log line is `[PASS] translated frame: 256 dispatch elements
and ... drawn texels verified on the device`.
