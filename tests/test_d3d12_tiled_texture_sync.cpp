// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage D2 of docs/AAA_READINESS.md: placed and committed texture
// coherence, the detiling of the console's texture memory into the host's
// textures, the retiling of a host texture back into that memory, and the tile
// mappings of a reserved (sparsely backed) resource.
//
// The first part needs no device. A dirty byte range of a texture's memory is
// resolved to the subresources it touches and, inside each, to a box of rows and
// of 4 KB blocks, so a write to the end of a slice is not re-uploaded as the
// whole slice. The console layout is detiled into rows and retiled back, which
// is the arithmetic both directions of the copy are built on. A tile region is
// resolved against a resource's own tiling, so a region naming a tile the
// resource does not have is refused instead of becoming a mapping of somebody
// else's tiles.
//
// The second part is live on a WARP device through the guest COM path a title
// uses. A 4 KB-swizzled texture is filled in the console's layout, the CPU's
// writes are detiled into the host texture before a submission, a compute
// dispatch samples it and its output is read back and checked texel by texel,
// and the host texture is then read back into the console's layout and checked
// again. A second dispatch writes the texture as a UAV and the same readback
// carries those bytes back, which is the direction the host's page watch cannot
// report. A run with the detile switched off proves the copy is what puts the
// console's bytes in front of the shader. A reserved resource is created, its
// tiles mapped from a tile pool, an out-of-range mapping and a tile copy from a
// buffer that is too small are refused, and what the debug layer stored is
// drained from ID3D12InfoQueue and asserted empty.
//
// The dispatched programs are SM 5.1 DXBC (compiled here with D3DCompile), so
// dxil.dll has nothing to check for them. The DXIL half of the criterion is the
// lifter's compute module, validated with dxil.dll in `TestDxilStage` below and,
// at length, in test_shader_pipeline.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <d3d12.h>

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/xg_layout.h"
#include "blackwall/gpu/xg_xs_abi.h"
#include "sx_check.h"

namespace xg = blackwall::gpu::xg;

namespace {

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_d3d12_tiled_texture_sync] FAILED: " #cond        \
                      << " at line " << __LINE__ << "\n";                      \
            return 1;                                                          \
        }                                                                      \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                             \
    do {                                                                              \
        const auto _a = (a);                                                          \
        const auto _b = (b);                                                          \
        if (!(_a == _b)) {                                                            \
            std::cerr << "[test_d3d12_tiled_texture_sync] FAILED: " #a " == " #b       \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__       \
                      << "\n";                                                        \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

constexpr uint32_t kRgba8 = 28;

XG_TEXTURE2D_DESC Desc(uint32_t w, uint32_t h, uint32_t mips, uint32_t array = 1) {
    XG_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = mips;
    d.ArraySize = array;
    d.Format = kRgba8;
    d.SampleDesc.Count = 1;
    d.BindFlags = 0x8;
    d.SwizzleMode = XG_SWIZZLE_MODE_4KB_S;
    return d;
}

// One texel of the pattern the live half writes into the console's memory.
uint32_t PatternA(uint32_t x, uint32_t y) {
    return (y & 0xFFu) | ((x & 0xFFu) << 8) | (0x11u << 16) | (0xFFu << 24);
}
uint32_t PatternB(uint32_t x, uint32_t y) {
    return ((x + 0x40u) & 0xFFu) | (((y + 0x20u) & 0xFFu) << 8) | (0x22u << 16) | (0xFFu << 24);
}
uint32_t PatternD(uint32_t x, uint32_t y) {
    return ((y + 0x03u) & 0xFFu) | (((x + 0x05u) & 0xFFu) << 8) | (0x33u << 16) | (0xFFu << 24);
}

// ---------------------------------------------------------------------------
// The console layout: detiling to rows and retiling back
// ---------------------------------------------------------------------------
int TestDetileAndRetile() {
    auto layout = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(Desc(64, 64, 1), layout.get());
    SX_CHECK(xg::IsAddressable(*layout));
    SX_CHECK_EQ(layout->SizeBytes, uint64_t{64 * 64 * 4});
    const uint32_t width = 64;
    const uint32_t height = 64;
    const uint32_t pitch = width * 4;

    // The image the title would hand to the console: one texel per entry, in
    // the order a linear read sees them.
    std::vector<uint8_t> linear(static_cast<size_t>(pitch) * height);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t v = PatternA(x, y);
            std::memcpy(linear.data() + static_cast<size_t>(y) * pitch + x * 4, &v, 4);
        }
    }

    // Retiling puts the linear image into the console's layout, which is not the
    // linear one: a swizzled block stores 32x32 texels of its own.
    std::vector<uint8_t> console(static_cast<size_t>(layout->SizeBytes), 0);
    SX_CHECK(xg::CopyRowsIntoSubresource(*layout, console.data(), 0, 0, 0, height, linear.data(),
                                         pitch));
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint64_t offset = 0;
            SX_CHECK(xg::TexelElementOffset(*layout, 0, 0, x, y, &offset));
            uint32_t stored = 0;
            std::memcpy(&stored, console.data() + offset, 4);
            SX_CHECK_EQ(stored, PatternA(x, y));
        }
    }
    // The console's memory is not the linear image: the addressing is what makes
    // the copy below a detile rather than a memcpy.
    bool differs = false;
    for (uint32_t i = 0; i < 64 && !differs; ++i) {
        uint64_t offset = 0;
        if (!xg::TexelElementOffset(*layout, 0, 0, i, 0, &offset)) return 1;
        differs = offset != static_cast<uint64_t>(i) * 4;
    }
    SX_CHECK(differs);

    // Detiling reads it back as the rows the host texture takes.
    std::vector<uint8_t> round_trip(linear.size(), 0);
    SX_CHECK(xg::CopyRowsFromSubresource(*layout, console.data(), 0, 0, 0, height,
                                         round_trip.data(), pitch));
    SX_CHECK(round_trip == linear);

    // A box of rows copies exactly those rows and leaves the rest alone, which is
    // what makes a write to the end of a slice a partial upload.
    std::vector<uint8_t> partial(static_cast<size_t>(layout->SizeBytes), 0);
    SX_CHECK(xg::CopyRowsIntoSubresource(*layout, partial.data(), 0, 0, 16, 16,
                                         linear.data(), pitch));
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint64_t offset = 0;
            SX_CHECK(xg::TexelElementOffset(*layout, 0, 0, x, y, &offset));
            uint32_t stored = 0;
            std::memcpy(&stored, partial.data() + offset, 4);
            const uint32_t expected = (y >= 16 && y < 32) ? PatternA(x, y) : 0u;
            SX_CHECK_EQ(stored, expected);
        }
    }

    // A box that starts past the end of the subresource names no row of it.
    SX_CHECK(!xg::CopyRowsIntoSubresource(*layout, partial.data(), 0, 0, height, 4, linear.data(),
                                          pitch));
    // A box with no rows copies nothing and is not an error.
    SX_CHECK(xg::CopyRowsIntoSubresource(*layout, partial.data(), 0, 0, 0, 0, linear.data(), pitch));
    SX_CHECK(xg::BlockBytes() == 4096ull);
    return 0;
}

