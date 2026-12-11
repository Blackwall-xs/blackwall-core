// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F76 - the GPU fault-logging UAV (u253) beside the 40-bit page directory
// (t254), the per-frame host readback that backfills the directory from it,
// and the pre-dispatch speculative page preparation.
//
// The first part needs no device: the fault buffer records the faulting pages
// the GPU side writes and hands them to the readback once, the speculative
// preparation answers a candidate from the directory or maps it from the owner
// a resolver names or reports that nothing holds it, and the backfill drains a
// frame's faults into the directory so the second access resolves.
//
// The second part is live on a WARP device, through the guest COM path a title
// uses, with the stage's own switch on: a dispatch whose root views and root
// constants all name mapped pages answers every candidate from the directory,
// a dispatch whose extra root SRV names a page nothing holds records that
// fault into u253, and the frame boundary drains it - the buffer is empty
// afterwards and the counts say what the readback did with each page.

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/kernel/xmem_mapping.h"
#include "sx_check.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>

#  include <d3d12.h>

// The guest ABI headers declare the console's anonymous struct/union forms,
// which MSVC warns about under its own extensions switch; this target is held
// to warnings-as-errors, so the warning is scoped to the includes that carry
// the forms and nowhere else.
#  pragma warning(push)
#  pragma warning(disable: 4201)
#  include "blackwall/gpu/d3d12_xs_abi.h"
#  include "blackwall/gpu/shader_ir.h"
#  pragma warning(pop)
#endif

namespace {

#define SX_CHECK(cond)                                                         \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "[test_xmem_gpu_fault_buffer] FAILED: " #cond         \
                      << " at line " << __LINE__ << "\n";                      \
            return 1;                                                          \
        }                                                                      \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                            \
    do {                                                                             \
        const auto check_a = (a);                                                    \
        const auto check_b = (b);                                                    \
        if (!(check_a == check_b)) {                                                 \
            std::cerr << "[test_xmem_gpu_fault_buffer] FAILED: " #a " == " #b        \
                      << " (" << check_a << " != " << check_b << ") at line "        \
                      << __LINE__ << "\n";                                           \
            return 1;                                                                \
        }                                                                            \
    } while (0)

using blackwall::BackfillGpuVaFaultPages;
using blackwall::SpeculativelyPrepareGpuVaPage;
using blackwall::XMemGpuVaBackfillReport;
using blackwall::XMemGpuVaCopyPageResolver;
using blackwall::XMemGpuVaFaultBuffer;
using blackwall::XMemGpuVaLookup;
using blackwall::XMemGpuVaPage;
using blackwall::XMemGpuVaPageDirectory;
using blackwall::XMemGpuVaPrep;
using blackwall::kXMemGpuVaPageBytes;
using blackwall::kXMemGpuVaSpaceBytes;

