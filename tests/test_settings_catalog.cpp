// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/preflight_doctor.h"
#include "blackwall/runtime/settings_catalog.h"
#include "sx_check.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

struct DocRow {
    std::string name;
    std::string default_value;
    std::string accepted;
    std::string reader;
};

std::string Trim(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string ReadFileText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<std::string> SplitMarkdownRow(std::string_view line) {
    std::string trimmed = Trim(line);
    std::vector<std::string> cols;
    if (trimmed.size() < 2 || trimmed.front() != '|' || trimmed.back() != '|') {
        return cols;
    }
    std::string cur;
    bool in_backticks = false;
    for (size_t i = 1; i + 1 < trimmed.size(); ++i) {
        char ch = trimmed[i];
        if (ch == '`') {
            in_backticks = !in_backticks;
            cur.push_back(ch);
        } else if (ch == '|' && !in_backticks) {
            cols.push_back(Trim(cur));
            cur.clear();
        } else {
            cur.push_back(ch);
        }
    }
    cols.push_back(Trim(cur));
    return cols;
}

std::vector<DocRow> ParseRunnerSwitchesDoc() {
    const std::filesystem::path doc_path =
        std::filesystem::path(BLACKWALL_SOURCE_DIR) / "docs" / "ENV_SWITCHES.md";
    const std::string text = ReadFileText(doc_path);
    SX_REQUIRE(!text.empty());

    const size_t runner_at = text.find("## Runner switches");
    const size_t test_at = text.find("## Test and synthetic-title switches");
    SX_REQUIRE(runner_at != std::string::npos);
    SX_REQUIRE(test_at != std::string::npos && test_at > runner_at);

    const std::string_view section(text.data() + runner_at, test_at - runner_at);
    std::vector<DocRow> rows;
    size_t pos = 0;
    while (pos < section.size()) {
        size_t nl = section.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
            ? section.substr(pos)
            : section.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? section.size() : nl + 1;

        std::string trimmed = Trim(line);
        if (trimmed.rfind("| `BLACKWALL_", 0) != 0) continue;

        auto cols = SplitMarkdownRow(trimmed);
        SX_REQUIRE(cols.size() == 4);
        std::string name = cols[0];
        if (name.size() >= 2 && name.front() == '`' && name.back() == '`') {
            name = name.substr(1, name.size() - 2);
        }
        rows.push_back(DocRow{name, cols[1], cols[2], cols[3]});
    }
    return rows;
}

std::string StripBackticks(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch != '`') out.push_back(ch);
    }
    return out;
}

// Minimal strict JSON syntax validator so formatted output is guaranteed parseable.
// It also records the member names of every object it parses, keyed by object path
// ("" for the root object, "gpu" for a nested one), in emitted order.
struct JsonValidator {
    std::string_view s;
    size_t i = 0;
    std::map<std::string, std::vector<std::string>> object_keys;

    void SkipWs() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
            ++i;
        }
    }

    bool ParseString(std::string* out = nullptr) {
        if (i >= s.size() || s[i] != '"') return false;
        const size_t start = i + 1;
        ++i;
        while (i < s.size()) {
            unsigned char ch = static_cast<unsigned char>(s[i++]);
            if (ch == '"') {
                if (out) *out = std::string(s.substr(start, i - 1 - start));
                return true;
            }
            if (ch < 0x20) return false;
            if (ch == '\\') {
                if (i >= s.size()) return false;
                char esc = s[i++];
                if (esc == '"' || esc == '\\' || esc == '/' || esc == 'b' ||
                    esc == 'f' || esc == 'n' || esc == 'r' || esc == 't') {
                    continue;
                }
                if (esc == 'u') {
                    if (i + 4 > s.size()) return false;
                    for (int k = 0; k < 4; ++k) {
                        if (!std::isxdigit(static_cast<unsigned char>(s[i++]))) return false;
                    }
                    continue;
                }
                return false;
            }
        }
        return false;
    }

    bool ParseNumber() {
        if (i < s.size() && s[i] == '-') ++i;
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        if (s[i] == '0') {
            ++i;
        } else {
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        return true;
    }

    bool ParseLiteral(std::string_view lit) {
        if (s.substr(i, lit.size()) != lit) return false;
        i += lit.size();
        return true;
    }

    bool ParseValue(const std::string& path) {
        SkipWs();
        if (i >= s.size()) return false;
        char ch = s[i];
        if (ch == '"') return ParseString();
        if (ch == '{') return ParseObject(path);
        if (ch == '[') return ParseArray(path);
        if (ch == 't') return ParseLiteral("true");
        if (ch == 'f') return ParseLiteral("false");
        if (ch == 'n') return ParseLiteral("null");
        if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch))) return ParseNumber();
        return false;
    }

    bool ParseArray(const std::string& path) {
        if (i >= s.size() || s[i] != '[') return false;
        ++i;
        SkipWs();
        if (i < s.size() && s[i] == ']') {
            ++i;
            return true;
        }
        while (true) {
            if (!ParseValue(path + "[]")) return false;
            SkipWs();
            if (i < s.size() && s[i] == ',') {
                ++i;
                continue;
            }
            if (i < s.size() && s[i] == ']') {
                ++i;
                return true;
            }
            return false;
        }
    }

    bool ParseObject(const std::string& path) {
        if (i >= s.size() || s[i] != '{') return false;
        ++i;
        SkipWs();
        if (i < s.size() && s[i] == '}') {
            ++i;
            return true;
        }
        while (true) {
            SkipWs();
            std::string key;
            if (!ParseString(&key)) return false;
            object_keys[path].push_back(key);
            SkipWs();
            if (i >= s.size() || s[i] != ':') return false;
            ++i;
            if (!ParseValue(path.empty() ? key : path + "." + key)) return false;
            SkipWs();
            if (i < s.size() && s[i] == ',') {
                ++i;
                continue;
            }
            if (i < s.size() && s[i] == '}') {
                ++i;
                return true;
            }
            return false;
        }
    }

    bool Validate() {
        if (!ParseValue(std::string())) return false;
        SkipWs();
        return i == s.size();
    }
};

bool IsValidType(std::string_view type) {
    return type == "bool" || type == "enum" || type == "int" ||
           type == "uint" || type == "bytes" || type == "path" ||
           type == "hex" || type == "string";
}

bool HasBacktick(std::string_view s) {
    return s.find('`') != std::string_view::npos;
}

bool IsValidBoolDefault(std::string_view dflt) {
    return dflt.rfind("on", 0) == 0 || dflt.rfind("off", 0) == 0 ||
           dflt.rfind("unset", 0) == 0 || dflt.rfind("0", 0) == 0;
}

// ---------------------------------------------------------------------------
// Reader-semantics drift gate (issue #677, follow-up to issue #611).
//
// The catalog's `type` and `clamp` columns describe how the switch's reader
// parses and bounds the value. Checking that a type is merely one of the eight
// allowed words could not catch the issue #611 defect class (an on/off switch
// marked path, decimal milliseconds marked hex), because every wrong word was
// allowed. Three checks now run against every row:
//   1. kExpectedTypes and kExpectedClamps, derived by reading the reader source
//      named in each row and audited row by row in the PR #676 review, pin each
//      switch's type and its non-"none" clamp text.
//   2. Per-type syntax invariants tie the row's default, accepted and clamp
//      wording to the parser class the type names: a bool default is a boolean
//      wording, a hex row has hex/0x wording and a 0x literal or unset default,
//      a numeric row has a decimal default (never 0x) and a bounded clamp, a
//      _MS row default is decimal, a path row names a path/file/directory/
//      prefix/root in its accepted text, only documented rows carry a clamp.
//   3. Mutation fixtures flip known rows to other allowed type words and to
//      other clamp text and require ValidateCatalogSemantics to reject each.
// The C++ readers themselves are not executed here: this is the reader-derived
// contract held in the test beside docs/ENV_SWITCHES.md.
// ---------------------------------------------------------------------------

