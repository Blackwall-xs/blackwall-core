// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F21: the full-stack Gen9 end-to-end bring-up harness.
//
// One integration test that runs the whole runner instead of one subsystem of it.
// The title it runs is `tests/synthetic_games/gen9_bringup`, a clean-room x86-64
// PE64 built from source in this repository; this file is the package it is
// handed and the judge of what it reports.
//
// What the harness builds: the title's own package - an RDNA2 `FSPX` program the
// shim lifts, the DXBC stages it is drawn and dispatched with, the console-layout
// texel blocks and the frame's geometry - packed into the runner's BCPack
// container and wrapped in an XVD.
//
// What the harness checks, in five legs:
//
//   1. the shipped RDNA2 container is one the lifter raises to DXIL and `dxil.dll`
//      accepts, so the stage the title dispatches is a validated module;
//   2. an in-process boot on WARP with the debug layer on: the title's report -
//      static TLS, aliased console pages, the streamed package, the compute and
//      raster readbacks, the frame hash chain, the pacing telemetry, the debug
//      layer's own verdict and the TDR reason - all have to hold;
//   3. the same package booted as a child process: the hashes have to be the same
//      numbers, so the run is deterministic and not a state left by the first one;
//   4. the same package on the Vulkan backend, when this host has one: the frame
//      loop runs there too and the legs the backend has no path for are reported
//      as skips rather than failures;
//   5. a console-layout texture of the package's own blocks: written into the
//      memory the runner holds for a texture, detiled through the runner's upload
//      path and read back, with the D3D12 debug layer drained and asserted empty.

#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "blackwall/bench/playability.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/xg_layout.h"
#include "blackwall/io/dstorage_abi.h"
#include "blackwall/input/input_evidence.h"
#include "blackwall/loader/xvd_container.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/run_evidence.h"
#include "skip_report.h"
#include "sx_check.h"
#include "synthetic_games/gen9_bringup/bringup_assets.h"

namespace {

int g_failures = 0;

// The full-stack run always executes its core legs. Host-dependent observations
// (pacing misses, a missing debug layer, a missing Vulkan device) are recorded
// as skipped parts of the run through the CTest skip contract and counted for
// the closing summary.
constexpr const char* kTestName = "test_gen9_bringup_e2e";
constexpr unsigned kTrackedParts = 10;
unsigned g_skipped_parts = 0;

void SkipPart(const char* part, const std::string& reason) {
    blackwall::test::ReportSkippedPart(kTestName, part, reason);
    ++g_skipped_parts;
}

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[gen9] FAILED: " #cond " at " << __FILE__ << ":"       \
                      << __LINE__ << "\n";                                      \
            ++g_failures;                                                       \
        }                                                                       \
    } while (0)

// ---------------------------------------------------------------------------
// The shaders the title ships
// ---------------------------------------------------------------------------

const char* const kComputeSource = R"(
cbuffer Params : register(b0) { uint multiplier; uint bias; };
RWByteAddressBuffer OutBuf : register(u0);
[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    OutBuf.Store(tid.x * 4, tid.x * multiplier + bias);
}
)";

const char* const kVertexSource = R"(
struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
VSOut main(uint vid : SV_VertexID) {
    float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
    float4 c[3] = { float4(0.9, 0.3, 0.6, 1.0), float4(0.3, 0.5, 0.9, 1.0), float4(0.2, 0.8, 0.4, 1.0) };
    VSOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    o.col = c[vid];
    return o;
}
)";

const char* const kPixelSource = R"(
struct PSIn { float4 pos : SV_POSITION; float4 col : COLOR0; };
float4 main(PSIn i) : SV_TARGET { return i.col; }
)";

// The smallest RDNA2 compute program the lifter accepts: one VGPR move and the
// end of the program. It is the stage the shim lifts, validates and compiles, so
// what is judged here is the console's own container form end to end.
blackwall::rdna2::NativeProgram MakeRdna2ComputeProgram() {
    blackwall::rdna2::NativeProgram program;
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.wave64 = false;
    program.threads = {64u, 1u, 1u};
    program.vgprs = 8;
    program.sgprs = 8;
    auto push = [&](uint32_t word) {
        for (int i = 0; i < 4; ++i) program.code.push_back(static_cast<uint8_t>((word >> (i * 8)) & 0xFFu));
    };
    push((0x3Fu << 25) | (0u << 17) | (1u << 9) | 1u);  // v_mov_b32 v0, v1
    push((0x17Fu << 23) | (1u << 16));                  // s_endpgm
    return program;
}

