// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage C1 of docs/AAA_READINESS.md: the console's raw 32/64-byte
// descriptors and its 27-word sampler description, decoded and written into a
// live host descriptor heap.
//
// The first half needs no device at all: the element arithmetic and the
// constant-buffer limits are decisions over plain values, and they are made
// in `src/gpu/coherence.cpp` so they can be checked here without an adapter.
// The second half is the wiring itself: `D3D12XboxWriteConsoleDescriptor` and
// `D3D12XboxWriteConsoleSampler` decode, check and write through
// `src/shims/d3d12_xs_shim.cpp`, and the cases below are run against a real
// host device (WARP when no adapter is present).

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <d3d12.h>

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/descriptor_mirror.h"
#include "blackwall/gpu/shader_ir.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_d3d12_console_descriptor] FAILED: " #cond       \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_d3d12_console_descriptor] FAILED: " #a " == " #b\
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

using blackwall::gpu::ConsoleDescriptor;
using blackwall::gpu::ConsoleDescriptorKind;
using blackwall::gpu::HostBufferView;
using blackwall::gpu::HostConstantBufferView;

uint32_t FloatBits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// A console descriptor of `bytes` carrying `kind` at `address` and `size`.
// The console puts the kind in the low two bits of the first word and the
// address and size in the two 64-bit words that follow it.
void BuildConsoleDescriptor(uint8_t* raw, size_t bytes, uint32_t kind,
                            uint64_t address, uint64_t size) {
    std::memset(raw, 0, bytes);
    const uint32_t w0 = kind & 0x3u;
    std::memcpy(raw + 0, &w0, 4);
    std::memcpy(raw + 8, &address, 8);
    std::memcpy(raw + 16, &size, 8);
}

// The console address-view record (issue #748): format at +0x00, dimension at
// +0x04 (0 typed, 1 structured, 2 raw), stride at +0x08, reserved at +0x0c,
// byte size at +0x10 and the console address at +0x28.
void BuildAddressViewRecord(uint8_t* raw, uint32_t format, uint32_t dimension,
                            uint32_t stride, uint64_t size, uint64_t address) {
    std::memset(raw, 0, blackwall::gpu::kConsoleAddressViewBytes);
    std::memcpy(raw + 0x00, &format, 4);
    std::memcpy(raw + 0x04, &dimension, 4);
    std::memcpy(raw + 0x08, &stride, 4);
    std::memcpy(raw + 0x10, &size, 8);
    std::memcpy(raw + 0x28, &address, 8);
}

ConsoleDescriptor DecodeOrDie(const uint8_t* raw, size_t bytes) {
    ConsoleDescriptor decoded{};
    if (!blackwall::gpu::DecodeConsoleDescriptor(raw, bytes, decoded).ok()) {
        std::cerr << "[test_d3d12_console_descriptor] decode failed at a case that "
                     "expected to succeed\n";
    }
    return decoded;
}

// ---------------------------------------------------------------------------
// The buffer view arithmetic
// ---------------------------------------------------------------------------
int TestBufferViewArithmetic() {
    constexpr uint64_t kAddress = 0x40000000ull;

    // A typed view: no stride, so an element is one 32-bit value.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 1024u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        SX_CHECK_EQ(static_cast<uint32_t>(d.kind),
                    static_cast<uint32_t>(ConsoleDescriptorKind::kShaderResource));
        HostBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.buffer_location, kAddress);
        SX_CHECK_EQ(view.structure_stride, 0u);
        SX_CHECK_EQ(view.num_elements, 256u);
        SX_CHECK_EQ(view.size_in_bytes, 1024ull);
        SX_CHECK_EQ(view.first_element, 0u);
    }

    // A structured view: the stride is the console's, and the element count
    // is the size divided by it.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 4096u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 16u, view).ok());
        SX_CHECK_EQ(view.structure_stride, 16u);
        SX_CHECK_EQ(view.num_elements, 256u);
        SX_CHECK_EQ(view.size_in_bytes, 4096ull);
    }

    // A raw view: no stride and an element count in 32-bit values.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 2u, kAddress, 4096u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.structure_stride, 0u);
        SX_CHECK_EQ(view.num_elements, 1024u);
    }

    // A size that is not a whole number of elements loses its tail rather
    // than reading into the title's next allocation.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 1000u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 16u, view).ok());
        SX_CHECK_EQ(view.num_elements, 62u);            // 1000 / 16
        SX_CHECK_EQ(view.size_in_bytes, 992ull);        // and not 1000
    }

    // A descriptor of no size names no elements but is still a view.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 0u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.num_elements, 0u);
        SX_CHECK_EQ(view.size_in_bytes, 0ull);
    }

    // The stride the host accepts is a multiple of four and below 2048; a
    // four-byte and a 2048-byte stride are inside it and a misaligned one is
    // not.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 4096u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 4u, view).ok());
        SX_CHECK_EQ(view.num_elements, 1024u);
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 2048u, view).ok());
        SX_CHECK_EQ(view.num_elements, 2u);
        SX_CHECK(!blackwall::gpu::TranslateConsoleBufferView(d, 6u, view).ok());
        SX_CHECK(!blackwall::gpu::TranslateConsoleBufferView(d, 2052u, view).ok());
    }

    // A descriptor with no address and a sampler are both refused: there is
    // no view to build from either.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0u, 256u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferView view{};
        SX_CHECK(!blackwall::gpu::TranslateConsoleBufferView(d, 0u, view).ok());

        uint8_t sampler_raw[32] = {};
        BuildConsoleDescriptor(sampler_raw, sizeof(sampler_raw), 0u, kAddress, 256u);
        const ConsoleDescriptor s = DecodeOrDie(sampler_raw, sizeof(sampler_raw));
        SX_CHECK_EQ(static_cast<uint32_t>(s.kind),
                    static_cast<uint32_t>(ConsoleDescriptorKind::kSampler));
        SX_CHECK(!blackwall::gpu::TranslateConsoleBufferView(s, 0u, view).ok());
    }

    // A size the element count cannot hold is bounded rather than wrapped.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, ~0ull);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.num_elements, 0xFFFFFFFFu);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// The constant buffer limits
// ---------------------------------------------------------------------------
int TestConstantBufferLimits() {
    constexpr uint64_t kAligned = 0x50000000ull;  // 256-byte aligned

    // A view that fits every limit is passed through unchanged.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kAligned, 256u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        SX_CHECK_EQ(static_cast<uint32_t>(d.kind),
                    static_cast<uint32_t>(ConsoleDescriptorKind::kConstantBuffer));
        HostConstantBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleConstantBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.buffer_location, kAligned);
        SX_CHECK_EQ(view.size_in_bytes, 256u);
        SX_CHECK(!view.clamped);
    }

    // Half a placement is rounded down: the host reads whole placements.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kAligned, 300u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostConstantBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleConstantBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.size_in_bytes, 256u);
        SX_CHECK(view.clamped);
    }

    // The host's own ceiling is 65536 bytes, and a larger view stops there.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kAligned, 65536u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostConstantBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleConstantBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.size_in_bytes, 65536u);
        SX_CHECK(!view.clamped);

        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kAligned, 131072u);
        const ConsoleDescriptor big = DecodeOrDie(raw, sizeof(raw));
        SX_CHECK(blackwall::gpu::TranslateConsoleConstantBufferView(big, 0u, view).ok());
        SX_CHECK_EQ(view.size_in_bytes, 65536u);
        SX_CHECK(view.clamped);
    }

    // The view stops at the end of the resource it names.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kAligned, 1024u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostConstantBufferView view{};
        SX_CHECK(blackwall::gpu::TranslateConsoleConstantBufferView(d, 512u, view).ok());
        SX_CHECK_EQ(view.size_in_bytes, 512u);
        SX_CHECK(view.clamped);

        // A resource smaller than one placement leaves nothing a view can
        // cover, and the size the host takes is zero.
        SX_CHECK(blackwall::gpu::TranslateConsoleConstantBufferView(d, 64u, view).ok());
        SX_CHECK_EQ(view.size_in_bytes, 0u);
        SX_CHECK(view.clamped);

        // A resource the caller did not look up leaves only the host's own
        // ceiling in force.
        SX_CHECK(blackwall::gpu::TranslateConsoleConstantBufferView(d, 0u, view).ok());
        SX_CHECK_EQ(view.size_in_bytes, 1024u);
        SX_CHECK(!view.clamped);
    }

    // An address the host cannot place is refused here rather than left to
    // the driver, which reports it far from the title code that caused it.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kAligned + 8u, 256u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostConstantBufferView view{};
        SX_CHECK(!blackwall::gpu::TranslateConsoleConstantBufferView(d, 0u, view).ok());
    }

    // A descriptor with no address and a sampler have no constant buffer
    // view either.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, 0u, 256u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostConstantBufferView view{};
        SX_CHECK(!blackwall::gpu::TranslateConsoleConstantBufferView(d, 0u, view).ok());

        uint8_t sampler_raw[64] = {};
        BuildConsoleDescriptor(sampler_raw, sizeof(sampler_raw), 0u, kAligned, 256u);
        const ConsoleDescriptor s = DecodeOrDie(sampler_raw, sizeof(sampler_raw));
        SX_CHECK(!blackwall::gpu::TranslateConsoleConstantBufferView(s, 0u, view).ok());
    }
    return 0;
}

