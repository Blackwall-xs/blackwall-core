// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/bcpack_gpu.h"

#if defined(_WIN32)

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <dxcapi.h>

// The format's own tables, which the CPU decoder reads from the same headers.
#include "../io/bcpack_bc67_tables.h"
#include "../io/bcpack_tables.h"

#include "bcpack_kernels.h"
#include "blackwall/runtime/low4g_cushion.h"

namespace blackwall::gpu {
namespace {

// ---------------------------------------------------------------------------
// The layout the kernels and this file share
// ---------------------------------------------------------------------------

constexpr uint32_t kOfsRank1 = 0;
constexpr uint32_t kOfsRank3a = 256;
constexpr uint32_t kOfsRank3c = 384;
constexpr uint32_t kOfsRank4 = 640;
constexpr uint32_t kOfsRank5 = 768;
constexpr uint32_t kOfsCtrl7 = 896;
constexpr uint32_t kOfsAnchor2 = 1920;
constexpr uint32_t kOfsAnchor3a = 1984;
constexpr uint32_t kOfsAnchor3b = 2048;
constexpr uint32_t kOfsBc7Bits = 2112;
constexpr uint32_t kOfsBc7Index = 2144;
constexpr uint32_t kOfsBc6Bits = 2160;
constexpr uint32_t kOfsBc6Code = 2240;
constexpr uint32_t kOfsBc6CodeBits = 2288;
constexpr uint32_t kOfsBc6RunStart = 2320;
constexpr uint32_t kOfsBc6RunCount = 2352;
constexpr uint32_t kOfsBc6Runs = 2368;
constexpr uint32_t kOfsDict = 4096;

constexpr uint32_t kSlotBytes = 128;
constexpr uint32_t kRingSlots = 512;
constexpr uint32_t kDictEntries = 255;
constexpr uint32_t kTablesBytes = kOfsDict + kDictEntries * kSlotBytes;

constexpr uint32_t kStatusBytes = 64;
// The bounds a compute decode is worth a dispatch for; past them the caller
// decodes on the CPU as before.
constexpr uint64_t kMaxRecordsBytes = 64ull << 20;
constexpr uint64_t kMaxBlocksBytes = 256ull << 20;
constexpr uint32_t kMaxBlockCount = 1u << 22;

constexpr uint32_t kBcNumberOf(uint32_t format) { return format + 1u; }
constexpr uint32_t kFormatCount = 6;

constexpr uint32_t kFormatsBlockBytes[kFormatCount] = {8, 16, 8, 16, 16, 16};
constexpr uint32_t kFormatsStride[kFormatCount] = {12, 24, 12, 24, 32, 32};
constexpr uint32_t kFormatsPer[kFormatCount] = {1, 2, 1, 2, 2, 2};

bool EnvIs(const char* name, const char* value) {
    const char* got = std::getenv(name);
    return got != nullptr && std::strcmp(got, value) == 0;
}

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

uint16_t ReadU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

// ---------------------------------------------------------------------------
// The tables buffer one format's kernels read
// ---------------------------------------------------------------------------

// Puts one plain-format dictionary entry into a state slot: the endpoints'
// bytes, then the indices', each at the slot's own place.
void PackPlainDictEntry(const uint8_t* data, size_t entry_bytes, uint32_t ep_bytes,
                        uint32_t ix_bytes, uint32_t* slot) {
    std::memset(slot, 0, kSlotBytes);
    auto* bytes = reinterpret_cast<uint8_t*>(slot);
    std::memcpy(bytes, data, ep_bytes);
    std::memcpy(bytes + 8, data + ep_bytes, ix_bytes);
}

// Puts one BC6H dictionary entry into a state slot.
void PackBc6DictEntry(const uint8_t* data, uint32_t* slot) {
    std::memset(slot, 0, kSlotBytes);
    auto put = [&slot](uint32_t at, uint16_t value) {
        const uint32_t word = at >> 1;
        const uint32_t half = at & 1u;
        slot[word] = half ? ((slot[word] & 0xFFFFu) | (static_cast<uint32_t>(value) << 16))
                          : ((slot[word] & 0xFFFF0000u) | value);
    };
    for (uint32_t k = 0; k < 12; ++k) {
        put(k, ReadU16Le(data + 1 + k * 2));
    }
    put(12, data[25]);
    for (uint32_t k = 0; k < 32; ++k) {
        put(14 + k, ReadU16Le(data + 26 + k * 2));
    }
}

// Puts one BC7 dictionary entry into a state slot.
void PackBc7DictEntry(const uint8_t* data, uint32_t* slot) {
    std::memset(slot, 0, kSlotBytes);
    auto put = [&slot](uint32_t at, uint16_t value) {
        const uint32_t word = at >> 1;
        const uint32_t half = at & 1u;
        slot[word] = half ? ((slot[word] & 0xFFFFu) | (static_cast<uint32_t>(value) << 16))
                          : ((slot[word] & 0xFFFF0000u) | value);
    };
    put(0, ReadU16Le(data));
    for (uint32_t k = 0; k < 24; ++k) {
        put(1 + k, ReadU16Le(data + 2 + k * 2));
    }
    put(26, data[50]);
    put(27, data[51]);
    for (uint32_t k = 0; k < 32; ++k) {
        put(28 + k, ReadU16Le(data + 52 + k * 2));
    }
}

void PutTableU8(std::vector<uint8_t>& tables, uint32_t offset, const uint8_t* data, size_t bytes) {
    std::memcpy(tables.data() + offset, data, bytes);
}

void PutTableU16(std::vector<uint8_t>& tables, uint32_t offset, const uint16_t* data,
                 size_t count) {
    auto* out = reinterpret_cast<uint16_t*>(tables.data() + offset);
    for (size_t i = 0; i < count; ++i) {
        out[i] = data[i];
    }
}

void PutTableRun(std::vector<uint8_t>& tables, uint32_t offset, const Bc6Run* runs,
                 size_t count) {
    for (size_t i = 0; i < count; ++i) {
        tables[offset + i * 4] = runs[i].ch;
        tables[offset + i * 4 + 1] = runs[i].ep;
        tables[offset + i * 4 + 2] = runs[i].first;
        tables[offset + i * 4 + 3] = runs[i].len;
    }
}

std::vector<uint8_t> BuildTables(uint32_t format) {
    std::vector<uint8_t> tables(kTablesBytes, 0);
    PutTableU8(tables, kOfsRank1, kBcPackRank1, sizeof(kBcPackRank1));
    PutTableU8(tables, kOfsRank3a, kBcPackRank3a, sizeof(kBcPackRank3a));
    PutTableU8(tables, kOfsRank3c, kBcPackRank3c, sizeof(kBcPackRank3c));
    PutTableU8(tables, kOfsRank4, kBcPackRank4, sizeof(kBcPackRank4));
    PutTableU8(tables, kOfsRank5, kBcPackRank5, sizeof(kBcPackRank5));
    PutTableU16(tables, kOfsCtrl7, kBcPackCtrl7, sizeof(kBcPackCtrl7) / sizeof(kBcPackCtrl7[0]));
    PutTableU8(tables, kOfsAnchor2, kBcPackAnchor2, sizeof(kBcPackAnchor2));
    PutTableU8(tables, kOfsAnchor3a, kBcPackAnchor3a, sizeof(kBcPackAnchor3a));
    PutTableU8(tables, kOfsAnchor3b, kBcPackAnchor3b, sizeof(kBcPackAnchor3b));
    PutTableU8(tables, kOfsBc7Bits, &kBcPackBc7Bits[0][0], sizeof(kBcPackBc7Bits));
    PutTableU8(tables, kOfsBc7Index, &kBcPackBc7Index[0][0], sizeof(kBcPackBc7Index));
    PutTableU8(tables, kOfsBc6Bits, &kBcPackBc6Bits[0][0], sizeof(kBcPackBc6Bits));
    PutTableU16(tables, kOfsBc6Code, kBcPackBc6Code, sizeof(kBcPackBc6Code) / sizeof(kBcPackBc6Code[0]));
    PutTableU8(tables, kOfsBc6CodeBits, kBcPackBc6CodeBits, sizeof(kBcPackBc6CodeBits));
    PutTableU16(tables, kOfsBc6RunStart, kBcPackBc6RunStart,
                sizeof(kBcPackBc6RunStart) / sizeof(kBcPackBc6RunStart[0]));
    PutTableU8(tables, kOfsBc6RunCount, kBcPackBc6RunCount, sizeof(kBcPackBc6RunCount));
    PutTableRun(tables, kOfsBc6Runs, kBcPackBc6Runs,
                sizeof(kBcPackBc6Runs) / sizeof(kBcPackBc6Runs[0]));

    for (uint32_t entry = 0; entry < kDictEntries; ++entry) {
        auto* slot = reinterpret_cast<uint32_t*>(tables.data() + kOfsDict + entry * kSlotBytes);
        switch (format) {
            case 0:
                PackPlainDictEntry(kBcPackDictBc1 + entry * (kBcPackDictBc1Ep + kBcPackDictBc1Ix),
                                   kBcPackDictBc1Ep + kBcPackDictBc1Ix, kBcPackDictBc1Ep,
                                   kBcPackDictBc1Ix, slot);
                break;
            case 1:
                PackPlainDictEntry(kBcPackDictBc3 + entry * (kBcPackDictBc3Ep + kBcPackDictBc3Ix),
                                   kBcPackDictBc3Ep + kBcPackDictBc3Ix, kBcPackDictBc3Ep,
                                   kBcPackDictBc3Ix, slot);
                break;
            case 2:
                PackPlainDictEntry(kBcPackDictBc4 + entry * (kBcPackDictBc4Ep + kBcPackDictBc4Ix),
                                   kBcPackDictBc4Ep + kBcPackDictBc4Ix, kBcPackDictBc4Ep,
                                   kBcPackDictBc4Ix, slot);
                break;
            case 3:
                PackPlainDictEntry(kBcPackDictBc5 + entry * (kBcPackDictBc5Ep + kBcPackDictBc5Ix),
                                   kBcPackDictBc5Ep + kBcPackDictBc5Ix, kBcPackDictBc5Ep,
                                   kBcPackDictBc5Ix, slot);
                break;
            case 4:
                PackBc6DictEntry(kBcPackDictBc6 + entry * kBcPackDictBc6Bytes, slot);
                break;
            default:
                PackBc7DictEntry(kBcPackDictBc7 + entry * kBcPackDictBc7Bytes, slot);
                break;
        }
    }
    return tables;
}

}  // namespace
}  // namespace blackwall::gpu

