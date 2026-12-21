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
//   6. A second synthetic device fills its own lift cache (issue #576 fix round 1
//      B3): its own preload counters and its own lift cache miss are reported,
//      and the first device's counters do not move.
//   7. The real-title COM proxy device preloads the same book entry and the COM
//      compute PSO path answers from the proxy's own lift cache with no second
//      lift (issue #576 fix round 1 B2), because both surfaces key the lift by
//      the same contract digest.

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

// Calls one slot of a COM device proxy's vtable (the guest/real-title path).
template <typename... Args>
intptr_t CallProxy(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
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
        // Plan refusals (a book record with no blob, a shader lift record) count
        // in PsoPreloadRefused too, so the wait watches the submitted lifts
        // themselves: every admitted and submitted state is preloaded once the
        // workers finish. A deferred or cancelled plan ends the wait as well.
        const bool submitted_done =
            stats.PsoPreloadSubmitted > 0u && stats.PsoPreloaded >= stats.PsoPreloadSubmitted;
        if (submitted_done || stats.PsoPreloadDeferred > 0u || stats.PsoPreloadCancelled > 0u) {
            *out = stats;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

// Waits, bounded, for the COM device proxy's device-creation preload to lift
// the recorded module into the proxy's own lift cache.
bool WaitForProxyPreload(void* device, uint64_t* out_hits, uint64_t* out_misses) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        uint64_t hits = 0;
        uint64_t misses = 0;
        if (BlackwallGetProxyLiftCacheStats(device, &hits, &misses) != 0) return false;
        if (misses >= 1u) {
            *out_hits = hits;
            *out_misses = misses;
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
    // run's book recording leaves it. Issue #746: a compute entry carries its
    // one translated shader blob in the compute slot (cs_blob).
    const std::vector<uint8_t> container = BuildFspxContainer(MakeRdna2ComputeProgram());
    const uint64_t cs_digest =
        blackwall::HashShaderBytes(container.data(), container.size());
    const std::string cs_blob_name =
        blackwall::gpu::PipelineBookShaderBlobName(cs_digest);
    SX_REQUIRE(WriteBlob((std::filesystem::path(book_dir) / cs_blob_name).string(), container));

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
    // The one contract digest both root signature surfaces (handle and COM
    // proxy) and the book record use: HashShaderBytes over the serialized bytes.
    std::vector<uint8_t> rs_blob_bytes(
        static_cast<const uint8_t*>(rs_blob->GetBufferPointer()),
        static_cast<const uint8_t*>(rs_blob->GetBufferPointer()) + rs_blob->GetBufferSize());
    const uint64_t root_signature_digest =
        blackwall::HashShaderBytes(rs_blob_bytes.data(), rs_blob_bytes.size());
    rs_blob->Release();
    if (rs_errors) rs_errors->Release();

    blackwall::gpu::PipelineBookEntry entry;
    entry.key = 0x5760ull;
    entry.kind = "compute";
    entry.cs_digest = cs_digest;
    entry.root_signature_digest = root_signature_digest;
    entry.shader_bytes = container.size();
    entry.sample_count = 1u;
    entry.cs_blob = cs_blob_name;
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

    // Issue #576 fix round 1 (B3): a second synthetic device fills its own lift
    // cache. Its own counters report the preload, its own lift cache shows the
    // one lift miss, and the first device's counters do not move. Issue #746: a
    // state the first device built through the handle API was also recorded in
    // the book (kind "compute", one shader blob), so a book that holds that
    // record too preloads two states of the same program: the first lifts and
    // the second is answered from this device's own lift cache.
    const uint32_t recorded_states = pso != 0 ? 2u : 1u;
    {
        D3D12XBOX_PIPELINE_CACHE_STATS stats2{};
        uint64_t device2 = 0;
        SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &device2) == 0 && device2 != 0);
        SX_REQUIRE(WaitForPreload(device2, &stats2));
        // The book also carries the shader lifts the first device recorded into
        // it (kind "shader", no blob, refused by the plan); the recorded states
        // are still admitted, submitted and lifted into this device's own cache.
        SX_REQUIRE(stats2.PsoPreloadEntries >= recorded_states);
        SX_REQUIRE(stats2.PsoPreloadAdmitted == recorded_states);
        SX_REQUIRE(stats2.PsoPreloadSubmitted == recorded_states);
        SX_REQUIRE(stats2.PsoPreloaded == recorded_states);
        SX_REQUIRE(stats2.PsoPreloadDeferred == 0u);
        SX_REQUIRE(stats2.LiftCacheMisses == 1u);
        SX_REQUIRE(stats2.LiftCacheHits == recorded_states - 1u);
        SX_REQUIRE(stats2.CacheMisses == 0u);
        D3D12XBOX_PIPELINE_CACHE_STATS first_again{};
        SX_REQUIRE(D3D12XboxGetPipelineCacheStats(device, &first_again) == 0);
        SX_REQUIRE(first_again.PsoPreloaded == 1u);
        SX_REQUIRE(first_again.LiftCacheMisses == 1u);
        SX_REQUIRE(D3D12XboxDestroyDevice(device2) == 0);
    }

    if (pso != 0) SX_REQUIRE(D3D12XboxDestroyPipelineState(device, pso) == 0);
    SX_REQUIRE(D3D12XboxDestroyRootSignature(device, root_signature) == 0);
    SX_REQUIRE(D3D12XboxDestroyDevice(device) == 0);

    // Issue #576 fix round 1 (B2): the real-title COM proxy device preloads the
    // recorded book entry into the proxy's own lift cache under the same
    // contract digest the COM PSO paths use, so the COM compute PSO creation
    // answers from that cache and lifts nothing a second time.
    {
        SX_REQUIRE(_putenv_s("BLACKWALL_REAL_TITLE", "1") == 0);
        D3D12XBOX_CREATE_DEVICE_PARAMETERS com_params{};
        com_params.Version = 0x20001u;
        com_params.PreferWarp = 1;
        const IID device_iid = __uuidof(ID3D12Device);
        void* proxy = nullptr;
        SX_REQUIRE(D3D12XboxCreateDevice(nullptr, &com_params, &device_iid, &proxy) >= 0 &&
                   proxy != nullptr);
        uint64_t proxy_hits = 0;
        uint64_t proxy_misses = 0;
        SX_REQUIRE(WaitForProxyPreload(proxy, &proxy_hits, &proxy_misses));
        SX_REQUIRE(proxy_misses == 1u);
        SX_REQUIRE(proxy_hits == recorded_states - 1u);
        // The COM CreateRootSignature over the very blob the book recorded the
        // digest of: ProxyCreateRootSignature keys it with HashShaderBytes.
        void* rs_proxy = nullptr;
        SX_REQUIRE(CallProxy(proxy, 16, uintptr_t{0}, rs_blob_bytes.data(),
                             rs_blob_bytes.size(), static_cast<void*>(nullptr),
                             &rs_proxy) == 0 &&
                   rs_proxy != nullptr);
        D3D12_COMPUTE_PIPELINE_STATE_DESC com_compute{};
        com_compute.pRootSignature = static_cast<ID3D12RootSignature*>(rs_proxy);
        com_compute.CS = {container.data(), container.size()};
        void* pso_proxy = nullptr;
        // The build may be refused by a narrow-wave host like the handle path
        // above; the lift is answered from the cache before any driver compile,
        // which is what this phase asserts.
        (void)CallProxy(proxy, 11, &com_compute, static_cast<void*>(nullptr), &pso_proxy);
        SX_REQUIRE(BlackwallGetProxyLiftCacheStats(proxy, &proxy_hits, &proxy_misses) == 0);
        SX_REQUIRE(proxy_hits >= 1u);
        SX_REQUIRE(proxy_misses == 1u);
        if (pso_proxy != nullptr) CallProxy(pso_proxy, 2);
        CallProxy(rs_proxy, 2);
        CallProxy(proxy, 2);
        SX_REQUIRE(_putenv_s("BLACKWALL_REAL_TITLE", "0") == 0);
    }
    return 0;
}
