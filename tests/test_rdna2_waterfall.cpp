// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F4: RDNA2 waterfall loops.  A bindless shader's scalarized walk over a
// divergent set of descriptor indices is recognized on the control flow the
// structuring names, and lifted to shader model 6.6 non-uniform heap indexing:
// one `dx.op.createHandleFromHeap` per lane instead of one loop pass per
// distinct index.  Every lifted container here is checked by dxil.dll.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#include "blackwall/gpu/dxil_validator.h"
#include "skip_report.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/rdna2_waterfall.h"
#include "blackwall/gpu/shader_ir.h"

#define SX_CHECK(cond)                                                     \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::cerr << "[test_rdna2_waterfall] FAILED: " #cond            \
                      << " at line " << __LINE__ << "\n";                  \
            return 1;                                                      \
        }                                                                  \
    } while (0)

namespace {

constexpr const char* kTestName = "test_rdna2_waterfall";

// The recognition and lowering checks are device-free and always run. The
// optional dxil.dll validation and the live D3D12 dispatch are recorded as
// skipped parts through the CTest skip contract, once each, and the run closes
// with the summary line.
unsigned g_skipped_parts = 0;
bool g_dxil_part_reported = false;
bool g_dispatch_part_reported = false;

void NoteSkippedPart(const char* part, const std::string& reason, bool& reported) {
    if (reported) return;
    reported = true;
    blackwall::test::ReportSkippedPart(kTestName, part, reason);
    ++g_skipped_parts;
}

using namespace blackwall;
using namespace blackwall::rdna2;

// GFX10 encodings the programs below are written in.
constexpr uint32_t kSop1OrSaveexecB64 = 0x025;
constexpr uint32_t kSop2Andn2B64 = 0x015;
constexpr uint32_t kSop2LshlB32 = 0x01E;
constexpr uint32_t kSoppEndpgm = 0x001;
constexpr uint32_t kSoppCbranchExecnz = 0x009;
constexpr uint32_t kVop1ReadfirstlaneB32 = 0x002;
constexpr uint32_t kVop2AndB32 = 0x01B;
constexpr uint32_t kVop2LshlrevB32 = 0x01A;
constexpr uint32_t kVop3MbcntLoU32B32 = 0x365;
constexpr uint32_t kSmemLoadDwordx4 = 0x002;
constexpr uint32_t kMubufLoadDword = 0x00C;
constexpr uint32_t kMubufStoreDword = 0x01C;
constexpr uint32_t kMimgSample = 0x020;
constexpr uint32_t kExecRegister = 126;
// An inline constant: 128 + n is the integer n, and 193 is -1.
constexpr uint32_t Inline(uint32_t n) { return 128u + n; }
constexpr uint32_t kNullSoffset = 0x7Fu;

/// A small assembler for the instructions these programs are made of.
struct Asm {
    std::vector<uint8_t> code;

    size_t pc() const { return code.size(); }

    void word(uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
    }
    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | ssrc0);
    }
    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x2u << 30) | (op << 23) | (sdst << 16) | (ssrc1 << 8) | ssrc0);
    }
    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | src0);
    }
    void vop2(uint32_t op, uint32_t vdst, uint32_t vsrc1, uint32_t src0) {
        word((op << 25) | (vdst << 17) | (vsrc1 << 9) | src0);
    }
    /// `v_mbcnt_lo_u32_b32 vdst, -1, 0`: the lane's own number.
    void lane_id(uint32_t vdst) {
        word((0x35u << 26) | (kVop3MbcntLoU32B32 << 16) | vdst);
        word((Inline(0) << 9) | 193u);
    }
    /// `s_load_dwordx4 s[sdata:sdata+3], s[4:5], s[soffset]`.
    void smem_load_dwordx4(uint32_t sdata, uint32_t soffset) {
        word((0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (sdata << 6) | (4u >> 1));
        word(soffset << 25);
    }
    /// `buffer_load_dword|buffer_store_dword vdata, vaddr, s[srsrc*4:...], 0
    /// offen`: the resource field is written in units of four dwords.
    void mubuf(uint32_t op, uint32_t vdata, uint32_t vaddr, uint32_t srsrc) {
        word((0x38u << 26) | (op << 18) | (1u << 12));
        word((srsrc << 16) | (vdata << 8) | vaddr | (kNullSoffset << 24));
    }
    /// `image_sample v[vdata:vdata+3], v[vaddr:vaddr+1], s[srsrc:srsrc+7],
    /// s[ssampler:ssampler+3]`, both descriptor fields in four-dword units.
    void image_sample(uint32_t vdata, uint32_t vaddr, uint32_t srsrc, uint32_t ssampler) {
        word((0x3Cu << 26) | (kMimgSample << 18) | (1u << 3) | (0xFu << 8));
        word((ssampler << 21) | (srsrc << 16) | (vdata << 8) | vaddr);
    }
    void stop() { word((0x17Fu << 23) | (kSoppEndpgm << 16)); }

    /// A branch whose target is filled in once it is known.
    struct Branch {
        size_t at = 0;
        uint32_t op = 0;
    };
    Branch sopp(uint32_t op) {
        Branch branch{pc(), op};
        word(0);
        return branch;
    }
    void bind(const Branch& branch, size_t target) {
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(branch.at) - 4) / 4;
        const uint32_t w = (0x17Fu << 23) | (branch.op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[branch.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((w >> (i * 8)) & 0xFFu);
        }
    }
};