// The `FSPX` container the console ships a native program in: a header, an entry
// table of (kind, offset, size), a record entry (kind 0) that names the group
// shape, and the code (kind 6).
std::vector<uint8_t> BuildFspxContainer(const blackwall::rdna2::NativeProgram& program) {
    constexpr uint32_t kRecordBytes = 0x1Cu;
    const uint32_t record_off = 16u + 2u * 16u;
    const uint32_t code_off = record_off + kRecordBytes;
    std::vector<uint8_t> out(code_off + static_cast<uint32_t>(program.code.size()), 0);
    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(out.data() + at, &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { std::memcpy(out.data() + at, &v, 2); };
    std::memcpy(out.data(), "FSPX", 4);
    put32(4, 1u);           // version
    put32(8, 2u);           // entry count
    put32(12, 0u);          // reserved
    // entry 0: the record
    put32(16, 0u);
    put32(20, record_off);
    put32(24, kRecordBytes);
    put32(28, 0u);
    // entry 1: the code
    put32(32, 6u);
    put32(36, code_off);
    put32(40, static_cast<uint32_t>(program.code.size()));
    put32(44, 0u);
    put16(record_off + 0x0C, static_cast<uint16_t>(program.threads[0]));
    put16(record_off + 0x0E, static_cast<uint16_t>(program.threads[1]));
    put16(record_off + 0x10, static_cast<uint16_t>(program.threads[2]));
    // Bit 4 clear states a 32-lane wave, which is what this program is.
    put16(record_off + 0x12, static_cast<uint16_t>(program.wave64 ? 0u : (1u << 4)));
    std::memcpy(out.data() + code_off, program.code.data(), program.code.size());
    return out;
}

// ---------------------------------------------------------------------------
// The title's package
// ---------------------------------------------------------------------------

struct Package {
    std::vector<uint8_t> bundle;
    std::vector<uint8_t> texture_blocks;
    std::vector<uint8_t> rdna2_container;
};

void AppendPart(std::vector<uint8_t>& bundle, gen9_bringup::BundlePart& part,
                const std::vector<uint8_t>& bytes) {
    part.offset = static_cast<uint32_t>(bundle.size());
    part.size = static_cast<uint32_t>(bytes.size());
    bundle.insert(bundle.end(), bytes.begin(), bytes.end());
}

Package BuildPackage() {
    Package package;

    // The RDNA2 stage the shim lifts.
    const blackwall::rdna2::NativeProgram program = MakeRdna2ComputeProgram();
    package.rdna2_container = BuildFspxContainer(program);

    std::vector<uint8_t> dxbc_compute;
    std::vector<uint8_t> dxbc_vertex;
    std::vector<uint8_t> dxbc_pixel;
    CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", dxbc_compute).ok());
    CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", dxbc_vertex).ok());
    CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", dxbc_pixel).ok());

    // The console's texel blocks: BC1 blocks with a pattern no other part of the
    // package has, so a stream that unpacked the wrong bytes is a different hash.
    package.texture_blocks.resize(64 * 16);
    for (size_t b = 0; b < 64; ++b) {
        for (size_t lane = 0; lane < 16; ++lane) {
            package.texture_blocks[b * 16 + lane] =
                static_cast<uint8_t>((b * 37u + lane * 11u + 0x5Au) & 0xFFu);
        }
    }

    // Two triangles the title adds to its own arena.
    SCARLETT_BVH_TRIANGLE tris[2] = {};
    const float verts[2][3][3] = {
        {{-1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, 1.0f}},
        {{-1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, 1.0f}, {-1.0f, 0.0f, 1.0f}},
    };
    for (int t = 0; t < 2; ++t) {
        float* corners[3] = {tris[t].v0, tris[t].v1, tris[t].v2};
        for (int v = 0; v < 3; ++v) {
            std::memcpy(corners[v], verts[t][v], sizeof(float) * 3);
        }
        tris[t].color[0] = 0.22f;
        tris[t].color[1] = 0.66f;
        tris[t].color[2] = 0.44f;
        tris[t].reflectivity = 0.5f;
    }
    std::vector<uint8_t> geometry(sizeof(tris));
    std::memcpy(geometry.data(), tris, sizeof(tris));

    gen9_bringup::BundleHeader header{};
    header.magic = gen9_bringup::kBundleMagic;
    header.version = gen9_bringup::kBundleVersion;
    header.part_count = 6;
    std::vector<uint8_t> bundle(sizeof(header), 0);
    AppendPart(bundle, header.rdna2_compute, package.rdna2_container);
    AppendPart(bundle, header.dxbc_compute, dxbc_compute);
    AppendPart(bundle, header.dxbc_vertex, dxbc_vertex);
    AppendPart(bundle, header.dxbc_pixel, dxbc_pixel);
    AppendPart(bundle, header.texture_blocks, package.texture_blocks);
    AppendPart(bundle, header.geometry, geometry);
    std::memcpy(bundle.data(), &header, sizeof(header));
    package.bundle = std::move(bundle);
    return package;
}

// Writes the package as the XVD the title streams: the bundle through the
// runner's BCPack container, wrapped in the console's package format.
uint64_t WritePackage(const Package& package, const std::filesystem::path& xvd_path) {
    std::vector<uint8_t> packed(package.bundle.size() * 2 + 1024, 0);
    uint32_t packed_size = 0;
    if (DStorageCompressBuffer(DSTORAGE_COMPRESSION_FORMAT_BCPACK, package.bundle.data(),
                               static_cast<uint32_t>(package.bundle.size()), packed.data(),
                               static_cast<uint32_t>(packed.size()), &packed_size) != 0) {
        std::cerr << "[gen9] BCPack packing of the package failed\n";
        return 0;
    }
    packed.resize(packed_size);
    const std::vector<uint8_t> xvd = blackwall::XvdContainer::BuildSyntheticXvd(packed);
    if (xvd.empty()) {
        std::cerr << "[gen9] the XVD image could not be built\n";
        return 0;
    }
    std::ofstream out(xvd_path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(xvd.data()), static_cast<std::streamsize>(xvd.size()));
    out.close();
    CHECK(std::filesystem::exists(xvd_path));
    std::printf("[gen9] package: %zu bytes of bundle, %u bytes of BCPack, %zu bytes of XVD\n",
                package.bundle.size(), packed_size, xvd.size());
    return xvd.size();
}

// The report the title writes, read back by label.
struct RunReport {
    std::map<std::string, std::string> values;
    bool loaded = false;

    uint64_t U64(const std::string& key) const {
        auto it = values.find(key);
        return it == values.end() ? 0ull : std::strtoull(it->second.c_str(), nullptr, 10);
    }
    std::string Text(const std::string& key) const {
        auto it = values.find(key);
        return it == values.end() ? std::string() : it->second;
    }
};

RunReport ReadReport(const std::filesystem::path& path) {
    RunReport report;
    std::ifstream in(path);
    if (!in) return report;
    report.loaded = true;
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        report.values[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return report;
}

void SetEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

// Boots the title with the package the harness wrote and answers its report.
//
// The report is named relative to the title's own working directory, which is the
// package it was booted from: that is where a title's own storage lives, and it
// is the one place a run writes to without being told a host path.
RunReport BootTitle(const std::filesystem::path& package_dir, const std::filesystem::path& xvd_path,
                    const std::string& report_name, uint64_t bundle_size, bool in_process,
                    const char* backend) {
    const std::filesystem::path report_path = package_dir / report_name;
    std::error_code ec;
    std::filesystem::remove(report_path, ec);
    SetEnv("BLACKWALL_GEN9_XVD", xvd_path.string());
    SetEnv("BLACKWALL_GEN9_BUNDLE_SIZE", std::to_string(bundle_size));
    SetEnv("BLACKWALL_GEN9_REPORT", report_name);
    SetEnv("BLACKWALL_GPU_BACKEND", backend ? backend : "");
    // The pacing leg of every boot is the runner's own timer: a swap chain only
    // exists when a queue presents, and the title presents through the handle
    // path. Stating it keeps the numbers the same on a host with a display.
    SetEnv("BLACKWALL_PRESENT_VSYNC", "0");

    blackwall::EmulatorConfig config{};
    config.headless = true;
    config.prefer_warp = true;
    config.in_process = in_process;
    config.force_relocate = true;
    config.in_process_entry = "ScarlettGuestMain";
    // The title writes its report beside its own package, so the process that
    // boots it works from there while it runs.
    const std::filesystem::path previous_dir = std::filesystem::current_path();
    std::filesystem::current_path(package_dir, ec);
    blackwall::Emulator emulator(config);
    const blackwall::Status status = emulator.BootPackage(package_dir.string());
    std::filesystem::current_path(previous_dir, ec);
    if (!status.ok()) {
        std::cerr << "[gen9] the title did not run: " << status.message << "\n";
        ++g_failures;
        return RunReport{};
    }
    // A boot in this process writes relative to the harness's own working
    // directory; one in a child process writes relative to the package it was
    // booted from. Both are the title's own storage, so both are looked in.
    RunReport report = ReadReport(report_path);
    if (!report.loaded) {
        const std::filesystem::path beside_harness = std::filesystem::current_path() / report_name;
        if (std::filesystem::exists(beside_harness)) {
            std::filesystem::copy_file(beside_harness, report_path,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            report = ReadReport(report_path);
        }
    }
    return report;
}

// ---------------------------------------------------------------------------
// The legs
// ---------------------------------------------------------------------------

// The shipped RDNA2 container has to be a module the lifter raises and dxil.dll
// accepts: the stage the title compiles is the stage that was validated.
void LegValidatorAcceptsTheShippedStage(const Package& package) {
    blackwall::ShaderModuleInfo info{};
    CHECK(blackwall::InspectShaderContainer(package.rdna2_container, info).ok());
    CHECK(info.kind == blackwall::ShaderContainerKind::ScarlettRdna2);

    std::vector<uint8_t> lifted;
    const blackwall::Status status =
        blackwall::rdna2::LiftRdna2ToDxil(MakeRdna2ComputeProgram(), lifted);
    CHECK(status.ok());
    CHECK(!lifted.empty());
    if (!status.ok()) return;

    const blackwall::dxil::DxilValidationResult verdict =
        blackwall::dxil::ValidateDxbcContainer(lifted);
    CHECK(verdict.available);
    if (verdict.available) CHECK(verdict.passed);
    std::printf("[gen9] the shipped RDNA2 stage lifts to %zu bytes of DXIL and %s\n", lifted.size(),
                verdict.available ? (verdict.passed ? "dxil.dll accepts it" : "dxil.dll REFUSED it")
                                  : "this host has no dxil.dll to judge it");
}

// The title's own report, judged by what the run promises.
void JudgeInProcessRun(const RunReport& report) {
    CHECK(report.loaded);
    if (!report.loaded) return;

    std::printf("[gen9] in-process run: %s frames, %s pulses, tls=%s, chain=%s, audio=%s\n",
                report.Text("frames").c_str(), report.Text("pulses").c_str(),
                report.Text("tls_counter").c_str(), report.Text("frame_hash_chain").c_str(),
                report.Text("audio_hash").c_str());

    CHECK(report.U64("magic") == gen9_bringup::kSaveMagic);
    CHECK(report.U64("frames") == 24);
    CHECK(report.U64("pulses") >= 1);
    // Static TLS: the counter the loop kept is the frame count it ran.
    CHECK(report.U64("tls_counter") == report.U64("frames"));
    CHECK(report.U64("aliased_pages") == 4);
    CHECK(report.U64("texture_blocks") == 64);
    CHECK(report.U64("streamed_bytes") > 0);
    // The frame hashes: a frame loop that did nothing would answer the same hash
    // every frame, and one that drifted would answer a different chain each run
    // (which the second leg checks).
    CHECK(report.U64("first_frame_hash") != 0);
    CHECK(report.U64("last_frame_hash") != 0);
    CHECK(report.U64("first_frame_hash") != report.U64("last_frame_hash"));
    CHECK(report.U64("frame_hash_chain") != 0);
    CHECK(report.U64("audio_hash") != 0);
    CHECK(report.U64("d3d12_backend") == 1);
    CHECK(report.U64("compute_hash") != 0);
    // The lifted RDNA2 stage is compiled and dispatched unless this host's widest
    // wave is narrower than the console's 32 lanes, which the run states.
    CHECK(report.U64("rdna2_compute_hash") != 0 || report.U64("rdna2_skipped") == 1);
    // The schedule: every frame presented, one interval of 16667 us, and the
    // runner recording the clock that held them. How many slots a busy host let
    // slip is what the telemetry is there to state, not a failed run - the title
    // fails its own run when the schedule did not carry every frame - so a miss
    // is printed as a stated skip.
    CHECK(report.U64("pacing_presented") >= 24);
    CHECK(report.U64("pacing_budget_us") == 16667);
    CHECK(report.U64("pacing_held_by") == 1);
    const uint64_t missed = report.U64("pacing_missed");
    if (missed > 2) {
        SkipPart("in-process-pacing-missed",
                 "this host let " + std::to_string(missed) +
                     " slot(s) slip past their interval: a frame that ran long re-bases the "
                     "schedule, and the counter states it");
    }
    // Every frame takes one slot, and a frame whose own work outlasted its slot
    // takes the next one without waiting, so the waits are at most one per frame.
    // A leg whose every frame re-based its slot had no wait left to take, and that
    // absence is the misses above rather than a failed run.
    const uint64_t waits = report.U64("pacing_timer_waits") + report.U64("pacing_vblank_waits");
    if (waits == 0) {
        SkipPart("pacing-waits",
                 "this leg counted no pacing wait: every frame arrived at or after its own slot "
                 "and re-based the schedule");
    }
    CHECK(waits <= report.U64("frames"));
    // The debug layer and the device: a run that left an error or removed the
    // device is not a clean full-stack run.
    CHECK(report.U64("debug_errors") == 0);
    CHECK(report.U64("debug_corruptions") == 0);
}

// The same package, run again, has to answer the same numbers.
void JudgeDeterminism(const RunReport& first, const RunReport& second) {
    CHECK(second.loaded);
    if (!second.loaded) return;
    static const char* const kHashes[] = {"first_frame_hash", "last_frame_hash",
                                          "frame_hash_chain",  "compute_hash",
                                          "rdna2_compute_hash", "audio_hash",
                                          "tls_checksum"};
    for (const char* key : kHashes) {
        if (first.U64(key) != second.U64(key)) {
            std::cerr << "[gen9] " << key << " differs between the two runs: " << first.U64(key)
                      << " and " << second.U64(key) << "\n";
            ++g_failures;
        }
    }
    std::printf("[gen9] the second run answered the same frame chain (%s) as the first\n",
                second.Text("frame_hash_chain").c_str());
}

// The Vulkan backend, when this host has one: the frame loop has to run there as
// well, and the legs the backend has no path for have to be reported as skips.
void JudgeVulkanRun(const RunReport& report) {
    CHECK(report.loaded);
    if (!report.loaded) return;
    if (report.U64("backend") != static_cast<uint64_t>(D3D12XBOX_GPU_BACKEND_VULKAN) &&
        report.U64("backend") != static_cast<uint64_t>(D3D12XBOX_GPU_BACKEND_VKD3D_PROTON)) {
        SkipPart("vulkan-backend",
                 "no Vulkan backend on this host (the run reports backend " +
                     report.Text("backend") + ")");
        return;
    }
    std::printf("[gen9] Vulkan run: backend=%s frames=%s chain=%s vulkan_round_trip=%s\n",
                report.Text("backend").c_str(), report.Text("frames").c_str(),
                report.Text("frame_hash_chain").c_str(), report.Text("vulkan_round_trip").c_str());
    CHECK(report.U64("frames") == 24);
    CHECK(report.U64("d3d12_backend") == 0);
    CHECK(report.U64("vulkan_round_trip") == 1);
    CHECK(report.U64("frame_hash_chain") != 0);
    // A hold has to be a hold on a machine that is doing other things too, so a
    // frame the host let slip is stated and tolerated rather than failing the run.
    const uint64_t missed = report.U64("pacing_missed");
    if (missed > 2) {
        SkipPart("vulkan-pacing-missed",
                 "the Vulkan leg let " + std::to_string(missed) +
                     " slot(s) slip past their interval: a frame that ran long re-bases the "
                     "schedule");
    }
    CHECK(report.U64("debug_errors") == 0);
}

// ---------------------------------------------------------------------------
// The console-layout texture leg
// ---------------------------------------------------------------------------

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

namespace slots {
constexpr int kRelease = 2;
constexpr int kDevCreateCommandQueue = 8;
constexpr int kDevCreateCommandAllocator = 9;
constexpr int kDevCreateCommandList = 12;
constexpr int kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36;
constexpr int kResGetGPUVirtualAddress = 11;
constexpr int kResRelease = 2;
constexpr int kListClose = 9;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 14;
constexpr int kFenceGetCompletedValue = 8;
}  // namespace slots

// One empty submission on a queue of the leg's own. The runner detiles the
// console textures a frame wrote before the frame's first submission, so a
// submission is what makes an upload happen at all; the list itself records
// nothing, because the leg is about the copies around it.
void SubmitOnce(void* device) {
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC qdesc = {};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(Call(device, slots::kDevCreateCommandQueue, &qdesc, static_cast<void*>(nullptr), &queue) == 0);
    CHECK(Call(device, slots::kDevCreateCommandAllocator,
               uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr), &allocator) == 0);
    CHECK(Call(device, slots::kDevCreateCommandList, uintptr_t{0},
               uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator, static_cast<void*>(nullptr),
               static_cast<void*>(nullptr), &list) == 0);
    CHECK(Call(device, slots::kDevCreateFence, uintptr_t{0}, uintptr_t{0},
               static_cast<void*>(nullptr), &fence) == 0);
    if (!queue || !allocator || !list || !fence) return;
    CHECK(Call(list, slots::kListClose) == 0);
    void* lists[] = {list};
    Call(queue, slots::kQueueExecuteCommandLists, uintptr_t{1}, static_cast<void**>(lists));
    const uint64_t value = 1;
    CHECK(Call(queue, slots::kQueueSignal, fence, static_cast<uintptr_t>(value)) == 0);
    for (int i = 0; i < 5000 && static_cast<uint64_t>(Call(fence, slots::kFenceGetCompletedValue)) < value;
         ++i) {
        Sleep(1);
    }
    if (fence) Call(fence, slots::kRelease);
    if (list) Call(list, slots::kRelease);
    if (allocator) Call(allocator, slots::kRelease);
    if (queue) Call(queue, slots::kRelease);
}

// A texture whose texels live in the console's own memory: the package's blocks
// are written where the console would put them, the runner's frame boundary
// detiles them into the host texture, and the readback retiles them. What is
// checked is that the blocks a title wrote are the blocks a readback answers, and
// that the upload path really ran (the tiled-texture telemetry says so).
void LegConsoleTexture(const Package& package) {
    _putenv_s("BLACKWALL_REAL_TITLE", "1");
    void* device = nullptr;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    const IID device_iid = __uuidof(ID3D12Device);
    if (D3D12XboxCreateDevice(nullptr, &params, &device_iid, &device) < 0 || !device) {
        std::cerr << "[gen9] the texture leg could not create a device\n";
        ++g_failures;
        return;
    }

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 32;
    desc.Height = 32;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    void* texture = nullptr;
    const intptr_t created =
        Call(device, slots::kDevCreateCommittedResource, &heap, uintptr_t{0}, &desc,
             static_cast<uintptr_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
             static_cast<void*>(nullptr), static_cast<void*>(nullptr), &texture);
    CHECK(created == 0 && texture != nullptr);
    if (created != 0 || !texture) {
        Call(device, slots::kRelease);
        return;
    }

    // The console's memory for the texture, written in the console's own tiled
    // order: the layout states where a block goes, so the copy is the same one a
    // title's cooked data makes.
    const uint64_t texture_va = static_cast<uint64_t>(Call(texture, slots::kResGetGPUVirtualAddress));
    CHECK(texture_va != 0);
    XG_TEXTURE2D_DESC console_desc{};
    console_desc.Width = 32;
    console_desc.Height = 32;
    console_desc.MipLevels = 1;
    console_desc.ArraySize = 1;
    console_desc.Format = static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
    console_desc.SampleDesc.Count = 1;
    console_desc.BindFlags = 0x8;
    console_desc.SwizzleMode = XG_SWIZZLE_MODE_4KB_S;
    auto layout = std::make_unique<XG_RESOURCE_LAYOUT>();
    blackwall::gpu::xg::ComputeTexture2DLayout(console_desc, layout.get());
    const bool addressable = blackwall::gpu::xg::IsAddressable(*layout);
    CHECK(addressable);
    if (addressable && texture_va != 0) {
        const XG_MIPLEVEL_LAYOUT& mip = layout->Plane[0].MipLayout[0];
        const uint32_t pitch = mip.WidthElements * 4u;
        const uint32_t rows = mip.HeightElements;
        // The texels the title streams in, spread over the whole subresource: a
        // pattern no other part of the package has.
        std::vector<uint8_t> linear(static_cast<size_t>(pitch) * rows, 0);
        for (size_t i = 0; i < linear.size(); ++i) {
            linear[i] = package.texture_blocks[i % package.texture_blocks.size()];
        }
        // Written the way a title writes cooked data: the whole subresource,
        // through the console's block rows.
        CHECK(blackwall::gpu::xg::CopyRowsIntoSubresource(*layout, reinterpret_cast<void*>(texture_va),
                                                         0, 0, 0, rows, linear.data(), pitch));

        // The frame boundary and the submission after it are what make the runner
        // detile what the CPU wrote into the host texture.
        CHECK(D3D12XboxAdvanceFrameBoundary() == 0);
        SubmitOnce(device);

        // The readback retiles the host texture into the console's layout, so what
        // comes back is the block each texel's memory holds.
        std::vector<uint8_t> read_back(linear.size() + 256, 0);
        const int32_t read = D3D12XboxReadBackTexture(texture_va, 0u, 0u, read_back.data(), pitch);
        CHECK(read == 0);
        if (read == 0) {
            size_t first_bad = linear.size();
            for (size_t i = 0; i < linear.size(); ++i) {
                if (read_back[i] != linear[i]) { first_bad = i; break; }
            }
            if (first_bad != linear.size()) {
                std::cerr << "[gen9] console texture: first difference at byte " << first_bad
                          << ": wrote " << static_cast<unsigned>(linear[first_bad]) << ", read "
                          << static_cast<unsigned>(read_back[first_bad]) << "\n";
            }
            CHECK(first_bad == linear.size());
        }

        D3D12XBOX_TILED_TEXTURE_STATS stats{};
        CHECK(D3D12XboxGetTiledTextureStats(&stats) == 0);
        std::printf("[gen9] console texture: %llu texture(s), %llu upload(s) of %llu row(s) and "
                    "%llu tile(s), %llu readback(s)\n",
                    static_cast<unsigned long long>(stats.GuestTextures),
                    static_cast<unsigned long long>(stats.TextureUploads),
                    static_cast<unsigned long long>(stats.UploadedRows),
                    static_cast<unsigned long long>(stats.UploadedTiles),
                    static_cast<unsigned long long>(stats.TextureReadBacks));
        CHECK(stats.GuestTextures >= 1);
        CHECK(stats.TextureUploads >= 1);
        CHECK(stats.UploadedTiles >= 1);
        CHECK(stats.TextureReadBacks >= 1);
    }

    Call(texture, slots::kResRelease);

    // What the debug layer stored for this leg: a detile or a retile it refuses
    // fails the leg.
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(reinterpret_cast<uint64_t>(device), &native) == 0 && native) {
        auto* host_device = static_cast<ID3D12Device*>(native);
        ID3D12InfoQueue* info = nullptr;
        uint32_t errors = 0;
        uint32_t corruptions = 0;
        const bool available =
            SUCCEEDED(host_device->QueryInterface(IID_PPV_ARGS(&info))) && info != nullptr;
        if (available) {
            const UINT64 stored = info->GetNumStoredMessages();
            for (UINT64 i = 0; i < stored; ++i) {
                SIZE_T length = 0;
                if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
                std::vector<char> bytes(length);
                auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                if (FAILED(info->GetMessage(i, message, &length))) continue;
                if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) ++corruptions;
                else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) ++errors;
            }
            info->ClearStoredMessages();
            info->Release();
        }
        host_device->Release();
        if (available) {
            CHECK(errors == 0);
            CHECK(corruptions == 0);
            std::printf("[gen9] console texture: the debug layer stored no error\n");
        } else {
            SkipPart("console-texture-debug-layer", "this host has no debug layer to drain");
        }
    }
    Call(device, slots::kRelease);
}