// Reader-derived expected type for every runner switch, in docs/ENV_SWITCHES.md
// order. Each entry records the type the switch's reader parses (bool for an on/off
// switch, hex for a 0x/rva-hex parser, uint/int/bytes for a decimal number, path for
// a filesystem path, enum for a keyword selection, string for free text). A catalog
// row whose type is swapped for another allowed word fails ValidateCatalogSemantics.
struct ExpectedType {
    const char* name;
    const char* type;
};

const ExpectedType kExpectedTypes[] = {
    {"BLACKWALL_ASYNC_SUBMIT", "bool"},
    {"BLACKWALL_AUDIO_EVIDENCE", "path"},
    {"BLACKWALL_AUDIO_RATE_STRETCH", "bool"},
    {"BLACKWALL_AV_SYNC_EVIDENCE", "path"},
    {"BLACKWALL_AV_TRACE", "bool"},
    {"BLACKWALL_BCPACK_AVX2", "bool"},
    {"BLACKWALL_BCPACK_CACHE_DIR", "path"},
    {"BLACKWALL_BDD_NEWEST_AT_ROOT", "bool"},
    {"BLACKWALL_BVH_SOFTWARE_RAYNODES", "bool"},
    {"BLACKWALL_BOOT_STATUS", "bool"},
    {"BLACKWALL_BOOT_TRACE", "bool"},
    {"BLACKWALL_BUFAHEAD_PRECOPY", "bool"},
    {"BLACKWALL_CACHE_DUMP_DIR", "path"},
    {"BLACKWALL_CAPTURE_FRAMES", "uint"},
    {"BLACKWALL_CAPTURE_PATH", "path"},
    {"BLACKWALL_CHILD_RUN_STATE", "string"},
    {"BLACKWALL_COMMIT_HEADROOM_FLOOR_BYTES", "bytes"},
    {"BLACKWALL_COMMIT_VALVE", "bool"},
    {"BLACKWALL_COMMIT_VALVE_CEILING_BYTES", "bytes"},
    {"BLACKWALL_COMPUTE_FAULT_CONTAINMENT", "bool"},
    {"BLACKWALL_COMPUTE_WAVE_PLAN_SPLIT", "bool"},
    {"BLACKWALL_CONSOLE_RESERVATION", "bool"},
    {"BLACKWALL_CONSOLE_SAMPLER_DECODE", "bool"},
    {"BLACKWALL_CORES", "enum"},
    {"BLACKWALL_CPU_FLIGHT_RECORDER", "bool"},
    {"BLACKWALL_D3D_DEBUG_ECHO", "bool"},
    {"BLACKWALL_D3D_LOST_TRAP", "bool"},
    {"BLACKWALL_D3D12_DEBUG", "bool"},
    {"BLACKWALL_D3D12X_CMDLIST_V5", "bool"},
    {"BLACKWALL_D3D12X_COPY_COMPAT", "bool"},
    {"BLACKWALL_D3D12X_EXTENDED_SLOTS", "bool"},
    {"BLACKWALL_D3D12X_FORMAT_PARITY", "bool"},
    {"BLACKWALL_D3D12X_RESOLVE_VALIDATION", "bool"},
    {"BLACKWALL_D3D12X_TRANSLATE", "bool"},
    {"BLACKWALL_DEFERRED_CMD_LISTS", "bool"},
    {"BLACKWALL_DEFERRED_RELEASE_QUEUE", "bool"},
    {"BLACKWALL_DESCRIPTOR_HOST_LIMIT", "uint"},
    {"BLACKWALL_DESCRIPTOR_MIRROR", "bool"},
    {"BLACKWALL_DEVPROXY_WATCH", "bool"},
    {"BLACKWALL_DIAG_IPC_CONTROL", "bool"},
    {"BLACKWALL_DIAG_IPC_ENDPOINT", "string"},
    {"BLACKWALL_DISABLE_ECOQOS", "bool"},
    {"BLACKWALL_DRED", "bool"},
    {"BLACKWALL_DUMP_FRAME", "path"},
    {"BLACKWALL_DUMP_FRAME_AT", "string"},
    {"BLACKWALL_DXIL", "path"},
    {"BLACKWALL_DXIL_BARRIER_LDS", "bool"},
    {"BLACKWALL_DXIL_DUMP_DIR", "path"},
    {"BLACKWALL_DXIL_FINITE_LEGACY_MUL", "bool"},
    {"BLACKWALL_DXIL_PASSTHROUGH", "enum"},
    {"BLACKWALL_DXIL_REG_PRESSURE", "bool"},
    {"BLACKWALL_DXIL_STORE_PROVENANCE", "bool"},
    {"BLACKWALL_DXIL_VALIDATE", "bool"},
    {"BLACKWALL_EMULATE_MESH_SHADERS", "enum"},
    {"BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES", "bytes"},
    {"BLACKWALL_EVIDENCE_EXIT_CLASS", "enum"},
    {"BLACKWALL_EVIDENCE_MEMORY_BUDGET_BYTES", "bytes"},
    {"BLACKWALL_EVIDENCE_OUT", "path"},
    {"BLACKWALL_EVIDENCE_TIER", "enum"},
    {"BLACKWALL_FCAP", "int"},
    {"BLACKWALL_FENCE_WAIT_TIMEOUT_MS", "uint"},
    {"BLACKWALL_FRAME_EVENT_PACING", "bool"},
    {"BLACKWALL_FRAME_LOG", "bool"},
    {"BLACKWALL_FRAME_LOG_GPU_US", "bool"},
    {"BLACKWALL_FRAME_LOG_PATH", "path"},
    {"BLACKWALL_FRAME_LOG_SESSION", "string"},
    {"BLACKWALL_FRAME_STALL_GRACE_MS", "uint"},
    {"BLACKWALL_FRAME_STALL_MS", "uint"},
    {"BLACKWALL_FRAME_STALL_REPORT", "path"},
    {"BLACKWALL_GBV", "bool"},
    {"BLACKWALL_GPU_BACKEND", "enum"},
    {"BLACKWALL_GPU_BARRIER_SCOPE", "bool"},
    {"BLACKWALL_GPU_BCPACK", "bool"},
    {"BLACKWALL_GPU_DIFF", "bool"},
    {"BLACKWALL_GPU_DUMP", "string"},
    {"BLACKWALL_GPU_FLIGHT_RECORDER", "bool"},
    {"BLACKWALL_GPU_PROBE", "bool"},
    {"BLACKWALL_GPU_SKIP_DISPATCH", "string"},
    {"BLACKWALL_GPU_STATE_SHADOW", "bool"},
    {"BLACKWALL_GPU_UPLOAD", "bool"},
    {"BLACKWALL_GPU_UPLOAD_SUBALLOC_SLABS", "bool"},
    {"BLACKWALL_GPU_WATCHDOG", "bool"},
    {"BLACKWALL_GPUVA_FAULTS", "bool"},
    {"BLACKWALL_GUEST_BP", "hex"},
    {"BLACKWALL_GUEST_CPU_TOPOLOGY", "enum"},
    {"BLACKWALL_GUEST_REGPROBE", "hex"},
    {"BLACKWALL_HDR10", "bool"},
    {"BLACKWALL_HEADLESS", "bool"},
    {"BLACKWALL_HOST_MEMORY_CLASS", "enum"},
    {"BLACKWALL_HOST_WAVE", "enum"},
    {"BLACKWALL_HUD", "uint"},
    {"BLACKWALL_HUD_IMAGE", "path"},
    {"BLACKWALL_IMPACT_STATS", "bool"},
    {"BLACKWALL_IMPORT_ROUTING", "bool"},
    {"BLACKWALL_IMMUTABLE_RANGE_TRACKING", "bool"},
    {"BLACKWALL_INPUT_DEVICE_SLOTS", "bool"},
    {"BLACKWALL_INPUT_EVIDENCE", "path"},
    {"BLACKWALL_INPUT_POLL_MS", "uint"},
    {"BLACKWALL_IN_PROCESS", "bool"},
    {"BLACKWALL_INT3_SKIP", "bool"},
    {"BLACKWALL_KEPT_MIPS", "bool"},
    {"BLACKWALL_KEPT_MIPS_MB", "uint"},
    {"BLACKWALL_LARGE_PAGES", "bool"},
    {"BLACKWALL_LDS_WAVE_FENCES", "enum"},
    {"BLACKWALL_LEARNED_FALLBACK", "path"},
    {"BLACKWALL_LIFT_CACHE_DIR", "path"},
    {"BLACKWALL_LIFT_CACHE_MAX_BYTES", "bytes"},
    {"BLACKWALL_LIFTER_TRACE_KIND", "bool"},
    {"BLACKWALL_LIST_CLOSE_TRANSIENT_CONST", "bool"},
    {"BLACKWALL_LOCALE", "string"},
    {"BLACKWALL_LOOP_COUNTER_CAP", "uint"},
    {"BLACKWALL_LOOP_PHI_WIRING", "bool"},
    {"BLACKWALL_LOOP_REPORT", "bool"},
    {"BLACKWALL_LOOP_SHAPE", "bool"},
    {"BLACKWALL_LOW4G_CUSHION", "bool"},
    {"BLACKWALL_MAX_FRAMES", "uint"},
    {"BLACKWALL_MEMORY_WAIT_WATCHER", "bool"},
    {"BLACKWALL_MINIDUMP_DIR", "path"},
    {"BLACKWALL_MINIDUMP_KEEP", "uint"},
    {"BLACKWALL_MIP_RESIDENCY_GUARD", "bool"},
    {"BLACKWALL_NET_HOST_SOCKETS", "bool"},
    {"BLACKWALL_PACKAGE_DRIVE", "string"},
    {"BLACKWALL_PACKAGE_ROOT", "path"},
    {"BLACKWALL_PIPELINE_BOOK", "path"},
    {"BLACKWALL_PIPELINE_COM_SWEEP_TARGET", "uint"},
    {"BLACKWALL_PIPELINE_COMPILE_GRACE_FRAMES", "uint"},
    {"BLACKWALL_PIPELINE_COMPILE_GRACE_MS", "uint"},
    {"BLACKWALL_PIPELINE_COMPILE_JOBS", "uint"},
    {"BLACKWALL_PIPELINE_CONST_SPECIALIZATION", "bool"},
    {"BLACKWALL_PIPELINE_CREATED_CEILING", "uint"},
    {"BLACKWALL_PIPELINE_DUMP_VS_DIGEST", "hex"},
    {"BLACKWALL_PIPELINE_FAMILY_PREFETCH", "bool"},
    {"BLACKWALL_PIPELINE_FAULTED_LIST", "bool"},
    {"BLACKWALL_PIPELINE_FRAME_BUDGET_MS", "uint"},
    {"BLACKWALL_PIPELINE_LARGE_COMPILE_KB", "uint"},
    {"BLACKWALL_PIPELINE_MEMORY_RESERVE_MB", "uint"},
    {"BLACKWALL_PIPELINE_RECORD_CALL_CEILING", "uint"},
    {"BLACKWALL_PIPELINE_SKIP_VS_DIGEST", "hex"},
    {"BLACKWALL_PIPELINE_STALL_MS", "uint"},
    {"BLACKWALL_PIPELINE_WAIT_MS", "uint"},
    {"BLACKWALL_PIPELINE_WARMUP", "bool"},
    {"BLACKWALL_PIPELINE_WORKERS", "uint"},
    {"BLACKWALL_PIX3_EVENTS", "bool"},
    {"BLACKWALL_PIX3_TIMING", "bool"},
    {"BLACKWALL_PIXEL_LANE", "enum"},
    {"BLACKWALL_PREFER_WARP", "bool"},
    {"BLACKWALL_PRELOAD_CARD_TENTHS", "uint"},
    {"BLACKWALL_PRELOAD_RAM_FLOOR_MB", "uint"},
    {"BLACKWALL_PRESENT_VSYNC", "bool"},
    {"BLACKWALL_PRESENT_PACE", "enum"},
    {"BLACKWALL_PSO_BLOB_ASYNC", "bool"},
    {"BLACKWALL_PSO_BLOB_CACHE", "bool"},
    {"BLACKWALL_PSO_BLOB_PREFETCH", "bool"},
    {"BLACKWALL_PSO_COMPILER_GUARD", "enum"},
    {"BLACKWALL_PSO_CULL_CHAIN_PROTECT", "bool"},
    {"BLACKWALL_PSO_DUMP_DIR", "path"},
    {"BLACKWALL_PSO_EVICT", "bool"},
    {"BLACKWALL_PSO_HOTSET_DIR", "path"},
    {"BLACKWALL_PSO_OOM_GUARD", "bool"},
    {"BLACKWALL_PSO_PACKFILE_SHARDED", "bool"},
    {"BLACKWALL_PSO_RESIDENT_MAX", "uint"},
    {"BLACKWALL_RASTER_DUMP", "path"},
    {"BLACKWALL_RDNA2_CLASS", "enum"},
    {"BLACKWALL_RDNA2_HAZARD_GATES", "enum"},
    {"BLACKWALL_REAL_TITLE", "bool"},
    {"BLACKWALL_RESERVED_CORES", "uint"},
    {"BLACKWALL_RESIDENCY_HEARTBEAT", "bool"},
    {"BLACKWALL_RESIDENCY_HEARTBEAT_MS", "uint"},
    {"BLACKWALL_RESIDENCY_PRIORITY_POLICY", "bool"},
    {"BLACKWALL_ROOT_BINDING_PROMOTION", "bool"},
    {"BLACKWALL_RT_DUMP", "path"},
    {"BLACKWALL_RT_UNBUILT_POLICY", "enum"},
    {"BLACKWALL_SAFE_MODE", "bool"},
    {"BLACKWALL_SAFE_MODE_RETRY", "bool"},
    {"BLACKWALL_SAVE_EVIDENCE_OUT", "path"},
    {"BLACKWALL_SAVE_INTERRUPT_AFTER_PUBLISHED_BLOBS", "uint"},
    {"BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS", "uint"},
    {"BLACKWALL_SAVE_QUOTA_BYTES", "bytes"},
    {"BLACKWALL_SAVE_ROOT", "path"},
    {"BLACKWALL_SHADER_HEAP_CEILING", "bool"},
    {"BLACKWALL_SHADER_HEAP_LIMIT_BYTES", "bytes"},
    {"BLACKWALL_SHADER_MODE_TRAPS", "bool"},
    {"BLACKWALL_SHADER_OVERRIDE_DIR", "path"},
    {"BLACKWALL_SHADOW_BUFFERS", "bool"},
    {"BLACKWALL_SHADOW_SLAB_ALLOCATOR", "bool"},
    {"BLACKWALL_SHARED_MEMORY_SPILL_GUARD", "bool"},
    {"BLACKWALL_SKIP_BINK", "bool"},
    {"BLACKWALL_SMART_ADAPTER", "bool"},
    {"BLACKWALL_SOFT_CPUSET", "bool"},
    {"BLACKWALL_SPILL_ARENA", "bool"},
    {"BLACKWALL_SPILL_ARENA_BYTES", "bytes"},
    {"BLACKWALL_SPLIT_SUBMISSIONS", "bool"},
    {"BLACKWALL_STANDING_COPY_SLABS", "bool"},
    {"BLACKWALL_STATS", "bool"},
    {"BLACKWALL_STOP_ON_DEVICE_REMOVAL", "bool"},
    {"BLACKWALL_STRUCTURAL_POLICY", "enum"},
    {"BLACKWALL_SYNC_TRACE", "bool"},
    {"BLACKWALL_TABLE_INDIRECTION_METADATA", "bool"},
    {"BLACKWALL_TASK_GRAPH_JOIN_WAKE", "bool"},
    {"BLACKWALL_TEXTURE_DETILE", "bool"},
    {"BLACKWALL_TEXTURE_STREAM_PRESSURE", "bool"},
    {"BLACKWALL_TEXTURE_UPLOAD_DEBOUNCE_MS", "uint"},
    {"BLACKWALL_THREAD_PLACEMENT", "bool"},
    {"BLACKWALL_THREAD_PRIORITY", "enum"},
    {"BLACKWALL_THREAD_PRIORITY_CEILING", "enum"},
    {"BLACKWALL_THREAD_SAMPLE_MS", "uint"},
    {"BLACKWALL_TITLE_ID", "hex"},
    {"BLACKWALL_TLS_SLOT0_REDIRECT", "bool"},
    {"BLACKWALL_TRACE", "bool"},
    {"BLACKWALL_TRACE_AV", "bool"},
    {"BLACKWALL_TRIM_DRIVER_CACHE", "bool"},
    {"BLACKWALL_TRIM_SPARE_HEAP", "bool"},
    {"BLACKWALL_UAV_WRITEBACK", "bool"},
    {"BLACKWALL_UNCLEAN_END_DIR", "path"},
    {"BLACKWALL_UNSUPPORTED_OPCODE_POLICY", "enum"},
    {"BLACKWALL_USER_XUID", "hex"},
    {"BLACKWALL_VRAM_DYNAMIC_BUDGET", "bool"},
    {"BLACKWALL_VRAM_SLABS", "bool"},
    {"BLACKWALL_VULKAN_DESCRIPTOR_BUFFERS", "bool"},
    {"BLACKWALL_VULKAN_MEMORY_SLABS", "bool"},
    {"BLACKWALL_VULKAN_PRESENT_TIMING", "bool"},
    {"BLACKWALL_WAIT_HOLDER_PROBE", "bool"},
    {"BLACKWALL_WATCHDOG", "bool"},
    {"BLACKWALL_WATCHDOG_POLL_MS", "uint"},
    {"BLACKWALL_WATCHDOG_THRESHOLD_MS", "uint"},
    {"BLACKWALL_WIN32_WRITE_SAVE_ROOT", "bool"},
    {"BLACKWALL_XAUDIO2_SILENT", "bool"},
    {"BLACKWALL_XGR_DISCOVER", "bool"},
    {"BLACKWALL_XMA_NO_AVX2", "bool"},
    {"BLACKWALL_XMA_SYNC_DECODE", "bool"},
    {"BLACKWALL_XMEM_FILEBACKED", "bool"},
    {"BLACKWALL_XMEM_HUGE_CODE_PAGES", "bool"},
    {"BLACKWALL_XMEM_MAPPING", "bool"},
    {"BLACKWALL_XMEM_OPEN_HEAP", "bool"},
    {"BLACKWALL_XMEM_PROMOTION", "bool"},
    {"BLACKWALL_XMEM_SECTION_DIR", "path"},
    {"BLACKWALL_XMEM_VEH_WATCH", "bool"},
    {"BLACKWALL_ZERO_INDIRECT_AT_CLOSE", "bool"},
};

