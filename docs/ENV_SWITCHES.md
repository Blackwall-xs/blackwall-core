# Blackwall Environment Switches

Every `BLACKWALL_*` environment switch read by the runner (`src/` and `include/`) is listed here once, with its default when unset, its effect and where it is read. Switches consumed only by the synthetic test titles and the test harness are listed in the second table.

A row marked "exact `1`" accepts only that spelling: an absent, empty or other value leaves the default behaviour. Where a row states a range or a fallback, a value outside it keeps the default unless the row says otherwise. The runner publishes several switches itself before a title or shim starts; those rows name the publishing site in the "Where read" column.

`BLACKWALL_TRACE_AV` is an alias of `BLACKWALL_AV_TRACE`. It is not a separate switch: both readers accept either name, and the alias stays only for older scripts. New runs should set `BLACKWALL_AV_TRACE`. The two readers do not accept the same values: the shared trace flag (`src/runtime/av_trace.cpp`) needs exact `1`, while the trace vectored exception handler install (`src/runtime/crash_report.cpp`) triggers on any set value, `0` included.

The default boot mode is the named `interactive` mode: in-process mapping, import routing, TLS slot-0 redirect and a visible window. `--mode child` (or `--child-process`) selects the child-process path. The four boot-mode profile keys are `in_process`, `import_routing`, `tls_slot0_redirect` and `headless`, and their precedence is explicit CLI flag > existing environment value > profile key > interactive default. Explicit CLI flags override both the mode and the profile.

## Runner switches