// ---------------------------------------------------------------------------
// The dirty byte range: subresources, rows and 4 KB blocks
// ---------------------------------------------------------------------------
int TestDirtySubresources() {
    std::vector<xg::DirtySubresource> dirty;

    // 32x64 RGBA8 is two 4 KB blocks, one per 32 rows, so a range that names one
    // block resolves to exactly half the rows. A whole-subresource upload here
    // would be the write this stage is about avoiding.
    auto narrow = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(Desc(32, 64, 1), narrow.get());
    SX_CHECK_EQ(narrow->SizeBytes, uint64_t{8192});
    SX_CHECK(xg::DirtySubresources(*narrow, 1, 1, 4096, 4096, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{1});
    SX_CHECK_EQ(dirty[0].mip, 0u);
    SX_CHECK_EQ(dirty[0].slice, 0u);
    SX_CHECK_EQ(dirty[0].first_row, 32u);
    SX_CHECK_EQ(dirty[0].row_count, 32u);
    SX_CHECK_EQ(dirty[0].first_tile, 1ull);
    SX_CHECK_EQ(dirty[0].tile_count, 1ull);

    SX_CHECK(xg::DirtySubresources(*narrow, 1, 1, 0, 4096, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{1});
    SX_CHECK_EQ(dirty[0].first_row, 0u);
    SX_CHECK_EQ(dirty[0].row_count, 32u);
    SX_CHECK_EQ(dirty[0].first_tile, 0ull);

    // The whole texture is one box of both blocks.
    SX_CHECK(xg::DirtySubresources(*narrow, 1, 1, 0, 8192, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{1});
    SX_CHECK_EQ(dirty[0].first_row, 0u);
    SX_CHECK_EQ(dirty[0].row_count, 64u);
    SX_CHECK_EQ(dirty[0].tile_count, 2ull);

    // A range that names no byte of the layout is not an error and answers
    // nothing; one that runs past the end is clamped to it.
    SX_CHECK(xg::DirtySubresources(*narrow, 1, 1, 8192, 4096, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{0});
    SX_CHECK(xg::DirtySubresources(*narrow, 1, 1, 0, 0, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{0});
    SX_CHECK(xg::DirtySubresources(*narrow, 1, 1, 4096, 1ull << 32, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{1});
    SX_CHECK_EQ(dirty[0].first_row, 32u);

    // A write to one mip names only that mip. The console's layout puts the
    // smallest mip first, so a 64x64 with two mips is 4 KiB for mip 1 at offset
    // zero and 16 KiB for mip 0 after it.
    auto mips = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(Desc(64, 64, 2), mips.get());
    SX_CHECK_EQ(mips->SizeBytes, uint64_t{20480});
    SX_CHECK(xg::DirtySubresources(*mips, 2, 1, 0, 4096, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{1});
    SX_CHECK_EQ(dirty[0].mip, 1u);
    SX_CHECK_EQ(dirty[0].slice, 0u);
    SX_CHECK_EQ(dirty[0].tile_count, 1ull);
    SX_CHECK(xg::DirtySubresources(*mips, 2, 1, 16384, 4096, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{1});
    SX_CHECK_EQ(dirty[0].mip, 0u);
    SX_CHECK_EQ(dirty[0].slice, 0u);

    // And a write into the second slice names only that slice.
    auto slices = std::make_unique<XG_RESOURCE_LAYOUT>();
    xg::ComputeTexture2DLayout(Desc(32, 32, 1, 2), slices.get());
    SX_CHECK_EQ(slices->SizeBytes, uint64_t{8192});
    SX_CHECK(xg::DirtySubresources(*slices, 1, 2, 4096, 4096, dirty));
    SX_CHECK_EQ(dirty.size(), size_t{1});
    SX_CHECK_EQ(dirty[0].slice, 1u);
    SX_CHECK_EQ(dirty[0].mip, 0u);

    // The console's own tile count for a subresource is the 4 KB blocks it holds.
    std::vector<uint32_t> tiles;
    SX_CHECK(xg::SubresourceTiles(*mips, 2, 1, tiles));
    SX_CHECK_EQ(tiles.size(), size_t{2});
    SX_CHECK_EQ(tiles[0], 4u);
    SX_CHECK_EQ(tiles[1], 1u);
    return 0;
}

// ---------------------------------------------------------------------------
// A tile region against the resource's own tiling
// ---------------------------------------------------------------------------
int TestTileRegions() {
    const xg::SubresourceTiling tiling[3] = {
        {2, 2, 4},  // 2x2 tiles
        {1, 1, 1},
        {3, 1, 3},
    };
    xg::TileRegion region;

    // A box of two tiles across the second row of the first subresource.
    xg::TileCoordinate start{};
    start.x = 0;
    start.y = 1;
    start.subresource = 0;
    xg::TileRegionSize size{};
    size.use_box = true;
    size.width = 2;
    size.height = 1;
    size.depth = 1;
    SX_CHECK(xg::ResolveTileRegion(tiling, 3, start, size, &region));
    SX_CHECK_EQ(region.first_tile, 2u);
    SX_CHECK_EQ(region.tile_count, 2u);

    // A run of tiles from a start, which is how a whole resource is backed in one
    // command: the third subresource's tiles start where the first two end.
    start = {};
    start.subresource = 2;
    size = {};
    size.num_tiles = 3;
    SX_CHECK(xg::ResolveTileRegion(tiling, 3, start, size, &region));
    SX_CHECK_EQ(region.first_tile, 5u);
    SX_CHECK_EQ(region.tile_count, 3u);

    // A start past the tiles the subresource is wide, or past its rows, names no
    // tile of it.
    start = {};
    start.x = 2;
    size = {};
    size.num_tiles = 1;
    SX_CHECK(!xg::ResolveTileRegion(tiling, 3, start, size, &region));
    start = {};
    start.y = 2;
    SX_CHECK(!xg::ResolveTileRegion(tiling, 3, start, size, &region));

    // A run that would leave the subresource is refused rather than clamped.
    start = {};
    size.num_tiles = 5;
    SX_CHECK(!xg::ResolveTileRegion(tiling, 3, start, size, &region));

    // A box that runs past the subresource is refused too, and so is a region of
    // a subresource the resource does not have.
    start = {};
    size = {};
    size.use_box = true;
    size.width = 2;
    size.height = 3;
    SX_CHECK(!xg::ResolveTileRegion(tiling, 3, start, size, &region));
    start = {};
    start.subresource = 3;
    SX_CHECK(!xg::ResolveTileRegion(tiling, 3, start, size, &region));

    // An empty region, and a Volume coordinate, are refused.
    start = {};
    size = {};
    size.use_box = false;
    size.num_tiles = 0;
    SX_CHECK(!xg::ResolveTileRegion(tiling, 3, start, size, &region));
    start = {};
    start.z = 1;
    size = {};
    size.num_tiles = 1;
    SX_CHECK(!xg::ResolveTileRegion(tiling, 3, start, size, &region));

    // The last tile of the last subresource is still inside the resource.
    start = {};
    start.subresource = 2;
    start.x = 2;
    size.num_tiles = 1;
    SX_CHECK(xg::ResolveTileRegion(tiling, 3, start, size, &region));
    SX_CHECK_EQ(region.first_tile, 7u);
    return 0;
}

// ---------------------------------------------------------------------------
// The DXIL half of the shader criterion
// ---------------------------------------------------------------------------
// The dispatch the live half runs is DXBC, which the driver compiles itself, so
// dxil.dll never sees it. The lifter's compute module is DXIL, and dxil.dll
// checks every instruction name and opcode in it, so the stage this test is
// about is validated here.
int TestDxilStage() {
    auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
    };
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {8u, 1u, 1u};
    prog.vgprs = 16;
    prog.sgprs = 16;
    push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);  // v_mov_b32 v0, 1.0f
    push_u32(prog.code, (0x17Fu << 23) | (1u << 16));                    // s_endpgm

    std::vector<uint8_t> dxil;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxil).ok());
    blackwall::ShaderModuleInfo info{};
    SX_CHECK(blackwall::InspectShaderContainer(dxil, info).ok());
    SX_CHECK_EQ(info.shader_model_major, 6);
    const blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxil);
    if (!vr.available) {
        std::cout << "[test_d3d12_tiled_texture_sync] dxil.dll not found, compute DXIL stage "
                     "validated by inspection only: "
                  << vr.error << "\n";
        return 0;
    }
    if (!vr.passed) {
        std::cerr << "[test_d3d12_tiled_texture_sync] dxil.dll refused the compute stage: "
                  << vr.error << "\n";
        return 1;
    }
    std::cout << "[test_d3d12_tiled_texture_sync] dxil.dll validated the compute DXIL stage\n";
    return 0;
}

// ---------------------------------------------------------------------------
// The guest COM path a title drives
// ---------------------------------------------------------------------------
template <typename... Args>
intptr_t CallGuest(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kGuestRelease = 2;
constexpr int kGuestResGetDesc = 10;
constexpr int kGuestResGetGpuVa = 11;
constexpr int kGuestDevCreateCommandQueue = 8;
constexpr int kGuestDevCreateCommandAllocator = 9;
constexpr int kGuestDevCreateComputePipelineState = 11;
constexpr int kGuestDevCreateCommandList = 12;
constexpr int kGuestDevCreateDescriptorHeap = 14;
constexpr int kGuestDevGetDescriptorHandleIncrementSize = 15;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestDevCreateShaderResourceView = 18;
constexpr int kGuestDevCreateUnorderedAccessView = 19;
constexpr int kGuestDevCreateCommittedResource = 27;
constexpr int kGuestDevCreateHeap = 28;
constexpr int kGuestDevCreateReservedResource = 30;
constexpr int kGuestDevCreateFence = 36;
constexpr int kGuestQueueUpdateTileMappings = 8;
constexpr int kGuestQueueCopyTileMappings = 9;
constexpr int kQueueExecuteCommandLists = 10;
// The guest device this harness makes is the later SDK's (0x20004), whose queue
// puts Signal two slots past the earlier table's.
constexpr int kQueueSignal = 16;
constexpr int kFenceSetEventOnCompletion = 9;
constexpr int kAllocReset = 8;
constexpr int kListClose = 9;
constexpr int kListReset = 10;
constexpr int kListDispatch = 14;
constexpr int kListCopyTextureRegion = 16;
constexpr int kListCopyTiles = 18;
constexpr int kListSetPipelineState = 25;
constexpr int kListResourceBarrier = 26;
constexpr int kListSetDescriptorHeaps = 32;
constexpr int kListSetComputeRootSignature = 33;
constexpr int kListSetComputeRootDescriptorTable = 35;
constexpr int kListSetComputeRootUav = 45;

// The texture the live half detiles: 32x64 RGBA8 is two 4 KB blocks of the
// console's layout, so a write to one of them is a partial upload.
constexpr uint32_t kTexWidth = 32;
constexpr uint32_t kTexHeight = 64;
constexpr uint32_t kTexPitch = kTexWidth * 4;
constexpr uint32_t kOutBytes = kTexWidth * kTexHeight * 4;
constexpr uint32_t kGroupsX = 4;
constexpr uint32_t kGroupsY = 8;

struct Live {
    uint64_t handle = 0;
    void* guest_device = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* root_sig = nullptr;
    void* pso_sample = nullptr;
    void* pso_write = nullptr;
    void* output = nullptr;
    void* fence = nullptr;
    uint64_t fence_value = 0;
    // The list has been closed once, so it can be reset. A fresh list is still
    // recording and the host refuses a reset of that.
    bool recorded = false;
    XG_RESOURCE_LAYOUT layout{};
};

void* CreateDeviceLocalBuffer(void* guest_device, uint32_t bytes, uint32_t flags,
                              uint32_t state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    void* resource = nullptr;
    if (CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap,
                  uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc, uintptr_t{state},
                  static_cast<void*>(nullptr), static_cast<void*>(nullptr), &resource) != 0) {
        return nullptr;
    }
    return resource;
}

// A buffer the CPU fills and the GPU reads, which is what a tile copy's source
// has to be.
void* CreateUploadBuffer(void* guest_device, uint32_t bytes) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* resource = nullptr;
    if (CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap,
                  uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                  uintptr_t{D3D12_RESOURCE_STATE_GENERIC_READ}, static_cast<void*>(nullptr),
                  static_cast<void*>(nullptr), &resource) != 0) {
        return nullptr;
    }
    return resource;
}

// A 2D texture on a heap the CPU cannot map, created ready for sampling. The
// address the title fills is the console's own layout, which is what the runner
// keeps a write-watched copy of.
void* CreateGuestTexture(void* guest_device, uint32_t width, uint32_t height, uint32_t state,
                         uint64_t* out_va) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* resource = nullptr;
    if (CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap,
                  uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc, uintptr_t{state},
                  static_cast<void*>(nullptr), static_cast<void*>(nullptr), &resource) != 0) {
        return nullptr;
    }
    const auto va = static_cast<uint64_t>(CallGuest(resource, kGuestResGetGpuVa, uintptr_t{0},
                                                    uintptr_t{0}, uintptr_t{0}));
    if (va == 0) {
        CallGuest(resource, kGuestRelease);
        return nullptr;
    }
    if (out_va) *out_va = va;
    return resource;
}