// Reader-derived expected clamp for every switch whose clamp is not "none".
struct ExpectedClamp {
    const char* name;
    const char* clamp;
};

const ExpectedClamp kExpectedClamps[] = {
    {"BLACKWALL_CACHE_DUMP_DIR", "cap 64 files per boot"},
    {"BLACKWALL_COMMIT_VALVE_CEILING_BYTES", "host commit limit when unset, zero or invalid"},
    {"BLACKWALL_DESCRIPTOR_HOST_LIMIT", "floor 64"},
    {"BLACKWALL_FENCE_WAIT_TIMEOUT_MS", "ceiling 300000 ms"},
    {"BLACKWALL_FRAME_STALL_GRACE_MS", "ceiling 3600000 ms"},
    {"BLACKWALL_FRAME_STALL_MS", "ceiling 3600000 ms"},
    {"BLACKWALL_GUEST_CPU_TOPOLOGY", "max 64 logical processors"},
    {"BLACKWALL_INPUT_POLL_MS", "ceiling 1000 ms"},
    {"BLACKWALL_LOOP_COUNTER_CAP", "ceiling 16777216 (1 << 24)"},
    {"BLACKWALL_MINIDUMP_KEEP", "[1, 64]"},
    {"BLACKWALL_PIPELINE_COM_SWEEP_TARGET", "[1, 1000000]"},
    {"BLACKWALL_PIPELINE_COMPILE_GRACE_FRAMES", "ceiling 120 frames"},
    {"BLACKWALL_PIPELINE_COMPILE_GRACE_MS", "ceiling 60000 ms"},
    {"BLACKWALL_PIPELINE_COMPILE_JOBS", "[1, 8]"},
    {"BLACKWALL_PIPELINE_CREATED_CEILING", "ceiling 10000000"},
    {"BLACKWALL_PIPELINE_FRAME_BUDGET_MS", "ceiling 60000 ms"},
    {"BLACKWALL_PIPELINE_LARGE_COMPILE_KB", "ceiling 1048576 KiB"},
    {"BLACKWALL_PIPELINE_MEMORY_RESERVE_MB", "ceiling 1048576 MiB"},
    {"BLACKWALL_PIPELINE_RECORD_CALL_CEILING", "ceiling 10000000"},
    {"BLACKWALL_PIPELINE_STALL_MS", "[1, 60000] ms"},
    {"BLACKWALL_PIPELINE_WAIT_MS", "ceiling 60000 ms"},
    {"BLACKWALL_PIPELINE_WORKERS", "[1, 24]"},
    {"BLACKWALL_PRELOAD_CARD_TENTHS", "[1, 10]"},
    {"BLACKWALL_PRELOAD_RAM_FLOOR_MB", "[1, 1048576] MiB"},
    {"BLACKWALL_PSO_DUMP_DIR", "cap 512 states per boot"},
    {"BLACKWALL_PSO_RESIDENT_MAX", "[1, 1000000]"},
    {"BLACKWALL_RESERVED_CORES", "clamped to host physical cores"},
    {"BLACKWALL_RESIDENCY_HEARTBEAT_MS", "ceiling 1000 ms"},
    {"BLACKWALL_SPILL_ARENA_BYTES", "floor 4096 bytes"},
};


