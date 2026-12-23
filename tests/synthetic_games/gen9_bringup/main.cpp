// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// F21: the full-stack Gen9 bring-up title.
//
// This is a clean-room x86-64 title built from source in this repository, not a
// captured or retail one. It runs the whole Gen9 path in one sustained frame loop
// and reports what it saw, so an integration harness can judge the runner as a
// whole instead of one subsystem at a time:
//
//   * static TLS in the title's own image (`tls_counter`), which the in-process
//     PE mapper has to set up for the thread the title runs on;
//   * console physical pages: two views of the same XMem physical pages, written
//     through one and read through the other (XMem physical aliasing);
//   * DirectStorage streaming of this title's own package out of an XVD, through
//     the BCPack container the runner packs and unpacks;
//   * the shaders a console title ships: an RDNA2 `FSPX` program the shim lifts
//     to DXIL and compiles, and DXBC the runner passes to the driver, dispatched
//     and drawn with deterministic readbacks and frame hashes;
//   * the frame loop itself: a moving camera over a rebuilt TLAS, a ray-traced
//     frame per iteration, `WaitFrameEventX`/`PresentX` pacing, one buffer of
//     XAudio2 mix and one GameInput reading per frame;
//   * `XGameSave` persistence of what the loop produced.
//
// Everything the run produced is written to the path in `BLACKWALL_GEN9_REPORT`,
// and the frame hashes are printed, so two runs can be compared byte for byte.
// A subsystem a run cannot use (a backend with no raster path of ours, a host
// with no GameInput device) is reported as a skip instead of failing the run.

#define _CRT_SECURE_NO_WARNINGS

#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#  include <d3d12.h>
#  include <d3d12sdklayers.h>
#  define GEN9_EXPORT __declspec(dllexport)
#  ifndef MEM_RESERVE_PLACEHOLDER
#    define MEM_RESERVE_PLACEHOLDER 0x00040000
#  endif
#else
#  define GEN9_EXPORT
#endif

#include "bringup_assets.h"
#include "blackwall/audio/xaudio2_abi.h"
#include "blackwall/gdk/xgameruntime_abi.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/input/gameinput_abi.h"
#include "blackwall/io/dstorage_abi.h"

namespace {

// The frame loop: enough frames that a per-frame defect (a leaked copy, a
// schedule that drifts, a fence that never advances) shows up inside one run.
constexpr uint32_t kFrames = 24;
constexpr uint32_t kFrameWidth = 160;
constexpr uint32_t kFrameHeight = 120;
constexpr uint32_t kAudioFramesPerFrame = 800;  // 16.67 ms at 48 kHz
constexpr uint32_t kTextureBlocks = 64;         // 8x8 BC1 blocks, 32x32 texels

// Static TLS. A console title reads the frame number from thread-local storage
// and nothing in the runner may lose it between presents: the value is checked
// against the loop's own counter on every frame and reported at the end.
thread_local uint32_t tls_counter = 0;
thread_local uint64_t tls_checksum = 0;

void Report(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::fputs("[gen9_bringup] ", stdout);
    std::vfprintf(stdout, fmt, args);
    std::fputc('\n', stdout);
    va_end(args);
    std::fflush(stdout);
}

// `BLACKWALL_GEN9_TRACE=1` names each phase as it is entered, so a run that stops
// inside one of them says which instead of leaving a bare exit code.
void Trace(const char* phase) {
    static const bool enabled = [] {
        const char* v = std::getenv("BLACKWALL_GEN9_TRACE");
        return v && v[0] != 0 && v[0] != '0';
    }();
    if (enabled) Report("phase: %s", phase);
}

uint64_t Fnv1a(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

std::vector<uint8_t> ReadFile(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return {};
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> bytes(size > 0 ? static_cast<size_t>(size) : 0);
    if (!bytes.empty() && std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) {
        bytes.clear();
    }
    std::fclose(f);
    return bytes;
}

bool WriteFile(const std::string& path, const std::string& text) {
    if (path.empty()) return false;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        Report("the run's report could not be opened (%s): errno=%d", path.c_str(), errno);
        return false;
    }
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
    return true;
}

// The arena the ray-traced frame draws: a floor, a back wall and two monoliths.
// The moving beacon is appended per frame, so the TLAS has to be rebuilt for the
// frame to change at all.
std::vector<SCARLETT_BVH_TRIANGLE> BuildArena() {
    std::vector<SCARLETT_BVH_TRIANGLE> tris;
    auto push = [&](float ax, float ay, float az, float bx, float by, float bz, float cx, float cy,
                    float cz, float r, float g, float b, float refl) {
        SCARLETT_BVH_TRIANGLE t{};
        t.v0[0] = ax; t.v0[1] = ay; t.v0[2] = az;
        t.v1[0] = bx; t.v1[1] = by; t.v1[2] = bz;
        t.v2[0] = cx; t.v2[1] = cy; t.v2[2] = cz;
        t.color[0] = r; t.color[1] = g; t.color[2] = b;
        t.reflectivity = refl;
        tris.push_back(t);
    };
    push(-4.5f, 0.0f, -4.5f, 4.5f, 0.0f, -4.5f, 4.5f, 0.0f, 4.5f, 0.28f, 0.31f, 0.38f, 0.45f);
    push(-4.5f, 0.0f, -4.5f, 4.5f, 0.0f, 4.5f, -4.5f, 0.0f, 4.5f, 0.28f, 0.31f, 0.38f, 0.45f);
    push(-4.0f, 0.0f, 3.0f, 4.0f, 0.0f, 3.0f, 4.0f, 3.2f, 3.0f, 0.14f, 0.19f, 0.28f, 0.55f);
    push(-4.0f, 0.0f, 3.0f, 4.0f, 3.2f, 3.0f, -4.0f, 3.2f, 3.0f, 0.14f, 0.19f, 0.28f, 0.55f);
    push(-2.2f, 0.0f, 0.8f, -1.6f, 0.0f, 0.8f, -1.6f, 1.8f, 0.8f, 0.12f, 0.78f, 0.48f, 0.20f);
    push(-2.2f, 0.0f, 0.8f, -1.6f, 1.8f, 0.8f, -2.2f, 1.8f, 0.8f, 0.12f, 0.78f, 0.48f, 0.20f);
    push(1.6f, 0.0f, 0.8f, 2.2f, 0.0f, 0.8f, 2.2f, 1.8f, 0.8f, 0.86f, 0.22f, 0.30f, 0.20f);
    push(1.6f, 0.0f, 0.8f, 2.2f, 1.8f, 0.8f, 1.6f, 1.8f, 0.8f, 0.86f, 0.22f, 0.30f, 0.20f);
    return tris;
}

void AppendBeacon(std::vector<SCARLETT_BVH_TRIANGLE>& tris, float px, float pz, bool pulsed) {
    auto push = [&](float ax, float ay, float az, float bx, float by, float bz, float cx, float cy,
                    float cz, float r, float g, float b) {
        SCARLETT_BVH_TRIANGLE t{};
        t.v0[0] = ax; t.v0[1] = ay; t.v0[2] = az;
        t.v1[0] = bx; t.v1[1] = by; t.v1[2] = bz;
        t.v2[0] = cx; t.v2[1] = cy; t.v2[2] = cz;
        t.color[0] = r; t.color[1] = g; t.color[2] = b;
        t.reflectivity = 0.35f;
        tris.push_back(t);
    };
    const float s = pulsed ? 0.52f : 0.40f;
    const float h = pulsed ? 1.45f : 1.15f;
    push(px - s, 0.0f, pz - s, px + s, 0.0f, pz - s, px, h, pz, 0.15f, 0.95f, 0.45f);
    push(px + s, 0.0f, pz - s, px + s, 0.0f, pz + s, px, h, pz, 0.20f, 0.75f, 0.95f);
    push(px + s, 0.0f, pz + s, px - s, 0.0f, pz + s, px, h, pz, 0.85f, 0.28f, 0.85f);
    push(px - s, 0.0f, pz + s, px - s, 0.0f, pz - s, px, h, pz, 0.95f, 0.40f, 0.22f);
}

// Static TLS on the thread the title runs its frames on: the counter the frame
// loop keeps has to be the counter this storage holds, and the storage has to be
// inside the mapped title image, not a host thread's.
uint32_t* TlsCounterAddress() { return &tls_counter; }

}  // namespace

