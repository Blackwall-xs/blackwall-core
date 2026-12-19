// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/preflight_doctor.h"
#include "blackwall/gpu/d3d12_strings.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <psapi.h>
#include <mmsystem.h>
#include <versionhelpers.h>
#endif

namespace blackwall {

#if defined(_WIN32)

std::string WideToUtf8(const wchar_t* text) {
    if (!text || !*text) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) {
        return std::string();
    }
    std::string out(static_cast<size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

std::string FormatBytes(uint64_t bytes) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int unit = 0;
    double value = static_cast<double>(bytes);
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f %s", value, units[unit]);
    return std::string(buf);
}

// Check for D3D12_OPTIONS22 byte offset views (ReBAR indicator)
bool ProbeCreateByteOffsetViews(ID3D12Device* device) {
    static constexpr UINT kFeatureOptions22 = 65;
    struct Options22Head {
        int32_t shader_execution_reordering_actually_reorders;
        int32_t create_byte_offset_views_supported;
    };
    static constexpr UINT kSizes[] = {16u, 24u, 32u, 48u, 64u};
    for (UINT size : kSizes) {
        if (size < sizeof(Options22Head)) {
            continue;
        }
        std::vector<uint8_t> answer(size, 0);
        const HRESULT hr = device->CheckFeatureSupport(
            static_cast<D3D12_FEATURE>(kFeatureOptions22), answer.data(), size);
        if (FAILED(hr)) {
            continue;
        }
        Options22Head head{};
        std::memcpy(&head, answer.data(), sizeof(head));
        return head.create_byte_offset_views_supported != 0;
    }
    return false;
}

// Probe mesh shader tier
bool ProbeMeshShaderTier(ID3D12Device* device, uint32_t& out_tier) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7)))) {
        out_tier = static_cast<uint32_t>(options7.MeshShaderTier);
        return true;
    }
    return false;
}

void CheckGpu(GpuCheckResult& result) {
    // Create DXGI factory
    IDXGIFactory6* factory = nullptr;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        result.errors.push_back("Failed to create DXGI factory");
        return;
    }

    // Enumerate adapters
    bool found_discrete = false;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        hr = factory->EnumAdapters1(i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr) || !adapter) {
            continue;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            bool is_software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            uint64_t dedicated_vram = desc.DedicatedVideoMemory;
            uint64_t shared_sys_mem = desc.SharedSystemMemory;

            // Prefer discrete GPU (non-software, has dedicated VRAM)
            if (!is_software && dedicated_vram > 0) {
                if (!found_discrete || dedicated_vram > result.dedicated_vram_bytes) {
                    result.has_discrete_gpu = true;
                    result.is_warp = false;
                    result.adapter_description = WideToUtf8(desc.Description);
                    result.vendor_id = desc.VendorId;
                    result.device_id = desc.DeviceId;
                    result.dedicated_vram_bytes = dedicated_vram;
                    result.shared_system_memory_bytes = shared_sys_mem;
                    result.is_uma = (shared_sys_mem > 0 && dedicated_vram == 0);
                    found_discrete = true;
                }
            } else if (!found_discrete && is_software) {
                // WARP fallback
                result.has_discrete_gpu = false;
                result.is_warp = true;
                result.adapter_description = WideToUtf8(desc.Description);
                result.vendor_id = desc.VendorId;
                result.device_id = desc.DeviceId;
                result.dedicated_vram_bytes = dedicated_vram;
                result.shared_system_memory_bytes = shared_sys_mem;
                result.is_uma = true;
            }
        }
        adapter->Release();
    }
    factory->Release();

    if (!result.has_discrete_gpu && !result.is_warp) {
        result.errors.push_back("No GPU adapter found");
        return;
    }

    if (result.is_warp) {
        result.warnings.push_back("Running on WARP software adapter - not suitable for production");
    }

    // Recommend Series X vs Series S profile based on VRAM
    if (result.dedicated_vram_bytes >= 16ull * 1024 * 1024 * 1024) {  // >= 16 GiB
        result.recommended_profile = "Series X";
    } else if (result.dedicated_vram_bytes >= 8ull * 1024 * 1024 * 1024) {  // >= 8 GiB
        result.recommended_profile = "Series X (8 GiB VRAM - reduced)";
    } else {
        result.recommended_profile = "Series S";
        if (result.dedicated_vram_bytes > 0) {
            result.warnings.push_back("Dedicated VRAM (" + FormatBytes(result.dedicated_vram_bytes) + ") below 8 GiB - Series S profile recommended");
        }
    }

    // Create D3D12 device to check feature levels
    ID3D12Device* device = nullptr;
    D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_12_2,
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL feature_level_used = D3D_FEATURE_LEVEL_11_0;

    for (D3D_FEATURE_LEVEL fl : feature_levels) {
        hr = D3D12CreateDevice(nullptr, fl, IID_PPV_ARGS(&device));
        if (SUCCEEDED(hr) && device) {
            feature_level_used = fl;
            break;
        }
    }

    if (!device) {
        result.errors.push_back("Failed to create D3D12 device");
        return;
    }

    result.feature_level = static_cast<uint32_t>(feature_level_used);

    // Check shader model
    constexpr uint32_t kModels[] = {0x69, 0x68, 0x67, 0x66, 0x65, 0x64, 0x63, 0x62, 0x61, 0x60, 0x51};
    for (uint32_t model : kModels) {
        D3D12_FEATURE_DATA_SHADER_MODEL supported{};
        supported.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(model);
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &supported, sizeof(supported)))) {
            result.shader_model = static_cast<uint32_t>(supported.HighestShaderModel);
            break;
        }
    }

    // Check resource binding tier
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)))) {
        result.resource_binding_tier = static_cast<uint32_t>(options.ResourceBindingTier);
    }

    // Check raytracing tier
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)))) {
        result.raytracing_tier = static_cast<uint32_t>(options5.RaytracingTier);
    }

    // Check mesh shader tier
    uint32_t mesh_tier = 0;
    if (ProbeMeshShaderTier(device, mesh_tier)) {
        result.mesh_shader_tier = mesh_tier;
    }

    // Check GPUUploadHeapSupported (ReBAR)
    result.gpu_upload_heap_supported = ProbeCreateByteOffsetViews(device);

    // Validate against Gen9 requirements
    if (result.shader_model < 0x66) {
        result.errors.push_back("Shader Model 6.6 required, host has " + ShaderModelName(result.shader_model));
    }
    if (result.resource_binding_tier < 3) {
        result.errors.push_back("Resource Binding Tier 3 required, host has " + ResourceBindingTierName(result.resource_binding_tier));
    }
    if (result.raytracing_tier < 11) {
        result.errors.push_back("DXR 1.1 required, host has " + RaytracingTierName(result.raytracing_tier));
    }
    if (result.mesh_shader_tier < 1) {
        result.errors.push_back("Mesh Shader Tier 1 required, host has " + MeshShaderTierName(result.mesh_shader_tier));
    }
    if (!result.gpu_upload_heap_supported) {
        result.warnings.push_back("GPUUploadHeapSupported (ReBAR) not supported - Resizable BAR may not be enabled");
    }

    device->Release();
}