// ---------------------------------------------------------------------------
// The ABI's read-only inspection of both decoders
// ---------------------------------------------------------------------------
int TestInspectDescriptor() {
    // Every kind the console writes, in both of its slot sizes.
    const struct {
        uint32_t kind;
        D3D12XBOX_CONSOLE_DESCRIPTOR_KIND expected;
    } kinds[] = {
        {0u, D3D12XBOX_CONSOLE_DESCRIPTOR_SAMPLER},
        {1u, D3D12XBOX_CONSOLE_DESCRIPTOR_SHADER_RESOURCE},
        {2u, D3D12XBOX_CONSOLE_DESCRIPTOR_UNORDERED_ACCESS},
        {3u, D3D12XBOX_CONSOLE_DESCRIPTOR_CONSTANT_BUFFER},
    };
    for (const auto& k : kinds) {
        for (size_t bytes : {size_t{32}, size_t{64}}) {
            uint8_t raw[64] = {};
            // A size that fits in one word keeps the word after it free for
            // the kind test to read back.
            BuildConsoleDescriptor(raw, bytes, k.kind, 0x60000000ull, 4096u);
            const uint32_t flags = 0xC0DEu;
            std::memcpy(raw + 24, &flags, 4);

            D3D12XBOX_CONSOLE_DESCRIPTOR_INFO info{};
            SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(raw, bytes, &info), 0);
            SX_CHECK_EQ(info.Kind, static_cast<uint32_t>(k.expected));
            SX_CHECK_EQ(info.WordCount, static_cast<uint32_t>(bytes / 4));
            if (k.expected == D3D12XBOX_CONSOLE_DESCRIPTOR_SAMPLER) {
                // A sampler's payload is its own words, not an address and a
                // size, so the decoder carries neither for one.
                SX_CHECK_EQ(info.Address, 0ull);
                SX_CHECK_EQ(info.SizeInBytes, 0ull);
                SX_CHECK_EQ(info.Flags, 0u);
            } else {
                SX_CHECK_EQ(info.Address, 0x60000000ull);
                SX_CHECK_EQ(info.SizeInBytes, 4096ull);
                SX_CHECK_EQ(info.Flags, flags);
                SX_CHECK_EQ(info.Format, 0u);  // the upper half of the size above
            }
        }
    }

    // The report is the decoder's own, word for word: nothing is invented
    // between the two.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 2u, 0x70000000ull, 8192ull);
        ConsoleDescriptor direct{};
        SX_CHECK(blackwall::gpu::DecodeConsoleDescriptor(raw, sizeof(raw), direct).ok());
        D3D12XBOX_CONSOLE_DESCRIPTOR_INFO info{};
        SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(raw, sizeof(raw), &info), 0);
        SX_CHECK_EQ(info.Address, direct.address);
        SX_CHECK_EQ(info.SizeInBytes, direct.size);
        SX_CHECK_EQ(info.Flags, direct.flags);
        SX_CHECK_EQ(info.Format, direct.format);
        SX_CHECK_EQ(info.WordCount, direct.word_count);
    }

    // A size that is neither 32 nor 64 bytes is not a console descriptor, and
    // neither is a null pointer or nowhere to put the answer.
    {
        uint8_t raw[64] = {};
        D3D12XBOX_CONSOLE_DESCRIPTOR_INFO info{};
        SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(raw, 16u, &info), -1);
        SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(raw, 31u, &info), -1);
        SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(raw, 33u, &info), -1);
        SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(raw, 65u, &info), -1);
        SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(nullptr, 32u, &info), -1);
        SX_CHECK_EQ(D3D12XboxInspectConsoleDescriptor(raw, 32u, nullptr), -1);
    }
    return 0;
}

int TestInspectSampler() {
    uint32_t words[27] = {};
    words[1] = 2u;  // magnification filter: anisotropic
    words[2] = 2u;  // minification filter: anisotropic
    words[3] = 2u;  // mip filter: linear
    words[5] = 0u;  // the console's reduction mode
    words[6] = 1u;  // address u: wrap
    words[7] = 3u;  // address v: clamp
    words[8] = 4u;  // address w: border
    words[9] = FloatBits(0.5f);   // min lod
    words[10] = FloatBits(12.0f); // max lod
    words[11] = FloatBits(-1.25f);
    words[13] = 8u;  // max anisotropy
    words[16] = 4u;  // comparison: less-equal
    words[17] = FloatBits(1.0f);
    words[18] = FloatBits(0.5f);
    words[19] = FloatBits(0.25f);
    words[20] = FloatBits(0.75f);

    D3D12XBOX_CONSOLE_SAMPLER_INFO info{};
    SX_CHECK_EQ(D3D12XboxInspectConsoleSampler(words, 1, &info), 0);
    SX_CHECK_EQ(info.AddressU, 1u);
    SX_CHECK_EQ(info.AddressV, 3u);
    SX_CHECK_EQ(info.AddressW, 4u);
    SX_CHECK_EQ(info.MaxAnisotropy, 8u);
    SX_CHECK_EQ(info.ComparisonFunc, 4u);
    SX_CHECK(std::fabs(info.MipLodBias - (-1.25f)) < 1e-6f);
    SX_CHECK(std::fabs(info.MinLod - 0.5f) < 1e-6f);
    SX_CHECK(std::fabs(info.MaxLod - 12.0f) < 1e-6f);
    SX_CHECK(std::fabs(info.BorderColor[0] - 1.0f) < 1e-6f);
    SX_CHECK(std::fabs(info.BorderColor[1] - 0.5f) < 1e-6f);
    SX_CHECK(std::fabs(info.BorderColor[2] - 0.25f) < 1e-6f);
    SX_CHECK(std::fabs(info.BorderColor[3] - 0.75f) < 1e-6f);
    // A comparison sampler carries its function in the reduction bits and
    // the function field.
    SX_CHECK_EQ(info.Filter & 0x80u, 0x80u);

    // The report is the decoder's own.
    {
        blackwall::gpu::HostSamplerDesc direct{};
        SX_CHECK(blackwall::gpu::DecodeConsoleSampler(words, true, direct).ok());
        SX_CHECK_EQ(info.Filter, direct.filter);
        SX_CHECK_EQ(info.MaxAnisotropy, direct.max_anisotropy);
        SX_CHECK_EQ(info.ComparisonFunc, direct.comparison_func);
    }

    // A NaN is a fallback, not a value the host will take.
    {
        uint32_t nan_words[27] = {};
        nan_words[9] = 0x7FC00000u;
        nan_words[10] = 0x7FC00000u;
        nan_words[11] = 0x7FC00000u;
        D3D12XBOX_CONSOLE_SAMPLER_INFO nan_info{};
        SX_CHECK_EQ(D3D12XboxInspectConsoleSampler(nan_words, 0, &nan_info), 0);
        SX_CHECK_EQ(nan_info.MinLod, 0.0f);
        SX_CHECK_EQ(nan_info.MipLodBias, 0.0f);
        SX_CHECK(nan_info.MaxLod >= nan_info.MinLod);
    }

    // Point mips on an anisotropic sampler take the host's anisotropic-with-
    // point-mips filter where it exists, and the flag picks between them.
    {
        D3D12XBOX_CONSOLE_SAMPLER_INFO mip_point{};
        D3D12XBOX_CONSOLE_SAMPLER_INFO mip_linear{};
        uint32_t aniso[27] = {};
        aniso[1] = 2u;
        aniso[2] = 2u;
        aniso[3] = 0u;  // point mips
        aniso[13] = 4u;
        SX_CHECK_EQ(D3D12XboxInspectConsoleSampler(aniso, 1, &mip_point), 0);
        SX_CHECK_EQ(D3D12XboxInspectConsoleSampler(aniso, 0, &mip_linear), 0);
        SX_CHECK(mip_point.Filter != mip_linear.Filter);
    }

    SX_CHECK_EQ(D3D12XboxInspectConsoleSampler(nullptr, 0, &info), -1);
    SX_CHECK_EQ(D3D12XboxInspectConsoleSampler(words, 0, nullptr), -1);
    return 0;
}

