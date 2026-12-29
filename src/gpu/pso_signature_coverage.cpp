// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Descriptor coverage of the root signature a pipeline-cache record's state is
// built under (issue #342).
//
// A cache-desc record names one root-signature object, and the modules the
// lift produced declare descriptor ranges the console's own serialized
// signature does not bind: the console runtime accepts a state whose modules
// read registers its signature leaves out (its model resolves every register
// of a table's class to its own heap slot), while the host's validation
// refuses the state with "Shader SRV descriptor range ... is not fully bound
// in root signature", the completer drops the record's completion and the
// early-init task-graph dependency never fulfils.
//
// Two questions answer the fix:
//
//  1. Does the signature bind what the modules declare?  The lift groups a
//     stage's used-table entries into one declared range per (root slot,
//     class), so the check follows the same grouping and asks one range of the
//     signature to cover each declared span whole - the host's validation does
//     not accept a shader range stitched out of several adjacent signature
//     ranges (measured: a signature binding SRV t2 n1 and covering t3.. with a
//     second range still refuses a module declaring SRV t2 n4).
//
//  2. When it does not, the signature the state builds under is repaired, not
//     the modules: a declared range the signature does not bind is a range the
//     shader reads through the descriptor table (measured: a stage whose used
//     table names SRV t2 and t5 reads both, the second through a dynamic table
//     fetch), so re-shaping or dropping the declaration would change what the
//     shader reads.  The repair keeps every module byte as the lift produced
//     it and widens what the state binds instead: each of the signature's own
//     descriptor tables carries one range per (class, space) it names, that
//     range covering the whole register span the console's bindless model
//     resolves, plus space 0 for the registers the console model implies
//     beside the spaces the blob names itself.  The console model resolves a
//     register to its own heap slot, so a widened range changes which slots
//     count as bound, never where a handle lands.
#include "blackwall/gpu/pso_signature_coverage.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <d3d12.h>
#  include <d3dcompiler.h>
#endif

#include "blackwall/gpu/pipeline_startup_limits.h"
#include "blackwall/gpu/pso_seh_guard.h"