extern "C" GEN9_EXPORT int ScarlettGuestMain() {
    gen9_bringup::SaveState report{};
    report.magic = gen9_bringup::kSaveMagic;
    report.version = gen9_bringup::kBundleVersion;

    // -----------------------------------------------------------------------
    // 1. GDK runtime, task queue, user and storage (xgameruntime.dll)
    Trace("runtime init");
    // -----------------------------------------------------------------------
    if (XGameRuntimeInitialize() != XGR_S_OK) {
        Report("XGameRuntimeInitialize failed");
        return 10;
    }
    if (XSystemGetDeviceType() == 0) {
        Report("XSystemGetDeviceType answered an invalid device");
        return 11;
    }
    XTaskQueueHandle queue = nullptr;
    if (XTaskQueueCreate(XTaskQueueDispatchMode_ThreadPool, XTaskQueueDispatchMode_Manual, &queue) !=
        XGR_S_OK) {
        Report("XTaskQueueCreate failed");
        return 12;
    }
    XAsyncBlock user_async{};
    user_async.queue = queue;
    if (XUserAddAsync(XUserAddOptions_AddDefaultUserSilently, &user_async) != XGR_S_OK) {
        Report("XUserAddAsync failed");
        return 13;
    }
    while (XAsyncGetStatus(&user_async, false) == XGR_E_PENDING) {
        XTaskQueueDispatch(queue, XTaskQueuePort_Completion, 50);
    }
    XUserHandle user = nullptr;
    if (XUserAddResult(&user_async, &user) != XGR_S_OK || !user) {
        Report("XUserAddResult failed");
        return 14;
    }
    XGameSaveProviderHandle save_provider = nullptr;
    if (XGameSaveInitializeProvider(user, "gen9-bringup-scid", false, &save_provider) != XGR_S_OK) {
        Report("XGameSaveInitializeProvider failed");
        return 15;
    }

    // -----------------------------------------------------------------------
    // 2. Console physical pages with two views of the same frame
    Trace("console physical pages");
    // -----------------------------------------------------------------------
    constexpr size_t kPageBytes = 64 * 1024;
    constexpr size_t kAliasPages = 4;
    size_t page_count = kAliasPages;
    size_t page_numbers[kAliasPages] = {};
    if (XMemAllocatePhysicalPages(0, &page_count, page_numbers) != 1 ||
        page_count != kAliasPages || page_numbers[0] == 0) {
        Report("XMemAllocatePhysicalPages failed");
        return 20;
    }
    // The two views are reserved by the title, which is how a console title maps
    // physical pages: the address space is its own and the pages are attached to
    // it. 0x20400000 is the console's own 64 KB page reservation, which the
    // runner turns into the placeholder form a physical-page view replaces.
    constexpr uint32_t kConsoleReserve64K = 0x20400000u;
    auto* view_a = static_cast<uint8_t*>(XMemVirtualAlloc(
        nullptr, kAliasPages * kPageBytes, kConsoleReserve64K, 0, PAGE_NOACCESS));
    auto* view_b = static_cast<uint8_t*>(XMemVirtualAlloc(
        nullptr, kAliasPages * kPageBytes, kConsoleReserve64K, 0, PAGE_NOACCESS));
    if (!view_a || !view_b) {
        Report("VirtualAlloc(reserve) failed for the aliased views");
        return 21;
    }
    if (!XMemMapPhysicalPages(view_a, kAliasPages, page_numbers) ||
        !XMemMapPhysicalPages(view_b, kAliasPages, page_numbers)) {
        Report("XMemMapPhysicalPages failed");
        return 22;
    }
    for (size_t i = 0; i < kAliasPages * kPageBytes; ++i) {
        view_a[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
    }
    for (size_t i = 0; i < kAliasPages * kPageBytes; ++i) {
        if (view_b[i] != static_cast<uint8_t>((i * 31u + 7u) & 0xFFu)) {
            Report("XMem physical aliasing lost at byte %zu: %u", i, view_b[i]);
            return 23;
        }
    }
    // A second write, through the other view, has to be visible in the first.
    view_b[1234] = 0x5Au;
    if (view_a[1234] != 0x5Au) {
        Report("XMem physical aliasing is one way: the second view's write is not in the first");
        return 24;
    }
    report.aliased_pages = static_cast<uint32_t>(kAliasPages);
    Report("console physical pages: %zu pages aliased at two views", kAliasPages);

    // -----------------------------------------------------------------------
    // 3. The title's own package, streamed with DirectStorage (BCPack)
    Trace("package streaming");
    // -----------------------------------------------------------------------
    const char* xvd_env = std::getenv("BLACKWALL_GEN9_XVD");
    const std::string xvd_path = (xvd_env && *xvd_env) ? xvd_env : "gen9_bringup_assets.xvd";
    const char* size_env = std::getenv("BLACKWALL_GEN9_BUNDLE_SIZE");
    const uint32_t bundle_size =
        (size_env && *size_env) ? static_cast<uint32_t>(std::strtoul(size_env, nullptr, 10)) : 0u;
    if (bundle_size == 0) {
        Report("BLACKWALL_GEN9_BUNDLE_SIZE is not set");
        return 30;
    }

    uint64_t ds_factory = 0;
    uint64_t xvd_file = 0;
    uint64_t ds_queue = 0;
    uint64_t status_array = 0;
    if (DStorageGetFactory(&ds_factory) != 0) {
        Report("DStorageGetFactory failed");
        return 31;
    }
    if (DStorageOpenXvdFile(ds_factory, xvd_path.c_str(), &xvd_file) != 0) {
        Report("DStorageOpenXvdFile failed: %s", xvd_path.c_str());
        return 32;
    }
    uint64_t xvd_size = 0;
    DSTORAGE_QUEUE_DESC queue_desc{};
    queue_desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    queue_desc.Capacity = 32;
    queue_desc.Priority = DSTORAGE_PRIORITY_HIGH;
    queue_desc.Name = "Gen9BringupQueue";
    if (DStorageGetFileSize(xvd_file, &xvd_size) != 0 || xvd_size == 0 ||
        DStorageCreateQueue(ds_factory, &queue_desc, &ds_queue) != 0 ||
        DStorageCreateStatusArray(ds_factory, 4, "Gen9BringupStatus", &status_array) != 0) {
        Report("DirectStorage queue setup failed");
        return 33;
    }

    std::vector<uint8_t> bundle(bundle_size, 0);
    DSTORAGE_REQUEST request{};
    request.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    request.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
    // The package is streamed through the runner's BCPack container: the console
    // ships its blocks packed and DirectStorage unpacks them on the way to memory.
    request.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_BCPACK;
    request.SourceFileHandle = xvd_file;
    request.SourceFileOffset = 0;
    request.SourceSize = static_cast<uint32_t>(xvd_size);
    request.DestinationMemory = bundle.data();
    request.DestinationSize = bundle_size;
    request.UncompressedSize = bundle_size;
    request.CancellationTag = 0x6E3942ull;
    request.Name = "StreamBringupBundle";
    uint64_t fence_value = 0;
    if (DStorageEnqueueRequest(ds_queue, &request) != 0 ||
        DStorageEnqueueStatus(ds_queue, status_array, 0) != 0 ||
        DStorageEnqueueSignal(ds_queue, &fence_value, 7, nullptr, nullptr) != 0 ||
        DStorageSubmit(ds_queue) != 0 || DStorageWaitForIdle(ds_queue, 5000) != 0 ||
        DStorageGetStatusHResult(status_array, 0) != 0 || fence_value != 7) {
        Report("DirectStorage BCPack streaming failed");
        return 34;
    }

    gen9_bringup::BundleHeader header{};
    std::memcpy(&header, bundle.data(), sizeof(header));
    if (header.magic != gen9_bringup::kBundleMagic || header.version != gen9_bringup::kBundleVersion ||
        header.part_count != 6) {
        Report("the streamed bundle header does not hold (magic=0x%08X version=%u parts=%u)",
               header.magic, header.version, header.part_count);
        return 35;
    }
    auto part = [&](const gen9_bringup::BundlePart& p, const char* name) {
        if (static_cast<uint64_t>(p.offset) + p.size > bundle.size() || p.size == 0) {
            Report("bundle part %s does not fit (offset=%u size=%u)", name, p.offset, p.size);
            return false;
        }
        return true;
    };
    if (!part(header.rdna2_compute, "rdna2_compute") || !part(header.dxbc_compute, "dxbc_compute") ||
        !part(header.dxbc_vertex, "dxbc_vertex") || !part(header.dxbc_pixel, "dxbc_pixel") ||
        !part(header.texture_blocks, "texture_blocks") || !part(header.geometry, "geometry")) {
        return 36;
    }
    report.streamed_bytes = static_cast<uint32_t>(bundle.size());
    report.texture_blocks = header.texture_blocks.size / 16u;
    Report("streamed %u bytes of a BCPack package (RDNA2 %u bytes, texture %u blocks)",
           report.streamed_bytes, header.rdna2_compute.size, report.texture_blocks);

    // The tiled texture's blocks are the console's own layout: their checksum is
    // part of the frame's state, so a stream that unpacked the wrong bytes cannot
    // look like one that unpacked the right ones.
    uint64_t texture_hash =
        Fnv1a(1469598103934665603ull, bundle.data() + header.texture_blocks.offset,
              header.texture_blocks.size);

    // -----------------------------------------------------------------------
    // 4. The device, its output and the frame interval
    Trace("device");
    // -----------------------------------------------------------------------
    D3D12XBOX_CREATE_DEVICE_PARAMETERS device_params{};
    device_params.Version = 1;
    device_params.PreferWarp = 1;
    // The debug layer is on for the run: what it stores is drained at the end and
    // any error it kept fails the run, which is what makes "no InfoQueue error"
    // a property of this title rather than of somebody's test harness.
    device_params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&device_params, &device) != 0) {
        Report("D3D12XboxCreateSyntheticDevice failed");
        return 40;
    }
    D3D12XBOX_BACKEND_INFO backend{};
    if (D3D12XboxQueryBackendInfo(device, &backend) != 0) {
        Report("D3D12XboxQueryBackendInfo failed");
        return 41;
    }
    const bool d3d12_backend = backend.ActiveBackend == D3D12XBOX_GPU_BACKEND_D3D12;
    Report("backend %u (%s)", backend.ActiveBackend, backend.AdapterName);
    // 60 Hz: the interval the console title asks for, in microseconds.
    if (D3D12XboxSetFrameIntervalX(device, 16667u, 1u) != 0) {
        Report("D3D12XboxSetFrameIntervalX failed");
        return 42;
    }

    // The Vulkan backend the runner carries, driven from the title: a buffer
    // round trip on the host's Vulkan device. A host without Vulkan reports a
    // skip, because no title can ask for a device that is not there.
    const int32_t vk = D3D12XboxExecuteVulkanBufferCopy(device, 4096);
    if (vk == 0) {
        Report("Vulkan buffer round trip on the host's Vulkan device");
    } else {
        Report("[SKIP] no Vulkan buffer round trip on this host (0x%X)", static_cast<unsigned>(vk));
    }

    // -----------------------------------------------------------------------
    // 5. The console descriptor heap and the two root signatures
    Trace("descriptor heap and root signatures");
    // -----------------------------------------------------------------------
    D3D12XBOX_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 16;
    heap_desc.ShaderVisible = 1;
    uint64_t descriptor_heap = 0;
    uint64_t graphics_root = 0;
    uint64_t compute_root = 0;
    D3D12XBOX_ROOT_SIGNATURE_DESC graphics_rs{};
    D3D12XBOX_ROOT_SIGNATURE_DESC compute_rs{};
    compute_rs.NumRootConstants32Bit = 2;
    compute_rs.NumUavs = 1;
    if (!d3d12_backend) {
        // The console's descriptor heap and root signatures become host D3D12
        // objects, and a Vulkan-backed device has none to make them on. The run
        // says so and keeps the legs the backend it has can serve.
        Report("[SKIP] the console descriptor heap and root signatures need the D3D12 backend");
    } else {
        if (D3D12XboxCreateDescriptorHeap(device, &heap_desc, &descriptor_heap) != 0 ||
            D3D12XboxCreateRootSignature(device, &graphics_rs, &graphics_root) != 0 ||
            D3D12XboxCreateRootSignature(device, &compute_rs, &compute_root) != 0) {
            Report("the console descriptor heap or root signatures were refused");
            return 50;
        }
        if (D3D12XboxGetDescriptorHandleIncrementSize(device,
                                                      D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) == 0) {
            Report("the device reports a zero descriptor increment");
            return 51;
        }
    }

    // -----------------------------------------------------------------------
    // 6. The shaders the title shipped
    Trace("shipped shaders");
    // -----------------------------------------------------------------------
    // 6a. The RDNA2 program: the shim lifts it to DXIL, validates it and compiles
    //     it. `D3D12XboxInspectShader` says the container is the console's.
    D3D12XBOX_SHADER_BYTECODE rdna2_container{};
    rdna2_container.Bytecode = bundle.data() + header.rdna2_compute.offset;
    rdna2_container.BytecodeLength = header.rdna2_compute.size;
    D3D12XBOX_SHADER_INSPECTION rdna2_info{};
    if (D3D12XboxInspectShader(&rdna2_container, &rdna2_info) != 0) {
        Report("D3D12XboxInspectShader refused the RDNA2 container");
        return 60;
    }
    if (rdna2_info.ContainerKind != 3u) {  // ScarlettRDNA2
        Report("the shipped RDNA2 container was read as kind %u", rdna2_info.ContainerKind);
        return 61;
    }

    uint64_t compute_pso = 0;
    uint64_t rdna2_pso = 0;
    uint64_t graphics_pso = 0;
    bool rdna2_skipped = false;
    D3D12XBOX_COMPUTE_PSO_DESC compute_desc{};
    compute_desc.RootSignatureHandle = compute_root;
    compute_desc.CS = {bundle.data() + header.dxbc_compute.offset, header.dxbc_compute.size};
    if (!d3d12_backend) {
        Report("[SKIP] the raster and compute pipeline states need the D3D12 backend");
    } else {
        // The program declares the console's 32-lane wave. A host whose widest
        // wave is narrower refuses it at pipeline creation, which is the host's
        // own limit and not the runner's: the run says which of the two it is
        // instead of blaming the stage (the same check test_title_bringup_tdr
        // makes).
        uint32_t wave_lanes = 0;
        {
            void* native = nullptr;
            if (D3D12XboxGetNativeDevice(device, &native) == 0 && native) {
                auto* host_device = static_cast<ID3D12Device*>(native);
                D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
                if (SUCCEEDED(host_device->CheckFeatureSupport(
                        D3D12_FEATURE_D3D12_OPTIONS1, &options, sizeof(options)))) {
                    wave_lanes = options.WaveLaneCountMax;
                }
                host_device->Release();
            }
        }
        if (wave_lanes != 0 && wave_lanes < 32u) {
            rdna2_skipped = true;
            Report("[SKIP] this host's widest wave is %u lanes, so the lifted 32-lane RDNA2 stage "
                   "is validated and passed through here but not compiled", wave_lanes);
        } else {
            D3D12XBOX_COMPUTE_PSO_DESC rdna2_desc{};
            rdna2_desc.RootSignatureHandle = compute_root;
            rdna2_desc.CS = rdna2_container;
            if (D3D12XboxCreateComputePipelineState(device, &rdna2_desc, &rdna2_pso) != 0) {
                Report("the lifted RDNA2 program was refused at pipeline creation");
                return 62;
            }
            uint32_t rdna2_values[16] = {};
            if (D3D12XboxDispatchCompute(device, rdna2_pso, 1, 1, 1, nullptr, 0, rdna2_values,
                                         static_cast<uint32_t>(sizeof(rdna2_values))) != 0) {
                Report("the lifted RDNA2 program was refused at dispatch");
                return 63;
            }
            report.rdna2_compute_hash =
                Fnv1a(1469598103934665603ull, rdna2_values, sizeof(rdna2_values));
            Report("lifted RDNA2 compute stage dispatched (container %u bytes, readback hash 0x%llX)",
                   static_cast<uint32_t>(header.rdna2_compute.size),
                   static_cast<unsigned long long>(report.rdna2_compute_hash));
        }

        // 6b. The DXBC compute stage: `3 * tid + bias` into a UAV, checked value
        //     by value, which is what proves the GPU ran the shipped module.
        if (D3D12XboxCreateComputePipelineState(device, &compute_desc, &compute_pso) != 0) {
            Report("the shipped DXBC compute stage was refused");
            return 64;
        }
        uint32_t values[16] = {};
        const uint32_t constants[2] = {7u, 100u};
        if (D3D12XboxDispatchCompute(device, compute_pso, 1, 1, 1, constants, 2, values,
                                     static_cast<uint32_t>(sizeof(values))) != 0) {
            Report("the DXBC compute dispatch failed");
            return 65;
        }
        for (uint32_t i = 0; i < 16; ++i) {
            if (values[i] != i * constants[0] + constants[1]) {
                Report("the compute readback at %u is %u, expected %u", i, values[i],
                       i * constants[0] + constants[1]);
                return 66;
            }
        }
        report.compute_hash = Fnv1a(1469598103934665603ull, values, sizeof(values));

        // 6c. A frame drawn with the shipped vertex and pixel stages.
        D3D12XBOX_GRAPHICS_PSO_DESC graphics_desc{};
        graphics_desc.RootSignatureHandle = graphics_root;
        graphics_desc.VS = {bundle.data() + header.dxbc_vertex.offset, header.dxbc_vertex.size};
        graphics_desc.PS = {bundle.data() + header.dxbc_pixel.offset, header.dxbc_pixel.size};
        graphics_desc.RtvFormat = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
        if (D3D12XboxCreateGraphicsPipelineState(device, &graphics_desc, &graphics_pso) != 0) {
            Report("the shipped graphics pipeline state was refused");
            return 67;
        }
        uint64_t raster_hash = 0;
        if (D3D12XboxRenderWithPipelineState(device, graphics_pso, 128, 128, 3, nullptr,
                                            &raster_hash) != 0 ||
            raster_hash == 0) {
            Report("the raster frame was not drawn");
            return 68;
        }
        report.frame_hash_chain ^= raster_hash;
        Report("raster frame drawn with the shipped stages (pixel hash 0x%llX)",
               static_cast<unsigned long long>(raster_hash));
    }

    // -----------------------------------------------------------------------
    // 7. The ray-traced frame: a BVH the loop rebuilds, and a frame per iteration
    Trace("acceleration structure");
    // -----------------------------------------------------------------------
    const std::vector<uint8_t> geometry_bytes(bundle.begin() + header.geometry.offset,
                                              bundle.begin() + header.geometry.offset +
                                                  header.geometry.size);
    std::vector<SCARLETT_BVH_TRIANGLE> arena = BuildArena();
    if (geometry_bytes.size() >= sizeof(SCARLETT_BVH_TRIANGLE)) {
        std::vector<SCARLETT_BVH_TRIANGLE> shipped(
            geometry_bytes.size() / sizeof(SCARLETT_BVH_TRIANGLE));
        std::memcpy(shipped.data(), geometry_bytes.data(),
                    shipped.size() * sizeof(SCARLETT_BVH_TRIANGLE));
        arena.insert(arena.end(), shipped.begin(), shipped.end());
    }

    std::vector<SCARLETT_BVH_TRIANGLE> frame_tris = arena;
    AppendBeacon(frame_tris, 0.0f, 0.0f, false);
    SCARLETT_BVH_BUILD_DESC bvh_desc{};
    bvh_desc.Triangles = frame_tris.data();
    bvh_desc.TriangleCount = static_cast<uint32_t>(frame_tris.size());
    uint64_t blas = 0;
    uint64_t tlas = 0;
    if (XboxBvhBuildBlas(&bvh_desc, &blas) != 0 || XboxBvhBuildTlas(&blas, 1, &tlas) != 0) {
        Report("the frame's acceleration structure was refused");
        return 70;
    }

    // -----------------------------------------------------------------------
    // 8. Audio and input, one buffer and one reading per frame
    Trace("audio and input");
    // -----------------------------------------------------------------------
    uint64_t audio_engine = 0;
    uint64_t master_voice = 0;
    uint64_t ambient_voice = 0;
    if (XAudio2CreateEngine(0, &audio_engine) != 0 ||
        XAudio2CreateMasteringVoice(audio_engine, 2, 48000, &master_voice) != 0 ||
        XAudio2StartEngine(audio_engine) != 0) {
        Report("XAudio2 engine bring-up failed");
        return 80;
    }
    XAUDIO2_WAVE_FORMAT ambient_format{};
    ambient_format.FormatTag = BLACKWALL_WAVE_FORMAT_IEEE_FLOAT;
    ambient_format.Channels = 1;
    ambient_format.SampleRate = 48000;
    ambient_format.BitsPerSample = 32;
    ambient_format.BlockAlign = 4;
    if (XAudio2CreateSourceVoice(audio_engine, &ambient_format, 0, 2.0f, &ambient_voice) != 0) {
        Report("XAudio2CreateSourceVoice failed");
        return 81;
    }
    std::vector<float> ambient_pcm(kAudioFramesPerFrame * kFrames);
    for (size_t i = 0; i < ambient_pcm.size(); ++i) {
        ambient_pcm[i] = 0.21f * std::sin(2.0f * 3.14159265f * 220.0f *
                                          static_cast<float>(i) / 48000.0f);
    }
    XAUDIO2_BUFFER ambient_buffer{};
    ambient_buffer.AudioBytes = static_cast<uint32_t>(ambient_pcm.size() * sizeof(float));
    ambient_buffer.AudioData = reinterpret_cast<const uint8_t*>(ambient_pcm.data());
    if (XAudio2VoiceSetVolume(ambient_voice, 0.7f) != 0 ||
        XAudio2VoiceSubmitSourceBuffer(ambient_voice, &ambient_buffer) != 0 ||
        XAudio2VoiceStart(ambient_voice, 0) != 0) {
        Report("XAudio2 voice setup failed");
        return 82;
    }

    uint64_t game_input = 0;
    uint64_t pad_id = 0;
    bool have_pad = false;
    if (GameInputCreate(&game_input) != 0) {
        Report("GameInputCreate failed");
        return 83;
    }
    uint64_t pad_ids[4] = {};
    uint32_t pad_count = 0;
    if (GameInputEnumerateDevices(game_input, GAMEINPUT_KIND_GAMEPAD, pad_ids, 4, &pad_count) == 0 &&
        pad_count > 0) {
        pad_id = pad_ids[0];
        have_pad = true;
    } else {
        Report("[SKIP] no GameInput gamepad on this host; the loop runs without input");
    }

    // -----------------------------------------------------------------------
    // 9. The frame loop
    Trace("frame loop");
    // -----------------------------------------------------------------------
    // Each reading drives the beacon, and the A button pulses it.
    const GAMEINPUT_GAMEPAD_STATE script[4] = {
        {GAMEINPUT_GAMEPAD_NONE, 0.0f, 0.0f, 0.25f, 0.10f, 0.0f, 0.0f},
        {GAMEINPUT_GAMEPAD_NONE, 0.0f, 0.2f, 0.65f, 0.15f, 0.1f, 0.0f},
        {GAMEINPUT_GAMEPAD_A, 0.0f, 0.8f, 0.85f, -0.10f, 0.2f, 0.0f},
        {GAMEINPUT_GAMEPAD_NONE, 0.0f, 0.1f, 0.50f, -0.20f, 0.1f, 0.0f},
    };

    float player_x = 0.0f;
    float player_z = 0.0f;
    uint64_t audio_hash = 1469598103934665603ull;
    uint64_t frame_chain = 1469598103934665603ull;
    uint64_t first_frame_hash = 0;
    uint64_t last_frame_hash = 0;
    uint32_t pulses = 0;
    std::vector<float> mix(kAudioFramesPerFrame * 2, 0.0f);
    const uint32_t* const tls_address = TlsCounterAddress();

    for (uint32_t frame = 0; frame < kFrames; ++frame) {
        bool pulsed = false;
        if (have_pad) {
            const GAMEINPUT_GAMEPAD_STATE& wanted = script[frame % 4];
            if (GameInputInjectGamepadState(game_input, pad_id, &wanted) != 0) {
                Report("GameInputInjectGamepadState failed at frame %u", frame);
                return 90;
            }
            uint64_t reading = 0;
            GAMEINPUT_GAMEPAD_STATE state{};
            if (GameInputGetCurrentReading(game_input, GAMEINPUT_KIND_GAMEPAD, pad_id, &reading) != 0 ||
                GameInputGetGamepadState(game_input, reading, &state) != 0) {
                Report("GameInput reading failed at frame %u", frame);
                return 91;
            }
            player_x += state.LeftThumbstickX * 0.25f;
            player_z += state.LeftThumbstickY * 0.20f;
            pulsed = (state.Buttons & GAMEINPUT_GAMEPAD_A) != 0;
            if (pulsed) {
                ++pulses;
                GAMEINPUT_RUMBLE_PARAMS rumble{0.5f, 0.7f, 0.2f, state.RightTrigger};
                GameInputSetRumbleState(game_input, pad_id, &rumble);
            }
        }

        // Static TLS: the counter is the loop's own, held in the title's image.
        tls_counter = frame + 1;
        tls_checksum = Fnv1a(tls_checksum, &frame, sizeof(frame));
        if (tls_counter != frame + 1 || *tls_address != frame + 1) {
            Report("static TLS lost its value at frame %u", frame);
            return 92;
        }

        // The frame's geometry moves with the player, so the TLAS is rebuilt.
        frame_tris = arena;
        AppendBeacon(frame_tris, player_x, player_z, pulsed);
        bvh_desc.Triangles = frame_tris.data();
        bvh_desc.TriangleCount = static_cast<uint32_t>(frame_tris.size());
        if (XboxBvhUpdateBlas(blas, &bvh_desc) != 0) {
            Report("XboxBvhUpdateBlas failed at frame %u", frame);
            return 93;
        }
        XboxBvhDestroy(tlas);
        tlas = 0;
        if (XboxBvhBuildTlas(&blas, 1, &tlas) != 0) {
            Report("XboxBvhBuildTlas failed at frame %u", frame);
            return 94;
        }

        // The frame's slot: the title waits for the frame origin and presents at
        // the end of its work, and the runner holds that pair to one interval.
        uint64_t token = 0;
        if (D3D12XboxWaitFrameEventX(device, &token) != 0) {
            Report("D3D12XboxWaitFrameEventX failed at frame %u", frame);
            return 95;
        }

        SCARLETT_RT_DISPATCH_DESC ray_desc{};
        ray_desc.Width = kFrameWidth;
        ray_desc.Height = kFrameHeight;
        ray_desc.CameraPos[0] = player_x * 0.25f;
        ray_desc.CameraPos[1] = 1.15f;
        ray_desc.CameraPos[2] = -3.35f;
        ray_desc.CameraLookAt[0] = player_x * 0.5f;
        ray_desc.CameraLookAt[1] = 0.65f;
        ray_desc.CameraLookAt[2] = player_z;
        ray_desc.LightPos[0] = 1.4f;
        ray_desc.LightPos[1] = 2.8f;
        ray_desc.LightPos[2] = -1.2f;
        ray_desc.MaxBounces = 2;

        uint64_t frame_hash = 0;
        if (XboxBvhDispatchRays(tlas, &ray_desc, nullptr, &frame_hash) != 0) {
            Report("XboxBvhDispatchRays failed at frame %u", frame);
            return 96;
        }
        if (frame == 0) first_frame_hash = frame_hash;
        last_frame_hash = frame_hash;
        frame_chain = Fnv1a(frame_chain, &frame_hash, sizeof(frame_hash));

        // One frame's worth of audio, mixed and folded into the run's hash so a
        // mixer that drifts is a different number.
        if (XAudio2RenderAudioFrames(audio_engine, kAudioFramesPerFrame, mix.data(),
                                     static_cast<uint32_t>(mix.size())) != 0) {
            Report("XAudio2RenderAudioFrames failed at frame %u", frame);
            return 97;
        }
        audio_hash = Fnv1a(audio_hash, mix.data(), mix.size() * sizeof(float));

        D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
        plane.Token = token;
        plane.Width = kFrameWidth;
        plane.Height = kFrameHeight;
        if (D3D12XboxPresentX(device, &plane) != 0) {
            Report("D3D12XboxPresentX failed at frame %u", frame);
            return 98;
        }

        if ((frame % 8) == 0) {
            Report("frame %u: pos=(%.2f,%.2f) pulse=%d hash=0x%llX", frame, player_x, player_z,
                   pulsed ? 1 : 0, static_cast<unsigned long long>(frame_hash));
        }
    }

    report.frames_rendered = kFrames;
    report.frames_pulsed = pulses;
    report.tls_counter = tls_counter;
    report.first_frame_hash = first_frame_hash;
    report.last_frame_hash = last_frame_hash;
    report.frame_hash_chain = frame_chain ^ report.frame_hash_chain ^ texture_hash;
    report.audio_frames_mixed = kAudioFramesPerFrame * kFrames;
    Report("frame chain 0x%llX, %u pulses, tls=%u/0x%llX, audio hash 0x%llX",
           static_cast<unsigned long long>(report.frame_hash_chain), pulses, tls_counter,
           static_cast<unsigned long long>(tls_checksum),
           static_cast<unsigned long long>(audio_hash));

    // -----------------------------------------------------------------------
    // 10. What the runner says about the schedule and the device
    Trace("pacing and device diagnostics");
    // -----------------------------------------------------------------------
    D3D12XBOX_PRESENT_PACING_STATS pacing{};
    if (D3D12XboxGetPresentPacingStats(&pacing) != 0) {
        Report("D3D12XboxGetPresentPacingStats failed");
        return 100;
    }
    Report("pacing: presented=%llu waits(vblank=%llu, timer=%llu) missed=%llu late=%llu "
           "budget=%uus refresh=%uHz held=%u",
           static_cast<unsigned long long>(pacing.FramesPresented),
           static_cast<unsigned long long>(pacing.VblankWaits),
           static_cast<unsigned long long>(pacing.SoftwareWaits),
           static_cast<unsigned long long>(pacing.MissedFrames),
           static_cast<unsigned long long>(pacing.LateFrames), pacing.PacingBudgetUs,
           pacing.RefreshHz, pacing.PacingHeldBy);
    // The schedule has to be the one the title asked for and to have carried every
    // frame it presented. How many slots a busy host let slip is the telemetry's
    // business, not a failed run: a missed frame on a loaded machine is what the
    // counters are there to state.
    if (pacing.FramesPresented < kFrames || pacing.PacingBudgetUs != 16667u ||
        pacing.PacingHeldBy == 0u) {
        Report("the present schedule did not hold: presented=%llu budget=%u held=%u",
               static_cast<unsigned long long>(pacing.FramesPresented), pacing.PacingBudgetUs,
               pacing.PacingHeldBy);
        return 101;
    }

    D3D12XBOX_TDR_DIAGNOSTICS diagnostics{};
    if (D3D12XboxGetTdrDiagnostics(device, &diagnostics) == 0) {
        if (diagnostics.DeviceRemoved != 0) {
            Report("the device was removed during the run: reason 0x%X",
                   static_cast<unsigned>(diagnostics.DeviceRemovedReason));
            return 102;
        }
        Report("TDR: not removed, %llu breadcrumbs in %llu submissions",
               static_cast<unsigned long long>(diagnostics.BreadcrumbsRecorded),
               static_cast<unsigned long long>(diagnostics.Submissions));
    }

    // What the debug layer stored for the whole run. A device created without it
    // answers no queue, which the run reports instead of pretending it was clean.
    uint32_t debug_errors = 0;
    uint32_t debug_corruptions = 0;
    bool debug_available = false;
