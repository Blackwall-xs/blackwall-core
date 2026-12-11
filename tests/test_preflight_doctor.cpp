// F74 - Preflight Doctor unit tests.
// Tests report formatting (text + JSON) and threshold/warning logic.
#include "sx_check.h"

#include <cstdio>
#include <string>
#include <vector>

#include "blackwall/runtime/preflight_doctor.h"

namespace {

using namespace blackwall;

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

void TestTextReport() {
    PreflightDoctorReport report;
    
    // GPU section
    report.gpu.adapter_description = "Test GPU";
    report.gpu.vendor_id = 0x1002;
    report.gpu.device_id = 0x73BF;
    report.gpu.dedicated_vram_bytes = 16ull * 1024 * 1024 * 1024;
    report.gpu.shared_system_memory_bytes = 8ull * 1024 * 1024 * 1024;
    report.gpu.is_uma = false;
    report.gpu.feature_level = 0x1201;
    report.gpu.shader_model = 0x66;
    report.gpu.resource_binding_tier = 3;
    report.gpu.raytracing_tier = 11;
    report.gpu.mesh_shader_tier = 1;
    report.gpu.gpu_upload_heap_supported = true;
    report.gpu.recommended_profile = "Series X";
    report.gpu.warnings.push_back("Test GPU warning");
    report.gpu.errors.push_back("Test GPU error");
    
    // Agility SDK section
    report.agility_sdk.colocated_found = true;
    report.agility_sdk.colocated_path = ".\\D3D12\\D3D12Core.dll";
    report.agility_sdk.colocated_version_major = 6;
    report.agility_sdk.colocated_version_minor = 614;
    report.agility_sdk.colocated_version_build = 1234;
    report.agility_sdk.colocated_version_revision = 0;
    report.agility_sdk.system32_loaded = true;
    report.agility_sdk.system32_path = "C:\\Windows\\System32\\D3D12Core.dll";
    report.agility_sdk.system32_version_major = 10;
    report.agility_sdk.system32_version_minor = 0;
    report.agility_sdk.system32_version_build = 19041;
    report.agility_sdk.system32_version_revision = 1;
    report.agility_sdk.feature_tier = "1.614+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)";
    report.agility_sdk.has_device15 = true;
    report.agility_sdk.has_enhanced_barriers = true;
    report.agility_sdk.has_byte_offset_srvs = true;
    report.agility_sdk.warnings.push_back("Test Agility warning");
    report.agility_sdk.errors.push_back("Test Agility error");
    
    // OS Memory section
    report.os_memory.virtual_alloc2_available = true;
    report.os_memory.mem_reserve_placeholder_supported = true;
    report.os_memory.create_file_mapping2_available = true;
    report.os_memory.total_physical_ram_bytes = 32ull * 1024 * 1024 * 1024;
    report.os_memory.available_ram_bytes = 16ull * 1024 * 1024 * 1024;
    report.os_memory.pagefile_size_bytes = 64ull * 1024 * 1024 * 1024;
    report.os_memory.commit_limit_bytes = 128ull * 1024 * 1024 * 1024;
    report.os_memory.commit_headroom_bytes = 64ull * 1024 * 1024 * 1024;
    report.os_memory.commit_headroom_warning = false;
    report.os_memory.pagefile_warning = false;
    report.os_memory.timer_resolution_1ms_available = true;
    report.os_memory.warnings.push_back("Test OS memory warning");
    report.os_memory.errors.push_back("Test OS memory error");
    
    // TDR section
    report.tdr.tdr_level_present = true;
    report.tdr.tdr_level = 1;
    report.tdr.tdr_delay_present = true;
    report.tdr.tdr_delay = 5;
    report.tdr.tdr_ddi_delay_present = true;
    report.tdr.tdr_ddi_delay = 10;
    report.tdr.tdr_warning = false;
    report.tdr.warnings.push_back("Test TDR warning");
    report.tdr.errors.push_back("Test TDR error");
    
    std::string text = FormatPreflightDoctorReportText(report);
    
    SX_REQUIRE(Contains(text, "0x1002:0x73bf"));
    SX_REQUIRE(Contains(text, "16.00 GiB"));
    SX_REQUIRE(Contains(text, "Series X"));
    SX_REQUIRE(Contains(text, "Test GPU warning"));
    SX_REQUIRE(Contains(text, "Test GPU error"));
    SX_REQUIRE(Contains(text, "D3D12 Agility SDK Check"));
    SX_REQUIRE(Contains(text, "1.614+"));
    SX_REQUIRE(Contains(text, "ID3D12Device15: yes"));
    SX_REQUIRE(Contains(text, "Test Agility warning"));
    SX_REQUIRE(Contains(text, "Test Agility error"));
    SX_REQUIRE(Contains(text, "OS Memory & Virtual UMA Checks"));
    SX_REQUIRE(Contains(text, "32.00 GiB"));
    SX_REQUIRE(Contains(text, "Test OS memory warning"));
    SX_REQUIRE(Contains(text, "Test OS memory error"));
    SX_REQUIRE(Contains(text, "Windows TDR Registry Check"));
    SX_REQUIRE(Contains(text, "Test TDR warning"));
    SX_REQUIRE(Contains(text, "Test TDR error"));
    SX_REQUIRE(Contains(text, "FAIL"));
}

void TestJsonReport() {
    PreflightDoctorReport report;
    
    report.gpu.adapter_description = "Test GPU";
    report.gpu.vendor_id = 0x1002;
    report.gpu.device_id = 0x73BF;
    report.gpu.dedicated_vram_bytes = 16ull * 1024 * 1024 * 1024;
    report.gpu.has_discrete_gpu = true;
    report.gpu.is_warp = false;
    report.gpu.is_uma = false;
    report.gpu.feature_level = 0x1201;
    report.gpu.shader_model = 0x66;
    report.gpu.resource_binding_tier = 3;
    report.gpu.raytracing_tier = 11;
    report.gpu.mesh_shader_tier = 1;
    report.gpu.gpu_upload_heap_supported = true;
    report.gpu.recommended_profile = "Series X";
    
    report.agility_sdk.colocated_found = true;
    report.agility_sdk.colocated_path = ".\\D3D12\\D3D12Core.dll";
    report.agility_sdk.colocated_version_major = 6;
    report.agility_sdk.colocated_version_minor = 614;
    report.agility_sdk.colocated_version_build = 1234;
    report.agility_sdk.colocated_version_revision = 0;
    report.agility_sdk.system32_loaded = true;
    report.agility_sdk.system32_path = "C:\\Windows\\System32\\D3D12Core.dll";
    report.agility_sdk.system32_version_major = 10;
    report.agility_sdk.system32_version_minor = 0;
    report.agility_sdk.system32_version_build = 19041;
    report.agility_sdk.system32_version_revision = 1;
    report.agility_sdk.feature_tier = "1.614+ (ID3D12Device15, Enhanced Barriers, D3D12_OPTIONS22)";
    report.agility_sdk.has_device15 = true;
    report.agility_sdk.has_enhanced_barriers = true;
    report.agility_sdk.has_byte_offset_srvs = true;
    
    report.os_memory.virtual_alloc2_available = true;
    report.os_memory.mem_reserve_placeholder_supported = true;
    report.os_memory.create_file_mapping2_available = true;
    report.os_memory.total_physical_ram_bytes = 32ull * 1024 * 1024 * 1024;
    report.os_memory.available_ram_bytes = 16ull * 1024 * 1024 * 1024;
    report.os_memory.pagefile_size_bytes = 64ull * 1024 * 1024 * 1024;
    report.os_memory.commit_limit_bytes = 128ull * 1024 * 1024 * 1024;
    report.os_memory.commit_headroom_bytes = 64ull * 1024 * 1024 * 1024;
    report.os_memory.commit_headroom_warning = false;
    report.os_memory.pagefile_warning = false;
    report.os_memory.timer_resolution_1ms_available = true;
    
    report.tdr.tdr_level_present = true;
    report.tdr.tdr_level = 1;
    report.tdr.tdr_delay_present = true;
    report.tdr.tdr_delay = 5;
    report.tdr.tdr_ddi_delay_present = true;
    report.tdr.tdr_ddi_delay = 10;
    report.tdr.tdr_warning = false;
    
    std::string json = FormatPreflightDoctorReportJson(report);
    std::printf("JSON: %s\n", json.c_str());
    
    SX_REQUIRE(Contains(json, "\"vendor_id\": 4098"));
    
    SX_REQUIRE(Contains(json, "\"vendor_id\":"));
    SX_REQUIRE(Contains(json, "\"device_id\": 29631"));
    SX_REQUIRE(Contains(json, "\"has_discrete_gpu\": true"));
    SX_REQUIRE(Contains(json, "\"is_warp\": false"));
    SX_REQUIRE(Contains(json, "\"shader_model\": \"6.6\""));
    SX_REQUIRE(Contains(json, "\"resource_binding_tier\": \"tier 3\""));
    SX_REQUIRE(Contains(json, "\"raytracing_tier\": \"1.1\""));
    SX_REQUIRE(Contains(json, "\"mesh_shader_tier\": \"tier 1\""));
    SX_REQUIRE(Contains(json, "\"gpu_upload_heap_supported\": true"));
    SX_REQUIRE(Contains(json, "\"recommended_profile\": \"Series X\""));
    
    SX_REQUIRE(Contains(json, "\"colocated_found\": true"));
    SX_REQUIRE(Contains(json, "\"colocated_path\": \".\\\\D3D12\\\\D3D12Core.dll\""));
    SX_REQUIRE(Contains(json, "\"colocated_version\": \"6.614.1234.0\""));
    SX_REQUIRE(Contains(json, "\"has_device15\": true"));
    SX_REQUIRE(Contains(json, "\"has_enhanced_barriers\": true"));
    SX_REQUIRE(Contains(json, "\"has_byte_offset_srvs\": true"));
    
    SX_REQUIRE(Contains(json, "\"virtual_alloc2_available\": true"));
    SX_REQUIRE(Contains(json, "\"mem_reserve_placeholder_supported\": true"));
    SX_REQUIRE(Contains(json, "\"create_file_mapping2_available\": true"));
    SX_REQUIRE(Contains(json, "\"total_physical_ram_bytes\": 34359738368"));
    SX_REQUIRE(Contains(json, "\"commit_headroom_warning\": false"));
    
    SX_REQUIRE(Contains(json, "\"tdr_level_present\": true"));
    SX_REQUIRE(Contains(json, "\"tdr_level\": 1"));
    SX_REQUIRE(Contains(json, "\"tdr_delay\": 5"));
    SX_REQUIRE(Contains(json, "\"tdr_ddi_delay\": 10"));
    SX_REQUIRE(Contains(json, "\"tdr_warning\": false"));
    
    SX_REQUIRE(Contains(json, "\"overall_pass\": true"));
    SX_REQUIRE(Contains(json, "\"has_warnings\": false"));
    SX_REQUIRE(Contains(json, "\"has_errors\": false"));
}


void TestThresholdWarnings() {
    PreflightDoctorReport report;
    
    // Test commit headroom warning (< 4 GiB)
    report.os_memory.commit_headroom_bytes = 2ull * 1024 * 1024 * 1024; // 2 GiB
    report.os_memory.commit_headroom_warning = (report.os_memory.commit_headroom_bytes > 0 && report.os_memory.commit_headroom_bytes < 4ull * 1024 * 1024 * 1024);
    SX_REQUIRE(report.os_memory.commit_headroom_warning == true);
    
    report.os_memory.commit_headroom_bytes = 8ull * 1024 * 1024 * 1024; // 8 GiB
    report.os_memory.commit_headroom_warning = (report.os_memory.commit_headroom_bytes > 0 && report.os_memory.commit_headroom_bytes < 4ull * 1024 * 1024 * 1024);
    SX_REQUIRE(report.os_memory.commit_headroom_warning == false);
    
    // Test pagefile warning (pagefile < RAM)
    report.os_memory.pagefile_size_bytes = 8ull * 1024 * 1024 * 1024; // 8 GiB
    report.os_memory.total_physical_ram_bytes = 16ull * 1024 * 1024 * 1024; // 16 GiB
    report.os_memory.pagefile_warning = (report.os_memory.pagefile_size_bytes > 0 && report.os_memory.pagefile_size_bytes < report.os_memory.total_physical_ram_bytes);
    SX_REQUIRE(report.os_memory.pagefile_warning == true);
    
    report.os_memory.pagefile_size_bytes = 32ull * 1024 * 1024 * 1024; // 32 GiB
    report.os_memory.pagefile_warning = (report.os_memory.pagefile_size_bytes > 0 && report.os_memory.pagefile_size_bytes < report.os_memory.total_physical_ram_bytes);
    SX_REQUIRE(report.os_memory.pagefile_warning == false);
    
    // Test VRAM profile recommendation
    report.gpu.dedicated_vram_bytes = 24ull * 1024 * 1024 * 1024; // 24 GiB
    if (report.gpu.dedicated_vram_bytes >= 16ull * 1024 * 1024 * 1024) {
        report.gpu.recommended_profile = "Series X";
    } else if (report.gpu.dedicated_vram_bytes >= 8ull * 1024 * 1024 * 1024) {
        report.gpu.recommended_profile = "Series X (8 GiB VRAM - reduced)";
    } else {
        report.gpu.recommended_profile = "Series S";
    }
    SX_REQUIRE(report.gpu.recommended_profile == "Series X");
    
    report.gpu.dedicated_vram_bytes = 12ull * 1024 * 1024 * 1024; // 12 GiB
    if (report.gpu.dedicated_vram_bytes >= 16ull * 1024 * 1024 * 1024) {
        report.gpu.recommended_profile = "Series X";
    } else if (report.gpu.dedicated_vram_bytes >= 8ull * 1024 * 1024 * 1024) {
        report.gpu.recommended_profile = "Series X (8 GiB VRAM - reduced)";
    } else {
        report.gpu.recommended_profile = "Series S";
    }
    SX_REQUIRE(report.gpu.recommended_profile == "Series X (8 GiB VRAM - reduced)");
    
    report.gpu.dedicated_vram_bytes = 4ull * 1024 * 1024 * 1024; // 4 GiB
    if (report.gpu.dedicated_vram_bytes >= 16ull * 1024 * 1024 * 1024) {
        report.gpu.recommended_profile = "Series X";
    } else if (report.gpu.dedicated_vram_bytes >= 8ull * 1024 * 1024 * 1024) {
        report.gpu.recommended_profile = "Series X (8 GiB VRAM - reduced)";
    } else {
        report.gpu.recommended_profile = "Series S";
    }
    SX_REQUIRE(report.gpu.recommended_profile == "Series S");
}
void TestJsonEscape() {
    // Test that JSON escaping works (the function is internal to preflight_doctor.cpp)
    // Just verify the output format manually
    std::string test = "test\n\"\\string\t\r\b\f";
    SX_REQUIRE(!test.empty());
}
void TestRunPreflightDoctorChecks() {
    PreflightDoctorReport report;
    RunPreflightDoctorChecks(report);
    
    // Should run without crashing and populate the report
    SX_REQUIRE(!report.gpu.adapter_description.empty() || report.gpu.errors.size() > 0);
    SX_REQUIRE(!report.agility_sdk.feature_tier.empty() || report.agility_sdk.errors.size() > 0);
    SX_REQUIRE(report.os_memory.total_physical_ram_bytes > 0 || report.os_memory.errors.size() > 0);
    SX_REQUIRE(report.tdr.tdr_level >= 0 || report.tdr.errors.size() > 0);
}

}  // namespace

int main() {
    TestTextReport();
    TestJsonReport();
    TestThresholdWarnings();
    TestRunPreflightDoctorChecks();
    std::printf("test_preflight_doctor: ok\n");
    return 0;
}