NativeProgram ComputeProgram(const std::vector<uint8_t>& code) {
    NativeProgram program{};
    program.stage = HwStage::Cs;
    program.threads = {64u, 1u, 1u};
    program.wave64 = true;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = code;
    return program;
}

/// The scalarized waterfall walk over four buffers:
///
///   v0 = lane id; v2 = v0 & 3; v5 = v0 * 4; v6 = v0 * 4
///   s_or_saveexec_b64 s[0:1], -1        ; the wave's mask is saved
/// header: v_readfirstlane_b32 s2, v2    ; one lane's descriptor index
///   s_lshl_b32 s3, s2, 4                ; that index's descriptor
///   s_load_dwordx4 s[16:19], s[4:5], s3
///   buffer_load_dword v4, v5, s[16:23], 0 offen
///   s_andn2_b64 exec, exec, s[8:9]      ; the lanes it served are retired
///   s_cbranch_execnz header
/// exit: buffer_store_dword v4, v6, s[12:15], 0 offen
std::vector<uint8_t> BufferWaterfallCode() {
    Asm a;
    a.lane_id(0u);                              // v0 = lane id
    a.vop2(kVop2AndB32, 2u, 0u, Inline(3));     // v2 = v0 & 3
    a.vop2(kVop2LshlrevB32, 5u, 0u, Inline(2)); // v5 = v0 * 4
    a.vop2(kVop2LshlrevB32, 6u, 0u, Inline(2)); // v6 = v0 * 4
    a.sop1(kSop1OrSaveexecB64, 0u, 193u);       // s[0:1] = EXEC, EXEC = -1
    const size_t header = a.pc();
    a.vop1(kVop1ReadfirstlaneB32, 2u, 0x100u);  // s2 = v_readfirstlane(v2)
    a.sop2(kSop2LshlB32, 3u, 2u, Inline(4));    // s3 = s2 * 16
    a.smem_load_dwordx4(16u, 3u);               // s[16:19] = the descriptor
    a.mubuf(kMubufLoadDword, 4u, 5u, 4u);       // v4 = the buffer's dword
    a.sop2(kSop2Andn2B64, kExecRegister, kExecRegister, 8u);  // EXEC &= ~s[8:9]
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.mubuf(kMubufStoreDword, 4u, 6u, 3u);      // the fixed output binding
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// The same walk over four texture-and-sampler pairs: both the texture the
/// index selects and the sampler beside it come out of a heap.
std::vector<uint8_t> TextureWaterfallCode() {
    Asm a;
    a.lane_id(0u);
    a.vop2(kVop2AndB32, 2u, 0u, Inline(3));     // v2 = v0 & 3
    a.vop2(kVop2LshlrevB32, 8u, 0u, Inline(2)); // v8 = v0 * 4: the address
    a.sop1(kSop1OrSaveexecB64, 0u, 193u);
    const size_t header = a.pc();
    a.vop1(kVop1ReadfirstlaneB32, 2u, 0x100u);  // s2 = v_readfirstlane(v2)
    a.sop2(kSop2LshlB32, 3u, 2u, Inline(4));    // s3 = s2 * 16
    a.smem_load_dwordx4(16u, 3u);               // the texture's descriptor
    a.smem_load_dwordx4(24u, 3u);               // the sampler's descriptor
    a.image_sample(4u, 8u, 4u, 6u);             // v4, s[16:23], s[24:27]
    a.sop2(kSop2Andn2B64, kExecRegister, kExecRegister, 8u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.mubuf(kMubufStoreDword, 4u, 8u, 3u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

/// A loop that peels a lane's index but never selects a descriptor with it: an
/// ordinary scalarized loop, not a waterfall one, so it must be left alone.
std::vector<uint8_t> PeelingLoopWithoutDescriptor() {
    Asm a;
    a.lane_id(0u);
    a.sop1(kSop1OrSaveexecB64, 0u, 193u);
    const size_t header = a.pc();
    a.vop1(kVop1ReadfirstlaneB32, 2u, 0x100u);
    a.vop2(kVop2AndB32, 3u, 0u, Inline(1));
    a.sop2(kSop2Andn2B64, kExecRegister, kExecRegister, 8u);
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.mubuf(kMubufStoreDword, 3u, 0u, 3u);
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

// The SFI0 bits a module that indexes a descriptor heap must carry, the same
// two dxc sets for `ResourceDescriptorHeap[...]` and `SamplerDescriptorHeap[...]`.
constexpr uint64_t kSfi0ResourceHeap = 0x02000000ull;
constexpr uint64_t kSfi0SamplerHeap = 0x04000000ull;

/// The SFI0 feature mask of a DXBC container: the D3D12 shader features the
/// module needs, which is where a heap index has to be stated.
bool Sfi0Mask(const std::vector<uint8_t>& dxbc, uint64_t& mask) {
    if (dxbc.size() < 32 || std::memcmp(dxbc.data(), "DXBC", 4) != 0) return false;
    uint32_t count = 0;
    std::memcpy(&count, dxbc.data() + 28, 4);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t offset = 0;
        std::memcpy(&offset, dxbc.data() + 32 + 4 * i, 4);
        if (offset + 16 > dxbc.size()) return false;
        if (std::memcmp(dxbc.data() + offset, "SFI0", 4) != 0) continue;
        std::memcpy(&mask, dxbc.data() + offset + 8, 8);
        return true;
    }
    return false;
}

/// Validates a lifted container with dxil.dll.  `what` names the case so a
/// failure says which one it was.
bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const dxil::DxilValidationResult vr = dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        NoteSkippedPart("dxil-validation", "dxil.dll not found (" + vr.error + ")",
                        g_dxil_part_reported);
        return true;
    }
    if (!vr.passed) {
        std::cerr << "[FAIL] " << what << " DXIL validation error: " << vr.error << "\n";
        return false;
    }
    return true;
}

}  // namespace

#if defined(_WIN32)

#include <windows.h>

#include <d3d12.h>

#include "blackwall/gpu/d3d12_backend.h"

namespace {

constexpr uint32_t kLanes = 64u;
constexpr uint32_t kElements = kLanes;

template <typename T>
void SafeRelease(T*& object) {
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

std::string BlobText(ID3DBlob* blob) {
    if (blob == nullptr) return {};
    return std::string(static_cast<const char*>(blob->GetBufferPointer()), blob->GetBufferSize());
}

enum class DispatchStatus { Ok, Unavailable, Failed };

/// Makes a buffer the shader can reach.  `upload` puts it on the upload heap,
/// which is where the inputs and the descriptor table live; the output is a
/// default-heap buffer so its contents can be copied back.
bool MakeBuffer(ID3D12Device* device, uint64_t bytes, bool upload, const void* content,
                ID3D12Resource** out, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    if (!upload) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const HRESULT created =
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                        IID_PPV_ARGS(out));
    if (FAILED(created)) {
        return false;
    }
    if (content != nullptr) {
        void* mapped = nullptr;
        const D3D12_RANGE read_range{0, 0};
        if (FAILED((*out)->Map(0, &read_range, &mapped)) || mapped == nullptr) return false;
        std::memcpy(mapped, content, static_cast<size_t>(bytes));
        (*out)->Unmap(0, nullptr);
    }
    return true;
}

/// Dispatches a lifted waterfall-loop shader over one wave with divergent
/// per-lane descriptor indices and reads the output back.
///
/// The lifted shader reads `ResourceDescriptorHeap[lane & 3]` at the lane's own
/// element and stores that to the fixed output binding, so what it has to
/// produce is the four input buffers interleaved by lane.
DispatchStatus DispatchWaterfallShader(ID3D12Device* device, const std::vector<uint8_t>& dxbc,
                                      std::vector<uint32_t>& out, std::string& why) {
    if (device == nullptr) {
        why = "no device";
        return DispatchStatus::Unavailable;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1,
                                              sizeof(options1))) &&
        options1.WaveLaneCountMax < 64u) {
        // The lifted module declares the console's wave width (tag 11 of
        // `dx.entryPoints`), so a device whose waves hold fewer lanes refuses
        // it outright.  A software adapter inside a virtual machine reports
        // four lanes, which is narrower than any console wave.
        why = "the device's waves hold at most " + std::to_string(options1.WaveLaneCountMax) +
              " lanes, and the lifted module declares 64";
        return DispatchStatus::Unavailable;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL model{};
    model.HighestShaderModel = D3D_SHADER_MODEL_6_6;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) ||
        model.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
        why = "the device does not support shader model 6.6";
        return DispatchStatus::Unavailable;
    }

    // The root signature: the descriptor table the shader's own descriptor load
    // reads (as the root CBV at b4), and the heap the indices and the
    // fixed output binding come out of (four SRVs from t16 and one UAV at u12).
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 4;
    ranges[0].BaseShaderRegister = 16;
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 12;
    ranges[1].RegisterSpace = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 4;

    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].Descriptor.ShaderRegister = 4;
    parameters[0].Descriptor.RegisterSpace = 0;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 2;
    parameters[1].DescriptorTable.pDescriptorRanges = ranges;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC signature_desc{};
    signature_desc.NumParameters = 2;
    signature_desc.pParameters = parameters;
    signature_desc.NumStaticSamplers = 0;
    signature_desc.pStaticSamplers = nullptr;
    signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* signature_blob = nullptr;
    ID3DBlob* error_blob = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&signature_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                             &signature_blob, &error_blob);
    if (FAILED(hr) || signature_blob == nullptr) {
        why = "D3D12SerializeRootSignature failed: " + BlobText(error_blob);
        SafeRelease(error_blob);
        return DispatchStatus::Failed;
    }
    ID3D12RootSignature* root_signature = nullptr;
    hr = device->CreateRootSignature(0, signature_blob->GetBufferPointer(),
                                     signature_blob->GetBufferSize(),
                                     IID_PPV_ARGS(&root_signature));
    SafeRelease(signature_blob);
    SafeRelease(error_blob);
    if (FAILED(hr)) {
        why = "CreateRootSignature failed";
        return DispatchStatus::Failed;
    }

    // The four descriptor-selected inputs, the output, the readback and the
    // descriptor table the shader loads a descriptor out of.
    std::vector<uint32_t> inputs(4u * kElements);
    for (uint32_t buffer = 0; buffer < 4u; ++buffer) {
        for (uint32_t element = 0; element < kElements; ++element) {
            inputs[buffer * kElements + element] = 1000u * (buffer + 1u) + element;
        }
    }
    const std::vector<uint32_t> table(16384u, 0u);  // 64 KB, the size a CBV declares
    ID3D12Resource* input_resources[4]{};
    ID3D12Resource* output = nullptr;
    ID3D12Resource* readback = nullptr;
    ID3D12Resource* table_resource = nullptr;
    for (uint32_t buffer = 0; buffer < 4u && why.empty(); ++buffer) {
        if (!MakeBuffer(device, sizeof(uint32_t) * kElements, true,
                        inputs.data() + buffer * kElements, &input_resources[buffer],
                        D3D12_RESOURCE_STATE_GENERIC_READ)) {
            why = "input buffer creation failed";
        }
    }
    // The output starts undefined: the shader writes every element of it.
    if (why.empty() &&
        !MakeBuffer(device, sizeof(uint32_t) * kElements, false, nullptr, &output,
                    D3D12_RESOURCE_STATE_COMMON)) {
        why = "output buffer creation failed";
    }
    if (why.empty() && !MakeBuffer(device, sizeof(uint32_t) * kElements, true, nullptr, &readback,
                                   D3D12_RESOURCE_STATE_COMMON)) {
        why = "readback buffer creation failed";
    }
    if (why.empty() &&
        !MakeBuffer(device, table.size() * sizeof(uint32_t), true, table.data(), &table_resource,
                    D3D12_RESOURCE_STATE_GENERIC_READ)) {
        why = "descriptor table buffer creation failed";
    }

    // The heap: four raw SRVs at 0..3, which is what `ResourceDescriptorHeap[0..3]`
    // names, and the output's UAV at 4.
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 5;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap* heap = nullptr;
    if (why.empty() && FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)))) {
        why = "CreateDescriptorHeap failed";
    }
    if (why.empty()) {
        const UINT stride = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t buffer = 0; buffer < 4u; ++buffer) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer.FirstElement = 0;
            srv.Buffer.NumElements = kElements;
            srv.Buffer.StructureByteStride = 0;
            srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            device->CreateShaderResourceView(input_resources[buffer], &srv, cpu);
            cpu.ptr += stride;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_UNKNOWN;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = 0;
        uav.Buffer.NumElements = kElements;
        uav.Buffer.StructureByteStride = 0;
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(output, nullptr, &uav, cpu);
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root_signature;
    pso_desc.CS = {dxbc.data(), dxbc.size()};
    ID3D12PipelineState* pso = nullptr;
    if (why.empty()) {
        hr = device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) {
            why = "the device refused the lifted shader (CreateComputePipelineState failed)";
        }
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event_handle = nullptr;
    const uint64_t fence_value = 1;
    if (why.empty()) {
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                  IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocator,
                                             nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            why = "the command objects could not be created";
        } else {
            event_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (event_handle == nullptr) why = "CreateEvent failed";
        }
    }

    if (why.empty()) {
        D3D12_RESOURCE_BARRIER to_uav{};
        to_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_uav.Transition.pResource = output;
        to_uav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_uav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        to_uav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        ID3D12DescriptorHeap* heaps[1] = {heap};
        list->SetComputeRootSignature(root_signature);
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootConstantBufferView(0, table_resource->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        list->SetPipelineState(pso);
        list->ResourceBarrier(1, &to_uav);
        list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER to_copy = to_uav;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &to_copy);
        list->CopyResource(readback, output);
        if (FAILED(list->Close())) {
            why = "the command list could not be closed";
        } else {
            ID3D12CommandList* lists[1] = {list};
            queue->ExecuteCommandLists(1, lists);
            queue->Signal(fence, fence_value);
            if (fence->GetCompletedValue() < fence_value) {
                fence->SetEventOnCompletion(fence_value, event_handle);
                WaitForSingleObject(event_handle, 10000);
            }
            if (fence->GetCompletedValue() < fence_value) {
                why = "the dispatch did not finish (a device removal, or a hang)";
            }
        }
    }

    if (why.empty()) {
        void* mapped = nullptr;
        const D3D12_RANGE write_range{0, 0};
        if (FAILED(readback->Map(0, &write_range, &mapped)) || mapped == nullptr) {
            why = "the output could not be read back";
        } else {
            out.assign(kElements, 0u);
            std::memcpy(out.data(), mapped, sizeof(uint32_t) * kElements);
            readback->Unmap(0, nullptr);
        }
    }

    if (event_handle != nullptr) CloseHandle(event_handle);
    SafeRelease(fence);
    SafeRelease(list);
    SafeRelease(allocator);
    SafeRelease(queue);
    SafeRelease(pso);
    SafeRelease(heap);
    for (ID3D12Resource*& resource : input_resources) SafeRelease(resource);
    SafeRelease(output);
    SafeRelease(readback);
    SafeRelease(table_resource);
    SafeRelease(root_signature);
    return why.empty() ? DispatchStatus::Ok : DispatchStatus::Failed;
}

}  // namespace