#endif  // _WIN32

#if defined(_WIN32)

namespace blackwall::gpu {
namespace {

// ---------------------------------------------------------------------------
// The device the kernels run on
// ---------------------------------------------------------------------------

// One D3D12 device of the run's own, built the first time a compute decode or
// untile is asked for with the switch on. WARP is the default adapter - the
// decoders' answer must not depend on what else the run is doing to the
// discrete one - and `BLACKWALL_PREFER_WARP=0` picks the discrete adapter
// first the way the rest of the runner does.
class DecoderDevice {
public:
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fence_event = nullptr;
    uint64_t fence_value = 0;
    uint32_t shader_model_minor = 0;  // the device's highest compute shader model
    bool software = false;            // the adapter is a software one (WARP)
    bool ok = false;

    bool Create() {
        UINT debug_flags = 0;
        ID3D12Debug* debug = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug) {
            debug->EnableDebugLayer();
            debug_flags = DXGI_CREATE_FACTORY_DEBUG;
            debug->Release();
        }
        IDXGIFactory4* factory = nullptr;
        if (FAILED(CreateDXGIFactory2(debug_flags, IID_PPV_ARGS(&factory))) || !factory) {
            return false;
        }
        const bool prefer_warp = !EnvIs("BLACKWALL_PREFER_WARP", "0");
        IDXGIAdapter1* adapter = nullptr;
        if (prefer_warp) {
            factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
        }
        if (!adapter) {
            factory->EnumAdapters1(0, &adapter);
        }
        factory->Release();
        if (!adapter) {
            return false;
        }
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        }
        // Issue #526: hold the low-4 GiB cushion before this host device.
        blackwall::runtime::EnsureLow4gCushionBeforeDevice();
        const HRESULT created =
            D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
        adapter->Release();
        if (FAILED(created) || !device) {
            return false;
        }

