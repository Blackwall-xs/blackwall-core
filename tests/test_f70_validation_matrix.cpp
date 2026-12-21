// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F70 (issue #216), part two: the D3D12 Debug Layer / GBV / DRED validation
// matrix.
//
// The torture kernel runs once per validation mode, every mode with a device
// of its own, and every run drains the device's ID3D12InfoQueue when it
// ends. An error-severity message - a barrier hazard, an out-of-bounds
// descriptor access, a misused interface - is a failed mode and a failed
// test, not a warning scrolled past:
//
//   mode 0  plain. No debug layer, the baseline the other modes are judged
//           against. It runs first, because EnableDebugLayer is
//           process-global and only reaches devices created after it.
//   mode 1  D3D12 debug layer on.
//   mode 2  debug layer plus GPU-Based Validation, asked through
//           ID3D12Debug1 before the mode's device exists, so the driver
//           shadows every descriptor access the workload makes.
//   mode 3  debug layer plus the DRED settings armed (forced-on
//           auto-breadcrumbs and page-fault reporting), the configuration a
//           device-removal post-mortem needs to have something to read.
//
// The matrix also drives the runner's own class-B GBV switch: with
// BLACKWALL_GBV=1 set, D3D12XboxCreateDevice asks the debug interface for
// GPU-Based Validation before it creates the device, and a run proves the
// switch is on by creating and using the device it returns.
//
// A host without the debug layer (no Graphics Tools installed) runs mode 0
// and the shim arm, then reports the skip through the CTest skip contract
// (`tests/skip_report.h`, exit 77): the matrix cannot mean anything where the
// layer is missing, and CTest lists the test as Skipped, not Passed. A host
// with no D3D12 adapter at all reports the same skip.

#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "f70_torture_kernel.h"

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "skip_report.h"

#if defined(_WIN32)

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

namespace {

using f70::F70TortureConfig;
using f70::F70TortureFailure;
using f70::F70TortureResult;

// The per-mode workload. Small on purpose: mode 2 runs every descriptor
// access twice through GBV, which is the slow mode, and the matrix is meant
// to be cheap enough to run on every CTest pass where the layer exists.
F70TortureConfig MatrixConfig() {
    F70TortureConfig config;
    config.pso_creates = 16;
    config.resource_rounds = 4;
    config.heap_rounds = 2;
    config.lists = 4;
    config.barrier_steps = 8;
    config.aliasing = true;
    return config;
}

// A fresh device per mode, WARP when asked and the first hardware adapter
// otherwise. The debug layer, GBV and DRED are armed by the caller before
// this runs, because they are asked at device-creation time.
bool CreateMatrixDevice(bool prefer_warp, ID3D12Device** out_device,
                        std::string* out_description) {
    *out_device = nullptr;
    IDXGIFactory4* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
        std::fprintf(stderr, "[test_f70_validation_matrix] CreateDXGIFactory1 failed\n");
        return false;
    }
    IDXGIAdapter1* adapter = nullptr;
    if (prefer_warp) {
        factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    } else {
        for (UINT i = 0; adapter == nullptr; ++i) {
            IDXGIAdapter1* candidate = nullptr;
            if (FAILED(factory->EnumAdapters1(i, &candidate))) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
                (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u) {
                adapter = candidate;
            } else {
                candidate->Release();
            }
        }
    }
    if (adapter == nullptr) {
        factory->Release();
        return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(adapter->GetDesc1(&desc)) && out_description != nullptr) {
        for (UINT i = 0; i < 128 && desc.Description[i] != L'\0'; ++i) {
            out_description->push_back(static_cast<char>(desc.Description[i]));
        }
    }
    const HRESULT created = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0,
                                              IID_PPV_ARGS(out_device));
    adapter->Release();
    factory->Release();
    return SUCCEEDED(created) && *out_device != nullptr;
}

// One mode: device, workload, drain. True when the mode passed, false when
// it failed; a mode the host cannot run at all is handled by the caller.
bool RunMatrixMode(const char* name, ID3D12Device* device,
                   const F70TortureConfig& config, bool info_queue_expected) {
    F70TortureResult result;
    F70TortureFailure failure;
    if (!f70::RunF70TortureKernel(device, config, &result, &failure)) {
        std::cerr << "[test_f70_validation_matrix] FAILED (" << name
                  << "): " << failure.message << "\n";
        return false;
    }
    std::cout << "[f70:" << name << "] pso_creates=" << result.pso_creates
              << " resources=" << result.resources_created
              << " heaps=" << result.heaps_created
              << " lists=" << result.lists_submitted
              << " barriers=" << result.barriers_recorded
              << " dispatches=" << result.dispatches << "\n";
    std::vector<std::string> errors = f70::DrainF70InfoQueueErrors(device);
    if (!errors.empty()) {
        std::cerr << "[test_f70_validation_matrix] FAILED (" << name
                  << "): the info queue holds " << errors.size()
                  << " error(s):\n";
        for (const std::string& e : errors) {
            std::cerr << "  " << e << "\n";
        }
        return false;
    }
    if (!info_queue_expected) {
        std::cout << "[f70:" << name
                  << "] no debug layer: the info queue was not read\n";
    }
    return true;
}

}  // namespace