std::string LowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool IsNumericType(std::string_view type) {
    return type == "int" || type == "uint" || type == "bytes";
}

// A leading integer token: optional sign, then one or more decimal digits, not
// followed directly by a decimal point (the catalog states whole numbers).
bool LeadingTokenIsDecimal(std::string_view s) {
    size_t i = 0;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
    const size_t digits_start = i;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
    if (i == digits_start) return false;
    if (i < s.size() && s[i] == '.') return false;
    return true;
}

// Parse a plain decimal literal (whole number) the way the decimal readers do.
bool ParseDecimalLiteral(std::string_view s, long long* value) {
    size_t i = 0;
    bool negative = false;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) {
        negative = s[i] == '-';
        ++i;
    }
    if (i >= s.size()) return false;
    long long v = 0;
    size_t digits = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
        v = v * 10 + (s[i] - '0');
        ++i;
        ++digits;
    }
    if (digits == 0) return false;
    if (i != s.size()) return false;
    if (value) *value = negative ? -v : v;
    return true;
}

// A leading 0x literal token: "0x" then at least one hex digit, ending the
// string or followed by a separator such as a space, '(' or ','.
bool StartsWithHexToken(std::string_view s) {
    if (s.size() < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return false;
    size_t i = 2;
    while (i < s.size() && std::isxdigit(static_cast<unsigned char>(s[i]))) ++i;
    if (i == 2) return false;
    return i == s.size() || s[i] == ' ' || s[i] == '(' || s[i] == ',';
}

// Parse a leading 0x literal the way the hex readers do (plain hex digits).
bool ParseHexLiteral(std::string_view s, unsigned long long* value) {
    if (!StartsWithHexToken(s)) return false;
    size_t i = 2;
    unsigned long long v = 0;
    while (i < s.size()) {
        const char ch = s[i];
        unsigned digit = 0;
        if (ch >= '0' && ch <= '9') digit = static_cast<unsigned>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') digit = static_cast<unsigned>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') digit = static_cast<unsigned>(ch - 'A' + 10);
        else break;
        v = (v << 4) | digit;
        ++i;
    }
    if (i == 2) return false;
    if (i != s.size() && s[i] != ' ' && s[i] != '(' && s[i] != ',') return false;
    if (value) *value = v;
    return true;
}

