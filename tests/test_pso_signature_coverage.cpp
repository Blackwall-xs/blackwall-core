// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #342: the cache-desc record class whose lifted modules declare
// descriptor ranges the record's own signature does not bind. The decoders
// here answer two questions without a device:
//
//   * what a stage's used-table rows declare - grouped the way the lift groups
//     them, one span per (root slot, class) - so the coverage check answers the
//     shape the host validates, not the rows the console serialized;
//   * whether a serialized root signature binds those spans, and what the
//     coverage repair builds when it does not: one range per (class, space)
//     covering the register span the console model resolves, clear of the
//     registers root constants occupy, with stand-in samplers within the
//     host's cap.
//
// The signatures are serialized from descriptions this file builds, so every
// byte on disk is either ours or the host serializer's.

#include <d3d12.h>
#include <d3dcompiler.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/pipeline_startup_limits.h"
#include "blackwall/gpu/pso_seh_guard.h"
#include "blackwall/gpu/pso_signature_coverage.h"
#include "blackwall/gpu/rdna2_native.h"

namespace {

#define SX_CHECK(cond)                                                                   \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "[test_pso_signature_coverage] FAILED: %s at line %d\n", \
                         #cond, __LINE__);                                               \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)
#define SX_CHECK_EQ(a, b) SX_CHECK((a) == (b))

std::vector<uint8_t> SerializeSignature(const D3D12_ROOT_SIGNATURE_DESC1& desc) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned{};
    versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    versioned.Desc_1_1 = desc;
    ID3DBlob* serialized = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3D12SerializeVersionedRootSignature(&versioned, &serialized, &errors);
    if (errors != nullptr) errors->Release();
    SX_CHECK(SUCCEEDED(hr) && serialized != nullptr);
    std::vector<uint8_t> blob(static_cast<const uint8_t*>(serialized->GetBufferPointer()),
                              static_cast<const uint8_t*>(serialized->GetBufferPointer()) +
                                  serialized->GetBufferSize());
    serialized->Release();
    return blob;
}

constexpr uint32_t kVisAll = D3D12_SHADER_VISIBILITY_ALL;
constexpr uint32_t kVisVs = D3D12_SHADER_VISIBILITY_VERTEX;
constexpr uint32_t kVisPs = D3D12_SHADER_VISIBILITY_PIXEL;
constexpr uint32_t kTypeSrv = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
constexpr uint32_t kTypeCbv = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;

// The record class' rows: two same-class used-table entries of one root slot
// the lift declares as one span (here SRV t2 and t5), a CBV row the signature
// binds at another register (t2 against a b0 bind), and a sampler row.
std::vector<blackwall::rdna2::UsedResourceEntry> RecordRows() {
    std::vector<blackwall::rdna2::UsedResourceEntry> rows;
    blackwall::rdna2::UsedResourceEntry srv{};
    srv.root_type = 3u;  // RootKind::kSrv
    srv.resource_type = 2u;
    srv.table_offset = 0u;
    srv.lower_bound = 2u;
    srv.descriptor_dwords = 8u;
    srv.register_space = 1u;
    rows.push_back(srv);
    blackwall::rdna2::UsedResourceEntry srv2 = srv;
    srv2.table_offset = 8u;
    srv2.lower_bound = 5u;
    rows.push_back(srv2);
    blackwall::rdna2::UsedResourceEntry cbv{};
    cbv.root_type = 2u;  // RootKind::kCbv
    cbv.resource_type = 13u;
    cbv.table_offset = 16u;
    cbv.lower_bound = 2u;
    cbv.descriptor_dwords = 4u;
    cbv.register_space = 1u;
    rows.push_back(cbv);
    blackwall::rdna2::UsedResourceEntry sampler{};
    sampler.root_type = 0u;
    sampler.resource_type = 14u;  // ResourceKind::kSampler
    sampler.table_offset = 24u;
    sampler.lower_bound = 4u;
    sampler.register_space = 1u;
    rows.push_back(sampler);
    return rows;
}