void CheckAgilitySdk(AgilitySdkCheckResult& result) {
    // Check colocated D3D12\D3D12Core.dll
    wchar_t exe_path[MAX_PATH * 2] = {};
    DWORD exe_written = GetModuleFileNameW(nullptr, exe_path, MAX_PATH * 2);
    if (exe_written != 0 && exe_written < MAX_PATH * 2) {
        wchar_t* last_slash = wcsrchr(exe_path, L'\\');
        if (last_slash) {
            *last_slash = L'\0';
            wcscat_s(exe_path, L"\\D3D12\\D3D12Core.dll");

            DWORD attrs = GetFileAttributesW(exe_path);
            if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                result.colocated_found = true;
                result.colocated_path = WideToUtf8(exe_path);

                DWORD handle = 0;
                DWORD size = GetFileVersionInfoSizeW(exe_path, &handle);
                if (size != 0) {
                    std::vector<uint8_t> buffer(size);
                    if (GetFileVersionInfoW(exe_path, 0, size, buffer.data())) {
                        VS_FIXEDFILEINFO* info = nullptr;
                        UINT info_size = 0;
                        if (VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) && info) {
                            result.colocated_version_major = HIWORD(info->dwFileVersionMS);
                            result.colocated_version_minor = LOWORD(info->dwFileVersionMS);  // SDK version
                            result.colocated_version_build = HIWORD(info->dwFileVersionLS);
                            result.colocated_version_revision = LOWORD(info->dwFileVersionLS);
                        }
                    }
                }
            }
        }
    }

    // Check System32 D3D12Core.dll (loaded or on disk)
    HMODULE core = GetModuleHandleW(L"D3D12Core.dll");
    if (!core) {
        // Try loading from System32
        wchar_t sys_path[MAX_PATH * 2] = {};
        UINT sys_len = GetSystemDirectoryW(sys_path, MAX_PATH * 2);
        if (sys_len != 0 && sys_len < MAX_PATH * 2) {
            wcscat_s(sys_path, L"\\D3D12Core.dll");
            core = LoadLibraryExW(sys_path, nullptr, LOAD_LIBRARY_AS_DATAFILE);
            if (core) {
                result.system32_loaded = true;
                result.system32_path = WideToUtf8(sys_path);
            }
        }
    } else {
        wchar_t path[MAX_PATH * 2] = {};
        DWORD written = GetModuleFileNameW(core, path, MAX_PATH * 2);
        if (written != 0 && written < MAX_PATH * 2) {
            result.system32_loaded = true;
            result.system32_path = WideToUtf8(path);
        }
    }

    if (result.system32_loaded && !result.system32_path.empty()) {
        // Convert back to wide string for Windows APIs
        int wlen = MultiByteToWideChar(CP_UTF8, 0, result.system32_path.c_str(), -1, nullptr, 0);
        std::wstring wpath(wlen > 0 ? wlen - 1 : 0, L'\0');
        if (wlen > 0) {
            MultiByteToWideChar(CP_UTF8, 0, result.system32_path.c_str(), -1, &wpath[0], wlen);
        }
        DWORD handle = 0;
        DWORD size = GetFileVersionInfoSizeW(wpath.c_str(), &handle);
        if (size != 0) {
            std::vector<uint8_t> buffer(size);
            if (GetFileVersionInfoW(wpath.c_str(), 0, size, buffer.data())) {
                VS_FIXEDFILEINFO* info = nullptr;
                UINT info_size = 0;
                if (VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) && info) {
                    result.system32_version_major = HIWORD(info->dwFileVersionMS);
                    result.system32_version_minor = LOWORD(info->dwFileVersionMS);
                    result.system32_version_build = HIWORD(info->dwFileVersionLS);
                    result.system32_version_revision = LOWORD(info->dwFileVersionLS);
                }
            }
        }
    }

    // Determine feature tier from colocated SDK version
    if (result.colocated_found) {
        uint32_t sdk_version = result.colocated_version_minor;
        if (sdk_version >= 620) {
            result.feature_tier = "1.620+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)";
            result.has_device15 = true;
            result.has_enhanced_barriers = true;
            result.has_byte_offset_srvs = true;
        } else if (sdk_version >= 614) {
            result.feature_tier = "1.614+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)";
            result.has_device15 = true;
            result.has_enhanced_barriers = true;
            result.has_byte_offset_srvs = true;
        } else if (sdk_version > 0) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "1.%u (may lack ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)", sdk_version);
            result.feature_tier = buf;
        } else {
            result.feature_tier = "unknown version";
        }
    } else if (result.system32_loaded) {
        result.feature_tier = "inbox runtime (no ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)";
    } else {
        result.feature_tier = "no D3D12Core.dll found";
    }

    if (!result.colocated_found && !result.system32_loaded) {
        result.errors.push_back("No D3D12Core.dll found (neither colocated nor System32)");
    } else if (!result.colocated_found) {
        result.warnings.push_back("Using System32 inbox D3D12Core.dll - Agility SDK not deployed");
    }
}