const char* ExpectedClampFor(const std::string& name) {
    for (const auto& e : kExpectedClamps) {
        if (name == e.name) return e.clamp;
    }
    return "none";
}

bool ContainsCaseInsensitive(std::string_view haystack, std::string_view word) {
    return LowerAscii(haystack).find(word) != std::string::npos;
}

// Per-type syntax invariants that follow from the parser class the type names.
bool ValidateRowSemantics(const blackwall::SettingsCatalogRow& row, std::string* error) {
    auto fail = [&](const std::string& message) {
        if (error) *error = row.name + ": " + message;
        return false;
    };
    if (row.clamp.empty() || row.clamp == "clamped") {
        return fail("missing or bare clamp");
    }
    if (row.type == "bool") {
        if (row.clamp != "none") return fail("bool row carries a clamp");
        if (!IsValidBoolDefault(row.default_value)) {
            return fail("bool row default does not start with on, off, unset, 0 or 1");
        }
        bool token_ok = false;
        for (const char* word : {"on", "off", "unset", "0", "1"}) {
            const std::string_view w(word);
            if (row.default_value.compare(0, w.size(), w) == 0) {
                const size_t after = w.size();
                if (after == row.default_value.size() ||
                    !(std::isalnum(static_cast<unsigned char>(row.default_value[after])) ||
                      row.default_value[after] == '_')) {
                    token_ok = true;
                    break;
                }
            }
        }
        if (!token_ok) return fail("bool row default is not a boolean wording");
    } else if (row.type == "hex") {
        if (row.clamp != "none") return fail("hex row carries a clamp");
        const bool hex_wording = ContainsCaseInsensitive(row.accepted, "hex") ||
                                 row.accepted.find("0x") != std::string::npos ||
                                 row.default_value.find("0x") != std::string::npos;
        if (!hex_wording) return fail("hex row has no hex or 0x wording");
        if (!(row.default_value.rfind("unset", 0) == 0 || StartsWithHexToken(row.default_value))) {
            return fail("hex row default is neither unset nor a 0x hex literal");
        }
        unsigned long long parsed = 0;
        if (StartsWithHexToken(row.default_value) && !ParseHexLiteral(row.default_value, &parsed)) {
            return fail("hex row default does not parse as a hex literal");
        }
    } else if (IsNumericType(row.type)) {
        const bool named_default = row.default_value.rfind("unset", 0) == 0 ||
                                   row.default_value.rfind("empty", 0) == 0 ||
                                   row.default_value.rfind("host", 0) == 0 ||
                                   row.default_value.rfind("machine", 0) == 0;
        if (!named_default && !LeadingTokenIsDecimal(row.default_value)) {
            return fail("numeric row default is neither a decimal number nor a named default");
        }
        if (row.default_value.size() > 2 && row.default_value[0] == '0' &&
            (row.default_value[1] == 'x' || row.default_value[1] == 'X')) {
            return fail("numeric row default is a hex literal");
        }
        if (LeadingTokenIsDecimal(row.default_value)) {
            const size_t token_end = row.default_value.find_first_of(" ,(");
            const std::string token = row.default_value.substr(0, token_end);
            long long parsed = 0;
            if (!ParseDecimalLiteral(token, &parsed)) {
                return fail("numeric row default does not parse as a decimal number");
            }
        }
        if (row.clamp != "none") {
            const bool bound_shape = row.clamp.rfind("[", 0) == 0 ||
                                     row.clamp.rfind("ceiling", 0) == 0 ||
                                     row.clamp.rfind("floor", 0) == 0 ||
                                     row.clamp.rfind("cap", 0) == 0 ||
                                     row.clamp.rfind("max", 0) == 0 ||
                                     row.clamp.rfind("clamped", 0) == 0 ||
                                     row.clamp.rfind("host", 0) == 0;
            if (!bound_shape) return fail("numeric clamp without a bound description");
            const bool has_digit = row.clamp.find_first_of("0123456789") != std::string::npos;
            const bool named_bound = row.clamp.rfind("clamped to host", 0) == 0 ||
                                     row.clamp.rfind("host commit limit", 0) == 0;
            if (!has_digit && !named_bound) {
                return fail("numeric clamp without a numeric or host bound");
            }
        }
        if (row.name.size() > 3 && row.name.compare(row.name.size() - 3, 3, "_MS") == 0) {
            if (!LeadingTokenIsDecimal(row.default_value)) {
                return fail("milliseconds row default is not a decimal number");
            }
        }
    } else if (row.type == "path") {
        if (row.clamp != "none" && row.clamp.rfind("cap ", 0) != 0) {
            return fail("path row clamp is neither none nor a cap");
        }
        const bool path_wording = ContainsCaseInsensitive(row.accepted, "path") ||
                                  ContainsCaseInsensitive(row.accepted, "file") ||
                                  ContainsCaseInsensitive(row.accepted, "directory") ||
                                  ContainsCaseInsensitive(row.accepted, "prefix") ||
                                  ContainsCaseInsensitive(row.accepted, "root");
        if (!path_wording) {
            return fail("path row accepted text names no path, file, directory, prefix or root");
        }
    } else if (row.type == "enum") {
        if (row.clamp != "none" && row.clamp.rfind("max ", 0) != 0) {
            return fail("enum row clamp is neither none nor a max");
        }
    } else if (row.type == "string") {
        if (row.clamp != "none") return fail("string row carries a clamp");
    }
    return true;
}

// Full reader-semantics check: every catalog row must match the expected type
// and clamp tables in order and pass the per-type syntax invariants.
bool ValidateCatalogSemantics(
    const std::vector<blackwall::SettingsCatalogRow>& rows,
    std::string* error) {
    const size_t expected_count = sizeof(kExpectedTypes) / sizeof(kExpectedTypes[0]);
    if (rows.size() != expected_count) {
        if (error) {
            *error = "row count " + std::to_string(rows.size()) +
                     " differs from expected table count " + std::to_string(expected_count);
        }
        return false;
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        const auto& expected = kExpectedTypes[i];
        if (row.name != expected.name) {
            if (error) {
                *error = "expected table order mismatch at index " + std::to_string(i) +
                         ": catalog has " + row.name + ", expected " + expected.name;
            }
            return false;
        }
        if (row.type != expected.type) {
            if (error) {
                *error = "type regression for " + row.name + ": catalog says '" + row.type +
                         "', reader semantics is '" + expected.type + "'";
            }
            return false;
        }
        const char* expected_clamp = ExpectedClampFor(row.name);
        if (row.clamp != expected_clamp) {
            if (error) {
                *error = "clamp regression for " + row.name + ": catalog says '" + row.clamp +
                         "', reader semantics is '" + expected_clamp + "'";
            }
            return false;
        }
        if (!ValidateRowSemantics(row, error)) return false;
    }
    for (const auto& e : kExpectedClamps) {
        bool found = false;
        for (const auto& row : rows) {
            if (row.name == e.name) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (error) *error = std::string("expected clamp table names unknown switch ") + e.name;
            return false;
        }
    }
    return true;
}