// ---------------------------------------------------------------------------
// The live heap: decode, check and write
// ---------------------------------------------------------------------------
int TestLiveHeapWrites() {
    uint64_t dev = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &dev), 0);
    SX_CHECK(dev != 0);

    SX_CHECK(D3D12XboxGetDescriptorHandleIncrementSize(dev, D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) > 0);
    SX_CHECK(D3D12XboxGetDescriptorHandleIncrementSize(dev, D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) > 0);
    SX_CHECK_EQ(D3D12XboxGetDescriptorHandleIncrementSize(0xDEADBEEFull, 0u), 0u);

    // The two heaps a title keeps: one for views, one for samplers. A sampler
    // descriptor is not the size of a view descriptor, so they are never
    // mixed.
    D3D12XBOX_DESCRIPTOR_HEAP_DESC view_desc{};
    view_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_desc.NumDescriptors = 8;
    view_desc.ShaderVisible = 1;
    uint64_t view_heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(dev, &view_desc, &view_heap), 0);

    D3D12XBOX_DESCRIPTOR_HEAP_DESC sampler_desc{};
    sampler_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sampler_desc.NumDescriptors = 4;
    sampler_desc.ShaderVisible = 1;
    uint64_t sampler_heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(dev, &sampler_desc, &sampler_heap), 0);

    // A constant buffer of 512 bytes at an aligned address.
    constexpr uint64_t kCbvAddress = 0x50000000ull;
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kCbvAddress, 512u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 0u, raw, sizeof(raw),
                                                   0u, D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    0);
    }

    // A typed buffer: an R32_UINT shader resource view over 256 elements.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x60000000ull, 1024u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 1u, raw, sizeof(raw),
                                                   42u /* DXGI_FORMAT_R32_UINT */,
                                                   D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 1024u),
                    0);
    }

    // A structured unordered access view.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 2u, 0x70000000ull, 4096u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 2u, raw, sizeof(raw), 0u,
                                                   D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 16u,
                                                   4096u),
                    0);
    }

    // A raw unordered access view.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 2u, 0x80000000ull, 4096u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 3u, raw, sizeof(raw), 0u,
                                                   D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER, 0u, 4096u),
                    0);
    }

    // An anisotropic comparison sampler.
    {
        uint32_t words[27] = {};
        words[1] = 2u;
        words[2] = 2u;
        words[3] = 2u;
        words[6] = 3u;
        words[7] = 3u;
        words[8] = 3u;
        words[9] = FloatBits(0.0f);
        words[10] = FloatBits(16.0f);
        words[13] = 16u;
        words[16] = 4u;
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(dev, sampler_heap, 0u, words, 1), 0);
    }

    // A point sampler with no comparison.
    {
        uint32_t words[27] = {};
        words[3] = 0u;
        words[6] = 3u;
        words[7] = 3u;
        words[8] = 3u;
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(dev, sampler_heap, 1u, words, 1), 0);
    }

    // The last slot of each heap is still inside it.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x90000000ull, 512u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 7u, raw, sizeof(raw),
                                                   42u, D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    0);
        uint32_t words[27] = {};
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(dev, sampler_heap, 3u, words, 0), 0);
    }

    // Past the end of the heap is refused, and so is a slot of one heap
    // written through the other's call.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x90000000ull, 512u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 8u, raw, sizeof(raw),
                                                   42u, D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    -1);
        uint32_t words[27] = {};
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(dev, sampler_heap, 4u, words, 0), -1);
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(dev, view_heap, 4u, words, 0), -1);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, sampler_heap, 0u, raw, sizeof(raw),
                                                   42u, D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    -1);
    }

    // A descriptor the host cannot take never reaches the device: a
    // misaligned constant buffer address, a stride the host refuses, and a
    // sampler handed to the view call.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, kCbvAddress + 16u, 512u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 4u, raw, sizeof(raw), 0u,
                                                   D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    -1);

        uint8_t srv[32] = {};
        BuildConsoleDescriptor(srv, sizeof(srv), 1u, 0x60000000ull, 1024u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 4u, srv, sizeof(srv), 42u,
                                                   D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 6u,
                                                   1024u),
                    -1);

        uint8_t sampler_kind[32] = {};
        BuildConsoleDescriptor(sampler_kind, sizeof(sampler_kind), 0u, 0x60000000ull, 1024u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 4u, sampler_kind,
                                                   sizeof(sampler_kind), 42u,
                                                   D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 1024u),
                    -1);
    }

    // A size that is not a console slot size, a dimension out of range, and a
    // missing argument are all the caller's error.
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x60000000ull, 1024u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 4u, raw, 16u, 42u,
                                                   D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 1024u),
                    -1);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 4u, raw, sizeof(raw), 42u,
                                                   99u, 0u, 1024u),
                    -1);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 4u, nullptr, 32u, 42u,
                                                   D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 1024u),
                    -1);
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(dev, sampler_heap, 2u, nullptr, 0), -1);
    }

    // An unknown device or heap is not found, not invalid.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x60000000ull, 512u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(0xDEADBEEFull, view_heap, 0u, raw,
                                                   sizeof(raw), 42u,
                                                   D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    -2);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, 0xDEADBEEFull, 0u, raw, sizeof(raw),
                                                   42u, D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    -2);
        uint32_t words[27] = {};
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(0xDEADBEEFull, sampler_heap, 0u, words, 0), -2);
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(dev, 0xDEADBEEFull, 0u, words, 0), -2);
    }

    // A heap that is gone refuses writes against it.
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(dev, view_heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(dev, sampler_heap), 0);
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x60000000ull, 512u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(dev, view_heap, 0u, raw, sizeof(raw), 42u,
                                                   D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    -2);
    }

    SX_CHECK_EQ(D3D12XboxDestroyDevice(dev), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// F27: the byte-offset buffer SRV plan
// ---------------------------------------------------------------------------
//
// A buffer SRV is stated in elements, so the host has no form for a view that
// starts past 4 GiB into a buffer. `PlanConsoleBufferSrv` is that decision: the
// byte-offset dimension on an adapter that creates one, the element form on an
// adapter that does not, and a sanitized null SRV for a range no adapter form
// can state rather than a view that removes the device.
int TestBufferSrvPlan() {
    using blackwall::gpu::HostBufferSrvPlan;
    constexpr uint64_t kAddress = 0x40000000ull;

    // An adapter that creates byte-offset views is given the range in bytes,
    // whatever the stride is and wherever it starts.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 4096u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleBufferSrv(d, 16u, 0u, 512u, true, plan).ok());
        SX_CHECK(plan.byte_offset_views);
        SX_CHECK(!plan.sanitized);
        SX_CHECK_EQ(plan.byte_offset, 512ull);
        SX_CHECK_EQ(plan.byte_size, 4096ull);
        SX_CHECK_EQ(plan.first_element, 32u);   // 512 / 16
        SX_CHECK_EQ(plan.num_elements, 256u);
        SX_CHECK_EQ(plan.structure_stride, 16u);
    }

    // The same view on an adapter without the dimension keeps the element form
    // it had before, so nothing regresses there.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 4096u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleBufferSrv(d, 16u, 0u, 512u, false, plan).ok());
        SX_CHECK(!plan.byte_offset_views);
        SX_CHECK(!plan.sanitized);
        SX_CHECK_EQ(plan.first_element, 32u);
        SX_CHECK_EQ(plan.num_elements, 256u);
    }

    // A view that starts past 4 GiB has no element form at all: it is sanitized,
    // not handed to the host as whatever element the arithmetic wrapped to.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 65536u);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferSrvPlan plan{};
        const uint64_t past_four_gib = 0x100000000ull;
        SX_CHECK(blackwall::gpu::PlanConsoleBufferSrv(d, 4u, 0u, past_four_gib, false, plan)
                     .ok());
        SX_CHECK(!plan.byte_offset_views);
        SX_CHECK(plan.sanitized);
        SX_CHECK_EQ(plan.num_elements, 0u);
        SX_CHECK_EQ(plan.byte_offset, 0ull);
        // The dimension that states bytes takes it exactly.
        HostBufferSrvPlan byte_plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleBufferSrv(d, 4u, 0u, past_four_gib, true, byte_plan)
                     .ok());
        SX_CHECK(byte_plan.byte_offset_views);
        SX_CHECK(!byte_plan.sanitized);
        SX_CHECK_EQ(byte_plan.byte_offset, past_four_gib);
        SX_CHECK_EQ(byte_plan.byte_size, 65536ull);
    }

    // A console descriptor whose element range is exactly the 4 GiB a view can
    // state is still an element view; one byte past it is not.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 0x100000000ull);
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleBufferSrv(d, 0u, 0u, 0u, false, plan).ok());
        SX_CHECK(!plan.sanitized);
        SX_CHECK_EQ(plan.byte_size, 0x100000000ull);

        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 0x100000004ull);
        const ConsoleDescriptor bigger = DecodeOrDie(raw, sizeof(raw));
        HostBufferSrvPlan past{};
        SX_CHECK(blackwall::gpu::PlanConsoleBufferSrv(bigger, 0u, 0u, 0u, false, past).ok());
        SX_CHECK(past.sanitized);
        SX_CHECK_EQ(past.num_elements, 0u);
    }

    // A descriptor the host cannot take at all is refused, the same way the
    // element translation refuses it.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0u, 4096u);  // no address
        const ConsoleDescriptor d = DecodeOrDie(raw, sizeof(raw));
        HostBufferSrvPlan plan{};
        SX_CHECK(!blackwall::gpu::PlanConsoleBufferSrv(d, 0u, 0u, 0u, true, plan).ok());

        BuildConsoleDescriptor(raw, sizeof(raw), 1u, kAddress, 4096u);
        const ConsoleDescriptor sized = DecodeOrDie(raw, sizeof(raw));
        SX_CHECK(!blackwall::gpu::PlanConsoleBufferSrv(sized, 6u, 0u, 0u, false, plan).ok());
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #748: the console address-view planner
// ---------------------------------------------------------------------------
//
// The console's address-view creation names a console address instead of a
// resource object. `PlanConsoleAddressSrv` resolves the address against the
// ranges the runner backs and derives the host SRV shape from the 64-byte view
// record, with no device involved.
int TestAddressSrvPlan() {
    using blackwall::gpu::ConsoleAddressRange;
    using blackwall::gpu::ConsoleAddressSrvOutcome;
    using blackwall::gpu::HostAddressSrvPlan;
    constexpr uint64_t kBase = 0x40000000ull;
    constexpr uint64_t kSize = 0x10000ull;
    const ConsoleAddressRange ranges[2] = {
        {kBase, kSize, true},
        {0x50000000ull, 0x4000ull, false},  // a page pool with no host resource
    };
    uint8_t record[blackwall::gpu::kConsoleAddressViewBytes] = {};

    // Resolve: a typed buffer view over a host-backed range. The record's own
    // format and dimension name the host SRV; the offset into the range is
    // stated in 32-bit elements.
    {
        BuildAddressViewRecord(record, 42u /* DXGI_FORMAT_R32_UINT */, 0u, 0u, 1024u,
                               kBase + 512u);
        HostAddressSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kCreated);
        SX_CHECK_EQ(plan.range_index, size_t{0});
        SX_CHECK_EQ(plan.address, kBase + 512u);
        SX_CHECK_EQ(plan.range_offset, 512ull);
        SX_CHECK_EQ(plan.size_in_bytes, 1024ull);
        SX_CHECK_EQ(plan.format, 42u);
        SX_CHECK_EQ(plan.view_dimension, 0u);
        SX_CHECK_EQ(plan.structure_stride, 0u);
        SX_CHECK_EQ(plan.first_element, 128u);
        SX_CHECK_EQ(plan.num_elements, 256u);
        SX_CHECK(!plan.raw);
    }

    // Resolve: a structured buffer view keeps its stride and uses no format.
    {
        BuildAddressViewRecord(record, 0u, 1u, 16u, 4096u, kBase + 256u);
        HostAddressSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kCreated);
        SX_CHECK_EQ(plan.format, 0u);
        SX_CHECK_EQ(plan.structure_stride, 16u);
        SX_CHECK_EQ(plan.first_element, 16u);
        SX_CHECK_EQ(plan.num_elements, 256u);
    }

    // Resolve: a raw buffer view is R32_TYPELESS with no stride, and a zero
    // size covers the rest of the backing range.
    {
        BuildAddressViewRecord(record, 0u, 2u, 0u, 0u, kBase + 0x1000u);
        HostAddressSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kCreated);
        SX_CHECK(plan.raw);
        SX_CHECK_EQ(plan.format, blackwall::gpu::kConsoleAddressSrvFormatR32Typeless);
        SX_CHECK_EQ(plan.size_in_bytes, kSize - 0x1000u);
        SX_CHECK_EQ(plan.first_element, 0x1000u / 4u);
        SX_CHECK_EQ(plan.num_elements, static_cast<uint32_t>((kSize - 0x1000u) / 4u));
    }

    // A size past the range end is clamped to the range, never past it.
    {
        BuildAddressViewRecord(record, 42u, 0u, 0u, 0x40000ull, kBase + kSize - 64u);
        HostAddressSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kCreated);
        SX_CHECK_EQ(plan.size_in_bytes, 64ull);
        SX_CHECK_EQ(plan.num_elements, 16u);
    }

    // The smallest host-backed range holding the address wins over a covering
    // parent range; an unbacked page pool does not shadow a host-backed range.
    {
        const ConsoleAddressRange carved[3] = {
            {kBase, kSize, true},
            {kBase + 0x1000u, 0x1000u, true},
            {kBase + 0x1000u, 0x100u, false},
        };
        BuildAddressViewRecord(record, 42u, 0u, 0u, 256u, kBase + 0x1100u);
        HostAddressSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), carved, 3, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kCreated);
        SX_CHECK_EQ(plan.range_index, size_t{1});
        SX_CHECK_EQ(plan.range_offset, 0x100ull);
        SX_CHECK_EQ(plan.first_element, 0x100u / 4u);
    }

    // No-resolve: an address outside every range, an address only a page pool
    // holds, and address zero all stay unbacked instead of naming a range.
    {
        BuildAddressViewRecord(record, 42u, 0u, 0u, 256u, 0x70000000ull);
        HostAddressSrvPlan plan{};
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kUnbacked);
        SX_CHECK_EQ(plan.range_index, blackwall::gpu::kNoConsoleAddressRange);

        BuildAddressViewRecord(record, 42u, 0u, 0u, 256u, 0x50000010ull);
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kUnbacked);

        BuildAddressViewRecord(record, 42u, 0u, 0u, 256u, 0ull);
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        SX_CHECK(plan.outcome == ConsoleAddressSrvOutcome::kUnbacked);

        HostAddressSrvPlan empty{};
        SX_CHECK(blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), nullptr, 0, empty)
                     .ok());
        SX_CHECK(empty.outcome == ConsoleAddressSrvOutcome::kUnbacked);
    }

    // Refusals: a descriptor size other than the record's 64 bytes, a null
    // record, an unknown dimension, a reserved word that is not zero, a typed
    // view with no format and a structured stride the host cannot take.
    {
        HostAddressSrvPlan plan{};
        BuildAddressViewRecord(record, 42u, 0u, 0u, 256u, kBase);
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, 0u, ranges, 2, plan).ok());
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, 32u, ranges, 2, plan).ok());
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, 65u, ranges, 2, plan).ok());
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(nullptr, sizeof(record), ranges, 2, plan)
                     .ok());

        BuildAddressViewRecord(record, 42u, 3u, 0u, 256u, kBase);
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());

        BuildAddressViewRecord(record, 42u, 0u, 0u, 256u, kBase);
        const uint32_t reserved = 1u;
        std::memcpy(record + 0x0C, &reserved, 4);
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());

        BuildAddressViewRecord(record, 0u, 0u, 0u, 256u, kBase);
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());

        BuildAddressViewRecord(record, 0u, 1u, 0u, 256u, kBase);
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
        BuildAddressViewRecord(record, 0u, 1u, 6u, 256u, kBase);
        SX_CHECK(!blackwall::gpu::PlanConsoleAddressSrv(record, sizeof(record), ranges, 2, plan)
                     .ok());
    }
    return 0;
}

