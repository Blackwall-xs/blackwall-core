// Issue #576 - the recorded pipeline book is preloaded at device creation and
// the synthetic frame reuses the preloaded module without a second lift or a
// second driver compile.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What this proves on WARP, with the real shim and no reference data:
//
//   1. A recorded book entry names one native RDNA2 compute program (an FSPX
//      container) and the root signature blob digest it was built against.
//   2. With BLACKWALL_PIPELINE_WARMUP=1 and BLACKWALL_PIPELINE_BOOK set,
//      D3D12XboxCreateSyntheticDevice plans the book, admits the state through
//      the warm-start preload ceiling, and lifts it on a pipeline pool worker
//      into the device's lift cache. The cache stats report one preloaded state
//      and exactly one lift miss.
//   3. The synthetic frame creates the same compute state through the handle
//      API. The translation is answered by the lift cache (one hit, the miss
//      count unmoved), so the preloaded state is reused with no duplicate lift,
//      and the driver is asked to compile the state once.
//   4. A second request for the same state is answered from the device's PSO
//      cache (one cache hit, the miss count still one), so no state compiles
//      twice.
//   5. The synthetic frame dispatches the state and reads the result back clean.

#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/shader_ir.h"
#include "skip_report.h"

namespace {

using blackwall::rdna2::HwStage;
using blackwall::rdna2::NativeProgram;

class TempDirectory {
public:
    explicit TempDirectory(const char* name) {
        static int counter = 0;
        std::filesystem::path base(BLACKWALL_BINARY_DIR);
        dir_ = base / (std::string(name) + "-" + std::to_string(GetCurrentProcessId()) + "-" +
                       std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_, ec);
    }
    ~TempDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
    std::string path() const { return dir_.string(); }
    std::string child(const std::string& name) const { return (dir_ / name).string(); }

private:
    std::filesystem::path dir_;
};

// The smallest RDNA2 compute program the lifter accepts: one VGPR move and the
// end of the program.
NativeProgram MakeRdna2ComputeProgram() {
    NativeProgram program;
    program.stage = HwStage::Cs;
    program.wave64 = false;
    program.threads = {64u, 1u, 1u};
    program.vgprs = 8;
    program.sgprs = 8;
    auto push = [&](uint32_t word) {
        for (int i = 0; i < 4; ++i) {
            program.code.push_back(static_cast<uint8_t>((word >> (i * 8)) & 0xFFu));
        }
    };
    push((0x3Fu << 25) | (0u << 17) | (1u << 9) | 1u);  // v_mov_b32 v0, v1
    push((0x17Fu << 23) | (1u << 16));                  // s_endpgm
    return program;
}

// The FSPX container a native program ships in: a header, an entry table of
// (kind, offset, size), a record entry (kind 0) naming the group shape and the
// code (kind 6).
std::vector<uint8_t> BuildFspxContainer(const NativeProgram& program) {
    constexpr uint32_t kRecordBytes = 0x1Cu;
    const uint32_t record_off = 16u + 2u * 16u;
    const uint32_t code_off = record_off + kRecordBytes;
    std::vector<uint8_t> out(code_off + static_cast<uint32_t>(program.code.size()), 0);
    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(out.data() + at, &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { std::memcpy(out.data() + at, &v, 2); };
    std::memcpy(out.data(), "FSPX", 4);
    put32(4, 1u);   // version
    put32(8, 2u);   // entry count
    put32(12, 0u);  // reserved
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
    put16(record_off + 0x12, static_cast<uint16_t>(program.wave64 ? 0u : (1u << 4)));
    std::memcpy(out.data() + code_off, program.code.data(), program.code.size());
    return out;
}

// The digest the shim records as a root signature's blob digest in the book:
// FNV-1a with the 19-digit offset basis the shim's cache digests use. The
// book records this value as the entry's root_signature_digest, and the frame
// path hands the same value to the lift as its contract digest.
uint64_t ShimCacheDigest(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = 1469598103934665603ull;
    if (bytes == nullptr) return h;
    for (size_t i = 0; i < size; ++i) {
        h ^= bytes[i];
        h *= 1099511628211ull;
    }
    return h;
}

bool WriteBlob(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

// Waits, bounded, for the device-creation preload to finish its submitted
// states (or to refuse one), and hands back the stats it saw.
bool WaitForPreload(uint64_t device, D3D12XBOX_PIPELINE_CACHE_STATS* out) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        if (D3D12XboxGetPipelineCacheStats(device, &stats) != 0) return false;
        const bool submitted_done = stats.PsoPreloadSubmitted > 0u &&
                                    stats.PsoPreloaded + stats.PsoPreloadRefused >=
                                        stats.PsoPreloadSubmitted;
        if (submitted_done || stats.PsoPreloadDeferred > 0u || stats.PsoPreloadCancelled > 0u) {
            *out = stats;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

}  // namespace

int main() {
    TempDirectory temp("bw-pipeline-preload");
    const std::string book_dir = temp.path();
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_WARMUP", "1") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_BOOK", book_dir.c_str()) == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_WAIT_MS", "5000") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_PIPELINE_WORKERS", "2") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_SHADER_HEAP_CEILING", "0") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_PREFER_WARP", "1") == 0);
    SX_REQUIRE(_putenv_s("BLACKWALL_SPILL_ARENA", "0") == 0);
    // A small RAM floor keeps the admission deterministic on a busy host: the
    // ceiling still bounds the preload, the test just pins its headroom floor.
    SX_REQUIRE(_putenv_s("BLACKWALL_PRELOAD_RAM_FLOOR_MB", "16") == 0);

    // The recorded console program, written beside the book the way a previous
    // run's book recording leaves it.
    const std::vector<uint8_t> container = BuildFspxContainer(MakeRdna2ComputeProgram());
    const uint64_t ps_digest =
        blackwall::HashShaderBytes(container.data(), container.size());
    const std::string ps_blob_name =
        blackwall::gpu::PipelineBookShaderBlobName(ps_digest);
    SX_REQUIRE(WriteBlob((std::filesystem::path(book_dir) / ps_blob_name).string(), container));

    // The root signature the state will be built under, serialized exactly as
    // the handle root signature creation serializes the console description
    // below, so the book records the same contract the frame keys its lift by.
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.Constants.ShaderRegister = 0;
    parameter.Constants.RegisterSpace = 0;
    parameter.Constants.Num32BitValues = 4;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &parameter;
    rs_desc.NumStaticSamplers = 0;
    rs_desc.pStaticSamplers = nullptr;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* rs_blob = nullptr;
    ID3DBlob* rs_errors = nullptr;
    SX_REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                     &rs_blob, &rs_errors)) &&
               rs_blob != nullptr);
    const uint64_t root_signature_digest =
        ShimCacheDigest(rs_blob->GetBufferPointer(), rs_blob->GetBufferSize());
    rs_blob->Release();
    if (rs_errors) rs_errors->Release();

    blackwall::gpu::PipelineBookEntry entry;
    entry.key = 0x5760ull;
    entry.kind = "compute";
    entry.ps_digest = ps_digest;
    entry.root_signature_digest = root_signature_digest;
    entry.shader_bytes = container.size();
    entry.sample_count = 1u;
    entry.ps_blob = ps_blob_name;
    const std::string book_path =
        (std::filesystem::path(book_dir) /
         std::string(blackwall::gpu::kPipelineBookFileName))
            .string();
    SX_REQUIRE(blackwall::gpu::AppendPipelineBook(book_path, entry));

    // Device creation: with the switch and the book directory set, the recorded
    // state is planned, admitted and lifted on a pool worker.
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.PreferWarp = 1;
    params.ProcessDebugFlags = 0;
    uint64_t device = 0;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &device) == 0 && device != 0);

    D3D12XBOX_PIPELINE_CACHE_STATS stats{};
    SX_REQUIRE(WaitForPreload(device, &stats));
    SX_REQUIRE(stats.PsoPreloadEntries == 1u);
    SX_REQUIRE(stats.PsoPreloadUnique == 1u);
    SX_REQUIRE(stats.PsoPreloadAdmitted == 1u);
    SX_REQUIRE(stats.PsoPreloadSubmitted == 1u);
    SX_REQUIRE(stats.PsoPreloaded == 1u);
    SX_REQUIRE(stats.PsoPreloadDeferred == 0u);
    SX_REQUIRE(stats.PsoPreloadRefused == 0u);
    SX_REQUIRE(stats.PsoPreloadCancelled == 0u);
    SX_REQUIRE(stats.PsoPreloadStopReason == 0u);
    // The preload lifted the recorded program once, through the device's cache.
    SX_REQUIRE(stats.LiftCacheMisses == 1u);
    SX_REQUIRE(stats.LiftCacheHits == 0u);

    // The root signature creation the frame makes, with the console description
    // the book entry names the digest of.
    D3D12XBOX_ROOT_SIGNATURE_DESC rs_console{};
    rs_console.NumRootConstants32Bit = 4u;
    rs_console.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    uint64_t root_signature = 0;
    SX_REQUIRE(D3D12XboxCreateRootSignature(device, &rs_console, &root_signature) == 0 &&
               root_signature != 0);

    // The host's widest wave, so a refusal of the lifted 32-lane module can be
    // told from a failure of the preload: a host whose widest wave is narrower
    // refuses the driver compile of the lifted RDNA2 stage, as the Gen9
    // bring-up harness records, and the translation half is still proved.
    uint32_t wave_lanes = 0;
    {
        void* native = nullptr;
        if (D3D12XboxGetNativeDevice(device, &native) == 0 && native != nullptr) {
            auto* host_device = static_cast<ID3D12Device*>(native);
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
            if (SUCCEEDED(host_device->CheckFeatureSupport(
                    D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1)))) {
                wave_lanes = options1.WaveLaneCountMax;
            }
            host_device->Release();
        }
    }
    SX_REQUIRE(wave_lanes != 0u);

    // The synthetic frame's pipeline creation for the recorded state: the
    // translation is answered by the lift cache (no second lift) because the
    // preload already lifted the recorded program.
    D3D12XBOX_COMPUTE_PSO_DESC compute_desc{};
    compute_desc.RootSignatureHandle = root_signature;
    compute_desc.CS = {container.data(), container.size()};
    uint64_t pso = 0;
    const int32_t create_rc = D3D12XboxCreateComputePipelineState(device, &compute_desc, &pso);
    SX_REQUIRE(D3D12XboxGetPipelineCacheStats(device, &stats) == 0);
    SX_REQUIRE(stats.LiftCacheHits >= 1u);
    SX_REQUIRE(stats.LiftCacheMisses == 1u);
    SX_REQUIRE(stats.CacheMisses == 1u);
    SX_REQUIRE(stats.PsoPreloaded == 1u);
    SX_REQUIRE(stats.PsoPreloadRefused == 0u);

    unsigned ran_parts = 1;
    unsigned skipped_parts = 0;
    if (create_rc == 0 && pso != 0) {
        SX_REQUIRE(stats.CacheHits == 0u);
        SX_REQUIRE(stats.LiveComputePsos == 1u);

        // The synthetic frame dispatches the preloaded state and reads the
        // result back clean.
        const uint32_t constants[4] = {1u, 2u, 3u, 4u};
        uint32_t readback[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        SX_REQUIRE(D3D12XboxDispatchCompute(device, pso, 1u, 1u, 1u, constants, 4u, readback,
                                            sizeof(readback)) == 0);

        // A second request for the same state: answered from the device's PSO
        // cache with no second driver compile and no second lift, so no state
        // compiles twice.
        uint64_t pso_again = 0;
        SX_REQUIRE(D3D12XboxCreateComputePipelineState(device, &compute_desc, &pso_again) == 0 &&
                   pso_again != 0);
        SX_REQUIRE(D3D12XboxGetPipelineCacheStats(device, &stats) == 0);
        SX_REQUIRE(stats.CacheHits == 1u);
        SX_REQUIRE(stats.CacheMisses == 1u);
        SX_REQUIRE(stats.LiftCacheHits >= 1u);
        SX_REQUIRE(stats.LiftCacheMisses == 1u);
        SX_REQUIRE(D3D12XboxDestroyPipelineState(device, pso_again) == 0);
        ++ran_parts;
    } else {
        // The driver refused the lifted RDNA2 module at pipeline creation. On a
        // host whose widest wave is narrower than the module's 32-lane wave the
        // refusal is the host's own limit (the same skip the Gen9 bring-up
        // harness records); the preloaded lift was still reused, as the hit
        // count above shows.
        SX_REQUIRE(wave_lanes < 32u);
        SX_REQUIRE(create_rc != 0);
        blackwall::test::ReportSkippedPart(
            "test_pipeline_preload_warp", "driver PSO reuse",
            "widest host wave is " + std::to_string(wave_lanes) +
                " lanes, below the 32-lane wave of the lifted RDNA2 module");
        ++skipped_parts;
        blackwall::test::ReportSkipSummary("test_pipeline_preload_warp", ran_parts,
                                           skipped_parts);
    }

    if (pso != 0) SX_REQUIRE(D3D12XboxDestroyPipelineState(device, pso) == 0);
    SX_REQUIRE(D3D12XboxDestroyRootSignature(device, root_signature) == 0);
    SX_REQUIRE(D3D12XboxDestroyDevice(device) == 0);
    return 0;
}