bool ValidateCatalogAgainstDoc(
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows,
    const std::vector<DocRow>& doc_rows,
    std::string* error) {
    if (doc_rows.empty()) {
        if (error) *error = "doc_rows is empty";
        return false;
    }
    if (catalog_rows.size() != doc_rows.size()) {
        if (error) *error = "row count mismatch";
        return false;
    }

    std::set<std::string> seen_names;
    for (size_t i = 0; i < doc_rows.size(); ++i) {
        const auto& d = doc_rows[i];
        const auto& c = catalog_rows[i];
        if (!seen_names.insert(d.name).second) {
            if (error) *error = "duplicate switch name: " + d.name;
            return false;
        }
        if (c.name != d.name) {
            if (error) *error = "name mismatch at index " + std::to_string(i);
            return false;
        }
        if (HasBacktick(c.name) || HasBacktick(c.type) || HasBacktick(c.default_value) ||
            HasBacktick(c.accepted) || HasBacktick(c.clamp) || HasBacktick(c.stage) ||
            HasBacktick(c.reader)) {
            if (error) *error = "raw markdown backtick in row: " + c.name;
            return false;
        }
        if (c.default_value != StripBackticks(d.default_value)) {
            if (error) *error = "default mismatch for " + c.name;
            return false;
        }
        if (c.accepted != StripBackticks(d.accepted)) {
            if (error) *error = "accepted mismatch for " + c.name;
            return false;
        }
        if (c.reader != StripBackticks(d.reader)) {
            if (error) *error = "reader mismatch for " + c.name;
            return false;
        }
        if (!IsValidType(c.type)) {
            if (error) *error = "invalid type '" + c.type + "' for " + c.name;
            return false;
        }
        if (c.clamp.empty() || c.clamp == "clamped") {
            if (error) *error = "missing or unbounded clamp for " + c.name;
            return false;
        }
        if (c.stage.empty()) {
            if (error) *error = "empty stage for " + c.name;
            return false;
        }
        if (c.type == "bool" && !IsValidBoolDefault(c.default_value)) {
            if (error) *error = "bool row has non-bool default for " + c.name;
            return false;
        }
    }
    return true;
}

void TestCatalogMatchesEnvSwitchesDoc() {
    const std::vector<DocRow> doc_rows = ParseRunnerSwitchesDoc();
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows =
        blackwall::SettingsCatalog::Rows();

    std::string error;
    const bool ok = ValidateCatalogAgainstDoc(catalog_rows, doc_rows, &error);
    if (!ok) {
        std::fprintf(stderr, "Catalog validation failed: %s\n", error.c_str());
    }
    SX_REQUIRE(ok);
}

void TestTypeAndClampConsistency() {
    const std::vector<blackwall::SettingsCatalogRow>& rows =
        blackwall::SettingsCatalog::Rows();
    SX_REQUIRE(!rows.empty());
    for (const auto& r : rows) {
        SX_REQUIRE(IsValidType(r.type));
        SX_REQUIRE(!r.clamp.empty());
        SX_REQUIRE(r.clamp != "clamped");
        SX_REQUIRE(!r.stage.empty());
        SX_REQUIRE(!HasBacktick(r.default_value));
        SX_REQUIRE(!HasBacktick(r.accepted));
        SX_REQUIRE(!HasBacktick(r.reader));
    }
    std::string error;
    const bool ok = ValidateCatalogSemantics(rows, &error);
    if (!ok) {
        std::fprintf(stderr, "Reader semantics validation failed: %s\n", error.c_str());
    }
    SX_REQUIRE(ok);
}

void TestTypeAndClampRegressionFixturesFail() {
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows =
        blackwall::SettingsCatalog::Rows();
    std::string error;
    SX_REQUIRE(ValidateCatalogSemantics(catalog_rows, &error));

    auto mutate_type = [&](const std::string& name, const std::string& wrong_type) {
        auto mutated = catalog_rows;
        bool found = false;
        for (auto& row : mutated) {
            if (row.name == name) {
                row.type = wrong_type;
                found = true;
            }
        }
        SX_REQUIRE(found);
        SX_REQUIRE(IsValidType(wrong_type));
        error.clear();
        const bool ok = ValidateCatalogSemantics(mutated, &error);
        SX_REQUIRE(!ok);
        SX_REQUIRE(error.find("type regression for " + name) != std::string::npos);
    };
    auto mutate_clamp = [&](const std::string& name, const std::string& wrong_clamp) {
        auto mutated = catalog_rows;
        bool found = false;
        for (auto& row : mutated) {
            if (row.name == name) {
                row.clamp = wrong_clamp;
                found = true;
            }
        }
        SX_REQUIRE(found);
        error.clear();
        const bool ok = ValidateCatalogSemantics(mutated, &error);
        SX_REQUIRE(!ok);
        SX_REQUIRE(error.find("clamp regression for " + name) != std::string::npos);
    };

    // Issue #611 defect class: an on/off switch marked path; decimal
    // milliseconds marked hex. Each wrong word is one of the eight allowed.
    mutate_type("BLACKWALL_WATCHDOG", "path");
    mutate_type("BLACKWALL_ASYNC_SUBMIT", "hex");
    mutate_type("BLACKWALL_WATCHDOG_POLL_MS", "hex");
    mutate_type("BLACKWALL_PIPELINE_WAIT_MS", "string");
    // A path switch marked bool and a hex switch marked string.
    mutate_type("BLACKWALL_DUMP_FRAME", "bool");
    mutate_type("BLACKWALL_TITLE_ID", "string");
    // Clamps that are still bound words but the wrong bound, and a clamp
    // dropped onto a switch whose reader has none.
    mutate_clamp("BLACKWALL_MINIDUMP_KEEP", "[1, 65]");
    mutate_clamp("BLACKWALL_FENCE_WAIT_TIMEOUT_MS", "ceiling 1000 ms");
    mutate_clamp("BLACKWALL_WATCHDOG_POLL_MS", "floor 64");
    mutate_clamp("BLACKWALL_WATCHDOG", "floor 64");

    // The per-type syntax invariants reject a wrong row on their own, without
    // the expected table: a milliseconds row marked hex, a bool switch marked
    // path, and a numeric row with a clamp that states no bound.
    {
        blackwall::SettingsCatalogRow row = catalog_rows.front();
        row.name = "BLACKWALL_WATCHDOG_POLL_MS";
        row.type = "hex";
        row.default_value = "1000";
        row.accepted = "milliseconds";
        row.clamp = "none";
        error.clear();
        SX_REQUIRE(!ValidateRowSemantics(row, &error));
    }
    {
        blackwall::SettingsCatalogRow row = catalog_rows.front();
        row.name = "BLACKWALL_WATCHDOG";
        row.type = "path";
        row.default_value = "off";
        row.accepted = "Exact 1 starts the bring-up deadlock watchdog.";
        row.clamp = "none";
        error.clear();
        SX_REQUIRE(!ValidateRowSemantics(row, &error));
    }
    {
        blackwall::SettingsCatalogRow row = catalog_rows.front();
        row.name = "BLACKWALL_MINIDUMP_KEEP";
        row.type = "uint";
        row.default_value = "8";
        row.accepted = "plain decimal in [1, 64]";
        row.clamp = "bounded";
        error.clear();
        SX_REQUIRE(!ValidateRowSemantics(row, &error));
    }

    // The parser-class checks the semantics rules rely on: a 0x literal is
    // parsed as hex, a plain decimal is parsed as decimal, and neither parser
    // accepts the other's form.
    unsigned long long hex_value = 0;
    SX_REQUIRE(ParseHexLiteral("0x5CA00001 (shim fallback)", &hex_value));
    SX_REQUIRE(hex_value == 0x5CA00001ULL);
    SX_REQUIRE(!ParseHexLiteral("1000", &hex_value));
    long long decimal_value = 0;
    SX_REQUIRE(ParseDecimalLiteral("30000", &decimal_value));
    SX_REQUIRE(decimal_value == 30000);
    SX_REQUIRE(!ParseDecimalLiteral("0x10", &decimal_value));
}