namespace blackwall {
namespace gpu {
namespace {

#if defined(_WIN32)
// The register span the console's bindless model resolves for a table's class:
// every register of the class in the table's space lands on its own heap slot,
// so a range covering the span binds whatever register a module declares.  The
// same span the runtime-coverage twin's appended table covers.
constexpr uint32_t kCoverageRegisters = 4096u;
// The host's cap on the static samplers one signature may carry; the guest's
// own static samplers count against it first.
constexpr uint32_t kStaticSamplerCap = 2032u;
// D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND.
constexpr uint32_t kRangeOffsetAppend = 0xFFFFFFFFu;

// Issue #1199: the coverage repair's serializer call runs under the same PSO
// SEH guard the shim's root-signature helpers use. The guard switch is the same
// published policy value: unset, empty, auto and unparseable are on, the false
// words are off, and off makes the bare system call this path made before.
bool PsoCoverageGuardEnabled() {
    const std::string name(blackwall::gpu::kPsoCompilerGuardEnvVar);
    const BwPsoGuardPolicy policy =
        BwPsoGuardPolicyFromValue(std::getenv(name.c_str()));
    return policy.enabled != 0;
}

// Issue #1199 test harness probe (NOT retail ABI): when armed, the next guarded
// serializer body raises the access-violation class the guard contains instead
// of calling the host serializer. The arm is one-shot.
std::atomic<int32_t> g_coverage_serialize_fault_arm{0};

bool CoverageSerializeFaultArmed() {
    return g_coverage_serialize_fault_arm.exchange(0, std::memory_order_relaxed) != 0;
}

struct CoverageSerializeCall {
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    ID3DBlob** blob = nullptr;
    ID3DBlob** err = nullptr;
    HRESULT hr = E_FAIL;
};

// One (class, space, register) a used-table row accounts for, classified the
// way the lift classifies it (`ClassOfUsedEntry`).
#endif  // _WIN32

DescriptorClass ClassOfRow(uint32_t root_type, uint32_t resource_type) {
    switch (root_type) {
        case 2u: return DescriptorClass::kCbv;
        case 3u: return DescriptorClass::kSrv;
        case 4u: return DescriptorClass::kUav;
        default: break;
    }
    switch (resource_type) {
        case 13u: return DescriptorClass::kCbv;   // ResourceKind::kCbuffer
        case 14u: return DescriptorClass::kSampler;  // ResourceKind::kSampler
        default: break;
    }
    return DescriptorClass::kSrv;
}

uint32_t RangeTypeOfClass(DescriptorClass cls) {
    return static_cast<uint32_t>(cls);
}

#if defined(_WIN32)
D3D12_SHADER_VISIBILITY VisibilityOfStage(uint32_t stage_visibility) {
    return static_cast<D3D12_SHADER_VISIBILITY>(stage_visibility);
}

struct SourceRange {
    uint32_t range_type = 0;
    uint32_t base = 0;
    uint32_t num = 0;
    uint32_t space = 0;
    uint32_t visibility = 0;
};

// Reads `blob`'s own descriptor ranges into `ranges` and its parameters (in
// order, tables carrying their range counts) into `params`, so a rebuild can
// walk both.  A 1.0 blob's parameters are normalized to the 1.1 form here.
bool DeserializeRanges(const uint8_t* blob, size_t bytes, std::vector<SourceRange>& ranges,
                       std::vector<D3D12_ROOT_PARAMETER1>& params,
                       std::vector<D3D12_STATIC_SAMPLER_DESC>& samplers, uint32_t& flags) {
    ranges.clear();
    params.clear();
    samplers.clear();
    flags = 0u;
    if (blob == nullptr || bytes == 0) return false;
    ID3D12VersionedRootSignatureDeserializer* deserializer = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(
            blob, bytes, __uuidof(ID3D12VersionedRootSignatureDeserializer),
            reinterpret_cast<void**>(&deserializer))) ||
        deserializer == nullptr) {
        return false;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* src = deserializer->GetUnconvertedRootSignatureDesc();
    if (src == nullptr ||
        (src->Version != D3D_ROOT_SIGNATURE_VERSION_1_0 &&
         src->Version != D3D_ROOT_SIGNATURE_VERSION_1_1)) {
        deserializer->Release();
        return false;
    }
    const D3D12_ROOT_PARAMETER1* params1 =
        src->Version == D3D_ROOT_SIGNATURE_VERSION_1_1 ? src->Desc_1_1.pParameters : nullptr;
    const D3D12_ROOT_PARAMETER* params0 =
        src->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? src->Desc_1_0.pParameters : nullptr;
    const UINT param_count = src->Version == D3D_ROOT_SIGNATURE_VERSION_1_1
                                 ? src->Desc_1_1.NumParameters
                                 : (src->Version == D3D_ROOT_SIGNATURE_VERSION_1_0
                                        ? src->Desc_1_0.NumParameters
                                        : 0u);
    const D3D12_STATIC_SAMPLER_DESC* samplers1 =
        src->Version == D3D_ROOT_SIGNATURE_VERSION_1_1 ? src->Desc_1_1.pStaticSamplers : nullptr;
    const D3D12_STATIC_SAMPLER_DESC* samplers0 =
        src->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? src->Desc_1_0.pStaticSamplers : nullptr;
    const UINT sampler_count = src->Version == D3D_ROOT_SIGNATURE_VERSION_1_1
                                   ? src->Desc_1_1.NumStaticSamplers
                                   : (src->Version == D3D_ROOT_SIGNATURE_VERSION_1_0
                                          ? src->Desc_1_0.NumStaticSamplers
                                          : 0u);
    flags = src->Version == D3D_ROOT_SIGNATURE_VERSION_1_1
                ? src->Desc_1_1.Flags
                : (src->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? src->Desc_1_0.Flags : 0u);
    for (UINT p = 0; p < param_count; ++p) {
        D3D12_ROOT_PARAMETER1 dst{};
        if (params1 != nullptr) {
            dst = params1[p];
        } else {
            dst.ParameterType = params0[p].ParameterType;
            dst.ShaderVisibility = params0[p].ShaderVisibility;
            if (dst.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                dst.Constants.ShaderRegister = params0[p].Constants.ShaderRegister;
                dst.Constants.RegisterSpace = params0[p].Constants.RegisterSpace;
                dst.Constants.Num32BitValues = params0[p].Constants.Num32BitValues;
            } else {
                dst.Descriptor.ShaderRegister = params0[p].Descriptor.ShaderRegister;
                dst.Descriptor.RegisterSpace = params0[p].Descriptor.RegisterSpace;
            }
            if (dst.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                dst.DescriptorTable.NumDescriptorRanges =
                    params0[p].DescriptorTable.NumDescriptorRanges;
            }
        }
        if (dst.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            for (UINT r = 0; r < dst.DescriptorTable.NumDescriptorRanges; ++r) {
                SourceRange rg{};
                if (params1 != nullptr) {
                    const D3D12_DESCRIPTOR_RANGE1& x = params1[p].DescriptorTable.pDescriptorRanges[r];
                    rg = {static_cast<uint32_t>(x.RangeType), x.BaseShaderRegister,
                          x.NumDescriptors, x.RegisterSpace,
                          static_cast<uint32_t>(dst.ShaderVisibility)};
                } else {
                    const D3D12_DESCRIPTOR_RANGE& x = params0[p].DescriptorTable.pDescriptorRanges[r];
                    rg = {static_cast<uint32_t>(x.RangeType), x.BaseShaderRegister,
                          x.NumDescriptors, x.RegisterSpace,
                          static_cast<uint32_t>(dst.ShaderVisibility)};
                }
                ranges.push_back(rg);
            }
        }
        params.push_back(dst);
    }
    for (UINT s = 0; s < sampler_count; ++s) {
        samplers.push_back(samplers1 != nullptr ? samplers1[s] : samplers0[s]);
    }
    deserializer->Release();
    return true;
}

// Every register a root constant or root descriptor of `cls` in `space`
// occupies: the host reads those registers as binds of the class, and a
// coverage range overlapping one refuses the signature at serialize.
void RootBindsOfClass(const std::vector<D3D12_ROOT_PARAMETER1>& params, DescriptorClass cls,
                      uint32_t space, std::vector<std::pair<uint32_t, uint32_t>>& out) {
    out.clear();
    for (const D3D12_ROOT_PARAMETER1& p : params) {
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
            p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
            p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            const DescriptorClass bound =
                p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV   ? DescriptorClass::kCbv
                : p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? DescriptorClass::kSrv
                                                                   : DescriptorClass::kUav;
            if (bound != cls || p.Descriptor.RegisterSpace != space) continue;
            out.emplace_back(p.Descriptor.ShaderRegister, 1u);
        } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            // A root constant sits in the constant-buffer register space at
            // the register it names.
            if (cls != DescriptorClass::kCbv || p.Constants.RegisterSpace != space) continue;
            out.emplace_back(p.Constants.ShaderRegister, 1u);
        }
    }
    std::sort(out.begin(), out.end());
}