void CheckOsMemory(OsMemoryCheckResult& result) {
    // Check VirtualAlloc2 and MEM_RESERVE_PLACEHOLDER
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");

    using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    VirtualAlloc2Fn virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(
        GetProcAddress(kernelbase ? kernelbase : kernel32, "VirtualAlloc2"));
    result.virtual_alloc2_available = (virtual_alloc2 != nullptr);

    if (virtual_alloc2) {
        // Test MEM_RESERVE_PLACEHOLDER
        const DWORD kMemReservePlaceholder = 0x00040000;
        void* test_addr = virtual_alloc2(GetCurrentProcess(), nullptr, 4096,
                                         MEM_RESERVE | kMemReservePlaceholder, PAGE_NOACCESS, nullptr, 0);
        if (test_addr) {
            result.mem_reserve_placeholder_supported = true;
            VirtualFree(test_addr, 0, MEM_RELEASE);
        }
    }

    // Check CreateFileMapping2
    using CreateFileMapping2Fn = HANDLE(WINAPI*)(HANDLE, const SECURITY_ATTRIBUTES*, ULONG, ULONG64, ULONG64, LPCWSTR, PVOID);
    CreateFileMapping2Fn create_file_mapping2 = reinterpret_cast<CreateFileMapping2Fn>(
        GetProcAddress(kernelbase ? kernelbase : kernel32, "CreateFileMapping2"));
    result.create_file_mapping2_available = (create_file_mapping2 != nullptr);

    // Get memory status
    MEMORYSTATUSEX mem_status{};
    mem_status.dwLength = sizeof(mem_status);
    if (GlobalMemoryStatusEx(&mem_status)) {
        result.total_physical_ram_bytes = mem_status.ullTotalPhys;
        result.available_ram_bytes = mem_status.ullAvailPhys;
        // GlobalMemoryStatusEx's ullTotalPageFile is the commit limit (physical
        // memory plus pagefile capacity), not the pagefile size; the pagefile's
        // own capacity is the difference.
        result.pagefile_size_bytes = (mem_status.ullTotalPageFile > mem_status.ullTotalPhys)
                                         ? (mem_status.ullTotalPageFile - mem_status.ullTotalPhys)
                                         : 0;
    }

    // The commit figures are system ones: GetPerformanceInfo reports the commit
    // charge and limit directly. GlobalMemoryStatusEx's ullTotalVirtual is this
    // process's virtual address space (128 TiB of user VA on x64), which is not
    // a commit figure, so it must not be reported as one.
    PERFORMANCE_INFORMATION perf_info{};
    perf_info.cb = sizeof(perf_info);
    if (GetPerformanceInfo(&perf_info, sizeof(perf_info))) {
        result.commit_limit_bytes = perf_info.CommitLimit * perf_info.PageSize;
        const uint64_t committed_bytes = perf_info.CommitTotal * perf_info.PageSize;
        result.commit_headroom_bytes =
            (result.commit_limit_bytes > committed_bytes) ? (result.commit_limit_bytes - committed_bytes) : 0;
    }

    // Check commit headroom < 4 GiB warning
    constexpr uint64_t kMinCommitHeadroom = 4ull * 1024 * 1024 * 1024;  // 4 GiB
    if (result.commit_headroom_bytes > 0 && result.commit_headroom_bytes < kMinCommitHeadroom) {
        result.commit_headroom_warning = true;
        result.warnings.push_back("Commit headroom (" + FormatBytes(result.commit_headroom_bytes) + ") below 4 GiB - may cause allocation failures");
    }

    // Check pagefile size warning (less than RAM size)
    if (result.pagefile_size_bytes > 0 && result.pagefile_size_bytes < result.total_physical_ram_bytes) {
        result.pagefile_warning = true;
        result.warnings.push_back("Pagefile (" + FormatBytes(result.pagefile_size_bytes) + ") smaller than physical RAM (" + FormatBytes(result.total_physical_ram_bytes) + ")");
    }

    // Check 1 ms timer resolution
    TIMECAPS tc{};
    if (timeGetDevCaps(&tc, sizeof(tc)) == TIMERR_NOERROR) {
        result.timer_resolution_1ms_available = (tc.wPeriodMin <= 1);
        if (!result.timer_resolution_1ms_available) {
            result.warnings.push_back("1 ms timer resolution not available (minimum: " + std::to_string(tc.wPeriodMin) + " ms)");
        }
    } else {
        result.warnings.push_back("Could not query timer resolution");
    }
}