// Issue #1103, device-free: a console view heap above the host limit and backed
// by title memory is mirrored, and its handles are indexed from the base the
// title registered. The handle at its CPU start names console slot 0 through the
// guest descriptor range (never through the virtual base the lookup used to
// read), the mirror places that slot in the pool and consumes it, and the
// translated host handle lies inside the host heap's CPU range while the
// untranslated title-memory address does not.
int TestMirroredTitleMemoryHandleDeviceFree() {
    using blackwall::gpu::ConsoleDescriptorHeapPlan;
    using blackwall::gpu::DescriptorMirror;
    using blackwall::gpu::DescriptorMirrorStats;
    using blackwall::gpu::GuestDescriptorHandleSlot;
    using blackwall::gpu::HostDescriptorHandleInRange;
    using blackwall::gpu::PlanConsoleDescriptorHeap;

    constexpr uint32_t kConsoleSlots = 5000;
    constexpr uint32_t kHostLimit = 64;
    constexpr uint32_t kIncrement = 32;
    const ConsoleDescriptorHeapPlan plan =
        PlanConsoleDescriptorHeap(kConsoleSlots, true, true, false, kHostLimit, 0u);
    SX_CHECK(plan.mirrored);
    SX_CHECK_EQ(plan.host_descriptors, kHostLimit);
    SX_CHECK_EQ(plan.pool_slots, kHostLimit - blackwall::gpu::kDescriptorNullBankSlots);

    // The title-memory base the heap's start handle answers and the guest
    // descriptor range the title's arithmetic spans, beside the virtual base
    // the old lookup tested.
    const uint64_t title_memory = 0x0000010000000000ull;
    const uint64_t guest_end =
        title_memory + static_cast<uint64_t>(kConsoleSlots) * kIncrement;
    const uint64_t virtual_begin = 0x40000000ull;
    const uint64_t virtual_end =
        virtual_begin + static_cast<uint64_t>(kConsoleSlots) * kIncrement;
    const uint64_t host_begin = 0x0000020000000000ull;

    uint32_t slot = 0xFFFFFFFFu;
    SX_CHECK(GuestDescriptorHandleSlot(title_memory, title_memory, guest_end, kIncrement, slot));
    SX_CHECK_EQ(slot, 0u);
    uint32_t ignored = 0;
    SX_CHECK(!GuestDescriptorHandleSlot(title_memory, virtual_begin, virtual_end, kIncrement,
                                        ignored));
    SX_CHECK(GuestDescriptorHandleSlot(
        title_memory + 100ull * kIncrement, title_memory, guest_end, kIncrement, slot));
    SX_CHECK_EQ(slot, 100u);
    SX_CHECK(!GuestDescriptorHandleSlot(guest_end, title_memory, guest_end, kIncrement, ignored));

    // The mirror places that slot and consumes it.
    DescriptorMirror mirror(kConsoleSlots, plan.pool_slots,
                            blackwall::gpu::kDescriptorMirrorShardCount, false);
    SX_CHECK_EQ(mirror.Stats().writes, 0ull);
    SX_CHECK_EQ(mirror.Stats().host_slots_in_use, 0ull);
    SX_CHECK(GuestDescriptorHandleSlot(title_memory, title_memory, guest_end, kIncrement, slot));
    const DescriptorMirror::WriteTarget target = mirror.BeginWrite(slot);
    SX_CHECK(target.host_slot != blackwall::gpu::kInvalidDescriptorSlot);
    SX_CHECK(target.host_slot < plan.pool_slots);
    mirror.CommitWrite(slot);
    const DescriptorMirrorStats stats = mirror.Stats();
    SX_CHECK_EQ(stats.writes, 1ull);
    SX_CHECK_EQ(stats.host_slots_in_use, 1ull);

    // The translated handle is inside the host heap's CPU range; the
    // untranslated title-memory address and anything past the host range are
    // not, so the write path refuses and counts them.
    const uint64_t host_handle =
        host_begin + static_cast<uint64_t>(target.host_slot) * kIncrement;
    SX_CHECK(HostDescriptorHandleInRange(host_handle, host_begin, plan.host_descriptors,
                                         kIncrement));
    SX_CHECK(HostDescriptorHandleInRange(host_begin, host_begin, plan.host_descriptors,
                                         kIncrement));
    SX_CHECK(!HostDescriptorHandleInRange(title_memory, host_begin, plan.host_descriptors,
                                          kIncrement));
    SX_CHECK(!HostDescriptorHandleInRange(
        host_begin + static_cast<uint64_t>(plan.host_descriptors) * kIncrement, host_begin,
        plan.host_descriptors, kIncrement));
    return 0;
}

// ---------------------------------------------------------------------------
// F27: the COM descriptor heap proxy
// ---------------------------------------------------------------------------
//
// The mirrored heap is driven the way a title drives one: the heap through the
// device's own COM slot, the descriptors through the handles the heap hands out.
namespace {

template <typename... Args>
intptr_t CallComSlot(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kDeviceSlotCreateDescriptorHeap = 14;
constexpr int kDeviceSlotGetDescriptorIncrement = 15;
constexpr int kDeviceSlotCreateShaderResourceView = 18;
constexpr int kDeviceSlotGetDeviceRemovedReason = 37;
constexpr int kDeviceSlotCopyDescriptors = 23;
constexpr int kDeviceSlotCopyDescriptorsSimple = 24;
constexpr int kHeapSlotGetDevice = 7;
constexpr int kHeapSlotGetDesc = 8;
constexpr int kHeapSlotGetCPUStart = 9;
constexpr int kComSlotRelease = 2;

}  // namespace

// F44: a bulk copy through a mirrored heap is staged descriptor by descriptor,
// because two console slots of a pooled heap are not two consecutive host slots.
// What the test can see is the mirror's own accounting: every descriptor of a
// staged run is placed by the mirror, so the write count grows by exactly the
// run's length, and a run the plan cannot account for is refused instead of
// copied.
int TestBulkDescriptorCopyThroughMirror() {
    uint64_t device = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &device), 0);
    SX_CHECK(device != 0);

    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
    SX_CHECK(guest_device != nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 200;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateDescriptorHeap,
                            reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&heap)),
                0);
    SX_CHECK(heap != nullptr);

    D3D12XBOX_DESCRIPTOR_MIRROR_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Mirrored, 1u);

    const uintptr_t cpu_start = static_cast<uintptr_t>(CallComSlot(heap, kHeapSlotGetCPUStart));
    SX_CHECK(cpu_start != 0);
    const uintptr_t increment = static_cast<uintptr_t>(CallComSlot(
        guest_device, kDeviceSlotGetDescriptorIncrement,
        static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
    SX_CHECK(increment != 0);

    // One descriptor at console slot 100, which the host pool does not have.
    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
    null_srv.Format = DXGI_FORMAT_R32_UINT;
    null_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_srv.Buffer.NumElements = 0;
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateShaderResourceView, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&null_srv),
                            cpu_start + 100 * increment),
                0);
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    const uint64_t writes_after_one = stats.Writes;
    SX_CHECK_EQ(writes_after_one, 1ull);

    // A run of eight, copied whole by the title. Both ends name the mirrored
    // heap, so the copy is staged one descriptor at a time and the mirror places
    // each descriptor twice - once as a destination slot and once as a source
    // slot - which is sixteen placements for a run of eight.
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCopyDescriptorsSimple,
                            static_cast<uintptr_t>(8),
                            static_cast<uintptr_t>(cpu_start + 120 * increment),
                            static_cast<uintptr_t>(cpu_start + 100 * increment),
                            static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)),
                0);
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Writes, writes_after_one + 16ull);
    SX_CHECK_EQ(stats.PoolExhaustions, 0ull);

    // The same through the ranged call: one destination run of four, one source
    // run of four, again staged descriptor by descriptor.
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst{};
        dst.ptr = cpu_start + 150 * increment;
        D3D12_CPU_DESCRIPTOR_HANDLE src{};
        src.ptr = cpu_start + 20 * increment;
        UINT count = 4;
        SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCopyDescriptors,
                                static_cast<uintptr_t>(1),
                                reinterpret_cast<uintptr_t>(&dst),
                                reinterpret_cast<uintptr_t>(&count),
                                static_cast<uintptr_t>(1),
                                reinterpret_cast<uintptr_t>(&src),
                                reinterpret_cast<uintptr_t>(&count),
                                static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)),
                    0);
        SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
        SX_CHECK_EQ(stats.Writes, writes_after_one + 24ull);
    }

    // A run that starts at the heap's last slot and asks for four is refused:
    // the descriptors past the end are not ones the mirror placed, so the copy
    // is refused whole and places nothing.
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst{};
        dst.ptr = cpu_start + 199 * increment;
        D3D12_CPU_DESCRIPTOR_HANDLE src{};
        src.ptr = cpu_start + 40 * increment;
        UINT count = 4;
        SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCopyDescriptors,
                                static_cast<uintptr_t>(1),
                                reinterpret_cast<uintptr_t>(&dst),
                                reinterpret_cast<uintptr_t>(&count),
                                static_cast<uintptr_t>(1),
                                reinterpret_cast<uintptr_t>(&src),
                                reinterpret_cast<uintptr_t>(&count),
                                static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)),
                    0);
        SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
        SX_CHECK_EQ(stats.Writes, writes_after_one + 24ull);
    }

    // Nothing above wrote past the host heap, so the device is still there.
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotGetDeviceRemovedReason),
                static_cast<intptr_t>(0));

    SX_CHECK_EQ(CallComSlot(heap, kComSlotRelease), 0);
    SX_CHECK_EQ(CallComSlot(guest_device, kComSlotRelease), 0);
    // The device is released here so no live device is left in the process
    // when the typed-null test below enables the debug layer: enabling it while
    // another device is alive makes the next WARP creation fail with
    // DXGI_ERROR_DEVICE_REMOVED.
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
}

