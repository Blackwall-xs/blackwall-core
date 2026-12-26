// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#endif

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/pipeline_warmup.h"
#include "blackwall/gpu/shader_heap.h"
#include "blackwall/gpu/warm_manifest.h"
#include "blackwall/gpu/vulkan_backend.h"
#include "blackwall/kernel/xmem_existing_heaps.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/runtime/boot_plan.h"
#include "blackwall/runtime/console_reservation.h"
#include "blackwall/runtime/safe_mode.h"
#include "blackwall/runtime/preflight_doctor.h"
#include "blackwall/runtime/run_evidence.h"
#include "blackwall/runtime/settings_catalog.h"
#include "blackwall/runtime/title_profile.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/diagnose_report.h"
#include "blackwall/runtime/matrix_report.h"
#include "blackwall/runtime/virtual_drive.h"
#include "blackwall/version.hpp"

namespace {

void PrintUsage() {
    std::cout << blackwall::kVersionBanner << "\n"
              << "Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner\n"
              << "Usage:\n"
              << "  blackwall --version\n"
              << "  blackwall --doctor [--json]\n"
              << "  blackwall settings-catalog\n"
              << "  blackwall profile validate <path>\n"
              << "    Validates one title profile file offline through the title profile\n"
              << "    parser and prints one result line: 0 valid, 1 refused with the parser\n"
              << "    reason, 2 usage error. Never boots and reads no package.\n"
              << "  blackwall inspect <package_dir>\n"
              << "  blackwall diagnose <package_dir> [--timeout S] [--out DIR] [--warp]\n"
              << "         [--sample-ms N] [--frames N] [--safe-mode] [--profile PATH]\n"
              << "         [--package-drive L]\n"
              << "    Runs one bounded headless boot with the start-up trace, the shim-result\n"
              << "    ring, the sync trace, the thread sampler, the DXIL dump and DRED armed,\n"
              << "    then writes one JSON document and one Markdown report derived from it.\n"
              << "    --timeout bounds the boot (default 120 s); --out names the artifact\n"
              << "    directory; --warp runs the boot on WARP instead of the host adapter.\n"
              << "    --safe-mode, --profile PATH and --package-drive L pass the boot's own\n"
              << "    safe-mode switch, title profile file and package drive letter through.\n"
              << "  blackwall diagnose --from-run DIR [--out DIR]\n"
              << "    Classifies a saved run directory offline: its boot-report.json, the\n"
              << "    newest crash evidence record, the unclean-end marker and an optional\n"
              << "    run-evidence.json. Prints the same crash classification JSON and\n"
              << "    Markdown lines as the live path and never boots anything.\n"
              << "  blackwall matrix <package_dir> [--timeout S] [--out DIR] [--sample-ms N]\n"
              << "         [--frames N] [--only a,b] [--list] [--safe-mode] [--profile PATH]\n"
              << "         [--package-drive L]\n"
              << "    Runs one bounded headless boot per safe subsystem isolation toggle\n"
              << "    (baseline, --warp, --vulkan, BLACKWALL_SKIP_BINK=1,\n"
              << "    BLACKWALL_XAUDIO2_SILENT=1, BLACKWALL_GPU_SKIP_DISPATCH=1) and writes a\n"
              << "    JSON and text comparison of exit code, wall time, fault/trap RVA and frames\n"
              << "    rendered, naming which toggle changes the failure mode. --safe-mode,\n"
              << "    --profile PATH and --package-drive L reach every configuration's boot.\n"
              << "  blackwall boot <package_dir> [--mode interactive|child] [--headless|--window] [--in-process|--child-process] [--gpu|--warp] [--vulkan] [--trace] [--boot-trace] [--stats] [--fcap N] [--force-relocate] [--frames N] [--xmem-mapping] [--readiness-gate] [--shader-heap-ceiling] [--import-routing|--no-import-routing] [--tls-slot0-redirect|--no-tls-slot0-redirect] [--thread-placement] [--cores spec] [--safe-mode|--no-safe-mode] [--report path.json] [--run-dir DIR] [--run-report path.json] [--rt-dump path.ppm] [--raster-dump path.ppm] [--evidence-out PATH] [--evidence-tier 30fps|60fps] [--evidence-memory-budget-bytes N] [--print-plan]\n"
              << "    The default mode is interactive: in-process mapping, import routing, TLS\n"
              << "      slot-0 redirection and a visible window. Explicit flags override the\n"
              << "      profile; --mode child (or --child-process) selects the child-process path.\n"
              << "    --headless hides the present window; --window shows it again.\n"
              << "    --vulkan runs the title's device on the Vulkan backend instead of D3D12, so a\n"
              << "      synthetic bring-up title presents through the D3D12.X to Vulkan present path.\n"
              << "    --boot-trace arms the in-process start-up trace (off by default): the crash\n"
              << "      report then carries the last file the run opened, the last import it\n"
              << "      resolved, the last open a shim made itself, the last delay-load it bound\n"
              << "      and the last call it routed into a replacement.\n"
              << "    --xmem-mapping turns on the N4 XMem mapping engine (off by default).\n"
              << "    --readiness-gate turns on the N6 pipeline readiness gate (off by default): input is\n"
              << "      held until the pipeline is ready, refused when it is faulted, and the boot-to-ready\n"
              << "      frames and milliseconds are counted.\n"
              << "    --frame-log-session turns on the Issue #649 session metadata comment line\n"
              << "      for the frame log (off by default): once armed, build, adapter,\n"
              << "      resolution, target fps, switches and session start UTC are written\n"
              << "      once after the version header, before frame 0.\n"
              << "    --shader-heap-ceiling puts the N7 ceiling in front of every graphics pipeline\n"
              << "      compile (off by default): a compile that would cross it is refused as\n"
              << "      shader-heap-exhausted with the limit, built, free and peak bytes.\n"
              << "    --import-routing classifies every import into the E1 routing buckets; on by\n"
              << "      default in the interactive mode. --no-import-routing opts out and\n"
              << "      --import-routing forces it on;\n"
              << "    --tls-slot0-redirect rewrites the title's gs:[0x58] TLS loads to a per-thread\n"
              << "      guest array instead of shadowing host TLS slot 0; on by default in the\n"
              << "      interactive mode. --no-tls-slot0-redirect opts out and\n"
              << "      --tls-slot0-redirect forces it on;\n"
              << "    --thread-placement turns on F52 CPU P-core/CCD placement for the runner's\n"
              << "      own threads and for console affinity masks remapped by the HLE shims.\n"
              << "    --cores spec applies BLACKWALL_CORES: empty/auto = every processor, off = no\n"
              << "      placement, a number = that many processors (P-core primaries first), a list\n"
              << "      such as 0-7,16-23 = exactly those processor indices.\n"
              << "    --reserved-cores N applies BLACKWALL_RESERVED_CORES: N host physical cores\n"
              << "      are kept for the runner's render and system threads and excluded from\n"
              << "      every guest-visible affinity mask (empty = none reserved).\n"
              << "    --cpu-topology spec applies BLACKWALL_GUEST_CPU_TOPOLOGY: empty/console =\n"
              << "      the console shape (7 cores, 14 logical processors with SMT), off = the\n"
              << "      host's own topology answers, smt-off = 7 logical processors, or\n"
              << "      <cores>c<threads>t for an explicit shape.\n"
              << "    --package-drive X applies BLACKWALL_PACKAGE_DRIVE: the package drive letter\n"
              << "      the run prefers (default G). When the letter is occupied the runner\n"
              << "      prints the named collision and maps the first free letter above it.\n"
              << "    --require-drive refuses to boot with a named failure when the preferred\n"
              << "      letter cannot be mapped to the package folder.\n"
    << "    --report path writes the boot report (blackwall.boot-report/1) of the run: exit\n"
    << "      class, frame counts, fault class, device-lost flag, warm-cache statistics,\n"
    << "      stage timings and the switches in effect, on every boot exit path. The boot\n"
    << "      result is kept when the report cannot be written: the run still prints its\n"
    << "      own result and exits 2 when a clean boot's report failed to write.\n"
    << "    --run-report writes the route and stub report of an --import-routing in-process\n"
    << "      run (the blackwall.run-report.v1 journal the old --report wrote).\n"
    << "    --evidence-out PATH arms the playability run evidence writer (off by default):\n"
    << "      the run writes one blackwall.playability.evidence/1 record to PATH when it\n"
    << "      ends, stating the runner's exit class (clean only on a clean guest exit;\n"
    << "      a non-zero guest exit, a timeout or a boot failure is recorded non-clean),\n"
    << "      --evidence-tier selects 30fps or 60fps (default 60fps), and\n"
    << "      --evidence-memory-budget-bytes N states the memory budget the record is\n"
    << "      judged against. Both of those need --evidence-out; with --evidence-out\n"
    << "      unset no record is written.\n"
    << "    --run-dir DIR arms the run evidence directory emitter (off by default):\n"
    << "      the boot creates DIR and writes the artifacts it produced under the\n"
    << "      builder's exact names (run.json, boot-report.json, frame-log.txt,\n"
    << "      input.json, save.json, memory.json) so blackwall run-evidence DIR is\n"
    << "      reachable from a real run; av-sync.json is skipped with a named reason\n"
    << "      when no audio evidence document exists. Documents carry the title id\n"
    << "      contract only and no path. With --run-dir unset no directory or file\n"
    << "      is created.\n"
    << "    --profile path applies an optional user-supplied per-title runtime\n"
    << "      profile (profiles/<title_id>.json by default): safe runtime knobs\n"
    << "      such as prefer_warp, gpu_backend, shader_override_dir, skip_bink,\n"
    << "      frame_rate, hdr10, present_vsync, guest_cpu_topology, in_process,\n"
    << "      import_routing, tls_slot0_redirect, headless, package_drive,\n"
    << "      require_drive and safe_mode. The profile carries an optional schema\n"
    << "      version key (1 current, 0 legacy unversioned, both accepted); an\n"
    << "      unknown version, unknown key or duplicate key is refused. CLI flags\n"
    << "      and environment variables take precedence over profile values.\n"
    << "    --safe-mode turns off the enumerated risky class B mechanisms listed\n"
    << "      in docs/ENV_SWITCHES.md (safe-mode set); --no-safe-mode turns the\n"
    << "      switch back off. Precedence: explicit flag > BLACKWALL_SAFE_MODE >\n"
    << "      profile key safe_mode > off.\n"
    << "    --print-plan resolves the boot plan (title profile, mode flags, the\n"
    << "      safe-mode set, the requested and available package drive and the\n"
    << "      effective switches), prints one blackwall.boot-plan/1 JSON document\n"
    << "      and exits 0 without mapping the image or creating a window. A\n"
    << "      profile path is printed only when --profile was given explicitly.\n"
    << "  blackwall --diag-mcp\n"
              << "    serves the built-in diagnostic tool on stdin/stdout: JSON-RPC 2.0, one\n"
              << "    request per line, one response per line. Tools: boot_trace_scan, symbolize,\n"
              << "    shader_summary, pso_summary. Opt-in; a plain run never enters it.\n"
              << "  blackwall diag\n"
              << "  blackwall warm-pipeline-cache <book_dir> [--workers N] [--wait-ms N]\n"
              << "         [--shard I/N] [--processes N] [--dry-run]\n"
              << "    Translates the shaders a recorded pipeline book names, so the next boot\n"
              << "    finds them cached. --shard covers one shard of the book; --processes N runs\n"
              << "    N child processes, one per shard; --dry-run plans the shard and compiles\n"
              << "    nothing. The book is written by a run with BLACKWALL_PIPELINE_BOOK set.\n"
              << "  blackwall prepare-shaders <book_dir> [--verify] [--workers N] [--wait-ms N]\n"
              << "         [--dry-run] [--coverage-json PATH] [--hotset PATH]\n"
              << "    Offline shader preparation for a launcher pre-run stage: warms the shader\n"
              << "    cache from the book and writes the warm pipeline manifest; --verify checks\n"
              << "    the manifest and the cache without translating or deleting anything.\n"
              << "    Exit codes: 0 ok, 1 usage, 2 warm-up or manifest write failed,\n"
              << "    3 manifest absent or damaged, 4 an entry mismatched, 5 an entry is\n"
              << "    missing.\n"
              << "  blackwall run-evidence <dir> --tier 30fps|60fps --out PATH [--json]\n"
              << "    Builds one blackwall.playability.evidence/1 record from a run evidence\n"
              << "    directory (boot-report.json, frame-log.txt, av-sync.json when an audio\n"
              << "    document exists, input.json, save.json, memory.json, run.json) and\n"
              << "    writes it to PATH; --json also prints the record.\n"
              << "    Exit codes: 0 written, 1 usage, 2 missing or invalid input, 3 the output\n"
              << "    file could not be written.\n"
              << "  blackwall xmem-selftest [--gpu] [--existing-heaps] [--large]\n"
              << "    --gpu uses the hardware adapter instead of WARP.\n"
              << "    --existing-heaps runs the D3D12 existing-heap probe over synthetic memory.\n"
              << "    --large adds the section rows above 4 GiB (commits several GiB).\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage();
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "boot") {
        // Issue #646: the console address space ranges are reserved here, at
        // process entry, before the package is opened and before any window,
        // device or pipe is created. The in-process answer reads the flags and
        // the environment the boot resolver reads; a title profile that turns
        // in-process off is seen when the boot resolves, and the reservation is
        // released before the child process is created.
        // Issue #588: safe mode is resolved from the same argv slice and the
        // environment the entry step can see (explicit flag > BLACKWALL_SAFE_MODE
        // > off) so an inherited BLACKWALL_CONSOLE_RESERVATION=1 does not
        // reserve on a safe-mode run. A profile-only safe_mode is not visible
        // yet; Emulator::BootPackage releases the entry reservation when the
        // profile resolves safe mode on.
        bool explicit_in_process = false;
        bool explicit_child = false;
        std::string mode;
        std::optional<bool> entry_safe_mode;
        // Issue #777: a --print-plan run reserves nothing, because it maps
        // no image and creates no window; the range reservation is a boot
        // side effect and the plan stays free of side effects.
        bool entry_print_plan = false;
        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--in-process") {
                explicit_in_process = true;
            } else if (arg == "--child-process" || arg == "--no-in-process") {
                explicit_child = true;
            } else if (arg == "--mode" && i + 1 < argc) {
                mode = argv[++i];
            } else if (arg == "--safe-mode") {
                entry_safe_mode = true;
            } else if (arg == "--no-safe-mode") {
                entry_safe_mode = false;
            } else if (arg == "--print-plan") {
                entry_print_plan = true;
            }
        }
        if (!entry_print_plan) {
            const bool in_process = blackwall::runtime::EntrySelectsInProcessFromEnvironment(
                explicit_in_process, explicit_child, mode);
            blackwall::EmulatorConfig entry_config;
            entry_config.safe_mode = entry_safe_mode;
            const bool safe_mode =
                blackwall::ResolveSafeMode(entry_config, blackwall::TitleProfile{});
            blackwall::runtime::ReserveConsoleRangesAtEntry(in_process, safe_mode);
        }
    }
    if (cmd == "--version" || cmd == "-v" || cmd == "version") {
        std::cout << blackwall::kVersionBanner << "\n";
        // Issue #1105: the version output names the build commit and dirty
        // marker beside the unchanged version banner.
        std::cout << "commit " << blackwall::kBuildCommit << " " << blackwall::kBuildDirtyMarker
                  << "\n";
        return 0;
    }
    if (cmd == "--doctor" || cmd == "doctor") {
        bool json_output = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--json") {
                json_output = true;
            } else {
                std::cerr << "[doctor] unknown option: " << arg << "\n";
                return 2;
            }
        }
        return blackwall::RunPreflightDoctor(json_output);
    }
    if (cmd == "settings-catalog") {
        if (argc != 2) {
            std::cerr << "[settings-catalog] unexpected option: " << argv[2] << "\n";
            return 2;
        }
        std::cout << blackwall::FormatSettingsCatalogJson();
        return 0;
    }
    if (cmd == "--diag-mcp") {
        // F61: the built-in diagnostic stdio tool. Opt-in, read-only, and it
        // serves nothing but the pipe: a run never enters this mode by
        // accident because nothing else accepts this spelling.
        return blackwall::diag::RunDiagMcpStdio();
    }

    if (cmd == "diag") {
        blackwall::D3D12Backend backend;
        auto st = backend.Initialize(true, false);
        if (!st.ok()) {
            std::cerr << "[diag] D3D12 init failed: " << st.message << "\n";
            return 1;
        }
        const auto& info = backend.AdapterInfo();
        std::cout << "[diag] Adapter: " << info.description
                  << " (WARP=" << (info.is_warp ? "yes" : "no")
                  << ", Device5=" << (info.supports_device5 ? "yes" : "no")
                  << ", DXR Tier=" << info.raytracing_tier << ")\n";
        return 0;
    }

    if (cmd == "xmem-selftest") {
        bool prefer_warp = true;
        bool probe_existing_heaps = false;
        bool large = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--gpu") {
                prefer_warp = false;
            } else if (arg == "--existing-heaps") {
                probe_existing_heaps = true;
            } else if (arg == "--large") {
                large = true;
            } else {
                std::cerr << "[xmem] unknown option: " << arg << "\n";
                return 2;
            }
        }
        blackwall::D3D12Backend backend;
        auto st = backend.Initialize(prefer_warp, false);
        if (!st.ok()) {
            std::cerr << "[xmem] D3D12 init failed: " << st.message << "\n";
            return 1;
        }
        const auto& adapter = backend.AdapterInfo();
        blackwall::XMemAdapterMemoryInfo info{};
        info.description = adapter.description;
        info.dedicated_video_memory = adapter.dedicated_video_memory;
        info.shared_system_memory = adapter.shared_system_memory;
        info.software = adapter.is_warp;
        info.uma = adapter.is_uma;
        // P1: only a device that exposes ID3D12Device13 can open a subrange.
        info.has_device13 = adapter.supports_device13;

        blackwall::XMemRuntime runtime;
        st = runtime.Initialize(info);
        if (!st.ok()) {
            std::cerr << "[xmem] initialise failed: " << st.message << "\n";
            return 1;
        }
        std::string detail;
        st = backend.ValidateXMemHeapPlan(runtime.HeapPlan(), blackwall::kXMemClusterBytes, detail);
        std::cout << "[xmem] adapter=" << (info.description.empty() ? "unknown" : info.description)
                  << " class=" << blackwall::XMemAdapterClassName(runtime.HeapPlan().adapter_class)
                  << " plan=" << runtime.HeapPlan().name << "\n"
                  << "[xmem] heap-create " << detail << "\n";
        if (!st.ok()) {
            std::cerr << "[xmem] heap validation failed: " << st.message << "\n";
            return 1;
        }
        std::string summary;
        st = runtime.RunSelfTest(summary);
        if (!st.ok()) {
            std::cerr << "[xmem] self-test failed: " << st.message << "\n";
            return 1;
        }
        std::cout << "[xmem] selftest " << summary << "\n";

        // ADR 0004: the rung is chosen per range, not per adapter. Walk one
        // synthetic range per class through the policy on this adapter and
        // print what each took, so a refusal is visible in the log instead of
        // showing up as a silently copied range. Synthetic descriptors only: no
        // title data is read, written or included.
        runtime.Policy().SetLogSink([](const std::string& line) {
            std::cout << "[xmem] " << line << "\n";
        });
        {
            struct RangeRow {
                blackwall::XMemRangeClass range_class;
                bool gpu_write_target;
                bool gpu_writes;
                blackwall::XMemRangeShape shape;
                bool texture_row_major;
                bool protection_change_per_frame;
            };
            const RangeRow rows[] = {
                {blackwall::XMemRangeClass::R1GpuReadOnce, false, false,
                 blackwall::XMemRangeShape::Buffer, false, false},
                {blackwall::XMemRangeClass::R2CpuAndGpu, false, true,
                 blackwall::XMemRangeShape::Buffer, false, false},
                {blackwall::XMemRangeClass::R3Texture, false, false,
                 blackwall::XMemRangeShape::Texture, true, false},
                {blackwall::XMemRangeClass::R4RenderTarget, true, true,
                 blackwall::XMemRangeShape::Buffer, false, false},
                {blackwall::XMemRangeClass::R5ProtectionChurn, false, false,
                 blackwall::XMemRangeShape::Buffer, false, true},
                {blackwall::XMemRangeClass::R6Other, false, false,
                 blackwall::XMemRangeShape::Buffer, false, false},
            };
            uint64_t index = 0;
            for (const RangeRow& row : rows) {
                blackwall::XMemRangeDescriptor range{};
                range.base = 0x0000015000000000ull + index * blackwall::kXMemClusterBytes;
                range.size = blackwall::kXMemClusterBytes;
                range.allocation_base = range.base;
                range.allocation_size = range.size;
                range.range_class = row.range_class;
                range.shape = row.shape;
                range.texture_row_major = row.texture_row_major;
                range.committed = true;
                range.one_protection = true;
                range.cross_adapter_flag = true;
                range.gpu_write_target = row.gpu_write_target;
                range.gpu_writes = row.gpu_writes;
                range.protection_changes_last_frame = row.protection_change_per_frame ? 1 : 0;
                const blackwall::XMemRangeServed served = runtime.Policy().Apply(range);
                std::cout << "[xmem] range class=" << blackwall::XMemRangeClassName(served.range_class)
                          << " rung=" << blackwall::XMemRungName(served.rung)
                          << " gpu_reads_identity=" << (served.gpu_can_read_identity_pages ? "yes" : "no")
                          << " copied=" << served.bytes_copied << " reason=\"" << served.reason << "\"\n";
                ++index;
            }
            runtime.Metrics().EndFrame();
            const blackwall::XMemMetricsSnapshot policy_snapshot = runtime.Metrics().Snapshot(
                runtime.Allocator().MappedPageCount(), runtime.Store().UsedPageCount());
            uint64_t by_rung[4] = {};
            for (size_t rung = 0; rung < 4; ++rung) {
                for (size_t cls = 0; cls < static_cast<size_t>(blackwall::XMemRangeClass::Count); ++cls) {
                    by_rung[rung] += policy_snapshot.ranges_by_rung[rung][cls];
                }
            }
            std::cout << "[xmem] range-policy rung1=" << by_rung[0] << " rung2=" << by_rung[1]
                      << " rung3=" << by_rung[2] << " refused=" << policy_snapshot.refused_ranges
                      << " refused_distinct=" << policy_snapshot.refused_distinct_ranges
                      << " bytes_copied_frame=" << policy_snapshot.bytes_copied_frame << "\n";
        }

        // Rung 3's mechanism on this adapter, over the runner's own identity
        // pages rather than a probe region: the answer is either an open heap
        // or a refusal with the HRESULT, and both are printed.
        {
            void* rung3_range = nullptr;
            if (runtime.Allocator()
                    .Reserve(nullptr, blackwall::kXMemClusterBytes,
                             blackwall::XMemPageSize::Page2MB, &rung3_range)
                    .ok()) {
                if (runtime.Allocator()
                        .Commit(rung3_range, blackwall::kXMemClusterBytes,
                                blackwall::XMemPageSize::Page2MB)
                        .ok()) {
                    blackwall::XMemOpenedHeap opened;
                    const blackwall::Status open_st = opened.Open(
                        backend.NativeDevice(), rung3_range, blackwall::kXMemClusterBytes);
                    std::cout << "[xmem] rung3-open " << (open_st.ok() ? "ok" : "refused")
                              << " detail=\"" << opened.Detail() << "\"\n";
                    opened.Reset();
                }
                runtime.Allocator().Release(rung3_range, blackwall::kXMemClusterBytes);
            }
        }

        if (probe_existing_heaps) {
            blackwall::XMemExistingHeapProbeReport report;
            st = blackwall::RunXMemExistingHeapProbe(backend.NativeDevice(), large, report);
            std::cout << "[xmem] probe has_device=" << (report.has_device ? "yes" : "no")
                      << " feature_supported=" << (report.feature_supported ? "yes" : "no")
                      << " device3=" << (report.has_device3 ? "yes" : "no")
                      << " device13=" << (report.has_device13 ? "yes" : "no") << "\n";
            for (const auto& row : report.rows) {
                std::cout << "[xmem] probe test=" << row.test
                          << " outcome=" << blackwall::XMemProbeOutcomeName(row.outcome);
                if (row.error != 0) {
                    char code[16] = {};
                    std::snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(row.error));
                    std::cout << (row.from_win32_error ? " error=" : " hr=") << code;
                }
                std::cout << " note=\"" << row.note << "\"\n";
            }
            std::cout << "[xmem] probe-summary rows=" << report.rows.size()
                      << " ok=" << report.Count(blackwall::XMemProbeOutcome::Ok)
                      << " refused=" << report.Count(blackwall::XMemProbeOutcome::Refused)
                      << " unsupported=" << report.Count(blackwall::XMemProbeOutcome::Unsupported)
                      << " skipped=" << report.Count(blackwall::XMemProbeOutcome::Skipped)
                      << " failed=" << report.Count(blackwall::XMemProbeOutcome::Failed) << "\n";
            if (!st.ok()) {
                std::cerr << "[xmem] probe failed: " << st.message << "\n";
                return 1;
            }
        }
        return 0;
    }

    if (cmd == "warm-pipeline-cache" && argc >= 3) {
        blackwall::gpu::WarmupOptions options;
        options.book_directory = argv[2];
        // Issue #525: the startup warm-up burst keeps the host RAM and commit
        // floors and the high-performance adapter's DXGI local budget.
        options.preload_memory = blackwall::gpu::QueryHostPreloadMemoryFacts();
        uint32_t processes = 1;
        bool shard_given = false;
        const auto parse_number = [&](int& i, uint32_t& out) -> bool {
            if (i + 1 >= argc) return false;
            char* end = nullptr;
            const unsigned long value = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || value > 100000ul) return false;
            out = static_cast<uint32_t>(value);
            return true;
        };
        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--workers") {
                if (!parse_number(i, options.workers) || options.workers == 0) {
                    std::cerr << "[warmup] --workers needs a positive number\n";
                    return 1;
                }
            } else if (arg == "--wait-ms") {
                if (!parse_number(i, options.wait_ms)) {
                    std::cerr << "[warmup] --wait-ms needs a number\n";
                    return 1;
                }
            } else if (arg == "--processes") {
                if (!parse_number(i, processes) || processes == 0) {
                    std::cerr << "[warmup] --processes needs a positive number\n";
                    return 1;
                }
            } else if (arg == "--shard") {
                if (i + 1 >= argc) {
                    std::cerr << "[warmup] --shard needs I/N\n";
                    return 1;
                }
                const std::string spec = argv[++i];
                const size_t slash = spec.find('/');
                if (slash == std::string::npos) {
                    std::cerr << "[warmup] --shard needs I/N, got '" << spec << "'\n";
                    return 1;
                }
                char* end = nullptr;
                const unsigned long index =
                    std::strtoul(spec.substr(0, slash).c_str(), &end, 10);
                if (end == nullptr || *end != '\0') {
                    std::cerr << "[warmup] --shard index is not a number\n";
                    return 1;
                }
                const unsigned long count = std::strtoul(spec.c_str() + slash + 1, &end, 10);
                if (end == nullptr || *end != '\0' || count == 0 || index >= count) {
                    std::cerr << "[warmup] --shard range is not a valid shard of the book\n";
                    return 1;
                }
                options.shard_index = static_cast<uint32_t>(index);
                options.shard_count = static_cast<uint32_t>(count);
                shard_given = true;
            } else if (arg == "--dry-run") {
                options.dry_run = true;
            } else {
                std::cerr << "[warmup] unknown option: " << arg << "\n";
                PrintUsage();
                return 1;
            }
        }
        const auto run = [](const blackwall::gpu::WarmupOptions& o) {
            const blackwall::gpu::WarmupSummary summary = blackwall::gpu::WarmPipelineBook(o);
            std::cout << "[warmup] dir=" << o.book_directory << " shard=" << o.shard_index << "/"
                      << o.shard_count << " entries=" << summary.report.entries
                      << " unique=" << summary.report.unique
                      << " warmed=" << summary.report.warmed
                      << " failed=" << summary.report.failed
                      << " skipped_bad=" << summary.report.skipped_bad
                      << " deferred=" << summary.report.deferred_by_ceiling
                      << " deferred_bytes=" << summary.report.deferred_bytes
                      << " memory_refused=" << summary.report.refused_by_memory_gate
                      << " preload_stop="
                      << blackwall::gpu::PreloadStopReasonName(summary.report.preload_stop)
                      << " no_blob=" << summary.skipped_no_blob
                      << " shaders=" << summary.shaders_translated
                      << " bytes=" << summary.translated_bytes
                      << " slow=" << summary.report.slow
                      << " elapsed_ms=" << summary.report.elapsed_us / 1000u << "\n";
            return summary.report.failed == 0 ? 0 : 1;
        };
        if (processes <= 1 || shard_given) {
            return run(options);
        }
