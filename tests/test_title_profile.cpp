// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M141: per-title runtime profile loading. Covers profile parsing, the
// precedence order (CLI/env > profile > default) and missing/malformed
// profile handling. blackwall-core carries no bundled game profiles: this
// test ships none and checks none by name.

#define _CRT_SECURE_NO_WARNINGS

#include "sx_check.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "blackwall/runtime/settings_catalog.h"
#include "blackwall/runtime/title_profile.h"

namespace {

std::string TempProfilePath(std::string_view title_id) {
    return std::filesystem::temp_directory_path().string() + "\\blackwall_profile_test_" +
           std::string(title_id) + ".json";
}

void WriteProfile(std::string_view path, std::string_view content) {
    std::FILE* file = std::fopen(std::string(path).c_str(), "wb");
    SX_REQUIRE(file != nullptr);
    std::fwrite(content.data(), 1, content.size(), file);
    std::fclose(file);
}

void RemoveProfile(std::string_view path) {
    std::remove(std::string(path).c_str());
}

// Issue #750: environment helpers for the class B switch publication tests.
void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void UnsetEnvVar(const char* name) {
#if defined(_WIN32)
    SetEnvironmentVariableA(name, nullptr);
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

std::string ReadEnvVar(const char* name) {
#if defined(_WIN32)
    char buffer[64] = {};
    const unsigned long size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size == 0 || size >= sizeof(buffer) ? std::string() : std::string(buffer);
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

// Issue #940: the class B drift check helpers. A class B boolean exact-1
// switch is a runner switch whose settings catalog row is type "bool",
// default "off" and whose accepted text opens with "Exact 1", and whose
// docs/ENV_SWITCHES.md runner row states its effect as exact 1. Every such
// switch needs a class B profile binding or an explicit exemption that names
// why it has none.
struct ClassBProfileExemption {
    const char* env_switch;
    const char* reason;
};

constexpr ClassBProfileExemption kClassBProfileExemptions[] = {
    {"BLACKWALL_AV_TRACE", "diagnostic access-violation trace, not a title behaviour"},
    {"BLACKWALL_BCPACK_AVX2", "codec fast path, armed through its environment switch"},
    {"BLACKWALL_BDD_NEWEST_AT_ROOT", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_BUFAHEAD_PRECOPY", "memory coherence policy, armed through its environment switch"},
    {"BLACKWALL_COMMIT_VALVE", "runner memory smoother, armed through its environment switch"},
    {"BLACKWALL_BVH_SOFTWARE_RAYNODES", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_COMPUTE_FAULT_CONTAINMENT", "driver fault containment, armed through its environment switch"},
    {"BLACKWALL_COMPUTE_WAVE_PLAN_SPLIT", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_CONSOLE_RESERVATION", "resolved at process entry, not from the boot profile, and in the safe-mode set"},
    {"BLACKWALL_CONSOLE_SAMPLER_DECODE", "translation option, armed through its environment switch"},
    {"BLACKWALL_CPU_FLIGHT_RECORDER", "diagnostic burst flight recorder, not a title behaviour"},
    {"BLACKWALL_DIAG_IPC_CONTROL", "diagnostic control endpoint, not a title behaviour"},
    {"BLACKWALL_DXIL_FINITE_LEGACY_MUL", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_DXIL_REG_PRESSURE", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_DXIL_STORE_PROVENANCE", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_FRAME_LOG", "diagnostic frame log; its companion frame_log_gpu_us key is bound"},
    {"BLACKWALL_GPU_BARRIER_SCOPE", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_GPU_BCPACK", "codec path, armed through its environment switch"},
    {"BLACKWALL_GPU_FLIGHT_RECORDER", "diagnostic burst flight recorder, not a title behaviour"},
    {"BLACKWALL_GPU_UPLOAD_SUBALLOC_SLABS", "memory allocation policy, armed through its environment switch"},
    {"BLACKWALL_GPU_WATCHDOG", "diagnostic value watchdog, not a title behaviour"},
    {"BLACKWALL_XMEM_HUGE_CODE_PAGES", "memory mapping policy, armed through its environment switch"},
    {"BLACKWALL_ZERO_INDIRECT_AT_CLOSE", "memory coherence policy, armed through its environment switch"},
    {"BLACKWALL_IMMUTABLE_RANGE_TRACKING", "memory coherence policy, armed through its environment switch"},
    {"BLACKWALL_IMPACT_STATS", "per-call impact statistics, not a title behaviour"},
    {"BLACKWALL_LARGE_PAGES", "memory allocation policy, armed through its environment switch"},
    {"BLACKWALL_LIST_CLOSE_TRANSIENT_CONST", "memory coherence policy, armed through its environment switch"},
    {"BLACKWALL_LOOP_PHI_WIRING", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_LOOP_REPORT", "shader translation report, not a title behaviour"},
    {"BLACKWALL_LOOP_SHAPE", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_PIPELINE_CONST_SPECIALIZATION", "PSO specialization policy, armed through its environment switch"},
    {"BLACKWALL_PIPELINE_FAMILY_PREFETCH", "warm-cache pre-request policy, armed through its environment switch"},
    {"BLACKWALL_PIPELINE_WARMUP", "warm-cache preload policy, armed through its environment switch"},
    {"BLACKWALL_PIX3_EVENTS", "PIX3 marker emission, not a title behaviour"},
    {"BLACKWALL_PIX3_TIMING", "PIX3 marker emission, not a title behaviour"},
    {"BLACKWALL_PSO_BLOB_ASYNC", "blob cache I/O policy, armed through its environment switch"},
    {"BLACKWALL_PSO_BLOB_PREFETCH", "blob cache I/O policy, armed through its environment switch"},
    {"BLACKWALL_PSO_CULL_CHAIN_PROTECT", "cull-chain PSO protection policy, armed through its environment switch"},
    {"BLACKWALL_PSO_PACKFILE_SHARDED", "blob cache storage policy, armed through its environment switch"},
    {"BLACKWALL_RESIDENCY_HEARTBEAT", "residency wait policy, armed through its environment switch"},
    {"BLACKWALL_SHADER_MODE_TRAPS", "shader translation option, armed through its environment switch"},
    {"BLACKWALL_SHADOW_SLAB_ALLOCATOR", "memory allocation policy, armed through its environment switch"},
    {"BLACKWALL_SHARED_MEMORY_SPILL_GUARD", "memory allocation policy, armed through its environment switch"},
    {"BLACKWALL_SOFT_CPUSET", "thread scheduling policy, armed through its environment switch"},
    {"BLACKWALL_STANDING_COPY_SLABS", "memory allocation policy, armed through its environment switch"},
    {"BLACKWALL_STOP_ON_DEVICE_REMOVAL", "runner device-loss exit policy, armed through its environment switch"},
    {"BLACKWALL_SYNC_TRACE", "diagnostic trace, not a title behaviour"},
    {"BLACKWALL_TABLE_INDIRECTION_METADATA", "translation option, armed through its environment switch"},
    {"BLACKWALL_TASK_GRAPH_JOIN_WAKE", "thread scheduling policy, armed through its environment switch"},
    {"BLACKWALL_TEXTURE_STREAM_PRESSURE", "texture streaming policy, armed through its environment switch"},
    {"BLACKWALL_TRIM_DRIVER_CACHE", "host driver shader cache worker, not a title behaviour"},
    {"BLACKWALL_VRAM_DYNAMIC_BUDGET", "memory allocation policy, armed through its environment switch"},
    {"BLACKWALL_VULKAN_DESCRIPTOR_BUFFERS", "Vulkan binding path, armed through its environment switch"},
    {"BLACKWALL_VULKAN_MEMORY_SLABS", "memory allocation policy, armed through its environment switch"},
    {"BLACKWALL_WAIT_HOLDER_PROBE", "diagnostic wait-holder attribution probe, not a title behaviour"},
    {"BLACKWALL_WIN32_WRITE_SAVE_ROOT", "Win32 save IO policy, armed through its environment switch"},
};

std::string ReadTextFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string TrimCopy(std::string_view text) {
    size_t start = 0;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) ++start;
    size_t end = text.size();
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(start, end - start));
}

std::string EnvSwitchDocPath() {
    return (std::filesystem::path(BLACKWALL_SOURCE_DIR) / "docs" / "ENV_SWITCHES.md").string();
}

struct DocSwitchRow {
    std::string name;
    std::string effect;
};

// The runner switch table: lines between "## Runner switches" and "## Test and
// synthetic-title switches" that start with "| `BLACKWALL_". Each row has the
// name, the default, the effect and the reader site, so the name and effect
// columns are read as two cells.
std::vector<DocSwitchRow> ParseRunnerSwitchRows(const std::string& doc) {
    const size_t runner_at = doc.find("## Runner switches");
    const size_t test_at = doc.find("## Test and synthetic-title switches");
    SX_REQUIRE(runner_at != std::string::npos);
    SX_REQUIRE(test_at != std::string::npos && test_at > runner_at);
    const std::string section = doc.substr(runner_at, test_at - runner_at);
    std::vector<DocSwitchRow> rows;
    size_t pos = 0;
    while (pos < section.size()) {
        const size_t nl = section.find('\n', pos);
        const std::string line =
            (nl == std::string::npos) ? section.substr(pos) : section.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? section.size() : nl + 1;
        const std::string trimmed = TrimCopy(line);
        const std::string prefix = "| `BLACKWALL_";
        if (trimmed.rfind(prefix, 0) != 0) continue;
        const size_t close = trimmed.find('`', 3);
        SX_REQUIRE(close != std::string::npos);
        const size_t name_cell_end = trimmed.find('|', close + 1);
        SX_REQUIRE(name_cell_end != std::string::npos);
        const size_t default_end = trimmed.find('|', name_cell_end + 1);
        SX_REQUIRE(default_end != std::string::npos);
        const size_t effect_start = default_end + 1;
        const size_t effect_end = trimmed.find('|', effect_start);
        SX_REQUIRE(effect_end != std::string::npos);
        rows.push_back({trimmed.substr(3, close - 3),
                        TrimCopy(trimmed.substr(effect_start, effect_end - effect_start))});
    }
    return rows;
}

bool DocsEffectIsExactOne(const std::string& effect) {
    return effect.rfind("Exact 1", 0) == 0 || effect.rfind("Exact `1`", 0) == 0;
}

bool CatalogRowIsBooleanExactOne(const blackwall::SettingsCatalogRow& row) {
    if (row.type != "bool") return false;
    if (row.default_value != "off") return false;
    return row.accepted.rfind("Exact 1", 0) == 0;
}

std::vector<std::string> SortedUnique(std::vector<std::string> names) {
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

struct ClassBDriftAudit {
    // Catalog exact-1 switches with neither a profile binding nor an exemption.
    std::vector<std::string> unbound;
    // Documented exact-1 switches the catalog does not enumerate as exact 1.
    std::vector<std::string> docs_only;
    // Catalog exact-1 switches the switch table does not document as exact 1.
    std::vector<std::string> catalog_only;
};

// The check itself, kept separate from the live tree so the synthetic cases
// below run the same comparison the live tree runs.
ClassBDriftAudit AuditClassBProfileDrift(
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows,
    const std::vector<std::string>& docs_exact_one,
    const std::vector<blackwall::ClassBProfileKey>& bound_keys,
    const std::vector<std::string>& exempt_switches) {
    ClassBDriftAudit audit;
    std::vector<std::string> catalog_exact_one;
    for (const blackwall::SettingsCatalogRow& row : catalog_rows) {
        if (CatalogRowIsBooleanExactOne(row)) catalog_exact_one.push_back(row.name);
    }
    const std::vector<std::string> catalog_sorted = SortedUnique(catalog_exact_one);
    const std::vector<std::string> docs_sorted = SortedUnique(docs_exact_one);
    for (const std::string& name : catalog_sorted) {
        if (!std::binary_search(docs_sorted.begin(), docs_sorted.end(), name)) {
            audit.catalog_only.push_back(name);
        }
    }
    for (const std::string& name : docs_sorted) {
        if (!std::binary_search(catalog_sorted.begin(), catalog_sorted.end(), name)) {
            audit.docs_only.push_back(name);
        }
    }
    for (const std::string& name : catalog_sorted) {
        bool bound = false;
        for (const blackwall::ClassBProfileKey& key : bound_keys) {
            if (name == key.env_switch) {
                bound = true;
                break;
            }
        }
        bool exempt = false;
        for (const std::string& item : exempt_switches) {
            if (name == item) {
                exempt = true;
                break;
            }
        }
        if (!bound && !exempt) audit.unbound.push_back(name);
    }
    return audit;
}

// Issue #860: the checked-in title profile examples.
std::string FixturePath(const char* name) {
    return (std::filesystem::path(BLACKWALL_SOURCE_DIR) / "tests" / "fixtures" /
            "title-profile" / name)
        .string();
}

int CountNewlines(const std::string& text) {
    int lines = 0;
    for (const char c : text) {
        if (c == '\n') ++lines;
    }
    return lines;
}

// Issue #860: drives the CLI handler in process with an argv whose argv[0] is
// the `profile` command word, the way main passes it.
struct CliResult {
    int code = -1;
    std::string out;
    std::string err;
};

CliResult RunProfileCli(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size());
    // RunProfileValidateCli only reads argv; the const_cast mirrors main's argv.
    for (const std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    CliResult result;
    result.code = blackwall::RunProfileValidateCli(static_cast<int>(argv.size()), argv.data(),
                                                  &result.out, &result.err);
    return result;
}

#if defined(_WIN32)
struct RunnerRun {
    bool started = false;
    unsigned long exit_code = 1;
    std::string output;
};

// Issue #860: runs the built runner with the arguments given and returns its
// exit code and combined stdout/stderr. The verb never boots, so the child is
// expected to finish at once.
RunnerRun RunRunner(const std::vector<std::string>& args) {
    RunnerRun result;
    const std::string exe =
        (std::filesystem::path(BLACKWALL_BINARY_DIR) / "blackwall.exe").string();
    const std::string log_path = TempProfilePath("RUNNERLOG860.log");
    std::string command = "\"" + exe + "\"";
    for (const std::string& arg : args) command += " \"" + arg + "\"";
    SECURITY_ATTRIBUTES inheritable = {};
    inheritable.nLength = sizeof(inheritable);
    inheritable.bInheritHandle = TRUE;
    HANDLE log = CreateFileA(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &inheritable, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    SX_REQUIRE(log != INVALID_HANDLE_VALUE);
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = log;
    si.hStdError = log;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi = {};
    const BOOL created = CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0,
                                        nullptr, nullptr, &si, &pi);
    CloseHandle(log);
    if (created) {
        result.started = true;
        if (WaitForSingleObject(pi.hProcess, 180000) == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
        }
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        result.exit_code = static_cast<unsigned long>(exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    std::ifstream log_file(log_path, std::ios::binary);
    if (log_file.good()) {
        result.output.assign(std::istreambuf_iterator<char>(log_file),
                             std::istreambuf_iterator<char>());
    }
    std::remove(log_path.c_str());
    return result;
}

void TestProfileValidateThroughRunner() {
    const std::string v1_path = FixturePath("valid-v1.json");
    const std::string v0_path = FixturePath("legacy-v0.json");

    // Valid v1 and legacy v0 examples exit 0 with one result line and no boot.
    struct ValidCase {
        std::string path;
        const char* version_text;
    };
    const ValidCase valid_cases[] = {{v1_path, "version=1"}, {v0_path, "version=0"}};
    for (const ValidCase& valid : valid_cases) {
        const RunnerRun ok = RunRunner({"profile", "validate", valid.path});
        SX_REQUIRE(ok.started);
        if (ok.exit_code != 0) {
            std::fprintf(stderr, "[test_title_profile] validate output:\n%s\n", ok.output.c_str());
        }
        SX_REQUIRE(ok.exit_code == 0);
        SX_REQUIRE(CountNewlines(ok.output) == 1);
        SX_REQUIRE(ok.output.find("[profile] valid:") != std::string::npos);
        SX_REQUIRE(ok.output.find("schema=blackwall.title-profile/1") != std::string::npos);
        SX_REQUIRE(ok.output.find(valid.version_text) != std::string::npos);
        // Nothing of a boot: no runner log line, no guest exit, no package read.
        SX_REQUIRE(ok.output.find("[Blackwall]") == std::string::npos);
        SX_REQUIRE(ok.output.find("Guest exited") == std::string::npos);
        SX_REQUIRE(ok.output.find("[boot]") == std::string::npos);
    }

    // Each refusal exits 1 with the named parser reason and no boot line.
    struct Refusal {
        const char* name;
        const char* body;
        const char* reason;
    };
    const Refusal refusals[] = {
        {"RUNUNKNOWN860", "{\"version\": 1, \"unknown_future_knob\": true}",
         "unknown title profile key 'unknown_future_knob'"},
        {"RUNVERSION860", "{\"version\": 2}", "unsupported title profile version 2"},
        {"RUNDUP860", "{\"version\": 1, \"hdr10\": true, \"hdr10\": false}",
         "duplicate title profile key 'hdr10'"},
        {"RUNWRONG860", "{\"version\": 1, \"safe_mode\": \"maybe\"}",
         "invalid title profile value for key 'safe_mode'"},
    };
    for (const Refusal& refusal : refusals) {
        const std::string path = TempProfilePath(refusal.name);
        WriteProfile(path, refusal.body);
        const RunnerRun refused = RunRunner({"profile", "validate", path});
        SX_REQUIRE(refused.started);
        SX_REQUIRE(refused.exit_code == 1);
        SX_REQUIRE(CountNewlines(refused.output) == 1);
        SX_REQUIRE(refused.output.find("[profile] refused:") != std::string::npos);
        SX_REQUIRE(refused.output.find(refusal.reason) != std::string::npos);
        SX_REQUIRE(refused.output.find("[Blackwall]") == std::string::npos);
        RemoveProfile(path);
    }

    // A missing file is refused, never reported valid.
    const std::string absent = TempProfilePath("RUNMISSING860");
    RemoveProfile(absent);
    const RunnerRun missing = RunRunner({"profile", "validate", absent});
    SX_REQUIRE(missing.started);
    SX_REQUIRE(missing.exit_code == 1);
    SX_REQUIRE(missing.output.find("cannot read title profile file") != std::string::npos);

    // Usage errors exit 2 with the usage line.
    const std::vector<std::vector<std::string>> usage_cases = {
        {"profile"},
        {"profile", "bogus", v1_path},
        {"profile", "validate"},
        {"profile", "validate", v1_path, "extra"},
    };
    for (const std::vector<std::string>& args : usage_cases) {
        const RunnerRun usage = RunRunner(args);
        SX_REQUIRE(usage.started);
        SX_REQUIRE(usage.exit_code == 2);
        SX_REQUIRE(CountNewlines(usage.output) == 1);
        SX_REQUIRE(usage.output.find("[profile] usage: blackwall profile validate") !=
                   std::string::npos);
    }
}
#endif

// Issue #940: the class B profile drift test. The switch table of
// docs/ENV_SWITCHES.md and the settings catalog enumerate the class B boolean
// exact-1 switches; every one of them must carry a class B profile binding or
// an explicit exemption. The synthetic cases prove the audit fails on an
// unbound switch and passes on the live tree.
void TestClassBProfileDrift() {
    const std::string doc = ReadTextFile(EnvSwitchDocPath());
    SX_REQUIRE(!doc.empty());
    const std::vector<DocSwitchRow> rows = ParseRunnerSwitchRows(doc);
    SX_REQUIRE(!rows.empty());
    std::vector<std::string> docs_exact_one;
    for (const DocSwitchRow& row : rows) {
        if (DocsEffectIsExactOne(row.effect)) docs_exact_one.push_back(row.name);
    }

    const std::vector<blackwall::SettingsCatalogRow>& catalog = blackwall::SettingsCatalog::Rows();
    const std::vector<blackwall::ClassBProfileKey>& bound = blackwall::ClassBProfileKeys();
    std::vector<std::string> exemptions;
    for (const ClassBProfileExemption& item : kClassBProfileExemptions) {
        SX_REQUIRE(item.reason != nullptr && item.reason[0] != '\0');
        exemptions.push_back(item.env_switch);
    }

    const ClassBDriftAudit live =
        AuditClassBProfileDrift(catalog, docs_exact_one, bound, exemptions);
    if (!live.unbound.empty()) {
        std::fprintf(stderr,
                     "[test_title_profile] class B switch without a profile binding or "
                     "exemption: %s\n",
                     live.unbound.front().c_str());
    }
    SX_REQUIRE(live.unbound.empty());
    SX_REQUIRE(live.docs_only.empty());
    SX_REQUIRE(live.catalog_only.empty());
    // The live tree really carries a large exact-1 class B set, so an emptied
    // switch table or catalog cannot make this check pass silently.
    SX_REQUIRE(docs_exact_one.size() >= 30);

    // Every binding names a documented runner switch and lowers its switch
    // name to the profile key.
    for (const blackwall::ClassBProfileKey& key : bound) {
        const std::string env_name = key.env_switch;
        bool documented = false;
        for (const DocSwitchRow& row : rows) {
            if (row.name == env_name) {
                documented = true;
                break;
            }
        }
        if (!documented) {
            std::fprintf(stderr, "[test_title_profile] profile binding is not a runner switch row: %s\n",
                         env_name.c_str());
        }
        SX_REQUIRE(documented);
        SX_REQUIRE(env_name.rfind("BLACKWALL_", 0) == 0);
        std::string expected = env_name.substr(10);
        for (char& c : expected) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        SX_REQUIRE(expected == key.profile_key);
    }

    // Every exemption names an exact-1 switch no binding covers, exactly once,
    // so an exemption can never shadow a binding or go stale.
    for (const std::string& exempt : exemptions) {
        bool exact_one = false;
        for (const std::string& name : docs_exact_one) {
            if (name == exempt) {
                exact_one = true;
                break;
            }
        }
        if (!exact_one) {
            std::fprintf(stderr, "[test_title_profile] exemption is not an exact-1 switch: %s\n",
                         exempt.c_str());
        }
        SX_REQUIRE(exact_one);
        for (const blackwall::ClassBProfileKey& key : bound) {
            SX_REQUIRE(exempt != key.env_switch);
        }
    }
    SX_REQUIRE(SortedUnique(exemptions).size() == exemptions.size());

    // Synthetic unbound switch: a new exact-1 boolean switch in the catalog
    // and the switch table with no binding and no exemption must fail.
    {
        std::vector<blackwall::SettingsCatalogRow> synthetic = catalog;
        synthetic.push_back({"BLACKWALL_SYNTHETIC_UNBOUND_SWITCH", "bool", "off",
                             "Exact 1 arms a synthetic class B switch.", "none",
                             "read at use", "src/synthetic.cpp"});
        std::vector<std::string> docs_synthetic = docs_exact_one;
        docs_synthetic.push_back("BLACKWALL_SYNTHETIC_UNBOUND_SWITCH");
        const ClassBDriftAudit audit =
            AuditClassBProfileDrift(synthetic, docs_synthetic, bound, exemptions);
        SX_REQUIRE(audit.unbound.size() == 1);
        SX_REQUIRE(audit.unbound[0] == "BLACKWALL_SYNTHETIC_UNBOUND_SWITCH");
        SX_REQUIRE(audit.docs_only.empty());
        SX_REQUIRE(audit.catalog_only.empty());

        // Adding an explicit exemption clears the finding.
        std::vector<std::string> exempt_synthetic = exemptions;
        exempt_synthetic.push_back("BLACKWALL_SYNTHETIC_UNBOUND_SWITCH");
        const ClassBDriftAudit cleared =
            AuditClassBProfileDrift(synthetic, docs_synthetic, bound, exempt_synthetic);
        SX_REQUIRE(cleared.unbound.empty());

        // A documented exact-1 switch the catalog does not enumerate is caught
        // too, and the catalog side reports the same gap in reverse.
        const ClassBDriftAudit docs_side =
            AuditClassBProfileDrift(catalog, docs_synthetic, bound, exemptions);
        SX_REQUIRE(docs_side.unbound.empty());
        SX_REQUIRE(docs_side.docs_only.size() == 1);
        SX_REQUIRE(docs_side.docs_only[0] == "BLACKWALL_SYNTHETIC_UNBOUND_SWITCH");
        const ClassBDriftAudit catalog_side =
            AuditClassBProfileDrift(synthetic, docs_exact_one, bound, exemptions);
        SX_REQUIRE(catalog_side.unbound.size() == 1);
        SX_REQUIRE(catalog_side.catalog_only.size() == 1);
        SX_REQUIRE(catalog_side.catalog_only[0] == "BLACKWALL_SYNTHETIC_UNBOUND_SWITCH");
    }

    // Synthetic non-candidates: another type, another default or another
    // accepted spelling is not a boolean exact-1 reader and needs no binding.
    {
        const std::vector<blackwall::SettingsCatalogRow> non_candidates = {
            {"BLACKWALL_SYNTHETIC_COUNT", "uint", "0 (off)",
             "A plain positive decimal arms a synthetic count.", "none", "read at use",
             "src/synthetic.cpp"},
            {"BLACKWALL_SYNTHETIC_DEFAULT_ON", "bool", "on",
             "Exact 1 leaves a synthetic default-on switch on.", "none", "read at use",
             "src/synthetic.cpp"},
            {"BLACKWALL_SYNTHETIC_ANY", "bool", "off",
             "A non-empty value not exactly 0 arms a synthetic switch.", "none", "read at use",
             "src/synthetic.cpp"},
        };
        const ClassBDriftAudit audit = AuditClassBProfileDrift(
            non_candidates, std::vector<std::string>(), bound, exemptions);
        SX_REQUIRE(audit.unbound.empty());
        SX_REQUIRE(audit.docs_only.empty());
        SX_REQUIRE(audit.catalog_only.empty());
    }
}

}  // namespace

int main() {
    // --- Parsing: all fields ---
    {
        const std::string path = TempProfilePath("PARSEALL");
        WriteProfile(path, R"({
  "prefer_warp": true,
  "gpu_backend": "vulkan",
  "shader_override_dir": "C:/overrides",
  "skip_bink": false,
  "frame_rate": 60,
  "hdr10": true,
  "present_vsync": false,
  "guest_cpu_topology": "8c16t",
  "in_process": false,
  "import_routing": false,
  "tls_slot0_redirect": false,
  "headless": true
})");

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.prefer_warp.has_value() && *profile.prefer_warp == true);
        SX_REQUIRE(profile.gpu_backend.has_value() && *profile.gpu_backend == "vulkan");
        SX_REQUIRE(profile.shader_override_dir.has_value() &&
                   *profile.shader_override_dir == "C:/overrides");
        SX_REQUIRE(profile.skip_bink.has_value() && *profile.skip_bink == false);
        SX_REQUIRE(profile.frame_rate.has_value() && *profile.frame_rate == 60);
        SX_REQUIRE(profile.hdr10.has_value() && *profile.hdr10 == true);
        SX_REQUIRE(profile.present_vsync.has_value() && *profile.present_vsync == false);
        SX_REQUIRE(profile.guest_cpu_topology.has_value() && *profile.guest_cpu_topology == "8c16t");
        SX_REQUIRE(profile.in_process.has_value() && *profile.in_process == false);
        SX_REQUIRE(profile.import_routing.has_value() && *profile.import_routing == false);
        SX_REQUIRE(profile.tls_slot0_redirect.has_value() && *profile.tls_slot0_redirect == false);
        SX_REQUIRE(profile.headless.has_value() && *profile.headless == true);
        RemoveProfile(path);
    }

    // --- Parsing: empty object accepted as legacy schema 0 ---
    {
        const std::string path = TempProfilePath("EMPTY");
        WriteProfile(path, "{}");

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.schema_version == blackwall::kTitleProfileMinVersion);
        SX_REQUIRE(!profile.prefer_warp.has_value());
        RemoveProfile(path);
    }

    // --- Issue #588: unknown keys are refused with the key named ---
    {
        const std::string path = TempProfilePath("UNKNOWNKEY");
        WriteProfile(path, "{\"unknown_future_knob\": 1, \"another\": \"x\"}");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("unknown title profile key 'unknown_future_knob'") !=
                   std::string::npos);
        RemoveProfile(path);
    }

    // --- Issue #588: versioned schema validation ---
    {
        const std::string path = TempProfilePath("VERSION");
        WriteProfile(path, "{\"version\": 1, \"safe_mode\": true}");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.schema_version == blackwall::kTitleProfileVersion);
        SX_REQUIRE(profile.safe_mode.has_value() && *profile.safe_mode == true);

        // Version 0 (explicit legacy) accepted and read under the same key set.
        WriteProfile(path, "{\"version\": 0, \"safe_mode\": false}");
        blackwall::TitleProfile legacy;
        st = blackwall::LoadTitleProfile(path, legacy);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(legacy.schema_version == blackwall::kTitleProfileMinVersion);
        SX_REQUIRE(legacy.safe_mode.has_value() && *legacy.safe_mode == false);

        // Unknown version refused with the version and the accepted range named.
        WriteProfile(path, "{\"version\": 2}");
        blackwall::TitleProfile future;
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("unsupported title profile version 2") != std::string::npos);
        SX_REQUIRE(st.message.find("supported: 0 to 1") != std::string::npos);

        // A negative version is refused too.
        WriteProfile(path, "{\"version\": -1}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("unsupported title profile version -1") != std::string::npos);

        // A non-numeric version is refused as malformed.
        WriteProfile(path, "{\"version\": \"1\"}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("title profile version must be a JSON number") !=
                   std::string::npos);

        // Duplicate keys and a duplicate version are refused.
        WriteProfile(path, "{\"version\": 1, \"hdr10\": true, \"hdr10\": false}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("duplicate title profile key 'hdr10'") != std::string::npos);
        WriteProfile(path, "{\"version\": 1, \"version\": 1}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("duplicate title profile key 'version'") != std::string::npos);

        // A bad value for an accepted key is still refused.
        WriteProfile(path, "{\"version\": 1, \"safe_mode\": \"maybe\"}");
        st = blackwall::LoadTitleProfile(path, future);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'safe_mode'") !=
                   std::string::npos);
        RemoveProfile(path);
    }

    // --- Parsing: missing file is not an error ---
    {
        const std::string path = TempProfilePath("DOESNOTEXIST");
        RemoveProfile(path);
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(!profile.prefer_warp.has_value());
    }

    // --- Parsing: malformed JSON ---
    {
        const std::string path = TempProfilePath("MALFORMED");
        WriteProfile(path, "{not json");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        RemoveProfile(path);
    }

    // --- Parsing: non-object JSON is an error ---
    {
        const std::string path = TempProfilePath("ARRAY");
        WriteProfile(path, "[1, 2, 3]");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        RemoveProfile(path);
    }

    // --- Precedence: profile field is not published when env already set ---
    {
        const std::string path = TempProfilePath("PRECEDENCE");
        WriteProfile(path, "{\"prefer_warp\": true, \"skip_bink\": false}");
        _putenv_s("BLACKWALL_PREFER_WARP", "0");
        _putenv_s("BLACKWALL_SKIP_BINK", "1");

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.prefer_warp.has_value() && *profile.prefer_warp == true);
        SX_REQUIRE(profile.skip_bink.has_value() && *profile.skip_bink == false);

        blackwall::PublishProfileEnvironment(profile);
        // Env already set: profile must not override it.
        char buffer[16] = {};
#if defined(_WIN32)
        const unsigned long read1 =
            GetEnvironmentVariableA("BLACKWALL_PREFER_WARP", buffer, sizeof(buffer));
        SX_REQUIRE(read1 != 0 && std::string(buffer) == "0");
        const unsigned long read2 =
            GetEnvironmentVariableA("BLACKWALL_SKIP_BINK", buffer, sizeof(buffer));
        SX_REQUIRE(read2 != 0 && std::string(buffer) == "1");
#else
        const char* v = std::getenv("BLACKWALL_PREFER_WARP");
        SX_REQUIRE(v != nullptr && std::string(v) == "0");
        v = std::getenv("BLACKWALL_SKIP_BINK");
        SX_REQUIRE(v != nullptr && std::string(v) == "1");
#endif
        RemoveProfile(path);
    }

    // --- Precedence: profile field published when env absent ---
    {
        const std::string path = TempProfilePath("PUBLISH");
        WriteProfile(path, "{\"hdr10\": true, \"present_vsync\": false, \"guest_cpu_topology\": \"smt-off\"}");
#if defined(_WIN32)
        SetEnvironmentVariableA("BLACKWALL_HDR10", nullptr);
        SetEnvironmentVariableA("BLACKWALL_PRESENT_VSYNC", nullptr);
        SetEnvironmentVariableA("BLACKWALL_GUEST_CPU_TOPOLOGY", nullptr);
#else
        unsetenv("BLACKWALL_HDR10");
        unsetenv("BLACKWALL_PRESENT_VSYNC");
        unsetenv("BLACKWALL_GUEST_CPU_TOPOLOGY");
#endif

        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        blackwall::PublishProfileEnvironment(profile);
#if defined(_WIN32)
        char buffer[16] = {};
        const unsigned long read1 =
            GetEnvironmentVariableA("BLACKWALL_HDR10", buffer, sizeof(buffer));
        SX_REQUIRE(read1 != 0 && std::string(buffer) == "1");
        const unsigned long read3 =
            GetEnvironmentVariableA("BLACKWALL_PRESENT_VSYNC", buffer, sizeof(buffer));
        SX_REQUIRE(read3 != 0 && std::string(buffer) == "0");
        char topology[16] = {};
        const unsigned long read4 = GetEnvironmentVariableA("BLACKWALL_GUEST_CPU_TOPOLOGY", topology,
                                                            sizeof(topology));
        SX_REQUIRE(read4 != 0 && std::string(topology) == "smt-off");
#else
        const char* v = std::getenv("BLACKWALL_HDR10");
        SX_REQUIRE(v != nullptr && std::string(v) == "1");
        v = std::getenv("BLACKWALL_PRESENT_VSYNC");
        SX_REQUIRE(v != nullptr && std::string(v) == "0");
        v = std::getenv("BLACKWALL_GUEST_CPU_TOPOLOGY");
        SX_REQUIRE(v != nullptr && std::string(v) == "smt-off");
#endif
        RemoveProfile(path);
    }

    // --- Issues #750 and #940: the class B profile keys parse ---
    {
        const std::string path = TempProfilePath("CLASSB");
        WriteProfile(path, R"({
  "version": 1,
  "capture_frames": true,
  "d3d12x_translate": true,
  "d3d12x_extended_slots": false,
  "d3d12x_format_parity": true,
  "deferred_cmd_lists": true,
  "deferred_release_queue": false,
  "descriptor_mirror": false,
  "frame_log_gpu_us": true,
  "gpu_state_shadow": true,
  "hud": false,
  "input_device_slots": true,
  "memory_wait_watcher": true,
  "mip_residency_guard": false,
  "net_host_sockets": true,
  "pipeline_faulted_list": false,
  "pso_evict": false,
  "residency_priority_policy": true,
  "shader_heap_ceiling": true,
  "spill_arena": false,
  "split_submissions": true,
  "thread_placement": false,
  "trim_spare_heap": false,
  "vram_slabs": true,
  "xmem_filebacked": true,
  "xmem_open_heap": false,
  "xmem_veh_watch": false
})");
        blackwall::TitleProfile profile;
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(profile.schema_version == blackwall::kTitleProfileVersion);
        SX_REQUIRE(profile.capture_frames.has_value() && *profile.capture_frames == true);
        SX_REQUIRE(profile.d3d12x_translate.has_value() && *profile.d3d12x_translate == true);
        SX_REQUIRE(profile.d3d12x_extended_slots.has_value() &&
                   *profile.d3d12x_extended_slots == false);
        SX_REQUIRE(profile.d3d12x_format_parity.has_value() &&
                   *profile.d3d12x_format_parity == true);
        SX_REQUIRE(profile.deferred_cmd_lists.has_value() && *profile.deferred_cmd_lists == true);
        SX_REQUIRE(profile.deferred_release_queue.has_value() &&
                   *profile.deferred_release_queue == false);
        SX_REQUIRE(profile.descriptor_mirror.has_value() && *profile.descriptor_mirror == false);
        SX_REQUIRE(profile.frame_log_gpu_us.has_value() && *profile.frame_log_gpu_us == true);
        SX_REQUIRE(profile.gpu_state_shadow.has_value() && *profile.gpu_state_shadow == true);
        SX_REQUIRE(profile.hud.has_value() && *profile.hud == false);
        SX_REQUIRE(profile.input_device_slots.has_value() && *profile.input_device_slots == true);
        SX_REQUIRE(profile.memory_wait_watcher.has_value() && *profile.memory_wait_watcher == true);
        SX_REQUIRE(profile.mip_residency_guard.has_value() && *profile.mip_residency_guard == false);
        SX_REQUIRE(profile.net_host_sockets.has_value() && *profile.net_host_sockets == true);
        SX_REQUIRE(profile.pipeline_faulted_list.has_value() &&
                   *profile.pipeline_faulted_list == false);
        SX_REQUIRE(profile.pso_evict.has_value() && *profile.pso_evict == false);
        SX_REQUIRE(profile.residency_priority_policy.has_value() &&
                   *profile.residency_priority_policy == true);
        SX_REQUIRE(profile.shader_heap_ceiling.has_value() &&
                   *profile.shader_heap_ceiling == true);
        SX_REQUIRE(profile.spill_arena.has_value() && *profile.spill_arena == false);
        SX_REQUIRE(profile.split_submissions.has_value() && *profile.split_submissions == true);
        SX_REQUIRE(profile.thread_placement.has_value() && *profile.thread_placement == false);
        SX_REQUIRE(profile.trim_spare_heap.has_value() && *profile.trim_spare_heap == false);
        SX_REQUIRE(profile.vram_slabs.has_value() && *profile.vram_slabs == true);
        SX_REQUIRE(profile.xmem_filebacked.has_value() && *profile.xmem_filebacked == true);
        SX_REQUIRE(profile.xmem_open_heap.has_value() && *profile.xmem_open_heap == false);
        SX_REQUIRE(profile.xmem_veh_watch.has_value() && *profile.xmem_veh_watch == false);
        RemoveProfile(path);
    }

    // --- Issue #940: the input device slots key, environment precedence and refusal ---
    {
        const char* kEnv = "BLACKWALL_INPUT_DEVICE_SLOTS";
        UnsetEnvVar(kEnv);
        const std::string path = TempProfilePath("INPUTSLOTS940");
        WriteProfile(path, "{\"version\": 1, \"input_device_slots\": true}");
        blackwall::TitleProfile profile;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, profile).ok());
        SX_REQUIRE(profile.input_device_slots.has_value() &&
                   *profile.input_device_slots == true);

        // The key publishes 1 to the switch when the environment is unset.
        blackwall::PublishProfileEnvironment(profile);
        SX_REQUIRE(ReadEnvVar(kEnv) == "1");

        // An existing environment value beats the profile key on publication
        // and in the resolver (CLI > environment > profile > default).
        UnsetEnvVar(kEnv);
        SetEnvVar(kEnv, "0");
        blackwall::PublishProfileEnvironment(profile);
        SX_REQUIRE(ReadEnvVar(kEnv) == "0");
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, profile.input_device_slots,
                                                   kEnv, false));
        UnsetEnvVar(kEnv);
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, profile.input_device_slots,
                                                  kEnv, false));

        // A non-boolean value is refused by key.
        WriteProfile(path, "{\"version\": 1, \"input_device_slots\": \"maybe\"}");
        blackwall::TitleProfile refused;
        auto st = blackwall::LoadTitleProfile(path, refused);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'input_device_slots'") !=
                   std::string::npos);
        WriteProfile(path, "{\"version\": 1, \"input_device_slots\": 5}");
        st = blackwall::LoadTitleProfile(path, refused);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'input_device_slots'") !=
                   std::string::npos);
        RemoveProfile(path);
        UnsetEnvVar(kEnv);
    }

    // --- Issue #940: the two count switches publish 1 or 0 from a boolean key ---
    {
        const std::string path = TempProfilePath("COUNTKEYS940");
        UnsetEnvVar("BLACKWALL_CAPTURE_FRAMES");
        UnsetEnvVar("BLACKWALL_HUD");
        WriteProfile(path, "{\"version\": 1, \"capture_frames\": true, \"hud\": true}");
        blackwall::TitleProfile profile;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, profile).ok());
        blackwall::PublishProfileEnvironment(profile);
        SX_REQUIRE(ReadEnvVar("BLACKWALL_CAPTURE_FRAMES") == "1");
        SX_REQUIRE(ReadEnvVar("BLACKWALL_HUD") == "1");
        UnsetEnvVar("BLACKWALL_CAPTURE_FRAMES");
        UnsetEnvVar("BLACKWALL_HUD");
        WriteProfile(path, "{\"version\": 1, \"capture_frames\": false, \"hud\": false}");
        blackwall::TitleProfile off;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, off).ok());
        blackwall::PublishProfileEnvironment(off);
        SX_REQUIRE(ReadEnvVar("BLACKWALL_CAPTURE_FRAMES") == "0");
        SX_REQUIRE(ReadEnvVar("BLACKWALL_HUD") == "0");
        // A larger count in the environment keeps precedence over the key.
        UnsetEnvVar("BLACKWALL_CAPTURE_FRAMES");
        UnsetEnvVar("BLACKWALL_HUD");
        SetEnvVar("BLACKWALL_HUD", "30");
        blackwall::PublishProfileEnvironment(profile);
        SX_REQUIRE(ReadEnvVar("BLACKWALL_HUD") == "30");
        UnsetEnvVar("BLACKWALL_CAPTURE_FRAMES");
        UnsetEnvVar("BLACKWALL_HUD");
        RemoveProfile(path);
    }

    // --- Issue #750: a class B key refuses a wrong value type and a duplicate ---
    {
        const std::string path = TempProfilePath("CLASSBBAD");
        blackwall::TitleProfile profile;
        WriteProfile(path, "{\"version\": 1, \"d3d12x_translate\": \"maybe\"}");
        auto st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'd3d12x_translate'") !=
                   std::string::npos);
        WriteProfile(path, "{\"version\": 1, \"pso_evict\": 5}");
        st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("invalid title profile value for key 'pso_evict'") !=
                   std::string::npos);
        WriteProfile(path, "{\"version\": 1, \"pso_evict\": true, \"pso_evict\": false}");
        st = blackwall::LoadTitleProfile(path, profile);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.message.find("duplicate title profile key 'pso_evict'") !=
                   std::string::npos);
        RemoveProfile(path);
    }

    // --- Issue #750: every class B key publishes to its switch when the environment is unset ---
    {
        const std::vector<blackwall::ClassBProfileKey>& keys = blackwall::ClassBProfileKeys();
        SX_REQUIRE(keys.size() == 26);
        for (const blackwall::ClassBProfileKey& key : keys) {
            SX_REQUIRE(std::string(key.env_switch).rfind("BLACKWALL_", 0) == 0);
            UnsetEnvVar(key.env_switch);
            SX_REQUIRE(ReadEnvVar(key.env_switch).empty());
        }

        // All true publishes "1" to every switch; all false publishes "0".
        const std::string path = TempProfilePath("CLASSBPUBLISH");
        std::string all_true = "{\"version\": 1";
        std::string all_false = "{\"version\": 1";
        for (const blackwall::ClassBProfileKey& key : keys) {
            all_true += ", \"" + std::string(key.profile_key) + "\": true";
            all_false += ", \"" + std::string(key.profile_key) + "\": false";
        }
        all_true += "}";
        all_false += "}";

        WriteProfile(path, all_true);
        blackwall::TitleProfile profile;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, profile).ok());
        blackwall::PublishProfileEnvironment(profile);
        for (const blackwall::ClassBProfileKey& key : keys) {
            if (ReadEnvVar(key.env_switch) != "1") {
                std::fprintf(stderr, "[test_title_profile] switch not published as 1: %s=%s\n",
                             key.env_switch, ReadEnvVar(key.env_switch).c_str());
            }
            SX_REQUIRE(ReadEnvVar(key.env_switch) == "1");
        }

        for (const blackwall::ClassBProfileKey& key : keys) UnsetEnvVar(key.env_switch);
        WriteProfile(path, all_false);
        blackwall::TitleProfile profile_false;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, profile_false).ok());
        blackwall::PublishProfileEnvironment(profile_false);
        for (const blackwall::ClassBProfileKey& key : keys) {
            if (ReadEnvVar(key.env_switch) != "0") {
                std::fprintf(stderr, "[test_title_profile] switch not published as 0: %s=%s\n",
                             key.env_switch, ReadEnvVar(key.env_switch).c_str());
            }
            SX_REQUIRE(ReadEnvVar(key.env_switch) == "0");
        }
        for (const blackwall::ClassBProfileKey& key : keys) UnsetEnvVar(key.env_switch);
        RemoveProfile(path);
    }

    // --- Issue #750: precedence explicit CLI > environment > profile key > default ---
    {
        const char* kEnv = "BLACKWALL_SHADER_HEAP_CEILING";
        UnsetEnvVar(kEnv);

        // Default wins when nothing sets the key: off.
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, std::nullopt, kEnv, false));
        // Profile key beats the default.
        blackwall::TitleProfile profile;
        profile.shader_heap_ceiling = true;
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        // Environment beats the profile key, both spellings and case-insensitive.
        SetEnvVar(kEnv, "0");
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        SetEnvVar(kEnv, "OFF");
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        SetEnvVar(kEnv, "yes");
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, std::nullopt, kEnv, false));
        // An unrecognised or empty environment value falls through to the profile key.
        SetEnvVar(kEnv, "maybe");
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(std::nullopt, std::nullopt, kEnv, false));
        SetEnvVar(kEnv, "");
        SX_REQUIRE(blackwall::ResolveClassBSwitch(std::nullopt, profile.shader_heap_ceiling, kEnv, false));
        // Explicit CLI override beats the environment and the profile key.
        SetEnvVar(kEnv, "1");
        SX_REQUIRE(!blackwall::ResolveClassBSwitch(false, profile.shader_heap_ceiling, kEnv, false));
        SetEnvVar(kEnv, "0");
        profile.shader_heap_ceiling = false;
        SX_REQUIRE(blackwall::ResolveClassBSwitch(true, profile.shader_heap_ceiling, kEnv, false));
        UnsetEnvVar(kEnv);

        // Publication: the profile sets the switch only when the environment is
        // unset, so an inherited environment value keeps precedence.
        const std::string path = TempProfilePath("CLASSBPRECEDENCE");
        WriteProfile(path, "{\"version\": 1, \"shader_heap_ceiling\": true}");
        UnsetEnvVar(kEnv);
        blackwall::TitleProfile published;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, published).ok());
        blackwall::PublishProfileEnvironment(published);
        SX_REQUIRE(ReadEnvVar(kEnv) == "1");
        UnsetEnvVar(kEnv);
        SetEnvVar(kEnv, "0");
        blackwall::PublishProfileEnvironment(published);
        SX_REQUIRE(ReadEnvVar(kEnv) == "0");
        UnsetEnvVar(kEnv);
        RemoveProfile(path);
    }

    // --- Issue #860: the schema tag, the checked-in examples and the validate verb ---
    {
        SX_REQUIRE(std::string(blackwall::kTitleProfileSchema) == "blackwall.title-profile/1");
        const std::string v1_path = FixturePath("valid-v1.json");
        const std::string v0_path = FixturePath("legacy-v0.json");

        // Both checked-in examples validate through the one parser.
        int version = -1;
        SX_REQUIRE(blackwall::ValidateTitleProfileFile(v1_path, &version).ok());
        SX_REQUIRE(version == blackwall::kTitleProfileVersion);
        version = -1;
        SX_REQUIRE(blackwall::ValidateTitleProfileFile(v0_path, &version).ok());
        SX_REQUIRE(version == blackwall::kTitleProfileMinVersion);

        // The v1 example parses through the public parser entry into fields.
        std::string v1_text;
        {
            std::ifstream file(v1_path, std::ios::binary);
            SX_REQUIRE(file.good());
            v1_text.assign(std::istreambuf_iterator<char>(file),
                           std::istreambuf_iterator<char>());
        }
        blackwall::TitleProfile parsed;
        int parsed_version = -1;
        SX_REQUIRE(blackwall::ParseTitleProfileJson(v1_text, parsed, &parsed_version).ok());
        SX_REQUIRE(parsed_version == blackwall::kTitleProfileVersion);
        SX_REQUIRE(parsed.prefer_warp.has_value() && *parsed.prefer_warp == true);
        SX_REQUIRE(parsed.gpu_backend.has_value() && *parsed.gpu_backend == "vulkan");
        SX_REQUIRE(parsed.frame_rate.has_value() && *parsed.frame_rate == 60);
        SX_REQUIRE(parsed.package_drive.has_value() && *parsed.package_drive == 'G');
        SX_REQUIRE(parsed.safe_mode.has_value() && *parsed.safe_mode == false);
        SX_REQUIRE(parsed.xmem_open_heap.has_value() && *parsed.xmem_open_heap == false);

        // A missing file is refused by name, unlike the boot loader's optional lookup.
        version = -1;
        const blackwall::Status missing =
            blackwall::ValidateTitleProfileFile(TempProfilePath("NOSUCHFILE860"), &version);
        SX_REQUIRE(!missing.ok());
        SX_REQUIRE(missing.message.find("cannot read title profile file") != std::string::npos);

        // CLI handler: valid v1 and legacy v0 exit 0 with one result line each.
        const CliResult v1_cli = RunProfileCli({"profile", "validate", v1_path});
        SX_REQUIRE(v1_cli.code == 0);
        SX_REQUIRE(v1_cli.err.empty());
        SX_REQUIRE(CountNewlines(v1_cli.out) == 1);
        SX_REQUIRE(v1_cli.out.find("[profile] valid:") != std::string::npos);
        SX_REQUIRE(v1_cli.out.find("schema=blackwall.title-profile/1") != std::string::npos);
        SX_REQUIRE(v1_cli.out.find("version=1") != std::string::npos);
        const CliResult v0_cli = RunProfileCli({"profile", "validate", v0_path});
        SX_REQUIRE(v0_cli.code == 0);
        SX_REQUIRE(v0_cli.err.empty());
        SX_REQUIRE(CountNewlines(v0_cli.out) == 1);
        SX_REQUIRE(v0_cli.out.find("version=0") != std::string::npos);

        // Refusals: exit 1, the parser reason on stderr, one line, nothing on stdout.
        struct Refusal {
            const char* name;
            const char* body;
            const char* reason;
        };
        const Refusal refusals[] = {
            {"UNKNOWNKEY860", "{\"version\": 1, \"unknown_future_knob\": true}",
             "unknown title profile key 'unknown_future_knob'"},
            {"VERSION860", "{\"version\": 2}", "unsupported title profile version 2"},
            {"DUPLICATE860", "{\"version\": 1, \"hdr10\": true, \"hdr10\": false}",
             "duplicate title profile key 'hdr10'"},
            {"WRONGTYPE860", "{\"version\": 1, \"safe_mode\": \"maybe\"}",
             "invalid title profile value for key 'safe_mode'"},
        };
        for (const Refusal& refusal : refusals) {
            const std::string path = TempProfilePath(refusal.name);
            WriteProfile(path, refusal.body);
            const CliResult refused = RunProfileCli({"profile", "validate", path});
            SX_REQUIRE(refused.code == 1);
            SX_REQUIRE(refused.out.empty());
            SX_REQUIRE(CountNewlines(refused.err) == 1);
            SX_REQUIRE(refused.err.find("[profile] refused:") != std::string::npos);
            if (refused.err.find(refusal.reason) == std::string::npos) {
                std::fprintf(stderr, "[test_title_profile] refusal reason missing: %s\n",
                             refused.err.c_str());
            }
            SX_REQUIRE(refused.err.find(refusal.reason) != std::string::npos);
            RemoveProfile(path);
        }

        // Usage errors: exit 2, one usage line on stderr, nothing on stdout.
        const std::vector<std::vector<std::string>> usage_cases = {
            {"profile"},
            {"profile", "bogus", v1_path},
            {"profile", "validate"},
            {"profile", "validate", v1_path, "extra"},
            {"profile", "validate", ""},
        };
        for (const std::vector<std::string>& args : usage_cases) {
            const CliResult usage = RunProfileCli(args);
            SX_REQUIRE(usage.code == 2);
            SX_REQUIRE(usage.out.empty());
            SX_REQUIRE(CountNewlines(usage.err) == 1);
            SX_REQUIRE(usage.err.find("[profile] usage: blackwall profile validate") !=
                       std::string::npos);
        }
    }

    // --- Issue #1155: cache_dir resolves the warm cache directory ---
    {
        UnsetEnvVar("BLACKWALL_PIPELINE_BOOK");
        const std::string path = TempProfilePath("CACHEDIR1155");
        WriteProfile(path, "{\"version\": 1, \"cache_dir\": \"profile-warm-cache\"}");
        blackwall::TitleProfile profile;
        SX_REQUIRE(blackwall::LoadTitleProfile(path, profile).ok());
        SX_REQUIRE(profile.cache_dir.has_value() && *profile.cache_dir == "profile-warm-cache");

        // The profile key resolves before the run directory and publishes when
        // no caller value exists.
        SX_REQUIRE(blackwall::ResolveWarmCacheDirectory(profile, "run/dir") ==
                   "profile-warm-cache");
        SX_REQUIRE(blackwall::PublishWarmCacheDirectory(profile, "run/dir"));
        SX_REQUIRE(ReadEnvVar("BLACKWALL_PIPELINE_BOOK") == "profile-warm-cache");

        // A caller value wins over the profile and is never overwritten.
        SetEnvVar("BLACKWALL_PIPELINE_BOOK", "caller/dir");
        SX_REQUIRE(blackwall::ResolveWarmCacheDirectory(profile, "run/dir") == "caller/dir");
        SX_REQUIRE(!blackwall::PublishWarmCacheDirectory(profile, "run/dir"));
        SX_REQUIRE(ReadEnvVar("BLACKWALL_PIPELINE_BOOK") == "caller/dir");

        // No profile key and no caller value falls back to the run directory.
        UnsetEnvVar("BLACKWALL_PIPELINE_BOOK");
        blackwall::TitleProfile empty_profile;
        SX_REQUIRE(blackwall::ResolveWarmCacheDirectory(empty_profile, "run/dir") == "run/dir");
        SX_REQUIRE(blackwall::PublishWarmCacheDirectory(empty_profile, "run/dir"));
        SX_REQUIRE(ReadEnvVar("BLACKWALL_PIPELINE_BOOK") == "run/dir");

        // No source at all leaves the switch unset and the directory empty.
        UnsetEnvVar("BLACKWALL_PIPELINE_BOOK");
        SX_REQUIRE(blackwall::ResolveWarmCacheDirectory(empty_profile, "").empty());
        SX_REQUIRE(!blackwall::PublishWarmCacheDirectory(empty_profile, ""));
        SX_REQUIRE(ReadEnvVar("BLACKWALL_PIPELINE_BOOK").empty());

        RemoveProfile(path);
    }

#if defined(_WIN32)
    TestProfileValidateThroughRunner();
#endif

    TestClassBProfileDrift();

    std::cout << "[test_title_profile] PASSED\n";
    return 0;
}