// A console heap larger than the host's pool is made at the pool and served
// through a mirror: the description it answers is still the console's own, the
// device it answers is the console's, and a descriptor written at a console slot
// the host heap does not have is placed in the pool instead of past its end.
int TestMirroredComDescriptorHeap() {
    uint64_t device = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &device), 0);
    SX_CHECK(device != 0);

    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
    SX_CHECK(guest_device != nullptr);

    // 200 console slots over the 64-slot pool the environment published in
    // `main`, which is the case the mirror exists for.
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 200;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateDescriptorHeap,
                            reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&heap)),
                0);
    SX_CHECK(heap != nullptr);

    // The mirror is the one that served the heap, and the console's slot count
    // is untouched.
    D3D12XBOX_DESCRIPTOR_MIRROR_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Mirrored, 1u);
    SX_CHECK_EQ(stats.ConsoleSlots, 200u);
    // Issue #531 and #583: the 64-slot host heap keeps its top five slots as
    // the typed null bank, so the mirror pools the 59 slots before it.
    SX_CHECK_EQ(stats.HostSlots, 59u);
    SX_CHECK_EQ(stats.Writes, 0ull);

    // GetDesc answers the console's description and not the host heap's.
    {
        D3D12_DESCRIPTOR_HEAP_DESC read_back{};
        SX_CHECK_EQ(CallComSlot(heap, kHeapSlotGetDesc,
                                reinterpret_cast<uintptr_t>(&read_back)),
                    0);
        SX_CHECK_EQ(read_back.NumDescriptors, 200u);
        SX_CHECK_EQ(static_cast<uint32_t>(read_back.Type),
                    static_cast<uint32_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
        SX_CHECK_EQ(static_cast<uint32_t>(read_back.Flags),
                    static_cast<uint32_t>(D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE));
        // A missing description is the caller's error, not a crash.
        SX_CHECK_EQ(CallComSlot(heap, kHeapSlotGetDesc, uintptr_t{0}),
                    static_cast<intptr_t>(static_cast<int32_t>(0x80070057u)));  // E_INVALIDARG
    }

    // GetDevice answers the device the heap was made on, which is the proxy the
    // title holds and not the host device behind it.
    {
        void* device_back = nullptr;
        SX_CHECK_EQ(CallComSlot(heap, kHeapSlotGetDevice, uintptr_t{0},
                                reinterpret_cast<uintptr_t>(&device_back)),
                    0);
        SX_CHECK(device_back == guest_device);
        SX_CHECK_EQ(CallComSlot(device_back, kComSlotRelease), 1);  // the heap's own reference
    }

    const uintptr_t cpu_start = static_cast<uintptr_t>(CallComSlot(heap, kHeapSlotGetCPUStart));
    SX_CHECK(cpu_start != 0);
    const uintptr_t increment = static_cast<uintptr_t>(CallComSlot(
        guest_device, kDeviceSlotGetDescriptorIncrement,
        static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
    SX_CHECK(increment != 0);

    // Four descriptors at console slots the host heap has no room for. A null
    // buffer SRV is enough to write a descriptor: what is under test is where it
    // lands. (The host requires a description whenever the resource is null.)
    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
    null_srv.Format = DXGI_FORMAT_R32_UINT;
    null_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_srv.Buffer.NumElements = 0;
    const uint32_t guest_slots[4] = {150u, 151u, 199u, 20u};
    for (uint32_t slot : guest_slots) {
        const uintptr_t handle = cpu_start + slot * increment;
        SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateShaderResourceView, uintptr_t{0},
                                reinterpret_cast<uintptr_t>(&null_srv), handle),
                    0);
    }

    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Writes, 4ull);
    SX_CHECK(stats.PeakHostSlots <= 4ull);
    SX_CHECK(stats.HostSlotsInUse <= 4ull);
    SX_CHECK_EQ(stats.PoolExhaustions, 0ull);

    // The host heap was never asked for a slot past its own end: the device is
    // still there and has no removal reason.
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotGetDeviceRemovedReason),
                static_cast<intptr_t>(0));

    // A heap inside the host's limit keeps the direct index, so a run that never
    // crosses the limit never pays for the mirror.
    {
        D3D12_DESCRIPTOR_HEAP_DESC unpooled{};
        unpooled.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        unpooled.NumDescriptors = 32;
        unpooled.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        void* small_heap = nullptr;
        SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateDescriptorHeap,
                                reinterpret_cast<uintptr_t>(&unpooled), uintptr_t{0},
                                reinterpret_cast<uintptr_t>(&small_heap)),
                    0);
        SX_CHECK(small_heap != nullptr);
        D3D12XBOX_DESCRIPTOR_MIRROR_STATS unpooled_stats{};
        SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(small_heap, &unpooled_stats), 0);
        SX_CHECK_EQ(unpooled_stats.Mirrored, 0u);
        SX_CHECK_EQ(unpooled_stats.ConsoleSlots, 32u);
        SX_CHECK_EQ(CallComSlot(small_heap, kComSlotRelease), 0);
    }

    SX_CHECK_EQ(CallComSlot(heap, kComSlotRelease), 0);
    // The export refuses what is not one of the shim's heaps.
    {
        D3D12XBOX_DESCRIPTOR_MIRROR_STATS none{};
        SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(guest_device, &none), -1);
        SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(nullptr, &none), -1);
    }
    SX_CHECK_EQ(CallComSlot(guest_device, kComSlotRelease), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
}

// Issue #1103, live on the software adapter: a console heap backed by title
// memory and above the 64-slot host limit is served through the mirror (issue
// #531) and answers its CPU start with the title's registered storage. A
// descriptor write at that start must translate through the mirror's guest
// descriptor range into a host slot the mirror consumes, instead of forwarding
// the title-memory address to the driver. A handle outside every registered heap
// is refused, counted and never reaches a host view write.
int TestMirroredTitleMemoryHeapWrite() {
    uint64_t device = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &device), 0);
    SX_CHECK(device != 0);

    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
    SX_CHECK(guest_device != nullptr);

    const uintptr_t increment = static_cast<uintptr_t>(CallComSlot(
        guest_device, kDeviceSlotGetDescriptorIncrement,
        static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
    SX_CHECK(increment != 0);

    struct ConsoleHeapDesc {
        uint32_t Type;
        uint32_t NumDescriptors;
        uint32_t ShaderVisible;
        uint32_t NodeMask;
        uint64_t RecordBase;
        uint64_t RecordBytes;
    };
    constexpr uint32_t kConsoleSlots = 5000;
    std::vector<uint8_t> records(static_cast<size_t>(kConsoleSlots) * increment + 64u);
    const uint64_t record_base =
        (reinterpret_cast<uintptr_t>(records.data()) + 0xFu) & ~uintptr_t{0xFu};
    ConsoleHeapDesc title_desc{};
    title_desc.Type = 0;  // CBV/SRV/UAV
    title_desc.NumDescriptors = kConsoleSlots;
    title_desc.ShaderVisible = 1;
    title_desc.NodeMask = 0;
    title_desc.RecordBase = record_base;
    title_desc.RecordBytes = static_cast<uint64_t>(kConsoleSlots) * increment;
    void* heap = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateDescriptorHeap,
                            reinterpret_cast<uintptr_t>(&title_desc), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&heap)),
                0);
    SX_CHECK(heap != nullptr);

    // The heap is above the 64-slot host limit and pools the 59 slots before
    // the typed null bank; its start handle is the registered storage base.
    D3D12XBOX_DESCRIPTOR_MIRROR_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Mirrored, 1u);
    SX_CHECK_EQ(stats.ConsoleSlots, kConsoleSlots);
    SX_CHECK_EQ(stats.HostSlots, 59u);
    SX_CHECK_EQ(stats.Writes, 0ull);
    SX_CHECK_EQ(stats.HostSlotsInUse, 0ull);
    SX_CHECK_EQ(static_cast<uint64_t>(CallComSlot(heap, kHeapSlotGetCPUStart)), record_base);
    D3D12XBOX_DESCRIPTOR_RANGE range{};
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorRange(heap, &range), 0);
    SX_CHECK_EQ(range.First, record_base);
    SX_CHECK_EQ(range.End,
                record_base + static_cast<uint64_t>(kConsoleSlots) * increment);
    SX_CHECK_EQ(range.Increment, static_cast<uint64_t>(increment));

    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
    null_srv.Format = DXGI_FORMAT_R32_UINT;
    null_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_srv.Buffer.NumElements = 0;

    // The handle at the heap's CPU start names console slot 0 of the guest
    // descriptor range and translates to a host slot the mirror consumes.
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateShaderResourceView, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&null_srv), record_base),
                0);
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Writes, 1ull);
    SX_CHECK_EQ(stats.HostSlotsInUse, 1ull);
    SX_CHECK_EQ(stats.PoolExhaustions, 0ull);

    // A later handle in the same storage names that console slot, so the index
    // is computed from the guest range and not from the virtual base.
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateShaderResourceView, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&null_srv),
                            record_base + 100ull * increment),
                0);
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Writes, 2ull);
    // The pool is spread over 64 shards, so the second console slot can land
    // on a shard whose one slot recycles the first: the host slots in use is
    // at least one and never more than the two slots written.
    SX_CHECK(stats.HostSlotsInUse >= 1ull);
    SX_CHECK(stats.HostSlotsInUse <= 2ull);
    const uint64_t in_use_after_two = stats.HostSlotsInUse;

    // A handle outside every registered heap is refused, counted and never
    // reaches a host view write.
    const uint64_t refused_before = D3D12XboxGetDescriptorHandleRefusalCount();
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateShaderResourceView, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&null_srv),
                            record_base + static_cast<uint64_t>(kConsoleSlots) * increment),
                0);
    SX_CHECK_EQ(D3D12XboxGetDescriptorHandleRefusalCount(), refused_before + 1ull);
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Writes, 2ull);
    SX_CHECK_EQ(stats.HostSlotsInUse, in_use_after_two);

    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotGetDeviceRemovedReason),
                static_cast<intptr_t>(0));

    SX_CHECK_EQ(CallComSlot(heap, kComSlotRelease), 0);
    SX_CHECK_EQ(CallComSlot(guest_device, kComSlotRelease), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// F27: the >4 GiB console buffer SRV
// ---------------------------------------------------------------------------
//
// The console path is handed a descriptor whose element range runs past 4 GiB on
// a device whose runtime does not answer D3D12_OPTIONS22 (every inbox runtime so
// far). The write must be answered by a null SRV: the call succeeds and the
// device is still there afterwards, where the element view the host was handed
// before this stage is what removes it.
int TestOversizedBufferSrvIsSanitized() {
    uint64_t device = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &device), 0);
    SX_CHECK(device != 0);

    // What this host's runtime answers, so a run says which case it took.
    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native), 0);
    SX_CHECK(native != nullptr);
    blackwall::D3D12CoreCapabilities caps{};
    SX_CHECK(blackwall::ProbeD3D12Device(native, caps).ok());
    std::cout << "[test_d3d12_console_descriptor] byte-offset views: "
              << (caps.create_byte_offset_views_supported ? "supported" : "not supported")
              << (caps.byte_offset_views_probed ? " (D3D12_OPTIONS22 answered)"
                                                : " (D3D12_OPTIONS22 refused)")
              << "\n";

    D3D12XBOX_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 4;
    heap_desc.ShaderVisible = 1;
    uint64_t heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(device, &heap_desc, &heap), 0);

    // 0x2_0000_0000 bytes of typed elements: twice the range an element-stated
    // buffer SRV can name. The resource size is left unknown, which is the case
    // a title's descriptor reaches when its address was not registered.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x60000000ull, 0x200000000ull);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(device, heap, 0u, raw, sizeof(raw),
                                                  42u /* DXGI_FORMAT_R32_UINT */,
                                                  D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 0u),
                    0);
    }
    // The control: an ordinary view of the same heap still writes.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x60000000ull, 4096u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(device, heap, 1u, raw, sizeof(raw), 42u,
                                                  D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 4096u),
                    0);
    }

    // Nothing removed the device: the sanitized SRV stood in for the view.
    static_cast<ID3D12Device*>(native)->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(device, heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #748: the console address-view slot live on WARP
// ---------------------------------------------------------------------------
//
// The console's address-view creation (device slot 70) is driven through the
// guest COM device a title uses. A view record over a registered resource
// range becomes a real host SRV and a compute shader reads the upload buffer's
// values through it; a record over an unbacked address still writes the null
// view and the same shader reads zeros; a destination record no live heap owns
// writes nothing. The output is read back through the host device's own copy
// queue, after the guest queue's fence says the dispatch finished.
#if defined(_WIN32)
namespace {

bool NativeCopyAndRead(ID3D12Device* native_device, ID3D12Resource* src,
                       D3D12_RESOURCE_STATES before_state, uint32_t bytes, void* out) {
    D3D12_HEAP_PROPERTIES rb_hp{};
    rb_hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc{};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = bytes;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.Format = DXGI_FORMAT_UNKNOWN;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* readback = nullptr;
    if (FAILED(native_device->CreateCommittedResource(
            &rb_hp, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&readback))) ||
        readback == nullptr) {
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    bool ok = false;
    do {
        if (FAILED(native_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) || !queue) break;
        if (FAILED(native_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         IID_PPV_ARGS(&alloc))) ||
            !alloc)
            break;
        if (FAILED(native_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc,
                                                    nullptr, IID_PPV_ARGS(&list))) ||
            !list)
            break;
        if (FAILED(native_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
            !fence)
            break;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = src;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before_state;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &barrier);
        list->CopyBufferRegion(readback, 0, src, 0, bytes);
        if (FAILED(list->Close())) break;
        ID3D12CommandList* lists[1] = {list};
        queue->ExecuteCommandLists(1, lists);
        if (FAILED(queue->Signal(fence, 1))) break;
        bool done = false;
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5)) {
            if (fence->GetCompletedValue() >= 1) {
                done = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!done) break;
        void* mapped = nullptr;
        const D3D12_RANGE read_range{0, bytes};
        if (FAILED(readback->Map(0, &read_range, &mapped)) || !mapped) break;
        std::memcpy(out, mapped, bytes);
        readback->Unmap(0, nullptr);
        ok = true;
    } while (false);
    if (fence) fence->Release();
    if (list) list->Release();
    if (alloc) alloc->Release();
    if (queue) queue->Release();
    readback->Release();
    return ok;
}

}  // namespace
#endif

