// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F70 (issue #216), part one: the mini-AAA synthetic torture harness.
//
// A deterministic GPU workload - the kernel in `f70_torture_kernel.h` - runs
// the paths an AAA title's frame touches at a scale this test names:
// pipeline-state churn with eviction, buffer and texture allocation,
// descriptor-heap churn, long barrier chains, a placed-heap aliasing round
// and a flip-model present round. The point is to give the driver the shape
// of a real integration, so the miscompiles and TDRs an integration surfaces
// surface here, on a host this test names, with every step deterministic.
//
// Two passes:
//
//   * The smoke pass runs whenever the host answers a D3D12 device at all
//     (WARP included): the small config, every check on. It is the always-on
//     half, so a regression the kernel can catch is caught by every CTest
//     run and not only by a torture session.
//   * The torture pass runs when BLACKWALL_F70_TORTURE=1 is set: the full
//     config, thousands of PSOs, the aliasing round and the present round.
//     It is off by default (class B), because it exists to be heavy.
//
// A host with no adapter at all skips whole through the CTest skip contract
// (`tests/skip_report.h`, exit 77), so CTest lists the test as Skipped and
// not Passed. The debug layer, GBV and DRED are the validation matrix test's
// business (test_f70_validation_matrix), not this one's.

#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "f70_torture_kernel.h"
#include "skip_report.h"

#if defined(_WIN32)

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

namespace {

using f70::F70TortureConfig;
using f70::F70TortureFailure;
using f70::F70TortureResult;

// A hardware adapter when one answers, WARP otherwise: the same order the
// conformance runner uses, so the two logs name the same adapter first.
bool CreateTortureDevice(bool prefer_warp, ID3D12Device** out_device,
                         std::string* out_description) {
    *out_device = nullptr;
    IDXGIFactory4* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
        std::fprintf(stderr, "[test_f70_torture_harness] CreateDXGIFactory1 failed\n");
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

void PrintResult(const char* pass, const F70TortureResult& result) {
    std::cout << "[f70:" << pass << "] pso_creates=" << result.pso_creates
              << " psos_evicted=" << result.psos_evicted
              << " resources=" << result.resources_created
              << " descriptors=" << result.descriptors_written
              << " heaps=" << result.heaps_created
              << " lists=" << result.lists_submitted
              << " barriers=" << result.barriers_recorded
              << " dispatches=" << result.dispatches
              << " frames_presented=" << result.frames_presented << "\n";
}

}  // namespace

int main() {
    // The torture pass is the switch the whole stage is behind (class B):
    // off by default, a run that wants the heavy workload names it.
    const bool torture = [] {
        char value[2] = {0, 0};
        const DWORD read = GetEnvironmentVariableA("BLACKWALL_F70_TORTURE",
                                                   value, 2);
        return read == 1 && value[0] == '1';
    }();

    std::string description;
    ID3D12Device* device = nullptr;
    if (!CreateTortureDevice(false, &device, &description)) {
        if (!CreateTortureDevice(true, &device, &description)) {
            // No adapter at all: the harness cannot run on this host.
            return blackwall::test::ReportSkip(
                "test_f70_torture_harness",
                "no D3D12 adapter (hardware or WARP) available");
        }
    }
    std::cout << "[adapter] \"" << description << "\"\n";

    // The smoke pass: the small config, every check on.
    F70TortureConfig smoke;
    F70TortureResult result;
    F70TortureFailure failure;
    if (!f70::RunF70TortureKernel(device, smoke, &result, &failure)) {
        std::cerr << "[test_f70_torture_harness] FAILED (smoke): "
                  << failure.message << "\n";
        device->Release();
        return 1;
    }
    PrintResult("smoke", result);
    std::vector<std::string> errors = f70::DrainF70InfoQueueErrors(device);
    if (!errors.empty()) {
        std::cerr << "[test_f70_torture_harness] FAILED (smoke): the info "
                     "queue holds "
                  << errors.size() << " error(s):\n";
        for (const std::string& e : errors) {
            std::cerr << "  " << e << "\n";
        }
        device->Release();
        return 1;
    }

    // The torture pass: the full config behind the switch.
    if (torture) {
        F70TortureConfig full;
        full.pso_creates = 1024;
        full.resource_rounds = 64;
        full.heap_rounds = 32;
        full.lists = 16;
        full.barrier_steps = 64;
        full.aliasing = true;
        full.present = true;
        full.frames = 120;
        F70TortureResult full_result;
        F70TortureFailure full_failure;
        if (!f70::RunF70TortureKernel(device, full, &full_result,
                                      &full_failure)) {
            std::cerr << "[test_f70_torture_harness] FAILED (torture): "
                      << full_failure.message << "\n";
            device->Release();
            return 1;
        }
        PrintResult("torture", full_result);
        errors = f70::DrainF70InfoQueueErrors(device);
        if (!errors.empty()) {
            std::cerr << "[test_f70_torture_harness] FAILED (torture): the "
                         "info queue holds "
                      << errors.size() << " error(s):\n";
            for (const std::string& e : errors) {
                std::cerr << "  " << e << "\n";
            }
            device->Release();
            return 1;
        }
        if (!full_result.present_supported) {
            std::cerr << "[test_f70_torture_harness] FAILED (torture): the "
                         "present round could not make a window\n";
            device->Release();
            return 1;
        }
    } else {
        std::cout << "[f70] torture pass off (set BLACKWALL_F70_TORTURE=1)\n";
    }

    device->Release();
    std::cout << "test_f70_torture_harness: OK\n";
    return 0;
}

#else

int main() {
    return blackwall::test::ReportSkip("test_f70_torture_harness", "not a Windows host");
}

#endif
