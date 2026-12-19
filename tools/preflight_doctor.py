#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Preflight Doctor - host environment readiness checks for Gen9 title execution.

Standalone mirror of the built-in doctor (blackwall --doctor --json,
src/runtime/preflight_doctor.cpp). It emits the same blackwall.doctor/1 JSON
member shape, uses the same section names, units and warning thresholds, and
can consume an existing native report through --native-json or --prefer-native.

This script performs zero-dependency host checks for:
- GPU & Driver: DXGI adapter enumeration and D3D12 capability probes through COM vtable calls
- Agility SDK: Colocated D3D12\\D3D12Core.dll against the System32 runtime capabilities
- OS Memory/UMA: VirtualAlloc2, CreateFileMapping2, RAM/pagefile/commit, timer resolution
- Windows TDR: Registry settings (TdrLevel, TdrDelay, TdrDdiDelay)

Usage:
    python tools/preflight_doctor.py [--json] [--native-json FILE] [--prefer-native]
"""

import argparse
import json
import os
import platform
import subprocess
import sys
import uuid
import ctypes
import ctypes.wintypes
from typing import Dict, List, Any, Optional, Tuple

DOCTOR_SCHEMA = "blackwall.doctor/1"
DOCTOR_NON_WINDOWS_ERROR = "Preflight doctor only available on Windows"
DOCTOR_REFUSED_EXIT = 2

# D3D_FEATURE_LEVEL values from d3dcommon.h.
D3D_FEATURE_LEVEL_12_2 = 0xC200
D3D_FEATURE_LEVEL_12_1 = 0xC100
D3D_FEATURE_LEVEL_12_0 = 0xC000
D3D_FEATURE_LEVEL_11_1 = 0xB100
D3D_FEATURE_LEVEL_11_0 = 0xB000

# D3D12_FEATURE values from d3d12.h.
D3D12_FEATURE_D3D12_OPTIONS = 0
D3D12_FEATURE_SHADER_MODEL = 7
D3D12_FEATURE_D3D12_OPTIONS5 = 27
D3D12_FEATURE_D3D12_OPTIONS7 = 32
D3D12_FEATURE_D3D12_OPTIONS22 = 65

# Gen9 minimums checked by the native doctor.
GEN9_MIN_SHADER_MODEL = 0x66
GEN9_MIN_RESOURCE_BINDING_TIER = 3
GEN9_MIN_RAYTRACING_TIER = 11
GEN9_MIN_MESH_SHADER_TIER = 1

# Interface identifiers (Windows SDK MIDL_INTERFACE values).
IID_IDXGIFACTORY6 = "c1b6694f-ff09-44a9-b03c-77900a0a1d17"
IID_ID3D12DEVICE = "189819f1-1db6-4b57-be54-1821339b85f7"

DOCTOR_SECTION_MEMBERS = {
    "gpu": (
        "has_discrete_gpu", "is_warp", "adapter_description", "vendor_id",
        "device_id", "dedicated_vram_bytes", "shared_system_memory_bytes",
        "is_uma", "feature_level", "shader_model", "resource_binding_tier",
        "raytracing_tier", "mesh_shader_tier", "gpu_upload_heap_supported",
        "recommended_profile", "warnings", "errors",
    ),
    "agility_sdk": (
        "colocated_found", "colocated_path", "colocated_version",
        "system32_loaded", "system32_path", "system32_version", "feature_tier",
        "has_device15", "has_enhanced_barriers", "has_byte_offset_srvs",
        "warnings", "errors",
    ),
    "os_memory": (
        "virtual_alloc2_available", "mem_reserve_placeholder_supported",
        "create_file_mapping2_available", "total_physical_ram_bytes",
        "available_ram_bytes", "pagefile_size_bytes", "commit_limit_bytes",
        "commit_headroom_bytes", "commit_headroom_warning", "pagefile_warning",
        "timer_resolution_1ms_available", "warnings", "errors",
    ),
    "tdr": (
        "tdr_level_present", "tdr_level", "tdr_delay_present", "tdr_delay",
        "tdr_ddi_delay_present", "tdr_ddi_delay", "tdr_warning", "warnings",
        "errors",
    ),
    "summary": ("overall_pass", "has_warnings", "has_errors"),
}

# Windows constants
if platform.system() == 'Windows':
    # DXGI
    DXGI_ADAPTER_FLAG_SOFTWARE = 0x1
    DXGI_ERROR_NOT_FOUND = 0x887A0002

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


class GUID(ctypes.Structure):
    _fields_ = [
        ("Data1", ctypes.c_uint32),
        ("Data2", ctypes.c_uint16),
        ("Data3", ctypes.c_uint16),
        ("Data4", ctypes.c_ubyte * 8),
    ]

    @classmethod
    def from_string(cls, text: str) -> "GUID":
        return cls.from_buffer_copy(uuid.UUID(text).bytes_le)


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
        ("Flags", ctypes.c_uint),
    ]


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


class DoctorReportError(ValueError):
    """The doctor report is malformed or carries an unknown or missing schema tag."""


def validate_doctor_report(document: Any) -> Dict[str, Any]:
    """Checks a blackwall.doctor/1 document; raises DoctorReportError naming the refusal."""
    if not isinstance(document, dict):
        raise DoctorReportError("doctor report refused: top level is not a JSON object")
    tag = document.get("schema")
    if tag != DOCTOR_SCHEMA:
        shown = "missing" if tag is None else json.dumps(tag)
        raise DoctorReportError(
            "doctor report refused: unknown schema tag %s (expected %s)" % (shown, DOCTOR_SCHEMA)
        )
    if next(iter(document)) != "schema":
        raise DoctorReportError("doctor report refused: schema is not the first top-level member")
    if set(document) == {"schema", "error"}:
        return document
    for section, members in DOCTOR_SECTION_MEMBERS.items():
        if section not in document:
            raise DoctorReportError("doctor report refused: missing section %s" % section)
        body = document[section]
        if not isinstance(body, dict):
            raise DoctorReportError("doctor report refused: section %s is not a JSON object" % section)
        missing = [member for member in members if member not in body]
        if missing:
            raise DoctorReportError(
                "doctor report refused: section %s is missing members %s" % (section, ", ".join(missing))
            )
    return document


def parse_doctor_report_json(text: str) -> Dict[str, Any]:
    """Parses and validates a blackwall.doctor/1 JSON document."""
    try:
        document = json.loads(text)
    except ValueError as exc:
        raise DoctorReportError("doctor report refused: invalid JSON (%s)" % exc)
    return validate_doctor_report(document)


def com_method(interface: ctypes.c_void_p, index: int, restype: Any, argtypes: List[Any]) -> Any:
    """Resolves a COM vtable slot (0-based) into a callable whose first argument is This."""
    if not interface:
        raise ValueError("null COM interface pointer at vtable slot %d" % index)
    vtable = ctypes.cast(interface, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
    address = vtable[index]
    if not address:
        raise ValueError("null COM vtable entry at slot %d" % index)
    prototype = ctypes.WINFUNCTYPE(restype, ctypes.c_void_p, *argtypes)
    return prototype(address)


def format_hresult(hr: int) -> str:
    return "HRESULT 0x%08X" % (hr & 0xFFFFFFFF)


def interpret_probe_result(hr: int, label: str, errors: List[str]) -> bool:
    """Answers True on S_OK; records a named error for any other HRESULT."""
    if hr == 0:
        return True
    errors.append("CheckFeatureSupport(%s) failed: %s" % (label, format_hresult(hr)))
    return False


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


def format_version(parts: Optional[Tuple[int, int, int, int]]) -> str:
    if not parts:
        return "0.0.0.0"
    return "%d.%d.%d.%d" % parts


def read_file_version(path: str) -> Optional[Tuple[int, int, int, int]]:
    """Reads VS_FIXEDFILEINFO from a PE file; answers None when the resource is absent."""
    version = ctypes.WinDLL("version")
    version.GetFileVersionInfoSizeW.restype = ctypes.c_uint
    version.GetFileVersionInfoSizeW.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_ulong)]
    version.GetFileVersionInfoW.restype = ctypes.c_int
    version.GetFileVersionInfoW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p]
    version.VerQueryValueW.restype = ctypes.c_int
    version.VerQueryValueW.argtypes = [
        ctypes.c_void_p, ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_uint)
    ]
    handle = ctypes.c_ulong(0)
    size = version.GetFileVersionInfoSizeW(path, ctypes.byref(handle))
    if not size:
        return None
    buffer = ctypes.create_string_buffer(size)
    if not version.GetFileVersionInfoW(path, 0, size, buffer):
        return None
    info_ptr = ctypes.c_void_p()
    info_len = ctypes.c_uint()
    if not version.VerQueryValueW(buffer, "\\", ctypes.byref(info_ptr), ctypes.byref(info_len)):
        return None
    if not info_ptr:
        return None
    info = ctypes.cast(info_ptr, ctypes.POINTER(VS_FIXEDFILEINFO)).contents
    ms = info.dwFileVersionMS
    ls = info.dwFileVersionLS
    return ((ms >> 16) & 0xFFFF, ms & 0xFFFF, (ls >> 16) & 0xFFFF, ls & 0xFFFF)


def find_system32_d3d12core() -> str:
    """Mirrors the native check: loaded D3D12Core.dll first, else System32 loaded as a datafile."""
    kernel32 = ctypes.WinDLL("kernel32")
    kernel32.GetModuleHandleW.restype = ctypes.c_void_p
    kernel32.GetModuleHandleW.argtypes = [ctypes.c_wchar_p]
    kernel32.GetModuleFileNameW.restype = ctypes.c_uint
    kernel32.GetModuleFileNameW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_uint]
    kernel32.GetSystemDirectoryW.restype = ctypes.c_uint
    kernel32.GetSystemDirectoryW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint]
    kernel32.LoadLibraryExW.restype = ctypes.c_void_p
    kernel32.LoadLibraryExW.argtypes = [ctypes.c_wchar_p, ctypes.c_void_p, ctypes.c_uint]

    module = kernel32.GetModuleHandleW("D3D12Core.dll")
    if module:
        path = ctypes.create_unicode_buffer(520)
        if kernel32.GetModuleFileNameW(module, path, 520):
            return path.value
    sys_dir = ctypes.create_unicode_buffer(520)
    if not kernel32.GetSystemDirectoryW(sys_dir, 520):
        return ""
    path = os.path.join(sys_dir.value, "D3D12Core.dll")
    LOAD_LIBRARY_AS_DATAFILE = 0x00000002
    if not os.path.isfile(path):
        return ""
    handle = kernel32.LoadLibraryExW(path, None, LOAD_LIBRARY_AS_DATAFILE)
    if not handle:
        return ""
    return path


def feature_support(device: ctypes.c_void_p, feature: int, data: Any, size: int) -> int:
    """ID3D12Device::CheckFeatureSupport at vtable slot 13."""
    method = com_method(device, 13, ctypes.c_long, [ctypes.c_int, ctypes.c_void_p, ctypes.c_uint])
    return method(device, feature, ctypes.cast(data, ctypes.c_void_p), size)


def probe_shader_model(device: ctypes.c_void_p, errors: List[str]) -> int:
    """Highest shader model the driver answered; records a named error when unanswerable."""
    last_hr = None
    for model in (0x69, 0x68, 0x67, 0x66, 0x65, 0x64, 0x63, 0x62, 0x61, 0x60, 0x51):
        supported = ctypes.c_int(model)
        try:
            hr = feature_support(device, D3D12_FEATURE_SHADER_MODEL, ctypes.byref(supported), ctypes.sizeof(supported))
        except (OSError, ValueError) as exc:
            errors.append("CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL) failed: %s" % exc)
            return 0
        last_hr = hr
        if hr == 0:
            return supported.value
    errors.append(
        "CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL) failed: %s"
        % (format_hresult(last_hr) if last_hr is not None else "no supported shader model")
    )
    return 0


def probe_options_value(device: ctypes.c_void_p, feature: int, size: int, offset: int,
                        label: str, errors: List[str]) -> int:
    """Reads one 32-bit tier member from a D3D12 options struct; 0 on a named probe failure."""
    buffer = ctypes.create_string_buffer(size)
    try:
        hr = feature_support(device, feature, buffer, size)
    except (OSError, ValueError) as exc:
        errors.append("CheckFeatureSupport(%s) failed: %s" % (label, exc))
        return 0
    if not interpret_probe_result(hr, label, errors):
        return 0
    return int.from_bytes(buffer.raw[offset:offset + 4], "little")


def probe_create_byte_offset_views(device: ctypes.c_void_p) -> bool:
    """D3D12_OPTIONS22 byte-offset views probe (ReBAR indicator), as in the native doctor."""
    for size in (16, 24, 32, 48, 64):
        buffer = ctypes.create_string_buffer(size)
        try:
            hr = feature_support(device, D3D12_FEATURE_D3D12_OPTIONS22, buffer, size)
        except (OSError, ValueError):
            return False
        if hr != 0:
            continue
        return int.from_bytes(buffer.raw[4:8], "little") != 0
    return False


def find_built_runner(repo_root: Optional[str] = None) -> Optional[str]:
    """Answers the standard build output paths of the runner, or None when no build exists."""
    if repo_root is None:
        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    candidates = [
        os.path.join(repo_root, "build", "blackwall.exe"),
        os.path.join(repo_root, "build", "Release", "blackwall.exe"),
        os.path.join(repo_root, "build", "blackwall"),
    ]
    for candidate in candidates:
        if os.path.isfile(candidate):
            return candidate
    return None


def run_native_doctor_json(runner_path: str) -> Dict[str, Any]:
    """Runs blackwall --doctor --json and returns the validated report."""
    try:
        result = subprocess.run(
            [runner_path, "--doctor", "--json"],
            capture_output=True,
            text=True,
            timeout=120,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise DoctorReportError("native doctor refused: could not run %s (%s)" % (runner_path, exc))
    if result.returncode not in (0, 1):
        raise DoctorReportError(
            "native doctor refused: %s exited with %d" % (runner_path, result.returncode)
        )
    return parse_doctor_report_json(result.stdout)


class PreflightDoctor:
    def __init__(self, runner_dir: Optional[str] = None):
        self.runner_dir = runner_dir or os.path.dirname(os.path.abspath(__file__))
        self.report = {
            "gpu": {},
            "agility_sdk": {},
            "os_memory": {},
            "tdr": {},
            "summary": {}
        }

    def check_gpu(self) -> Dict[str, Any]:
        """Check GPU and driver capabilities via DXGI and D3D12 COM vtable calls."""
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

        errors = result["errors"]
        warnings = result["warnings"]
        try:
            dxgi = ctypes.WinDLL("dxgi")
            d3d12 = ctypes.WinDLL("d3d12")

            dxgi.CreateDXGIFactory2.restype = ctypes.c_long
            dxgi.CreateDXGIFactory2.argtypes = [
                ctypes.c_uint, ctypes.POINTER(GUID), ctypes.POINTER(ctypes.c_void_p)
            ]
            factory = ctypes.c_void_p()
            iid_factory6 = GUID.from_string(IID_IDXGIFACTORY6)
            hr = dxgi.CreateDXGIFactory2(0, ctypes.byref(iid_factory6), ctypes.byref(factory))
            if hr != 0 or not factory:
                errors.append("Failed to create DXGI factory")
                return result

            # IDXGIFactory1::EnumAdapters1 is vtable slot 12, Release is slot 2.
            enum_adapters1 = com_method(
                factory, 12, ctypes.c_long, [ctypes.c_uint, ctypes.POINTER(ctypes.c_void_p)]
            )
            release_factory = com_method(factory, 2, ctypes.c_ulong, [])

            found_discrete = False
            for i in range(100):
                adapter = ctypes.c_void_p()
                hr = enum_adapters1(factory, i, ctypes.byref(adapter))
                if hr == DXGI_ERROR_NOT_FOUND:
                    break
                if hr != 0 or not adapter:
                    continue

                desc = DXGI_ADAPTER_DESC1()
                # IDXGIAdapter1::GetDesc1 is vtable slot 10, Release is slot 2.
                get_desc1 = com_method(adapter, 10, ctypes.c_long, [ctypes.POINTER(DXGI_ADAPTER_DESC1)])
                hr = get_desc1(adapter, ctypes.byref(desc))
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

                com_method(adapter, 2, ctypes.c_ulong, [])(adapter)

            release_factory(factory)

            if not result["has_discrete_gpu"] and not result["is_warp"]:
                errors.append("No GPU adapter found")
                return result

            if result["is_warp"]:
                warnings.append("Running on WARP software adapter - not suitable for production")

            # Recommend Series X vs Series S profile based on VRAM
            if result["dedicated_vram_bytes"] >= 16 * 1024 * 1024 * 1024:
                result["recommended_profile"] = "Series X"
            elif result["dedicated_vram_bytes"] >= 8 * 1024 * 1024 * 1024:
                result["recommended_profile"] = "Series X (8 GiB VRAM - reduced)"
            else:
                result["recommended_profile"] = "Series S"
                if result["dedicated_vram_bytes"] > 0:
                    warnings.append(
                        f"Dedicated VRAM ({format_bytes(result['dedicated_vram_bytes'])}) below 8 GiB - Series S profile recommended"
                    )

            # Create a D3D12 device; the interface identifier is the ID3D12Device GUID.
            d3d12.D3D12CreateDevice.restype = ctypes.c_long
            d3d12.D3D12CreateDevice.argtypes = [
                ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(GUID), ctypes.POINTER(ctypes.c_void_p)
            ]
            iid_device = GUID.from_string(IID_ID3D12DEVICE)
            feature_levels = [
                D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            ]
            feature_level_used = D3D_FEATURE_LEVEL_11_0
            device = ctypes.c_void_p()
            for fl in feature_levels:
                device = ctypes.c_void_p()
                hr = d3d12.D3D12CreateDevice(None, fl, ctypes.byref(iid_device), ctypes.byref(device))
                if hr == 0 and device:
                    feature_level_used = fl
                    break

            if not device:
                errors.append("Failed to create D3D12 device")
                return result

            result["feature_level"] = feature_level_used

            shader_model = probe_shader_model(device, errors)
            resource_binding_tier = probe_options_value(
                device, D3D12_FEATURE_D3D12_OPTIONS, 60, 16, "D3D12_FEATURE_D3D12_OPTIONS", errors
            )
            raytracing_tier = probe_options_value(
                device, D3D12_FEATURE_D3D12_OPTIONS5, 12, 8, "D3D12_FEATURE_D3D12_OPTIONS5", errors
            )
            mesh_shader_tier = probe_options_value(
                device, D3D12_FEATURE_D3D12_OPTIONS7, 8, 0, "D3D12_FEATURE_D3D12_OPTIONS7", errors
            )
            result["gpu_upload_heap_supported"] = probe_create_byte_offset_views(device)

            result["shader_model"] = shader_model_name(shader_model)
            result["resource_binding_tier"] = resource_binding_tier_name(resource_binding_tier)
            result["raytracing_tier"] = raytracing_tier_name(raytracing_tier)
            result["mesh_shader_tier"] = mesh_shader_tier_name(mesh_shader_tier)

            # Validate against Gen9 requirements, with the native doctor's thresholds and wording.
            if shader_model < GEN9_MIN_SHADER_MODEL:
                errors.append("Shader Model 6.6 required, host has " + shader_model_name(shader_model))
            if resource_binding_tier < GEN9_MIN_RESOURCE_BINDING_TIER:
                errors.append(
                    "Resource Binding Tier 3 required, host has " + resource_binding_tier_name(resource_binding_tier)
                )
            if raytracing_tier < GEN9_MIN_RAYTRACING_TIER:
                errors.append("DXR 1.1 required, host has " + raytracing_tier_name(raytracing_tier))
            if mesh_shader_tier < GEN9_MIN_MESH_SHADER_TIER:
                errors.append("Mesh Shader Tier 1 required, host has " + mesh_shader_tier_name(mesh_shader_tier))
            if not result["gpu_upload_heap_supported"]:
                warnings.append("GPUUploadHeapSupported (ReBAR) not supported - Resizable BAR may not be enabled")

            com_method(device, 2, ctypes.c_ulong, [])(device)
        except Exception as e:
            errors.append(f"GPU check failed: {e}")

        return result

    def check_agility_sdk(self) -> Dict[str, Any]:
        """Check Agility SDK deployment the way the native doctor does."""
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
            colocated_path = os.path.join(self.runner_dir, "D3D12", "D3D12Core.dll")
            colocated_version = None
            if os.path.isfile(colocated_path):
                result["colocated_found"] = True
                result["colocated_path"] = colocated_path
                colocated_version = read_file_version(colocated_path)
                result["colocated_version"] = format_version(colocated_version)

            # System32 is checked whether or not a colocated runtime exists.
            system32_path = find_system32_d3d12core()
            if system32_path:
                result["system32_loaded"] = True
                result["system32_path"] = system32_path
                result["system32_version"] = format_version(read_file_version(system32_path))

            if result["colocated_found"]:
                sdk_version = colocated_version[1] if colocated_version else 0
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
                    result["feature_tier"] = (
                        f"1.{sdk_version} (may lack ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)"
                    )
                else:
                    result["feature_tier"] = "unknown version"
            elif result["system32_loaded"]:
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

    def collect_sections(self) -> Dict[str, Any]:
        """Runs every section check and fills the summary booleans."""
        self.report["gpu"] = self.check_gpu()
        self.report["agility_sdk"] = self.check_agility_sdk()
        self.report["os_memory"] = self.check_os_memory()
        self.report["tdr"] = self.check_tdr()

        has_errors = bool(self.report["gpu"]["errors"] or
                          self.report["agility_sdk"]["errors"] or
                          self.report["os_memory"]["errors"] or
                          self.report["tdr"]["errors"])
        has_warnings = bool(self.report["gpu"]["warnings"] or
                            self.report["agility_sdk"]["warnings"] or
                            self.report["os_memory"]["warnings"] or
                            self.report["tdr"]["warnings"])

        self.report["summary"] = {
            "overall_pass": not has_errors and not has_warnings,
            "has_warnings": has_warnings,
            "has_errors": has_errors
        }
        return self.report

    def build_report_document(self) -> Dict[str, Any]:
        """Wraps the collected sections with the schema tag as the first member."""
        document = {"schema": DOCTOR_SCHEMA}
        for section in ("gpu", "agility_sdk", "os_memory", "tdr", "summary"):
            document[section] = self.report[section]
        return document

    def run(self, json_output: bool = False, document: Optional[Dict[str, Any]] = None) -> int:
        """Run all checks and output report."""
        if document is not None:
            validate_doctor_report(document)
            if "gpu" not in document:
                if json_output:
                    print(json.dumps(document, indent=2))
                else:
                    print(document.get("error", DOCTOR_NON_WINDOWS_ERROR))
                return 0
            for section in ("gpu", "agility_sdk", "os_memory", "tdr", "summary"):
                self.report[section] = document[section]
            output = document
            has_errors = bool(output["summary"].get("has_errors", False))
        elif platform.system() != 'Windows':
            output = {"schema": DOCTOR_SCHEMA, "error": DOCTOR_NON_WINDOWS_ERROR}
            has_errors = True
        else:
            self.collect_sections()
            output = self.build_report_document()
            has_errors = bool(output["summary"]["has_errors"])

        if json_output:
            print(json.dumps(output, indent=2))
        elif "gpu" not in output:
            print(output.get("error", DOCTOR_NON_WINDOWS_ERROR))
        else:
            self._print_text_report()

        return 1 if has_errors else 0

    def _print_text_report(self):
        """Print human-readable text report in the native doctor's wording."""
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
        print(f"  Vendor/Device: 0x{gpu['vendor_id']:04x}:0x{gpu['device_id']:04x}")
        gpu_type = "WARP (software)" if gpu["is_warp"] else ("Discrete GPU" if gpu["has_discrete_gpu"] else "Integrated/UMA")
        print(f"  Type: {gpu_type}")
        print(f"  Dedicated VRAM: {format_bytes(gpu['dedicated_vram_bytes'])}")
        print(f"  Shared System Memory: {format_bytes(gpu['shared_system_memory_bytes'])}")
        print(f"  UMA: {'yes' if gpu['is_uma'] else 'no'}")
        fl = gpu["feature_level"]
        fl_str = "12_1+" if fl >= D3D_FEATURE_LEVEL_12_1 else ("12_0" if fl >= D3D_FEATURE_LEVEL_12_0 else "11_x")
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

        has_errors = bool(self.report["gpu"]["errors"] or
                          self.report["agility_sdk"]["errors"] or
                          self.report["os_memory"]["errors"] or
                          self.report["tdr"]["errors"])
        has_warnings = bool(self.report["gpu"]["warnings"] or
                            self.report["agility_sdk"]["warnings"] or
                            self.report["os_memory"]["warnings"] or
                            self.report["tdr"]["warnings"])

        print(f"\n=== SUMMARY ===")
        if not has_errors and not has_warnings:
            print(f"  [PASS] All checks passed - host is ready for Gen9 title execution")
        elif not has_errors:
            print(f"  [WARN] Checks passed with warnings - see details above")
        else:
            print(f"  [FAIL] Critical issues found - see details above")