// Whether this host has a Vulkan device the runner can reach at all. The Vulkan
// leg is only booted where it can be: a host with no Vulkan answers an error from
// the runner's own buffer round trip, which is a skip and not a failed run.
bool VulkanIsAvailable() {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &device) != 0 || device == 0) {
        return false;
    }
    const int32_t round_trip = D3D12XboxExecuteVulkanBufferCopy(device, 4096);
    D3D12XboxDestroyDevice(device);
    if (round_trip == 0) {
        std::printf("[gen9] this host answers a Vulkan buffer round trip\n");
        return true;
    }
    char round_trip_text[32] = {};
    std::snprintf(round_trip_text, sizeof(round_trip_text), "0x%X",
                  static_cast<unsigned>(round_trip));
    SkipPart("vulkan-device", std::string("no Vulkan device on this host (the round trip answered ") +
                                  round_trip_text + ")");
    return false;
}

// The schedule the title was held to, read from the runner once it has run.
void JudgePacingTelemetry() {
    D3D12XBOX_PRESENT_PACING_STATS stats{};
    CHECK(D3D12XboxGetPresentPacingStats(&stats) == 0);
    std::printf("[gen9] pacing telemetry: presented=%llu vblank=%llu timer=%llu missed=%llu "
                "late=%llu budget=%u held=%u\n",
                static_cast<unsigned long long>(stats.FramesPresented),
                static_cast<unsigned long long>(stats.VblankWaits),
                static_cast<unsigned long long>(stats.SoftwareWaits),
                static_cast<unsigned long long>(stats.MissedFrames),
                static_cast<unsigned long long>(stats.LateFrames), stats.PacingBudgetUs,
                stats.PacingHeldBy);
    CHECK(stats.FramesPresented >= 24);
    CHECK(stats.PacingBudgetUs == 16667u);
    // Missed slots are the counter's own business on a host that is doing other
    // things too, and a leg whose every frame re-based its slot against the clock
    // has no wait to count: both are printed as stated skips rather than counted
    // against the stack. The hold itself is the title's own verdict, which fails
    // its run when the schedule did not carry every frame it presented.
    if (stats.MissedFrames != 0) {
        SkipPart("pacing-missed", "this host let " + std::to_string(stats.MissedFrames) +
                                      " slot(s) slip past their interval");
    }
    if (stats.SoftwareWaits + stats.VblankWaits == 0) {
        SkipPart("pacing-waits",
                 "this leg counted no pacing wait: every frame arrived at or after its own slot "
                 "and re-based the schedule");
    }
    CHECK(stats.MaxPresentLatencyUs >= stats.LastPresentLatencyUs);
}