void TestSettingsCatalogJsonFormat() {
    const std::string json = blackwall::FormatSettingsCatalogJson();

    JsonValidator validator{json};
    SX_REQUIRE(validator.Validate());

    SX_REQUIRE(json.find("\"schema\": \"blackwall.settings-catalog/1\"") != std::string::npos);
    SX_REQUIRE(json.find("\"rows\": [") != std::string::npos);
    for (const auto& row : blackwall::SettingsCatalog::Rows()) {
        SX_REQUIRE(json.find("\"name\": \"" + row.name + "\"") != std::string::npos);
    }
}

void TestDoctorSchemaAndTagValidation() {
    blackwall::PreflightDoctorReport report{};
    const std::string json = blackwall::FormatPreflightDoctorReportJson(report);

    JsonValidator validator{json};
    SX_REQUIRE(validator.Validate());
    SX_REQUIRE(json.find("\"schema\": \"blackwall.doctor/1\"") != std::string::npos);

    SX_REQUIRE(blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.settings-catalog/1"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag(nullptr));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag(""));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.settings-catalog/0"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.settings-catalog/2"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.doctor/1"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("unknown"));

    SX_REQUIRE(blackwall::IsKnownPreflightDoctorSchemaTag("blackwall.doctor/1"));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag(nullptr));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag(""));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag("blackwall.doctor/2"));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag("blackwall.settings-catalog/1"));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag("unknown"));
}

void TestCatalogDriftFailsWhenMismatched() {
    const std::vector<DocRow> doc_rows = ParseRunnerSwitchesDoc();
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows =
        blackwall::SettingsCatalog::Rows();
    std::string error;
    SX_REQUIRE(ValidateCatalogAgainstDoc(catalog_rows, doc_rows, &error));

    // Mutate default_value -> must fail drift detection.
    {
        auto mutated = catalog_rows;
        mutated[0].default_value = "__deliberate_mismatch__";
        SX_REQUIRE(!ValidateCatalogAgainstDoc(mutated, doc_rows, &error));
        SX_REQUIRE(error.find("default mismatch") != std::string::npos);
    }
    // Drop a row -> must fail count check.
    {
        auto truncated = catalog_rows;
        truncated.pop_back();
        SX_REQUIRE(!ValidateCatalogAgainstDoc(truncated, doc_rows, &error));
    }
    // Bare "clamped" without bounds -> must fail clamp check.
    {
        auto bad_clamp = catalog_rows;
        bad_clamp[0].clamp = "clamped";
        SX_REQUIRE(!ValidateCatalogAgainstDoc(bad_clamp, doc_rows, &error));
    }
    // Raw backtick -> must fail hygiene check.
    {
        auto with_backtick = catalog_rows;
        with_backtick[0].reader = "`" + with_backtick[0].reader + "`";
        SX_REQUIRE(!ValidateCatalogAgainstDoc(with_backtick, doc_rows, &error));
    }
}

struct ProcessOutput {
    int exit_code = -1;
    std::string stdout_text;
};

ProcessOutput RunCliCommand(const std::string& args) {
    ProcessOutput res;
    const std::string cmd = "\"" + std::string(BLACKWALL_CLI_PATH) + "\" " + args;
#ifdef _WIN32
    FILE* pipe = _popen(cmd.c_str(), "rb");
#else
    FILE* pipe = popen(cmd.c_str(), "r");
#endif
    if (!pipe) return res;
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) {
        res.stdout_text.append(buf, n);
    }
#ifdef _WIN32
    res.exit_code = _pclose(pipe);
#else
    res.exit_code = pclose(pipe);
#endif
    std::string normalized;
    normalized.reserve(res.stdout_text.size());
    for (size_t i = 0; i < res.stdout_text.size(); ++i) {
        if (res.stdout_text[i] == '\r' && i + 1 < res.stdout_text.size() &&
            res.stdout_text[i + 1] == '\n') {
            continue;
        }
        normalized.push_back(res.stdout_text[i]);
    }
    res.stdout_text = std::move(normalized);
    return res;
}

void TestCliDispatchOutputs() {
    // 1) blackwall settings-catalog -> exit 0, valid JSON, matches FormatSettingsCatalogJson()
    const ProcessOutput catalog_proc = RunCliCommand("settings-catalog");
    SX_REQUIRE(catalog_proc.exit_code == 0);
    JsonValidator catalog_validator{catalog_proc.stdout_text};
    SX_REQUIRE(catalog_validator.Validate());
    SX_REQUIRE(catalog_proc.stdout_text.find("\"schema\": \"blackwall.settings-catalog/1\"") !=
               std::string::npos);
    SX_REQUIRE(catalog_proc.stdout_text == blackwall::FormatSettingsCatalogJson());

    // 2) blackwall settings-catalog --unexpected -> exit 2
    const ProcessOutput bad_catalog_proc = RunCliCommand("settings-catalog --unexpected");
    SX_REQUIRE(bad_catalog_proc.exit_code != 0);

    // 3) blackwall --doctor --json -> exit 0 or 1, valid JSON, schema first member
    const ProcessOutput doctor_proc = RunCliCommand("--doctor --json");
    SX_REQUIRE(doctor_proc.exit_code == 0 || doctor_proc.exit_code == 1);
    JsonValidator doctor_validator{doctor_proc.stdout_text};
    SX_REQUIRE(doctor_validator.Validate());
    const size_t schema_pos = doctor_proc.stdout_text.find("\"schema\": \"blackwall.doctor/1\"");
    SX_REQUIRE(schema_pos != std::string::npos);
#ifdef _WIN32
    const size_t gpu_pos = doctor_proc.stdout_text.find("\"gpu\"");
    SX_REQUIRE(gpu_pos != std::string::npos);
    SX_REQUIRE(schema_pos < gpu_pos);
#else
    SX_REQUIRE(doctor_proc.stdout_text.find("\"error\"") != std::string::npos);
#endif
}

struct SchemaMemberRow {
    std::string member;
    std::string type;
    std::vector<std::string> contents;
};

std::vector<std::string> BacktickTokens(std::string_view text) {
    std::vector<std::string> tokens;
    std::string current;
    bool in_token = false;
    for (char ch : text) {
        if (ch == '`') {
            if (in_token) {
                tokens.push_back(current);
                current.clear();
            }
            in_token = !in_token;
        } else if (in_token) {
            current.push_back(ch);
        }
    }
    return tokens;
}

// Parse the first Markdown table after `marker` in docs/SCHEMAS.md. The member
// column (col 0) names the top-level member; an object row's contents cell is
// the comma-separated list of its backticked member names in emitted order.
std::vector<SchemaMemberRow> ParseDoctorSchemaTable(
    const std::string& doc,
    const std::string& marker) {
    const size_t marker_at = doc.find(marker);
    SX_REQUIRE(marker_at != std::string::npos);
    std::vector<SchemaMemberRow> rows;
    size_t pos = doc.find('\n', marker_at);
    SX_REQUIRE(pos != std::string::npos);
    ++pos;
    bool in_table = false;
    while (pos < doc.size()) {
        const size_t nl = doc.find('\n', pos);
        const std::string line =
            (nl == std::string::npos) ? doc.substr(pos) : doc.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? doc.size() : nl + 1;
        const std::string trimmed = Trim(line);
        if (!trimmed.empty() && trimmed.front() == '|') {
            in_table = true;
            const auto cols = SplitMarkdownRow(trimmed);
            if (cols.size() < 3) continue;
            const std::string member = StripBackticks(cols[0]);
            if (member == "Top-level member") continue;
            if (member.find_first_not_of(":- ") == std::string::npos) continue;
            rows.push_back(SchemaMemberRow{
                member, StripBackticks(cols[1]), BacktickTokens(cols[2])});
            continue;
        }
        if (in_table) break;
    }
    return rows;
}