// ---------------------------------------------------------------------------
// The fault buffer the GPU side writes and the host reads back
// ---------------------------------------------------------------------------
int TestFaultBuffer() {
    XMemGpuVaFaultBuffer faults;
    SX_CHECK_EQ(faults.Pending(), size_t{0});

    // One faulted access logs the page the address falls in, and the readback
    // hands that page base back once.
    faults.Record(0x100000000ull + 1234);
    SX_CHECK_EQ(faults.Pending(), size_t{1});
    std::vector<uint64_t> pages;
    faults.Drain(pages);
    SX_CHECK_EQ(pages.size(), size_t{1});
    SX_CHECK_EQ(pages[0], 0x100000000ull);
    SX_CHECK_EQ(faults.Pending(), size_t{0});
    const blackwall::XMemGpuVaFaultStats stats = faults.GetStats();
    SX_CHECK_EQ(stats.recorded, uint64_t{1});
    SX_CHECK_EQ(stats.pages, uint64_t{1});
    SX_CHECK_EQ(stats.drained, uint64_t{1});

    // A second access to the same page - or to any address inside it - is a
    // duplicate: counted, not stored again, so one hot miss costs one slot.
    faults.Record(0x100000000ull + kXMemGpuVaPageBytes - 1);
    faults.Record(0x100000000ull);
    faults.Record(0x100010000ull + 8);
    SX_CHECK_EQ(faults.Pending(), size_t{2});
    faults.Drain(pages);
    SX_CHECK_EQ(pages.size(), size_t{2});
    SX_CHECK_EQ(pages[0], 0x100000000ull);  // first fault keeps its place
    SX_CHECK_EQ(pages[1], 0x100010000ull);
    // Of the three records exactly one named a page the log already held: the
    // first two fell in the same page and the third named a new one. The page
    // the first frame faulted on was handed back by the readback above, so a
    // fresh fault on it here would be a new fault, not a duplicate.
    SX_CHECK_EQ(faults.GetStats().duplicates, uint64_t{1});
    SX_CHECK_EQ(faults.GetStats().recorded, uint64_t{4});

    // An address outside the 40-bit space names no GPU page: refused, not
    // logged, and nothing for the readback to hand back.
    faults.Record(kXMemGpuVaSpaceBytes);
    faults.Record(0);
    SX_CHECK_EQ(faults.Pending(), size_t{0});
    SX_CHECK_EQ(faults.GetStats().dropped, uint64_t{2});
    faults.Drain(pages);
    SX_CHECK_EQ(pages.size(), size_t{0});

    // The log is bounded: the pages past its capacity are dropped rather than
    // evicting what is still waiting for its readback, and the readback takes
    // exactly the capacity.
    for (uint64_t i = 0; i < XMemGpuVaFaultBuffer::kCapacity + 3; ++i) {
        faults.Record(0x200000000ull + i * kXMemGpuVaPageBytes);
    }
    SX_CHECK_EQ(faults.Pending(), XMemGpuVaFaultBuffer::kCapacity);
    // The stats are cumulative over the buffer's life: the two refusals above
    // plus the three pages the full log dropped here make five.
    SX_CHECK_EQ(faults.GetStats().dropped, uint64_t{5});
    faults.Drain(pages);
    SX_CHECK_EQ(pages.size(), XMemGpuVaFaultBuffer::kCapacity);
    SX_CHECK_EQ(pages.front(), 0x200000000ull);
    SX_CHECK_EQ(faults.Pending(), size_t{0});

    // A page faulted again after its readback is a fault of the next frame,
    // and is logged again rather than remembered as seen.
    faults.Record(0x200000000ull);
    SX_CHECK_EQ(faults.Pending(), size_t{1});
    faults.Drain(pages);
    SX_CHECK_EQ(pages.size(), size_t{1});
    return 0;
}

// ---------------------------------------------------------------------------
// Pre-dispatch speculative page preparation
// ---------------------------------------------------------------------------
int TestSpeculativePreparation() {
    XMemGpuVaPageDirectory directory;
    SX_CHECK(directory.Map(0x100000000ull, kXMemGpuVaPageBytes, 7).ok());

    // A resolver that owns one page of the space, as the shim's shadow scan
    // owns the pages of the buffers it keeps.
    constexpr uint64_t kOwnedBase = 0x300000000ull;
    const XMemGpuVaCopyPageResolver resolver = [](uint64_t va) -> blackwall::XMemCopyPage {
        if (va >= kOwnedBase && va < kOwnedBase + kXMemGpuVaPageBytes) {
            return 42;
        }
        return blackwall::kXMemInvalidCopyPage;
    };

    // A page the directory answers costs one probe and changes nothing.
    XMemGpuVaPage page;
    SX_CHECK_EQ(directory.PageCount(), size_t{1});
    SX_CHECK_EQ(static_cast<int>(SpeculativelyPrepareGpuVaPage(directory, 0x100000000ull + 128, resolver)),
                static_cast<int>(XMemGpuVaPrep::AlreadyMapped));
    SX_CHECK_EQ(directory.PageCount(), size_t{1});

    // A page the directory does not answer but the resolver holds is mapped
    // ahead of the first fault: one page, at its own address, naming the
    // owner's own frame.
    SX_CHECK_EQ(static_cast<int>(SpeculativelyPrepareGpuVaPage(directory, kOwnedBase + 4096, resolver)),
                static_cast<int>(XMemGpuVaPrep::Mapped));
    SX_CHECK_EQ(directory.PageCount(), size_t{2});
    SX_CHECK(directory.Lookup(kOwnedBase + 4096, page) == XMemGpuVaLookup::Mapped);
    SX_CHECK_EQ(page.copy_page, blackwall::XMemCopyPage{42});
    SX_CHECK_EQ(page.gpu_va, kOwnedBase);
    // The map was the one page and not the resolver's whole reach: a page
    // beside it is still the directory's to answer.
    SX_CHECK(directory.Lookup(kOwnedBase + kXMemGpuVaPageBytes, page) ==
             XMemGpuVaLookup::Unmapped);

    // A page nothing holds is left to the fault buffer: the directory is
    // unchanged and the answer names the miss.
    SX_CHECK_EQ(static_cast<int>(SpeculativelyPrepareGpuVaPage(directory, 0x600000000ull, resolver)),
                static_cast<int>(XMemGpuVaPrep::Unowned));
    SX_CHECK_EQ(directory.PageCount(), size_t{2});
    SX_CHECK_EQ(static_cast<int>(SpeculativelyPrepareGpuVaPage(directory, 0x600000000ull, nullptr)),
                static_cast<int>(XMemGpuVaPrep::Unowned));

    // An address that is not a 40-bit GPU virtual address is not a candidate
    // at all, and zero is no address.
    SX_CHECK_EQ(static_cast<int>(SpeculativelyPrepareGpuVaPage(directory, 0, resolver)),
                static_cast<int>(XMemGpuVaPrep::NotGpuVa));
    SX_CHECK_EQ(static_cast<int>(SpeculativelyPrepareGpuVaPage(directory, kXMemGpuVaSpaceBytes, resolver)),
                static_cast<int>(XMemGpuVaPrep::NotGpuVa));
    SX_CHECK_EQ(directory.PageCount(), size_t{2});

    // The names the diagnostics log are the answers themselves.
    SX_CHECK_EQ(std::string(blackwall::XMemGpuVaPrepName(XMemGpuVaPrep::AlreadyMapped)),
                std::string("already-mapped"));
    SX_CHECK_EQ(std::string(blackwall::XMemGpuVaPrepName(XMemGpuVaPrep::Unowned)),
                std::string("unowned"));
    return 0;
}