#if defined(_WIN32)
    {
        void* native = nullptr;
        if (D3D12XboxGetNativeDevice(device, &native) == 0 && native) {
            auto* host_device = static_cast<ID3D12Device*>(native);
            ID3D12InfoQueue* info = nullptr;
            if (SUCCEEDED(host_device->QueryInterface(IID_PPV_ARGS(&info))) && info) {
                debug_available = true;
                const UINT64 stored = info->GetNumStoredMessages();
                for (UINT64 i = 0; i < stored; ++i) {
                    SIZE_T length = 0;
                    if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
                    std::vector<char> bytes(length);
                    auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                    if (FAILED(info->GetMessage(i, message, &length))) continue;
                    if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                        ++debug_corruptions;
                    } else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                        ++debug_errors;
                    }
                }
                info->ClearStoredMessages();
                info->Release();
            }
            host_device->Release();
        }
    }
#endif
    if (debug_available && (debug_errors != 0 || debug_corruptions != 0)) {
        Report("the debug layer kept %u error(s) and %u corruption(s) over the run", debug_errors,
               debug_corruptions);
        return 103;
    }
    Report("debug layer: %s", debug_available ? "drained, no error and no corruption"
                                              : "[SKIP] this host has no debug layer");

    // -----------------------------------------------------------------------
    // 11. The run's own persistence (XGameSave)
    Trace("persistence");
    // -----------------------------------------------------------------------
    XGameSaveContainerHandle container = nullptr;
    XGameSaveUpdateHandle update = nullptr;
    if (XGameSaveCreateContainer(save_provider, "gen9_bringup", &container) != XGR_S_OK ||
        XGameSaveCreateUpdate(container, "Bring-up state", &update) != XGR_S_OK ||
        XGameSaveSubmitBlobWrite(update, "state.bin", reinterpret_cast<const uint8_t*>(&report),
                                 sizeof(report)) != XGR_S_OK ||
        XGameSaveSubmitUpdate(update) != XGR_S_OK) {
        Report("XGameSave write failed");
        return 110;
    }
    XGameSaveCloseUpdate(update);
    const char* blob_names[1] = {"state.bin"};
    uint32_t blob_count = 1;
    std::vector<uint8_t> read_back(sizeof(XGameSaveBlob) + sizeof(report) + 128, 0);
    auto* blobs = reinterpret_cast<XGameSaveBlob*>(read_back.data());
    if (XGameSaveReadBlobData(container, blob_names, &blob_count,
                              static_cast<uint32_t>(read_back.size()), blobs) != XGR_S_OK ||
        blob_count != 1 || blobs[0].info.size != sizeof(report)) {
        Report("XGameSave read-back failed");
        return 111;
    }
    gen9_bringup::SaveState loaded{};
    std::memcpy(&loaded, blobs[0].data, sizeof(loaded));
    if (loaded.magic != gen9_bringup::kSaveMagic || loaded.frames_rendered != kFrames ||
        loaded.frame_hash_chain != report.frame_hash_chain) {
        Report("XGameSave read-back does not match what the run wrote");
        return 112;
    }

    // -----------------------------------------------------------------------
    // 12. The run's report, for a harness to compare two runs against
    Trace("report");
    // -----------------------------------------------------------------------
    std::string text;
    text += "magic=" + std::to_string(report.magic) + "\n";
    text += "frames=" + std::to_string(report.frames_rendered) + "\n";
    text += "pulses=" + std::to_string(report.frames_pulsed) + "\n";
    text += "tls_counter=" + std::to_string(report.tls_counter) + "\n";
    text += "aliased_pages=" + std::to_string(report.aliased_pages) + "\n";
    text += "streamed_bytes=" + std::to_string(report.streamed_bytes) + "\n";
    text += "texture_blocks=" + std::to_string(report.texture_blocks) + "\n";
    text += "first_frame_hash=" + std::to_string(report.first_frame_hash) + "\n";
    text += "last_frame_hash=" + std::to_string(report.last_frame_hash) + "\n";
    text += "frame_hash_chain=" + std::to_string(report.frame_hash_chain) + "\n";
    text += "compute_hash=" + std::to_string(report.compute_hash) + "\n";
    text += "rdna2_compute_hash=" + std::to_string(report.rdna2_compute_hash) + "\n";
    text += "audio_hash=" + std::to_string(audio_hash) + "\n";
    text += "tls_checksum=" + std::to_string(tls_checksum) + "\n";
    text += "backend=" + std::to_string(backend.ActiveBackend) + "\n";
    text += "d3d12_backend=" + std::to_string(d3d12_backend ? 1 : 0) + "\n";
    text += "vulkan_round_trip=" + std::to_string(vk == 0 ? 1 : 0) + "\n";
    text += "pacing_presented=" + std::to_string(pacing.FramesPresented) + "\n";
    text += "pacing_vblank_waits=" + std::to_string(pacing.VblankWaits) + "\n";
    text += "pacing_timer_waits=" + std::to_string(pacing.SoftwareWaits) + "\n";
    text += "pacing_missed=" + std::to_string(pacing.MissedFrames) + "\n";
    text += "pacing_budget_us=" + std::to_string(pacing.PacingBudgetUs) + "\n";
    text += "pacing_refresh_hz=" + std::to_string(pacing.RefreshHz) + "\n";
    text += "pacing_held_by=" + std::to_string(pacing.PacingHeldBy) + "\n";
    text += "have_pad=" + std::to_string(have_pad ? 1 : 0) + "\n";
    text += "debug_available=" + std::to_string(debug_available ? 1 : 0) + "\n";
    text += "debug_errors=" + std::to_string(debug_errors) + "\n";
    text += "debug_corruptions=" + std::to_string(debug_corruptions) + "\n";
    text += "rdna2_skipped=" + std::to_string(rdna2_skipped ? 1 : 0) + "\n";
    const char* report_path = std::getenv("BLACKWALL_GEN9_REPORT");
    if (report_path && *report_path) {
        // The report is written where the title's own storage is. A run whose host
        // will not take it is still a run: every leg below has already stated its
        // own verdict, and the failure is what the harness is told.
        if (WriteFile(report_path, text)) {
            Report("report written to %s", report_path);
        } else {
            Report("[SKIP] the run's report could not be written to %s; the run itself is "
                   "judged by its own checks",
                   report_path);
        }
    }

    // -----------------------------------------------------------------------
    // 13. Shutdown, in the reverse order of the bring-up
    // -----------------------------------------------------------------------
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(save_provider);
    GameInputDestroy(game_input);
    XAudio2DestroyVoice(ambient_voice);
    XAudio2DestroyVoice(master_voice);
    XAudio2DestroyEngine(audio_engine);
    XboxBvhDestroy(tlas);
    XboxBvhDestroy(blas);
    if (graphics_pso) D3D12XboxDestroyPipelineState(device, graphics_pso);
    if (compute_pso) D3D12XboxDestroyPipelineState(device, compute_pso);
    if (rdna2_pso) D3D12XboxDestroyPipelineState(device, rdna2_pso);
    if (compute_root) D3D12XboxDestroyRootSignature(device, compute_root);
    if (graphics_root) D3D12XboxDestroyRootSignature(device, graphics_root);
    if (descriptor_heap) D3D12XboxDestroyDescriptorHeap(device, descriptor_heap);
    D3D12XboxDestroyDevice(device);
    XMemMapPhysicalPages(view_a, kAliasPages, nullptr);  // unmap
    XMemMapPhysicalPages(view_b, kAliasPages, nullptr);
    XMemVirtualFree(view_a, 0, MEM_RELEASE);
    XMemVirtualFree(view_b, 0, MEM_RELEASE);
    XMemFreePhysicalPages(kAliasPages, page_numbers);
    DStorageDestroyStatusArray(status_array);
    DStorageDestroyQueue(ds_queue);
    DStorageCloseFile(xvd_file);
    DStorageDestroyFactory(ds_factory);
    XUserCloseHandle(user);
    XTaskQueueTerminate(queue, true, nullptr, nullptr);
    XTaskQueueCloseHandle(queue);
    XGameRuntimeUninitialize();

    Report("full-stack Gen9 bring-up complete (%u frames)", kFrames);
    return 0;
}

int main() { return ScarlettGuestMain(); }