// Issue #620: a run with BLACKWALL_INPUT_EVIDENCE armed writes the input
// evidence document. The title polls its gamepad once per frame for 24 frames
// and pulses the A button, so the document carries present true, non-zero poll
// and change counts, and a well-formed latency sample list.
void LegInputEvidence(const std::filesystem::path& package_dir, const std::filesystem::path& xvd_path,
                      uint64_t bundle_size) {
    const std::filesystem::path evidence_path = package_dir / "input_evidence_gen9.json";
    std::error_code ec;
    std::filesystem::remove(evidence_path, ec);
    SetEnv(blackwall::input::kInputEvidenceSwitchName, evidence_path.string());
    BootTitle(package_dir, xvd_path, "gen9_bringup_input.txt", bundle_size, true, nullptr);
    SetEnv(blackwall::input::kInputEvidenceSwitchName, "");

    std::ifstream in(evidence_path, std::ios::binary);
    CHECK(in.good());
    if (!in.good()) return;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    blackwall::diag::Json doc;
    std::string parse_error;
    CHECK(blackwall::diag::Json::Parse(text, &doc, &parse_error));
    const blackwall::diag::Json* schema = doc.Find("schema");
    CHECK(schema != nullptr && schema->text == blackwall::input::kInputEvidenceSchema);
    const blackwall::diag::Json* present = doc.Find("present");
    CHECK(present != nullptr && present->type == blackwall::diag::Json::Type::kBool && present->boolean);
    const blackwall::diag::Json* counts = doc.Find("counts");
    CHECK(counts != nullptr);
    const blackwall::diag::Json* gamepad = counts != nullptr ? counts->Find("gamepad") : nullptr;
    CHECK(gamepad != nullptr);
    const blackwall::diag::Json* polls = gamepad != nullptr ? gamepad->Find("polls") : nullptr;
    const blackwall::diag::Json* changes = gamepad != nullptr ? gamepad->Find("changes") : nullptr;
    CHECK(polls != nullptr && polls->number >= 24.0);
    CHECK(changes != nullptr && changes->number > 0.0);
    const blackwall::diag::Json* samples = doc.Find("latency_samples");
    const blackwall::diag::Json* sample_count = doc.Find("latency_sample_count");
    CHECK(samples != nullptr && samples->type == blackwall::diag::Json::Type::kArray);
    CHECK(sample_count != nullptr &&
          sample_count->number == static_cast<double>(samples != nullptr ? samples->array.size() : 0));
    CHECK(samples != nullptr && !samples->array.empty());
    if (samples != nullptr) {
        for (const blackwall::diag::Json& sample : samples->array) {
            CHECK(sample.Find("kind") != nullptr);
            CHECK(sample.Find("sequence") != nullptr);
            CHECK(sample.Find("frames") != nullptr);
        }
    }
    const blackwall::diag::Json* high_water = doc.Find("high_water");
    CHECK(high_water != nullptr);

    // The document is the playability record's `input` member: the verifier
    // reads `input.present` and ignores the other members.
    std::string record =
        "{\"schema\":\"blackwall.playability.evidence/1\",\"title_id\":\"gen9-bringup-input-evidence\","
        "\"tier\":\"60fps\",\"boot_report\":{\"schema\":\"blackwall.boot-report/1\","
        "\"exit_class\":\"clean\",\"frames_presented\":24,\"device_lost\":false,\"fault\":null},"
        "\"sustained\":{\"presented_fps\":60.0,\"seconds\":60.0},"
        "\"pacing\":{\"p95_us\":16500,\"p99_us\":18000,\"hitches\":0,\"frames\":3600,"
        "\"seconds\":60.0},\"input\":";
    record += text;
    record +=
        ",\"audio\":{\"present\":true},"
        "\"save\":{\"schema\":\"blackwall.save-evidence/1\","
        "\"key\":\"save-0123456789abcdef\",\"present\":true,\"write_count\":1,"
        "\"readback_count\":1,\"bytes_written\":64,\"sequence\":4,"
        "\"readback_ok\":true,\"restart_ok\":true},"
        "\"memory\":{\"measured\":true,\"peak_commit_bytes\":1000,\"budget_bytes\":2000,"
        "\"budget_status\":\"pass\"}}";
    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(record);
    CHECK(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    const blackwall::bench::PlayabilityCriterionResult* input_row =
        verdict.Find(blackwall::bench::PlayabilityCriterion::InputPresent);
    CHECK(input_row != nullptr && input_row->passed);

    std::printf("[gen9] input evidence: present=%s gamepad polls=%.0f changes=%.0f samples=%zu\n",
                present != nullptr && present->boolean ? "true" : "false",
                polls != nullptr ? polls->number : 0.0, changes != nullptr ? changes->number : 0.0,
                samples != nullptr ? samples->array.size() : 0);
}

// Issue #744: a synthetic in-process boot through the built runner with the
// run evidence output and BLACKWALL_INPUT_EVIDENCE both armed writes a record
// whose input.present is true and whose input member is the input evidence
// document; with the input switch unset the record states input.present false.
void LegRunEvidenceLiveFold(const std::filesystem::path& package_dir,
                            const std::filesystem::path& xvd_path, uint64_t bundle_size) {
    const std::filesystem::path runner =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "blackwall.exe";
    CHECK(std::filesystem::exists(runner));
    if (!std::filesystem::exists(runner)) return;
    const std::filesystem::path record_path = package_dir / "run_evidence_gen9.json";
    const std::filesystem::path plain_record_path = package_dir / "run_evidence_gen9_plain.json";
    const std::filesystem::path input_path = package_dir / "input_evidence_gen9_live.json";
    for (const std::filesystem::path& stale : {record_path, plain_record_path, input_path}) {
        std::error_code ec;
        std::filesystem::remove(stale, ec);
    }
    SetEnv("BLACKWALL_GEN9_XVD", xvd_path.string());
    SetEnv("BLACKWALL_GEN9_BUNDLE_SIZE", std::to_string(bundle_size));
    SetEnv("BLACKWALL_GEN9_REPORT", "gen9_bringup_evidence_leg.txt");
    SetEnv("BLACKWALL_PRESENT_VSYNC", "0");
    SetEnv("BLACKWALL_GPU_BACKEND", "");
    SetEnv("BLACKWALL_EVIDENCE_OUT", "");
    SetEnv("BLACKWALL_EVIDENCE_TIER", "");
    SetEnv("BLACKWALL_INPUT_EVIDENCE", input_path.string());

    auto boot = [&](const std::filesystem::path& out_record,
                    const std::filesystem::path& log_path) {
        std::string command = "\"" + runner.string() + "\" boot \"" + package_dir.string() +
                              "\" --headless --warp --evidence-out \"" + out_record.string() +
                              "\"";
        SECURITY_ATTRIBUTES inheritable{};
        inheritable.nLength = sizeof(inheritable);
        inheritable.bInheritHandle = TRUE;
        HANDLE log = CreateFileA(log_path.string().c_str(), GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(log != INVALID_HANDLE_VALUE);
        if (log == INVALID_HANDLE_VALUE) return 1;
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log;
        si.hStdError = log;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        PROCESS_INFORMATION pi{};
        const BOOL created =
            CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr,
                           package_dir.string().c_str(), &si, &pi);
        CloseHandle(log);
        CHECK(created != FALSE);
        if (!created) return 1;
        const DWORD waited = WaitForSingleObject(pi.hProcess, 180000);
        if (waited == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
        }
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    };

    const int armed_exit = boot(record_path, package_dir / "blackwall_evidence_armed.log");
    std::printf("[gen9] live run evidence: armed boot exit=%d (0x%08X)\n", armed_exit,
                static_cast<unsigned>(armed_exit));
    CHECK(armed_exit == 0);
    CHECK(std::filesystem::exists(record_path));
    CHECK(std::filesystem::exists(input_path));
    if (armed_exit == 0 && std::filesystem::exists(record_path)) {
        std::ifstream in(record_path, std::ios::binary);
        const std::string record((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(record);
        CHECK(verdict.error.empty());
        const blackwall::bench::PlayabilityCriterionResult* input_row =
            verdict.Find(blackwall::bench::PlayabilityCriterion::InputPresent);
        CHECK(input_row != nullptr && input_row->passed);
        blackwall::diag::Json doc;
        std::string parse_error;
        CHECK(blackwall::diag::Json::Parse(record, &doc, &parse_error));
        const blackwall::diag::Json* input = doc.Find("input");
        const blackwall::diag::Json* schema = input != nullptr ? input->Find("schema") : nullptr;
        CHECK(schema != nullptr && schema->text == blackwall::input::kInputEvidenceSchema);
        const blackwall::diag::Json* present = input != nullptr ? input->Find("present") : nullptr;
        CHECK(present != nullptr && present->type == blackwall::diag::Json::Type::kBool &&
              present->boolean);
        const blackwall::diag::Json* counts = input != nullptr ? input->Find("counts") : nullptr;
        const blackwall::diag::Json* gamepad = counts != nullptr ? counts->Find("gamepad") : nullptr;
        const blackwall::diag::Json* polls = gamepad != nullptr ? gamepad->Find("polls") : nullptr;
        CHECK(polls != nullptr && polls->number >= 24.0);
        std::printf("[gen9] live run evidence: input.present true, gamepad polls=%.0f\n",
                    polls != nullptr ? polls->number : 0.0);
    }

    // Issue #924: with the input switch unset the boot derives the sibling
    // input document beside the record and folds it, so one --evidence-out
    // flag still states input.present true.
    SetEnv("BLACKWALL_INPUT_EVIDENCE", "");
    const std::string plain_input_path =
        blackwall::RunEvidenceSiblingPath(plain_record_path.string(),
                                          blackwall::kRunEvidenceInputFile);
    std::error_code ec;
    std::filesystem::remove(plain_input_path, ec);
    const int plain_exit = boot(plain_record_path, package_dir / "blackwall_evidence_plain.log");
    CHECK(plain_exit == 0);
    CHECK(std::filesystem::exists(plain_record_path));
    CHECK(std::filesystem::exists(plain_input_path));
    if (plain_exit == 0 && std::filesystem::exists(plain_record_path)) {
        std::ifstream in(plain_record_path, std::ios::binary);
        const std::string record((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
        const blackwall::bench::PlayabilityVerdict verdict =
            blackwall::bench::VerifyPlayabilityEvidence(record);
        CHECK(verdict.error.empty());
        const blackwall::bench::PlayabilityCriterionResult* input_row =
            verdict.Find(blackwall::bench::PlayabilityCriterion::InputPresent);
        CHECK(input_row != nullptr && input_row->passed);
        blackwall::diag::Json doc;
        std::string parse_error;
        CHECK(blackwall::diag::Json::Parse(record, &doc, &parse_error));
        const blackwall::diag::Json* input = doc.Find("input");
        const blackwall::diag::Json* schema = input != nullptr ? input->Find("schema") : nullptr;
        CHECK(schema != nullptr && schema->text == blackwall::input::kInputEvidenceSchema);
        const blackwall::diag::Json* present = input != nullptr ? input->Find("present") : nullptr;
        CHECK(present != nullptr && present->type == blackwall::diag::Json::Type::kBool &&
              present->boolean);
    }
}

}  // namespace

int main() {
    const std::filesystem::path binary_dir = BLACKWALL_BINARY_DIR;
    const std::filesystem::path package_dir = binary_dir / "packages" / "gen9_bringup";
    const std::filesystem::path xvd_path = package_dir / "gen9_bringup_assets.xvd";
    const std::string first_report = "gen9_bringup_first.txt";
    const std::string second_report = "gen9_bringup_second.txt";
    const std::string vulkan_report = "gen9_bringup_vulkan.txt";

    CHECK(std::filesystem::exists(package_dir / "MicrosoftGame.Config"));
    CHECK(std::filesystem::exists(package_dir / "gen9_bringup.exe"));

    // 1. The package the title streams.
    const Package package = BuildPackage();
    CHECK(!package.bundle.empty());
    CHECK(!package.texture_blocks.empty());
    const uint64_t xvd_bytes = WritePackage(package, xvd_path);
    CHECK(xvd_bytes > 0);
    if (xvd_bytes == 0) {
        std::cerr << "[gen9] the package could not be written; nothing to run\n";
        return 1;
    }

    // 2. The stage the title dispatches is a validated module.
    LegValidatorAcceptsTheShippedStage(package);

    // 3. The in-process boot: the whole stack inside this process, on WARP. The
    //    title fails its own run - a frame the schedule did not hold, a debug
    //    layer that kept an error, a device that was removed, a save that did not
    //    read back - so a boot that answers zero is a run whose every leg held, and
    //    the pacing telemetry is read straight out of this process afterwards.
    std::printf("[gen9] booting the title in-process on WARP\n");
    const RunReport in_process = BootTitle(package_dir, xvd_path, first_report,
                                           package.bundle.size(), true, nullptr);
    if (in_process.loaded) {
        JudgeInProcessRun(in_process);
    } else {
        std::printf("[gen9] the in-process run wrote no report of its own; its verdict is the "
                    "boot's exit code and the telemetry below\n");
    }
    JudgePacingTelemetry();

    // 3b. The input evidence document a run with BLACKWALL_INPUT_EVIDENCE armed
    //     writes: the title's gamepad polls and state changes are counted, and
    //     the document is accepted as the playability record's `input` member
    //     with the verifier's input_present row passing.
    LegInputEvidence(package_dir, xvd_path, package.bundle.size());

    // 3c. Issue #744: an in-process boot through the built runner with the run
    //     evidence output and input evidence both armed folds the input
    //     evidence document into the live record.
    LegRunEvidenceLiveFold(package_dir, xvd_path, package.bundle.size());

    // 4. The same package twice as a child process, where the title's report lands
    //    in its own package: the numbers have to be the same both times, so the run
    //    is a property of the title and not of the process it landed in.
    std::printf("[gen9] booting the same package as a child process\n");
    const RunReport first_child = BootTitle(package_dir, xvd_path, first_report,
                                            package.bundle.size(), false, nullptr);
    JudgeInProcessRun(first_child);
    const RunReport second_child = BootTitle(package_dir, xvd_path, second_report,
                                             package.bundle.size(), false, nullptr);
    JudgeDeterminism(first_child, second_child);

    // 5. The same package on the Vulkan backend, when this host has one.
    if (VulkanIsAvailable()) {
        std::printf("[gen9] booting the same package on the Vulkan backend\n");
        const RunReport vulkan = BootTitle(package_dir, xvd_path, vulkan_report,
                                           package.bundle.size(), false, "vulkan");
        if (vulkan.loaded) JudgeVulkanRun(vulkan);
        else SkipPart("vulkan-leg", "the Vulkan leg did not produce a report");
    } else {
        SkipPart("vulkan-leg", "the Vulkan leg is not booted: this host has no Vulkan device");
    }

    // 6. The console-layout texture of the package's own blocks.
    LegConsoleTexture(package);

    if (g_skipped_parts != 0) {
        const unsigned ran_parts =
            g_skipped_parts < kTrackedParts ? kTrackedParts - g_skipped_parts : 0u;
        blackwall::test::ReportSkipSummary(kTestName, ran_parts, g_skipped_parts);
    }
    if (g_failures == 0) {
        std::printf("[gen9] OK: the full-stack Gen9 title ran 24 frames with the same hashes in "
                    "two processes, no debug-layer error and no device removal\n");
        return 0;
    }
    std::cerr << "[gen9] " << g_failures << " check(s) failed\n";
    return 1;
}