// ---------------------------------------------------------------------------
// The per-frame readback and the directory backfill
// ---------------------------------------------------------------------------
int TestBackfill() {
    XMemGpuVaPageDirectory directory;
    XMemGpuVaFaultBuffer faults;
    SX_CHECK(directory.Map(0x100000000ull, kXMemGpuVaPageBytes, 7).ok());

    constexpr uint64_t kOwnedBase = 0x300000000ull;
    const XMemGpuVaCopyPageResolver resolver = [](uint64_t va) -> blackwall::XMemCopyPage {
        if (va >= kOwnedBase && va < kOwnedBase + kXMemGpuVaPageBytes) {
            return 42;
        }
        return blackwall::kXMemInvalidCopyPage;
    };

    // A frame's faults: one page the directory already answers by the time the
    // readback runs (mapped between the fault and the frame boundary), one
    // page an owner holds, and one nothing holds.
    faults.Record(0x100000000ull + 64);
    faults.Record(kOwnedBase + 128);
    faults.Record(0x600000000ull + 192);
    SX_CHECK_EQ(faults.Pending(), size_t{3});

    const XMemGpuVaBackfillReport report =
        BackfillGpuVaFaultPages(directory, faults, resolver);
    SX_CHECK_EQ(report.pages, uint64_t{3});
    SX_CHECK_EQ(report.already_mapped, uint64_t{1});
    SX_CHECK_EQ(report.mapped, uint64_t{1});
    SX_CHECK_EQ(report.unresolved, uint64_t{1});
    // The readback leaves the buffer empty: the next frame's faults are the
    // next frame's own.
    SX_CHECK_EQ(faults.Pending(), size_t{0});
    SX_CHECK_EQ(faults.GetStats().drained, uint64_t{3});

    // The backfilled page is the directory's to answer now, and it names the
    // owner's frame.
    XMemGpuVaPage page;
    SX_CHECK(directory.Lookup(kOwnedBase + 128, page) == XMemGpuVaLookup::Mapped);
    SX_CHECK_EQ(page.copy_page, blackwall::XMemCopyPage{42});

    // A second readback with nothing new reports nothing and maps nothing.
    const XMemGpuVaBackfillReport empty =
        BackfillGpuVaFaultPages(directory, faults, resolver);
    SX_CHECK_EQ(empty.pages, uint64_t{0});
    SX_CHECK_EQ(empty.mapped, uint64_t{0});
    return 0;
}