int TestDeclaredSpans() {
    const auto rows = RecordRows();
    std::vector<blackwall::gpu::DeclaredDescriptorSpan> spans;
    blackwall::gpu::DeclaredSpansFromUsedRows(rows.data(), rows.size(), kVisPs, spans);
    // One span per class: the two SRV rows merge into t2..t5, the CBV row is
    // its own span, the sampler row its own.
    SX_CHECK_EQ(spans.size(), 3u);
    SX_CHECK_EQ(spans[0].range_type, kTypeSrv);
    SX_CHECK_EQ(spans[0].base, 2u);
    SX_CHECK_EQ(spans[0].count, 4u);
    SX_CHECK_EQ(spans[0].space, 1u);
    SX_CHECK_EQ(spans[0].stage_visibility, kVisPs);
    SX_CHECK_EQ(spans[1].range_type, kTypeCbv);
    SX_CHECK_EQ(spans[1].base, 2u);
    SX_CHECK_EQ(spans[1].count, 1u);
    SX_CHECK(spans[2].range_type ==
             static_cast<uint32_t>(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER));
    SX_CHECK_EQ(spans[2].base, 4u);
    std::cout << "[test_pso_signature_coverage] declared spans group the way the lift groups\n";
    return 0;
}

// The record class' own signature: one table with one SRV range and one CBV
// range, one descriptor each, plus a root constant elsewhere in space 0 - the
// under-bind the boot's refusals carry.
std::vector<uint8_t> UnderBindingSignature() {
    D3D12_DESCRIPTOR_RANGE1 ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].BaseShaderRegister = 2u;
    ranges[0].NumDescriptors = 1u;
    ranges[0].RegisterSpace = 1u;
    ranges[0].OffsetInDescriptorsFromTableStart =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    ranges[1].BaseShaderRegister = 0u;
    ranges[1].NumDescriptors = 1u;
    ranges[1].RegisterSpace = 1u;
    ranges[1].OffsetInDescriptorsFromTableStart =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER1 params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[0].DescriptorTable.NumDescriptorRanges = 2u;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].Constants.ShaderRegister = 500u;
    params[1].Constants.RegisterSpace = 0u;
    params[1].Constants.Num32BitValues = 4u;
    D3D12_ROOT_SIGNATURE_DESC1 desc{};
    desc.NumParameters = 2u;
    desc.pParameters = params;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    return SerializeSignature(desc);
}

// The same signature with the binds the declared spans need: the SRV range
// widened over t2..t5, a CBV range at t2, a static sampler at s4.
std::vector<uint8_t> FullyBindingSignature() {
    D3D12_DESCRIPTOR_RANGE1 ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].BaseShaderRegister = 2u;
    ranges[0].NumDescriptors = 4u;
    ranges[0].RegisterSpace = 1u;
    ranges[0].OffsetInDescriptorsFromTableStart =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    ranges[1].BaseShaderRegister = 2u;
    ranges[1].NumDescriptors = 1u;
    ranges[1].RegisterSpace = 1u;
    ranges[1].OffsetInDescriptorsFromTableStart =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER1 params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[0].DescriptorTable.NumDescriptorRanges = 2u;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].Constants.ShaderRegister = 500u;
    params[1].Constants.RegisterSpace = 0u;
    params[1].Constants.Num32BitValues = 4u;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 4u;
    sampler.RegisterSpace = 1u;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC1 desc{};
    desc.NumParameters = 2u;
    desc.pParameters = params;
    desc.NumStaticSamplers = 1u;
    desc.pStaticSamplers = &sampler;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    return SerializeSignature(desc);
}