// The texture is a typed view, and a root descriptor cannot carry one, so its
// sample and write views are a two-entry table. The output buffer is a raw
// buffer, which is what a root UAV can name.
constexpr uint32_t kViewDescriptors = 2;
constexpr uint32_t kSrvIndex = 0;
constexpr uint32_t kUavIndex = 1;

bool CreateRootSignature(Live& live) {
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;  // t0
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = kSrvIndex;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 1;  // u1
    ranges[1].RegisterSpace = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = kUavIndex;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor.ShaderRegister = 0;  // u0, the output buffer
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = params;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* blob = nullptr;
    void* err = nullptr;
    if (D3D12XsSerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err) < 0 ||
        !blob) {
        return false;
    }
    auto* as_blob = static_cast<ID3DBlob*>(blob);
    const intptr_t hr = CallGuest(live.guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                                  as_blob->GetBufferPointer(), as_blob->GetBufferSize(),
                                  static_cast<void*>(nullptr), &live.root_sig);
    as_blob->Release();
    if (err) static_cast<ID3DBlob*>(err)->Release();
    return hr == 0 && live.root_sig != nullptr;
}

bool CreatePipeline(Live& live, const char* source, void** out_pso) {
    std::vector<uint8_t> dxbc;
    const blackwall::Status compiled = blackwall::CompileHlslToDxbc(source, "main", "cs_5_1", dxbc);
    if (!compiled.ok()) {
        std::cerr << "[test_d3d12_tiled_texture_sync] the compute program did not compile: "
                  << compiled.message << "\n";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(live.root_sig);
    desc.CS.pShaderBytecode = dxbc.data();
    desc.CS.BytecodeLength = dxbc.size();
    return CallGuest(live.guest_device, kGuestDevCreateComputePipelineState, &desc,
                     static_cast<void*>(nullptr), out_pso) == 0 &&
           *out_pso != nullptr;
}

// The sampling program: one texel per thread, packed into one word of the output
// buffer, so a wrong texel is a wrong word and not a rounded colour.
const char* kSampleSource = R"(
    Texture2D<float4> Src : register(t0);
    RWByteAddressBuffer Out : register(u0);
    [numthreads(8, 8, 1)]
    void main(uint3 tid : SV_DispatchThreadID) {
        float4 c = Src.Load(int3(tid.xy, 0));
        uint r = (uint)(c.r * 255.0f + 0.5f);
        uint g = (uint)(c.g * 255.0f + 0.5f);
        uint b = (uint)(c.b * 255.0f + 0.5f);
        uint a = (uint)(c.a * 255.0f + 0.5f);
        Out.Store((tid.y * 32u + tid.x) * 4u, r | (g << 8) | (b << 16) | (a << 24));
    }
)";