#if defined(_WIN32)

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
constexpr int kGuestResGetGpuVa = 11;
constexpr int kGuestDevCreateCommandQueue = 8;
constexpr int kGuestDevCreateCommandAllocator = 9;
constexpr int kGuestDevCreateComputePipelineState = 11;
constexpr int kGuestDevCreateCommandList = 12;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestDevCreateCommittedResource = 27;
constexpr int kGuestDevCreateFence = 36;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 16;
constexpr int kFenceSetEventOnCompletion = 9;
constexpr int kAllocReset = 8;
constexpr int kListClose = 9;
constexpr int kListReset = 10;
constexpr int kListDispatch = 14;
constexpr int kListSetPipelineState = 25;
constexpr int kListSetComputeRootSignature = 33;
constexpr int kListSetComputeRootSrv = 43;
constexpr int kListSetComputeRootUav = 45;

// The dispatch reads slot 0 and writes slot 1; slot 2 is declared and never
// touched, which is what the fault-recording dispatch binds its raw candidate
// to: an address the runner holds nothing for, reached by no shader access.
constexpr uint32_t kThreads = 8;
constexpr uint32_t kBufferBytes = 8192;
// The fault-recording dispatch binds its untouched slot to this raw page:
// inside the 40-bit space, outside every range the runner holds, and chosen
// as a constant so the test states the candidate it expects the scan to
// record rather than deriving one from a host address.
constexpr uint64_t kRawCandidateVa = 0x123450000;

struct Live {
    uint64_t handle = 0;
    void* guest_device = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* root_sig = nullptr;
    void* pso = nullptr;
    void* input = nullptr;
    void* output = nullptr;
    void* fence = nullptr;
    uint64_t input_va = 0;
    uint64_t output_va = 0;
    uint64_t fence_value = 0;
};

void* CreateDeviceLocalBuffer(void* guest_device, uint32_t bytes) {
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
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* resource = nullptr;
    if (CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap,
                  uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                  uintptr_t{D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
                  static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                  &resource) != 0) {
        return nullptr;
    }
    return resource;
}

bool CreateRootSignature(Live& live) {
    D3D12_ROOT_PARAMETER params[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        params[i].ParameterType = i == 1 ? D3D12_ROOT_PARAMETER_TYPE_UAV
                                         : D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[i].Descriptor.ShaderRegister = i;
        params[i].Descriptor.RegisterSpace = 0;
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 3;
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

bool CreatePipeline(Live& live) {
    const std::string source = R"(
        ByteAddressBuffer In : register(t0);
        RWByteAddressBuffer Out : register(u1);
        [numthreads(8, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint value = In.Load(tid.x * 4u);
            Out.Store(tid.x * 4u, value * 3u + 7u);
        }
    )";
    std::vector<uint8_t> dxbc;
    const blackwall::Status compiled = blackwall::CompileHlslToDxbc(source, "main", "cs_5_1", dxbc);
    if (!compiled.ok()) {
        std::cerr << "[test_xmem_gpu_fault_buffer] the compute program did not compile: "
                  << compiled.message << "\n";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(live.root_sig);
    desc.CS.pShaderBytecode = dxbc.data();
    desc.CS.BytecodeLength = dxbc.size();
    return CallGuest(live.guest_device, kGuestDevCreateComputePipelineState, &desc,
                     static_cast<void*>(nullptr), &live.pso) == 0 &&
           live.pso != nullptr;
}

bool Submit(Live& live) {
    void* lists[1] = {live.list};
    if (CallGuest(live.queue, kQueueExecuteCommandLists, uintptr_t{1},
                  static_cast<void*>(lists), uintptr_t{0}) != 0) {
        return false;
    }
    live.fence_value += 1;
    if (CallGuest(live.queue, kQueueSignal, live.fence, live.fence_value, uintptr_t{0}) != 0) {
        return false;
    }
    return CallGuest(live.fence, kFenceSetEventOnCompletion, live.fence_value, uintptr_t{0},
                     uintptr_t{0}) == 0;
}

// A fresh command list is already in the recording state, so the first
// recording of a newly created allocator and list must not reset them: the
// host, exactly like D3D12, answers E_FAIL for a reset that would put a list
// that never closed back into recording. From the second recording on, the
// allocator is reset before the list that used it, exactly as a title does
// between frames.
bool BeginRecording(Live& live, bool reset) {
    if (reset) {
        if (CallGuest(live.allocator, kAllocReset, uintptr_t{0}, uintptr_t{0},
                      uintptr_t{0}) != 0) {
            return false;
        }
        if (CallGuest(live.list, kListReset, live.allocator, static_cast<void*>(nullptr),
                      uintptr_t{0}) != 0) {
            return false;
        }
    }
    if (CallGuest(live.list, kListSetComputeRootSignature, live.root_sig, uintptr_t{0},
                  uintptr_t{0}) != 0) {
        return false;
    }
    return CallGuest(live.list, kListSetPipelineState, live.pso) == 0;
}

// CreateLive answers 0 when the whole guest device, its queue, its list, the
// root signature and the pipeline state exist. It returns an int, not a bool,
// because SX_CHECK returns 1 on failure and a bool would read that as success.
int CreateLive(Live& live) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK(D3D12XboxCreateSyntheticDevice(&params, &live.handle) == 0);
    SX_CHECK(D3D12XboxCreateGuestDevice(live.handle, &live.guest_device) == 0);
    SX_CHECK(live.guest_device != nullptr);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateCommandQueue, &queue_desc,
                       static_cast<void*>(nullptr), &live.queue) == 0);
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateCommandAllocator,
                       uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                       &live.allocator) == 0);
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                       uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, live.allocator,
                       static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                       &live.list) == 0);
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateFence, uintptr_t{0},
                       uintptr_t{D3D12_FENCE_FLAG_NONE}, static_cast<void*>(nullptr),
                       &live.fence) == 0);
    SX_CHECK(CreateRootSignature(live));
    SX_CHECK(CreatePipeline(live));

    live.input = CreateDeviceLocalBuffer(live.guest_device, kBufferBytes);
    live.output = CreateDeviceLocalBuffer(live.guest_device, kBufferBytes);
    SX_CHECK(live.input != nullptr);
    SX_CHECK(live.output != nullptr);
    live.input_va = static_cast<uint64_t>(CallGuest(live.input, kGuestResGetGpuVa, uintptr_t{0},
                                                    uintptr_t{0}, uintptr_t{0}));
    live.output_va = static_cast<uint64_t>(CallGuest(live.output, kGuestResGetGpuVa, uintptr_t{0},
                                                     uintptr_t{0}, uintptr_t{0}));
    SX_CHECK(live.input_va != 0);
    SX_CHECK(live.output_va != 0);
    return 0;
}