int TestCoverageCheck() {
    const auto rows = RecordRows();
    std::vector<blackwall::gpu::DeclaredDescriptorSpan> spans;
    blackwall::gpu::DeclaredSpansFromUsedRows(rows.data(), rows.size(), kVisPs, spans);
    const auto under = UnderBindingSignature();
    SX_CHECK(!blackwall::gpu::RootSignatureCoversSpans(under.data(), under.size(), spans.data(),
                                                       spans.size()));
    const auto full = FullyBindingSignature();
    SX_CHECK(blackwall::gpu::RootSignatureCoversSpans(full.data(), full.size(), spans.data(),
                                                      spans.size()));
    // A span visible to one stage is not answered by a bind visible only to
    // the other: the vertex stage's CBV at t2 against a pixel-visible range
    // keeps the refusal.
    std::vector<blackwall::gpu::DeclaredDescriptorSpan> vs_span;
    blackwall::gpu::DeclaredDescriptorSpan cbv{};
    cbv.range_type = kTypeCbv;
    cbv.space = 1u;
    cbv.base = 2u;
    cbv.count = 1u;
    cbv.stage_visibility = kVisVs;
    vs_span.push_back(cbv);
    D3D12_DESCRIPTOR_RANGE1 ps_only[1] = {};
    ps_only[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    ps_only[0].BaseShaderRegister = 2u;
    ps_only[0].NumDescriptors = 1u;
    ps_only[0].RegisterSpace = 1u;
    ps_only[0].OffsetInDescriptorsFromTableStart =
        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER1 params[1] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[0].DescriptorTable.NumDescriptorRanges = 1u;
    params[0].DescriptorTable.pDescriptorRanges = ps_only;
    D3D12_ROOT_SIGNATURE_DESC1 desc{};
    desc.NumParameters = 1u;
    desc.pParameters = params;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    const auto pixel_visible = SerializeSignature(desc);
    SX_CHECK(!blackwall::gpu::RootSignatureCoversSpans(pixel_visible.data(),
                                                       pixel_visible.size(), vs_span.data(),
                                                       vs_span.size()));
    std::cout << "[test_pso_signature_coverage] the coverage check answers the under-bind, "
                 "the full bind and the visibility\n";
    return 0;
}

int TestCoverageRepair() {
    const auto rows = RecordRows();
    std::vector<blackwall::gpu::DeclaredDescriptorSpan> spans;
    blackwall::gpu::DeclaredSpansFromUsedRows(rows.data(), rows.size(), kVisPs, spans);
    const auto under = UnderBindingSignature();
    std::vector<uint8_t> repaired;
    SX_CHECK(blackwall::gpu::BuildRootSignatureCoverage(under.data(), under.size(), repaired));
    // The repair answers every span the rows declare.
    SX_CHECK(blackwall::gpu::RootSignatureCoversSpans(repaired.data(), repaired.size(),
                                                      spans.data(), spans.size()));
    // The space-0 register classes are covered too - a module declaring a
    // fallback range in space 0 (the uses the rows do not account for) is
    // bound by the repair without anything naming it in the source blob.
    std::vector<blackwall::gpu::DeclaredDescriptorSpan> fallback;
    blackwall::gpu::DeclaredDescriptorSpan srv0{};
    srv0.range_type = kTypeSrv;
    srv0.space = 0u;
    srv0.base = 3u;
    srv0.count = 1u;
    srv0.stage_visibility = kVisVs;
    fallback.push_back(srv0);
    SX_CHECK(blackwall::gpu::RootSignatureCoversSpans(repaired.data(), repaired.size(),
                                                      fallback.data(), fallback.size()));
    // The repair keeps clear of the root constant's register: the CBV class in
    // space 0 stops at b500 and resumes past it, and the serialize above
    // already refused an overlap once.
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    SX_CHECK(SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(
        repaired.data(), repaired.size(),
        __uuidof(ID3D12VersionedRootSignatureDeserializer),
        reinterpret_cast<void**>(&d))));
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = d->GetUnconvertedRootSignatureDesc();
    SX_CHECK(desc != nullptr);
    SX_CHECK_EQ(desc->Desc_1_1.NumParameters, 2u);
    // The stand-in samplers stay within the host's cap: 2032 total, the
    // source's own samplers first (here none).
    SX_CHECK_EQ(desc->Desc_1_1.NumStaticSamplers, 2032u);
    // The input assembler's layout is allowed, the way the stages' own union
    // allows it.
    SX_CHECK((desc->Desc_1_1.Flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) !=
             0u);
    d->Release();
    // A signature that already binds everything round-trips into a repair that
    // still binds everything: the rebuild never narrows.
    const auto full = FullyBindingSignature();
    std::vector<uint8_t> repaired_full;
    SX_CHECK(blackwall::gpu::BuildRootSignatureCoverage(full.data(), full.size(), repaired_full));
    SX_CHECK(blackwall::gpu::RootSignatureCoversSpans(repaired_full.data(), repaired_full.size(),
                                                      spans.data(), spans.size()));
    std::cout << "[test_pso_signature_coverage] the repair binds the declared spans, the "
                 "space-0 fallback and the samplers, clear of root constants\n";
    return 0;
}

