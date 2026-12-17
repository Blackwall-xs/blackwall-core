// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/adapter_vendor.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <dxgi.h>
#include <dxgi1_6.h>

#include <atomic>

namespace blackwall::gpu {

const char* AdapterVendorClassName(AdapterVendorClass cls) noexcept {
    switch (cls) {
        case AdapterVendorClass::kAmd: return "amd";
        case AdapterVendorClass::kNvidia: return "nvidia";
        case AdapterVendorClass::kIntel: return "intel";
        case AdapterVendorClass::kOther: return "other";
        case AdapterVendorClass::kUnknown: break;
    }
    return "unknown";
}

AdapterVendorClass VendorClassFromId(uint32_t vendor_id) noexcept {
    switch (vendor_id) {
        case kAmdVendorId: return AdapterVendorClass::kAmd;
        case kNvidiaVendorId: return AdapterVendorClass::kNvidia;
        case kIntelVendorId: return AdapterVendorClass::kIntel;
        case 0: return AdapterVendorClass::kUnknown;
        default: return AdapterVendorClass::kOther;
    }
}

AdapterVendorClass ActiveAdapterVendorClass(bool prefer_warp) {
    // One cache per preferred adapter. The hardware probe and the WARP probe
    // answer two different adapters (an AMD host running WARP sees the Microsoft
    // Basic Render Driver on one and its Radeon on the other), and the DXIL
    // pass-through policy and the compiler guard reach this function from
    // different call orders, so a single shared slot would hand one probe's
    // answer to the other's question.
    static std::atomic<int> cached_hardware{-1};  // AdapterVendorClass as int; -1 unresolved
    static std::atomic<int> cached_warp{-1};
    std::atomic<int>& cached = prefer_warp ? cached_warp : cached_hardware;
    const int seen = cached.load(std::memory_order_acquire);
    if (seen >= 0) {
        return static_cast<AdapterVendorClass>(seen);
    }
    AdapterVendorClass resolved = AdapterVendorClass::kUnknown;
    IDXGIFactory4* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        IDXGIAdapter1* adapter = nullptr;
        if (prefer_warp) {
            factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
        } else {
            // The order the shim creates its device in: the high-performance
            // adapter DXGI ranks first when the factory can rank at all, the
            // enumeration order otherwise. A software adapter is never the
            // active one on a hardware run.
            IDXGIFactory6* factory6 = nullptr;
            if (SUCCEEDED(
                    factory->QueryInterface(IID_PPV_ARGS(&factory6))) &&
                factory6) {
                factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                     IID_PPV_ARGS(&adapter));
                factory6->Release();
            }
            if (!adapter) {
                factory->EnumAdapters1(0, &adapter);
            }
            if (adapter) {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
                    (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
                    adapter->Release();
                    adapter = nullptr;
                }
            }
        }
        if (adapter) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                resolved = VendorClassFromId(desc.VendorId);
            }
            adapter->Release();
        }
        factory->Release();
    }
    cached.store(static_cast<int>(resolved), std::memory_order_release);
    return resolved;
}

}  // namespace blackwall::gpu

#else  // !_WIN32

namespace blackwall::gpu {

const char* AdapterVendorClassName(AdapterVendorClass cls) noexcept {
    switch (cls) {
        case AdapterVendorClass::kAmd: return "amd";
        case AdapterVendorClass::kNvidia: return "nvidia";
        case AdapterVendorClass::kIntel: return "intel";
        case AdapterVendorClass::kOther: return "other";
        case AdapterVendorClass::kUnknown: break;
    }
    return "unknown";
}

AdapterVendorClass VendorClassFromId(uint32_t vendor_id) noexcept {
    switch (vendor_id) {
        case kAmdVendorId: return AdapterVendorClass::kAmd;
        case kNvidiaVendorId: return AdapterVendorClass::kNvidia;
        case kIntelVendorId: return AdapterVendorClass::kIntel;
        case 0: return AdapterVendorClass::kUnknown;
        default: return AdapterVendorClass::kOther;
    }
}

AdapterVendorClass ActiveAdapterVendorClass(bool /*prefer_warp*/) {
    // No DXGI off Windows: no adapter is known, and the policy resolves
    // unknown to the strict side.
    return AdapterVendorClass::kUnknown;
}

}  // namespace blackwall::gpu

#endif  // _WIN32