// The writing program: the direction the host's page watch cannot report.
const char* kWriteSource = R"(
    RWTexture2D<float4> Dst : register(u1);
    [numthreads(8, 8, 1)]
    void main(uint3 tid : SV_DispatchThreadID) {
        float r = float(((tid.y + 3u) & 0xFFu)) / 255.0f;
        float g = float(((tid.x + 5u) & 0xFFu)) / 255.0f;
        float b = 51.0f / 255.0f;
        Dst[tid.xy] = float4(r, g, b, 1.0f);
    }
)";

bool CreateLive(Live& live) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    // The debug layer is what refuses a transition or a copy this stage gets
    // wrong, so it is on and what it stored is drained before the run reports.
    params.ProcessDebugFlags = 1;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &live.handle) == 0);
    SX_REQUIRE(D3D12XboxCreateGuestDevice(live.handle, &live.guest_device) == 0);
    SX_REQUIRE(live.guest_device != nullptr);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateCommandQueue, &queue_desc,
                         static_cast<void*>(nullptr), &live.queue) == 0);
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateCommandAllocator,
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                         &live.allocator) == 0);
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, live.allocator,
                         static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                         &live.list) == 0);
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateFence, uintptr_t{0},
                         uintptr_t{D3D12_FENCE_FLAG_NONE}, static_cast<void*>(nullptr),
                         &live.fence) == 0);
    SX_REQUIRE(CreateRootSignature(live));
    SX_REQUIRE(CreatePipeline(live, kSampleSource, &live.pso_sample));
    SX_REQUIRE(CreatePipeline(live, kWriteSource, &live.pso_write));

    live.output = CreateDeviceLocalBuffer(live.guest_device, kOutBytes,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    SX_REQUIRE(live.output != nullptr);
    return true;
}

void DestroyLive(Live& live) {
    if (live.fence) CallGuest(live.fence, kGuestRelease);
    if (live.pso_sample) CallGuest(live.pso_sample, kGuestRelease);
    if (live.pso_write) CallGuest(live.pso_write, kGuestRelease);
    if (live.root_sig) CallGuest(live.root_sig, kGuestRelease);
    if (live.list) CallGuest(live.list, kGuestRelease);
    if (live.allocator) CallGuest(live.allocator, kGuestRelease);
    if (live.queue) CallGuest(live.queue, kGuestRelease);
    if (live.output) CallGuest(live.output, kGuestRelease);
    if (live.guest_device) CallGuest(live.guest_device, kGuestRelease);
    if (live.handle) D3D12XboxDestroyDevice(live.handle);
}

// Submits whatever the list recorded and waits for it, so the CPU can read what
// the GPU produced.
bool SubmitAndWait(Live& live) {
    void* lists[1] = {live.list};
    if (CallGuest(live.queue, kQueueExecuteCommandLists, uintptr_t{1}, static_cast<void*>(lists),
                  uintptr_t{0}) != 0) {
        return false;
    }
    live.fence_value += 1;
    if (CallGuest(live.queue, kQueueSignal, live.fence, live.fence_value, uintptr_t{0}) != 0) {
        return false;
    }
    return CallGuest(live.fence, kFenceSetEventOnCompletion, live.fence_value, uintptr_t{0},
                     uintptr_t{0}) == 0;
}

bool ResetList(Live& live) {
    if (CallGuest(live.allocator, kAllocReset, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}) != 0) {
        return false;
    }
    return CallGuest(live.list, kListReset, live.allocator, static_cast<void*>(nullptr),
                     uintptr_t{0}) == 0;
}

