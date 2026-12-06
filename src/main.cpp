// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/shader_heap.h"
#include "blackwall/kernel/xmem_existing_heaps.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/gpu/rt_bvh.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/version.hpp"

namespace {

void PrintUsage() {
    std::cout << blackwall::kVersionBanner << "\n"
              << "Blackwall - Xbox Series X|S (Scarlett) HLE Emulator\n"
              << "Usage:\n"
              << "  blackwall --version\n"
              << "  blackwall inspect <package_dir>\n"
              << "  blackwall boot <package_dir> [--headless] [--in-process] [--gpu|--warp] [--trace] [--stats] [--fcap N] [--force-relocate] [--frames N] [--xmem-mapping] [--readiness-gate] [--shader-heap-ceiling] [--import-routing] [--report path.json] [--rt-dump path.ppm] [--raster-dump path.ppm]\n"
              << "    --xmem-mapping turns on the N4 XMem mapping engine (off by default).\n"
              << "    --readiness-gate turns on the N6 pipeline readiness gate (off by default): input is\n"
              << "      held until the pipeline is ready, refused when it is faulted, and the boot-to-ready\n"
              << "      frames and milliseconds are counted.\n"
              << "    --shader-heap-ceiling puts the N7 ceiling in front of every graphics pipeline\n"
              << "      compile (off by default): a compile that would cross it is refused as\n"
              << "      shader-heap-exhausted with the limit, built, free and peak bytes.\n"
              << "    --import-routing classifies every import into the E1 routing buckets (off by default);\n"
              << "    --report writes the route and stub report of an --import-routing in-process run.\n"
              << "  blackwall diag\n"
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
    if (cmd == "--version" || cmd == "-v" || cmd == "version") {
        std::cout << blackwall::kVersionBanner << "\n";
        return 0;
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

    if (cmd == "boot" && argc >= 3) {
        blackwall::EmulatorConfig cfg;
        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--headless") {
                cfg.headless = true;
            } else if (arg == "--in-process") {
                cfg.in_process = true;
            } else if (arg == "--gpu") {
                cfg.prefer_warp = false;
            } else if (arg == "--warp") {
                cfg.prefer_warp = true;
            } else if (arg == "--trace") {
                cfg.trace = true;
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
                cfg.import_routing = true;
            } else if (arg == "--report" && i + 1 < argc) {
                cfg.report_path = argv[++i];
            } else if (arg == "--rt-dump" && i + 1 < argc) {
                cfg.rt_dump_path = argv[++i];
            } else if (arg == "--raster-dump" && i + 1 < argc) {
                cfg.raster_dump_path = argv[++i];
            } else {
                std::cerr << "[boot] Unknown or incomplete option: " << arg << "\n";
                PrintUsage();
                return 1;
            }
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
        if (!st.ok()) {
            std::cerr << "[boot] Error: " << st.message << "\n";
            return 1;
        }
        std::cout << "[boot] Guest exited cleanly.\n";
        return 0;
    }

    PrintUsage();
    return 1;
}