int TestRangeShapes() {
    // The shapes the boot's refusals name beside the merged span: a sampler
    // merged over two rows (s0..s13 the boot's n14), and a UAV row.
    std::vector<blackwall::rdna2::UsedResourceEntry> rows;
    blackwall::rdna2::UsedResourceEntry a{};
    a.root_type = 0u;
    a.resource_type = 14u;
    a.lower_bound = 0u;
    a.register_space = 1u;
    rows.push_back(a);
    blackwall::rdna2::UsedResourceEntry b = a;
    b.lower_bound = 13u;
    rows.push_back(b);
    std::vector<blackwall::gpu::DeclaredDescriptorSpan> spans;
    blackwall::gpu::DeclaredSpansFromUsedRows(rows.data(), rows.size(), kVisPs, spans);
    SX_CHECK_EQ(spans.size(), 1u);
    SX_CHECK(spans[0].range_type ==
             static_cast<uint32_t>(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER));
    SX_CHECK_EQ(spans[0].base, 0u);
    SX_CHECK_EQ(spans[0].count, 14u);
    // A row no root slot accounts for declares nothing: a null table answers
    // no spans, which the coverage check reads as bound-nothing.
    std::vector<blackwall::gpu::DeclaredDescriptorSpan> none;
    blackwall::gpu::DeclaredSpansFromUsedRows(nullptr, 0u, kVisVs, none);
    SX_CHECK(none.empty());
    std::cout << "[test_pso_signature_coverage] the sampler and empty-row shapes group and "
                 "answer\n";
    return 0;
}

// Issue #1199: the coverage repair's serializer call runs under the PSO SEH
// guard. A clean call returns the same bytes as the unguarded call, and an
// injected fault returns false with an empty output blob and increments the
// guard's caught-fault counter.
int TestCoverageSerializerGuard() {
    const auto under = UnderBindingSignature();
    const std::string guard_name(blackwall::gpu::kPsoCompilerGuardEnvVar);
    // Guard on (auto is on) gives the clean guarded result.
    _putenv_s(guard_name.c_str(), "");
    std::vector<uint8_t> guarded;
    SX_CHECK(blackwall::gpu::BuildRootSignatureCoverage(under.data(), under.size(), guarded));
    SX_CHECK(!guarded.empty());
    // Guard off makes the bare serializer call, the behavior before the guard.
    _putenv_s(guard_name.c_str(), "off");
    std::vector<uint8_t> bare;
    SX_CHECK(blackwall::gpu::BuildRootSignatureCoverage(under.data(), under.size(), bare));
    SX_CHECK_EQ(bare.size(), guarded.size());
    SX_CHECK(std::memcmp(bare.data(), guarded.data(), guarded.size()) == 0);
#if defined(_WIN32)
    // Back on: a clean guarded call leaves the caught-fault count unmoved.
    _putenv_s(guard_name.c_str(), "");
    const uint64_t count_before = BwPsoGuardFaultCount();
    std::vector<uint8_t> clean;
    SX_CHECK(blackwall::gpu::BuildRootSignatureCoverage(under.data(), under.size(), clean));
    SX_CHECK_EQ(BwPsoGuardFaultCount(), count_before);
    // Injected fault: false answer, null/empty output blob, counter incremented.
    blackwall::gpu::BwPsoSignatureCoverageArmSerializeFault(1);
    std::vector<uint8_t> faulted(4u, 0xAAu);
    SX_CHECK(!blackwall::gpu::BuildRootSignatureCoverage(under.data(), under.size(), faulted));
    SX_CHECK(faulted.empty());
    SX_CHECK_EQ(BwPsoGuardFaultCount(), count_before + 1u);
    // An unspent arm never leaks into a later call.
    blackwall::gpu::BwPsoSignatureCoverageArmSerializeFault(1);
    blackwall::gpu::BwPsoSignatureCoverageArmSerializeFault(0);
    std::vector<uint8_t> after;
    SX_CHECK(blackwall::gpu::BuildRootSignatureCoverage(under.data(), under.size(), after));
    SX_CHECK(!after.empty());
    SX_CHECK_EQ(BwPsoGuardFaultCount(), count_before + 1u);
#endif
    _putenv_s(guard_name.c_str(), "");
    std::cout << "[test_pso_signature_coverage] the coverage serializer runs under the PSO SEH "
                 "guard: clean bytes unchanged, fault refused and counted\n";
    return 0;
}

}  // namespace

int main() {
    const int a = TestDeclaredSpans();
    if (a != 0) return a;
    const int b = TestCoverageCheck();
    if (b != 0) return b;
    const int c = TestCoverageRepair();
    if (c != 0) return c;
    const int d = TestRangeShapes();
    if (d != 0) return d;
    const int e = TestCoverageSerializerGuard();
    if (e != 0) return e;
    std::cout << "[test_pso_signature_coverage] all checks passed\n";
    return 0;
}