#endif  // _WIN32

int main() {
    // 1. The buffer walk is recognized for what it is: one natural loop, its
    //    back edge the `s_cbranch_execnz`, the index peeled out of v2, and the
    //    descriptor that index loaded.
    {
        const NativeProgram program = ComputeProgram(BufferWaterfallCode());
        IrProgram ir;
        SX_CHECK(BuildSsaIr(program.code.data(), program.code.size(), program.wave64,
                            program.vgprs, ir)
                     .ok());
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        SX_CHECK(flow.loops.size() == 1u);

        WaterfallReport report;
        SX_CHECK(RecognizeWaterfallLoops(ir, flow, report).ok());
        SX_CHECK(report.loops.size() == 1u);
        const WaterfallLoop& loop = report.loops[0];
        SX_CHECK(loop.header == flow.loops[0].header);
        SX_CHECK(loop.latch != kNoBlock);
        SX_CHECK(loop.exit != kNoBlock);
        SX_CHECK(loop.lane_index != kNoValue);
        SX_CHECK(loop.first_lane != kNoValue);
        SX_CHECK(loop.Contains(loop.header));
        SX_CHECK(loop.Contains(loop.latch));
        // The descriptor is fetched into s[16:19] and read as an SRV; the
        // output at s[12:15] is a binding the loop does not select.
        SX_CHECK(loop.descriptors.size() == 1u);
        SX_CHECK(loop.descriptors[0].slot == 16u);
        SX_CHECK(loop.descriptors[0].kind == 0u);
        SX_CHECK(loop.References(0u, 16u));
        SX_CHECK(!loop.References(1u, 12u));
        SX_CHECK(!loop.IndexesSamplerHeap());
        SX_CHECK((loop.accesses & kWaterfallBufferAccess) != 0u);
        SX_CHECK((loop.accesses & kWaterfallSamplerAccess) == 0u);
        SX_CHECK(report.IndexesHeap(WaterfallHeap::Resource));
        SX_CHECK(!report.IndexesHeap(WaterfallHeap::Sampler));
        SX_CHECK(report.LoopOfBlock(loop.header) == &loop);
        SX_CHECK(report.LoopOfFirstLane(loop.first_lane) == &loop);
        SX_CHECK(report.LoopOfBlock(0u) == nullptr);  // the preheader
    }

    // 2. The buffer walk lifts to shader model 6.6 non-uniform heap indexing:
    //    one `dx.op.createHandleFromHeap` with the lane's own index, the
    //    resource heap's SFI0 bit, and no loop iteration left to do.
    {
        const NativeProgram program = ComputeProgram(BufferWaterfallCode());
        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftRdna2ToDxil(program, dxbc).ok());
        ShaderModuleInfo info{};
        SX_CHECK(InspectShaderContainer(dxbc, info).ok());
        SX_CHECK(info.shader_model_major == 6u && info.shader_model_minor == 6u);
        // Only a descriptor the loop's own index selected produces a heap
        // handle, and a heap handle is what sets these bits: the flag is the
        // module's own statement that it indexes that heap.
        uint64_t mask = 0;
        SX_CHECK(Sfi0Mask(dxbc, mask));
        SX_CHECK((mask & kSfi0ResourceHeap) != 0u);
        SX_CHECK((mask & kSfi0SamplerHeap) == 0u);
        // dxil.dll is what proves the opcode, its signature and the feature
        // flags: a heap index it does not know, or one the module's flags do
        // not declare, is refused outright.
        SX_CHECK(Validates(dxbc, "buffer waterfall"));
    }

    // 3. The texture walk indexes both heaps: the texture's descriptor out of
    //    the resource heap and the sampler's out of the sampler heap, the way
    //    dxc lowers `ResourceDescriptorHeap[...]` and
    //    `SamplerDescriptorHeap[...]` beside each other.
    {
        const NativeProgram program = ComputeProgram(TextureWaterfallCode());
        IrProgram ir;
        SX_CHECK(BuildSsaIr(program.code.data(), program.code.size(), program.wave64,
                            program.vgprs, ir)
                     .ok());
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        WaterfallReport report;
        SX_CHECK(RecognizeWaterfallLoops(ir, flow, report).ok());
        SX_CHECK(report.loops.size() == 1u);
        const WaterfallLoop& loop = report.loops[0];
        // The texture is fetched into s[16:19] and the sampler into s[24:27].
        SX_CHECK(loop.descriptors.size() == 2u);
        SX_CHECK(loop.References(0u, 16u));
        SX_CHECK(loop.References(3u, 24u));
        SX_CHECK(loop.IndexesSamplerHeap());
        SX_CHECK((loop.accesses & kWaterfallTextureAccess) != 0u);
        SX_CHECK((loop.accesses & kWaterfallSamplerAccess) != 0u);
        SX_CHECK(report.IndexesHeap(WaterfallHeap::Sampler));

        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftRdna2ToDxil(program, dxbc).ok());
        uint64_t mask = 0;
        SX_CHECK(Sfi0Mask(dxbc, mask));
        SX_CHECK((mask & kSfi0ResourceHeap) != 0u);
        SX_CHECK((mask & kSfi0SamplerHeap) != 0u);
        SX_CHECK(Validates(dxbc, "texture waterfall"));
    }

    // 4. A loop that peels an index but selects nothing with it is not a
    //    waterfall loop: it is left as the loop it is, and the shader stays a
    //    plain binding shader with no heap bits in its features.
    {
        const NativeProgram program = ComputeProgram(PeelingLoopWithoutDescriptor());
        IrProgram ir;
        SX_CHECK(BuildSsaIr(program.code.data(), program.code.size(), program.wave64,
                            program.vgprs, ir)
                     .ok());
        ControlFlow flow;
        SX_CHECK(AnalyzeControlFlow(ir, flow).ok());
        WaterfallReport report;
        SX_CHECK(RecognizeWaterfallLoops(ir, flow, report).ok());
        SX_CHECK(report.loops.empty());

        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftRdna2ToDxil(program, dxbc).ok());
        uint64_t mask = 0;
        SX_CHECK(Sfi0Mask(dxbc, mask));
        SX_CHECK((mask & (kSfi0ResourceHeap | kSfi0SamplerHeap)) == 0u);
    }

