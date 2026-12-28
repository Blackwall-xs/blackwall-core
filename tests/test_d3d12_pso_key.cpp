// Issue #1198 - the handle-path graphics state key over the complete
// fixed-function state.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Device-free checks of the key helpers plus, on a host with a D3D12 device, a
// live check that two states with the same shaders and a different blend or
// cull answer distinct keys and distinct host states, that an identical state
// still hits the in-memory cache, and that the blob store round-trips the new
// key.

#include "sx_check.h"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/shader_ir.h"

namespace {

using blackwall::gpu::HandleGraphicsFixedFunctionDigest;
using blackwall::gpu::HandleGraphicsFixedFunctionKey;
using blackwall::gpu::HandleGraphicsPsoKey;

void TheFixedFunctionDigestCoversEveryField() {
    const HandleGraphicsFixedFunctionKey base{};
    const uint64_t digest = HandleGraphicsFixedFunctionDigest(base);
    SX_CHECK(digest != 0);
    SX_CHECK_EQ(HandleGraphicsFixedFunctionDigest(HandleGraphicsFixedFunctionKey{}), digest);

    HandleGraphicsFixedFunctionKey key = base;
    key.primitive_topology_type = 2u;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    key = base;
    key.sample_mask = 0x0F0F0F0Fu;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    key = base;
    key.render_target_count = 2u;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    key = base;
    key.rtv_formats[0] = 10u;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    key = base;
    key.dsv_format = 40u;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    key = base;
    key.sample_count = 4u;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    // A different blend state, rasterizer state or depth-stencil state changes
    // the digest, which is what stops the two states sharing one host PSO.
    key = base;
    key.blend_state_hash = 0x1111111111111111ull;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    key = base;
    key.rasterizer_state_hash = 0x2222222222222222ull;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    key = base;
    key.depth_stencil_state_hash = 0x3333333333333333ull;
    SX_CHECK(HandleGraphicsFixedFunctionDigest(key) != digest);

    // A render-target format slot past the count is not part of the state.
    key = base;
    key.rtv_formats[1] = 99u;
    SX_CHECK_EQ(HandleGraphicsFixedFunctionDigest(key), digest);
}

void TheStateKeyMixesShadersRootSignatureAndFixedFunction() {
    const uint64_t vs = 0xA110000000000001ull;
    const uint64_t ps = 0xB220000000000002ull;
    const uint64_t root = 0x0000000000001234ull;
    const uint64_t fixed_a = HandleGraphicsFixedFunctionDigest(HandleGraphicsFixedFunctionKey{});
    HandleGraphicsFixedFunctionKey changed{};
    changed.rasterizer_state_hash = 0x2222222222222222ull;
    const uint64_t fixed_b = HandleGraphicsFixedFunctionDigest(changed);

    const uint64_t key = HandleGraphicsPsoKey(vs, ps, 28u, 1u, root, fixed_a);
    SX_CHECK(key != 0);
    SX_CHECK_EQ(HandleGraphicsPsoKey(vs, ps, 28u, 1u, root, fixed_a), key);
    SX_CHECK(HandleGraphicsPsoKey(vs + 1u, ps, 28u, 1u, root, fixed_a) != key);
    SX_CHECK(HandleGraphicsPsoKey(vs, ps + 1u, 28u, 1u, root, fixed_a) != key);
    SX_CHECK(HandleGraphicsPsoKey(vs, ps, 10u, 1u, root, fixed_a) != key);
    SX_CHECK(HandleGraphicsPsoKey(vs, ps, 28u, 4u, root, fixed_a) != key);
    SX_CHECK(HandleGraphicsPsoKey(vs, ps, 28u, 1u, root + 1u, fixed_a) != key);
    SX_CHECK(HandleGraphicsPsoKey(vs, ps, 28u, 1u, root, fixed_b) != key);
}

#if defined(_WIN32)
class TempDirectory {
public:
    explicit TempDirectory(const char* name) {
        static int counter = 0;
        std::filesystem::path base(BLACKWALL_BINARY_DIR);
        dir_ = base / (std::string(name) + "-" + std::to_string(counter++));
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

private:
    std::filesystem::path dir_;
};

bool CreateLiveDevice(uint64_t* out_handle) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = 1;
    return D3D12XboxCreateSyntheticDevice(&params, out_handle) == 0 && *out_handle != 0;
}

bool CreateConsoleRootSignature(uint64_t device, uint64_t* out_root) {
    D3D12XBOX_ROOT_SIGNATURE_DESC root{};
    return D3D12XboxCreateRootSignature(device, &root, out_root) == 0 && *out_root != 0;
}

const char* const kVertexSource = R"(
struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
VSOut main(uint vid : SV_VertexID) {
    float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
    float4 c[3] = { float4(0.8, 0.4, 1.0, 1.0), float4(0.4, 0.2, 0.9, 1.0),
                    float4(0.2, 0.8, 0.9, 1.0) };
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

size_t CountBlobFiles(const std::string& directory) {
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (ec) break;
        if (!entry.is_regular_file()) continue;
        if (entry.path().filename().string().rfind("psoblob-", 0) == 0) ++count;
    }
    return count;
}

void TheHandlePathKeysTheFixedFunctionState() {
    TempDirectory temp("bw-i1198-pso-key");
    std::vector<uint8_t> vs_dxbc;
    std::vector<uint8_t> ps_dxbc;
    SX_CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", vs_dxbc).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", ps_dxbc).ok());

    uint64_t state_a_key = 0;
    uint64_t state_c_key = 0;
    uint64_t state_d_key = 0;

    {
        uint64_t device = 0;
        SX_CHECK(CreateLiveDevice(&device));
        SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device, temp.path().c_str()), 0);
        uint64_t root = 0;
        SX_CHECK(CreateConsoleRootSignature(device, &root));

        D3D12XBOX_GRAPHICS_PSO_DESC desc{};
        desc.RootSignatureHandle = root;
        desc.VS = {vs_dxbc.data(), vs_dxbc.size()};
        desc.PS = {ps_dxbc.data(), ps_dxbc.size()};
        desc.RtvFormat = 28u;

        uint64_t state_a = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &desc, &state_a), 0);
        SX_CHECK(state_a != 0);

        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        SX_CHECK_EQ(stats.CacheMisses, uint64_t{1});
        SX_CHECK_EQ(stats.CacheHits, uint64_t{0});
        SX_CHECK_EQ(stats.PsoBlobStores, uint64_t{1});

        D3D12XBOX_PIPELINE_STATE_KEYS keys_a{};
        SX_CHECK_EQ(BlackwallGetPipelineStateKeys(device, state_a, &keys_a), 0);
        SX_CHECK(keys_a.StateKey != 0);
        SX_CHECK(keys_a.FixedFunctionKey != 0);
        SX_CHECK(keys_a.LegacyKey != 0);
        state_a_key = keys_a.StateKey;
        // The blob store is keyed by the new state key, so the first device
        // leaves exactly one blob for this state.
        SX_CHECK_EQ(CountBlobFiles(temp.path()), size_t{1});

        // An identical state still hits the in-memory cache once.
        uint64_t state_b = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &desc, &state_b), 0);
        SX_CHECK(state_b != 0);
        SX_CHECK(state_b != state_a);
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        SX_CHECK_EQ(stats.CacheHits, uint64_t{1});
        SX_CHECK_EQ(stats.CacheMisses, uint64_t{1});
        D3D12XBOX_PIPELINE_STATE_KEYS keys_b{};
        SX_CHECK_EQ(BlackwallGetPipelineStateKeys(device, state_b, &keys_b), 0);
        SX_CHECK_EQ(keys_b.StateKey, keys_a.StateKey);
        SX_CHECK_EQ(keys_b.FixedFunctionKey, keys_a.FixedFunctionKey);
        SX_CHECK_EQ(keys_b.LegacyKey, keys_a.LegacyKey);
        SX_CHECK_EQ(CountBlobFiles(temp.path()), size_t{1});

        // Same shaders, different blend: a distinct key and a distinct host
        // state, so the cache misses and a second blob is written.
        D3D12XBOX_GRAPHICS_PSO_DESC blend_desc = desc;
        blend_desc.FixedFunction.BlendEnable = 1u;
        uint64_t state_c = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &blend_desc, &state_c), 0);
        SX_CHECK(state_c != 0);
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        SX_CHECK_EQ(stats.CacheHits, uint64_t{1});
        SX_CHECK_EQ(stats.CacheMisses, uint64_t{2});
        SX_CHECK_EQ(stats.PsoBlobStores, uint64_t{2});
        D3D12XBOX_PIPELINE_STATE_KEYS keys_c{};
        SX_CHECK_EQ(BlackwallGetPipelineStateKeys(device, state_c, &keys_c), 0);
        SX_CHECK(keys_c.StateKey != keys_a.StateKey);
        SX_CHECK(keys_c.FixedFunctionKey != keys_a.FixedFunctionKey);
        // The legacy key folds neither blend nor cull, so it is the same for
        // both states; the diagnostic field shows what was repaired.
        SX_CHECK_EQ(keys_c.LegacyKey, keys_a.LegacyKey);
        state_c_key = keys_c.StateKey;
        SX_CHECK_EQ(CountBlobFiles(temp.path()), size_t{2});

        // Same shaders, different cull: another distinct key and host state.
        D3D12XBOX_GRAPHICS_PSO_DESC cull_desc = desc;
        cull_desc.FixedFunction.CullMode = 3u;  // D3D12_CULL_MODE_BACK
        uint64_t state_d = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &cull_desc, &state_d), 0);
        SX_CHECK(state_d != 0);
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        SX_CHECK_EQ(stats.CacheHits, uint64_t{1});
        SX_CHECK_EQ(stats.CacheMisses, uint64_t{3});
        D3D12XBOX_PIPELINE_STATE_KEYS keys_d{};
        SX_CHECK_EQ(BlackwallGetPipelineStateKeys(device, state_d, &keys_d), 0);
        SX_CHECK(keys_d.StateKey != keys_a.StateKey);
        SX_CHECK(keys_d.StateKey != keys_c.StateKey);
        SX_CHECK(keys_d.FixedFunctionKey != keys_a.FixedFunctionKey);
        SX_CHECK(keys_d.FixedFunctionKey != keys_c.FixedFunctionKey);
        state_d_key = keys_d.StateKey;

        // The blend state is still a cache hit when asked for again.
        uint64_t state_c_again = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &blend_desc, &state_c_again), 0);
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        SX_CHECK_EQ(stats.CacheHits, uint64_t{2});
        SX_CHECK_EQ(stats.CacheMisses, uint64_t{3});
        D3D12XBOX_PIPELINE_STATE_KEYS keys_c_again{};
        SX_CHECK_EQ(BlackwallGetPipelineStateKeys(device, state_c_again, &keys_c_again), 0);
        SX_CHECK_EQ(keys_c_again.StateKey, keys_c.StateKey);

        SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    }

    // A second device answers the same state from the blob the first one wrote:
    // the new key is stable across devices because it folds the root signature
    // digest and not the session's signature handle.
    {
        uint64_t device = 0;
        SX_CHECK(CreateLiveDevice(&device));
        SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device, temp.path().c_str()), 0);
        uint64_t root = 0;
        SX_CHECK(CreateConsoleRootSignature(device, &root));

        D3D12XBOX_GRAPHICS_PSO_DESC desc{};
        desc.RootSignatureHandle = root;
        desc.VS = {vs_dxbc.data(), vs_dxbc.size()};
        desc.PS = {ps_dxbc.data(), ps_dxbc.size()};
        desc.RtvFormat = 28u;
        uint64_t state = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &desc, &state), 0);
        SX_CHECK(state != 0);
        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        SX_CHECK(stats.PsoBlobLoads >= uint64_t{1});
        SX_CHECK_EQ(stats.PsoBlobStores, uint64_t{0});

        D3D12XBOX_PIPELINE_STATE_KEYS keys{};
        SX_CHECK_EQ(BlackwallGetPipelineStateKeys(device, state, &keys), 0);
        SX_CHECK_EQ(keys.StateKey, state_a_key);
        SX_CHECK(keys.StateKey != state_c_key);
        SX_CHECK(keys.StateKey != state_d_key);

        SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    }
}
#endif

}  // namespace

int main() {
    TheFixedFunctionDigestCoversEveryField();
    TheStateKeyMixesShadersRootSignatureAndFixedFunction();
#if defined(_WIN32)
    TheHandlePathKeysTheFixedFunctionState();
#endif
    std::cout << "test_d3d12_pso_key: all checks passed\n";
    return 0;
}