void DestroyLive(Live& live) {
    if (live.fence) CallGuest(live.fence, kGuestRelease);
    if (live.pso) CallGuest(live.pso, kGuestRelease);
    if (live.root_sig) CallGuest(live.root_sig, kGuestRelease);
    if (live.list) CallGuest(live.list, kGuestRelease);
    if (live.allocator) CallGuest(live.allocator, kGuestRelease);
    if (live.queue) CallGuest(live.queue, kGuestRelease);
    if (live.input) CallGuest(live.input, kGuestRelease);
    if (live.output) CallGuest(live.output, kGuestRelease);
    if (live.guest_device) CallGuest(live.guest_device, kGuestRelease);
    if (live.handle) D3D12XboxDestroyDevice(live.handle);
}

// The live half: the dispatch path's speculative preparation, and the frame
// boundary's readback, over a device that really executes.
int TestLivePreparation() {
    Live live;
    if (CreateLive(live) != 0) {
        std::cerr << "[test_xmem_gpu_fault_buffer] no live device; skipping the live half\n";
        DestroyLive(live);
        return 0;
    }

    D3D12XBOX_HEAP_PLACEMENT_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetHeapPlacementStats(&before), 0);

    // The first dispatch: every root SRV and UAV names a buffer the runner
    // keeps a shadow for, so every candidate is answered from the directory
    // and nothing is faulted, prepared or recorded.
    SX_CHECK(BeginRecording(live, /*reset=*/false));
    SX_CHECK_EQ(CallGuest(live.list, kListSetComputeRootSrv, uintptr_t{0}, live.input_va,
                          uintptr_t{0}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListSetComputeRootUav, uintptr_t{1}, live.output_va,
                          uintptr_t{0}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListSetComputeRootSrv, uintptr_t{2}, live.input_va,
                          uintptr_t{0}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListDispatch, uintptr_t{kThreads}, uintptr_t{1},
                          uintptr_t{1}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListClose), 0);
    SX_CHECK(Submit(live));

    D3D12XBOX_HEAP_PLACEMENT_STATS clean{};
    SX_CHECK_EQ(D3D12XboxGetHeapPlacementStats(&clean), 0);
    SX_CHECK_EQ(clean.GpuVaSpecCandidates - before.GpuVaSpecCandidates, uint64_t{3});
    SX_CHECK_EQ(clean.GpuVaSpecHits - before.GpuVaSpecHits, uint64_t{3});
    SX_CHECK_EQ(clean.GpuVaSpecPreps - before.GpuVaSpecPreps, uint64_t{0});
    SX_CHECK_EQ(clean.GpuVaFaultsRecorded - before.GpuVaFaultsRecorded, uint64_t{0});

    // The second dispatch: the untouched slot names a raw page the runner
    // holds nothing for. The speculative scan records exactly that fault into
    // u253 before the dispatch goes out, and the dispatch itself reads
    // nothing from that slot, so the device never sees the miss.
    SX_CHECK(BeginRecording(live, /*reset=*/true));
    SX_CHECK_EQ(CallGuest(live.list, kListSetComputeRootSrv, uintptr_t{0}, live.input_va,
                          uintptr_t{0}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListSetComputeRootUav, uintptr_t{1}, live.output_va,
                          uintptr_t{0}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListSetComputeRootSrv, uintptr_t{2}, kRawCandidateVa,
                          uintptr_t{0}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListDispatch, uintptr_t{kThreads}, uintptr_t{1},
                          uintptr_t{1}), 0);
    SX_CHECK_EQ(CallGuest(live.list, kListClose), 0);
    SX_CHECK(Submit(live));

    D3D12XBOX_HEAP_PLACEMENT_STATS faulted{};
    SX_CHECK_EQ(D3D12XboxGetHeapPlacementStats(&faulted), 0);
    SX_CHECK_EQ(faulted.GpuVaSpecCandidates - clean.GpuVaSpecCandidates, uint64_t{3});
    SX_CHECK_EQ(faulted.GpuVaSpecHits - clean.GpuVaSpecHits, uint64_t{2});
    SX_CHECK_EQ(faulted.GpuVaSpecPreps - clean.GpuVaSpecPreps, uint64_t{0});
    SX_CHECK_EQ(faulted.GpuVaFaultsRecorded - clean.GpuVaFaultsRecorded, uint64_t{1});
    SX_CHECK_EQ(faulted.GpuVaFaultsPending, uint64_t{1});

    // The frame boundary is the host's readback: the buffer is drained and
    // the page it named is reported for what it is - one the runner holds
    // nothing for, which is the bring-up diagnosis the stage exists for.
    SX_CHECK_EQ(D3D12XboxAdvanceFrameBoundary(), 0);
    D3D12XBOX_HEAP_PLACEMENT_STATS drained{};
    SX_CHECK_EQ(D3D12XboxGetHeapPlacementStats(&drained), 0);
    SX_CHECK_EQ(drained.GpuVaFaultsPending, uint64_t{0});
    SX_CHECK_EQ(drained.GpuVaFaultsDrained - faulted.GpuVaFaultsDrained, uint64_t{1});
    SX_CHECK_EQ(drained.GpuVaFaultsUnresolved - faulted.GpuVaFaultsUnresolved, uint64_t{1});
    SX_CHECK_EQ(drained.GpuVaBackfills - faulted.GpuVaBackfills, uint64_t{0});

    DestroyLive(live);
    std::cout << "[test_xmem_gpu_fault_buffer] live half: the dispatch path prepared its "
                 "candidates and the frame boundary drained the fault buffer\n";
    return 0;
}

#endif  // defined(_WIN32)

}  // namespace

int main() {
#if defined(_WIN32)
    // The stage is class B: the shim's paths run only when the run asks for
    // them, and this run asks.
    _putenv_s("BLACKWALL_GPUVA_FAULTS", "1");
#endif
    int rc = 0;
    if ((rc = TestFaultBuffer()) != 0) return rc;
    if ((rc = TestSpeculativePreparation()) != 0) return rc;
    if ((rc = TestBackfill()) != 0) return rc;
#if defined(_WIN32)
    if ((rc = TestLivePreparation()) != 0) return rc;
#endif
    std::cout << "[test_xmem_gpu_fault_buffer] all checks passed\n";
    return 0;
}
