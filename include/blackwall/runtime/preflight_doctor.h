// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/d3d12_core_probe.h"

namespace blackwall {

// GPU check results
struct GpuCheckResult {
    bool has_discrete_gpu = false;
    bool is_warp = false;
    std::string adapter_description;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint64_t dedicated_vram_bytes = 0;
    uint64_t shared_system_memory_bytes = 0;
    bool is_uma = false;
    uint32_t feature_level = 0;  // D3D_FEATURE_LEVEL
    uint32_t shader_model = 0;
    uint32_t resource_binding_tier = 0;
    uint32_t raytracing_tier = 0;
    uint32_t mesh_shader_tier = 0;
    bool gpu_upload_heap_supported = false;  // ReBAR
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
    std::string recommended_profile;  // "Series X" or "Series S"
};

// Agility SDK check results
struct AgilitySdkCheckResult {
    bool colocated_found = false;
    std::string colocated_path;
    uint16_t colocated_version_major = 0;
    uint16_t colocated_version_minor = 0;  // SDK version
    uint16_t colocated_version_build = 0;
    uint16_t colocated_version_revision = 0;
    bool system32_loaded = false;
    std::string system32_path;
    uint16_t system32_version_major = 0;
    uint16_t system32_version_minor = 0;
    uint16_t system32_version_build = 0;
    uint16_t system32_version_revision = 0;
    bool has_device15 = false;
    bool has_enhanced_barriers = false;
    bool has_byte_offset_srvs = false;
    std::string feature_tier;  // e.g., "1.614+", "1.620+", "inbox"
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
};

// OS Memory / UMA check results
struct OsMemoryCheckResult {
    bool virtual_alloc2_available = false;
    bool mem_reserve_placeholder_supported = false;
    bool create_file_mapping2_available = false;
    uint64_t total_physical_ram_bytes = 0;
    uint64_t available_ram_bytes = 0;
    uint64_t pagefile_size_bytes = 0;
    uint64_t commit_limit_bytes = 0;
    uint64_t commit_headroom_bytes = 0;
    bool commit_headroom_warning = false;  // < 4 GiB
    bool pagefile_warning = false;  // small pagefile
    bool timer_resolution_1ms_available = false;
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
};

// TDR registry check results
struct TdrCheckResult {
    bool tdr_level_present = false;
    uint32_t tdr_level = 0;
    bool tdr_delay_present = false;
    uint32_t tdr_delay = 0;
    bool tdr_ddi_delay_present = false;
    uint32_t tdr_ddi_delay = 0;
    bool tdr_warning = false;
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
};

// Complete preflight doctor report
struct PreflightDoctorReport {
    GpuCheckResult gpu;
    AgilitySdkCheckResult agility_sdk;
    OsMemoryCheckResult os_memory;
    TdrCheckResult tdr;
    bool overall_pass = false;
    std::vector<std::string> summary_warnings;
    std::vector<std::string> summary_errors;
};

// Runs the preflight doctor checks.
// Returns 0 on success (all checks passed), non-zero on warnings/errors.
// If json_output is true, emits JSON to stdout; otherwise emits human-readable text.
int RunPreflightDoctor(bool json_output);

// For unit testing: runs checks and fills the report structure.
void RunPreflightDoctorChecks(PreflightDoctorReport& report);

// Formats the report as human-readable text.
std::string FormatPreflightDoctorReportText(const PreflightDoctorReport& report);

// The schema tag emitted by FormatPreflightDoctorReportJson.
inline constexpr const char* kPreflightDoctorSchema = "blackwall.doctor/1";

// Returns true only for the expected doctor schema tag; unknown tags are refused.
bool IsKnownPreflightDoctorSchemaTag(const char* tag);

// Formats the report as JSON.
std::string FormatPreflightDoctorReportJson(const PreflightDoctorReport& report);

}  // namespace blackwall