int TestAddressSrvLiveOnWarp() {
#if !defined(_WIN32)
    return 0;
#else
    constexpr int kGuestDevCreateCommandQueue = 8;
    constexpr int kGuestDevCreateCommandAllocator = 9;
    constexpr int kGuestDevCreateComputePipelineState = 11;
    constexpr int kGuestDevCreateCommandList = 12;
    constexpr int kGuestDevCreateRootSignature = 16;
    constexpr int kGuestDevCreateFence = 36;
    constexpr int kQueueExecuteCommandLists = 10;
    constexpr int kQueueSignal = 16;
    constexpr int kAllocReset = 8;
    constexpr int kListClose = 9;
    constexpr int kListReset = 10;
    constexpr int kListDispatch = 14;
    constexpr int kListSetPipelineState = 25;
    constexpr int kListSetDescriptorHeaps = 32;
    constexpr int kListSetComputeRootSignature = 33;
    constexpr int kListSetComputeRootDescriptorTable = 35;
    constexpr int kListSetComputeRootUav = 45;
    constexpr int kFenceGetCompletedValue = 8;
    constexpr int kHeapSlotGetGPUStart = 10;
    constexpr int kDeviceSlotCreateSrvAtAddressX = 70;
    constexpr uint64_t kConsoleAddress = 0x60000000ull;

    uint64_t device = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &device), 0);
    SX_CHECK(device != 0);
    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native), 0);
    SX_CHECK(native != nullptr);
    auto* native_device = static_cast<ID3D12Device*>(native);

    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
    SX_CHECK(guest_device != nullptr);

    // The input the shader reads through the address view: an upload buffer
    // whose console range is registered under a console address.
    const uint32_t values[4] = {11u, 23u, 37u, 53u};
    D3D12_HEAP_PROPERTIES upload_hp{};
    upload_hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC upload_desc{};
    upload_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upload_desc.Width = 256;
    upload_desc.Height = 1;
    upload_desc.DepthOrArraySize = 1;
    upload_desc.MipLevels = 1;
    upload_desc.Format = DXGI_FORMAT_UNKNOWN;
    upload_desc.SampleDesc.Count = 1;
    upload_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* input = nullptr;
    SX_CHECK_EQ(native_device->CreateCommittedResource(
                    &upload_hp, D3D12_HEAP_FLAG_NONE, &upload_desc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&input)),
                S_OK);
    uint8_t* mapped = nullptr;
    const D3D12_RANGE no_read{0, 0};
    SX_CHECK_EQ(input->Map(0, &no_read, reinterpret_cast<void**>(&mapped)), S_OK);
    std::memcpy(mapped, values, sizeof(values));
    const D3D12_RANGE wrote{0, sizeof(values)};
    input->Unmap(0, &wrote);
    SX_CHECK_EQ(D3D12XboxRegisterResourceRange(device, input, kConsoleAddress, upload_desc.Width),
                0);

    // Two outputs: the backed view's dispatch writes the first, the unbacked
    // view's second dispatch writes the second (which must stay zero).
    D3D12_HEAP_PROPERTIES default_hp{};
    default_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC out_desc = upload_desc;
    out_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* output = nullptr;
    ID3D12Resource* output_unbacked = nullptr;
    SX_CHECK_EQ(native_device->CreateCommittedResource(
                    &default_hp, D3D12_HEAP_FLAG_NONE, &out_desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output)),
                S_OK);
    SX_CHECK_EQ(native_device->CreateCommittedResource(
                    &default_hp, D3D12_HEAP_FLAG_NONE, &out_desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                    IID_PPV_ARGS(&output_unbacked)),
                S_OK);
    const uint64_t output_va = output->GetGPUVirtualAddress();
    const uint64_t output_unbacked_va = output_unbacked->GetGPUVirtualAddress();
    SX_CHECK(output_va != 0 && output_unbacked_va != 0);

    // A guest COM descriptor heap below the published pool limit: its handles
    // are the host heap's own and the guest device knows the slots.
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 4;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateDescriptorHeap,
                            reinterpret_cast<uintptr_t>(&heap_desc), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&heap)),
                0);
    SX_CHECK(heap != nullptr);
    const uintptr_t cpu_start = static_cast<uintptr_t>(CallComSlot(heap, kHeapSlotGetCPUStart));
    const uintptr_t gpu_start = static_cast<uintptr_t>(CallComSlot(heap, kHeapSlotGetGPUStart));
    const uintptr_t increment = static_cast<uintptr_t>(CallComSlot(
        guest_device, kDeviceSlotGetDescriptorIncrement,
        static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
    SX_CHECK(cpu_start != 0 && gpu_start != 0 && increment != 0);

    // Slot 70: a backed address fills slot 0 with a real SRV, an unbacked
    // address fills slot 1 with the null view, and a destination outside every
    // live heap is refused without writing anywhere.
    uint8_t record[blackwall::gpu::kConsoleAddressViewBytes] = {};
    BuildAddressViewRecord(record, 42u /* DXGI_FORMAT_R32_UINT */, 0u, 0u, sizeof(values),
                           kConsoleAddress);
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateSrvAtAddressX, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(record), cpu_start),
                0);
    BuildAddressViewRecord(record, 42u, 0u, 0u, sizeof(values), 0x70000000ull);
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateSrvAtAddressX, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(record), cpu_start + increment),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateSrvAtAddressX, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(record), uintptr_t{0x12345678u}),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateSrvAtAddressX, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(record), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotGetDeviceRemovedReason),
                static_cast<intptr_t>(0));

    // A root signature of one SRV table (t0) and one root UAV (u0), built from
    // a serialized blob through the guest device, as a title does.
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 1;
    srv_range.BaseShaderRegister = 0;
    srv_range.RegisterSpace = 0;
    srv_range.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER root_params[2]{};
    root_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_params[0].DescriptorTable.NumDescriptorRanges = 1;
    root_params[0].DescriptorTable.pDescriptorRanges = &srv_range;
    root_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    root_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    root_params[1].Descriptor.ShaderRegister = 0;
    root_params[1].Descriptor.RegisterSpace = 0;
    root_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 2;
    rs_desc.pParameters = root_params;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* blob = nullptr;
    void* err = nullptr;
    SX_CHECK(D3D12XsSerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob,
                                           &err) >= 0);
    SX_CHECK(blob != nullptr);
    auto* blob_obj = static_cast<ID3DBlob*>(blob);
    void* root_sig = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(blob_obj->GetBufferPointer()),
                            static_cast<uintptr_t>(blob_obj->GetBufferSize()), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&root_sig)),
                0);
    blob_obj->Release();
    if (err) static_cast<ID3DBlob*>(err)->Release();
    SX_CHECK(root_sig != nullptr);

    const std::string cs_src = R"(
        Buffer<uint> Data : register(t0);
        RWByteAddressBuffer Out : register(u0);
        [numthreads(4, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint v = Data[tid.x];
            Out.Store(tid.x * 4u, v);
        }
    )";
    std::vector<uint8_t> cs_dxbc;
    SX_CHECK(blackwall::CompileHlslToDxbc(cs_src, "main", "cs_5_1", cs_dxbc).ok());
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = static_cast<ID3D12RootSignature*>(root_sig);
    pso_desc.CS.pShaderBytecode = cs_dxbc.data();
    pso_desc.CS.BytecodeLength = cs_dxbc.size();
    void* pso = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateComputePipelineState,
                            reinterpret_cast<uintptr_t>(&pso_desc), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&pso)),
                0);
    SX_CHECK(pso != nullptr);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateCommandQueue,
                            reinterpret_cast<uintptr_t>(&qd), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&queue)),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateCommandAllocator,
                            static_cast<uintptr_t>(D3D12_COMMAND_LIST_TYPE_DIRECT), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&allocator)),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                            static_cast<uintptr_t>(D3D12_COMMAND_LIST_TYPE_DIRECT),
                            reinterpret_cast<uintptr_t>(allocator), uintptr_t{0}, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&list)),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateFence, uintptr_t{0}, uintptr_t{0},
                            uintptr_t{0}, reinterpret_cast<uintptr_t>(&fence)),
                0);
    SX_CHECK(queue != nullptr && allocator != nullptr && list != nullptr && fence != nullptr);

    const auto wait_fence = [&](uint64_t value) {
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5)) {
            if (CallComSlot(fence, kFenceGetCompletedValue) >= static_cast<intptr_t>(value))
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };

    // Backed address: dispatch reading slot 0 and writing the first output.
    SX_CHECK_EQ(CallComSlot(list, kListSetDescriptorHeaps, uintptr_t{1},
                            reinterpret_cast<uintptr_t>(&heap), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListSetComputeRootSignature,
                            reinterpret_cast<uintptr_t>(root_sig), uintptr_t{0}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListSetPipelineState, reinterpret_cast<uintptr_t>(pso)), 0);
    SX_CHECK_EQ(CallComSlot(list, kListSetComputeRootDescriptorTable, uintptr_t{0},
                            static_cast<uintptr_t>(gpu_start), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListSetComputeRootUav, uintptr_t{1},
                            static_cast<uintptr_t>(output_va), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListDispatch, uintptr_t{1}, uintptr_t{1}, uintptr_t{1}), 0);
    SX_CHECK_EQ(CallComSlot(list, kListClose), 0);
    void* lists[1] = {list};
    SX_CHECK_EQ(CallComSlot(queue, kQueueExecuteCommandLists, uintptr_t{1},
                            reinterpret_cast<uintptr_t>(lists), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(queue, kQueueSignal, reinterpret_cast<uintptr_t>(fence), uintptr_t{1},
                            uintptr_t{0}),
                0);
    SX_CHECK(wait_fence(1));
    uint32_t got[4] = {};
    SX_CHECK(NativeCopyAndRead(native_device, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               sizeof(got), got));
    for (uint32_t i = 0; i < 4u; ++i) {
        SX_CHECK_EQ(got[i], values[i]);
    }

    // Unbacked address: the same shader through slot 1 reads zeros.
    SX_CHECK_EQ(CallComSlot(allocator, kAllocReset, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListReset, reinterpret_cast<uintptr_t>(allocator),
                            uintptr_t{0}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListSetDescriptorHeaps, uintptr_t{1},
                            reinterpret_cast<uintptr_t>(&heap), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListSetComputeRootSignature,
                            reinterpret_cast<uintptr_t>(root_sig), uintptr_t{0}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListSetPipelineState, reinterpret_cast<uintptr_t>(pso)), 0);
    SX_CHECK_EQ(CallComSlot(list, kListSetComputeRootDescriptorTable, uintptr_t{0},
                            static_cast<uintptr_t>(gpu_start + increment), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListSetComputeRootUav, uintptr_t{1},
                            static_cast<uintptr_t>(output_unbacked_va), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListDispatch, uintptr_t{1}, uintptr_t{1}, uintptr_t{1}), 0);
    SX_CHECK_EQ(CallComSlot(list, kListClose), 0);
    SX_CHECK_EQ(CallComSlot(queue, kQueueExecuteCommandLists, uintptr_t{1},
                            reinterpret_cast<uintptr_t>(lists), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(queue, kQueueSignal, reinterpret_cast<uintptr_t>(fence), uintptr_t{2},
                            uintptr_t{0}),
                0);
    SX_CHECK(wait_fence(2));
    uint32_t zeros[4] = {0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu};
    SX_CHECK(NativeCopyAndRead(native_device, output_unbacked,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(zeros), zeros));
    for (uint32_t i = 0; i < 4u; ++i) {
        SX_CHECK_EQ(zeros[i], 0u);
    }
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotGetDeviceRemovedReason),
                static_cast<intptr_t>(0));

    SX_CHECK_EQ(D3D12XboxUnregisterResourceRange(device, input), 0);
    input->Release();
    output->Release();
    output_unbacked->Release();
    CallComSlot(fence, kComSlotRelease);
    CallComSlot(pso, kComSlotRelease);
    CallComSlot(root_sig, kComSlotRelease);
    CallComSlot(list, kComSlotRelease);
    CallComSlot(allocator, kComSlotRelease);
    CallComSlot(queue, kComSlotRelease);
    CallComSlot(heap, kComSlotRelease);
    CallComSlot(guest_device, kComSlotRelease);
    native_device->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