// The complement of `taken` inside [0, kCoverageRegisters), as merged gaps.
void ComplementGaps(const std::vector<std::pair<uint32_t, uint32_t>>& taken,
                    std::vector<std::pair<uint32_t, uint32_t>>& out) {
    out.clear();
    uint32_t at = 0;
    for (const auto& span : taken) {
        if (span.first >= kCoverageRegisters) break;
        if (span.first > at) out.emplace_back(at, span.first - at);
        at = std::max(at, std::min(span.first + span.second, kCoverageRegisters));
    }
    if (at < kCoverageRegisters) out.emplace_back(at, kCoverageRegisters - at);
}

#endif  // _WIN32

}  // namespace

#if defined(_WIN32)
extern "C" long BW_PSO_SEH_CALL CoverageSerializeVersionedRootSigBody(void* context);
#endif

void DeclaredSpansFromUsedRows(const rdna2::UsedResourceEntry* rows, size_t count,
                               uint32_t stage_visibility,
                               std::vector<DeclaredDescriptorSpan>& out) {
    out.clear();
    if (rows == nullptr || count == 0) return;
    // The lift groups the rows of one root parameter and class into one
    // declared range (`CollectBindings`): the span starts at the first row's
    // register and covers as many descriptors as the rows span, and the space
    // is the first row's - a later row's space is taken only when the first
    // stated none.  The same grouping here is what the module declares, so the
    // coverage check answers the shape the host validates.
    struct Group {
        DescriptorClass cls;
        uint32_t root_slot;
        uint32_t space;
        uint32_t lower;
        uint32_t high;
    };
    std::vector<Group> groups;
    for (size_t i = 0; i < count; ++i) {
        const rdna2::UsedResourceEntry& row = rows[i];
        const DescriptorClass cls = ClassOfRow(row.root_type, row.resource_type);
        Group* group = nullptr;
        for (Group& g : groups) {
            if (g.cls == cls && g.root_slot == row.root_slot) {
                group = &g;
                break;
            }
        }
        if (group == nullptr) {
            groups.push_back({cls, row.root_slot, row.register_space, row.lower_bound,
                              row.lower_bound});
            group = &groups.back();
        } else {
            group->lower = std::min(group->lower, row.lower_bound);
            group->high = std::max(group->high, row.lower_bound);
            if (group->space == 0u) group->space = row.register_space;
        }
    }
    for (const Group& g : groups) {
        DeclaredDescriptorSpan span{};
        span.range_type = RangeTypeOfClass(g.cls);
        span.space = g.space;
        span.base = g.lower;
        span.count = g.high - g.lower + 1u;
        span.stage_visibility = stage_visibility;
        out.push_back(span);
    }
}