        D3D12_FEATURE_DATA_SHADER_MODEL model = {D3D_SHADER_MODEL_6_6};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model,
                                               sizeof(model))) ||
            model.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
            shader_model_minor = 0;
        } else {
            shader_model_minor = 6;
        }

        D3D12_COMMAND_QUEUE_DESC queue_desc = {};
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator,
                                             nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        list->Close();
        fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fence_event) {
            return false;
        }
        ok = true;
        return true;
    }

    void WaitFence() {
        ++fence_value;
        if (queue && fence && fence_event) {
            queue->Signal(fence, fence_value);
            if (fence->GetCompletedValue() < fence_value) {
                // A null event here would wait on nothing, and the readback
                // below would race the dispatch it reads.
                fence->SetEventOnCompletion(fence_value, fence_event);
                WaitForSingleObject(fence_event, INFINITE);
            }
        }
    }

    void Release() {
        if (list) list->Release();
        if (allocator) allocator->Release();
        if (fence) fence->Release();
        if (fence_event) CloseHandle(fence_event);
        if (queue) queue->Release();
        if (device) device->Release();
        list = nullptr;
        allocator = nullptr;
        fence = nullptr;
        queue = nullptr;
        device = nullptr;
        ok = false;
    }
};

// ---------------------------------------------------------------------------
// Shader compilation: DXC at shader model 6.6, FXC at 5.1 when DXC is away
// ---------------------------------------------------------------------------

using DxcCreateInstanceFn = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);

// `dxcompiler.dll` ships beside the Windows SDK's compilers, not beside the
// applications that want it, so the loader asks the usual places and then
// walks the SDK's own bin directories, newest first.
HMODULE LoadDxCompiler() {
    HMODULE module = LoadLibraryW(L"dxcompiler.dll");
    if (module) {
        return module;
    }
    char wide_program_files[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramFiles(x86)", wide_program_files, MAX_PATH) == 0) {
        std::fprintf(stderr, "[bcpack_gpu DEBUG] no ProgramFiles(x86) for the SDK probe\n");
        return nullptr;
    }    // FindFirstFile matches wildcards only in the final component, so walk
    // the SDK bin directories one level at a time and try each one's x64
    // copy directly.
    char bin_root[MAX_PATH] = {};
    std::snprintf(bin_root, sizeof(bin_root), "%s\\Windows Kits\\10\\bin\\*", wide_program_files);
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(bin_root, &found);
    if (search == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "[bcpack_gpu DEBUG] SDK probe found no bin dirs (%s)\n", bin_root);
        return nullptr;
    }
    char newest[MAX_PATH] = {};
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            continue;
        }
        // The bin root also carries flat x64/x86 folders; only the versioned
        // SDK directories hold the compiler.
        if (std::strncmp(found.cFileName, "10.", 2) != 0) {
            continue;
        }
        char candidate[MAX_PATH] = {};
        std::snprintf(candidate, sizeof(candidate), "%s\\Windows Kits\\10\\bin\\%s\\x64\\dxcompiler.dll",
                      wide_program_files, found.cFileName);
        if (std::strcmp(candidate, newest) > 0) {
            std::memcpy(newest, candidate, sizeof(candidate));
        }
    } while (FindNextFileA(search, &found));
    FindClose(search);
    if (newest[0] == '\0') {
        return nullptr;
    }
    HMODULE loaded = LoadLibraryA(newest);
    if (!loaded) {
        std::fprintf(stderr, "[bcpack_gpu DEBUG] LoadLibraryA(%s) failed: %lu\n", newest,
                     static_cast<unsigned long>(GetLastError()));
    }
    return loaded;
}