// Records one dispatch of `pso` over the texture the table names, then closes the
// list.
bool RecordDispatch(Live& live, void* pso, void* heap, uint64_t table_gpu, uint64_t out_va) {
    int step = 0;
    auto failed = [&step](const char* what) {
        std::cerr << "[test_d3d12_tiled_texture_sync] recording the dispatch failed at step "
                  << step << " (" << what << ")\n";
    };
    if (live.recorded && !ResetList(live)) {
        failed("reset");
        return false;
    }
    ++step;
    if (CallGuest(live.list, kListSetDescriptorHeaps, uintptr_t{1}, &heap, uintptr_t{0}) != 0) {
        failed("SetDescriptorHeaps");
        return false;
    }
    ++step;
    if (CallGuest(live.list, kListSetComputeRootSignature, live.root_sig, uintptr_t{0},
                  uintptr_t{0}) != 0) {
        failed("SetComputeRootSignature");
        return false;
    }
    ++step;
    if (CallGuest(live.list, kListSetPipelineState, pso) != 0) {
        failed("SetPipelineState");
        return false;
    }
    ++step;
    if (CallGuest(live.list, kListSetComputeRootDescriptorTable, uintptr_t{0}, table_gpu,
                  uintptr_t{0}) != 0) {
        failed("SetComputeRootDescriptorTable");
        return false;
    }
    ++step;
    if (CallGuest(live.list, kListSetComputeRootUav, uintptr_t{1}, out_va, uintptr_t{0}) != 0) {
        failed("SetComputeRootUav");
        return false;
    }
    ++step;
    if (CallGuest(live.list, kListDispatch, uintptr_t{kGroupsX}, uintptr_t{kGroupsY},
                  uintptr_t{1}) != 0) {
        failed("Dispatch");
        return false;
    }
    ++step;
    if (CallGuest(live.list, kListClose) != 0) {
        failed("Close");
        return false;
    }
    live.recorded = true;
    return true;
}

bool RecordBarrier(Live& live, void* resource, uint32_t before, uint32_t after, bool open) {
    if (open && live.recorded) {
        if (!ResetList(live)) return false;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = static_cast<ID3D12Resource*>(resource);
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(before);
    b.Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(after);
    const bool ok = CallGuest(live.list, kListResourceBarrier, uintptr_t{1}, &b, uintptr_t{0}) == 0;
    live.recorded = true;
    return ok;
}

// Fills the console's own layout of the texture from a linear image, which is
// what a title's own cooked data looks like before it is written there.
bool FillConsoleMemory(uint64_t va, const XG_RESOURCE_LAYOUT& layout, uint32_t first_row,
                       uint32_t row_count, bool pattern_b) {
    // The image is the whole subresource, because a row-limited copy keeps the
    // row offsets the image has; only the box's rows are written into memory.
    std::vector<uint8_t> rows(static_cast<size_t>(kTexPitch) * kTexHeight, 0);
    for (uint32_t y = first_row; y < first_row + row_count; ++y) {
        for (uint32_t x = 0; x < kTexWidth; ++x) {
            const uint32_t v = pattern_b ? PatternB(x, y) : PatternA(x, y);
            std::memcpy(rows.data() + static_cast<size_t>(y) * kTexPitch + x * 4, &v, 4);
        }
    }
    return xg::CopyRowsIntoSubresource(layout, reinterpret_cast<void*>(va), 0, 0, first_row,
                                       row_count, rows.data(), kTexPitch);
}

// ---------------------------------------------------------------------------
// The debug layer's own verdict
// ---------------------------------------------------------------------------
struct DebugMessages {
    bool available = false;
    uint32_t corruptions = 0;
    uint32_t errors = 0;
};

DebugMessages CountDebugMessages(uint64_t device_handle) {
    DebugMessages counts;
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device_handle, &native) != 0 || native == nullptr) {
        return counts;
    }
    auto* device = static_cast<ID3D12Device*>(native);
    ID3D12InfoQueue* info = nullptr;
    const bool have_info = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info))) && info;
    device->Release();
    if (!have_info) {
        return counts;
    }
    counts.available = true;
    const UINT64 stored = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T length = 0;
        if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
        std::vector<char> bytes(length);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(info->GetMessage(i, message, &length))) continue;
        const char* text = message->pDescription ? message->pDescription : "";
        if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
            ++counts.corruptions;
            std::cerr << "[test_d3d12_tiled_texture_sync] debug corruption: " << text << "\n";
        } else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++counts.errors;
            std::cerr << "[test_d3d12_tiled_texture_sync] debug error: " << text << "\n";
        }
    }
    info->ClearStoredMessages();
    info->Release();
    return counts;
}