#if defined(_WIN32)
        // One child process per shard, all started before any is waited for, so
        // the shards are translated at the same time.
        std::vector<std::vector<std::string>> storage;
        std::vector<std::vector<const char*>> argvs;
        storage.reserve(processes);
        argvs.reserve(processes);
        for (uint32_t p = 0; p < processes; ++p) {
            std::vector<std::string> args;
            args.reserve(10);
            args.push_back("warm-pipeline-cache");
            args.push_back(options.book_directory);
            if (options.workers != 0) {
                args.push_back("--workers");
                args.push_back(std::to_string(options.workers));
            }
            args.push_back("--wait-ms");
            args.push_back(std::to_string(options.wait_ms));
            if (options.dry_run) args.push_back("--dry-run");
            args.push_back("--shard");
            args.push_back(std::to_string(p) + "/" + std::to_string(processes));
            storage.push_back(std::move(args));
        }
        for (const std::vector<std::string>& args : storage) {
            std::vector<const char*> argv_child;
            argv_child.reserve(args.size() + 2);
            argv_child.push_back(argv[0]);
            for (const std::string& arg : args) argv_child.push_back(arg.c_str());
            argv_child.push_back(nullptr);
            argvs.push_back(std::move(argv_child));
        }
        std::vector<intptr_t> children;
        children.reserve(processes);
        for (uint32_t p = 0; p < processes; ++p) {
            const intptr_t child = _spawnv(_P_NOWAIT, argv[0], argvs[p].data());
            if (child == -1) {
                std::cerr << "[warmup] could not start shard " << p << "/" << processes << "\n";
                return 1;
            }
            children.push_back(child);
        }
        int failures = 0;
        for (intptr_t child : children) {
            int status = 0;
            if (_cwait(&status, child, 0) == -1 || status != 0) ++failures;
        }
        if (failures != 0) {
            std::cerr << "[warmup] " << failures << " of " << processes
                      << " shards reported a failure\n";
            return 1;
        }
        return 0;