void CheckTdr(TdrCheckResult& result) {
    HKEY key = nullptr;
    LSTATUS status = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                                   L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",
                                   0, KEY_READ, &key);
    if (status != ERROR_SUCCESS) {
        result.errors.push_back("Cannot open TDR registry key (requires admin?)");
        return;
    }

    auto read_dword = [&](const wchar_t* name, uint32_t& out_value, bool& out_present) -> bool {
        DWORD type = 0;
        DWORD data = 0;
        DWORD size = sizeof(data);
        status = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(&data), &size);
        if (status == ERROR_SUCCESS && type == REG_DWORD) {
            out_value = data;
            out_present = true;
            return true;
        }
        out_present = false;
        return false;
    };

    read_dword(L"TdrLevel", result.tdr_level, result.tdr_level_present);
    read_dword(L"TdrDelay", result.tdr_delay, result.tdr_delay_present);
    read_dword(L"TdrDdiDelay", result.tdr_ddi_delay, result.tdr_ddi_delay_present);

    RegCloseKey(key);

    // Analyze TDR settings
    // TdrLevel: 0 = off, 1 = recover (default), 2 = bugcheck
    // TdrDelay: seconds before GPU reset (default 2s)
    // TdrDdiDelay: seconds before DDI timeout (default 5s)

    if (result.tdr_level_present && result.tdr_level == 0) {
        result.tdr_warning = true;
        result.warnings.push_back("TDR is disabled (TdrLevel=0) - GPU hangs will not be recovered");
    } else if (result.tdr_level_present && result.tdr_level == 2) {
        result.warnings.push_back("TDR set to bugcheck on timeout (TdrLevel=2) - will crash system on GPU hang");
    }

    if (result.tdr_delay_present && result.tdr_delay < 5) {
        result.tdr_warning = true;
        result.warnings.push_back("TdrDelay (" + std::to_string(result.tdr_delay) + "s) is very short - may cause false GPU resets under load");
    }

    if (result.tdr_ddi_delay_present && result.tdr_ddi_delay < 10) {
        result.warnings.push_back("TdrDdiDelay (" + std::to_string(result.tdr_ddi_delay) + "s) is short - DDI calls may timeout");
    }
}

