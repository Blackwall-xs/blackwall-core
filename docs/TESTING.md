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
- The number of `win32` targets equals the CTest baseline that
  [`TIER3_PROGRESS.md`](TIER3_PROGRESS.md) states, because that baseline is the
  Windows target count. Adding a Windows target therefore updates the baseline
  and the labels in the same pull request.

Adding a non-Windows host target adds a `linux-safe` target and does not change
the Windows baseline. The Windows baseline on `main` at `1b4bc71e` is **217**:
213 `blackwall_add_test` names plus the four literal `add_test` runner blocks
(`test_boot_hello_scarlett`, `test_warm_pipeline_cache`,
`test_boot_rt_showcase`, `test_boot_default_interactive`), including
`test_i621_package_drive` from issue #621, `test_gameinput_readings` from
issue #632, `test_xaudio2_extensible` from issue #641, `test_virtual_query_cache`
from issue #683, `test_placed_shadow_slab_allocator` from issue #682,
`test_streamed_buffer_range_pool` from issue #685,
`test_x64_prologue_relocator` from issue #684, `test_mip_residency_guard`
from issue #686, `test_frame_stall_watchdog` from issue #617 and
`test_skip_contract` from issue #634 and `test_i697_xmem_query_cache` from
issue #697, so the merged tree baseline is 217/217 (217 Windows CTest targets: 213 `blackwall_add_test` names plus 4 literal `add_test(NAME ...)` blocks; 225 managed targets: 217 `win32`, 8 `linux-safe`, 54 `cpu`, 171 `gpu`, 9 `vulkan`).
Issue #637 extends `test_xmem_mapping` and adds no CTest target. Issue #653
extends gate G4 and adds no CTest target.
Issue #677 relabels `test_settings_catalog` from `win32;cpu` to `win32;gpu`,
because it drives the runner and on Windows `blackwall --doctor --json` creates
a D3D12 device, and adds no CTest target. Issue #691 extends
`test_f80_hierarchical_writewatch` and adds no CTest target.
The earlier `main` at `348e3cd7` carried **216** Windows targets (212
`blackwall_add_test` names plus the four literal blocks) and **224** managed
targets (216 `win32`, 8 `linux-safe`, 53 `cpu`, 171 `gpu`, 9 `vulkan`); the
earlier `main` at `4fe96b88` carried **215** Windows targets (211
`blackwall_add_test` names plus the four literal blocks) and **223** managed
targets (215 `win32`, 8 `linux-safe`, 52 `cpu`, 171 `gpu`, 9 `vulkan`);
`main` at `19eb0098` carried **214** Windows targets (210 `blackwall_add_test`
names plus the four literal blocks) and **222** managed targets (214 `win32`,
8 `linux-safe`, 51 `cpu`, 171 `gpu`, 9 `vulkan`); `main` at `d36205f9` carried **208** Windows targets (204
`blackwall_add_test` names plus the four literal blocks) and **216** managed
targets (208 `win32` plus the eight `linux-safe` hosts); `main` at `18e8022f`
carried **207** Windows targets and **215** managed targets.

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
`add_test(NAME ${name} ...)` template line is not a target, and the eight
`linux-safe` host targets are managed separately by the label contract above.
When the count differs from the CTest baseline in
[`TIER3_PROGRESS.md`](TIER3_PROGRESS.md), G4 fails with both numbers and names
the tracker line to update, with the counted figure in the suggested `CTest baseline: **N/N**` replacement. G4 also checks the other current-state forms that state the same figure without that marker (issue #709): the `Test Baseline` line of [`AAA_READINESS.md`](AAA_READINESS.md), the snapshot line of [`HANDOFF.md`](HANDOFF.md) and the branch line of [`TIER3_PROGRESS.md`](TIER3_PROGRESS.md). The merged tree baseline and its Windows and managed profile must match the tracker and `CMakeLists.txt`; historical entries keep the count that was true at their own commit. The same counter supplies `test_count` when
`tools/generate_status.py --build-dir` renders from a build tree; a render without
a build tree still uses the tracker figure, so the generated artifacts quote the
tracker baseline (217/217 on `main` at `1b4bc71e`).

### The CTest skip contract (issue #634)

A test whose live half cannot run on the host reports it through
`tests/skip_report.h`: it exits with code 77 and prints one machine-readable
line `[blackwall-skip] test=<name> reason=<reason>`. Every target that can
skip sets `SKIP_RETURN_CODE 77` in `CMakeLists.txt` (`test_bcpack_gpu`,
`test_f70_validation_matrix`, `test_f70_torture_harness`,
`test_rdna2_gpu_conformance`, `test_d3d12_pipeline_library`,
`test_d3d12_xs_linkage`), so `ctest` lists it as Skipped, not Passed, and the
suite still exits 0. A skipped part inside a test whose live half ran is
recorded with `[blackwall-skip-part] ...` and closed with
`[blackwall-skip-summary] test=... ran=N skipped=M`. `test_skip_contract`
(`win32;cpu`) pins the line format and the exit code path. On the default
`BLACKWALL_PREFER_WARP=1` run 215 of the 217 Windows targets pass and
`test_bcpack_gpu` and `test_d3d12_pipeline_library` are Skipped on the WARP
software adapter; with
`BLACKWALL_PREFER_WARP=0` the other five live-GPU targets run and pass on the
hardware adapter while `test_bcpack_gpu` trips a pre-existing BC3 decode parity
mismatch on the Radeon RX 6750 XT bring-up host, reproduced on the pre-change
control. `python tools/generate_status.py --build-dir build` counts the skipped
targets from the `[blackwall-skip]` line, and the tracker states the skip
figure beside the baseline (`CTest skips on the default run (WARP preferred)`).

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
  `test_vulkan_bridge`, `test_vulkan_quirks`, `test_vulkan_descriptor_heap` and
  `test_udmabuf`.
- `win32` is the whole Windows suite.

The known host driver fault in `test_d3d12_spill_arena` is outside this
contract; the suite history for it is at the top of
[`TIER3_PROGRESS.md`](TIER3_PROGRESS.md).

### Linux host targets

The runner and `blackwall_core` are Windows-only, so a Linux configure builds
only the standalone host targets: the eight targets below are excluded from the
default build and built by name. (CMake still writes a CTest entry for every
target the file registers, so select the host ones by name or with
`-R '_host$'`.) They carry `linux-safe`; the four CPU host tests also carry
`cpu` and the four Vulkan host tests also carry `vulkan`.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON

# The four pre-existing host targets (xmem mapping and the RDNA2 CPU hosts)
cmake --build build --target test_xmem_mapping_host test_rdna2_cpu_host test_rdna2_cfg_host test_rdna2_isa_coverage_host
ctest --test-dir build -L linux-safe -R '_host$' --output-on-failure

# The four portable Vulkan host targets
cmake --build build --target test_vulkan_quirks_host test_vulkan_descriptor_heap_host test_udmabuf_host test_vulkan_bridge_host
ctest --test-dir build -L vulkan -R '_host$' --output-on-failure --verbose
```

Build the targets before selecting them: an `EXCLUDE_FROM_ALL` host target that
was never built fails CTest as a missing executable. `DISPLAY` and
`WAYLAND_DISPLAY` may be empty: none of the eight CTest targets needs a display.
The `cpu-shader-linux` job also builds
`test_placed_shadow_slab_allocator_host` from issue #715 and runs it directly,
without a CTest entry, so the libstdc++ vector move-assignment path is
exercised while the managed CTest target counts stay unchanged. The quirks
table, the descriptor-heap gate, the udmabuf plan and the bridge translation
half pass with no Vulkan device; the live half of `test_vulkan_bridge_host`
prints `[SKIP] translated frame on the device (<reason>)` in the log when the
host has no loadable Vulkan device, and `--verbose` keeps that line visible on
a passing run.

## 3. CI lanes

`.github/workflows/ci.yml` runs these jobs on every push to `main` and every
pull request:

| Job | Runner | What it runs |
| :--- | :--- | :--- |
| `gates` (display name `Gates G1-G4`) | `ubuntu-latest` | `python3 tools/check_gates.py` (G1 to G6, including the G4 registered-target count and the label audit) and the Python unit tests, including `tests/test_test_labels.py`. |
| `build-and-test` | `windows-latest` | Release configure and build with warnings as errors, then `ctest -L cpu` followed by `ctest -L gpu`. |
| `stage4-bench` (display name `Stage 4 bench report`) | `windows-latest` | The Stage 4 benchmark harness and its performance regression gate. |
| `cpu-shader-linux` | `ubuntu-latest` | The RDNA2 CPU host tests on Linux, plus the placed shadow slab allocator host test run directly (not a CTest target). |
| `xmem-mapping-linux` | `ubuntu-latest` | `test_xmem_mapping_host` on Linux. |
| `vulkan-portable-linux` | `ubuntu-latest` | The four portable Vulkan host targets, with an empty display, `--verbose` and the log and JUnit XML uploaded as `vulkan-portable-linux-log`. |

### Optional hardware GPU lanes

Two hardware lanes are defined as manual `workflow_dispatch` jobs. They never
run on a push or a pull request. Trigger one by hand with
`gh workflow run CI --ref <branch> -f live_gpu_windows=true` or
`-f live_gpu_linux_vulkan=true`.

| Job | Runner requirements | What it runs | Evidence artifact |
| :--- | :--- | :--- | :--- |
| `live-gpu-windows` (display name `Live GPU lane (Windows D3D12, manual)`) | A self-hosted Windows x64 runner with a D3D12-capable hardware adapter and the labels `self-hosted`, `windows`, `x64`, `gpu`. | Release configure and build, `blackwall --doctor --json`, then `ctest -L gpu --output-on-failure`. | `live-gpu-windows-evidence`: `live-gpu-adapter.json`, `live-gpu-ctest.xml`, `live-gpu-ctest.log`. |
| `live-vulkan-linux` (display name `Live Vulkan lane (Linux, manual)`) | A self-hosted Linux x64 runner with a Vulkan device and loader (`libvulkan.so.1`) and the labels `self-hosted`, `linux`, `x64`, `vulkan`. | Configure, build the four portable Vulkan host targets, then `ctest -L vulkan -R '_host$' --output-on-failure --verbose`. | `live-vulkan-linux-evidence`: `live-vulkan-ctest.log`, `live-vulkan-ctest.xml`. |

No runner with those labels is registered today, so a manual dispatch waits in
the queue until one exists. The evidence artifacts are uploaded with
`if: always()`, so a failed hardware run still leaves its log and JUnit report
for diagnosis. On the Linux Vulkan lane a device turns the bridge skip into the
live half, whose log line is `[PASS] translated frame: 256 dispatch elements
and ... drawn texels verified on the device`.