#if defined(_WIN32)
bool RootSignatureCoversSpans(const uint8_t* blob, size_t bytes,
                              const DeclaredDescriptorSpan* spans, size_t span_count) {
    if (span_count == 0) return true;
    std::vector<SourceRange> ranges;
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    uint32_t flags = 0u;
    if (!DeserializeRanges(blob, bytes, ranges, params, samplers, flags)) return false;
    for (size_t i = 0; i < span_count; ++i) {
        const DeclaredDescriptorSpan& span = spans[i];
        bool covered = false;
        for (const SourceRange& r : ranges) {
            if (r.range_type != span.range_type || r.space != span.space) continue;
            if (r.visibility != D3D12_SHADER_VISIBILITY_ALL &&
                r.visibility != VisibilityOfStage(span.stage_visibility)) {
                continue;
            }
            const uint64_t end64 =
                r.num == kRangeOffsetAppend
                    ? kCoverageRegisters
                    : static_cast<uint64_t>(r.base) + r.num;
            const uint32_t end = static_cast<uint32_t>(
                std::min<uint64_t>(end64, kCoverageRegisters));
            if (r.base <= span.base && end >= span.base + span.count) {
                covered = true;
                break;
            }
        }
        // A static sampler occupies its own (space, register): the bind a
        // one-register sampler span needs when no table range names it.
        if (!covered && span.range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER &&
            span.count == 1u) {
            for (const D3D12_STATIC_SAMPLER_DESC& s : samplers) {
                if (s.RegisterSpace == span.space && s.ShaderRegister == span.base) {
                    covered = true;
                    break;
                }
            }
        }
        if (!covered) return false;
    }
    return true;
}

