// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/settings_catalog.h"

#include <cstdio>
#include <sstream>
#include <string_view>

namespace blackwall {

namespace {

std::string JsonEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

// One catalog row per runner switch in docs/ENV_SWITCHES.md, in table order.
// Fields: name, type, default_value, accepted, clamp, stage, reader.
const SettingsCatalogRow kCatalogRows[] = {
    { "BLACKWALL_ASYNC_SUBMIT", "path", "off", "Any non-empty value except `0`, `off` or `false` arms the asynchronous submission path; read once per process.", "none", "read once per process", "`src/gpu/async_submit.cpp`" },
    { "BLACKWALL_AUDIO_RATE_STRETCH", "bool", "on", "The exact spellings `0`, `off`, `false`, `OFF` or `FALSE` turn off the adaptive rate stretch in the null XAudio2 output; any other value or unset keeps it on.", "none", "read at use", "`src/shims/xaudio2_null_output.cpp`" },
    { "BLACKWALL_AV_TRACE", "bool", "off", "Exact `1` arms the shared first-chance access-violation trace; the trace vectored exception handler installs on any set value, `0` included. `BLACKWALL_TRACE_AV` is an alias.", "none", "read at use", "`src/runtime/av_trace.cpp`, `src/runtime/crash_report.cpp`, published by `src/runtime/bounded_boot.cpp`" },
    { "BLACKWALL_BCPACK_CACHE_DIR", "path", "unset (cache off)", "Directory for `.bcpack` decode cache entries; an empty value leaves the cache off.", "none", "read at use", "`src/io/dstorage_codec.cpp` (name in `include/blackwall/io/dstorage_codec.h`)" },
    { "BLACKWALL_BOOT_TRACE", "bool", "off", "Any non-empty value not starting with `0` arms the boot trace; the runner publishes it from `--boot-trace`.", "none", "read at use", "`src/runtime/boot_trace.cpp`, `src/runtime/emulator.cpp`" },
    { "BLACKWALL_CACHE_DUMP_DIR", "path", "unset (off)", "Directory where refused BCPack cache blocks are dumped, capped at 64 files per boot.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_COMMIT_HEADROOM_FLOOR_BYTES", "uint", "4 GiB", "Floor in bytes for the commit-headroom guard; an absent, empty, non-decimal or zero value keeps 4 GiB.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/commit_headroom.h`)" },
    { "BLACKWALL_CORES", "enum", "unset (automatic)", "Processor selection for thread placement; the runner publishes it when a selection was given, and an empty or unset value means automatic.", "none", "read at use", "`src/runtime/hle_api.cpp`, published by `src/runtime/emulator.cpp`" },
    { "BLACKWALL_D3D_DEBUG_ECHO", "bool", "off", "A value starting with `1` echoes every debug-print message the device-lost trap intercepts to stderr.", "none", "read at use", "`src/runtime/device_lost_trap.cpp`" },
    { "BLACKWALL_D3D_LOST_TRAP", "bool", "off", "A value starting with `1` installs the device-lost debug-print trap at startup.", "none", "read at use", "`src/runtime/device_lost_trap.cpp`" },
    { "BLACKWALL_D3D12_DEBUG", "bool", "off", "A value starting with `1` forces the D3D12 debug layer on, including in real-title mode.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_D3D12X_EXTENDED_SLOTS", "bool", "off", "A value starting with `1` turns on the console extended device and command-list slots.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_D3D12X_FORMAT_PARITY", "bool", "off", "A value starting with `1` turns on cross-dimension SRV translation, console render-target stand-in formats and derived PSO rebuild.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_D3D12X_TRANSLATE", "bool", "off", "A value starting with `1` turns on the console-to-PC D3D12.X translation layer.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_DESCRIPTOR_HOST_LIMIT", "uint", "1000000", "Host ceiling on a shader-visible heap, in descriptors; absent, empty, non-decimal or zero keeps 1000000, and the effective limit applies a floor of 64. It is probed once before the first pipeline is translated, and the probe logs one line `[Blackwall][view-heap] host_limit=<n> null_slot=<n> source=<env|default>`. The limit is a real ceiling at heap creation: a shader-visible CBV/SRV/UAV or sampler heap with more slots than the limit is built at the limit whether or not `BLACKWALL_DESCRIPTOR_MIRROR` is armed, its last slot (`limit - 1`) is reserved as the null slot (a null view, or a point sampler on a sampler heap) and the mirror pools only the `limit - 1` slots before it; a view index a shader computes past the limit is clamped to the null slot by the emitter, and the limit is folded into the lift cache key so changing the switch invalidates cached translations.", "clamped", "read at use", "`src/gpu/descriptor_mirror.cpp`, `src/gpu/rdna2_lifter.cpp`, `src/gpu/shader_ir.cpp`, `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/descriptor_mirror.h`)" },
    { "BLACKWALL_DESCRIPTOR_MIRROR", "bool", "off", "Exact `1` arms the console descriptor heap mirror; any other value leaves it off. The mirror is still used with the switch off for the view-heap ceiling above and for the F65 adapter ceiling; with it off no other heap is pooled and no slot is tracked.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/descriptor_mirror.h`)" },
    { "BLACKWALL_DEVPROXY_WATCH", "bool", "off", "A non-empty value not starting with `0` arms the device-proxy header watch; reports go to stderr.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_DISABLE_ECOQOS", "bool", "unset (throttling disabled)", "Exact `0` restores the host's execution-speed throttling; unset or any other value keeps execution-speed throttling disabled. Timer-resolution throttling is suppressed independently.", "none", "read at use", "`src/runtime/ecoqos.cpp` (name in `include/blackwall/runtime/ecoqos.h`)" },
    { "BLACKWALL_DRED", "bool", "off", "A value starting with `1` arms the expensive DRED breadcrumb-context capture; the base auto-breadcrumb and page-fault capture stays on regardless.", "none", "read at use", "`src/gpu/dred_forensics.cpp`, published by `src/runtime/bounded_boot.cpp`" },
    { "BLACKWALL_DUMP_FRAME", "path", "unset (off)", "Path prefix for frame dumps; when set, frames listed in `BLACKWALL_DUMP_FRAME_AT` are written as BMP files named `<prefix>_<frame>.bmp`.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_DUMP_FRAME_AT", "string", "`5,30,90`", "Comma-separated frame numbers to dump when `BLACKWALL_DUMP_FRAME` is set.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_DXIL", "path", "empty (newest Windows Kits `dxil.dll`)", "Path to the `dxil.dll` the validator loads.", "none", "read at use", "`src/gpu/dxil_validator.cpp`" },
    { "BLACKWALL_DXIL_DUMP_DIR", "path", "unset (off)", "Directory where lifted DXIL containers, refused modules, refused cache records and root signatures are dumped.", "none", "read at use", "`src/gpu/dxil_lifted_dump.cpp`, `src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/bounded_boot.cpp`" },
    { "BLACKWALL_DXIL_PASSTHROUGH", "enum", "`auto`", "`auto` passes through on an AMD adapter and refuses elsewhere; `on` passes through on any vendor; `off` refuses on any vendor. Unset, empty or unparseable behaves as `auto`; the words are case-insensitive.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/dxil_validator.h`)" },
    { "BLACKWALL_DXIL_VALIDATE", "path", "off", "`on`, `1`, `true` or `yes` puts the in-process validator verdict back on the runtime path for one boot; `off`, `0`, `false`, `no`, unset or unparseable leaves it off.", "none", "read at use", "`src/gpu/dxil_validator.cpp` (name in `include/blackwall/gpu/dxil_validator.h`)" },
    { "BLACKWALL_EMULATE_MESH_SHADERS", "enum", "auto", "`0`, `off` or `false` forces mesh-shader emulation off; any other value forces it on; unset or empty follows the host probe (on only when the host was probed and reported mesh tier 0).", "none", "read at use", "`src/gpu/d3d12_core_probe.cpp`" },
    { "BLACKWALL_FCAP", "hex", "`-1` (title's own rate)", "Frame-rate cap published from `--fcap` or a title profile: positive is the rate in frames per second, `0` turns pacing off, `-1` leaves the title's interval alone.", "none", "published by the runner", "`src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/emulator.cpp` and `src/runtime/title_profile.cpp`" },
    { "BLACKWALL_FENCE_WAIT_TIMEOUT_MS", "uint", "30000 (ceiling 300000)", "Upper bound in milliseconds for one sliced fence wait; a value that is not a plain positive decimal number keeps the default, and a value above the ceiling is capped.", "clamped", "read at use", "`src/gpu/fence_wait.cpp`" },
    { "BLACKWALL_FRAME_LOG", "bool", "off", "Exact `1` arms the versioned per-frame text log (schema in `docs/FRAME_LOG.md`); absent, empty or any other value leaves it off and opens no file. Read once per process.", "none", "read once per process", "`src/runtime/frame_log.cpp`" },
    { "BLACKWALL_FRAME_LOG_PATH", "path", "unset (off)", "File the frame log is written to when `BLACKWALL_FRAME_LOG=1`; an empty or unset path leaves the log off.", "none", "read at use", "`src/runtime/frame_log.cpp`" },
    { "BLACKWALL_GBV", "bool", "off", "A value starting with `1` turns on GPU-based validation; a host without the debug layer leaves it a no-op.", "none", "read at use", "`src/gpu/d3d12_backend.cpp`, `src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_GPU_BACKEND", "enum", "D3D12", "`vulkan` or `vkd3d` selects the Vulkan backend; anything else uses D3D12.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`, published by `src/gpu/vulkan_backend.cpp` and `src/runtime/title_profile.cpp` (name in `include/blackwall/gpu/vulkan_backend.h`)" },
    { "BLACKWALL_GPU_BARRIER_SCOPE", "bool", "off", "Exact `1` arms the narrowed barrier emission; read fresh on each consultation.", "none", "read fresh on each consultation", "`src/gpu/barrier_scope.cpp` (name in `include/blackwall/gpu/barrier_scope.h`)" },
    { "BLACKWALL_GPU_BCPACK", "path", "off", "Exact `1` enables the GPU BCPack decode path.", "none", "read at use", "`src/gpu/bcpack_gpu.cpp`" },
    { "BLACKWALL_GPU_DIFF", "bool", "off", "Any non-empty value not exactly `0` enables the compute-pass dirty-page diff for shadow resources.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_GPU_DUMP", "string", "unset (off)", "Debug probe; when set, dumps the first bytes of the BCPack GPU records buffer to stderr, and a value starting with `t` selects the tables buffer.", "none", "read at use", "`src/gpu/bcpack_gpu.cpp`" },
    { "BLACKWALL_GPU_PROBE", "path", "unset (off)", "When set, runs a one-group probe dispatch in the BCPack GPU path and marks the probe in its parameters.", "none", "read at use", "`src/gpu/bcpack_gpu.cpp`" },
    { "BLACKWALL_GPU_SKIP_DISPATCH", "string", "unset (off)", "When set and the probe switch is not set, skips the BCPack GPU compute dispatch and logs it.", "none", "read at use", "`src/gpu/bcpack_gpu.cpp`" },
    { "BLACKWALL_GPU_STATE_SHADOW", "bool", "off", "Exact `1` arms the GPU state shadow wiring; read fresh on each consultation.", "none", "read fresh on each consultation", "`src/gpu/state_shadow_wiring.cpp` (name in `include/blackwall/gpu/state_shadow_wiring.h`)" },
    { "BLACKWALL_GPU_UPLOAD", "bool", "on", "Exact `0` opts out of the GPU_UPLOAD backing; any other value, empty included, leaves it on.", "none", "read at use", "`src/gpu/coherence.cpp`" },
    { "BLACKWALL_GPUVA_FAULTS", "bool", "off", "A value starting with `1` enables GPU virtual-address fault backfill, speculative page preparation and the per-frame fault drain and log.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_GUEST_BP", "hex", "unset (off)", "Comma-separated guest breakpoint list of `rva` or `rva:handle` entries in hex; a handle entry counts only hits whose first argument equals the handle.", "none", "read at use", "`src/runtime/guest_breakpoints.cpp`" },
    { "BLACKWALL_GUEST_CPU_TOPOLOGY", "enum", "`console`", "The console CPU topology the kernel32 topology hooks answer with. Unset, empty, `auto`, `console` or `default` enables the console shape (seven cores, two threads each: fourteen logical processors); `off`, `host`, `none` or `disable` leaves the hooks passing through to the host's own calls; `smt-off` (also `nosmt`) selects seven cores with one thread each; `<cores>c<threads>t` (for example `8c16t`) selects an explicit single-group shape up to 64 logical processors. Unreadable text keeps the console shape and the parser marks the setting invalid (`valid` false); no runner path logs it. Configurable by switch, by the `guest_cpu_topology` title profile field, or by `--cpu-topology`.", "clamped", "published by the runner", "`src/runtime/hle_api.cpp`, `src/core/thread_placement.cpp` (name in `include/blackwall/core/thread_placement.h`), published by `src/runtime/emulator.cpp` and `src/runtime/title_profile.cpp`" },
    { "BLACKWALL_GUEST_REGPROBE", "hex", "unset (off)", "Guest register probe spec `<rva-hex>[:<from-hit>[:<dump>[:<offset-list>]]]`; a malformed spec refuses the install.", "none", "read at use", "`src/runtime/guest_reg_probe.cpp`" },
    { "BLACKWALL_HDR10", "bool", "off", "Any non-empty value not starting with `0` requests HDR10 presentation in PQ over Rec.2020.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/title_profile.cpp`" },
    { "BLACKWALL_HEADLESS", "string", "published by the runner", "The runner publishes `1` or `0` from the CLI headless flag; no reader in the runner tree on this commit.", "none", "read at use", "`src/runtime/emulator.cpp`" },
    { "BLACKWALL_HOST_WAVE", "enum", "`auto` (the probed maximum)", "Pins the host's maximum wave lanes: `32` makes the translator default ask for the 32-lane host-wave emulation (a 64-lane program is lifted through the wave cascade), `64` keeps the program's own wave; unset, empty, `auto` or any other value follows the device's `D3D12_OPTIONS1` `WaveLaneCountMax` (0 before a device exists). Resolved at device creation and folded into the lift key.", "none", "resolved at device creation", "`src/gpu/device_class.cpp` (name in `include/blackwall/gpu/device_class.h`)" },
    { "BLACKWALL_IMPACT_STATS", "bool", "off", "Exact `1` records per-call impact statistics and registers the exit summary hook.", "none", "read at use", "`src/runtime/impact_counter.cpp`" },
    { "BLACKWALL_INT3_SKIP", "hex", "off", "When set, an `int3` inside the guest image is logged with its RVA and skipped instead of terminating the run.", "none", "read at use", "`src/runtime/crash_report.cpp`" },
    { "BLACKWALL_KEPT_MIPS", "bool", "off", "A value starting with `1` keeps uploaded mips and deduplicates against them across frames.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_KEPT_MIPS_MB", "string", "64", "LRU trim cap in MiB for kept mips; plain digits only, anything else keeps 64.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_LDS_WAVE_FENCES", "string", "unset (follow the adapter)", "`1` forces LDS wave fences on, `0` forces them off; unset follows the probed adapter.", "none", "read at use", "`src/gpu/shader_ir.cpp`" },
    { "BLACKWALL_LEARNED_FALLBACK", "path", "`%LOCALAPPDATA%\\Blackwall\\learned_fallback.bin`", "Path of the learned shader fallback table.", "none", "read at use", "`src/gpu/shader_fallback_learn.cpp`" },
    { "BLACKWALL_LOCALE", "string", "unset (host locale matched to package languages)", "Forces the locale name `XPackageGetUserLocale` returns.", "none", "read at use", "`src/shims/xgameruntime_shim.cpp`" },
    { "BLACKWALL_LOOP_COUNTER_CAP", "uint", "0 (per-stage default)", "Overrides the lifter's loop counter cap; a plain decimal number only, capped at `1 << 24`, and zero or an invalid value keeps the stage default. Read fresh on every lift and folded into the lift key.", "clamped", "read fresh on each consultation", "`src/gpu/rdna2_lifter.cpp`" },
    { "BLACKWALL_LOOP_PHI_WIRING", "bool", "off", "Exact `1` arms the entry-edge phi wiring and prologue block for a loop whose header is the program's first block; read fresh on each build and lift.", "none", "read fresh on each consultation", "`src/gpu/rdna2_ir.cpp`, `src/gpu/rdna2_lifter.cpp` (name in `include/blackwall/gpu/rdna2_ir.h`)" },
    { "BLACKWALL_LOOP_REPORT", "bool", "off", "Exact `1` arms the host loop-cap report: a lift records the program's code digest and the indices of its guarded loops once per program (at most 4096 distinct programs, then counted and dropped) and prints one line naming them. Read fresh on each lift and folded into the lift key.", "none", "read fresh on each consultation", "`src/gpu/rdna2_lifter.cpp`, `src/gpu/dxil_lifted_dump.cpp` (name in `include/blackwall/gpu/rdna2_lifter.h`)" },
    { "BLACKWALL_LOOP_SHAPE", "bool", "off", "Exact `1` runs the loop-shape normalizer before the optimizer, per function body (a hull's entry and patch constant function keep their own blocks): one return block per body, one latch per natural loop and one exit block per natural loop. Read fresh on each lift and folded into the lift key.", "none", "read fresh on each consultation", "`src/gpu/rdna2_lifter.cpp`, `src/gpu/dxil_bitcode.cpp` (name in `include/blackwall/gpu/rdna2_lifter.h`)" },
    { "BLACKWALL_LOW4G_CUSHION", "path", "on", "Reserve a fixed 512 MiB virtual-only cushion below 4 GiB before the host D3D12 device is created, shared process-wide by the runner and its shim modules, and released when a guest 32-bit allocation finds no free run there. One line is logged on reserve and one on the first no-room path of the process. Exact `0`, `off`, `false`, `OFF` or `FALSE` turns it off; any other value or unset keeps it on.", "none", "read at use", "`src/runtime/low4g_cushion.cpp` (name in `include/blackwall/runtime/low4g_cushion.h`)" },
    { "BLACKWALL_MAX_FRAMES", "string", "unset (no cap)", "Frame limit published from `--max-frames`; read by synthetic titles to bound their frame loop.", "none", "published by the runner", "published by `src/runtime/emulator.cpp`; read by `tests/synthetic_games/hello_scarlett/main.cpp` and `tests/synthetic_games/rt_showcase/main.cpp`" },
    { "BLACKWALL_MINIDUMP_DIR", "path", "`%LOCALAPPDATA%\\Blackwall\\minidumps`", "Directory where the self minidump is written.", "none", "read at use", "`src/runtime/crash_report.cpp`, published by `src/runtime/bounded_boot.cpp`" },
    { "BLACKWALL_NET_HOST_SOCKETS", "bool", "off", "Exact `1` sends unmatched HTTP requests to WinHTTP instead of the offline fallback.", "none", "read at use", "`src/shims/libhttpclient_shim.cpp`, `src/shims/xcurl_shim.cpp`" },
    { "BLACKWALL_PACKAGE_ROOT", "path", "unset", "Absolute package root published by the runner; the shim reads `MicrosoftGame.Config` languages from it.", "none", "published by the runner", "`src/shims/xgameruntime_shim.cpp`, published by `src/runtime/emulator.cpp`" },
    { "BLACKWALL_PIPELINE_BOOK", "path", "unset (no book)", "Directory where the pipeline book (`pipeline-book.jsonl`) is written; the value is the directory itself.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`, `src/gpu/rdna2_lifter.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`)" },
    { "BLACKWALL_PIPELINE_COMPILE_JOBS", "uint", "8", "In-flight driver compile job cap; plain decimal in `[1, 8]`, zero or an invalid value keeps 8 and a larger number is capped at 8. The warm-up worker plan is capped by the same number. A caller-thread fallback compile that runs after the pool's bounded wait expires still waits for one of these slots, so its total wait can exceed `BLACKWALL_PIPELINE_WAIT_MS` while the cap is saturated.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp`, `src/gpu/pipeline_pool.cpp`, `src/gpu/pipeline_warmup.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`)" },
    { "BLACKWALL_PIPELINE_WAIT_MS", "uint", "5000", "Bounded wait in milliseconds for a pooled pipeline compile; `0` disarms the pool and restores caller-thread compiles, and a value above 60000 or a non-decimal value keeps the default. The bound covers the pool wait only: the compile-job gate wait on the caller-thread fallback is separate (see `BLACKWALL_PIPELINE_COMPILE_JOBS`).", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`)" },
    { "BLACKWALL_PIPELINE_WARMUP", "string", "unset", "Name defined in `pipeline_pool.h`; no reader in the runner tree on this commit.", "none", "read at use", "name defined in `include/blackwall/gpu/pipeline_pool.h`" },
    { "BLACKWALL_PIPELINE_WORKERS", "uint", "machine sizing (2 when unreadable, max 24)", "Worker count for the pipeline pool; an explicit value overrides the machine sizing and is clamped to `[1, 24]`.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`)" },
    { "BLACKWALL_PIX3_EVENTS", "bool", "off", "Exact `1` turns on PIX3 event markers.", "none", "read at use", "`src/gpu/pix3_events.cpp`" },
    { "BLACKWALL_PIX3_TIMING", "bool", "off", "Exact `1` turns on PIX3 timing.", "none", "read at use", "`src/gpu/pix3_events.cpp`" },
    { "BLACKWALL_PIXEL_LANE", "enum", "`auto` (the device class default, `first-lane`)", "The pixel heap-index form a lift emits: `first-lane` scalarizes a pixel program's heap index to the wave's first active lane (the AMD-safe uniform handle form), `per-lane` keeps the lane's own index and the non-uniform handle; unset, empty, `auto` or any other value follows the device class, which resolves to `first-lane` on every vendor (the tree default since F25). Resolved at device creation and folded into the lift key.", "none", "resolved at device creation", "`src/gpu/shader_ir.cpp`, `src/gpu/device_class.cpp` (name in `include/blackwall/gpu/device_class.h`)" },
    { "BLACKWALL_PREFER_WARP", "bool", "on", "Exact `0` selects the discrete adapter instead of WARP; any other value or unset prefers WARP. Published from `--prefer-warp` or a title profile.", "none", "published by the runner", "`src/shims/d3d12_xs_shim.cpp`, `src/gpu/bcpack_gpu.cpp`, published by `src/runtime/emulator.cpp` and `src/runtime/title_profile.cpp`" },
    { "BLACKWALL_PRELOAD_CARD_TENTHS", "uint", "6", "Warm-start preload ceiling in tenths of the card memory budget; plain decimal in `[1, 10]`, zero or an invalid value keeps 6 and a larger number is capped at 10. The card figure charged is the book's `shader_bytes` proxy (console shader byte length), not a measured driver PSO footprint. The ceiling is per process, so each shard of a `--processes` warm-up applies its own share. The rest of the preload list loads on demand.", "clamped", "read at use", "`src/gpu/pipeline_pool.cpp`, `src/gpu/pipeline_warmup.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`)" },
    { "BLACKWALL_PRELOAD_RAM_FLOOR_MB", "uint", "2048", "RAM headroom floor in MiB for warm-start preloading, checked against both free physical memory and commit headroom with the bytes this run already admitted charged against both; a plain decimal above zero, capped at 1048576, and zero or an invalid value keeps 2048.", "clamped", "read at use", "`src/gpu/pipeline_pool.cpp`, `src/gpu/pipeline_warmup.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`)" },
    { "BLACKWALL_PRESENT_VSYNC", "bool", "on", "Exact `0` holds presents on the high-resolution timer instead of the display vblank; read when a schedule is configured.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/title_profile.cpp`" },
    { "BLACKWALL_PRESENT_PACE", "hex", "`smooth`", "Limiter mode when a frame interval or `--fcap` is active: `smooth` holds a frame only when it is faster than 92 percent of the recent median, `even` uses the plain even interval, `percentile` arms the rolling-window hysteresis limiter, and a decimal rate 10 to 120 selects a fixed-fps interval; unset, empty or unrecognised keeps `smooth`.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_PSO_BLOB_CACHE", "bool", "on", "Per-state PSO blob cache; exact `0` turns it off.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`)" },
    { "BLACKWALL_PSO_COMPILER_GUARD", "enum", "`auto`", "`auto` (unset, empty, unparseable) wraps the driver `CreateGraphicsPipelineState` and `CreateComputePipelineState` calls in the access-violation-class SEH guard on every adapter vendor, AMD and non-AMD alike, which is the default the guard had before the switch existed; `on`/`1`/`true`/`yes` force the guard on, `off`/`0`/`false`/`no` force it off, case-insensitive. The adapter probe uses the run's own `prefer_warp`, the same value the DXIL pass-through policy uses.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`, `src/gpu/pso_guard_policy.cpp` (name in `include/blackwall/gpu/pipeline_startup_limits.h`)" },
    { "BLACKWALL_PSO_DUMP_DIR", "path", "unset (off)", "Directory where refused PSO state blobs are dumped, capped at 512 states per boot.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/bounded_boot.cpp`" },
    { "BLACKWALL_PSO_EVICT", "bool", "off", "A non-empty value not exactly `0` arms eviction of cold graphics states; read per call.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`)" },
    { "BLACKWALL_PSO_HOTSET_DIR", "path", "unset (no record)", "Directory for the drawn-PSO hot set file (`drawn-pipelines.txt`); the value is the directory itself.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/drawn_pso_hotset.h`)" },
    { "BLACKWALL_PSO_OOM_GUARD", "bool", "off", "A value starting with `1` arms the commit-headroom guard; read per call.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/commit_headroom.h`)" },
    { "BLACKWALL_PSO_RESIDENT_MAX", "uint", "4096", "Graphics states a device keeps resident before cold ones become eviction candidates; plain decimal, `0` becomes 1, values above 1000000 are capped, invalid values keep 4096.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/pipeline_pool.h`)" },
    { "BLACKWALL_RASTER_DUMP", "path", "unset (off)", "Raster output path prefix published from `--raster-dump`; read by the hello_scarlett synthetic title.", "none", "published by the runner", "published by `src/runtime/emulator.cpp`; read by `tests/synthetic_games/hello_scarlett/main.cpp`" },
    { "BLACKWALL_RDNA2_CLASS", "hex", "`auto` (PCI range check)", "The RDNA 2 generation class: unset, empty, `auto` or any other value keeps the conservative PCI device-ID range check (an AMD adapter whose device ID sits in the RDNA 2 windows the AMD classifier keeps); `on`/`1`/`true`/`yes` forces the class on for any adapter and `off`/`0`/`false`/`no` forces it off, case-insensitive. Resolved at device creation and folded into the lift key as the device class tag.", "none", "resolved at device creation", "`src/gpu/device_class.cpp` (name in `include/blackwall/gpu/device_class.h`)" },
    { "BLACKWALL_REAL_TITLE", "path", "off", "Any non-empty value not starting with `0` marks a real-title run, suppressing the debug layer unless forced and using the real-title device path; the runner sets it when entering a native PE entry point.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`, `src/runtime/emulator.cpp`" },
    { "BLACKWALL_RESERVED_CORES", "uint", "0 (none)", "Host physical cores reserved for the runner's own render and system threads and excluded from every guest-visible affinity mask. Unset, empty, `auto`, `off`, `none` or `0` reserves nothing; a decimal count reserves that many of the highest-ranked whole physical cores (performance class, home cache complex, primary threads first, clamped to the host's cores); unreadable text reserves nothing and is reported in the placement summary. The remap plans guest masks against the unreserved processors only, while the runner's render and system role classes place on the reserved cores first and workers stay off them while other processors are free. Configurable by switch or `--reserved-cores`.", "clamped", "published by the runner", "`src/runtime/hle_api.cpp`, `src/core/thread_placement.cpp` (name in `include/blackwall/core/thread_placement.h`), published by `src/runtime/emulator.cpp`" },
    { "BLACKWALL_RESIDENCY_HEARTBEAT", "bool", "off", "Exact `1` arms heartbeat-bounded residency waits (slice every heartbeat, device-removal check between slices, named `heartbeat_timeout`) and out-of-lock shed/trim decisions in the texture pressure wiring; any other value keeps the previous one-second slicing and locked trim.", "none", "read at use", "`src/gpu/fence_wait.cpp`, `src/gpu/texture_pressure_wiring.cpp`" },
    { "BLACKWALL_RESIDENCY_HEARTBEAT_MS", "uint", "50 (ceiling 1000)", "Heartbeat slice length in milliseconds when `BLACKWALL_RESIDENCY_HEARTBEAT=1`; plain positive decimal only, invalid or zero keeps 50, above the ceiling capped at 1000.", "clamped", "read at use", "`src/gpu/fence_wait.cpp`" },
    { "BLACKWALL_ROOT_BINDING_PROMOTION", "path", "on", "Opt-out: only the exact value `0` turns root-binding promotion off; absent, empty or any other value leaves it on.", "none", "read at use", "`src/gpu/root_binding.cpp` (question in `include/blackwall/gpu/root_binding.h`)" },
    { "BLACKWALL_RT_DUMP", "path", "unset (off)", "Ray-tracing output path prefix published from `--rt-dump`; read by the rt_showcase and scarlett_arena synthetic titles.", "none", "published by the runner", "published by `src/runtime/emulator.cpp`; read by `tests/synthetic_games/rt_showcase/main.cpp` and `tests/synthetic_games/scarlett_arena/main.cpp`" },
    { "BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS", "uint", "unset (off)", "Test hook for the save crash-safety test: a plain positive decimal N stops an update after N blobs are staged, before any replace and with the staged files left beside their destinations, answering `E_ABORT`; unset, zero or an unparseable value runs the update to completion.", "none", "read at use", "`src/shims/xgameruntime_shim.cpp`" },
    { "BLACKWALL_SAVE_QUOTA_BYTES", "uint", "268435456 (256 MiB)", "Per-provider save quota in bytes, read when a provider opens; a plain positive decimal overrides the 256 MiB default, and unset, zero or an unparseable value keeps it.", "none", "read at use", "`src/shims/xgameruntime_shim.cpp`" },
    { "BLACKWALL_SAVE_ROOT", "path", "`%TEMP%\\blackwall_saves` (saves), `%TEMP%\\blackwall_pls` (PLS)", "Root for save files; when set, persistent local storage goes under `<root>\\pls`.", "none", "read at use", "`src/shims/xgameruntime_shim.cpp`, `src/shims/xgr_api_tables.cpp`" },
    { "BLACKWALL_SHADER_HEAP_CEILING", "bool", "off", "A value starting with `1` arms the shader-heap ceiling; any other value leaves it off.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp`, `src/gpu/shader_heap.cpp` (name in `include/blackwall/gpu/shader_heap.h`)" },
    { "BLACKWALL_SHADER_HEAP_LIMIT_BYTES", "uint", "64 MiB", "Ceiling limit in bytes; absent, empty, non-decimal or zero keeps 64 MiB.", "clamped", "read at use", "`src/shims/d3d12_xs_shim.cpp`, `src/gpu/shader_heap.cpp` (name in `include/blackwall/gpu/shader_heap.h`)" },
    { "BLACKWALL_SHADER_OVERRIDE_DIR", "path", "empty (off)", "Directory of `<hash>.dxil` shader overrides; published from the title profile when present.", "none", "published by the runner", "`src/gpu/shader_ir.cpp`, published by `src/runtime/title_profile.cpp`" },
    { "BLACKWALL_SHADOW_BUFFERS", "bool", "on", "Exact `0` disables per-submission buffer shadow copies; any other value leaves them on.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_SKIP_BINK", "bool", "off", "Any non-empty value other than exactly `0` skips Bink pixel decoding while keeping container metadata and timing; published from the title profile when present.", "none", "published by the runner", "`src/shims/bink2_scarlett_shim.cpp`, published by `src/runtime/title_profile.cpp`" },
    { "BLACKWALL_SMART_ADAPTER", "bool", "off", "Any non-empty value except exact `0`, `off` or `false` enables smart adapter selection; empty or unset leaves it off.", "none", "read at use", "`src/gpu/adapter_selection.cpp`" },
    { "BLACKWALL_SPILL_ARENA", "bool", "off", "A value starting with `1` arms the UAV spill arena binding; read once per process.", "none", "read once per process", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_SPILL_ARENA_BYTES", "uint", "1048576 (1 MiB)", "Size in bytes of one spill arena; values below 4096 or invalid keep 1 MiB.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_SPLIT_SUBMISSIONS", "bool", "off", "Exact `1` turns on submission splitting; read once per process.", "none", "read once per process", "`src/gpu/submission_split.cpp`" },
    { "BLACKWALL_STATS", "bool", "off", "Any non-empty value not starting with `0` prints per-second frame statistics; the runner publishes it from `--stats`.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`, published by `src/runtime/emulator.cpp`" },
    { "BLACKWALL_SYNC_TRACE", "bool", "off", "Exact `1` logs the sync-object create and signal hooks with the guest caller; published by bounded boot forensics.", "none", "published by the runner", "`src/runtime/hle_api.cpp`, published by `src/runtime/bounded_boot.cpp`" },
    { "BLACKWALL_TEXTURE_DETILE", "bool", "on", "Exact `0` disables console texture detiling; any other value leaves it on.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_TEXTURE_STREAM_PRESSURE", "bool", "off", "Exact `1` arms the texture stream pressure wiring; read fresh on each consultation.", "none", "read fresh on each consultation", "`src/gpu/texture_pressure_wiring.cpp` (name in `include/blackwall/gpu/texture_pressure_wiring.h`)" },
    { "BLACKWALL_TEXTURE_UPLOAD_DEBOUNCE_MS", "string", "0 (off)", "Debounce in milliseconds for streamed texture writes; zero or a non-positive value turns it off.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_THREAD_PLACEMENT", "bool", "off", "`1`, `on` or `true` enables thread placement; the runner publishes `on` or `off` from its configuration.", "none", "read at use", "`src/runtime/hle_api.cpp`, published by `src/runtime/emulator.cpp`" },
    { "BLACKWALL_THREAD_PRIORITY", "bool", "default", "Exact `demand` selects demand priority mode on Windows; any other value keeps the default mode.", "none", "read at use", "`src/core/thread_priority.cpp`" },
    { "BLACKWALL_THREAD_SAMPLE_MS", "hex", "0 (off)", "A positive interval in milliseconds starts the thread sampler; published by bounded boot forensics.", "none", "published by the runner", "`src/runtime/thread_sampler.cpp`, published by `src/runtime/bounded_boot.cpp`" },
    { "BLACKWALL_TITLE_ID", "hex", "`0x5CA00001` (shim fallback)", "Hex title id published from the package and returned by `XGameGetXboxTitleId`; unset or unparseable falls back to the shim constant.", "none", "published by the runner", "`src/shims/xgameruntime_shim.cpp`, published by `src/runtime/emulator.cpp`" },
    { "BLACKWALL_TRACE", "bool", "off", "Any non-empty value not starting with `0` turns on shim trace output; the runner publishes it from `--trace`.", "none", "read at use", "the guest shims under `src/shims/`, published by `src/runtime/emulator.cpp`" },
    { "BLACKWALL_TRACE_AV", "bool", "unset (off)", "Legacy alias of `BLACKWALL_AV_TRACE`: the same readers accept either name. The shared trace flag needs exact `1`; the trace vectored exception handler installs on any set value, `0` included.", "none", "read at use", "`src/runtime/av_trace.cpp`, `src/runtime/crash_report.cpp`" },
    { "BLACKWALL_TRIM_DRIVER_CACHE", "bool", "off", "Exact `1` starts the driver shader cache trim worker; read once per process.", "none", "read once per process", "`src/runtime/driver_cache_trim.cpp`" },
    { "BLACKWALL_UAV_WRITEBACK", "path", "on", "Exact `0` disables the bound-UAV writeback path; any other value leaves it on.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_UNSUPPORTED_OPCODE_POLICY", "enum", "`diagnose`", "What a shader translation does with a program that uses an RDNA2 form the lifter has no DXIL lowering for. `diagnose` (unset, empty, or any value other than `reject`) keeps the conservative zero fallback, copies the sorted form names into `ShaderTranslationResult::unsupported_opcodes`, logs one line `[Blackwall][shader] unsupported opcodes: program=<hex> stage=<n> forms=<n> policy=<diagnose|reject> names=<forms>` and counts the program in the shim's `[STATS]` line (`unsup=`, `unsup_refused=`). `reject` (case-insensitive) refuses the translation with `StatusCode::UnsupportedFormat`, the forms named in the error and still listed in the result. Read fresh on every translation and folded into the lift key, so changing the switch invalidates cached translations.", "none", "read fresh on every translation", "`src/gpu/shader_ir.cpp`, `src/gpu/pipeline_warmup.cpp`, `src/gpu/warm_manifest.cpp`, `src/shims/d3d12_xs_shim.cpp` (name in `include/blackwall/gpu/shader_ir.h`)" },
    { "BLACKWALL_VRAM_SLABS", "bool", "off", "A non-empty value not exactly `0` turns on pooled VRAM slabs for small and transient buffers.", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_WATCHDOG", "bool", "off", "A value starting with `1` starts the bring-up deadlock watchdog.", "none", "read at use", "`src/runtime/bringup_watchdog.cpp`" },
    { "BLACKWALL_WATCHDOG_POLL_MS", "hex", "1000", "Watchdog scan interval in milliseconds; a non-positive or non-decimal value keeps 1000.", "none", "read at use", "`src/runtime/bringup_watchdog.cpp`" },
    { "BLACKWALL_WATCHDOG_THRESHOLD_MS", "string", "5000", "Wait time in milliseconds at or above which a cycle is reported; an invalid or non-positive value keeps 5000.", "none", "read at use", "`src/runtime/bringup_watchdog.cpp`" },
    { "BLACKWALL_XAUDIO2_SILENT", "bool", "off", "A value starting with `1` forces the silent null XAudio2 engine.", "none", "read at use", "`src/shims/xaudio2_guest.cpp`" },
    { "BLACKWALL_XGR_DISCOVER", "bool", "off", "A non-empty value not starting with `0` answers unknown `QueryApiImpl` interfaces with the discovery table.", "none", "read at use", "`src/shims/xgr_api_tables.cpp`" },
    { "BLACKWALL_XMA_NO_AVX2", "path", "off", "A non-empty value not starting with `0` disables the AVX2 path in the XMA2 decoder.", "none", "read at use", "`src/shims/xma2_decoder.cpp`" },
    { "BLACKWALL_XMEM_FILEBACKED", "path", "on when `BLACKWALL_XMEM_SECTION_DIR` is set, otherwise off", "Turns file-backed XMem sections on or off; an explicit value overrides the directory-implied default.", "none", "read at use", "`src/kernel/xmem_sections.cpp`" },
    { "BLACKWALL_XMEM_OPEN_HEAP", "bool", "off", "A non-empty value not exactly `0` allows heaps opened over XMem ranges (the open-heap rung).", "none", "read at use", "`src/shims/d3d12_xs_shim.cpp`" },
    { "BLACKWALL_XMEM_PROMOTION", "bool", "on", "Opt-out: only exact `0` refuses promotion of heap spans into dedicated sections.", "none", "read at use", "`src/kernel/xmem_section_promotion.cpp`" },
    { "BLACKWALL_XMEM_SECTION_DIR", "path", "empty", "Directory for file-backed XMem sections; setting it also turns file-backed sections on unless `BLACKWALL_XMEM_FILEBACKED` says otherwise.", "none", "read at use", "`src/kernel/xmem_sections.cpp`" },
    { "BLACKWALL_XMEM_VEH_WATCH", "bool", "off", "Turns on the read-only dirty-page watch for XMem sections.", "none", "read at use", "`src/kernel/xmem_sections.cpp`" },
};

const std::vector<SettingsCatalogRow>& CatalogRowsStorage() {
    static const std::vector<SettingsCatalogRow> rows(kCatalogRows,
        kCatalogRows + sizeof(kCatalogRows) / sizeof(kCatalogRows[0]));
    return rows;
}
}  // namespace

const std::vector<SettingsCatalogRow>& SettingsCatalog::Rows() {
    return CatalogRowsStorage();
}

bool SettingsCatalog::IsKnownSchemaTag(const char* tag) {
    return tag != nullptr && std::string_view(tag) == kSchema;
}

std::string FormatSettingsCatalogJson(const SettingsCatalog& catalog) {
    std::ostringstream out;
    const auto& rows = catalog.Rows();
    out << "{\n";
    out << "  \"schema\": \"blackwall.settings-catalog/1\",\n";
    out << "  \"rows\": [\n";
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        out << "    {\n";
        out << "      \"name\": " << JsonEscape(r.name) << ",\n";
        out << "      \"type\": " << JsonEscape(r.type) << ",\n";
        out << "      \"default\": " << JsonEscape(r.default_value) << ",\n";
        out << "      \"accepted\": " << JsonEscape(r.accepted) << ",\n";
        out << "      \"clamp\": " << JsonEscape(r.clamp) << ",\n";
        out << "      \"stage\": " << JsonEscape(r.stage) << ",\n";
        out << "      \"reader\": " << JsonEscape(r.reader) << "\n";
        out << "    }";
        if (i + 1 < rows.size()) out << ",";
        out << "\n";
    }
    out << "  ]\n";
    out << "}\n";
    return out.str();
}

}  // namespace blackwall