std::string EscapeJsonString(const std::string& input) {
    std::ostringstream out;
    for (char c : input) {
        switch (c) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\b': out << "\\b"; break;
            case '\f': out << "\\f"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c) << std::dec << std::setfill(' ');
                } else {
                    out << c;
                }
        }
    }
    return out.str();
}

std::string FormatPreflightDoctorReportText(const PreflightDoctorReport& report) {
    std::ostringstream out;

    auto print_section = [&](const char* title, const std::vector<std::string>& warnings,
                            const std::vector<std::string>& errors) {
        out << "\n=== " << title << " ===\n";
        if (warnings.empty() && errors.empty()) {
            out << "  [OK] All checks passed\n";
        }
        for (const auto& w : warnings) {
            out << "  [WARN] " << w << "\n";
        }
        for (const auto& e : errors) {
            out << "  [FAIL] " << e << "\n";
        }
    };

    // GPU Section
    out << "\n=== GPU & Driver Checks ===\n";
    out << "  Adapter: " << (report.gpu.adapter_description.empty() ? "unknown" : report.gpu.adapter_description) << "\n";
    out << "  Vendor/Device: 0x" << std::hex << std::setw(4) << std::setfill('0') << report.gpu.vendor_id
        << ":0x" << std::setw(4) << report.gpu.device_id << std::dec << std::setfill(' ') << "\n";
    out << "  Type: " << (report.gpu.is_warp ? "WARP (software)" : (report.gpu.has_discrete_gpu ? "Discrete GPU" : "Integrated/UMA")) << "\n";
    out << "  Dedicated VRAM: " << FormatBytes(report.gpu.dedicated_vram_bytes) << "\n";
    out << "  Shared System Memory: " << FormatBytes(report.gpu.shared_system_memory_bytes) << "\n";
    out << "  UMA: " << (report.gpu.is_uma ? "yes" : "no") << "\n";
    out << "  Feature Level: " << (report.gpu.feature_level >= D3D_FEATURE_LEVEL_12_1 ? "12_1+" : (report.gpu.feature_level >= D3D_FEATURE_LEVEL_12_0 ? "12_0" : "11_x")) << "\n";
    out << "  Shader Model: " << ShaderModelName(report.gpu.shader_model) << "\n";
    out << "  Resource Binding Tier: " << ResourceBindingTierName(report.gpu.resource_binding_tier) << "\n";
    out << "  Raytracing Tier: " << RaytracingTierName(report.gpu.raytracing_tier) << "\n";
    out << "  Mesh Shader Tier: " << MeshShaderTierName(report.gpu.mesh_shader_tier) << "\n";
    out << "  GPUUploadHeapSupported (ReBAR): " << (report.gpu.gpu_upload_heap_supported ? "yes" : "no") << "\n";
    out << "  Recommended Profile: " << (report.gpu.recommended_profile.empty() ? "unknown" : report.gpu.recommended_profile) << "\n";

    print_section("GPU Warnings/Errors", report.gpu.warnings, report.gpu.errors);

    // Agility SDK Section
    out << "\n=== D3D12 Agility SDK Check ===\n";
    if (report.agility_sdk.colocated_found) {
        out << "  Colocated D3D12Core.dll: " << report.agility_sdk.colocated_path << "\n";
        out << "  Version: " << report.agility_sdk.colocated_version_major << "."
            << report.agility_sdk.colocated_version_minor << "."
            << report.agility_sdk.colocated_version_build << "."
            << report.agility_sdk.colocated_version_revision << "\n";
        out << "  SDK Version (minor): " << report.agility_sdk.colocated_version_minor << "\n";
    } else {
        out << "  Colocated D3D12Core.dll: NOT FOUND\n";
    }
    if (report.agility_sdk.system32_loaded) {
        out << "  System32 D3D12Core.dll: " << report.agility_sdk.system32_path << "\n";
        out << "  Version: " << report.agility_sdk.system32_version_major << "."
            << report.agility_sdk.system32_version_minor << "."
            << report.agility_sdk.system32_version_build << "."
            << report.agility_sdk.system32_version_revision << "\n";
    } else {
        out << "  System32 D3D12Core.dll: NOT LOADED\n";
    }
    out << "  Feature Tier: " << report.agility_sdk.feature_tier << "\n";
    out << "  ID3D12Device15: " << (report.agility_sdk.has_device15 ? "yes" : "no") << "\n";
    out << "  Enhanced Barriers: " << (report.agility_sdk.has_enhanced_barriers ? "yes" : "no") << "\n";
    out << "  Byte-offset SRVs (D3D12_OPTIONS22): " << (report.agility_sdk.has_byte_offset_srvs ? "yes" : "no") << "\n";

    print_section("Agility SDK Warnings/Errors", report.agility_sdk.warnings, report.agility_sdk.errors);

    // OS Memory Section
    out << "\n=== OS Memory & Virtual UMA Checks ===\n";
    out << "  VirtualAlloc2: " << (report.os_memory.virtual_alloc2_available ? "available" : "NOT AVAILABLE") << "\n";
    out << "  MEM_RESERVE_PLACEHOLDER: " << (report.os_memory.mem_reserve_placeholder_supported ? "supported" : "NOT SUPPORTED") << "\n";
    out << "  CreateFileMapping2: " << (report.os_memory.create_file_mapping2_available ? "available" : "NOT AVAILABLE") << "\n";
    out << "  Total Physical RAM: " << FormatBytes(report.os_memory.total_physical_ram_bytes) << "\n";
    out << "  Available RAM: " << FormatBytes(report.os_memory.available_ram_bytes) << "\n";
    out << "  Pagefile Size: " << FormatBytes(report.os_memory.pagefile_size_bytes) << "\n";
    out << "  Commit Limit: " << FormatBytes(report.os_memory.commit_limit_bytes) << "\n";
    out << "  Commit Headroom: " << FormatBytes(report.os_memory.commit_headroom_bytes) << "\n";
    out << "  1 ms Timer Resolution: " << (report.os_memory.timer_resolution_1ms_available ? "available" : "NOT AVAILABLE") << "\n";

    print_section("OS Memory Warnings/Errors", report.os_memory.warnings, report.os_memory.errors);

    // TDR Section
    out << "\n=== Windows TDR Registry Check ===\n";
    out << "  TdrLevel: " << (report.tdr.tdr_level_present ? std::to_string(report.tdr.tdr_level) : "not set (default=1)") << "\n";
    out << "  TdrDelay: " << (report.tdr.tdr_delay_present ? std::to_string(report.tdr.tdr_delay) + "s" : "not set (default=2s)") << "\n";
    out << "  TdrDdiDelay: " << (report.tdr.tdr_ddi_delay_present ? std::to_string(report.tdr.tdr_ddi_delay) + "s" : "not set (default=5s)") << "\n";

    print_section("TDR Warnings/Errors", report.tdr.warnings, report.tdr.errors);

    // Summary
    out << "\n=== SUMMARY ===\n";
    bool has_errors = !report.gpu.errors.empty() || !report.agility_sdk.errors.empty() ||
                      !report.os_memory.errors.empty() || !report.tdr.errors.empty();
    bool has_warnings = !report.gpu.warnings.empty() || !report.agility_sdk.warnings.empty() ||
                        !report.os_memory.warnings.empty() || !report.tdr.warnings.empty();

    if (!has_errors && !has_warnings) {
        out << "  [PASS] All checks passed - host is ready for Gen9 title execution\n";
    } else if (!has_errors) {
        out << "  [WARN] Checks passed with warnings - see details above\n";
    } else {
        out << "  [FAIL] Critical issues found - see details above\n";
    }

    return out.str();
}