// ---------------------------------------------------------------------------
// The live half: detiling, sampling, retiling and the mutation that proves it
// ---------------------------------------------------------------------------
int TestLiveTextureSync() {
    Live live;
    SX_REQUIRE(CreateLive(live));
    xg::ComputeTexture2DLayout(Desc(kTexWidth, kTexHeight, 1), &live.layout);
    SX_CHECK(xg::IsAddressable(live.layout));
    SX_CHECK_EQ(live.layout.SizeBytes, uint64_t{kTexWidth * kTexHeight * 4});

    uint64_t tex_va = 0;
    void* tex = CreateGuestTexture(live.guest_device, kTexWidth, kTexHeight,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &tex_va);
    SX_REQUIRE(tex != nullptr);
    SX_CHECK(tex_va != 0);

    D3D12XBOX_TILED_TEXTURE_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&before), 0);
    SX_CHECK_EQ(before.GuestTextures, uint64_t{1});
    SX_CHECK_EQ(before.GuestTextureBytes, uint64_t{kTexWidth * kTexHeight * 4});

    // One descriptor table with the texture's view, and the output buffer as a
    // root UAV.
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = kViewDescriptors;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* view_heap = nullptr;
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateDescriptorHeap, &heap_desc,
                         static_cast<void*>(nullptr), &view_heap) == 0);
    SX_REQUIRE(view_heap != nullptr);
    const uint32_t increment = static_cast<uint32_t>(CallGuest(
        live.guest_device, kGuestDevGetDescriptorHandleIncrementSize,
        uintptr_t{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV}, uintptr_t{0}, uintptr_t{0}));
    SX_CHECK(increment >= 32u);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 1;
    srv.Texture2D.PlaneSlice = 0;
    srv.Texture2D.ResourceMinLODClamp = 0.0f;
    uint64_t cpu_table = 0;
    uint64_t gpu_table = 0;
    {
        // The handles come from the proxy's own heap, which the host owns.
        cpu_table = static_cast<uint64_t>(
            CallGuest(view_heap, 9, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
        gpu_table = static_cast<uint64_t>(
            CallGuest(view_heap, 10, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
        SX_CHECK(cpu_table != 0);
        SX_CHECK(gpu_table != 0);
    }
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateShaderResourceView, tex, &srv,
                         uintptr_t{cpu_table + kSrvIndex * increment}) == 0);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D.MipSlice = 0;
    uav.Texture2D.PlaneSlice = 0;
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateUnorderedAccessView, tex,
                         static_cast<void*>(nullptr), &uav,
                         uintptr_t{cpu_table + kUavIndex * increment}) == 0);

    const uint64_t out_va = static_cast<uint64_t>(CallGuest(live.output, kGuestResGetGpuVa,
                                                            uintptr_t{0}, uintptr_t{0},
                                                            uintptr_t{0}));
    SX_REQUIRE(out_va != 0);

    // The CPU fills the console's texture memory, which is a write the runner's
    // watch sees.
    SX_REQUIRE(FillConsoleMemory(tex_va, live.layout, 0, kTexHeight, /*pattern_b=*/false));
    SX_CHECK_EQ(D3D12XboxAdvanceFrameBoundary(), 0);
    SX_REQUIRE(RecordDispatch(live, live.pso_sample, view_heap, gpu_table, out_va));
    SX_REQUIRE(SubmitAndWait(live));

    D3D12XBOX_TILED_TEXTURE_STATS after_first{};
    SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&after_first), 0);
    SX_CHECK(after_first.TextureUploads >= before.TextureUploads + uint64_t{1});
    SX_CHECK_EQ(after_first.UploadedSubresources, before.UploadedSubresources + uint64_t{1});
    SX_CHECK_EQ(after_first.UploadedRows, before.UploadedRows + uint64_t{kTexHeight});
    SX_CHECK_EQ(after_first.UploadedTiles, before.UploadedTiles + uint64_t{2});

    // The dispatch sampled the detiled texels: every word of the output buffer is
    // the texel the console's memory holds at that coordinate.
    std::vector<uint32_t> sampled(kTexWidth * kTexHeight, 0);
    SX_CHECK_EQ(D3D12XboxReadBackShadow(out_va, 0, kOutBytes, sampled.data()), 0);
    for (uint32_t y = 0; y < kTexHeight; ++y) {
        for (uint32_t x = 0; x < kTexWidth; ++x) {
            const uint32_t expected = PatternA(x, y);
            const uint32_t got = sampled[static_cast<size_t>(y) * kTexWidth + x];
            if (got != expected) {
                std::cerr << "[test_d3d12_tiled_texture_sync] texel (" << x << "," << y
                          << "): the shader sampled 0x" << std::hex << got << ", the console's "
                          << "memory holds 0x" << expected << std::dec << "\n";
                return 1;
            }
        }
    }

    // A write to the second block only is a partial upload: half the rows, one
    // tile, and the box the copy carries is that half.
    SX_REQUIRE(FillConsoleMemory(tex_va, live.layout, 32, 32, /*pattern_b=*/true));
    SX_CHECK_EQ(D3D12XboxAdvanceFrameBoundary(), 0);
    SX_REQUIRE(RecordDispatch(live, live.pso_sample, view_heap, gpu_table, out_va));
    SX_REQUIRE(SubmitAndWait(live));
    D3D12XBOX_TILED_TEXTURE_STATS after_partial{};
    SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&after_partial), 0);
    SX_CHECK_EQ(after_partial.UploadedSubresources, after_first.UploadedSubresources + uint64_t{1});
    SX_CHECK_EQ(after_partial.UploadedRows, after_first.UploadedRows + uint64_t{32});
    SX_CHECK_EQ(after_partial.UploadedTiles, after_first.UploadedTiles + uint64_t{1});
    SX_CHECK(after_partial.PartialSubresources >= after_first.PartialSubresources + uint64_t{1});

    std::vector<uint32_t> mixed(kTexWidth * kTexHeight, 0);
    SX_CHECK_EQ(D3D12XboxReadBackShadow(out_va, 0, kOutBytes, mixed.data()), 0);
    for (uint32_t y = 0; y < kTexHeight; ++y) {
        for (uint32_t x = 0; x < kTexWidth; ++x) {
            const uint32_t expected = y < 32 ? PatternA(x, y) : PatternB(x, y);
            const uint32_t got = mixed[static_cast<size_t>(y) * kTexWidth + x];
            if (got != expected) {
                std::cerr << "[test_d3d12_tiled_texture_sync] after the partial write, texel ("
                          << x << "," << y << ") is 0x" << std::hex << got << ", expected 0x"
                          << expected << std::dec << "\n";
                return 1;
            }
        }
    }

    // The other direction: the host texture's bytes are read back into the
    // console's layout and handed out in its own order.
    {
        std::vector<uint8_t> rows(static_cast<size_t>(kTexPitch) * kTexHeight, 0);
        SX_CHECK_EQ(D3D12XboxReadBackTexture(tex_va, 0, 0, rows.data(), kTexPitch), 0);
        for (uint32_t y = 0; y < kTexHeight; ++y) {
            for (uint32_t x = 0; x < kTexWidth; ++x) {
                const uint32_t expected = y < 32 ? PatternA(x, y) : PatternB(x, y);
                uint32_t got = 0;
                std::memcpy(&got, rows.data() + static_cast<size_t>(y) * kTexPitch + x * 4, 4);
                SX_CHECK_EQ(got, expected);
            }
        }
        // The console's own memory now holds what the GPU held, at the offsets the
        // console layout puts them: the retile landed in the copy and not in a
        // linear buffer.
        for (uint32_t i = 0; i < 16; ++i) {
            uint64_t offset = 0;
            SX_CHECK(xg::TexelElementOffset(live.layout, 0, 0, i * 2, 0, &offset));
            uint32_t stored = 0;
            std::memcpy(&stored, reinterpret_cast<const void*>(tex_va + offset), 4);
            SX_CHECK_EQ(stored, PatternA(i * 2, 0));
        }
        D3D12XBOX_TILED_TEXTURE_STATS after_read{};
        SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&after_read), 0);
        SX_CHECK_EQ(after_read.TextureReadBacks, uint64_t{1});
        SX_CHECK_EQ(after_read.ReadBackSubresources, uint64_t{1});
        // A texture the runner holds no console memory for is refused, and so is a
        // subresource it does not have.
        SX_CHECK_EQ(D3D12XboxReadBackTexture(0x1000, 0, 0, rows.data(), kTexPitch), -1);
        SX_CHECK_EQ(D3D12XboxReadBackTexture(tex_va, 4, 0, rows.data(), kTexPitch), -1);
        SX_CHECK_EQ(D3D12XboxReadBackTexture(tex_va, 0, 3, rows.data(), kTexPitch), -1);
    }

    // The mutation: with the detile switched off, the bytes the CPU wrote do not
    // reach the host texture, so the shader samples what was there before. This
    // is what shows the copy is doing the work and not the resource's creation.
    SX_REQUIRE(FillConsoleMemory(tex_va, live.layout, 0, kTexHeight, /*pattern_b=*/true));
    _putenv_s("BLACKWALL_TEXTURE_DETILE", "0");
    SX_CHECK_EQ(D3D12XboxAdvanceFrameBoundary(), 0);
    SX_REQUIRE(RecordDispatch(live, live.pso_sample, view_heap, gpu_table, out_va));
    SX_REQUIRE(SubmitAndWait(live));
    {
        std::vector<uint32_t> stale(kTexWidth * kTexHeight, 0);
        SX_CHECK_EQ(D3D12XboxReadBackShadow(out_va, 0, kOutBytes, stale.data()), 0);
        // Rows 32..63 were last uploaded as pattern B, which is also what the
        // console's memory holds now, so the top half cannot tell the two apart.
        // Row 0 is the discriminator: it was uploaded as pattern A and the console
        // memory now holds pattern B.
        SX_CHECK_EQ(stale[0], PatternA(0, 0));
        SX_CHECK_EQ(stale[static_cast<size_t>(kTexHeight - 1) * kTexWidth],
                    PatternB(0, kTexHeight - 1));
    }
    // With the detile back on, the same write is picked up: the run above read the
    // watch and threw the pages away, which is what a disabled detile does to the
    // bytes the CPU wrote, so the title writes them again.
    _putenv_s("BLACKWALL_TEXTURE_DETILE", "");
    SX_REQUIRE(FillConsoleMemory(tex_va, live.layout, 0, kTexHeight, /*pattern_b=*/true));
    SX_CHECK_EQ(D3D12XboxAdvanceFrameBoundary(), 0);
    SX_REQUIRE(RecordDispatch(live, live.pso_sample, view_heap, gpu_table, out_va));
    SX_REQUIRE(SubmitAndWait(live));
    {
        std::vector<uint32_t> fresh(kTexWidth * kTexHeight, 0);
        SX_CHECK_EQ(D3D12XboxReadBackShadow(out_va, 0, kOutBytes, fresh.data()), 0);
        for (uint32_t y = 0; y < kTexHeight; ++y) {
            for (uint32_t x = 0; x < kTexWidth; ++x) {
                SX_CHECK_EQ(fresh[static_cast<size_t>(y) * kTexWidth + x], PatternB(x, y));
            }
        }
    }

    // The GPU's own direction: a dispatch writes the texture as a UAV, and only
    // the readback can carry those bytes back to the CPU.
    SX_REQUIRE(RecordBarrier(live, tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, /*open=*/true));
    SX_REQUIRE(CallGuest(live.list, kListClose) == 0);
    SX_REQUIRE(SubmitAndWait(live));
    // The writing dispatch takes the texture as a root UAV in register u0, which
    // is the same register the output buffer uses in the sampling program.
    {
        SX_REQUIRE(!live.recorded || ResetList(live));
        SX_REQUIRE(CallGuest(live.list, kListSetDescriptorHeaps, uintptr_t{1}, &view_heap,
                             uintptr_t{0}) == 0);
        SX_REQUIRE(CallGuest(live.list, kListSetComputeRootSignature, live.root_sig,
                             uintptr_t{0}, uintptr_t{0}) == 0);
        SX_REQUIRE(CallGuest(live.list, kListSetPipelineState, live.pso_write) == 0);
        SX_REQUIRE(CallGuest(live.list, kListSetComputeRootDescriptorTable, uintptr_t{0},
                             uintptr_t{gpu_table}, uintptr_t{0}) == 0);
        SX_REQUIRE(CallGuest(live.list, kListSetComputeRootUav, uintptr_t{1},
                             uintptr_t{out_va}, uintptr_t{0}) == 0);
        SX_REQUIRE(CallGuest(live.list, kListDispatch, uintptr_t{kGroupsX},
                             uintptr_t{kGroupsY}, uintptr_t{1}) == 0);
        SX_REQUIRE(CallGuest(live.list, kListClose) == 0);
        live.recorded = true;
        SX_REQUIRE(SubmitAndWait(live));
    }
    SX_REQUIRE(RecordBarrier(live, tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, /*open=*/true));
    SX_REQUIRE(CallGuest(live.list, kListClose) == 0);
    SX_REQUIRE(SubmitAndWait(live));
    {
        std::vector<uint8_t> rows(static_cast<size_t>(kTexPitch) * kTexHeight, 0);
        SX_CHECK_EQ(D3D12XboxReadBackTexture(tex_va, 0, 0, rows.data(), kTexPitch), 0);
        for (uint32_t y = 0; y < kTexHeight; ++y) {
            for (uint32_t x = 0; x < kTexWidth; ++x) {
                const uint32_t expected = PatternD(x, y);
                uint32_t got = 0;
                std::memcpy(&got, rows.data() + static_cast<size_t>(y) * kTexPitch + x * 4, 4);
                if (got != expected) {
                    std::cerr << "[test_d3d12_tiled_texture_sync] the UAV write at (" << x << ","
                              << y << ") reads back as 0x" << std::hex << got << ", expected 0x"
                              << expected << std::dec << "\n";
                    return 1;
                }
            }
        }
    }

    CallGuest(view_heap, kGuestRelease);
    CallGuest(tex, kGuestRelease);

    const DebugMessages debug = CountDebugMessages(live.handle);
    if (!debug.available) {
        std::cout << "[test_d3d12_tiled_texture_sync] no debug layer on this host, nothing "
                     "drained from ID3D12InfoQueue\n";
    } else {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
        std::cout << "[test_d3d12_tiled_texture_sync] the debug layer stored no corruption and no "
                     "error\n";
    }
    DestroyLive(live);
    return 0;
}