def main(argv: Optional[List[str]] = None):
    parser = argparse.ArgumentParser(description="Blackwall Preflight Doctor")
    parser.add_argument("--json", action="store_true", help="Output JSON report")
    parser.add_argument("--native-json", metavar="FILE",
                        help="Read an existing blackwall --doctor --json report and validate its schema tag")
    parser.add_argument("--prefer-native", action="store_true",
                        help="Run a built blackwall --doctor --json when the standard build output exists")
    parser.add_argument("--runner-dir", metavar="DIR",
                        help="Directory searched for D3D12\\D3D12Core.dll in the standalone Agility SDK check "
                             "(default: the directory holding this script)")
    args = parser.parse_args(argv)

    try:
        if args.native_json:
            with open(args.native_json, "r", encoding="utf-8") as handle:
                document = parse_doctor_report_json(handle.read())
            return PreflightDoctor(runner_dir=args.runner_dir).run(json_output=args.json, document=document)
        if args.prefer_native:
            runner = find_built_runner()
            if runner:
                document = run_native_doctor_json(runner)
                return PreflightDoctor(runner_dir=args.runner_dir).run(json_output=args.json, document=document)
        doctor = PreflightDoctor(runner_dir=args.runner_dir)
        return doctor.run(json_output=args.json)
    except DoctorReportError as exc:
        print(str(exc), file=sys.stderr)
        return DOCTOR_REFUSED_EXIT


if __name__ == "__main__":
    sys.exit(main())