std::string FormatPreflightDoctorReportJson(const PreflightDoctorReport& report) {
    std::ostringstream out;
    out << "{\n";
    out << "  \"schema\": \"" << kPreflightDoctorSchema << "\",\n";
    out << "  \"gpu\": {\n";
    out << "    \"has_discrete_gpu\": " << (report.gpu.has_discrete_gpu ? "true" : "false") << ",\n";
    out << "    \"is_warp\": " << (report.gpu.is_warp ? "true" : "false") << ",\n";
    out << "    \"adapter_description\": \"" << EscapeJsonString(report.gpu.adapter_description) << "\",\n";
    out << "    \"vendor_id\": " << report.gpu.vendor_id << ",\n";
    out << "    \"device_id\": " << report.gpu.device_id << ",\n";
    out << "    \"dedicated_vram_bytes\": " << report.gpu.dedicated_vram_bytes << ",\n";
    out << "    \"shared_system_memory_bytes\": " << report.gpu.shared_system_memory_bytes << ",\n";
    out << "    \"is_uma\": " << (report.gpu.is_uma ? "true" : "false") << ",\n";
    out << "    \"feature_level\": " << report.gpu.feature_level << ",\n";
    out << "    \"shader_model\": \"" << ShaderModelName(report.gpu.shader_model) << "\",\n";
    out << "    \"resource_binding_tier\": \"" << ResourceBindingTierName(report.gpu.resource_binding_tier) << "\",\n";
    out << "    \"raytracing_tier\": \"" << RaytracingTierName(report.gpu.raytracing_tier) << "\",\n";
    out << "    \"mesh_shader_tier\": \"" << MeshShaderTierName(report.gpu.mesh_shader_tier) << "\",\n";
    out << "    \"gpu_upload_heap_supported\": " << (report.gpu.gpu_upload_heap_supported ? "true" : "false") << ",\n";
    out << "    \"recommended_profile\": \"" << EscapeJsonString(report.gpu.recommended_profile) << "\",\n";
    out << "    \"warnings\": [";
    for (size_t i = 0; i < report.gpu.warnings.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.gpu.warnings[i]) << "\"";
    }
    out << "],\n";
    out << "    \"errors\": [";
    for (size_t i = 0; i < report.gpu.errors.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.gpu.errors[i]) << "\"";
    }
    out << "]\n";
    out << "  },\n";

    out << "  \"agility_sdk\": {\n";
    out << "    \"colocated_found\": " << (report.agility_sdk.colocated_found ? "true" : "false") << ",\n";
    out << "    \"colocated_path\": \"" << EscapeJsonString(report.agility_sdk.colocated_path) << "\",\n";
    out << "    \"colocated_version\": \"" << report.agility_sdk.colocated_version_major << "."
        << report.agility_sdk.colocated_version_minor << "."
        << report.agility_sdk.colocated_version_build << "."
        << report.agility_sdk.colocated_version_revision << "\",\n";
    out << "    \"system32_loaded\": " << (report.agility_sdk.system32_loaded ? "true" : "false") << ",\n";
    out << "    \"system32_path\": \"" << EscapeJsonString(report.agility_sdk.system32_path) << "\",\n";
    out << "    \"system32_version\": \"" << report.agility_sdk.system32_version_major << "."
        << report.agility_sdk.system32_version_minor << "."
        << report.agility_sdk.system32_version_build << "."
        << report.agility_sdk.system32_version_revision << "\",\n";
    out << "    \"feature_tier\": \"" << EscapeJsonString(report.agility_sdk.feature_tier) << "\",\n";
    out << "    \"has_device15\": " << (report.agility_sdk.has_device15 ? "true" : "false") << ",\n";
    out << "    \"has_enhanced_barriers\": " << (report.agility_sdk.has_enhanced_barriers ? "true" : "false") << ",\n";
    out << "    \"has_byte_offset_srvs\": " << (report.agility_sdk.has_byte_offset_srvs ? "true" : "false") << ",\n";
    out << "    \"warnings\": [";
    for (size_t i = 0; i < report.agility_sdk.warnings.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.agility_sdk.warnings[i]) << "\"";
    }
    out << "],\n";
    out << "    \"errors\": [";
    for (size_t i = 0; i < report.agility_sdk.errors.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.agility_sdk.errors[i]) << "\"";
    }
    out << "]\n";
    out << "  },\n";

    out << "  \"os_memory\": {\n";
    out << "    \"virtual_alloc2_available\": " << (report.os_memory.virtual_alloc2_available ? "true" : "false") << ",\n";
    out << "    \"mem_reserve_placeholder_supported\": " << (report.os_memory.mem_reserve_placeholder_supported ? "true" : "false") << ",\n";
    out << "    \"create_file_mapping2_available\": " << (report.os_memory.create_file_mapping2_available ? "true" : "false") << ",\n";
    out << "    \"total_physical_ram_bytes\": " << report.os_memory.total_physical_ram_bytes << ",\n";
    out << "    \"available_ram_bytes\": " << report.os_memory.available_ram_bytes << ",\n";
    out << "    \"pagefile_size_bytes\": " << report.os_memory.pagefile_size_bytes << ",\n";
    out << "    \"commit_limit_bytes\": " << report.os_memory.commit_limit_bytes << ",\n";
    out << "    \"commit_headroom_bytes\": " << report.os_memory.commit_headroom_bytes << ",\n";
    out << "    \"commit_headroom_warning\": " << (report.os_memory.commit_headroom_warning ? "true" : "false") << ",\n";
    out << "    \"pagefile_warning\": " << (report.os_memory.pagefile_warning ? "true" : "false") << ",\n";
    out << "    \"timer_resolution_1ms_available\": " << (report.os_memory.timer_resolution_1ms_available ? "true" : "false") << ",\n";
    out << "    \"warnings\": [";
    for (size_t i = 0; i < report.os_memory.warnings.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.os_memory.warnings[i]) << "\"";
    }
    out << "],\n";
    out << "    \"errors\": [";
    for (size_t i = 0; i < report.os_memory.errors.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.os_memory.errors[i]) << "\"";
    }
    out << "]\n";
    out << "  },\n";

    out << "  \"tdr\": {\n";
    out << "    \"tdr_level_present\": " << (report.tdr.tdr_level_present ? "true" : "false") << ",\n";
    out << "    \"tdr_level\": " << report.tdr.tdr_level << ",\n";
    out << "    \"tdr_delay_present\": " << (report.tdr.tdr_delay_present ? "true" : "false") << ",\n";
    out << "    \"tdr_delay\": " << report.tdr.tdr_delay << ",\n";
    out << "    \"tdr_ddi_delay_present\": " << (report.tdr.tdr_ddi_delay_present ? "true" : "false") << ",\n";
    out << "    \"tdr_ddi_delay\": " << report.tdr.tdr_ddi_delay << ",\n";
    out << "    \"tdr_warning\": " << (report.tdr.tdr_warning ? "true" : "false") << ",\n";
    out << "    \"warnings\": [";
    for (size_t i = 0; i < report.tdr.warnings.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.tdr.warnings[i]) << "\"";
    }
    out << "],\n";
    out << "    \"errors\": [";
    for (size_t i = 0; i < report.tdr.errors.size(); ++i) {
        if (i > 0) out << ", ";
        out << "\"" << EscapeJsonString(report.tdr.errors[i]) << "\"";
    }
    out << "]\n";
    out << "  },\n";

    bool has_errors = !report.gpu.errors.empty() || !report.agility_sdk.errors.empty() ||
                      !report.os_memory.errors.empty() || !report.tdr.errors.empty();
    bool has_warnings = !report.gpu.warnings.empty() || !report.agility_sdk.warnings.empty() ||
                        !report.os_memory.warnings.empty() || !report.tdr.warnings.empty();

    out << "  \"summary\": {\n";
    out << "    \"overall_pass\": " << (!has_errors && !has_warnings ? "true" : "false") << ",\n";
    out << "    \"has_warnings\": " << (has_warnings ? "true" : "false") << ",\n";
    out << "    \"has_errors\": " << (has_errors ? "true" : "false") << "\n";
    out << "  }\n";
    out << "}\n";

    return out.str();
}