bool BuildRootSignatureCoverage(const uint8_t* blob, size_t bytes,
                                std::vector<uint8_t>& out_blob) {
    out_blob.clear();
    std::vector<SourceRange> ranges;
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    uint32_t flags = 0u;
    if (!DeserializeRanges(blob, bytes, ranges, params, samplers, flags)) return false;
    // The spaces the repair covers: space 0 always (the registers the console
    // model implies beside the blob's own), then every space the blob's own
    // ranges and static samplers name.
    std::vector<uint32_t> spaces;
    spaces.push_back(0u);
    const auto note_space = [&spaces](uint32_t space) {
        if (std::find(spaces.begin(), spaces.end(), space) == spaces.end()) {
            spaces.push_back(space);
        }
    };
    for (const SourceRange& r : ranges) note_space(r.space);
    for (const D3D12_STATIC_SAMPLER_DESC& s : samplers) note_space(s.RegisterSpace);
    // The classes each table covers: the ones the blob itself binds, plus the
    // three register classes for space 0, so a module declaring a register the
    // blob's own tables leave out is bound all the same.  The space-0 classes
    // ride the first table parameter; a blob with no table parameter gets one
    // appended for them.
    size_t first_table = params.size();
    for (size_t p = 0; p < params.size(); ++p) {
        if (params[p].ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            first_table = p;
            break;
        }
    }
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> table_storage(params.size());
    UINT range_at = 0;
    for (size_t p = 0; p < params.size(); ++p) {
        D3D12_ROOT_PARAMETER1& param = params[p];
        if (param.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        const UINT source_count = param.DescriptorTable.NumDescriptorRanges;
        std::vector<std::pair<uint32_t, uint32_t>> classes;  // (range type, space)
        for (UINT r = 0; r < source_count; ++r) {
            const SourceRange& rg = ranges[range_at + r];
            const auto key = std::make_pair(rg.range_type, rg.space);
            if (std::find(classes.begin(), classes.end(), key) == classes.end()) {
                classes.push_back(key);
            }
        }
        range_at += source_count;
        if (p == first_table) {
            const auto srv0 = std::make_pair(
                static_cast<uint32_t>(D3D12_DESCRIPTOR_RANGE_TYPE_SRV), 0u);
            const auto uav0 = std::make_pair(
                static_cast<uint32_t>(D3D12_DESCRIPTOR_RANGE_TYPE_UAV), 0u);
            const auto cbv0 = std::make_pair(
                static_cast<uint32_t>(D3D12_DESCRIPTOR_RANGE_TYPE_CBV), 0u);
            for (const auto& key : {srv0, uav0, cbv0}) {
                if (std::find(classes.begin(), classes.end(), key) == classes.end()) {
                    classes.push_back(key);
                }
            }
        }
        table_storage[p].clear();
        for (const auto& key : classes) {
            const DescriptorClass cls =
                key.first == D3D12_DESCRIPTOR_RANGE_TYPE_UAV   ? DescriptorClass::kUav
                : key.first == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? DescriptorClass::kCbv
                : key.first == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ? DescriptorClass::kSampler
                                                                   : DescriptorClass::kSrv;
            if (cls == DescriptorClass::kSampler) {
                // A sampler range cannot share a table with the register
                // classes; the coverage below answers samplers with static
                // samplers instead.  A sampler class key reaches here only
                // from a blob whose own table carried one - keep its span.
                for (const SourceRange& r : ranges) {
                    if (r.range_type != key.first || r.space != key.second) continue;
                    D3D12_DESCRIPTOR_RANGE1 out{};
                    out.RangeType = static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(r.range_type);
                    out.BaseShaderRegister = r.base;
                    out.NumDescriptors = r.num;
                    out.RegisterSpace = r.space;
                    out.OffsetInDescriptorsFromTableStart = kRangeOffsetAppend;
                    out.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
                    table_storage[p].push_back(out);
                }
                continue;
            }
            std::vector<std::pair<uint32_t, uint32_t>> taken;
            RootBindsOfClass(params, cls, key.second, taken);
            // The blob's own table ranges of the class are binds too - and the
            // rebuilt range replaces them, so they do not constrain it.
            std::vector<std::pair<uint32_t, uint32_t>> gaps;
            ComplementGaps(taken, gaps);
            for (const auto& gap : gaps) {
                D3D12_DESCRIPTOR_RANGE1 out{};
                out.RangeType = static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(key.first);
                out.BaseShaderRegister = gap.first;
                out.NumDescriptors = gap.second;
                out.RegisterSpace = key.second;
                out.OffsetInDescriptorsFromTableStart = kRangeOffsetAppend;
                out.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
                table_storage[p].push_back(out);
            }
        }
        param.DescriptorTable.NumDescriptorRanges =
            static_cast<UINT>(table_storage[p].size());
    }
    // The rebuilt tables own their ranges; a blob with no table parameter gets
    // one appended for the space-0 classes the modules' fallback declarations
    // read.
    bool has_table = false;
    for (const D3D12_ROOT_PARAMETER1& p : params) {
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) has_table = true;
    }
    if (!has_table) {
        D3D12_ROOT_PARAMETER1 table{};
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        table.DescriptorTable.NumDescriptorRanges = 0u;
        params.push_back(table);
        table_storage.emplace_back();
        std::vector<std::pair<uint32_t, uint32_t>> classes;
        for (uint32_t type : {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
                              D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
                              D3D12_DESCRIPTOR_RANGE_TYPE_CBV}) {
            classes.emplace_back(type, 0u);
        }
        for (const auto& key : classes) {
            const DescriptorClass cls =
                key.first == D3D12_DESCRIPTOR_RANGE_TYPE_UAV   ? DescriptorClass::kUav
                : key.first == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? DescriptorClass::kCbv
                                                               : DescriptorClass::kSrv;
            std::vector<std::pair<uint32_t, uint32_t>> taken;
            RootBindsOfClass(params, cls, key.second, taken);
            std::vector<std::pair<uint32_t, uint32_t>> gaps;
            ComplementGaps(taken, gaps);
            for (const auto& gap : gaps) {
                D3D12_DESCRIPTOR_RANGE1 out{};
                out.RangeType = static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(key.first);
                out.BaseShaderRegister = gap.first;
                out.NumDescriptors = gap.second;
                out.RegisterSpace = key.second;
                out.OffsetInDescriptorsFromTableStart = kRangeOffsetAppend;
                out.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
                table_storage.back().push_back(out);
            }
        }
        params.back().DescriptorTable.NumDescriptorRanges =
            static_cast<UINT>(table_storage.back().size());
    }
    // Sampler coverage takes the static-sampler form: stand-in samplers for
    // the registers the blob's own static samplers do not occupy, low
    // registers first, within the host's cap.  The cap is one signature's,
    // not one space's, so it is split evenly across the spaces covered - the
    // declared sampler registers the boot's records carry sit far below it in
    // every space, and one space eating the whole cap would leave the others
    // exactly the under-bind the repair answers.
    uint32_t sampler_budget =
        samplers.size() < kStaticSamplerCap
            ? kStaticSamplerCap - static_cast<uint32_t>(samplers.size())
            : 0u;
    const uint32_t per_space =
        std::max<uint32_t>(1u, sampler_budget / static_cast<uint32_t>(spaces.size()));
    for (const uint32_t space : spaces) {
        if (sampler_budget == 0u) break;
        const uint32_t space_limit = std::min(per_space, sampler_budget);
        uint32_t used_in_space = 0u;
        std::vector<std::pair<uint32_t, uint32_t>> taken;
        for (const D3D12_STATIC_SAMPLER_DESC& s : samplers) {
            if (s.RegisterSpace == space) taken.emplace_back(s.ShaderRegister, 1u);
        }
        std::sort(taken.begin(), taken.end());
        std::vector<std::pair<uint32_t, uint32_t>> gaps;
        ComplementGaps(taken, gaps);
        for (const auto& gap : gaps) {
            for (uint32_t reg = gap.first;
                 reg < gap.first + gap.second && used_in_space < space_limit; ++reg) {
                D3D12_STATIC_SAMPLER_DESC stand_in{};
                stand_in.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
                stand_in.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                stand_in.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                stand_in.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                stand_in.MipLODBias = 0.0f;
                stand_in.MaxAnisotropy = 1;
                stand_in.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                stand_in.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
                stand_in.MinLOD = 0.0f;
                stand_in.MaxLOD = D3D12_FLOAT32_MAX;
                stand_in.ShaderRegister = reg;
                stand_in.RegisterSpace = space;
                stand_in.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                samplers.push_back(stand_in);
                ++used_in_space;
                --sampler_budget;
            }
        }
    }
    // The parameters point into the owning storage, fixed once it is final.
    for (size_t p = 0; p < params.size(); ++p) {
        if (params[p].ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        params[p].DescriptorTable.pDescriptorRanges = table_storage[p].data();
    }
    if (flags == 0u) {
        flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    } else {
        // The input assembler feeds the vertex inputs the records' programs
        // read, so the repair always allows the layout the host description
        // names, the way the stages' own union does.
        flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    }
    D3D12_ROOT_SIGNATURE_DESC1 desc{};
    desc.NumParameters = static_cast<UINT>(params.size());
    desc.pParameters = params.data();
    desc.NumStaticSamplers = static_cast<UINT>(samplers.size());
    desc.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
    desc.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(flags);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned{};
    versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    versioned.Desc_1_1 = desc;
    ID3DBlob* serialized = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = E_FAIL;
    if (PsoCoverageGuardEnabled()) {
        CoverageSerializeCall call;
        call.desc = &versioned;
        call.blob = &serialized;
        call.err = &errors;
        BwPsoCompileFault fault{};
        const long answer = BwPsoGuardedCompile(&CoverageSerializeVersionedRootSigBody, &call,
                                                "CoverageRootSignatureSerialize", 0, 0, &fault);
        if (fault.handled != 0) {
            // The serializer may have published a blob before it faulted. Release
            // and clear both out pointers so no half-built blob survives and the
            // caller answers the same refusal a failed serialize gives.
            if (serialized != nullptr) {
                serialized->Release();
                serialized = nullptr;
            }
            if (errors != nullptr) {
                errors->Release();
                errors = nullptr;
            }
            out_blob.clear();
            return false;
        }
        hr = static_cast<HRESULT>(answer);
    } else {
        hr = D3D12SerializeVersionedRootSignature(&versioned, &serialized, &errors);
    }
    if (errors != nullptr) errors->Release();
    if (FAILED(hr) || serialized == nullptr) return false;
    out_blob.assign(static_cast<const uint8_t*>(serialized->GetBufferPointer()),
                    static_cast<const uint8_t*>(serialized->GetBufferPointer()) +
                        serialized->GetBufferSize());
    serialized->Release();
    return !out_blob.empty();
}

extern "C" long BW_PSO_SEH_CALL CoverageSerializeVersionedRootSigBody(void* context) {
    auto* call = static_cast<CoverageSerializeCall*>(context);
    if (CoverageSerializeFaultArmed()) {
        // A write through a null pointer the serializer cannot check: the shape
        // of the driver fault the guard contains.
        *reinterpret_cast<volatile int32_t*>(static_cast<uintptr_t>(0)) = 1;
    }
    call->hr = D3D12SerializeVersionedRootSignature(
        call->desc, call->blob, call->err);
    return static_cast<long>(call->hr);
}

void BwPsoSignatureCoverageArmSerializeFault(int32_t armed) {
    g_coverage_serialize_fault_arm.store(armed != 0 ? 1 : 0, std::memory_order_relaxed);
}
#else
bool RootSignatureCoversSpans(const uint8_t* /*blob*/, size_t /*bytes*/,
                              const DeclaredDescriptorSpan* /*spans*/, size_t span_count) {
    return span_count == 0;
}

bool BuildRootSignatureCoverage(const uint8_t* /*blob*/, size_t /*bytes*/,
                                std::vector<uint8_t>& /*out_blob*/) {
    return false;
}

void BwPsoSignatureCoverageArmSerializeFault(int32_t /*armed*/) {}
#endif

}  // namespace gpu
}  // namespace blackwall