// ---------------------------------------------------------------------------
// The live half: reserved resources and their tile mappings
// ---------------------------------------------------------------------------
// The mappings and the copies are driven on a reserved buffer. A reserved
// texture's mapping is the same bookkeeping and the same call, but the software
// adapter the harness runs on stops taking new objects once a reserved texture's
// tiles are mapped and faults on the tile copy that follows, so a texture's copy
// is not something this test can submit here. The console's own tiling of a
// texture is covered above, and the mapping state machine below is the one both
// kinds of resource go through.
int TestLiveTiledResources() {
    Live live;
    SX_REQUIRE(CreateLive(live));

    const uint64_t kTileBytes = 65536;
    const uint32_t kPoolTiles = 4;
    // The tile source is created before any mapping: a host that refuses new
    // objects after one would otherwise be untestable for the wrong reason.
    // A tile copy reads its source from a buffer, and the copy is the only access
    // that buffer sees, so it is created in the state the copy needs.
    void* source = CreateDeviceLocalBuffer(live.guest_device,
                                          static_cast<uint32_t>(kTileBytes * kPoolTiles),
                                          D3D12_RESOURCE_FLAG_NONE,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE);
    SX_REQUIRE(source != nullptr);

    D3D12_HEAP_DESC heap_desc{};
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.SizeInBytes = kTileBytes * kPoolTiles;
    heap_desc.Alignment = 0;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    void* pool = nullptr;
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateHeap, &heap_desc, uintptr_t{0},
                         &pool) == 0);
    SX_REQUIRE(pool != nullptr);

    D3D12_RESOURCE_DESC res_desc{};
    res_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    res_desc.Width = kTileBytes * kPoolTiles;
    res_desc.Height = 1;
    res_desc.DepthOrArraySize = 1;
    res_desc.MipLevels = 1;
    res_desc.Format = DXGI_FORMAT_UNKNOWN;
    res_desc.SampleDesc.Count = 1;
    res_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* reserved = nullptr;
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateReservedResource, &res_desc,
                         uintptr_t{D3D12_RESOURCE_STATE_COPY_DEST}, static_cast<void*>(nullptr),
                         static_cast<void*>(nullptr), &reserved) == 0);
    SX_REQUIRE(reserved != nullptr);

    D3D12XBOX_TILED_TEXTURE_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&before), 0);
    SX_CHECK_EQ(before.ReservedResources, uint64_t{1});

    // Backing the whole resource from the pool is one region and one range.
    D3D12_TILED_RESOURCE_COORDINATE start{};
    D3D12_TILE_REGION_SIZE size{};
    size.UseBox = FALSE;
    size.NumTiles = kPoolTiles;
    size.Width = 1;
    size.Height = 1;
    size.Depth = 1;
    D3D12_TILE_RANGE_FLAGS range_flags = D3D12_TILE_RANGE_FLAG_NONE;
    UINT range_start = 0;
    UINT range_count = kPoolTiles;
    SX_CHECK_EQ(CallGuest(live.queue, kGuestQueueUpdateTileMappings, reserved, uintptr_t{1}, &start,
                          &size, pool, uintptr_t{1}, &range_flags, &range_start, &range_count,
                          uintptr_t{D3D12_TILE_MAPPING_FLAG_NONE}),
                0);
    D3D12XBOX_TILED_TEXTURE_STATS after_map{};
    SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&after_map), 0);
    SX_CHECK_EQ(after_map.TileMappings, before.TileMappings + uint64_t{1});
    SX_CHECK_EQ(after_map.TilesMapped, uint64_t{kPoolTiles});
    SX_CHECK_EQ(after_map.TileMappingRefusals, before.TileMappingRefusals);

    // A region that runs past the tiles the resource has is refused here and never
    // reaches the host, which is what keeps the mapping state in step with it.
    {
        D3D12_TILE_REGION_SIZE too_many = size;
        too_many.NumTiles = kPoolTiles * 4;
        UINT count = kPoolTiles;
        SX_CHECK(CallGuest(live.queue, kGuestQueueUpdateTileMappings, reserved, uintptr_t{1}, &start,
                           &too_many, pool, uintptr_t{1}, &range_flags, &range_start, &count,
                           uintptr_t{D3D12_TILE_MAPPING_FLAG_NONE}) != 0);
        D3D12XBOX_TILED_TEXTURE_STATS refused{};
        SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&refused), 0);
        SX_CHECK_EQ(refused.TileMappingRefusals, after_map.TileMappingRefusals + uint64_t{1});
        SX_CHECK_EQ(refused.TileMappings, after_map.TileMappings);
        SX_CHECK_EQ(refused.TilesMapped, after_map.TilesMapped);
    }

    // A range that starts past the tiles the pool holds is refused the same way.
    {
        UINT late_start = 2;
        UINT count = kPoolTiles;
        SX_CHECK(CallGuest(live.queue, kGuestQueueUpdateTileMappings, reserved, uintptr_t{1}, &start,
                           &size, pool, uintptr_t{1}, &range_flags, &late_start, &count,
                           uintptr_t{D3D12_TILE_MAPPING_FLAG_NONE}) != 0);
        D3D12XBOX_TILED_TEXTURE_STATS refused{};
        SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&refused), 0);
        SX_CHECK_EQ(refused.TileMappingRefusals, after_map.TileMappingRefusals + uint64_t{2});
        SX_CHECK_EQ(refused.TilesMapped, after_map.TilesMapped);
    }

    // A tile copy from a buffer that is a tile short is refused; a copy from a
    // buffer that holds the tiles the region names runs and is submitted.
    {
        void* short_buffer =
            CreateUploadBuffer(live.guest_device, static_cast<uint32_t>(kTileBytes));
        SX_REQUIRE(short_buffer != nullptr);
        SX_CHECK(CallGuest(live.list, kListCopyTiles, reserved, &start, &size, short_buffer,
                           uintptr_t{0}, uintptr_t{D3D12_TILE_COPY_FLAG_NONE}) != 0);
        D3D12XBOX_TILED_TEXTURE_STATS refused{};
        SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&refused), 0);
        SX_CHECK_EQ(refused.TileCopyRefusals, before.TileCopyRefusals + uint64_t{1});
        CallGuest(short_buffer, kGuestRelease);
    }
    // The copy that does fit is recorded and accepted. It is not submitted: on the
    // software adapter this harness runs on, executing a tile copy faults inside
    // the driver, so what is asserted here is the runner-side translation and the
    // bounds check and not the driver executing the copy.
    SX_REQUIRE(!live.recorded || ResetList(live));
    SX_CHECK_EQ(CallGuest(live.list, kListCopyTiles, reserved, &start, &size, source, uintptr_t{0},
                          uintptr_t{D3D12_TILE_COPY_FLAG_NONE}),
                0);
    SX_REQUIRE(CallGuest(live.list, kListClose) == 0);
    live.recorded = true;
    D3D12XBOX_TILED_TEXTURE_STATS copied{};
    SX_CHECK_EQ(D3D12XboxGetTiledTextureStats(&copied), 0);
    SX_CHECK_EQ(copied.TileCopies, before.TileCopies + uint64_t{1});
    SX_CHECK_EQ(copied.TilesMapped, uint64_t{kPoolTiles});

    // The tile pool and the resource it backs are left to the process's exit. The
    // software adapter this harness runs on faults while releasing a pool that has
    // served a mapping, so releasing them here would be a crash in the driver and
    // not a result. Everything the run needed from them has been asserted above.
    CallGuest(source, kGuestRelease);

    const DebugMessages debug = CountDebugMessages(live.handle);
    if (!debug.available) {
        std::cout << "[test_d3d12_tiled_texture_sync] no debug layer on this host, nothing "
                     "drained from ID3D12InfoQueue\n";
    } else {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
        std::cout << "[test_d3d12_tiled_texture_sync] the debug layer stored no corruption and no "
                     "error\n";
    }
    DestroyLive(live);
    return 0;
}

}  // namespace

int main() {
    int result = TestDetileAndRetile();
    if (result != 0) return result;
    result = TestDirtySubresources();
    if (result != 0) return result;
    result = TestTileRegions();
    if (result != 0) return result;
    result = TestDxilStage();
    if (result != 0) return result;
#if defined(_WIN32)
    result = TestLiveTextureSync();
    if (result != 0) return result;
    result = TestLiveTiledResources();
    if (result != 0) return result;
#else
    std::cout << "[test_d3d12_tiled_texture_sync] the live half needs D3D12 and Windows\n";
#endif
    std::cout << "[test_d3d12_tiled_texture_sync] all checks passed\n";
    return 0;
}
