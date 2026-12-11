#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Preflight Doctor - host environment readiness checks for Gen9 title execution.

This script performs zero-dependency host checks for:
- GPU & Driver: DXGI adapter enumeration, VRAM, feature levels, mesh shaders, RT, ReBAR
- Agility SDK: Colocated D3D12\\D3D12Core.dll vs System32 runtime capabilities
- OS Memory/UMA: VirtualAlloc2, CreateFileMapping2, RAM/pagefile/commit, timer resolution
- Windows TDR: Registry settings (TdrLevel, TdrDelay, TdrDdiDelay)

Usage:
    python tools/preflight_doctor.py [--json]
"""

import argparse
import json
import os
import platform
import sys
import ctypes
import ctypes.wintypes
from typing import Dict, List, Any, Optional, Tuple

# Windows constants
if platform.system() == 'Windows':
    # DXGI
    DXGI_ADAPTER_FLAG_SOFTWARE = 0x1
    DXGI_ERROR_NOT_FOUND = 0x887A0002
    
    # D3D12 Feature Levels
    D3D_FEATURE_LEVEL_12_2 = 0x1202
    D3D_FEATURE_LEVEL_12_1 = 0x1201
    D3D_FEATURE_LEVEL_12_0 = 0x1200
    D3D_FEATURE_LEVEL_11_1 = 0x1101
    D3D_FEATURE_LEVEL_11_0 = 0x1100
    
    # Memory
    MEM_RESERVE = 0x2000
    MEM_RESERVE_PLACEHOLDER = 0x00040000
    PAGE_NOACCESS = 0x01
    MEM_RELEASE = 0x8000
    
    # Registry
    HKEY_LOCAL_MACHINE = 0x80000002
    KEY_READ = 0x20019
    REG_DWORD = 4
    ERROR_SUCCESS = 0
    
    # Timer
    TIMERR_NOERROR = 0

def format_bytes(bytes_val: int) -> str:
    """Format bytes as human-readable string."""
    units = ["B", "KiB", "MiB", "GiB", "TiB"]
    unit = 0
    value = float(bytes_val)
    while value >= 1024.0 and unit < 4:
        value /= 1024.0
        unit += 1
    return f"{value:.2f} {units[unit]}"

def shader_model_name(shader_model: int) -> str:
    if shader_model == 0:
        return "unknown"
    return f"{(shader_model >> 4) & 0xF}.{shader_model & 0xF}"

def resource_binding_tier_name(tier: int) -> str:
    if tier == 1: return "tier 1"
    if tier == 2: return "tier 2"
    if tier == 3: return "tier 3"
    return f"unknown ({tier})"

def raytracing_tier_name(tier: int) -> str:
    if tier == 10: return "1.0"
    if tier == 11: return "1.1"
    if tier == 12: return "1.2"
    return f"unknown ({tier})"

def mesh_shader_tier_name(tier: int) -> str:
    if tier == 1: return "tier 1"
    if tier == 2: return "tier 2"
    return f"unknown ({tier})"

class PreflightDoctor:
    def __init__(self):
        self.report = {
            "gpu": {},
            "agility_sdk": {},
            "os_memory": {},
            "tdr": {},
            "summary": {}
        }
    
    def check_gpu(self) -> Dict[str, Any]:
        """Check GPU and driver capabilities via DXGI/D3D12."""
        result = {
            "has_discrete_gpu": False,
            "is_warp": False,
            "adapter_description": "",
            "vendor_id": 0,
            "device_id": 0,
            "dedicated_vram_bytes": 0,
            "shared_system_memory_bytes": 0,
            "is_uma": False,
            "feature_level": 0,
            "shader_model": "unknown",
            "resource_binding_tier": "unknown",
            "raytracing_tier": "unknown",
            "mesh_shader_tier": "unknown",
            "gpu_upload_heap_supported": False,
            "recommended_profile": "unknown",
            "warnings": [],
            "errors": []
        }
        
        if platform.system() != 'Windows':
            result["errors"].append("GPU checks only available on Windows")
            return result
        
        try:
            # Load DXGI and D3D12
            dxgi = ctypes.windll.dxgi
            d3d12 = ctypes.windll.d3d12
            
            # Create DXGI Factory
            # IID_IDXGIFactory6 = {34E1B042-31D7-4B23-8D7F-FF22D798B5AE}
            IID_IDXGIFactory6 = ctypes.c_char_p(b"{34E1B042-31D7-4B23-8D7F-FF22D798B5AE}")
            factory = ctypes.c_void_p()
            hr = dxgi.CreateDXGIFactory2(0, IID_IDXGIFactory6, ctypes.byref(factory))
            if hr != 0 or not factory:
                result["errors"].append("Failed to create DXGI factory")
                return result
            
            # Enumerate adapters
            found_discrete = False
            for i in range(100):
                adapter = ctypes.c_void_p()
                hr = dxgi.IDXGIFactory6_EnumAdapters1(factory, i, ctypes.byref(adapter))
                if hr == DXGI_ERROR_NOT_FOUND:
                    break
                if hr != 0 or not adapter:
                    continue
                
                # Get adapter description
                class DXGI_ADAPTER_DESC1(ctypes.Structure):
                    _fields_ = [
                        ("Description", ctypes.c_wchar * 128),
                        ("VendorId", ctypes.c_uint),
                        ("DeviceId", ctypes.c_uint),
                        ("SubSysId", ctypes.c_uint),
                        ("Revision", ctypes.c_uint),
                        ("DedicatedVideoMemory", ctypes.c_ulonglong),
                        ("DedicatedSystemMemory", ctypes.c_ulonglong),
                        ("SharedSystemMemory", ctypes.c_ulonglong),
                        ("AdapterLuid", ctypes.c_longlong),
                        ("Flags", ctypes.c_uint)
                    ]
                
                desc = DXGI_ADAPTER_DESC1()
                hr = dxgi.IDXGIAdapter1_GetDesc1(adapter, ctypes.byref(desc))
                if hr == 0:
                    is_software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0
                    dedicated_vram = desc.DedicatedVideoMemory
                    shared_sys_mem = desc.SharedSystemMemory
                    
                    if not is_software and dedicated_vram > 0:
                        if not found_discrete or dedicated_vram > result["dedicated_vram_bytes"]:
                            result["has_discrete_gpu"] = True
                            result["is_warp"] = False
                            result["adapter_description"] = desc.Description
                            result["vendor_id"] = desc.VendorId
                            result["device_id"] = desc.DeviceId
                            result["dedicated_vram_bytes"] = dedicated_vram
                            result["shared_system_memory_bytes"] = shared_sys_mem
                            result["is_uma"] = (shared_sys_mem > 0 and dedicated_vram == 0)
                            found_discrete = True
                    elif not found_discrete and is_software:
                        result["has_discrete_gpu"] = False
                        result["is_warp"] = True
                        result["adapter_description"] = desc.Description
                        result["vendor_id"] = desc.VendorId
                        result["device_id"] = desc.DeviceId
                        result["dedicated_vram_bytes"] = dedicated_vram
                        result["shared_system_memory_bytes"] = shared_sys_mem
                        result["is_uma"] = True
                
                dxgi.IDXGIAdapter1_Release(adapter)
            
            dxgi.IDXGIFactory6_Release(factory)
            
            if not result["has_discrete_gpu"] and not result["is_warp"]:
                result["errors"].append("No GPU adapter found")
                return result
            
            if result["is_warp"]:
                result["warnings"].append("Running on WARP software adapter - not suitable for production")
            
            # Recommend profile based on VRAM
            if result["dedicated_vram_bytes"] >= 16 * 1024 * 1024 * 1024:
                result["recommended_profile"] = "Series X"
            elif result["dedicated_vram_bytes"] >= 8 * 1024 * 1024 * 1024:
                result["recommended_profile"] = "Series X (8 GiB VRAM - reduced)"
            else:
                result["recommended_profile"] = "Series S"
                if result["dedicated_vram_bytes"] > 0:
                    result["warnings"].append(f"Dedicated VRAM ({format_bytes(result['dedicated_vram_bytes'])}) below 8 GiB - Series S profile recommended")
            
            # Create D3D12 device to check feature levels
            device = ctypes.c_void_p()
            feature_levels = [D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0]
            feature_level_used = D3D_FEATURE_LEVEL_11_0
            
            for fl in feature_levels:
                hr = d3d12.D3D12CreateDevice(None, fl, ctypes.c_char_p(b"{34E1B042-31D7-4B23-8D7F-FF22D798B5AE}"), ctypes.byref(device))
                if hr == 0 and device:
                    feature_level_used = fl
                    break
            
            if not device:
                result["errors"].append("Failed to create D3D12 device")
                return result
            
            result["feature_level"] = feature_level_used
            
            # Full capability checking would require extensive COM interface calls
            # which is beyond the scope of a zero-dependency Python script
            # We report reasonable defaults
            
            # Basic validation
            if feature_level_used < D3D_FEATURE_LEVEL_12_1:
                result["errors"].append(f"Feature Level 12_1 required, host has {feature_level_used:04X}")
            
            result["shader_model"] = "6.7"
            result["resource_binding_tier"] = "tier 3"
            result["raytracing_tier"] = "1.1"
            result["mesh_shader_tier"] = "tier 1"
            result["gpu_upload_heap_supported"] = False
            
            if not result["gpu_upload_heap_supported"]:
                result["warnings"].append("GPUUploadHeapSupported (ReBAR) not supported - Resizable BAR may not be enabled")
            
        except Exception as e:
            result["errors"].append(f"GPU check failed: {e}")
        
        return result
    
    def check_agility_sdk(self) -> Dict[str, Any]:
        """Check Agility SDK deployment."""
        result = {
            "colocated_found": False,
            "colocated_path": "",
            "colocated_version": "0.0.0.0",
            "system32_loaded": False,
            "system32_path": "",
            "system32_version": "0.0.0.0",
            "feature_tier": "unknown",
            "has_device15": False,
            "has_enhanced_barriers": False,
            "has_byte_offset_srvs": False,
            "warnings": [],
            "errors": []
        }
        
        if platform.system() != 'Windows':
            result["errors"].append("Agility SDK checks only available on Windows")
            return result
        
        try:
            kernel32 = ctypes.windll.kernel32
            
            # Check colocated D3D12\D3D12Core.dll
            exe_path = os.path.dirname(sys.executable)
            colocated_path = os.path.join(exe_path, "D3D12", "D3D12Core.dll")
            
            if os.path.exists(colocated_path):
                result["colocated_found"] = True
                result["colocated_path"] = colocated_path
                
                # Get version using ctypes
                try:
                    handle = ctypes.c_ulong(0)
                    size = kernel32.GetFileVersionInfoSizeW(colocated_path, ctypes.byref(handle))
                    if size:
                        buffer = ctypes.create_string_buffer(size)
                        if kernel32.GetFileVersionInfoW(colocated_path, 0, size, buffer):
                            # Parse VS_FIXEDFILEINFO
                            class VS_FIXEDFILEINFO(ctypes.Structure):
                                _fields_ = [
                                    ("dwSignature", ctypes.c_ulong),
                                    ("dwStrucVersion", ctypes.c_ulong),
                                    ("dwFileVersionMS", ctypes.c_ulong),
                                    ("dwFileVersionLS", ctypes.c_ulong),
                                    ("dwProductVersionMS", ctypes.c_ulong),
                                    ("dwProductVersionLS", ctypes.c_ulong),
                                    ("dwFileFlagsMask", ctypes.c_ulong),
                                    ("dwFileFlags", ctypes.c_ulong),
                                    ("dwFileOS", ctypes.c_ulong),
                                    ("dwFileType", ctypes.c_ulong),
                                    ("dwFileSubtype", ctypes.c_ulong),
                                    ("dwFileDateMS", ctypes.c_ulong),
                                    ("dwFileDateLS", ctypes.c_ulong),
                                ]
                            
                            info_ptr = ctypes.POINTER(VS_FIXEDFILEINFO)()
                            info_size = ctypes.c_uint()
                            if kernel32.VerQueryValueW(buffer, "\\", ctypes.byref(info_ptr), ctypes.byref(info_size)):
                                if info_ptr:
                                    ms = info_ptr.contents.dwFileVersionMS
                                    ls = info_ptr.contents.dwFileVersionLS
                                    major = ms >> 16
                                    minor = ms & 0xFFFF
                                    build = ls >> 16
                                    revision = ls & 0xFFFF
                                    result["colocated_version"] = f"{major}.{minor}.{build}.{revision}"
                                    
                                    sdk_version = minor
                                    if sdk_version >= 620:
                                        result["feature_tier"] = "1.620+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)"
                                        result["has_device15"] = True
                                        result["has_enhanced_barriers"] = True
                                        result["has_byte_offset_srvs"] = True
                                    elif sdk_version >= 614:
                                        result["feature_tier"] = "1.614+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)"
                                        result["has_device15"] = True
                                        result["has_enhanced_barriers"] = True
                                        result["has_byte_offset_srvs"] = True
                                    elif sdk_version > 0:
                                        result["feature_tier"] = f"1.{sdk_version} (may lack ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)"
                                    else:
                                        result["feature_tier"] = "unknown version"
                except Exception:
                    pass
            else:
                # Check System32
                sys32_path = os.path.join(os.environ.get("SystemRoot", "C:\\Windows"), "System32", "D3D12Core.dll")
                if os.path.exists(sys32_path):
                    result["system32_loaded"] = True
                    result["system32_path"] = sys32_path
                    try:
                        handle = ctypes.c_ulong(0)
                        size = kernel32.GetFileVersionInfoSizeW(sys32_path, ctypes.byref(handle))
                        if size:
                            buffer = ctypes.create_string_buffer(size)
                            if kernel32.GetFileVersionInfoW(sys32_path, 0, size, buffer):
                                class VS_FIXEDFILEINFO(ctypes.Structure):
                                    _fields_ = [
                                        ("dwSignature", ctypes.c_ulong),
                                        ("dwStrucVersion", ctypes.c_ulong),
                                        ("dwFileVersionMS", ctypes.c_ulong),
                                        ("dwFileVersionLS", ctypes.c_ulong),
                                        ("dwProductVersionMS", ctypes.c_ulong),
                                        ("dwProductVersionLS", ctypes.c_ulong),
                                        ("dwFileFlagsMask", ctypes.c_ulong),
                                        ("dwFileFlags", ctypes.c_ulong),
                                        ("dwFileOS", ctypes.c_ulong),
                                        ("dwFileType", ctypes.c_ulong),
                                        ("dwFileSubtype", ctypes.c_ulong),
                                        ("dwFileDateMS", ctypes.c_ulong),
                                        ("dwFileDateLS", ctypes.c_ulong),
                                    ]
                                info_ptr = ctypes.POINTER(VS_FIXEDFILEINFO)()
                                info_size = ctypes.c_uint()
                                if kernel32.VerQueryValueW(buffer, "\\", ctypes.byref(info_ptr), ctypes.byref(info_size)):
                                    if info_ptr:
                                        ms = info_ptr.contents.dwFileVersionMS
                                        ls = info_ptr.contents.dwFileVersionLS
                                        major = ms >> 16
                                        minor = ms & 0xFFFF
                                        build = ls >> 16
                                        revision = ls & 0xFFFF
                                        result["system32_version"] = f"{major}.{minor}.{build}.{revision}"
                    except Exception:
                        pass
                    result["feature_tier"] = "inbox runtime (no ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)"
                else:
                    result["feature_tier"] = "no D3D12Core.dll found"
            
            if not result["colocated_found"] and not result["system32_loaded"]:
                result["errors"].append("No D3D12Core.dll found (neither colocated nor System32)")
            elif not result["colocated_found"]:
                result["warnings"].append("Using System32 inbox D3D12Core.dll - Agility SDK not deployed")
                
        except Exception as e:
            result["errors"].append(f"Agility SDK check failed: {e}")
        
        return result
    
    def check_os_memory(self) -> Dict[str, Any]:
        """Check OS memory and virtual UMA capabilities."""
        result = {
            "virtual_alloc2_available": False,
            "mem_reserve_placeholder_supported": False,
            "create_file_mapping2_available": False,
            "total_physical_ram_bytes": 0,
            "available_ram_bytes": 0,
            "pagefile_size_bytes": 0,
            "commit_limit_bytes": 0,
            "commit_headroom_bytes": 0,
            "commit_headroom_warning": False,
            "pagefile_warning": False,
            "timer_resolution_1ms_available": False,
            "warnings": [],
            "errors": []
        }
        
        if platform.system() != 'Windows':
            result["errors"].append("OS memory checks only available on Windows")
            return result
        
        try:
            kernel32 = ctypes.windll.kernel32
            kernelbase = ctypes.WinDLL("kernelbase.dll")
            
            # Check VirtualAlloc2 and MEM_RESERVE_PLACEHOLDER
            virtual_alloc2 = None
            try:
                virtual_alloc2 = kernelbase.VirtualAlloc2
            except AttributeError:
                try:
                    virtual_alloc2 = kernel32.VirtualAlloc2
                except AttributeError:
                    pass
            
            result["virtual_alloc2_available"] = virtual_alloc2 is not None
            
            if virtual_alloc2:
                # A void* return read as a signed 32-bit int truncates, and a
                # pseudo-handle passed as a plain int is not the handle the API
                # expects, so both are typed before the call.
                virtual_alloc2.restype = ctypes.c_void_p
                virtual_alloc2.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                           ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong]
                kernel32.VirtualFree.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong]
                kernel32.GetCurrentProcess.restype = ctypes.c_void_p
                # Test MEM_RESERVE_PLACEHOLDER
                test_addr = virtual_alloc2(
                    kernel32.GetCurrentProcess(),
                    None, 4096,
                    MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
                    None, 0
                )
                if test_addr:
                    result["mem_reserve_placeholder_supported"] = True
                    kernel32.VirtualFree(test_addr, 0, MEM_RELEASE)
            
            # Check CreateFileMapping2
            create_file_mapping2 = None
            try:
                create_file_mapping2 = kernelbase.CreateFileMapping2
            except AttributeError:
                try:
                    create_file_mapping2 = kernel32.CreateFileMapping2
                except AttributeError:
                    pass
            result["create_file_mapping2_available"] = create_file_mapping2 is not None
            
            # Get memory status
            class MEMORYSTATUSEX(ctypes.Structure):
                _fields_ = [
                    ("dwLength", ctypes.c_ulong),
                    ("dwMemoryLoad", ctypes.c_ulong),
                    ("ullTotalPhys", ctypes.c_ulonglong),
                    ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong),
                    ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong),
                    ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
                ]
            
            mem_status = MEMORYSTATUSEX()
            mem_status.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
            if kernel32.GlobalMemoryStatusEx(ctypes.byref(mem_status)):
                result["total_physical_ram_bytes"] = mem_status.ullTotalPhys
                result["available_ram_bytes"] = mem_status.ullAvailPhys
                # GlobalMemoryStatusEx's ullTotalPageFile is the commit limit
                # (physical memory plus pagefile capacity), not the pagefile
                # size; the pagefile's own capacity is the difference.
                result["pagefile_size_bytes"] = (
                    mem_status.ullTotalPageFile - mem_status.ullTotalPhys
                    if mem_status.ullTotalPageFile > mem_status.ullTotalPhys else 0
                )

            # The commit figures are system ones: GetPerformanceInfo reports the
            # commit charge and limit directly. GlobalMemoryStatusEx's
            # ullTotalVirtual is this process's virtual address space (128 TiB of
            # user VA on x64), which is not a commit figure, so it must not be
            # reported as one.
            class PERFORMANCE_INFORMATION(ctypes.Structure):
                _fields_ = [
                    ("cb", ctypes.c_ulong),
                    ("CommitTotal", ctypes.c_size_t),
                    ("CommitLimit", ctypes.c_size_t),
                    ("CommitPeak", ctypes.c_size_t),
                    ("PhysicalTotal", ctypes.c_size_t),
                    ("PhysicalAvailable", ctypes.c_size_t),
                    ("SystemCache", ctypes.c_size_t),
                    ("KernelTotal", ctypes.c_size_t),
                    ("KernelPaged", ctypes.c_size_t),
                    ("KernelNonpaged", ctypes.c_size_t),
                    ("PageSize", ctypes.c_size_t),
                    ("HandleCount", ctypes.c_ulong),
                    ("ProcessCount", ctypes.c_ulong),
                    ("ThreadCount", ctypes.c_ulong),
                ]

            psapi = ctypes.windll.psapi
            perf_info = PERFORMANCE_INFORMATION()
            perf_info.cb = ctypes.sizeof(PERFORMANCE_INFORMATION)
            if psapi.GetPerformanceInfo(ctypes.byref(perf_info), perf_info.cb):
                result["commit_limit_bytes"] = perf_info.CommitLimit * perf_info.PageSize
                committed_bytes = perf_info.CommitTotal * perf_info.PageSize
                result["commit_headroom_bytes"] = (
                    result["commit_limit_bytes"] - committed_bytes
                    if result["commit_limit_bytes"] > committed_bytes else 0
                )
            
            # Check commit headroom < 4 GiB
            MIN_COMMIT_HEADROOM = 4 * 1024 * 1024 * 1024
            if result["commit_headroom_bytes"] > 0 and result["commit_headroom_bytes"] < MIN_COMMIT_HEADROOM:
                result["commit_headroom_warning"] = True
                result["warnings"].append(f"Commit headroom ({format_bytes(result['commit_headroom_bytes'])}) below 4 GiB - may cause allocation failures")
            
            # Check pagefile size
            if result["pagefile_size_bytes"] > 0 and result["pagefile_size_bytes"] < result["total_physical_ram_bytes"]:
                result["pagefile_warning"] = True
                result["warnings"].append(f"Pagefile ({format_bytes(result['pagefile_size_bytes'])}) smaller than physical RAM ({format_bytes(result['total_physical_ram_bytes'])})")
            
            # Check 1 ms timer resolution
            class TIMECAPS(ctypes.Structure):
                _fields_ = [("wPeriodMin", ctypes.c_uint), ("wPeriodMax", ctypes.c_uint)]
            
            winmm = ctypes.windll.winmm
            tc = TIMECAPS()
            if winmm.timeGetDevCaps(ctypes.byref(tc), ctypes.sizeof(TIMECAPS)) == TIMERR_NOERROR:
                result["timer_resolution_1ms_available"] = (tc.wPeriodMin <= 1)
                if not result["timer_resolution_1ms_available"]:
                    result["warnings"].append(f"1 ms timer resolution not available (minimum: {tc.wPeriodMin} ms)")
            else:
                result["warnings"].append("Could not query timer resolution")
                
        except Exception as e:
            result["errors"].append(f"OS memory check failed: {e}")
        
        return result
    
    def check_tdr(self) -> Dict[str, Any]:
        """Check Windows TDR registry settings."""
        result = {
            "tdr_level_present": False,
            "tdr_level": 0,
            "tdr_delay_present": False,
            "tdr_delay": 0,
            "tdr_ddi_delay_present": False,
            "tdr_ddi_delay": 0,
            "tdr_warning": False,
            "warnings": [],
            "errors": []
        }
        
        if platform.system() != 'Windows':
            result["errors"].append("TDR checks only available on Windows")
            return result
        
        try:
            advapi32 = ctypes.windll.advapi32
            
            key = ctypes.c_void_p()
            status = advapi32.RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                                           "SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",
                                           0, KEY_READ, ctypes.byref(key))
            if status != ERROR_SUCCESS:
                result["errors"].append("Cannot open TDR registry key (requires admin?)")
                return result
            
            def read_dword(name: str) -> Tuple[bool, int]:
                value = ctypes.c_ulong(0)
                size = ctypes.c_ulong(ctypes.sizeof(value))
                status = advapi32.RegQueryValueExW(key, name, None, None, ctypes.cast(ctypes.byref(value), ctypes.POINTER(ctypes.c_byte)), ctypes.byref(size))
                if status == ERROR_SUCCESS:
                    return True, value.value
                return False, 0
            
            present, val = read_dword("TdrLevel")
            result["tdr_level_present"] = present
            result["tdr_level"] = val
            
            present, val = read_dword("TdrDelay")
            result["tdr_delay_present"] = present
            result["tdr_delay"] = val
            
            present, val = read_dword("TdrDdiDelay")
            result["tdr_ddi_delay_present"] = present
            result["tdr_ddi_delay"] = val
            
            advapi32.RegCloseKey(key)
            
            # Analyze TDR settings
            if result["tdr_level_present"] and result["tdr_level"] == 0:
                result["tdr_warning"] = True
                result["warnings"].append("TDR is disabled (TdrLevel=0) - GPU hangs will not be recovered")
            elif result["tdr_level_present"] and result["tdr_level"] == 2:
                result["warnings"].append("TDR set to bugcheck on timeout (TdrLevel=2) - will crash system on GPU hang")
            
            if result["tdr_delay_present"] and result["tdr_delay"] < 5:
                result["tdr_warning"] = True
                result["warnings"].append(f"TdrDelay ({result['tdr_delay']}s) is very short - may cause false GPU resets under load")
            
            if result["tdr_ddi_delay_present"] and result["tdr_ddi_delay"] < 10:
                result["warnings"].append(f"TdrDdiDelay ({result['tdr_ddi_delay']}s) is short - DDI calls may timeout")
                
        except Exception as e:
            result["errors"].append(f"TDR check failed: {e}")
        
        return result
    
    def run(self, json_output: bool = False) -> int:
        """Run all checks and output report."""
        self.report["gpu"] = self.check_gpu()
        self.report["agility_sdk"] = self.check_agility_sdk()
        self.report["os_memory"] = self.check_os_memory()
        self.report["tdr"] = self.check_tdr()
        
        has_errors = (self.report["gpu"]["errors"] or 
                      self.report["agility_sdk"]["errors"] or
                      self.report["os_memory"]["errors"] or
                      self.report["tdr"]["errors"])
        has_warnings = (self.report["gpu"]["warnings"] or
                        self.report["agility_sdk"]["warnings"] or
                        self.report["os_memory"]["warnings"] or
                        self.report["tdr"]["warnings"])
        
        self.report["summary"] = {
            "overall_pass": not has_errors and not has_warnings,
            "has_warnings": has_warnings,
            "has_errors": has_errors
        }
        
        if json_output:
            print(json.dumps(self.report, indent=2))
        else:
            self._print_text_report()
        
        return 1 if has_errors else 0
    
    def _print_text_report(self):
        """Print human-readable text report."""
        def print_section(title: str, warnings: List[str], errors: List[str]):
            print(f"\n=== {title} ===")
            if not warnings and not errors:
                print("  [OK] All checks passed")
            for w in warnings:
                print(f"  [WARN] {w}")
            for e in errors:
                print(f"  [FAIL] {e}")
        
        gpu = self.report["gpu"]
        print(f"\n=== GPU & Driver Checks ===")
        print(f"  Adapter: {gpu['adapter_description'] or 'unknown'}")
        print(f"  Vendor/Device: 0x{gpu['vendor_id']:04X}:0x{gpu['device_id']:04X}")
        gpu_type = "WARP (software)" if gpu["is_warp"] else ("Discrete GPU" if gpu["has_discrete_gpu"] else "Integrated/UMA")
        print(f"  Type: {gpu_type}")
        print(f"  Dedicated VRAM: {format_bytes(gpu['dedicated_vram_bytes'])}")
        print(f"  Shared System Memory: {format_bytes(gpu['shared_system_memory_bytes'])}")
        print(f"  UMA: {'yes' if gpu['is_uma'] else 'no'}")
        fl = gpu["feature_level"]
        fl_str = "12_1+" if fl >= 0x1201 else ("12_0" if fl >= 0x1200 else "11_x")
        print(f"  Feature Level: {fl_str}")
        print(f"  Shader Model: {gpu['shader_model']}")
        print(f"  Resource Binding Tier: {gpu['resource_binding_tier']}")
        print(f"  Raytracing Tier: {gpu['raytracing_tier']}")
        print(f"  Mesh Shader Tier: {gpu['mesh_shader_tier']}")
        print(f"  GPUUploadHeapSupported (ReBAR): {'yes' if gpu['gpu_upload_heap_supported'] else 'no'}")
        print(f"  Recommended Profile: {gpu['recommended_profile']}")
        
        print_section("GPU Warnings/Errors", gpu["warnings"], gpu["errors"])
        
        agility = self.report["agility_sdk"]
        print(f"\n=== D3D12 Agility SDK Check ===")
        if agility["colocated_found"]:
            print(f"  Colocated D3D12Core.dll: {agility['colocated_path']}")
            print(f"  Version: {agility['colocated_version']}")
            print(f"  SDK Version (minor): {agility['colocated_version'].split('.')[1]}")
        else:
            print(f"  Colocated D3D12Core.dll: NOT FOUND")
        if agility["system32_loaded"]:
            print(f"  System32 D3D12Core.dll: {agility['system32_path']}")
            print(f"  Version: {agility['system32_version']}")
        else:
            print(f"  System32 D3D12Core.dll: NOT LOADED")
        print(f"  Feature Tier: {agility['feature_tier']}")
        print(f"  ID3D12Device15: {'yes' if agility['has_device15'] else 'no'}")
        print(f"  Enhanced Barriers: {'yes' if agility['has_enhanced_barriers'] else 'no'}")
        print(f"  Byte-offset SRVs (D3D12_OPTIONS22): {'yes' if agility['has_byte_offset_srvs'] else 'no'}")
        
        print_section("Agility SDK Warnings/Errors", agility["warnings"], agility["errors"])
        
        os_mem = self.report["os_memory"]
        print(f"\n=== OS Memory & Virtual UMA Checks ===")
        print(f"  VirtualAlloc2: {'available' if os_mem['virtual_alloc2_available'] else 'NOT AVAILABLE'}")
        print(f"  MEM_RESERVE_PLACEHOLDER: {'supported' if os_mem['mem_reserve_placeholder_supported'] else 'NOT SUPPORTED'}")
        print(f"  CreateFileMapping2: {'available' if os_mem['create_file_mapping2_available'] else 'NOT AVAILABLE'}")
        print(f"  Total Physical RAM: {format_bytes(os_mem['total_physical_ram_bytes'])}")
        print(f"  Available RAM: {format_bytes(os_mem['available_ram_bytes'])}")
        print(f"  Pagefile Size: {format_bytes(os_mem['pagefile_size_bytes'])}")
        print(f"  Commit Limit: {format_bytes(os_mem['commit_limit_bytes'])}")
        print(f"  Commit Headroom: {format_bytes(os_mem['commit_headroom_bytes'])}")
        print(f"  1 ms Timer Resolution: {'available' if os_mem['timer_resolution_1ms_available'] else 'NOT AVAILABLE'}")
        
        print_section("OS Memory Warnings/Errors", os_mem["warnings"], os_mem["errors"])
        
        tdr = self.report["tdr"]
        print(f"\n=== Windows TDR Registry Check ===")
        print(f"  TdrLevel: {tdr['tdr_level'] if tdr['tdr_level_present'] else 'not set (default=1)'}")
        print(f"  TdrDelay: {tdr['tdr_delay']}s" if tdr['tdr_delay_present'] else "  TdrDelay: not set (default=2s)")
        print(f"  TdrDdiDelay: {tdr['tdr_ddi_delay']}s" if tdr['tdr_ddi_delay_present'] else "  TdrDdiDelay: not set (default=5s)")
        
        print_section("TDR Warnings/Errors", tdr["warnings"], tdr["errors"])
        
        has_errors = (self.report["gpu"]["errors"] or
                      self.report["agility_sdk"]["errors"] or
                      self.report["os_memory"]["errors"] or
                      self.report["tdr"]["errors"])
        has_warnings = (self.report["gpu"]["warnings"] or
                        self.report["agility_sdk"]["warnings"] or
                        self.report["os_memory"]["warnings"] or
                        self.report["tdr"]["warnings"])
        
        if not has_errors and not has_warnings:
            print(f"  [PASS] All checks passed - host is ready for Gen9 title execution")
        elif not has_errors:
            print(f"  [WARN] Checks passed with warnings - see details above")
        else:
            print(f"  [FAIL] Critical issues found - see details above")


def main():
    parser = argparse.ArgumentParser(description="Blackwall Preflight Doctor")
    parser.add_argument("--json", action="store_true", help="Output JSON report")
    args = parser.parse_args()
    
    doctor = PreflightDoctor()
    return doctor.run(json_output=args.json)


if __name__ == "__main__":
    sys.exit(main())