// Compiles one entry point at shader model 6.6 through DXC. Empty blob when
// the compiler or the compile is not there.
ID3DBlob* CompileWithDxc(const char* source, size_t source_bytes, const char* entry) {
    HMODULE module = LoadDxCompiler();
    if (!module) {
        return nullptr;
    }
    const DxcCreateInstanceFn create =
        reinterpret_cast<DxcCreateInstanceFn>(reinterpret_cast<void*>(
            GetProcAddress(module, "DxcCreateInstance")));
    if (!create) {
        std::fprintf(stderr, "[bcpack_gpu DEBUG] dxcompiler.dll has no DxcCreateInstance\n");
        return nullptr;
    }
    IDxcCompiler3* compiler = nullptr;
    if (FAILED(create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3),
                      reinterpret_cast<void**>(&compiler))) ||
        !compiler) {
        std::fprintf(stderr, "[bcpack_gpu DEBUG] DxcCreateInstance(IDxcCompiler3) failed\n");
        return nullptr;
    }
    DxcBuffer buffer = {};
    buffer.Ptr = source;
    buffer.Size = source_bytes;
    buffer.Encoding = 0;
    wchar_t entry_wide[64] = {};
    wchar_t target_wide[16] = {};
    MultiByteToWideChar(CP_UTF8, 0, entry, -1, entry_wide, 64);
    std::memcpy(target_wide, L"cs_6_6", sizeof(L"cs_6_6"));
    // The input is the buffer above, so the argument list names no file: a
    // file argument sends the compiler looking for one on disk and the call
    // comes back with an error HRESULT before any result exists.
    LPCWSTR arguments[] = {
        L"-E", entry_wide, L"-T", target_wide,
    };
    IDxcOperationResult* result = nullptr;
    const HRESULT compiled = compiler->Compile(&buffer, arguments, 4, nullptr,
                                               __uuidof(IDxcOperationResult),
                                               reinterpret_cast<void**>(&result));
    compiler->Release();
    if (FAILED(compiled) || !result) {
        std::fprintf(stderr, "[bcpack_gpu DEBUG] DXC %s compile call failed: 0x%08lx\n", entry,
                     static_cast<unsigned long>(compiled));
        return nullptr;
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    ID3DBlob* code = nullptr;
    if (SUCCEEDED(status)) {
        IDxcBlob* blob = nullptr;
        if (SUCCEEDED(result->GetResult(&blob)) && blob) {
            code = reinterpret_cast<ID3DBlob*>(blob);
        }
    } else {
        IDxcBlobEncoding* errors = nullptr;
        if (SUCCEEDED(result->GetErrorBuffer(&errors)) && errors) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] DXC %s failed: %.*s\n", entry,
                         static_cast<int>(errors->GetBufferSize()),
                         static_cast<const char*>(errors->GetBufferPointer()));
            errors->Release();
        } else {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] DXC %s failed with status 0x%08lx\n", entry,
                         static_cast<unsigned long>(status));
        }
    }
    result->Release();
    return code;
}

// Compiles one entry point through FXC, the fallback every construct of the
// kernels is written to stay inside.
ID3DBlob* CompileWithFxc(const char* source, size_t source_bytes, const char* entry) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(source, source_bytes, "bcpack_kernels.hlsl", nullptr, nullptr,
                                  entry, "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code,
                                  &errors);
    if (FAILED(hr) || !code) {
        if (errors) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] FXC %s: %.*s\n", entry,
                         static_cast<int>(errors->GetBufferSize()),
                         static_cast<const char*>(errors->GetBufferPointer()));
            errors->Release();
        }
        return nullptr;
    }
    return code;
}

// ---------------------------------------------------------------------------
// One buffer of the pass, with the state the command list leaves it in
// ---------------------------------------------------------------------------

ID3D12Resource* CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, uint64_t bytes,
                             D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = AlignUp(bytes, 512);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* resource = nullptr;
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state,
                                               nullptr, IID_PPV_ARGS(&resource)))) {
        return nullptr;
    }
    return resource;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (!list || !resource || before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

// One buffer and the state the last command list left it in.
struct PassBuffer {
    ID3D12Resource* resource = nullptr;
    uint64_t bytes = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;

    bool Ensure(ID3D12Device* device, D3D12_HEAP_TYPE heap, uint64_t wanted,
                D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial) {
        if (resource && bytes >= wanted) {
            return true;
        }
        Release();
        resource = CreateBuffer(device, heap, wanted, flags, initial);
        if (!resource) {
            return false;
        }
        bytes = AlignUp(wanted, 512);
        state = initial;
        return true;
    }

    void Release() {
        if (resource) resource->Release();
        resource = nullptr;
        bytes = 0;
        state = D3D12_RESOURCE_STATE_COMMON;
    }
};

bool MakeSignature(ID3D12Device* device, const D3D12_ROOT_SIGNATURE_DESC& desc,
                   ID3D12RootSignature** out_signature) {
    ID3DBlob* serialized = nullptr;
    ID3DBlob* errors = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized,
                                           &errors)) ||
        !serialized) {
        if (errors) errors->Release();
        return false;
    }
    const HRESULT created = device->CreateRootSignature(0, serialized->GetBufferPointer(),
                                                        serialized->GetBufferSize(),
                                                        IID_PPV_ARGS(out_signature));
    serialized->Release();
    return SUCCEEDED(created) && *out_signature;
}

ID3D12PipelineState* MakePipeline(ID3D12Device* device, ID3D12RootSignature* signature,
                                  const char* source, const char* entry) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = signature;
    {
        // Shader model 6.6 first, on every device: a device whose feature
        // report lags its compiler still takes the 6.6 module when it accepts
        // one, and the FXC fallback below covers the rest.
        if (ID3DBlob* code = CompileWithDxc(source, std::strlen(source), entry)) {
            desc.CS.pShaderBytecode = code->GetBufferPointer();
            desc.CS.BytecodeLength = code->GetBufferSize();
            ID3D12PipelineState* pipeline = nullptr;
            const HRESULT created =
                device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline));
            if (SUCCEEDED(created)) {
                code->Release();
                return pipeline;
            }
            std::fprintf(stderr, "[bcpack_gpu DEBUG] PSO %s refused the 6.6 module: 0x%08lx\n",
                         entry, static_cast<unsigned long>(created));
        } else {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] DXC %s produced no module\n", entry);
        }
        // A device that names shader model 6.6 but refuses the pipeline falls
        // back with everything else below.
    }
    ID3DBlob* code = CompileWithFxc(source, std::strlen(source), entry);
    if (!code) {
        return nullptr;
    }
    ID3D12PipelineState* pipeline = nullptr;
    desc.CS.pShaderBytecode = code->GetBufferPointer();
    desc.CS.BytecodeLength = code->GetBufferSize();
    const HRESULT created = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline));
    code->Release();
    return SUCCEEDED(created) ? pipeline : nullptr;
}