// Issue #677 B1: every member name docs/SCHEMAS.md section 1 documents must be
// a member the doctor emitter actually writes, in the emitted order. The
// emitter output is produced in process from FormatPreflightDoctorReportJson,
// so no D3D12 device and no host hardware are touched.
// Issue #1201: sets one environment switch for the test and restores the test
// process as it found it when the scope ends.
class ScopedSwitchEnv {
public:
    explicit ScopedSwitchEnv(std::string name) : name_(std::move(name)) {
        const char* value = std::getenv(name_.c_str());
        if (value != nullptr) {
            present_ = true;
            value_ = value;
        }
    }
    ~ScopedSwitchEnv() {
        if (present_) {
            Set(value_);
        } else {
            Clear();
        }
    }
    void Set(const std::string& value) {
#if defined(_WIN32)
        SetEnvironmentVariableA(name_.c_str(), value.c_str());
        _putenv_s(name_.c_str(), value.c_str());
#else
        setenv(name_.c_str(), value.c_str(), 1);
#endif
    }
    void Clear() {
#if defined(_WIN32)
        SetEnvironmentVariableA(name_.c_str(), nullptr);
        _putenv_s(name_.c_str(), "");
#else
        unsetenv(name_.c_str());
#endif
    }

private:
    std::string name_;
    bool present_ = false;
    std::string value_;
};

// Issue #1201: the armed switches collector reads only the settings catalog
// names, sorts them and turns a path-valued switch into the token "set".
void TestArmedSettingsSwitchesCollector() {
    std::vector<std::unique_ptr<ScopedSwitchEnv>> clean;
    clean.reserve(blackwall::SettingsCatalog::Rows().size());
    for (const blackwall::SettingsCatalogRow& row : blackwall::SettingsCatalog::Rows()) {
        clean.push_back(std::make_unique<ScopedSwitchEnv>(row.name));
        clean.back()->Clear();
    }

    ScopedSwitchEnv translate("BLACKWALL_D3D12X_TRANSLATE");
    ScopedSwitchEnv async_submit("BLACKWALL_ASYNC_SUBMIT");
    ScopedSwitchEnv audio_path("BLACKWALL_AUDIO_EVIDENCE");
    translate.Set("1");
    async_submit.Set("1");
    audio_path.Set("C:/synthetic/private/evidence.json");

    const blackwall::ArmedSettingsSwitches collected =
        blackwall::CollectArmedSettingsSwitches();
    SX_REQUIRE(collected.total == 3);
    SX_REQUIRE(collected.switches.size() == 3);
    SX_REQUIRE(collected.switches[0].name == "BLACKWALL_ASYNC_SUBMIT");
    SX_REQUIRE(collected.switches[0].value == "1");
    SX_REQUIRE(collected.switches[1].name == "BLACKWALL_AUDIO_EVIDENCE");
    SX_REQUIRE(collected.switches[1].value == "set");
    SX_REQUIRE(collected.switches[2].name == "BLACKWALL_D3D12X_TRANSLATE");
    SX_REQUIRE(collected.switches[2].value == "1");
    for (const blackwall::ArmedSettingsSwitch& armed : collected.switches) {
        SX_REQUIRE(armed.name != "BLACKWALL_BOOT_TRACE");
        SX_REQUIRE(armed.value != "C:/synthetic/private/evidence.json");
    }
}

// Issue #1201: the collected list is bounded to the stated count while the
// total keeps how many catalog switches were armed.
void TestArmedSettingsSwitchesBound() {
    std::vector<std::string> names;
    for (const blackwall::SettingsCatalogRow& row : blackwall::SettingsCatalog::Rows()) {
        names.push_back(row.name);
    }
    std::sort(names.begin(), names.end());
    const size_t set_count = blackwall::kArmedSettingsSwitchLimit + 5;
    SX_REQUIRE(names.size() >= set_count);

    std::vector<std::unique_ptr<ScopedSwitchEnv>> armed;
    armed.reserve(set_count);
    for (size_t i = 0; i < set_count; ++i) {
        armed.push_back(std::make_unique<ScopedSwitchEnv>(names[i]));
        armed.back()->Set("1");
    }
    const blackwall::ArmedSettingsSwitches collected =
        blackwall::CollectArmedSettingsSwitches();
    SX_REQUIRE(collected.total == set_count);
    SX_REQUIRE(collected.switches.size() == blackwall::kArmedSettingsSwitchLimit);
    for (size_t i = 0; i < collected.switches.size(); ++i) {
        SX_REQUIRE(collected.switches[i].name == names[i]);
    }
}

void TestDoctorSchemaDocMatchesEmitter() {
    const std::filesystem::path doc_path =
        std::filesystem::path(BLACKWALL_SOURCE_DIR) / "docs" / "SCHEMAS.md";
    const std::string doc = ReadFileText(doc_path);
    SX_REQUIRE(!doc.empty());

    blackwall::PreflightDoctorReport report{};
    const std::string json = blackwall::FormatPreflightDoctorReportJson(report);
    JsonValidator validator{json};
    SX_REQUIRE(validator.Validate());

    const auto top_it = validator.object_keys.find("");
    SX_REQUIRE(top_it != validator.object_keys.end());
    const std::vector<std::string>& emitted_top = top_it->second;

    const std::vector<SchemaMemberRow> windows_rows =
        ParseDoctorSchemaTable(doc, "### Windows output");
    const std::vector<SchemaMemberRow> nonwindows_rows =
        ParseDoctorSchemaTable(doc, "### Non-Windows output");

    // The non-Windows shape is documented as exactly schema plus error.
    SX_REQUIRE(nonwindows_rows.size() == 2);
    SX_REQUIRE(nonwindows_rows[0].member == "schema");
    SX_REQUIRE(nonwindows_rows[1].member == "error");
    SX_REQUIRE(nonwindows_rows[1].type == "string");

#ifdef _WIN32
    std::vector<std::string> documented_top;
    for (const auto& row : windows_rows) documented_top.push_back(row.member);
    SX_REQUIRE(documented_top == emitted_top);
    SX_REQUIRE(windows_rows[0].member == "schema");
    SX_REQUIRE(windows_rows[0].type == "string");
    for (const auto& row : windows_rows) {
        if (row.type != "object") continue;
        const auto it = validator.object_keys.find(row.member);
        SX_REQUIRE(it != validator.object_keys.end());
        if (it->second != row.contents) {
            std::fprintf(stderr, "SCHEMAS.md member drift in '%s'\n", row.member.c_str());
        }
        SX_REQUIRE(it->second == row.contents);
    }
    for (const auto& name : emitted_top) {
        SX_REQUIRE(name != "error");
    }
#else
    // On a non-Windows host the emitter itself produces the non-Windows shape.
    std::vector<std::string> documented_top;
    for (const auto& row : nonwindows_rows) documented_top.push_back(row.member);
    SX_REQUIRE(documented_top == emitted_top);
    (void)windows_rows;
#endif
}

}  // namespace

int main() {
    TestCatalogMatchesEnvSwitchesDoc();
    TestTypeAndClampConsistency();
    TestTypeAndClampRegressionFixturesFail();
    TestCatalogDriftFailsWhenMismatched();
    TestSettingsCatalogJsonFormat();
    TestDoctorSchemaAndTagValidation();
    TestArmedSettingsSwitchesCollector();
    TestArmedSettingsSwitchesBound();
    TestDoctorSchemaDocMatchesEmitter();
    TestCliDispatchOutputs();
    return 0;
}
