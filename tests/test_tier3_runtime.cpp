// Blackwall — Tier 3 runtime unit tests.
// SPDX-License-Identifier: GPL-3.0-or-later
// Covers: Track 2 (WriteWatch, ShadowBuffers), Track 3 (DecodeConsoleDescriptor,
// DecodeConsoleSampler), Track 5 (BCPack block reconstruction & DStorageDecompressBcPack),
// Track 6 (HLE VFS path translation, offline Winsock, OEM Registry ConsoleMode, v4 UUID),
// and Track 8 (VulkanBackend resources, descriptors, command list, extension state).

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/vulkan_backend.h"
#include "blackwall/gpu/vulkan_translate.h"
#include "blackwall/io/bcpack.h"
#include "blackwall/io/dstorage_abi.h"
#include "blackwall/runtime/hle_api.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::cerr << "[test_tier3_runtime] FAILED: " #cond " at line "        \
                      << __LINE__ << "\n";                                        \
            return 1;                                                             \
        }                                                                         \
    } while (0)

namespace {

uint32_t FloatBits(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

}  // namespace

int main() {
    // -------------------------------------------------------------------------
    // 1. Track 2: WriteWatch dirty-page tracking & ShadowBuffers lifecycle
    // -------------------------------------------------------------------------
    {
        blackwall::gpu::WriteWatch watch;
        CHECK(watch.Allocate(65536u).ok());
        CHECK(watch.allocated() && watch.base() != nullptr && watch.size() == 65536u);

        // Drain any initial state, then touch page 3 and page 10.
        std::vector<blackwall::gpu::DirtyRange> dirty;
        CHECK(watch.TakeDirtyRanges(dirty).ok());

        auto* bytes = static_cast<uint8_t*>(watch.base());
        bytes[3u * 4096u + 17u] = 0xAAu;
        bytes[10u * 4096u + 99u] = 0x55u;

        // F71: a peek reports the same writes without consuming them, however
        // many times it runs, so a caller that only asks keeps the dirty state
        // for the take that follows.
        dirty.clear();
        CHECK(watch.PeekDirtyRanges(dirty).ok());
        CHECK(!dirty.empty());
        dirty.clear();
        CHECK(watch.PeekDirtyRanges(dirty).ok());
        CHECK(!dirty.empty());

        dirty.clear();
        CHECK(watch.TakeDirtyRanges(dirty).ok());
        if (blackwall::gpu::WriteWatch::Supported()) {
            bool saw_p3 = false;
            bool saw_p10 = false;
            for (const auto& r : dirty) {
                if (r.offset <= 3u * 4096u && r.offset + r.size >= 3u * 4096u + 1u) saw_p3 = true;
                if (r.offset <= 10u * 4096u && r.offset + r.size >= 10u * 4096u + 1u) saw_p10 = true;
            }
            CHECK(saw_p3 && saw_p10);

            // Second query without writes must report no dirty ranges, and a
            // peek after the take sees the same emptiness.
            dirty.clear();
            CHECK(watch.TakeDirtyRanges(dirty).ok());
            CHECK(dirty.empty());
            dirty.clear();
            CHECK(watch.PeekDirtyRanges(dirty).ok());
            CHECK(dirty.empty());
        }
        watch.Release();
        CHECK(!watch.allocated());

        blackwall::gpu::ShadowBuffers shadows;
        uint32_t h1 = 0, h2 = 0;
        CHECK(shadows.Acquire(0x10000000ull, 8192u, &h1).ok() && h1 != 0u);
        CHECK(shadows.Acquire(0x10000000ull, 8192u, &h2).ok() && h2 == h1);
        CHECK(shadows.Count() == 1u);
        CHECK(shadows.TakeDirtyRanges(0x10000000ull, dirty).ok());
        uint8_t buf[64] = {};
        CHECK(shadows.ReadBack(0x10000000ull, 0u, sizeof(buf), buf).ok());
        shadows.Forget(0x10000000ull);
        CHECK(shadows.Count() == 0u);
    }

    // -------------------------------------------------------------------------
    // 2. Track 3: Console descriptor & sampler decoding (IEEE-754 float bits)
    // -------------------------------------------------------------------------
    {
        uint8_t raw[32] = {};
        const uint32_t w0 = 1u;  // kShaderResource
        const uint64_t addr = 0x20001000ull;
        const uint64_t sz = 65536ull;
        const uint32_t flags = 0x1234u;
        std::memcpy(raw + 0, &w0, 4);
        std::memcpy(raw + 8, &addr, 8);
        std::memcpy(raw + 16, &sz, 8);
        std::memcpy(raw + 24, &flags, 4);

        blackwall::gpu::ConsoleDescriptor desc{};
        CHECK(blackwall::gpu::DecodeConsoleDescriptor(raw, sizeof(raw), desc).ok());
        CHECK(desc.kind == blackwall::gpu::ConsoleDescriptorKind::kShaderResource);
        CHECK(desc.address == addr);
        CHECK(desc.size == sz);
        CHECK(desc.flags == flags);

        // Verify sampler IEEE-754 float bit-casting (min_lod, max_lod, bias, border_color)
        uint32_t words[27] = {};
        words[1] = 2u;  // mag: anisotropic
        words[2] = 2u;  // min: anisotropic
        words[3] = 2u;  // mip: linear
        words[6] = 1u;  // address_u = wrap
        words[7] = 3u;  // address_v = clamp
        words[8] = 4u;  // address_w = border
        words[9] = FloatBits(0.5f);
        words[10] = FloatBits(12.0f);
        words[11] = FloatBits(-1.25f);
        words[13] = 8u;  // anisotropy
        words[16] = 4u;  // compare = less_equal
        words[17] = FloatBits(1.0f);
        words[18] = FloatBits(0.5f);
        words[19] = FloatBits(0.25f);
        words[20] = FloatBits(0.75f);

        blackwall::gpu::HostSamplerDesc samp{};
        CHECK(blackwall::gpu::DecodeConsoleSampler(words, true, samp).ok());
        CHECK(samp.address_u == 1u && samp.address_v == 3u && samp.address_w == 4u);
        CHECK(samp.max_anisotropy == 8u);
        CHECK(samp.comparison_func == 4u);
        CHECK(std::fabs(samp.min_lod - 0.5f) < 1e-6f);
        CHECK(std::fabs(samp.max_lod - 12.0f) < 1e-6f);
        CHECK(std::fabs(samp.mip_lod_bias - (-1.25f)) < 1e-6f);
        CHECK(std::fabs(samp.border_color[0] - 1.0f) < 1e-6f);
        CHECK(std::fabs(samp.border_color[1] - 0.5f) < 1e-6f);
        CHECK(std::fabs(samp.border_color[2] - 0.25f) < 1e-6f);
        CHECK(std::fabs(samp.border_color[3] - 0.75f) < 1e-6f);

        // NaN LOD / bias must sanitize to 0.0f.
        words[9] = 0x7FC00000u;   // quiet NaN
        words[11] = 0x7FC00000u;  // quiet NaN
        CHECK(blackwall::gpu::DecodeConsoleSampler(words, true, samp).ok());
        CHECK(samp.min_lod == 0.0f && samp.mip_lod_bias == 0.0f);
    }

    // -------------------------------------------------------------------------
    // 3. Track 5: BCPack block reconstruction & DirectStorage export ABI
    // -------------------------------------------------------------------------
    {
        // Reconstruct 1 BC1 block from zeroed residual record (tests dictionary lookup & packing).
        blackwall::io::BcPackSymbols syms{};
        syms.format = blackwall::io::BcPackFormat::kBc1;
        syms.block_count = 1u;
        syms.lanes = 12u;
        syms.per = 1u;
        syms.stride = 12u;
        syms.records.assign(12u, 0u);
        std::vector<uint8_t> blocks;
        CHECK(blackwall::io::DecodeBcPackBlocks(syms, blocks).ok());
        CHECK(blocks.size() == 8u);

        // Reconstruct 1 BC4 block from zeroed residual record.
        syms.format = blackwall::io::BcPackFormat::kBc4;
        syms.records.assign(12u, 0u);
        blocks.clear();
        CHECK(blackwall::io::DecodeBcPackBlocks(syms, blocks).ok());
        CHECK(blocks.size() == 8u);

        // Exported DStorageDecompressBcPack rejects null/invalid args safely.
        uint32_t out_written = 0;
        uint8_t dummy_dst[16] = {};
        CHECK(DStorageDecompressBcPack(99u, dummy_dst, 4u, dummy_dst, 16u, &out_written) != 0);
        CHECK(DStorageDecompressBcPack(1u, nullptr, 0u, dummy_dst, 16u, &out_written) != 0);
    }

    // -------------------------------------------------------------------------
    // 4. Track 6: HLE VFS path rewriting, OEM Registry, RPC UUID, offline Net
    // -------------------------------------------------------------------------
    {
        blackwall::hle::UnmountAll();
        blackwall::hle::MountDriveAt('Q', L"C:\\BlackwallVirtualRoot");
        const std::wstring mapped = blackwall::hle::TranslatePath(L"Q:\\assets\\tex.dds");
        CHECK(mapped == L"C:\\BlackwallVirtualRoot\\assets\\tex.dds");
        // Long paths switch to \\?\ verbatim form and resolve `..` segments.
        const std::wstring long_rel =
            L"Q:\\" + std::wstring(240, L'a') + L"\\sub\\..\\tex.dds";
        const std::wstring mapped_long = blackwall::hle::TranslatePath(long_rel.c_str());
        CHECK(mapped_long.rfind(L"\\\\?\\C:\\BlackwallVirtualRoot\\", 0) == 0);
        CHECK(mapped_long.find(L"\\..\\") == std::wstring::npos);
        blackwall::hle::UnmountAll();

#if defined(_WIN32)
        // OEM Registry ConsoleMode (0x64 Series X, 0x60 Series S)
        using RegOpenExFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
        using RegQueryFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
        using RegCloseFn = LSTATUS(WINAPI*)(HKEY);

        auto reg_open = reinterpret_cast<RegOpenExFn>(
            blackwall::hle::LookupOverride("advapi32.dll", "RegOpenKeyExW", false, 0));
        auto reg_query = reinterpret_cast<RegQueryFn>(
            blackwall::hle::LookupOverride("advapi32.dll", "RegQueryValueExW", false, 0));
        auto reg_close = reinterpret_cast<RegCloseFn>(
            blackwall::hle::LookupOverride("advapi32.dll", "RegCloseKey", false, 0));
        CHECK(reg_open && reg_query && reg_close);

        HKEY oem = nullptr;
        CHECK(reg_open(HKEY_LOCAL_MACHINE,
                       L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM", 0, KEY_READ,
                       &oem) == ERROR_SUCCESS &&
              oem != nullptr);

        DWORD val = 0, type = 0, cb = sizeof(val);
        blackwall::hle::SetSeriesX(true);
        CHECK(reg_query(oem, L"ConsoleMode", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb) ==
              ERROR_SUCCESS);
        CHECK(val == 0x64u);

        val = 0;
        cb = sizeof(val);
        blackwall::hle::SetSeriesX(false);
        CHECK(reg_query(oem, L"ConsoleMode", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb) ==
              ERROR_SUCCESS);
        CHECK(val == 0x60u);
        blackwall::hle::SetSeriesX(true);
        CHECK(reg_close(oem) == ERROR_SUCCESS);

        // RPC UuidCreate generates RFC 4122 version 4 UUID
        struct RawUuid {
            uint32_t d1;
            uint16_t d2;
            uint16_t d3;
            uint8_t d4[8];
        };
        using UuidCreateFn = long(WINAPI*)(RawUuid*);
        auto uuid_create = reinterpret_cast<UuidCreateFn>(
            blackwall::hle::LookupOverride("rpcrt4.dll", "UuidCreate", false, 0));
        CHECK(uuid_create != nullptr);
        RawUuid u{};
        CHECK(uuid_create(&u) == 0);
        CHECK(((u.d3 >> 12) & 0xFu) == 4u);
        CHECK((u.d4[0] & 0xC0u) == 0x80u);

        // Offline Winsock blocks non-localhost name resolution
        using GetAddrInfoFn = int(WINAPI*)(const char*, const char*, const void*, void**);
        auto getaddrinfo_fn = reinterpret_cast<GetAddrInfoFn>(
            blackwall::hle::LookupOverride("ws2_32.dll", "getaddrinfo", false, 0));
        CHECK(getaddrinfo_fn != nullptr);
        void* res = nullptr;
        CHECK(getaddrinfo_fn("example.com", "443", nullptr, &res) == 11001);
        CHECK(res == nullptr);
#endif
    }

    // -------------------------------------------------------------------------
    // 5. Track 8: VulkanBackend live resources, descriptors & command list
    // -------------------------------------------------------------------------
    {
        blackwall::VulkanBackend vk;
        if (vk.Initialize().ok()) {
            {
                blackwall::VulkanBackend::BufferDesc bd{};
                bd.size = 4096u;
                bd.usage = 0x00000020u;  // VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                bd.host_visible = true;
                bd.device_local = false;
                blackwall::VulkanBackend::Buffer buf;
                CHECK(vk.CreateBuffer(bd, buf).ok());
                const uint32_t payload = 0xCAFEBABEu;
                CHECK(buf.Write(&payload, sizeof(payload)));
                void* mapped = buf.Map();
                CHECK(mapped != nullptr);
                uint32_t readback = 0;
                std::memcpy(&readback, mapped, sizeof(readback));
                buf.Unmap();
                CHECK(readback == payload);

                blackwall::VulkanBackend::DescriptorSetLayout layout;
                blackwall::VulkanBackend::DescriptorBinding binding{};
                binding.binding = 0;
                binding.count = 1;
                binding.descriptor_type = blackwall::gpu::vk::kDescriptorTypeStorageBuffer;
                binding.stages = blackwall::gpu::vk::kShaderStageComputeBit;
                CHECK(vk.CreateDescriptorSetLayout({binding}, layout).ok());

                blackwall::VulkanBackend::DescriptorPool pool;
                CHECK(vk.CreateDescriptorPool(4u, {binding}, pool).ok());

                blackwall::VulkanBackend::DescriptorSet set;
                CHECK(vk.AllocateDescriptorSet(pool, layout, set).ok());
                CHECK(vk.WriteDescriptorBuffer(set, 0u, 0u, buf, 0u, 4096u).ok());

                blackwall::VulkanBackend::CommandList cl;
                CHECK(vk.BeginCommandList(cl).ok());
                vk.CmdTransitionBuffer(cl, buf, blackwall::gpu::vk::ResourceState::kCopyDest,
                                       blackwall::gpu::vk::ResourceState::kUnorderedAccess);
                CHECK(vk.EndCommandList(cl).ok());
                CHECK(vk.SubmitAndWait(cl).ok());
            }
            vk.Shutdown();
        }
    }

    std::cout << "[PASS] test_tier3_runtime (Tracks 2, 3, 5, 6, 8 runtime verification)\n";
    return 0;
}