int main() {
    // The workload's config is the same for every mode.
    const F70TortureConfig config = MatrixConfig();
    std::string description;
    int failures = 0;

    // Mode 0: plain, before the debug layer is enabled, because the layer is
    // process-global and only reaches devices created after it is asked for.
    using blackwall::test::ReportSkip;
    ID3D12Device* device = nullptr;
    if (!CreateMatrixDevice(false, &device, &description) &&
        !CreateMatrixDevice(true, &device, &description)) {
        // No adapter at all: the matrix cannot run on this host.
        return ReportSkip("test_f70_validation_matrix",
                          "no D3D12 adapter (hardware or WARP) available");
    }
    std::cout << "[adapter] \"" << description << "\"\n";
    if (!RunMatrixMode("mode0-plain", device, config, false)) ++failures;
    device->Release();
    device = nullptr;

    // The debug layer, asked once. The three modes after this one need it;
    // a host without it runs mode 0 and the shim arm and prints why the
    // rest is skipped.
    bool debug_available = false;
    {
        ID3D12Debug* debug = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) &&
            debug != nullptr) {
            debug->EnableDebugLayer();
            debug->Release();
            debug_available = true;
        }
    }
    // The skip itself is reported once at the end, after the shim arm, so a
    // failure in the part that did run is never masked by the skip.

    if (debug_available) {
        // Mode 1: the debug layer on.
        if (!CreateMatrixDevice(false, &device, &description) &&
            !CreateMatrixDevice(true, &device, &description)) {
            std::cerr << "[test_f70_validation_matrix] FAILED (mode1): the "
                         "device failed to create\n";
            ++failures;
        } else if (!RunMatrixMode("mode1-debug", device, config, true)) {
            ++failures;
        }
        if (device != nullptr) device->Release();
        device = nullptr;

        // Mode 2: GPU-Based Validation, asked before the device exists.
        {
            ID3D12Debug1* debug1 = nullptr;
            if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug1))) ||
                debug1 == nullptr) {
                std::cerr << "[test_f70_validation_matrix] FAILED (mode2): "
                             "ID3D12Debug1 refused\n";
                ++failures;
            } else {
                debug1->SetEnableGPUBasedValidation(TRUE);
                debug1->Release();
            }
        }
        if (!CreateMatrixDevice(false, &device, &description) &&
            !CreateMatrixDevice(true, &device, &description)) {
            std::cerr << "[test_f70_validation_matrix] FAILED (mode2): the "
                         "device failed to create\n";
            ++failures;
        } else if (!RunMatrixMode("mode2-gbv", device, config, true)) {
            ++failures;
        }
        if (device != nullptr) device->Release();
        device = nullptr;
        // GBV stays on for the devices created after it; mode 3 wants it
        // off, so the switch is put back.
        {
            ID3D12Debug1* debug1 = nullptr;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug1))) &&
                debug1 != nullptr) {
                debug1->SetEnableGPUBasedValidation(FALSE);
                debug1->Release();
            }
        }

        // Mode 3: the DRED settings armed.
        {
            ID3D12DeviceRemovedExtendedDataSettings* dred_settings = nullptr;
            if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred_settings))) ||
                dred_settings == nullptr) {
                std::cerr << "[test_f70_validation_matrix] FAILED (mode3): "
                             "the DRED settings interface refused\n";
                ++failures;
            } else {
                dred_settings->SetAutoBreadcrumbsEnablement(
                    D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred_settings->SetPageFaultEnablement(
                    D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred_settings->Release();
            }
        }
        if (!CreateMatrixDevice(false, &device, &description) &&
            !CreateMatrixDevice(true, &device, &description)) {
            std::cerr << "[test_f70_validation_matrix] FAILED (mode3): the "
                         "device failed to create\n";
            ++failures;
        } else if (!RunMatrixMode("mode3-dred", device, config, true)) {
            ++failures;
        }
        if (device != nullptr) device->Release();
        device = nullptr;
    }

    // The runner's own GBV switch: the shim arms GPU-Based Validation when
    // BLACKWALL_GBV=1 is set, off by default, and the arm proves the switch
    // is wired by creating the device it returns and using it.
    {
        _putenv_s("BLACKWALL_GBV", "1");
        // The shim runs as a title's device creation only in real-title
        // mode; the arm asks for exactly that, the way the pacing tests do.
        _putenv_s("BLACKWALL_REAL_TITLE", "1");
        D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
        params.Version = 1;
        params.PreferWarp = 1;
        void* shim_device = nullptr;
        const IID device_iid = __uuidof(ID3D12Device);
        const int32_t created = D3D12XboxCreateDevice(
            nullptr, &params, &device_iid, &shim_device);
        if (created < 0 || shim_device == nullptr) {
            std::cerr << "[test_f70_validation_matrix] FAILED (shim-gbv): "
                         "D3D12XboxCreateDevice returned " << created << "\n";
            ++failures;
        } else {
            auto* d3d_device = static_cast<ID3D12Device*>(shim_device);
            ID3D12CommandQueue* queue = nullptr;
            D3D12_COMMAND_QUEUE_DESC queue_desc{};
            ID3D12Fence* fence = nullptr;
            if (FAILED(d3d_device->CreateCommandQueue(
                    &queue_desc, IID_PPV_ARGS(&queue))) ||
                FAILED(d3d_device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                               IID_PPV_ARGS(&fence)))) {
                std::cerr << "[test_f70_validation_matrix] FAILED "
                             "(shim-gbv): the device is not usable\n";
                ++failures;
            }
            if (queue != nullptr) queue->Release();
            if (fence != nullptr) fence->Release();
            shim_device = nullptr;
        }
        _putenv_s("BLACKWALL_GBV", "0");
    }

    if (failures != 0) {
        std::cerr << "[test_f70_validation_matrix] FAILED: " << failures
                  << " mode(s) failed\n";
        return 1;
    }
    if (!debug_available) {
        return ReportSkip("test_f70_validation_matrix",
                          "the D3D12 debug layer is not installed: validation modes 1-3 "
                          "did not run");
    }
    std::cout << "test_f70_validation_matrix: OK\n";
    return 0;
}

#else

int main() {
    return blackwall::test::ReportSkip("test_f70_validation_matrix", "not a Windows host");
}

#endif