// What one pass has decoded, for the snapshot the header hands out.
struct BcPackGpuPassStats {
    uint64_t decodes = 0;
    uint64_t blocks_decoded = 0;
    uint64_t untiles = 0;
    uint64_t elements_untiled = 0;
};

// The whole pass: the device, the two compiled kernels and the buffers one
// decode or one untile walks through. One at a time per process, behind a
// mutex, because a queue's worker threads decode concurrently.
class BcPackGpuPass {
public:
    static BcPackGpuPass& Shared() {
        static BcPackGpuPass pass;
        return pass;
    }

    bool Ready() {
        std::lock_guard<std::mutex> lock(mutex_);
        return EnsureReady();
    }

    bool Software() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!EnsureReady()) return false;
        return device_.software;
    }

    bool DecodeBlocks(uint32_t format, const uint8_t* records, size_t records_size,
                      uint32_t block_count, uint32_t stride, uint32_t per,
                      std::vector<uint8_t>& out_blocks) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!EnsureReady() || !EnsurePipelines()) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] not ready\n");
            return false;
        }
        const uint32_t block_bytes = kFormatsBlockBytes[format];
        const uint64_t out_bytes = static_cast<uint64_t>(block_count) * block_bytes;
        if (records_size == 0 || records_size > kMaxRecordsBytes ||
            block_count == 0 || block_count > kMaxBlockCount ||
            out_bytes > kMaxBlocksBytes) {
            return false;
        }
        if (!buffers_.records_upload.Ensure(device_.device, D3D12_HEAP_TYPE_UPLOAD, records_size,
                                            D3D12_RESOURCE_FLAG_NONE,
                                            D3D12_RESOURCE_STATE_GENERIC_READ) ||
            !buffers_.records.Ensure(device_.device, D3D12_HEAP_TYPE_DEFAULT, records_size,
                                     D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_COPY_DEST) ||
            !buffers_.blocks.Ensure(device_.device, D3D12_HEAP_TYPE_DEFAULT, out_bytes,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            !buffers_.blocks_readback.Ensure(device_.device, D3D12_HEAP_TYPE_READBACK, out_bytes,
                                             D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COMMON) ||
            !buffers_.status.Ensure(device_.device, D3D12_HEAP_TYPE_DEFAULT, kStatusBytes,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            !buffers_.status_readback.Ensure(device_.device, D3D12_HEAP_TYPE_READBACK, kStatusBytes,
                                             D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COMMON) ||
            !buffers_.zeroes.Ensure(device_.device, D3D12_HEAP_TYPE_UPLOAD, kStatusBytes,
                                    D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_GENERIC_READ)) {
            return false;
        }

        // The tables of the format: built once per format and kept.
        if (!EnsureTables(format)) {
            return false;
        }

        void* mapped = nullptr;
        if (FAILED(buffers_.records_upload.resource->Map(0, nullptr, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(mapped, records, records_size);
        buffers_.records_upload.resource->Unmap(0, nullptr);

        if (FAILED(device_.allocator->Reset()) || FAILED(device_.list->Reset(device_.allocator, nullptr))) {
            return false;
        }
        ID3D12GraphicsCommandList* list = device_.list;

        Transition(list, buffers_.records.resource, buffers_.records.state,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffers_.records.resource, 0,
                               buffers_.records_upload.resource, 0, records_size);
        Transition(list, buffers_.records.resource, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        buffers_.records.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Transition(list, buffers_.tables.resource, buffers_.tables.state,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffers_.tables.resource, 0, buffers_.tables_upload.resource, 0,
                               kTablesBytes);
        Transition(list, buffers_.tables.resource, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        buffers_.tables.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        // The status word starts at nothing, and the ring's other half is what
        // the previous dispatch left; both are the state the kernels expect.
        Transition(list, buffers_.status.resource, buffers_.status.state,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffers_.status.resource, 0, buffers_.zeroes.resource, 0,
                               kStatusBytes);
        Transition(list, buffers_.status.resource, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        buffers_.status.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        std::fprintf(stderr,
                     "[bcpack_gpu DEBUG] VAs records=%llx tables=%llx blocks=%llx states=%llx"
                     " status=%llx\n",
                     (unsigned long long)buffers_.records.resource->GetGPUVirtualAddress(),
                     (unsigned long long)buffers_.tables.resource->GetGPUVirtualAddress(),
                     (unsigned long long)buffers_.blocks.resource->GetGPUVirtualAddress(),
                     (unsigned long long)buffers_.states.resource->GetGPUVirtualAddress(),
                     (unsigned long long)buffers_.status.resource->GetGPUVirtualAddress());
        list->SetComputeRootSignature(decode_signature_);
        list->SetPipelineState(format <= 3 ? plain_pipeline_ : bc67_pipeline_);
        list->SetComputeRootShaderResourceView(0, buffers_.records.resource->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(1, buffers_.tables.resource->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, buffers_.blocks.resource->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, buffers_.states.resource->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(4, buffers_.status.resource->GetGPUVirtualAddress());
        const uint32_t params[8] = {format, block_count, stride, per, kOfsDict,
                                    (block_count + 255u) / 256u, 256u,
                                    getenv("BLACKWALL_GPU_PROBE") != nullptr ? 1u : 0u};
        list->SetComputeRoot32BitConstants(5, 8, params, 0);
        if (getenv("BLACKWALL_GPU_PROBE")) {
            list->Dispatch(1, 1, 1);
        } else if (getenv("BLACKWALL_GPU_SKIP_DISPATCH")) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] dispatch SKIPPED for probe\n");
        } else if (format <= 3) {
            const uint32_t groups = (block_count + 255u) / 256u;
            list->Dispatch(groups, 1, 1);
        } else {
            list->Dispatch(1, 1, 1);
        }

        D3D12_RESOURCE_BARRIER uav = {};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = buffers_.blocks.resource;
        list->ResourceBarrier(1, &uav);
        Transition(list, buffers_.blocks.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        buffers_.blocks.state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        Transition(list, buffers_.blocks_readback.resource, D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffers_.blocks_readback.resource, 0, buffers_.blocks.resource, 0,
                               out_bytes);
        Transition(list, buffers_.blocks_readback.resource, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_COMMON);
        Transition(list, buffers_.status.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        buffers_.status.state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->CopyBufferRegion(buffers_.status_readback.resource, 0, buffers_.status.resource, 0,
                               kStatusBytes);
        Transition(list, buffers_.status.resource, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        buffers_.status.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        {
            // DEBUG PROBE: dump the first 64 bytes of an input buffer through
            // the blocks readback slot.
            const char* which = getenv("BLACKWALL_GPU_DUMP");
            if (which) {
                ID3D12Resource* src = (which[0] == 't') ? buffers_.tables.resource
                                                       : buffers_.records.resource;
                list->CopyBufferRegion(buffers_.blocks_readback.resource, 0, src, 0, 64);
            }
        }
        if (FAILED(device_.list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {device_.list};
        device_.queue->ExecuteCommandLists(1, lists);
        WaitFence();

        void* read = nullptr;
        if (FAILED(buffers_.blocks_readback.resource->Map(0, nullptr, &read)) || !read) {
            return false;
        }
        if (getenv("BLACKWALL_GPU_DUMP")) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] dump(%s):", getenv("BLACKWALL_GPU_DUMP"));
            const uint8_t* bytes = static_cast<const uint8_t*>(read);
            for (uint32_t b = 0; b < 32u; ++b) {
                std::fprintf(stderr, " %02x", bytes[b]);
            }
            std::fprintf(stderr, "\n");
        }
        out_blocks.assign(static_cast<size_t>(out_bytes), 0);
        std::memcpy(out_blocks.data(), read, static_cast<size_t>(out_bytes));
        buffers_.blocks_readback.resource->Unmap(0, nullptr);

        void* status_read = nullptr;
        if (FAILED(buffers_.status_readback.resource->Map(0, nullptr, &status_read)) ||
            !status_read) {
            return false;
        }
        const uint32_t status = *static_cast<const uint32_t*>(status_read);
        if (getenv("BLACKWALL_GPU_PROBE")) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] probe words:");
            const uint32_t* words = static_cast<const uint32_t*>(status_read);
            for (uint32_t w = 0; w < 16u; ++w) {
                std::fprintf(stderr, " %08x", words[w]);
            }
            std::fprintf(stderr, "\n");
        }
        {
            const uint32_t* words = static_cast<const uint32_t*>(status_read);
            std::fprintf(stderr, "[bcpack_gpu DEBUG] status words:");
            for (uint32_t w = 0; w < 16u; ++w) {
                std::fprintf(stderr, " %08x", words[w]);
            }
            std::fprintf(stderr, "\n");
            std::fprintf(stderr, "[bcpack_gpu DEBUG] first gpu block bytes:");
            const uint32_t shown = (out_bytes < 16u) ? static_cast<uint32_t>(out_bytes) : 16u;
            for (uint32_t b = 0; b < shown; ++b) {
                std::fprintf(stderr, " %02x", out_blocks[b]);
            }
            std::fprintf(stderr, "\n");
        }
        buffers_.status_readback.resource->Unmap(0, nullptr);
        std::fprintf(stderr, "[bcpack_gpu DEBUG] dispatch done status=%u\n", status);
        {
            ID3D12InfoQueue* info = nullptr;
            if (SUCCEEDED(device_.device->QueryInterface(IID_PPV_ARGS(&info))) && info) {
                const UINT64 count = info->GetNumStoredMessages();
                for (UINT64 m = 0; m < count && m < 12; ++m) {
                    UINT64 size = 0;
                    info->GetMessage(m, nullptr, &size);
                    if (size) {
                        std::vector<char> buffer(size);
                        info->GetMessage(m, reinterpret_cast<D3D12_MESSAGE*>(buffer.data()), &size);
                        const D3D12_MESSAGE* msg = reinterpret_cast<const D3D12_MESSAGE*>(buffer.data());
                        std::fprintf(stderr, "[d3d12 %llu] %.*s\n",
                                     static_cast<unsigned long long>(m),
                                     static_cast<int>(msg->DescriptionByteLength),
                                     msg->pDescription);
                    }
                }
                info->ClearStoredMessages();
                info->Release();
            }
        }
        if (status != 0u) {
            // The kernels refused what the stream named; the CPU decoder is the
            // one that owns the refusal, so the caller takes its answer.
            return false;
        }
        ++stats_.decodes;
        stats_.blocks_decoded += block_count;
        return true;
    }

    bool Untile(const xg::UntileParams& params, const uint8_t* linear, size_t linear_bytes,
                uint8_t* destination, size_t destination_capacity) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!EnsureReady() || !EnsurePipelines()) {
            return false;
        }
        const uint64_t base = params.base;
        if (base > 0xFFFF0000ull) {
            return false;  // past the byte offsets the kernels take
        }
        const uint64_t elements =
            static_cast<uint64_t>(params.width_elements) * params.height_elements;
        if (elements == 0 ||
            elements * params.bytes_per_element != linear_bytes ||
            params.width_elements * params.height_elements / params.width_elements !=
                params.height_elements) {
            return false;
        }
        const uint64_t touched = params.base +
            static_cast<uint64_t>(params.pitch_blocks) *
                ((params.height_elements + params.block_h - 1) / params.block_h) *
                params.block_bytes;
        const uint64_t span = touched > linear_bytes ? touched : linear_bytes;
        if (span > 0xFFFF0000ull || span > destination_capacity) {
            return false;
        }
        if (!buffers_.untile_src_upload.Ensure(device_.device, D3D12_HEAP_TYPE_UPLOAD, span,
                                               D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_GENERIC_READ) ||
            !buffers_.untile_dst.Ensure(device_.device, D3D12_HEAP_TYPE_DEFAULT, span,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            !buffers_.untile_readback.Ensure(device_.device, D3D12_HEAP_TYPE_READBACK, span,
                                             D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COMMON)) {
            return false;
        }

        // The destination's own bytes go in first, so the bytes the placement
        // does not touch come back exactly as the CPU path leaves them.
        void* mapped = nullptr;
        if (FAILED(buffers_.untile_src_upload.resource->Map(0, nullptr, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(mapped, destination, static_cast<size_t>(linear_bytes));
        std::memcpy(reinterpret_cast<uint8_t*>(mapped) + linear_bytes, linear,
                    static_cast<size_t>(span - linear_bytes));
        buffers_.untile_src_upload.resource->Unmap(0, nullptr);

        if (FAILED(device_.allocator->Reset()) || FAILED(device_.list->Reset(device_.allocator, nullptr))) {
            return false;
        }
        ID3D12GraphicsCommandList* list = device_.list;
        Transition(list, buffers_.untile_dst.resource, buffers_.untile_dst.state,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffers_.untile_dst.resource, 0,
                               buffers_.untile_src_upload.resource, 0, span);
        Transition(list, buffers_.untile_dst.resource, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        buffers_.untile_dst.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        list->SetComputeRootSignature(untile_signature_);
        list->SetPipelineState(untile_pipeline_);
        list->SetComputeRootShaderResourceView(0,
                                               buffers_.untile_src_upload.resource->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(0,
                                                buffers_.untile_dst.resource->GetGPUVirtualAddress());
        uint32_t constants[32] = {};
        constants[0] = params.width_elements;
        constants[1] = params.height_elements;
        constants[2] = params.bytes_per_element;
        constants[3] = static_cast<uint32_t>(params.width_elements * params.bytes_per_element);
        constants[4] = params.pitch_blocks;
        constants[5] = params.block_bytes;
        constants[6] = params.block_w;
        constants[7] = params.block_h;
        constants[8] = params.origin_x;
        constants[9] = params.origin_y;
        constants[10] = 0u;  // the base sits at zero: the staging copy is the resource
        constants[11] = static_cast<uint32_t>(span);  // the linear source, after the preimage
        for (uint32_t t = 0; t < 16; ++t) {
            constants[16 + t] = params.pattern_terms[t];
        }
        list->SetComputeRoot32BitConstants(2, 32, constants, 0);
        const uint32_t groups = static_cast<uint32_t>((elements + 63u) / 64u);
        list->Dispatch(groups, 1, 1);

        D3D12_RESOURCE_BARRIER uav = {};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = buffers_.untile_dst.resource;
        list->ResourceBarrier(1, &uav);
        Transition(list, buffers_.untile_dst.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        buffers_.untile_dst.state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        Transition(list, buffers_.untile_readback.resource, D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffers_.untile_readback.resource, 0,
                               buffers_.untile_dst.resource, 0, span);
        Transition(list, buffers_.untile_readback.resource, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_COMMON);
        if (FAILED(device_.list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {device_.list};
        device_.queue->ExecuteCommandLists(1, lists);
        WaitFence();

        void* read = nullptr;
        if (FAILED(buffers_.untile_readback.resource->Map(0, nullptr, &read)) || !read) {
            return false;
        }
        std::memcpy(destination, read, static_cast<size_t>(span));
        buffers_.untile_readback.resource->Unmap(0, nullptr);
        ++stats_.untiles;
        stats_.elements_untiled += elements;
        return true;
    }

    BcPackGpuPassStats Stats() {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

private:
    bool EnsureReady() {
        if (ready_) return true;
        if (!device_.Create()) return false;
        if (!buffers_.states.Ensure(device_.device, D3D12_HEAP_TYPE_DEFAULT,
                                    kRingSlots * kSlotBytes,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
            device_.Release();
            return false;
        }
        if (!buffers_.zeroes.Ensure(device_.device, D3D12_HEAP_TYPE_UPLOAD, kStatusBytes,
                                    D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_GENERIC_READ)) {
            device_.Release();
            return false;
        }
        void* zeroes = nullptr;
        if (FAILED(buffers_.zeroes.resource->Map(0, nullptr, &zeroes)) || !zeroes) {
            device_.Release();
            return false;
        }
        std::memset(zeroes, 0, kStatusBytes);
        buffers_.zeroes.resource->Unmap(0, nullptr);
        ready_ = true;
        return true;
    }

    // The pipelines: the decode root signature and its two entry points, and
    // the untile ones. Compiled once; a compile or a pipeline that fails leaves
    // the pass not ready and the caller on the CPU path.
    bool EnsurePipelines() {
        if (pipelines_ready_) return true;
        if (!device_.device) return false;

        D3D12_ROOT_PARAMETER params[6] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 1;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        for (uint32_t u = 0; u < 3; ++u) {
            params[2 + u].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[2 + u].Descriptor.ShaderRegister = u;
            params[2 + u].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[5].Constants.ShaderRegister = 0;
        params[5].Constants.Num32BitValues = 8;
        params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC signature_desc = {};
        signature_desc.NumParameters = 6;
        signature_desc.pParameters = params;
        signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        if (!MakeSignature(device_.device, signature_desc, &decode_signature_)) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] decode signature failed\n");
            return false;
        }

        D3D12_ROOT_PARAMETER untile_params[3] = {};
        untile_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        untile_params[0].Descriptor.ShaderRegister = 0;
        untile_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        untile_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        untile_params[1].Descriptor.ShaderRegister = 0;
        untile_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        untile_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        untile_params[2].Constants.ShaderRegister = 0;
        untile_params[2].Constants.Num32BitValues = 32;
        untile_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC untile_desc = {};
        untile_desc.NumParameters = 3;
        untile_desc.pParameters = untile_params;
        untile_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        if (!MakeSignature(device_.device, untile_desc, &untile_signature_)) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] untile signature failed\n");
            return false;
        }

        plain_pipeline_ =
            MakePipeline(device_.device, decode_signature_, kBcPackDecodeHlsl,
                         "BcPackDecodePlain");
        if (false && getenv("BLACKWALL_GPU_PROBE")) {
            plain_pipeline_ = MakePipeline(device_.device, decode_signature_, kBcPackDecodeHlsl,
                                           "BcPackDecodeProbe");
        }
        bc67_pipeline_ =
            MakePipeline(device_.device, decode_signature_, kBcPackDecodeHlsl,
                         "BcPackDecodeBc67");
        untile_pipeline_ =
            MakePipeline(device_.device, untile_signature_, kBcPackUntileHlsl,
                         "BcPackUntile");
        if (!plain_pipeline_ || !bc67_pipeline_ || !untile_pipeline_) {
            std::fprintf(stderr, "[bcpack_gpu DEBUG] pipelines: plain=%p bc67=%p untile=%p\n",
                         (void*)plain_pipeline_, (void*)bc67_pipeline_, (void*)untile_pipeline_);
            return false;
        }
        pipelines_ready_ = true;
        return true;
    }

    bool EnsureTables(uint32_t format) {
        if (tables_format_ == format) {
            return true;
        }
        if (!buffers_.tables.Ensure(device_.device, D3D12_HEAP_TYPE_DEFAULT, kTablesBytes,
                                    D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_COPY_DEST) ||
            !buffers_.tables_upload.Ensure(device_.device, D3D12_HEAP_TYPE_UPLOAD, kTablesBytes,
                                           D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_GENERIC_READ)) {
            return false;
        }
        const std::vector<uint8_t> tables = BuildTables(format);
        void* mapped = nullptr;
        if (FAILED(buffers_.tables_upload.resource->Map(0, nullptr, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(mapped, tables.data(), tables.size());
        buffers_.tables_upload.resource->Unmap(0, nullptr);
        tables_format_ = format;
        return true;
    }

    void WaitFence() { device_.WaitFence(); }

    std::mutex mutex_;
    DecoderDevice device_;
    struct {
        PassBuffer records_upload;
        PassBuffer records;
        PassBuffer tables;
        PassBuffer tables_upload;
        PassBuffer blocks;
        PassBuffer blocks_readback;
        PassBuffer status;
        PassBuffer status_readback;
        PassBuffer zeroes;
        PassBuffer states;
        PassBuffer untile_src_upload;
        PassBuffer untile_dst;
        PassBuffer untile_readback;
    } buffers_;
    ID3D12RootSignature* decode_signature_ = nullptr;
    ID3D12RootSignature* untile_signature_ = nullptr;
    ID3D12PipelineState* plain_pipeline_ = nullptr;
    ID3D12PipelineState* bc67_pipeline_ = nullptr;
    ID3D12PipelineState* untile_pipeline_ = nullptr;
    bool ready_ = false;
    bool pipelines_ready_ = false;
    int tables_format_ = -1;
    BcPackGpuPassStats stats_;
};

}  // namespace
}  // namespace blackwall::gpu

#endif  // _WIN32

#if defined(_WIN32)

namespace blackwall::gpu {
namespace {

}  // namespace

bool BcPackGpuEnabled() {
    return EnvIs("BLACKWALL_GPU_BCPACK", "1");
}

bool BcPackGpuAvailable() {
    return BcPackGpuEnabled() && BcPackGpuPass::Shared().Ready();
}

bool BcPackGpuDeviceIsSoftware() {
    return BcPackGpuEnabled() && BcPackGpuPass::Shared().Software();
}

BcPackGpuStats BcPackGpuStatsSnapshot() {
    const BcPackGpuPassStats stats = BcPackGpuPass::Shared().Stats();
    BcPackGpuStats out;
    out.decodes = stats.decodes;
    out.blocks_decoded = stats.blocks_decoded;
    out.untiles = stats.untiles;
    out.elements_untiled = stats.elements_untiled;
    return out;
}

bool GpuDecodeBcPackBlocks(uint8_t bc_format, const uint8_t* records, size_t records_size,
                           uint32_t block_count, uint32_t stride, uint32_t per,
                           std::vector<uint8_t>& out_blocks) {
    out_blocks.clear();
    if (!BcPackGpuEnabled()) {
        return false;
    }
    if (bc_format < 1 || bc_format > 7 || bc_format == 2 || !records ||
        records_size == 0) {
        return false;
    }
    return BcPackGpuPass::Shared().DecodeBlocks(bc_format <= 1u ? 0u : bc_format - 2u, records,
                                                records_size, block_count, stride, per,
                                                out_blocks);
}

bool GpuUntileSubresource(const xg::UntileParams& params, const uint8_t* linear,
                          size_t linear_bytes, uint8_t* destination,
                          size_t destination_capacity) {
    if (!BcPackGpuEnabled() || !linear || !destination || linear_bytes == 0) {
        return false;
    }
    return BcPackGpuPass::Shared().Untile(params, linear, linear_bytes, destination,
                                          destination_capacity);
}

}  // namespace blackwall::gpu

#endif  // _WIN32