#if defined(_WIN32)
    // 5. The lifted buffer walk runs: one wave of 64 lanes, four descriptors in
    //    the heap and a different one under each lane, and every lane's own
    //    element comes back in the output.
    {
        const NativeProgram program = ComputeProgram(BufferWaterfallCode());
        std::vector<uint8_t> dxbc;
        SX_CHECK(LiftRdna2ToDxil(program, dxbc).ok());

        D3D12Backend backend;
        const Status initialized = backend.Initialize(true, false);
        if (!initialized.ok()) {
            NoteSkippedPart("live-waterfall-dispatch",
                            "no D3D12 device (" + initialized.message + ")",
                            g_dispatch_part_reported);
        } else {
            std::vector<uint32_t> readback;
            std::string why;
            auto* device = static_cast<ID3D12Device*>(backend.NativeDevice());
            const DispatchStatus status = DispatchWaterfallShader(device, dxbc, readback, why);
            if (status == DispatchStatus::Unavailable) {
                NoteSkippedPart("live-waterfall-dispatch", why, g_dispatch_part_reported);
            } else {
                if (status == DispatchStatus::Failed) {
                    std::cerr << "[FAIL] the lifted waterfall loop did not run: " << why << "\n";
                }
                SX_CHECK(status == DispatchStatus::Ok);
                SX_CHECK(readback.size() == kLanes);
                for (uint32_t lane = 0; lane < kLanes; ++lane) {
                    // The lane's own descriptor, the lane's own element.
                    const uint32_t want = 1000u * ((lane & 3u) + 1u) + lane;
                    if (readback[lane] != want) {
                        std::cerr << "[FAIL] lane " << lane << " read back " << readback[lane]
                                  << ", expected " << want << "\n";
                    }
                    SX_CHECK(readback[lane] == want);
                }
            }
        }
    }
#endif  // _WIN32

    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary(kTestName, 5u - g_skipped_parts, g_skipped_parts);
    }
    std::cout << "[test_rdna2_waterfall] recognition, lowering and DXIL "
                 "validation passed\n";
    return 0;
}