| Name | Default | Effect | Where read |
| :--- | :--- | :--- | :--- |
| `BLACKWALL_ASYNC_SUBMIT` | off | Any non-empty value except `0`, `off` or `false` arms the asynchronous submission path; read once per process. | `src/gpu/async_submit.cpp` |
| `BLACKWALL_AUDIO_RATE_STRETCH` | on | The exact spellings `0`, `off`, `false`, `OFF` or `FALSE` turn off the adaptive rate stretch in the null XAudio2 output; any other value or unset keeps it on. | `src/shims/xaudio2_null_output.cpp` |
| `BLACKWALL_AV_TRACE` | off | Exact `1` arms the shared first-chance access-violation trace; the trace vectored exception handler installs on any set value, `0` included. `BLACKWALL_TRACE_AV` is an alias. | `src/runtime/av_trace.cpp`, `src/runtime/crash_report.cpp`, published by `src/runtime/bounded_boot.cpp` |
| `BLACKWALL_BCPACK_CACHE_DIR` | unset (cache off) | Directory for `.bcpack` decode cache entries; an empty value leaves the cache off. | `src/io/dstorage_codec.cpp` (name in `include/blackwall/io/dstorage_codec.h`) |
| `BLACKWALL_BOOT_TRACE` | off | Any non-empty value not starting with `0` arms the boot trace; the runner publishes it from `--boot-trace`. | `src/runtime/boot_trace.cpp`, `src/runtime/emulator.cpp` |
| `BLACKWALL_CACHE_DUMP_DIR` | unset (off) | Directory where refused BCPack cache blocks are dumped, capped at 64 files per boot. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_COMMIT_HEADROOM_FLOOR_BYTES` | 4 GiB | Floor in bytes for the commit-headroom guard; an absent, empty, non-decimal or zero value keeps 4 GiB. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/commit_headroom.h`) |
| `BLACKWALL_CORES` | unset (automatic) | Processor selection for thread placement; the runner publishes it when a selection was given, and an empty or unset value means automatic. | `src/runtime/hle_api.cpp`, published by `src/runtime/emulator.cpp` |
| `BLACKWALL_D3D_DEBUG_ECHO` | off | A value starting with `1` echoes every debug-print message the device-lost trap intercepts to stderr. | `src/runtime/device_lost_trap.cpp` |
| `BLACKWALL_D3D_LOST_TRAP` | off | A value starting with `1` installs the device-lost debug-print trap at startup. | `src/runtime/device_lost_trap.cpp` |
| `BLACKWALL_D3D12_DEBUG` | off | A value starting with `1` forces the D3D12 debug layer on, including in real-title mode. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_D3D12X_EXTENDED_SLOTS` | off | A value starting with `1` turns on the console extended device and command-list slots. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_D3D12X_FORMAT_PARITY` | off | A value starting with `1` turns on cross-dimension SRV translation, console render-target stand-in formats and derived PSO rebuild. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_D3D12X_TRANSLATE` | off | A value starting with `1` turns on the console-to-PC D3D12.X translation layer. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_DESCRIPTOR_HOST_LIMIT` | 1000000 | Host ceiling on a shader-visible heap, in descriptors; absent, empty, non-decimal or zero keeps 1000000, and the effective limit applies a floor of 64. It is probed once before the first pipeline is translated, and the probe logs one line `[Blackwall][view-heap] host_limit=<n> null_slot=<n> source=<env|default>`. The limit is a real ceiling at heap creation: a shader-visible CBV/SRV/UAV or sampler heap with more slots than the limit is built at the limit whether or not `BLACKWALL_DESCRIPTOR_MIRROR` is armed, its last slot (`limit - 1`) is reserved as the null slot (a null view, or a point sampler on a sampler heap) and the mirror pools only the `limit - 1` slots before it; a view index a shader computes past the limit is clamped to the null slot by the emitter, and the limit is folded into the lift cache key so changing the switch invalidates cached translations. | `src/gpu/descriptor_mirror.cpp`, `src/gpu/rdna2_lifter.cpp`, `src/gpu/shader_ir.cpp`, `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/descriptor_mirror.h`) |
| `BLACKWALL_DESCRIPTOR_MIRROR` | off | Exact `1` arms the console descriptor heap mirror; any other value leaves it off. The mirror is still used with the switch off for the view-heap ceiling above and for the F65 adapter ceiling; with it off no other heap is pooled and no slot is tracked. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/descriptor_mirror.h`) |
| `BLACKWALL_DEVPROXY_WATCH` | off | A non-empty value not starting with `0` arms the device-proxy header watch; reports go to stderr. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_DISABLE_ECOQOS` | unset (throttling disabled) | Exact `0` restores the host's execution-speed throttling; unset or any other value keeps execution-speed throttling disabled. Timer-resolution throttling is suppressed independently. | `src/runtime/ecoqos.cpp` (name in `include/blackwall/runtime/ecoqos.h`) |
| `BLACKWALL_DRED` | off | A value starting with `1` arms the expensive DRED breadcrumb-context capture; the base auto-breadcrumb and page-fault capture stays on regardless. | `src/gpu/dred_forensics.cpp`, published by `src/runtime/bounded_boot.cpp` |
| `BLACKWALL_DUMP_FRAME` | unset (off) | Path prefix for frame dumps; when set, frames listed in `BLACKWALL_DUMP_FRAME_AT` are written as BMP files named `<prefix>_<frame>.bmp`. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_DUMP_FRAME_AT` | `5,30,90` | Comma-separated frame numbers to dump when `BLACKWALL_DUMP_FRAME` is set. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_DXIL` | empty (newest Windows Kits `dxil.dll`) | Path to the `dxil.dll` the validator loads. | `src/gpu/dxil_validator.cpp` |
| `BLACKWALL_DXIL_DUMP_DIR` | unset (off) | Directory where lifted DXIL containers, refused modules, refused cache records and root signatures are dumped. | `src/gpu/dxil_lifted_dump.cpp`, `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/bounded_boot.cpp` |
| `BLACKWALL_DXIL_PASSTHROUGH` | `auto` | `auto` passes through on an AMD adapter and refuses elsewhere; `on` passes through on any vendor; `off` refuses on any vendor. Unset, empty or unparseable behaves as `auto`; the words are case-insensitive. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/dxil_validator.h`) |
| `BLACKWALL_DXIL_VALIDATE` | off | `on`, `1`, `true` or `yes` puts the in-process validator verdict back on the runtime path for one boot; `off`, `0`, `false`, `no`, unset or unparseable leaves it off. | `src/gpu/dxil_validator.cpp` (name in `include/blackwall/gpu/dxil_validator.h`) |
| `BLACKWALL_EMULATE_MESH_SHADERS` | auto | `0`, `off` or `false` forces mesh-shader emulation off; any other value forces it on; unset or empty follows the host probe (on only when the host was probed and reported mesh tier 0). | `src/gpu/d3d12_core_probe.cpp` |
| `BLACKWALL_FCAP` | `-1` (title's own rate) | Frame-rate cap published from `--fcap` or a title profile: positive is the rate in frames per second, `0` turns pacing off, `-1` leaves the title's interval alone. | `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/emulator.cpp` and `src/runtime/title_profile.cpp` |
| `BLACKWALL_FENCE_WAIT_TIMEOUT_MS` | 30000 (ceiling 300000) | Upper bound in milliseconds for one sliced fence wait; a value that is not a plain positive decimal number keeps the default, and a value above the ceiling is capped. | `src/gpu/fence_wait.cpp` |
| `BLACKWALL_FRAME_LOG` | off | Exact `1` arms the versioned per-frame text log (schema in `docs/FRAME_LOG.md`); absent, empty or any other value leaves it off and opens no file. Read once per process. | `src/runtime/frame_log.cpp` |
| `BLACKWALL_FRAME_LOG_PATH` | unset (off) | File the frame log is written to when `BLACKWALL_FRAME_LOG=1`; an empty or unset path leaves the log off. | `src/runtime/frame_log.cpp` |
| `BLACKWALL_GBV` | off | A value starting with `1` turns on GPU-based validation; a host without the debug layer leaves it a no-op. | `src/gpu/d3d12_backend.cpp`, `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_GPU_BACKEND` | D3D12 | `vulkan` or `vkd3d` selects the Vulkan backend; anything else uses D3D12. | `src/shims/d3d12_xs_shim.cpp`, published by `src/gpu/vulkan_backend.cpp` and `src/runtime/title_profile.cpp` (name in `include/blackwall/gpu/vulkan_backend.h`) |
| `BLACKWALL_GPU_BARRIER_SCOPE` | off | Exact `1` arms the narrowed barrier emission; read fresh on each consultation. | `src/gpu/barrier_scope.cpp` (name in `include/blackwall/gpu/barrier_scope.h`) |
| `BLACKWALL_GPU_BCPACK` | off | Exact `1` enables the GPU BCPack decode path. | `src/gpu/bcpack_gpu.cpp` |
| `BLACKWALL_GPU_DIFF` | off | Any non-empty value not exactly `0` enables the compute-pass dirty-page diff for shadow resources. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_GPU_DUMP` | unset (off) | Debug probe; when set, dumps the first bytes of the BCPack GPU records buffer to stderr, and a value starting with `t` selects the tables buffer. | `src/gpu/bcpack_gpu.cpp` |
| `BLACKWALL_GPU_PROBE` | unset (off) | When set, runs a one-group probe dispatch in the BCPack GPU path and marks the probe in its parameters. | `src/gpu/bcpack_gpu.cpp` |
| `BLACKWALL_GPU_SKIP_DISPATCH` | unset (off) | When set and the probe switch is not set, skips the BCPack GPU compute dispatch and logs it. | `src/gpu/bcpack_gpu.cpp` |
| `BLACKWALL_GPU_STATE_SHADOW` | off | Exact `1` arms the GPU state shadow wiring; read fresh on each consultation. | `src/gpu/state_shadow_wiring.cpp` (name in `include/blackwall/gpu/state_shadow_wiring.h`) |
| `BLACKWALL_GPU_UPLOAD` | on | Exact `0` opts out of the GPU_UPLOAD backing; any other value, empty included, leaves it on. | `src/gpu/coherence.cpp` |
| `BLACKWALL_GPUVA_FAULTS` | off | A value starting with `1` enables GPU virtual-address fault backfill, speculative page preparation and the per-frame fault drain and log. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_GUEST_BP` | unset (off) | Comma-separated guest breakpoint list of `rva` or `rva:handle` entries in hex; a handle entry counts only hits whose first argument equals the handle. | `src/runtime/guest_breakpoints.cpp` |
| `BLACKWALL_GUEST_REGPROBE` | unset (off) | Guest register probe spec `<rva-hex>[:<from-hit>[:<dump>[:<offset-list>]]]`; a malformed spec refuses the install. | `src/runtime/guest_reg_probe.cpp` |
| `BLACKWALL_HDR10` | off | Any non-empty value not starting with `0` requests HDR10 presentation in PQ over Rec.2020. | `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/title_profile.cpp` |
| `BLACKWALL_HEADLESS` | `0` in the interactive mode (visible window); `1` in `--mode child` | The runner publishes `1` for a headless run (`--headless`, or `--mode child`) and `0` for the interactive mode. A value of `1` (`true`, `on`, `yes`, case-insensitive) hides the present window while keeping its swap chain; `0` (`false`, `off`, `no`) or unset keeps it visible. The boot-mode resolution accepts the same spellings when an environment value overrides the profile; an empty or unrecognised value falls through to the profile key and then the interactive default. | `src/runtime/title_profile.cpp`, `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/emulator.cpp` |
| `BLACKWALL_HOST_WAVE` | `auto` (the probed maximum) | Pins the host's maximum wave lanes: `32` makes the translator default ask for the 32-lane host-wave emulation (a 64-lane program is lifted through the wave cascade), `64` keeps the program's own wave; unset, empty, `auto` or any other value follows the device's `D3D12_OPTIONS1` `WaveLaneCountMax` (0 before a device exists). Resolved at device creation and folded into the lift key. | `src/gpu/device_class.cpp` (name in `include/blackwall/gpu/device_class.h`) |
| `BLACKWALL_IMPACT_STATS` | off | Exact `1` records per-call impact statistics and registers the exit summary hook. | `src/runtime/impact_counter.cpp` |
| `BLACKWALL_IMPORT_ROUTING` | on (interactive mode) | Boot-mode switch for E1 import routing. `1`, `true`, `on` or `yes` (case-insensitive) selects on; `0`, `false`, `off` or `no` selects off, in which case imports resolve exactly as before and no routing table is kept; an empty or unrecognised value falls through to the profile key and then the interactive default (`on`). The runner publishes `1` or `0` from the resolved mode. Precedence: explicit CLI flag > environment > profile key `import_routing` > interactive default. | `src/runtime/title_profile.cpp`, `src/runtime/emulator.cpp` |
| `BLACKWALL_IN_PROCESS` | on (interactive mode) | Boot-mode switch for in-process mapping. `1`, `true`, `on` or `yes` (case-insensitive) selects in-process mapping; `0`, `false`, `off` or `no` selects the child-process path; an empty or unrecognised value falls through to the profile key and then the interactive default (`on`). The runner publishes `1` or `0` from the resolved mode. Precedence: explicit CLI flag > environment > profile key `in_process` > interactive default. | `src/runtime/title_profile.cpp`, `src/runtime/emulator.cpp` |
| `BLACKWALL_INT3_SKIP` | off | When set, an `int3` inside the guest image is logged with its RVA and skipped instead of terminating the run. | `src/runtime/crash_report.cpp` |
| `BLACKWALL_KEPT_MIPS` | off | A value starting with `1` keeps uploaded mips and deduplicates against them across frames. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_KEPT_MIPS_MB` | 64 | LRU trim cap in MiB for kept mips; plain digits only, anything else keeps 64. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_LDS_WAVE_FENCES` | unset (follow the adapter) | `1` forces LDS wave fences on, `0` forces them off; unset follows the probed adapter. | `src/gpu/shader_ir.cpp` |
| `BLACKWALL_LEARNED_FALLBACK` | `%LOCALAPPDATA%\Blackwall\learned_fallback.bin` | Path of the learned shader fallback table. | `src/gpu/shader_fallback_learn.cpp` |
| `BLACKWALL_LOCALE` | unset (host locale matched to package languages) | Forces the locale name `XPackageGetUserLocale` returns. | `src/shims/xgameruntime_shim.cpp` |
| `BLACKWALL_LOOP_COUNTER_CAP` | 0 (per-stage default) | Overrides the lifter's loop counter cap; a plain decimal number only, capped at `1 << 24`, and zero or an invalid value keeps the stage default. Read fresh on every lift and folded into the lift key. | `src/gpu/rdna2_lifter.cpp` |
| `BLACKWALL_LOOP_PHI_WIRING` | off | Exact `1` arms the entry-edge phi wiring and prologue block for a loop whose header is the program's first block; read fresh on each build and lift. | `src/gpu/rdna2_ir.cpp`, `src/gpu/rdna2_lifter.cpp` (name in `include/blackwall/gpu/rdna2_ir.h`) |
| `BLACKWALL_LOOP_REPORT` | off | Exact `1` arms the host loop-cap report: a lift records the program's code digest and the indices of its guarded loops once per program (at most 4096 distinct programs, then counted and dropped) and prints one line naming them. Read fresh on each lift and folded into the lift key. | `src/gpu/rdna2_lifter.cpp`, `src/gpu/dxil_lifted_dump.cpp` (name in `include/blackwall/gpu/rdna2_lifter.h`) |
| `BLACKWALL_LOOP_SHAPE` | off | Exact `1` runs the loop-shape normalizer before the optimizer, per function body (a hull's entry and patch constant function keep their own blocks): one return block per body, one latch per natural loop and one exit block per natural loop. Read fresh on each lift and folded into the lift key. | `src/gpu/rdna2_lifter.cpp`, `src/gpu/dxil_bitcode.cpp` (name in `include/blackwall/gpu/rdna2_lifter.h`) |
| `BLACKWALL_LOW4G_CUSHION` | on | Reserve a fixed 512 MiB virtual-only cushion below 4 GiB before the host D3D12 device is created, shared process-wide by the runner and its shim modules, and released when a guest 32-bit allocation finds no free run there. One line is logged on reserve and one on the first no-room path of the process. Exact `0`, `off`, `false`, `OFF` or `FALSE` turns it off; any other value or unset keeps it on. | `src/runtime/low4g_cushion.cpp` (name in `include/blackwall/runtime/low4g_cushion.h`) |
| `BLACKWALL_MAX_FRAMES` | unset (no cap) | Frame limit published from `--max-frames`; read by synthetic titles to bound their frame loop. | published by `src/runtime/emulator.cpp`; read by `tests/synthetic_games/hello_scarlett/main.cpp` and `tests/synthetic_games/rt_showcase/main.cpp` |
| `BLACKWALL_MINIDUMP_DIR` | `%LOCALAPPDATA%\Blackwall\minidumps` | Directory where the self minidump is written. | `src/runtime/crash_report.cpp`, published by `src/runtime/bounded_boot.cpp` |
| `BLACKWALL_NET_HOST_SOCKETS` | off | Exact `1` sends unmatched HTTP requests to WinHTTP instead of the offline fallback. | `src/shims/libhttpclient_shim.cpp`, `src/shims/xcurl_shim.cpp` |
| `BLACKWALL_PACKAGE_ROOT` | unset | Absolute package root published by the runner; the shim reads `MicrosoftGame.Config` languages from it. | `src/shims/xgameruntime_shim.cpp`, published by `src/runtime/emulator.cpp` |
| `BLACKWALL_PIPELINE_BOOK` | unset (no book) | Directory where the pipeline book (`pipeline-book.jsonl`) is written; the value is the directory itself. | `src/shims/d3d12_xs_shim.cpp`, `src/gpu/rdna2_lifter.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`) |
| `BLACKWALL_PIPELINE_COMPILE_JOBS` | 8 | In-flight driver compile job cap; plain decimal in `[1, 8]`, zero or an invalid value keeps 8 and a larger number is capped at 8. The warm-up worker plan is capped by the same number. A caller-thread fallback compile that runs after the pool's bounded wait expires still waits for one of these slots, so its total wait can exceed `BLACKWALL_PIPELINE_WAIT_MS` while the cap is saturated. | `src/shims/d3d12_xs_shim.cpp`, `src/gpu/pipeline_pool.cpp`, `src/gpu/pipeline_warmup.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`) |
| `BLACKWALL_PIPELINE_WAIT_MS` | 5000 | Bounded wait in milliseconds for a pooled pipeline compile; `0` disarms the pool and restores caller-thread compiles, and a value above 60000 or a non-decimal value keeps the default. The bound covers the pool wait only: the compile-job gate wait on the caller-thread fallback is separate (see `BLACKWALL_PIPELINE_COMPILE_JOBS`). | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`) |
| `BLACKWALL_PIPELINE_WARMUP` | unset | Name defined in `pipeline_pool.h`; no reader in the runner tree on this commit. | name defined in `include/blackwall/gpu/pipeline_pool.h` |
| `BLACKWALL_PIPELINE_WORKERS` | machine sizing (2 when unreadable, max 24) | Worker count for the pipeline pool; an explicit value overrides the machine sizing and is clamped to `[1, 24]`. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`) |
| `BLACKWALL_PIX3_EVENTS` | off | Exact `1` turns on PIX3 event markers. | `src/gpu/pix3_events.cpp` |
| `BLACKWALL_PIX3_TIMING` | off | Exact `1` turns on PIX3 timing. | `src/gpu/pix3_events.cpp` |
| `BLACKWALL_PIXEL_LANE` | `auto` (the device class default, `first-lane`) | The pixel heap-index form a lift emits: `first-lane` scalarizes a pixel program's heap index to the wave's first active lane (the AMD-safe uniform handle form), `per-lane` keeps the lane's own index and the non-uniform handle; unset, empty, `auto` or any other value follows the device class, which resolves to `first-lane` on every vendor (the tree default since F25). Resolved at device creation and folded into the lift key. | `src/gpu/shader_ir.cpp`, `src/gpu/device_class.cpp` (name in `include/blackwall/gpu/device_class.h`) |
| `BLACKWALL_PREFER_WARP` | on | Exact `0` selects the discrete adapter instead of WARP; any other value or unset prefers WARP. Published from `--prefer-warp` or a title profile. | `src/shims/d3d12_xs_shim.cpp`, `src/gpu/bcpack_gpu.cpp`, published by `src/runtime/emulator.cpp` and `src/runtime/title_profile.cpp` |
| `BLACKWALL_PRELOAD_CARD_TENTHS` | 6 | Warm-start preload ceiling in tenths of the card memory budget; plain decimal in `[1, 10]`, zero or an invalid value keeps 6 and a larger number is capped at 10. The card figure charged is the book's `shader_bytes` proxy (console shader byte length), not a measured driver PSO footprint. The ceiling is per process, so each shard of a `--processes` warm-up applies its own share. The rest of the preload list loads on demand. | `src/gpu/pipeline_pool.cpp`, `src/gpu/pipeline_warmup.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`) |
| `BLACKWALL_PRELOAD_RAM_FLOOR_MB` | 2048 | RAM headroom floor in MiB for warm-start preloading, checked against both free physical memory and commit headroom with the bytes this run already admitted charged against both; a plain decimal above zero, capped at 1048576, and zero or an invalid value keeps 2048. | `src/gpu/pipeline_pool.cpp`, `src/gpu/pipeline_warmup.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`) |
| `BLACKWALL_PRESENT_VSYNC` | on | Exact `0` holds presents on the high-resolution timer instead of the display vblank; read when a schedule is configured. | `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/title_profile.cpp` |
| `BLACKWALL_PRESENT_PACE` | `smooth` | Limiter mode when a frame interval or `--fcap` is active: `smooth` holds a frame only when it is faster than 92 percent of the recent median, `even` uses the plain even interval, `percentile` arms the rolling-window hysteresis limiter, and a decimal rate 10 to 120 selects a fixed-fps interval; unset, empty or unrecognised keeps `smooth`. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_PSO_BLOB_CACHE` | on | Per-state PSO blob cache; exact `0` turns it off. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`) |
| `BLACKWALL_PSO_COMPILER_GUARD` | `auto` | `auto` (unset, empty, unparseable) wraps the driver `CreateGraphicsPipelineState` and `CreateComputePipelineState` calls in the access-violation-class SEH guard on every adapter vendor, AMD and non-AMD alike, which is the default the guard had before the switch existed; `on`/`1`/`true`/`yes` force the guard on, `off`/`0`/`false`/`no` force it off, case-insensitive. The adapter probe uses the run's own `prefer_warp`, the same value the DXIL pass-through policy uses. | `src/shims/d3d12_xs_shim.cpp`, `src/gpu/pso_guard_policy.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`) |
| `BLACKWALL_PSO_DUMP_DIR` | unset (off) | Directory where refused PSO state blobs are dumped, capped at 512 states per boot. | `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/bounded_boot.cpp` |
| `BLACKWALL_PSO_EVICT` | off | A non-empty value not exactly `0` arms eviction of cold graphics states; read per call. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`) |
| `BLACKWALL_PSO_HOTSET_DIR` | unset (no record) | Directory for the drawn-PSO hot set file (`drawn-pipelines.txt`); the value is the directory itself. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/drawn_pso_hotset.h`) |
| `BLACKWALL_PSO_OOM_GUARD` | off | A value starting with `1` arms the commit-headroom guard; read per call. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/commit_headroom.h`) |
| `BLACKWALL_PSO_RESIDENT_MAX` | 4096 | Graphics states a device keeps resident before cold ones become eviction candidates; plain decimal, `0` becomes 1, values above 1000000 are capped, invalid values keep 4096. | `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`) |
| `BLACKWALL_RASTER_DUMP` | unset (off) | Raster output path prefix published from `--raster-dump`; read by the hello_scarlett synthetic title. | published by `src/runtime/emulator.cpp`; read by `tests/synthetic_games/hello_scarlett/main.cpp` |
| `BLACKWALL_RDNA2_CLASS` | `auto` (PCI range check) | The RDNA 2 generation class: unset, empty, `auto` or any other value keeps the conservative PCI device-ID range check (an AMD adapter whose device ID sits in the RDNA 2 windows the AMD classifier keeps); `on`/`1`/`true`/`yes` forces the class on for any adapter and `off`/`0`/`false`/`no` forces it off, case-insensitive. Resolved at device creation and folded into the lift key as the device class tag. | `src/gpu/device_class.cpp` (name in `include/blackwall/gpu/device_class.h`) |
| `BLACKWALL_REAL_TITLE` | off | Any non-empty value not starting with `0` marks a real-title run, suppressing the debug layer unless forced and using the real-title device path; the runner sets it when entering a native PE entry point. | `src/shims/d3d12_xs_shim.cpp`, `src/runtime/emulator.cpp` |
| `BLACKWALL_RESIDENCY_HEARTBEAT` | off | Exact `1` arms heartbeat-bounded residency waits (slice every heartbeat, device-removal check between slices, named `heartbeat_timeout`) and out-of-lock shed/trim decisions in the texture pressure wiring; any other value keeps the previous one-second slicing and locked trim. | `src/gpu/fence_wait.cpp`, `src/gpu/texture_pressure_wiring.cpp` |
| `BLACKWALL_RESIDENCY_HEARTBEAT_MS` | 50 (ceiling 1000) | Heartbeat slice length in milliseconds when `BLACKWALL_RESIDENCY_HEARTBEAT=1`; plain positive decimal only, invalid or zero keeps 50, above the ceiling capped at 1000. | `src/gpu/fence_wait.cpp` |
| `BLACKWALL_ROOT_BINDING_PROMOTION` | on | Opt-out: only the exact value `0` turns root-binding promotion off; absent, empty or any other value leaves it on. | `src/gpu/root_binding.cpp` (question in `include/blackwall/gpu/root_binding.h`) |
| `BLACKWALL_RT_DUMP` | unset (off) | Ray-tracing output path prefix published from `--rt-dump`; read by the rt_showcase and scarlett_arena synthetic titles. | published by `src/runtime/emulator.cpp`; read by `tests/synthetic_games/rt_showcase/main.cpp` and `tests/synthetic_games/scarlett_arena/main.cpp` |
| `BLACKWALL_SAVE_ROOT` | `%TEMP%\blackwall_saves` (saves), `%TEMP%\blackwall_pls` (PLS) | Root for save files; when set, persistent local storage goes under `<root>\pls`. | `src/shims/xgameruntime_shim.cpp`, `src/shims/xgr_api_tables.cpp` |
| `BLACKWALL_SHADER_HEAP_CEILING` | off | A value starting with `1` arms the shader-heap ceiling; any other value leaves it off. | `src/shims/d3d12_xs_shim.cpp`, `src/gpu/shader_heap.cpp` (name in `include/blackwall/gpu/shader_heap.h`) |
| `BLACKWALL_SHADER_HEAP_LIMIT_BYTES` | 64 MiB | Ceiling limit in bytes; absent, empty, non-decimal or zero keeps 64 MiB. | `src/shims/d3d12_xs_shim.cpp`, `src/gpu/shader_heap.cpp` (name in `include/blackwall/gpu/shader_heap.h`) |
| `BLACKWALL_SHADER_OVERRIDE_DIR` | empty (off) | Directory of `<hash>.dxil` shader overrides; published from the title profile when present. | `src/gpu/shader_ir.cpp`, published by `src/runtime/title_profile.cpp` |
| `BLACKWALL_SHADOW_BUFFERS` | on | Exact `0` disables per-submission buffer shadow copies; any other value leaves them on. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_SKIP_BINK` | off | Any non-empty value other than exactly `0` skips Bink pixel decoding while keeping container metadata and timing; published from the title profile when present. | `src/shims/bink2_scarlett_shim.cpp`, published by `src/runtime/title_profile.cpp` |
| `BLACKWALL_SMART_ADAPTER` | off | Any non-empty value except exact `0`, `off` or `false` enables smart adapter selection; empty or unset leaves it off. | `src/gpu/adapter_selection.cpp` |
| `BLACKWALL_SPILL_ARENA` | off | A value starting with `1` arms the UAV spill arena binding; read once per process. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_SPILL_ARENA_BYTES` | 1048576 (1 MiB) | Size in bytes of one spill arena; values below 4096 or invalid keep 1 MiB. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_SPLIT_SUBMISSIONS` | off | Exact `1` turns on submission splitting; read once per process. | `src/gpu/submission_split.cpp` |
| `BLACKWALL_STATS` | off | Any non-empty value not starting with `0` prints per-second frame statistics; the runner publishes it from `--stats`. | `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/emulator.cpp` |
| `BLACKWALL_SYNC_TRACE` | off | Exact `1` logs the sync-object create and signal hooks with the guest caller; published by bounded boot forensics. | `src/runtime/hle_api.cpp`, published by `src/runtime/bounded_boot.cpp` |
| `BLACKWALL_TEXTURE_DETILE` | on | Exact `0` disables console texture detiling; any other value leaves it on. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_TEXTURE_STREAM_PRESSURE` | off | Exact `1` arms the texture stream pressure wiring; read fresh on each consultation. | `src/gpu/texture_pressure_wiring.cpp` (name in `include/blackwall/gpu/texture_pressure_wiring.h`) |
| `BLACKWALL_TEXTURE_UPLOAD_DEBOUNCE_MS` | 0 (off) | Debounce in milliseconds for streamed texture writes; zero or a non-positive value turns it off. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_THREAD_PLACEMENT` | off | `1`, `on` or `true` enables thread placement; the runner publishes `on` or `off` from its configuration. | `src/runtime/hle_api.cpp`, published by `src/runtime/emulator.cpp` |
| `BLACKWALL_THREAD_PRIORITY` | default | Exact `demand` selects demand priority mode on Windows; any other value keeps the default mode. | `src/core/thread_priority.cpp` |
| `BLACKWALL_THREAD_SAMPLE_MS` | 0 (off) | A positive interval in milliseconds starts the thread sampler; published by bounded boot forensics. | `src/runtime/thread_sampler.cpp`, published by `src/runtime/bounded_boot.cpp` |
| `BLACKWALL_TITLE_ID` | `0x5CA00001` (shim fallback) | Hex title id published from the package and returned by `XGameGetXboxTitleId`; unset or unparseable falls back to the shim constant. | `src/shims/xgameruntime_shim.cpp`, published by `src/runtime/emulator.cpp` |
| `BLACKWALL_TLS_SLOT0_REDIRECT` | on (interactive mode) | Boot-mode switch for F33 guest TLS slot-0 redirection. `1`, `true`, `on` or `yes` (case-insensitive) turns it on; `0`, `false`, `off` or `no` turns it off, in which case nothing is patched and the title's TLS is reached as before; an empty or unrecognised value falls through to the profile key and then the interactive default (`on`). The runner publishes `1` or `0` from the resolved mode. Precedence: explicit CLI flag > environment > profile key `tls_slot0_redirect` > interactive default. | `src/runtime/title_profile.cpp`, `src/runtime/emulator.cpp` |
| `BLACKWALL_TRACE` | off | Any non-empty value not starting with `0` turns on shim trace output; the runner publishes it from `--trace`. | the guest shims under `src/shims/`, published by `src/runtime/emulator.cpp` |
| `BLACKWALL_TRACE_AV` | unset (off) | Legacy alias of `BLACKWALL_AV_TRACE`: the same readers accept either name. The shared trace flag needs exact `1`; the trace vectored exception handler installs on any set value, `0` included. | `src/runtime/av_trace.cpp`, `src/runtime/crash_report.cpp` |
| `BLACKWALL_TRIM_DRIVER_CACHE` | off | Exact `1` starts the driver shader cache trim worker; read once per process. | `src/runtime/driver_cache_trim.cpp` |
| `BLACKWALL_UAV_WRITEBACK` | on | Exact `0` disables the bound-UAV writeback path; any other value leaves it on. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_VRAM_SLABS` | off | A non-empty value not exactly `0` turns on pooled VRAM slabs for small and transient buffers. | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_WATCHDOG` | off | A value starting with `1` starts the bring-up deadlock watchdog. | `src/runtime/bringup_watchdog.cpp` |
| `BLACKWALL_WATCHDOG_POLL_MS` | 1000 | Watchdog scan interval in milliseconds; a non-positive or non-decimal value keeps 1000. | `src/runtime/bringup_watchdog.cpp` |
| `BLACKWALL_WATCHDOG_THRESHOLD_MS` | 5000 | Wait time in milliseconds at or above which a cycle is reported; an invalid or non-positive value keeps 5000. | `src/runtime/bringup_watchdog.cpp` |
| `BLACKWALL_XAUDIO2_SILENT` | off | A value starting with `1` forces the silent null XAudio2 engine. | `src/shims/xaudio2_guest.cpp` |
| `BLACKWALL_XGR_DISCOVER` | off | A non-empty value not starting with `0` answers unknown `QueryApiImpl` interfaces with the discovery table. | `src/shims/xgr_api_tables.cpp` |
| `BLACKWALL_XMA_NO_AVX2` | off | A non-empty value not starting with `0` disables the AVX2 path in the XMA2 decoder. | `src/shims/xma2_decoder.cpp` |
| `BLACKWALL_XMEM_FILEBACKED` | on when `BLACKWALL_XMEM_SECTION_DIR` is set, otherwise off | Turns file-backed XMem sections on or off; an explicit value overrides the directory-implied default. | `src/kernel/xmem_sections.cpp` |
| `BLACKWALL_XMEM_OPEN_HEAP` | off | A non-empty value not exactly `0` allows heaps opened over XMem ranges (the open-heap rung). | `src/shims/d3d12_xs_shim.cpp` |
| `BLACKWALL_XMEM_PROMOTION` | on | Opt-out: only exact `0` refuses promotion of heap spans into dedicated sections. | `src/kernel/xmem_section_promotion.cpp` |
| `BLACKWALL_XMEM_SECTION_DIR` | empty | Directory for file-backed XMem sections; setting it also turns file-backed sections on unless `BLACKWALL_XMEM_FILEBACKED` says otherwise. | `src/kernel/xmem_sections.cpp` |
| `BLACKWALL_XMEM_VEH_WATCH` | off | Turns on the read-only dirty-page watch for XMem sections. | `src/kernel/xmem_sections.cpp` |

## Test and synthetic-title switches

These switches are read only by the test harness or the synthetic test titles under `tests/`. They are not part of the runner's own configuration. The `BLACKWALL_MAX_FRAMES`, `BLACKWALL_RASTER_DUMP` and `BLACKWALL_RT_DUMP` switches are published by the runner and listed in the table above.

| Name | Default | Effect | Where read |
| :--- | :--- | :--- | :--- |
| `BLACKWALL_ARENA_BUNDLE_SIZE` | 0 | Expected uncompressed bundle size for the scarlett_arena synthetic title. | `tests/synthetic_games/scarlett_arena/main.cpp` |
| `BLACKWALL_ARENA_LAST_FRAME` | unset (off) | Path where the scarlett_arena synthetic title writes its last-frame dump. | `tests/synthetic_games/scarlett_arena/main.cpp` |
| `BLACKWALL_ARENA_WAV` | unset (off) | Path where the scarlett_arena synthetic title writes its mixed audio WAV. | `tests/synthetic_games/scarlett_arena/main.cpp` |
| `BLACKWALL_ARENA_XVD` | `arena_assets.xvd` | Path to the arena XVD asset. | `tests/synthetic_games/scarlett_arena/main.cpp` |
| `BLACKWALL_CONFORMANCE_DUMP` | unset (off) | Path where the GPU conformance test dumps its findings. | `tests/test_rdna2_gpu_conformance.cpp` |
| `BLACKWALL_CONFORMANCE_STRICT` | off | Any set value, `0` or empty included, turns conformance findings into a test failure. | `tests/test_rdna2_gpu_conformance.cpp` |
| `BLACKWALL_DXR_WARP` | off | A value starting with `1` picks the WARP adapter for the DXR tests. | `tests/test_dxr_gpu_sanitize.cpp`, `tests/test_dxr_rt_cache.cpp` |
| `BLACKWALL_F70_TORTURE` | off | Exact `1` runs the full torture pass in the F70 harness. | `tests/test_f70_torture_harness.cpp` |
| `BLACKWALL_GEN9_BUNDLE_SIZE` | required (unset or 0 fails the run) | Uncompressed bundle size expected by the gen9_bringup synthetic title. | `tests/synthetic_games/gen9_bringup/main.cpp` |
| `BLACKWALL_GEN9_REPORT` | unset (no report file) | Path where the gen9_bringup synthetic title writes its report. | `tests/synthetic_games/gen9_bringup/main.cpp` |
| `BLACKWALL_GEN9_TRACE` | off | Any non-empty value not starting with `0` names each gen9_bringup phase as it is entered. | `tests/synthetic_games/gen9_bringup/main.cpp` |
| `BLACKWALL_GEN9_XVD` | `gen9_bringup_assets.xvd` | Path to the gen9_bringup XVD asset. | `tests/synthetic_games/gen9_bringup/main.cpp` |
| `BLACKWALL_REF_ORACLE_STRICT` | off | A value starting with `1` makes reference-oracle differences fail the test. | `tests/test_rdna2_ref_oracle.cpp` |
| `BLACKWALL_TEST_BC` | 1 | Lowest BC format number the BCPack GPU decode parity test runs. | `tests/test_bcpack_gpu.cpp` |

## Cache classification of the runner switches

Every runner switch in the table above is classified once as runtime-only or
cache-affecting in `include/blackwall/gpu/warm_manifest.h`
(`WarmEnvSwitchClassifications`), and `tests/test_i532_warm_manifest` fails
when that classification and this table drift apart. A cache-affecting switch
changes the identity or the cached bytes of a pipeline or shader: it selects
the backend, the device-class facts, a translator option folded into the lift
key, or an override or fallback source. Every other runner switch is
runtime-only and leaves the cache identity unchanged (logging, pacing, memory
policy, paths and residency or diagnostics controls).

Cache-affecting runner switches:

- `BLACKWALL_D3D12X_FORMAT_PARITY`
- `BLACKWALL_D3D12X_TRANSLATE`
- `BLACKWALL_DESCRIPTOR_HOST_LIMIT`
- `BLACKWALL_DXIL_PASSTHROUGH`
- `BLACKWALL_EMULATE_MESH_SHADERS`
- `BLACKWALL_GPU_BACKEND`
- `BLACKWALL_HOST_WAVE`
- `BLACKWALL_LDS_WAVE_FENCES`
- `BLACKWALL_LEARNED_FALLBACK`
- `BLACKWALL_LOOP_COUNTER_CAP`
- `BLACKWALL_LOOP_PHI_WIRING`
- `BLACKWALL_LOOP_REPORT`
- `BLACKWALL_LOOP_SHAPE`
- `BLACKWALL_PIXEL_LANE`
- `BLACKWALL_PREFER_WARP`
- `BLACKWALL_RDNA2_CLASS`
- `BLACKWALL_SHADER_OVERRIDE_DIR`