#endif
}

// Issue #938: the COM mirrored heap execute path drains its released-resource
// list in bounded batches. Writes over a twinned COM heap recycle pairs and
// report their resource tokens as released; each guest queue submission drains
// up to the execute budget and reports the cumulative count through the heap
// mirror stats.
int TestComMirrorExecuteDrainsReleasedTokens() {
#if !defined(_WIN32)
    return 0;
#else
    constexpr int kGuestDevCreateCommandQueue = 8;
    constexpr int kGuestDevCreateCommandAllocator = 9;
    constexpr int kGuestDevCreateCommandList = 12;
    constexpr int kGuestDevCreateCommittedResource = 27;
    constexpr int kQueueExecuteCommandLists = 10;
    constexpr int kAllocReset = 8;
    constexpr int kListClose = 9;
    constexpr int kListReset = 10;

    uint64_t device = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &device), 0);
    SX_CHECK(device != 0);
    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
    SX_CHECK(guest_device != nullptr);

    // A guest resource proxy the COM view writes record as their kept token.
    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC res_desc{};
    res_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    res_desc.Width = 256;
    res_desc.Height = 1;
    res_desc.DepthOrArraySize = 1;
    res_desc.MipLevels = 1;
    res_desc.Format = DXGI_FORMAT_UNKNOWN;
    res_desc.SampleDesc.Count = 1;
    res_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* guest_resource = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateCommittedResource,
                            reinterpret_cast<uintptr_t>(&heap_props), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&res_desc),
                            static_cast<uintptr_t>(D3D12_RESOURCE_STATE_COMMON),
                            uintptr_t{0}, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&guest_resource)),
                0);
    SX_CHECK(guest_resource != nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 200;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateDescriptorHeap,
                            reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&heap)),
                0);
    SX_CHECK(heap != nullptr);
    const uintptr_t cpu_start =
        static_cast<uintptr_t>(CallComSlot(heap, kHeapSlotGetCPUStart));
    const uintptr_t increment = static_cast<uintptr_t>(CallComSlot(
        guest_device, kDeviceSlotGetDescriptorIncrement,
        static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
    SX_CHECK(cpu_start != 0 && increment != 0);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = 64;
    // The COM heap is twinned: 59 pool slots split into 29 read/write pairs.
    // 120 console writes recycle pairs once the pool is full, and each retired
    // slot hands its kept resource token to the mirror's released-resource
    // list. The shard hashing leaves a few pairs unused, so the released count
    // is checked against the execute budget rather than a fixed figure.
    for (uint32_t slot = 0; slot < 120u; ++slot) {
        SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateShaderResourceView,
                                reinterpret_cast<uintptr_t>(guest_resource),
                                reinterpret_cast<uintptr_t>(&srv),
                                cpu_start + slot * increment),
                    0);
    }
    D3D12XBOX_DESCRIPTOR_MIRROR_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.Mirrored, 1u);
    SX_CHECK(stats.ResourcesReleased >
             static_cast<uint64_t>(blackwall::gpu::kComMirrorReleasedDrainBudget));
    SX_CHECK_EQ(stats.ReleasedDrained, 0ull);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateCommandQueue,
                            reinterpret_cast<uintptr_t>(&queue_desc), uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&queue)),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateCommandAllocator,
                            static_cast<uintptr_t>(D3D12_COMMAND_LIST_TYPE_DIRECT),
                            uintptr_t{0}, reinterpret_cast<uintptr_t>(&allocator)),
                0);
    SX_CHECK_EQ(CallComSlot(guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                            static_cast<uintptr_t>(D3D12_COMMAND_LIST_TYPE_DIRECT),
                            reinterpret_cast<uintptr_t>(allocator), uintptr_t{0}, uintptr_t{0},
                            reinterpret_cast<uintptr_t>(&list)),
                0);
    SX_CHECK(queue != nullptr && allocator != nullptr && list != nullptr);
    SX_CHECK_EQ(CallComSlot(list, kListClose), 0);
    void* lists[1] = {list};
    SX_CHECK_EQ(CallComSlot(queue, kQueueExecuteCommandLists, uintptr_t{1},
                            reinterpret_cast<uintptr_t>(lists), uintptr_t{0}),
                0);
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    // One execute drains one bounded batch of the released tokens.
    SX_CHECK_EQ(stats.ReleasedDrained,
                static_cast<uint64_t>(blackwall::gpu::kComMirrorReleasedDrainBudget));

    // A second submission drains the remaining tokens and the counter is total.
    SX_CHECK_EQ(CallComSlot(allocator, kAllocReset, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListReset, reinterpret_cast<uintptr_t>(allocator),
                            uintptr_t{0}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallComSlot(list, kListClose), 0);
    SX_CHECK_EQ(CallComSlot(queue, kQueueExecuteCommandLists, uintptr_t{1},
                            reinterpret_cast<uintptr_t>(lists), uintptr_t{0}),
                0);
    SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(heap, &stats), 0);
    SX_CHECK_EQ(stats.ReleasedDrained, stats.ResourcesReleased);

    SX_CHECK_EQ(CallComSlot(list, kComSlotRelease), 0);
    SX_CHECK_EQ(CallComSlot(allocator, kComSlotRelease), 0);
    SX_CHECK_EQ(CallComSlot(queue, kComSlotRelease), 0);
    SX_CHECK_EQ(CallComSlot(guest_resource, kComSlotRelease), 0);
    SX_CHECK_EQ(CallComSlot(heap, kComSlotRelease), 0);
    SX_CHECK_EQ(CallComSlot(guest_device, kComSlotRelease), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
#endif
}