#else
        // Without a process API worth using here, the shards are run one after
        // another in this process; each shard is still the same work.
        int failures = 0;
        for (uint32_t p = 0; p < processes; ++p) {
            options.shard_index = p;
            options.shard_count = processes;
            if (run(options) != 0) ++failures;
        }
        return failures == 0 ? 0 : 1;
#endif
    }

    if (cmd == "prepare-shaders" && argc >= 3) {
        // Issue #532: offline preparation and manifest verify, usable as a
        // launcher pre-run stage. No title is launched on this path.
        blackwall::gpu::WarmupOptions options;
        options.book_directory = argv[2];
        options.preload_memory = blackwall::gpu::QueryHostPreloadMemoryFacts();
        bool verify_only = false;
        const auto parse_number = [&](int& i, uint32_t& out) -> bool {
            if (i + 1 >= argc) return false;
            char* end = nullptr;
            const unsigned long value = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || value > 100000ul) return false;
            out = static_cast<uint32_t>(value);
            return true;
        };
        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--verify") {
                verify_only = true;
            } else if (arg == "--workers") {
                if (!parse_number(i, options.workers) || options.workers == 0) {
                    std::cerr << "[prepare-shaders] --workers needs a positive number\n";
                    return 1;
                }
            } else if (arg == "--wait-ms") {
                if (!parse_number(i, options.wait_ms)) {
                    std::cerr << "[prepare-shaders] --wait-ms needs a number\n";
                    return 1;
                }
            } else if (arg == "--dry-run") {
                options.dry_run = true;
            } else if (arg == "--coverage-json" && i + 1 < argc) {
                options.coverage_json_path = argv[++i];
            } else if (arg == "--hotset" && i + 1 < argc) {
                options.hotset_path = argv[++i];
            } else {
                std::cerr << "[prepare-shaders] unknown option: " << arg << "\n";
                PrintUsage();
                return 1;
            }
        }
        const auto report = [](const char* result, int code,
                               const blackwall::gpu::WarmManifestVerify& verify,
                               uint64_t warmed, uint64_t failed) {
            std::cout << "[prepare-shaders] result=" << result << " exit=" << code
                      << " expected=" << verify.expected << " loaded=" << verify.loaded
                      << " mismatched=" << verify.mismatched << " skipped=" << verify.skipped
                      << " warmed=" << warmed << " failed=" << failed << "\n";
            return code;
        };
        uint64_t warmed = 0;
        uint64_t failed = 0;
        if (!verify_only) {
            const blackwall::gpu::WarmupSummary summary =
                blackwall::gpu::WarmPipelineBook(options);
            warmed = summary.report.warmed;
            failed = summary.report.failed;
            if (summary.report.failed != 0) {
                const blackwall::gpu::WarmManifestVerify verify =
                    blackwall::gpu::VerifyWarmManifest(options.book_directory);
                return report("warmup-failed", 2, verify, warmed, failed);
            }
            if (!summary.manifest_written && !options.dry_run) {
                const blackwall::gpu::WarmManifestVerify verify =
                    blackwall::gpu::VerifyWarmManifest(options.book_directory);
                return report("manifest-write-failed", 2, verify, warmed, failed);
            }
        }
        const blackwall::gpu::WarmManifestVerify verify =
            blackwall::gpu::VerifyWarmManifest(options.book_directory);
        if (!verify.present) {
            return report("manifest-missing", 3, verify, warmed, failed);
        }
        if (verify.damaged) {
            return report("manifest-damaged", 3, verify, warmed, failed);
        }
        if (verify.mismatched != 0) {
            return report("manifest-mismatch", 4, verify, warmed, failed);
        }
        if (verify.skipped != 0) {
            return report("manifest-missing-entry", 5, verify, warmed, failed);
        }
        const blackwall::gpu::WarmCacheCoverageReport coverage =
            blackwall::gpu::ComputeWarmCacheCoverage(options.book_directory);
        // Issue #654: drawn hot set coverage. A named --hotset path that cannot
        // be read is an error; the default drawn-pipelines.txt is measured only
        // when it is present in the book directory.
        const std::string hotset_file =
            options.hotset_path.empty()
                ? options.book_directory + "/" +
                      std::string(blackwall::gpu::kDrawnPipelinesFileName)
                : options.hotset_path;
        std::vector<blackwall::gpu::HotsetEntry> hotset_entries;
        std::uint64_t hotset_unparsed = 0;
        bool have_hotset = blackwall::gpu::LoadDrawnHotsetFile(
            hotset_file, &hotset_entries, &hotset_unparsed);
        if (!have_hotset && !options.hotset_path.empty()) {
            std::cerr << "[prepare-shaders] could not read hotset " << hotset_file << "\n";
            return 1;
        }
        const blackwall::gpu::HotsetCoverageReport hotset_coverage =
            have_hotset ? blackwall::gpu::ComputeHotsetCoverage(coverage, hotset_entries)
                        : blackwall::gpu::HotsetCoverageReport{};
        if (!options.coverage_json_path.empty()) {
            std::ofstream out(options.coverage_json_path, std::ios::binary | std::ios::trunc);
            if (!out) {
                std::cerr << "[prepare-shaders] could not write "
                          << options.coverage_json_path << "\n";
                return 1;
            }
            out << blackwall::gpu::FormatWarmCacheCoverageJson(
                coverage, have_hotset ? &hotset_coverage : nullptr);
            out.put('\n');
        }
        std::cout << "[prepare-shaders] coverage="
                  << coverage.coverage_pct << "% (" << coverage.hit_count << "/"
                  << coverage.recorded_states << " states, "
                  << coverage.miss_count << " missing, "
                  << coverage.corrupt_count << " corrupt, "
                  << coverage.blob_bytes << " blob bytes)\n";
        if (have_hotset) {
            std::cout << "[prepare-shaders] hotset-coverage="
                      << hotset_coverage.coverage_pct << "% ("
                      << hotset_coverage.covered_drawn_states << "/"
                      << hotset_coverage.drawn_states << " drawn states, "
                      << hotset_coverage.uncovered_drawn_states << " uncovered, "
                      << hotset_coverage.key_mismatch_drawn_states << " key mismatches, "
                      << hotset_unparsed << " unparsed lines)\n";
        }
        return report("ok", 0, verify, warmed, failed);
    }

    if (cmd == "diagnose") {
        return blackwall::diagnose::RunDiagnoseCommand(argc, argv);
    }

    if (cmd == "matrix") {
        return blackwall::matrix::RunMatrixCommand(argc, argv);
    }

    if (cmd == "inspect" && argc >= 3) {
        blackwall::Emulator emu;
        blackwall::PackageInspectionReport rep;
        auto st = emu.InspectPackage(argv[2], rep);
        if (!st.ok()) {
            std::cerr << "[inspect] Error: " << st.message << "\n";
            return 1;
        }
        std::cout << "Title: " << rep.config.display_name << " (" << rep.config.title_id << ")\n"
                  << "Identity: " << rep.config.identity_name << " v" << rep.config.version << "\n"
                  << "Scarlett Native: " << (rep.config.IsNativeScarlett() ? "YES (XboxGen9)" : "NO") << "\n"
                  << "Executable: " << rep.executable_path << " (PE64=" << (rep.main_pe.is_pe64 ? "yes" : "no") << ")\n"
                  << "Imports (" << rep.main_pe.imports.size() << " modules):\n";
        for (const auto& mod : rep.main_pe.imports) {
            std::cout << "  - " << mod.dll_name
                      << (mod.is_scarlett_hle ? " [HLE -> " + mod.redirected_target + "]" : "")
                      << " (" << mod.symbols.size() << " symbols)\n";
        }
        return 0;
    }

    if (cmd == "run-evidence") {
        // Issue #618: the offline builder over one run evidence directory.
        std::string out;
        std::string err;
        const int code = blackwall::RunRunEvidenceCli(argc - 1, argv + 1, &out, &err);
        std::cout << out << std::flush;
        std::cerr << err << std::flush;
        return code;
    }

    if (cmd == "profile") {
        // Issue #860: the offline title profile validation verb. It calls the
        // one profile parser and returns before any package or boot code runs.
        std::string out;
        std::string err;
        const int code = blackwall::RunProfileValidateCli(argc - 1, argv + 1, &out, &err);
        std::cout << out << std::flush;
        std::cerr << err << std::flush;
        return code;
    }

    if (cmd == "boot" && argc >= 3) {
        blackwall::EmulatorConfig cfg;
        std::optional<blackwall::BootMode> selected_mode;
        std::optional<bool> cli_headless;
        std::optional<bool> cli_in_process;
        std::optional<bool> cli_import_routing;
        std::optional<bool> cli_tls_slot0_redirect;
        // Issue #777: --vulkan is published to the environment only for a real
        // boot; a --print-plan run reports the backend in the plan and
        // publishes nothing.
        bool print_plan = false;
        bool cli_vulkan = false;
        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--mode" && i + 1 < argc) {
                blackwall::BootMode parsed = blackwall::kDefaultBootMode;
                if (!blackwall::ParseBootModeName(argv[++i], parsed)) {
                    std::cerr << "[boot] --mode needs interactive or child, got '"
                              << argv[i] << "'\n";
                    return 1;
                }
                selected_mode = parsed;
            } else if (arg == "--headless") {
                cli_headless = true;
            } else if (arg == "--window") {
                cli_headless = false;
            } else if (arg == "--in-process") {
                cli_in_process = true;
            } else if (arg == "--child-process" || arg == "--no-in-process") {
                cli_in_process = false;
            } else if (arg == "--gpu") {
                cfg.prefer_warp = false;
            } else if (arg == "--warp") {
                cfg.prefer_warp = true;
            } else if (arg == "--vulkan") {
                // The shim reads the backend from the process environment when
                // it creates the device, and a title reaches the shim long
                // before it reaches this flag, so the switch is published
                // before the boot starts (see below the argument loop).
                cli_vulkan = true;
            } else if (arg == "--print-plan") {
                print_plan = true;
            } else if (arg == "--trace") {
                cfg.trace = true;
            } else if (arg == "--boot-trace") {
                cfg.boot_trace = true;
            } else if (arg == "--stats") {
                cfg.stats = true;
            } else if (arg == "--fcap" && i + 1 < argc) {
                char* end = nullptr;
                const unsigned long cap = std::strtoul(argv[++i], &end, 10);
                if (end == argv[i] || *end != '\0' || cap > 100000) {
                    std::cerr << "[boot] --fcap needs a frame rate (0 = no cap), got '" << argv[i] << "'\n";
                    return 1;
                }
                cfg.fps_cap = static_cast<int32_t>(cap);
            } else if (arg == "--force-relocate") {
                cfg.force_relocate = true;
            } else if (arg == "--xmem-mapping") {
                cfg.enable_xmem_mapping = true;
            } else if (arg == "--readiness-gate") {
                cfg.enable_readiness_gate = true;
            } else if (arg == "--frame-log-session") {
                cfg.enable_frame_log_session = true;
            } else if (arg == "--shader-heap-ceiling") {
                cfg.enable_shader_heap_ceiling = true;
            } else if (arg == "--frames" && i + 1 < argc) {
                char* end = nullptr;
                const unsigned long frames = std::strtoul(argv[++i], &end, 10);
                if (end == argv[i] || *end != '\0') {
                    std::cerr << "[boot] --frames needs a number, got '" << argv[i] << "'\n";
                    return 1;
                }
                cfg.max_frames = static_cast<uint32_t>(frames);
            } else if (arg == "--import-routing") {
                cli_import_routing = true;
            } else if (arg == "--no-import-routing") {
                cli_import_routing = false;
            } else if (arg == "--tls-slot0-redirect") {
                cli_tls_slot0_redirect = true;
            } else if (arg == "--no-tls-slot0-redirect") {
                cli_tls_slot0_redirect = false;
            } else if (arg == "--thread-placement") {
                cfg.enable_thread_placement = true;
            } else if (arg == "--cores" && i + 1 < argc) {
                cfg.core_selection = argv[++i];
            } else if (arg == "--reserved-cores" && i + 1 < argc) {
                cfg.reserved_cores = argv[++i];
            } else if (arg == "--cpu-topology" && i + 1 < argc) {
                cfg.guest_cpu_topology = argv[++i];
            } else if (arg == "--package-drive" && i + 1 < argc) {
                const char letter = blackwall::vfs::ParsePackageDriveLetter(argv[++i]);
                if (letter == 0) {
                    std::cerr << "[boot] --package-drive needs one letter A-Z, got '"
                              << argv[i] << "'\n";
                    return 1;
                }
                cfg.package_drive = letter;
            } else if (arg == "--require-drive") {
                cfg.require_package_drive = true;
            } else if (arg == "--safe-mode") {
                cfg.safe_mode = true;
            } else if (arg == "--no-safe-mode") {
                cfg.safe_mode = false;
            } else if (arg == "--profile" && i + 1 < argc) {
                cfg.profile_path = argv[++i];
            } else if (arg == "--report") {
                // Issue #569: a missing or empty path fails loudly here rather
                // than turning into a boot with no report at all.
                if (i + 1 >= argc) {
                    std::cerr << "[boot] --report needs a path\n";
                    return 1;
                }
                const std::string report_path = argv[++i];
                if (report_path.empty()) {
                    std::cerr << "[boot] --report needs a non-empty path\n";
                    return 1;
                }
                cfg.report_path = report_path;
            } else if (arg == "--run-dir") {
                // Issue #836: a missing or empty path fails loudly before the boot.
                if (i + 1 >= argc) {
                    std::cerr << "[boot] --run-dir needs a path\n";
                    return 1;
                }
                const std::string run_dir = argv[++i];
                if (run_dir.empty()) {
                    std::cerr << "[boot] --run-dir needs a non-empty path\n";
                    return 1;
                }
                cfg.run_dir = run_dir;
            } else if (arg == "--run-report" && i + 1 < argc) {
                cfg.run_report_path = argv[++i];
            } else if (arg == "--rt-dump" && i + 1 < argc) {
                cfg.rt_dump_path = argv[++i];
            } else if (arg == "--raster-dump" && i + 1 < argc) {
                cfg.raster_dump_path = argv[++i];
            } else if (arg == "--evidence-out" && i + 1 < argc) {
                cfg.evidence_out_path = argv[++i];
            } else if (arg == "--evidence-tier" && i + 1 < argc) {
                cfg.evidence_tier = argv[++i];
                blackwall::bench::PlayabilityTier parsed = blackwall::bench::PlayabilityTier::k60Fps;
                if (!blackwall::bench::ParsePlayabilityTier(cfg.evidence_tier, &parsed)) {
                    std::cerr << "[boot] --evidence-tier needs 30fps or 60fps, got '"
                              << cfg.evidence_tier << "'\n";
                    return 1;
                }
            } else if (arg == "--evidence-memory-budget-bytes" && i + 1 < argc) {
                cfg.evidence_memory_budget_bytes = argv[++i];
                const std::string& budget = cfg.evidence_memory_budget_bytes;
                bool digits = !budget.empty() && budget.size() <= 15;
                for (const char ch : budget) {
                    if (ch < '0' || ch > '9') digits = false;
                }
                if (!digits) {
                    std::cerr << "[boot] --evidence-memory-budget-bytes needs a decimal byte count, got '"
                              << budget << "'\n";
                    return 1;
                }
            } else {
                std::cerr << "[boot] Unknown or incomplete option: " << arg << "\n";
                PrintUsage();
                return 1;
            }
        }
        // Issue #563: an explicit --mode fixes all four boot-mode switches;
        // individual flags still override the mode they were given with.
        if (selected_mode.has_value()) {
            const blackwall::BootModeSettings defaults = blackwall::BootModeDefaults(*selected_mode);
            cfg.headless = defaults.headless;
            cfg.in_process = defaults.in_process;
            cfg.import_routing = defaults.import_routing;
            cfg.tls_slot0_redirect = defaults.tls_slot0_redirect;
        }
        if (cli_headless.has_value()) cfg.headless = *cli_headless;
        if (cli_in_process.has_value()) cfg.in_process = *cli_in_process;
        if (cli_import_routing.has_value()) cfg.import_routing = *cli_import_routing;
        if (cli_tls_slot0_redirect.has_value()) cfg.tls_slot0_redirect = *cli_tls_slot0_redirect;
        // Issue #618: the evidence tier and budget only tune the record the
        // evidence writer would write, so without --evidence-out they are
        // refused instead of validated and silently ignored.
        if (cfg.evidence_out_path.empty() && cfg.run_dir.empty() &&
            (!cfg.evidence_tier.empty() || !cfg.evidence_memory_budget_bytes.empty())) {
            std::cerr << "[boot] --evidence-tier and --evidence-memory-budget-bytes need "
                         "--evidence-out or --run-dir\n";
            return 1;
        }
        if (cli_vulkan && !print_plan) {
            blackwall::gpu::PublishGpuBackendSwitch("vulkan");
        }
        if (print_plan) {
            // Issue #777: resolve the plan and print it, then exit before any
            // boot side effect: no shader-heap or backend switch is published,
            // no console range is reserved, no package drive is mapped, no
            // window is created and no report file is written.
            blackwall::runtime::BootPlan plan;
            const blackwall::Status plan_status =
                blackwall::runtime::ResolveBootPlan(argv[2], cfg, cli_vulkan, &plan);
            if (!plan_status.ok()) {
                std::cerr << "[boot] Error: " << plan_status.message << "\n";
                return 1;
            }
            std::vector<std::string> command_line;
            command_line.reserve(static_cast<size_t>(argc - 1));
            for (int i = 1; i < argc; ++i) command_line.push_back(argv[i]);
            std::cout << blackwall::runtime::FormatBootPlanJson(plan, command_line);
            return 0;
        }
        // N7: the shim is a DLL with its own copy of the core library, so the
        // switch and the limit are published in the process environment before the
        // package is opened: the shim is armed for the run's whole life, at the
        // limit this run configured rather than at a second default.
        if (cfg.enable_shader_heap_ceiling) {
            blackwall::gpu::PublishShaderHeapCeilingSwitch(cfg.shader_heap);
        }
        blackwall::Emulator emu(cfg);
        auto st = emu.BootPackage(argv[2]);
        // Issue #646: a range still held after the run is given back here; an
        // unarmed or child-process run has nothing to release.
        blackwall::runtime::ReleaseAllConsoleRanges();
        // Issue #618: finish the run evidence session explicitly with the real
        // exit class when this module holds an observed session. An in-process
        // run's record is written by the shim module's own session, which reads
        // the class the runner published before the shim unloaded, and a
        // session that observed nothing writes nothing, so this does not
        // overwrite it. Issue #925: a termination path that already flushed the
        // session through FlushRunEvidenceOnExit leaves it finished, so this
        // Finish is idempotent and writes no second record.
        if (blackwall::RunEvidenceSession* session =
                blackwall::RunEvidenceSession::FromEnvironment()) {
            if (session->observed()) {
                // Issue #744: pass the device-lost state and the fault line the
                // boot observed into Finish, so a live record states them.
                // Issue #837: a device loss the removal latch recorded states
                // the device_lost class, never a clean one.
                const blackwall::runtime::BootReport& boot_report = emu.LastBootReport();
                std::string fault_line = boot_report.fault;
                if (fault_line.empty() && boot_report.device_lost) {
                    fault_line = "device lost: " + boot_report.device_lost_reason;
                }
                const char* exit_class =
                    boot_report.device_lost
                        ? blackwall::kRunEvidenceExitDeviceLost
                        : blackwall::RunEvidenceExitClassForBootStatus(st);
                session->Finish(exit_class, boot_report.device_lost, fault_line);
            }
        }
        if (!st.ok()) {
            // The boot result is never hidden: its message and exit code stand
            // even when the report could not be written; the runner already
            // printed the report failure on stderr.
            std::cerr << "[boot] Error: " << st.message << "\n";
            return 1;
        }
        std::cout << "[boot] Guest exited cleanly.\n";
        if (!emu.LastBootReportStatus().ok()) {
            // A clean boot whose report could not be written fails loudly, with
            // its own exit code so the caller can tell it from a boot failure.
            return 2;
        }
        return 0;
    }

    PrintUsage();
    return 1;
}