#else  // !_WIN32

void CheckGpu(GpuCheckResult& result) {
    result.errors.push_back("GPU checks only available on Windows");
}

void CheckAgilitySdk(AgilitySdkCheckResult& result) {
    result.errors.push_back("Agility SDK checks only available on Windows");
}

void CheckOsMemory(OsMemoryCheckResult& result) {
    result.errors.push_back("OS memory checks only available on Windows");
}

void CheckTdr(TdrCheckResult& result) {
    result.errors.push_back("TDR checks only available on Windows");
}

std::string FormatPreflightDoctorReportText(const PreflightDoctorReport&) {
    return "Preflight doctor only available on Windows\n";
}

std::string FormatPreflightDoctorReportJson(const PreflightDoctorReport&) {
    std::ostringstream out;
    out << "{\n";
    out << "  \"schema\": \"" << kPreflightDoctorSchema << "\",\n";
    out << "  \"error\": \"Preflight doctor only available on Windows\"\n";
    out << "}\n";
    return out.str();
}

#endif

bool IsKnownPreflightDoctorSchemaTag(const char* tag) {
    return tag != nullptr && std::string_view(tag) == kPreflightDoctorSchema;
}

void RunPreflightDoctorChecks(PreflightDoctorReport& report) {
    CheckGpu(report.gpu);
    CheckAgilitySdk(report.agility_sdk);
    CheckOsMemory(report.os_memory);
    CheckTdr(report.tdr);
}

int RunPreflightDoctor(bool json_output) {
    PreflightDoctorReport report{};
    RunPreflightDoctorChecks(report);

    bool has_errors = !report.gpu.errors.empty() || !report.agility_sdk.errors.empty() ||
                      !report.os_memory.errors.empty() || !report.tdr.errors.empty();

    if (json_output) {
        std::cout << FormatPreflightDoctorReportJson(report);
    } else {
        std::cout << FormatPreflightDoctorReportText(report);
    }

    return has_errors ? 1 : 0;
}

}  // namespace blackwall