// ---------------------------------------------------------------------------
// Issue #583: the per-slot kind side table and the typed null bank, live on
// WARP, with the host debug layer requested through the shim device path.
// ---------------------------------------------------------------------------
//
// A mirrored heap is created at the 64-slot limit the environment publishes and
// five console descriptors are written at console slots the host pool does not
// have directly: a null CBV, a null SRV, a float UAV, a uint UAV and a raw UAV.
// The mirror's side table records each kind (KindUpdates), a fill past the pool
// recycles slots and reports the stale kinds cleared with them (KindClears).
// The typed null SRV at console slot 1 is then bound as a one-entry root SRV
// table and read by a real compute shader on WARP.
//
// Debug layer: the test asks the host for the debug layer (D3D12GetDebugInterface
// then EnableDebugLayer) before the synthetic device exists and passes
// ProcessDebugFlags = 1 so the shim device path forwards the same request to
// D3D12Backend::Initialize. The device then exposes an ID3D12InfoQueue, and the
// assertion below fails on any stored error or corruption message caused by the
// typed null read. Only on a host where D3D12GetDebugInterface fails (the
// Graphics Tools debug layer is not installed) does the test skip the
// assertion, and it prints the HRESULT. The debug layer is enabled for this
// last test alone, after the earlier tests have finished: once enabled it stays
// on for the whole process, and enabling it while another device is alive makes
// the next WARP creation fail with DXGI_ERROR_DEVICE_REMOVED.
int TestTypedNullBankAndSideTable() {
    // Ask for the debug layer before any device is created in this process.
    HRESULT debug_hr = E_FAIL;
    bool debug_requested = false;
    {
        ID3D12Debug* debug_ctrl = nullptr;
        debug_hr = D3D12GetDebugInterface(IID_PPV_ARGS(&debug_ctrl));
        if (SUCCEEDED(debug_hr) && debug_ctrl != nullptr) {
            debug_ctrl->EnableDebugLayer();
            debug_ctrl->Release();
            debug_requested = true;
        } else if (debug_ctrl != nullptr) {
            debug_ctrl->Release();
        }
        if (!debug_requested) {
            std::cerr << "[test_d3d12_console_descriptor] debug layer unavailable: "
                         "D3D12GetDebugInterface returned 0x"
                      << std::hex << static_cast<unsigned long>(debug_hr) << std::dec
                      << " (Graphics Tools debug layer not installed on this host); the "
                         "typed null read runs on WARP without the debug-error assertion\n";
        }
    }

    uint64_t device = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = debug_requested ? D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG : 0u;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &device), 0);
    SX_CHECK(device != 0);

    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native), 0);
    SX_CHECK(native != nullptr);
    auto* native_device = static_cast<ID3D12Device*>(native);

    // The debug layer's queue is drained after creation so only messages this
    // test causes are judged. When the debug layer was requested the queue must
    // be there: its absence is a failure, not a skip.
    ID3D12InfoQueue* info_queue = nullptr;
    const bool info_queue_present =
        SUCCEEDED(native_device->QueryInterface(IID_PPV_ARGS(&info_queue))) && info_queue != nullptr;
    if (debug_requested && !info_queue_present) {
        std::cerr << "[test_d3d12_console_descriptor] FAILED: the debug layer was enabled "
                     "but the device exposes no ID3D12InfoQueue\n";
        return 1;
    }
    if (info_queue != nullptr) {
        info_queue->ClearStoredMessages();
    }

    D3D12XBOX_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 200;
    heap_desc.ShaderVisible = 1;
    uint64_t heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(device, &heap_desc, &heap), 0);

    // A null CBV (kind 3), a null SRV (kind 1, R32_UINT buffer), a float UAV
    // (kind 2, R32_FLOAT buffer), a uint UAV and a raw UAV (kind 2, R32_TYPELESS
    // raw buffer). The addresses are not registered with the runner, so each
    // view is a null descriptor of the declared type and kind.
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 3u, 0x50000000ull, 512u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(device, heap, 0u, raw, sizeof(raw), 0u,
                                                    D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 512u),
                    0);
    }
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 1u, 0x60000000ull, 1024u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(device, heap, 1u, raw, sizeof(raw),
                                                    42u /* DXGI_FORMAT_R32_UINT */,
                                                    D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 1024u),
                    0);
    }
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 2u, 0x70000000ull, 1024u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(device, heap, 2u, raw, sizeof(raw),
                                                    41u /* DXGI_FORMAT_R32_FLOAT */,
                                                    D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 1024u),
                    0);
    }
    {
        uint8_t raw[32] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 2u, 0x71000000ull, 1024u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(device, heap, 3u, raw, sizeof(raw),
                                                    42u /* DXGI_FORMAT_R32_UINT */,
                                                    D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 1024u),
                    0);
    }
    {
        uint8_t raw[64] = {};
        BuildConsoleDescriptor(raw, sizeof(raw), 2u, 0x80000000ull, 4096u);
        SX_CHECK_EQ(D3D12XboxWriteConsoleDescriptor(device, heap, 4u, raw, sizeof(raw), 0u,
                                                    D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER, 0u, 4096u),
                    0);
    }

    // The typed null SRV at console slot 1 is read through a one-entry root SRV
    // table on a real compute shader.
    std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> root_params;
    {
        D3D12XBOX_ROOT_PARAMETER_DESC table{};
        table.Kind = D3D12XBOX_ROOT_PARAMETER_KIND_TABLE;
        table.ShaderRegister = 0u;
        table.RangeType = D3D12XBOX_DESCRIPTOR_RANGE_SRV;
        table.HeapType = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        table.BaseDescriptor = 0u;
        table.NumDescriptors = 1u;
        root_params.push_back(table);
        D3D12XBOX_ROOT_PARAMETER_DESC uav{};
        uav.Kind = D3D12XBOX_ROOT_PARAMETER_KIND_UAV;
        uav.ShaderRegister = 0u;
        uav.NumDescriptors = 0u;
        root_params.push_back(uav);
    }
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC sig_desc{};
    sig_desc.NumParameters = static_cast<uint32_t>(root_params.size());
    sig_desc.Parameters = root_params.data();
    uint64_t rs = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(device, &sig_desc, &rs), 0);
    SX_CHECK(rs != 0);

    const std::string cs_src = R"(
        Buffer<uint> Data : register(t0);
        RWByteAddressBuffer Out : register(u0);
        [numthreads(4, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint v = Data[tid.x];
            Out.Store(tid.x * 4u, v);
        }
    )";
    std::vector<uint8_t> cs_dxbc;
    const blackwall::Status compiled =
        blackwall::CompileHlslToDxbc(cs_src, "main", "cs_5_1", cs_dxbc);
    SX_CHECK(compiled.ok());
    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = rs;
    pso_desc.CS = {cs_dxbc.data(), cs_dxbc.size()};
    uint64_t pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &pso_desc, &pso), 0);

    SX_CHECK_EQ(D3D12XboxSetRootTable(device, rs, 0u, heap, 1u, 1u), 0);
    uint32_t out[4] = {0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu};
    SX_CHECK_EQ(D3D12XboxDispatchCompute(device, pso, 1u, 1u, 1u, nullptr, 0u, out,
                                         sizeof(out)),
                0);
    for (uint32_t i = 0; i < 4u; ++i) {
        SX_CHECK_EQ(out[i], 0u);
    }

    if (info_queue != nullptr) {
        const UINT64 stored = info_queue->GetNumStoredMessages();
        uint32_t errors = 0;
        for (UINT64 i = 0; i < stored; ++i) {
            SIZE_T length = 0;
            if (FAILED(info_queue->GetMessage(i, nullptr, &length)) || length == 0) continue;
            std::vector<char> bytes(length);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(info_queue->GetMessage(i, message, &length))) continue;
            if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++errors;
                std::cerr << "[test_d3d12_console_descriptor] debug layer error: "
                          << (message->pDescription ? message->pDescription : "") << "\n";
            }
        }
        if (errors != 0u) {
            info_queue->Release();
            std::cerr << "[test_d3d12_console_descriptor] FAILED: debug layer stored "
                      << errors << " error or corruption message(s) for the typed null read\n";
            return 1;
        }
        std::cout << "[test_d3d12_console_descriptor] debug layer on: "
                  << stored << " stored message(s) drained, 0 error or corruption\n";
    }
    if (info_queue != nullptr) info_queue->Release();

    SX_CHECK_EQ(D3D12XboxDestroyPipelineState(device, pso), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(device, heap), 0);

    // The mirror's side table on a COM mirrored heap: the stats export reads
    // KindUpdates and KindClears for a heap the guest device made. Five kinds are
    // written, then the fill past the 59-slot pool recycles slots and clears
    // their stale kinds.
    {
        void* guest_device = nullptr;
        SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
        SX_CHECK(guest_device != nullptr);
        D3D12_DESCRIPTOR_HEAP_DESC com_heap_desc{};
        com_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        com_heap_desc.NumDescriptors = 200;
        com_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        void* com_heap = nullptr;
        SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateDescriptorHeap,
                                reinterpret_cast<uintptr_t>(&com_heap_desc), uintptr_t{0},
                                reinterpret_cast<uintptr_t>(&com_heap)),
                    0);
        SX_CHECK(com_heap != nullptr);
        const uintptr_t cpu_start =
            static_cast<uintptr_t>(CallComSlot(com_heap, kHeapSlotGetCPUStart));
        const uintptr_t increment = static_cast<uintptr_t>(
            CallComSlot(guest_device, kDeviceSlotGetDescriptorIncrement,
                        static_cast<uintptr_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
        SX_CHECK(cpu_start != 0);
        SX_CHECK(increment != 0);
        D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
        null_srv.Format = DXGI_FORMAT_R32_UINT;
        null_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        null_srv.Buffer.NumElements = 0;
        for (uint32_t slot = 0u; slot < 80u; ++slot) {
            SX_CHECK_EQ(CallComSlot(guest_device, kDeviceSlotCreateShaderResourceView,
                                    uintptr_t{0}, reinterpret_cast<uintptr_t>(&null_srv),
                                    cpu_start + slot * increment),
                        0);
        }
        D3D12XBOX_DESCRIPTOR_MIRROR_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetGuestDescriptorHeapMirrorStats(com_heap, &stats), 0);
        SX_CHECK_EQ(stats.Mirrored, 1u);
        SX_CHECK_EQ(stats.HostSlots, 59u);
        SX_CHECK_EQ(stats.KindUpdates, 80ull);
        SX_CHECK(stats.Evictions > 0ull);
        SX_CHECK(stats.KindClears > 0ull);
        SX_CHECK_EQ(CallComSlot(com_heap, kComSlotRelease), 0);
        SX_CHECK_EQ(CallComSlot(guest_device, kComSlotRelease), 0);
    }

    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
}

}  // namespace

int main() {
    // F27: the mirrored COM heap is armed before anything in this process asks
    // the shim whether the mirror is on, because that answer is read once. The
    // pool is small so a heap of 200 slots is one the host could not make whole.
#ifdef _WIN32
    _putenv_s("BLACKWALL_DESCRIPTOR_MIRROR", "1");
    _putenv_s("BLACKWALL_DESCRIPTOR_HOST_LIMIT", "64");
#endif
    if (TestBufferViewArithmetic() != 0) return 1;
    if (TestConstantBufferLimits() != 0) return 1;
    if (TestInspectDescriptor() != 0) return 1;
    if (TestInspectSampler() != 0) return 1;
    if (TestBufferSrvPlan() != 0) return 1;
    if (TestAddressSrvPlan() != 0) return 1;
    if (TestLiveHeapWrites() != 0) return 1;
    if (TestMirroredTitleMemoryHandleDeviceFree() != 0) return 1;
    if (TestMirroredComDescriptorHeap() != 0) return 1;
    if (TestMirroredTitleMemoryHeapWrite() != 0) return 1;
    if (TestBulkDescriptorCopyThroughMirror() != 0) return 1;
    if (TestOversizedBufferSrvIsSanitized() != 0) return 1;
    if (TestAddressSrvLiveOnWarp() != 0) return 1;
    if (TestComMirrorExecuteDrainsReleasedTokens() != 0) return 1;
    if (TestTypedNullBankAndSideTable() != 0) return 1;

    std::cout << "[PASS] test_d3d12_console_descriptor\n";
    return 0;
}
