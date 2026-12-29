// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_config.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace lilith {

namespace {

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool IsAllowedGpuBackend(std::string_view val) {
    return val == "d3d12" || val == "vulkan";
}

bool IsAllowedEngine(std::string_view val) {
    return val == "blackwall" || val == "compatibility";
}

bool IsAllowedCompatRenderer(std::string_view val) {
    return val == "auto" || val == "translated" || val == "native";
}

bool IsPathInsideDir(const std::filesystem::path& child, const std::filesystem::path& parent) {
    std::error_code ec;
    const auto canon_child = std::filesystem::weakly_canonical(child, ec);
    if (ec) {
        return false;
    }
    const auto canon_parent = std::filesystem::weakly_canonical(parent, ec);
    if (ec) {
        return false;
    }
    auto it_p = canon_parent.begin();
    auto it_c = canon_child.begin();
    for (; it_p != canon_parent.end(); ++it_p, ++it_c) {
        if (it_c == canon_child.end() || *it_p != *it_c) {
            return false;
        }
    }
    return true;
}

bool PathsEqualCanonical(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ec1;
    std::error_code ec2;
    const auto ca = std::filesystem::weakly_canonical(a, ec1);
    const auto cb = std::filesystem::weakly_canonical(b, ec2);
    if (!ec1 && !ec2) {
        return ca == cb;
    }
    return a.lexically_normal() == b.lexically_normal();
}

// LC-7: Compatibility migration shim for retired keys and v0 files.
bool ApplyLegacyMigrations(json::Value& obj, std::vector<std::string>& warnings) {
    bool migrated = false;
    if (!obj.IsObject()) {
        return false;
    }

    auto migrate_key = [&](const char* old_key, const char* new_key) {
        const json::Value* old_val = obj.Find(old_key);
        if (old_val != nullptr) {
            if (obj.Find(new_key) == nullptr) {
                obj.Set(new_key, *old_val);
            }
            auto& vec = obj.object_val;
            vec.erase(
                std::remove_if(vec.begin(), vec.end(),
                               [&](const auto& kv) { return kv.first == old_key; }),
                vec.end());
            warnings.push_back(std::string("Migrated retired key '") + old_key + "' -> '" + new_key + "'");
            migrated = true;
        }
    };

    migrate_key("runner_exe", "runner_path");
    migrate_key("package_path", "package_dir");
    migrate_key("renderer", "gpu_backend");

    if (const json::Value* legacy_ver = obj.Find("version")) {
        if (obj.Find("schema_version") == nullptr && legacy_ver->IsInt()) {
            obj.Set("schema_version", json::Value::MakeInt(kConfigSchemaVersion));
        }
        auto& vec = obj.object_val;
        vec.erase(
            std::remove_if(vec.begin(), vec.end(),
                           [](const auto& kv) { return kv.first == "version"; }),
            vec.end());
        warnings.push_back("Migrated legacy 'version' field to 'schema_version'");
        migrated = true;
    }

    return migrated;
}

bool IsKnownSchemaKey(std::string_view key) {
    for (const auto& desc : GetConfigSchemaTable()) {
        if (key == desc.key) {
            return true;
        }
    }
    return false;
}

std::uint64_t CurrentPid() {
#if defined(_WIN32)
    return static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(getpid());
#endif
}

}  // namespace

const std::vector<ConfigFieldDesc>& GetConfigSchemaTable() {
    static const std::vector<ConfigFieldDesc> kTable = {
        {"schema_version", ConfigFieldType::kInt, "1", 1, kConfigSchemaVersion, nullptr, "integer in [1, 1]"},
        {"engine", ConfigFieldType::kEnum, "blackwall", 0, 0, "blackwall,compatibility", "one of {blackwall, compatibility}"},
        {"compat_renderer", ConfigFieldType::kEnum, "auto", 0, 0, "auto,translated,native", "one of {auto, translated, native}"},
        {"compat_exe_path", ConfigFieldType::kPath, "", 0, 0, nullptr, "empty or absolute path to title .exe for Blackwall Compatibility"},
        {"runner_path", ConfigFieldType::kPath, "", 0, 0, nullptr, "exists, absolute, .exe on Windows, != launcher, not in package_dir"},
        {"package_dir", ConfigFieldType::kPath, "", 0, 0, nullptr, "exists, directory, contains MicrosoftGame.Config"},
        {"cache_root", ConfigFieldType::kPath, "", 0, 0, nullptr, "absolute, writable directory, != runner_dir"},
        {"data_root", ConfigFieldType::kPath, "", 0, 0, nullptr, "absolute, writable directory, != runner_dir"},
        {"save_root", ConfigFieldType::kPath, "", 0, 0, nullptr, "empty or absolute, writable directory, != runner_dir"},
        {"gpu_backend", ConfigFieldType::kEnum, "d3d12", 0, 0, "d3d12,vulkan", "one of {d3d12, vulkan}"},
        {"frame_cap", ConfigFieldType::kInt, "-1", -1, 1000, nullptr, "integer in [-1, 1000]"},
        {"pipeline_workers", ConfigFieldType::kInt, "0", 0, 128, nullptr, "integer in [0, 128]"},
        {"safe_mode", ConfigFieldType::kBool, "false", 0, 1, nullptr, "boolean"},
        {"auto_safe_mode_retry", ConfigFieldType::kBool, "true", 0, 1, nullptr, "boolean"},
        {"dred_enabled", ConfigFieldType::kBool, "false", 0, 1, nullptr, "boolean"},
        {"dred_countdown", ConfigFieldType::kInt, "0", 0, 10, nullptr, "integer in [0, 10]"},
        {"last_warmup_env_hash", ConfigFieldType::kString, "", 0, 0, nullptr, "hex string"},
        {"last_warmup_utc", ConfigFieldType::kString, "", 0, 0, nullptr, "ISO-8601 UTC timestamp"},
    };
    return kTable;
}

bool ValidatePackageDirectory(const std::filesystem::path& package_dir, std::string& error_out) {
    error_out.clear();
    if (package_dir.empty()) {
        error_out = "Package directory is empty.";
        return false;
    }
    if (!package_dir.is_absolute()) {
        error_out = "Package directory must be an absolute path: " + package_dir.string();
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(package_dir, ec) || ec) {
        error_out = "Package directory does not exist: " + package_dir.string();
        return false;
    }
    if (!std::filesystem::is_directory(package_dir, ec) || ec) {
        error_out = "Package path is not a directory: " + package_dir.string();
        return false;
    }

    bool found_manifest = false;
    for (const auto& entry : std::filesystem::directory_iterator(package_dir, ec)) {
        if (ec) {
            break;
        }
        if (entry.is_regular_file(ec) &&
            ToLowerAscii(entry.path().filename().string()) == "microsoftgame.config") {
            found_manifest = true;
            break;
        }
    }
    if (!found_manifest) {
        error_out = "Package directory is missing MicrosoftGame.Config: " + package_dir.string();
        return false;
    }
    return true;
}

bool IsDirectoryWritable(const std::filesystem::path& dir, bool create_if_missing, std::string& error_out) {
    error_out.clear();
    if (dir.empty()) {
        error_out = "Directory path is empty.";
        return false;
    }
    if (!dir.is_absolute()) {
        error_out = "Directory path must be absolute: " + dir.string();
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        if (create_if_missing) {
            if (!std::filesystem::create_directories(dir, ec) || ec) {
                error_out = "Cannot create directory '" + dir.string() + "': " + ec.message();
                return false;
            }
        } else {
            error_out = "Directory does not exist: " + dir.string();
            return false;
        }
    }
    if (!std::filesystem::is_directory(dir, ec) || ec) {
        error_out = "Path is not a directory: " + dir.string();
        return false;
    }

    static std::atomic<std::uint64_t> probe_seq{0};
    const std::string probe_name =
        ".lilith_write_probe_" + std::to_string(CurrentPid()) + "_" +
        std::to_string(probe_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path probe_path = dir / probe_name;
    {
        std::ofstream ofs(probe_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            error_out = "Directory is not writable: " + dir.string();
            return false;
        }
        ofs << "ok";
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(probe_path, ec);
            error_out = "Directory write probe failed: " + dir.string();
            return false;
        }
    }
    std::filesystem::remove(probe_path, ec);
    return true;
}

ConfigLoadResult LoadConfigFromString(std::string_view json_text) {
    ConfigLoadResult res;
    json::Value root;
    std::string parse_err;
    if (!json::Parse(json_text, root, parse_err)) {
        res.error = "Config JSON parse error: " + parse_err;
        return res;
    }
    if (!root.IsObject()) {
        res.error = "Config root must be a JSON object.";
        return res;
    }

    res.migrated = ApplyLegacyMigrations(root, res.warnings);
    if (res.migrated) {
        res.modified_on_load = true;
    }

    LauncherConfig cfg;

    auto read_clamped_int = [&](const char* key, int default_val, int min_val, int max_val, int& out_val) {
        const json::Value* v = root.Find(key);
        if (v == nullptr) {
            out_val = default_val;
            return;
        }
        if (!v->IsInt()) {
            out_val = default_val;
            res.modified_on_load = true;
            res.warnings.push_back(std::string("Config key '") + key + "' had invalid type; reset to default.");
            return;
        }
        const std::int64_t raw = v->int_val;
        const std::int64_t clamped = std::clamp<std::int64_t>(raw, min_val, max_val);
        if (clamped != raw) {
            res.modified_on_load = true;
            res.warnings.push_back(std::string("Config key '") + key + "' clamped from " +
                                   std::to_string(raw) + " to " + std::to_string(clamped) + ".");
        }
        out_val = static_cast<int>(clamped);
    };

    auto read_string = [&](const char* key, std::string& out_val) {
        const json::Value* v = root.Find(key);
        if (v == nullptr) {
            return;
        }
        if (!v->IsString()) {
            res.modified_on_load = true;
            res.warnings.push_back(std::string("Config key '") + key + "' had invalid type; reset to default.");
            return;
        }
        out_val = v->string_val;
    };

    auto read_bool = [&](const char* key, bool default_val, bool& out_val) {
        const json::Value* v = root.Find(key);
        if (v == nullptr) {
            out_val = default_val;
            return;
        }
        if (!v->IsBool()) {
            out_val = default_val;
            res.modified_on_load = true;
            res.warnings.push_back(std::string("Config key '") + key + "' had invalid type; reset to default.");
            return;
        }
        out_val = v->bool_val;
    };

    read_clamped_int("schema_version", kConfigSchemaVersion, 1, kConfigSchemaVersion, cfg.schema_version);
    if (const json::Value* ve = root.Find("engine")) {
        if (!ve->IsString()) {
            cfg.engine = "blackwall";
            res.modified_on_load = true;
            res.warnings.push_back("Config key 'engine' had invalid type; reset to 'blackwall'.");
        } else {
            const std::string lower = ToLowerAscii(ve->string_val);
            if (!IsAllowedEngine(lower)) {
                cfg.engine = "blackwall";
                res.modified_on_load = true;
                res.warnings.push_back("Config key 'engine' unsupported value '" + ve->string_val +
                                       "'; clamped to 'blackwall'.");
            } else {
                if (lower != ve->string_val) {
                    res.modified_on_load = true;
                }
                cfg.engine = lower;
            }
        }
    }
    if (const json::Value* vr = root.Find("compat_renderer")) {
        if (!vr->IsString()) {
            cfg.compat_renderer = "auto";
            res.modified_on_load = true;
            res.warnings.push_back("Config key 'compat_renderer' had invalid type; reset to 'auto'.");
        } else {
            const std::string lower = ToLowerAscii(vr->string_val);
            if (!IsAllowedCompatRenderer(lower)) {
                cfg.compat_renderer = "auto";
                res.modified_on_load = true;
                res.warnings.push_back("Config key 'compat_renderer' unsupported value '" + vr->string_val +
                                       "'; clamped to 'auto'.");
            } else {
                if (lower != vr->string_val) {
                    res.modified_on_load = true;
                }
                cfg.compat_renderer = lower;
            }
        }
    }
    read_string("compat_exe_path", cfg.compat_exe_path);
    read_string("runner_path", cfg.runner_path);
    read_string("package_dir", cfg.package_dir);
    read_string("cache_root", cfg.cache_root);
    read_string("data_root", cfg.data_root);
    read_string("save_root", cfg.save_root);

    if (const json::Value* vb = root.Find("gpu_backend")) {
        if (!vb->IsString()) {
            cfg.gpu_backend = "d3d12";
            res.modified_on_load = true;
            res.warnings.push_back("Config key 'gpu_backend' had invalid type; reset to 'd3d12'.");
        } else {
            const std::string lower = ToLowerAscii(vb->string_val);
            if (!IsAllowedGpuBackend(lower)) {
                cfg.gpu_backend = "d3d12";
                res.modified_on_load = true;
                res.warnings.push_back("Config key 'gpu_backend' unsupported value '" + vb->string_val +
                                       "'; clamped to 'd3d12'.");
            } else {
                if (lower != vb->string_val) {
                    res.modified_on_load = true;
                }
                cfg.gpu_backend = lower;
            }
        }
    }

    read_clamped_int("frame_cap", -1, -1, 1000, cfg.frame_cap);
    read_clamped_int("pipeline_workers", 0, 0, 128, cfg.pipeline_workers);
    read_bool("safe_mode", false, cfg.safe_mode);
    read_bool("auto_safe_mode_retry", true, cfg.auto_safe_mode_retry);
    read_bool("dred_enabled", false, cfg.dred_enabled);
    read_clamped_int("dred_countdown", 0, 0, 10, cfg.dred_countdown);
    read_string("last_warmup_env_hash", cfg.last_warmup_env_hash);
    read_string("last_warmup_utc", cfg.last_warmup_utc);

    // LC-1: Preserve unknown keys in memory.
    for (const auto& kv : root.object_val) {
        if (!IsKnownSchemaKey(kv.first)) {
            cfg.unknown_fields.push_back(kv);
        }
    }

    res.ok = true;
    res.config = std::move(cfg);
    return res;
}

std::string SerializeConfig(const LauncherConfig& cfg) {
    json::Value obj = json::Value::MakeObject();
    obj.Set("schema_version", json::Value::MakeInt(cfg.schema_version));
    obj.Set("engine", json::Value::MakeString(cfg.engine));
    obj.Set("compat_renderer", json::Value::MakeString(cfg.compat_renderer));
    obj.Set("compat_exe_path", json::Value::MakeString(cfg.compat_exe_path));
    obj.Set("runner_path", json::Value::MakeString(cfg.runner_path));
    obj.Set("package_dir", json::Value::MakeString(cfg.package_dir));
    obj.Set("cache_root", json::Value::MakeString(cfg.cache_root));
    obj.Set("data_root", json::Value::MakeString(cfg.data_root));
    obj.Set("save_root", json::Value::MakeString(cfg.save_root));
    obj.Set("gpu_backend", json::Value::MakeString(cfg.gpu_backend));
    obj.Set("frame_cap", json::Value::MakeInt(cfg.frame_cap));
    obj.Set("pipeline_workers", json::Value::MakeInt(cfg.pipeline_workers));
    obj.Set("safe_mode", json::Value::MakeBool(cfg.safe_mode));
    obj.Set("auto_safe_mode_retry", json::Value::MakeBool(cfg.auto_safe_mode_retry));
    obj.Set("dred_enabled", json::Value::MakeBool(cfg.dred_enabled));
    obj.Set("dred_countdown", json::Value::MakeInt(cfg.dred_countdown));
    obj.Set("last_warmup_env_hash", json::Value::MakeString(cfg.last_warmup_env_hash));
    obj.Set("last_warmup_utc", json::Value::MakeString(cfg.last_warmup_utc));
    for (const auto& kv : cfg.unknown_fields) {
        if (!IsKnownSchemaKey(kv.first)) {
            obj.Set(kv.first, kv.second);
        }
    }
    return json::Serialize(obj, 2);
}

bool ValidateConfigForSave(
    const LauncherConfig& cfg,
    const ConfigValidationOptions& opts,
    std::vector<std::string>& errors_out) {
    errors_out.clear();

    if (cfg.schema_version < 1 || cfg.schema_version > kConfigSchemaVersion) {
        errors_out.push_back("Unsupported schema_version: " + std::to_string(cfg.schema_version));
    }
    if (!IsAllowedEngine(cfg.engine)) {
        errors_out.push_back("Invalid engine '" + cfg.engine + "' (expected 'blackwall' or 'compatibility').");
    }
    if (!IsAllowedCompatRenderer(cfg.compat_renderer)) {
        errors_out.push_back("Invalid compat_renderer '" + cfg.compat_renderer +
                             "' (expected 'auto', 'translated', or 'native').");
    }
    if (!cfg.compat_exe_path.empty()) {
        const std::filesystem::path cep(cfg.compat_exe_path);
        if (!cep.is_absolute()) {
            errors_out.push_back("compat_exe_path must be an absolute path: " + cfg.compat_exe_path);
        }
#if defined(_WIN32)
        else if (ToLowerAscii(cep.extension().string()) != ".exe") {
            errors_out.push_back("compat_exe_path must have .exe extension: " + cfg.compat_exe_path);
        }
#endif
    }
    if (!IsAllowedGpuBackend(cfg.gpu_backend)) {
        errors_out.push_back("Invalid gpu_backend '" + cfg.gpu_backend + "' (expected 'd3d12' or 'vulkan').");
    }
    if (cfg.frame_cap < -1 || cfg.frame_cap > 1000) {
        errors_out.push_back("frame_cap out of range [-1, 1000]: " + std::to_string(cfg.frame_cap));
    }
    if (cfg.pipeline_workers < 0 || cfg.pipeline_workers > 128) {
        errors_out.push_back("pipeline_workers out of range [0, 128]: " + std::to_string(cfg.pipeline_workers));
    }

    std::filesystem::path runner_dir;
    if (cfg.runner_path.empty()) {
        if (opts.require_runner_path) {
            errors_out.push_back("runner_path is required.");
        }
    } else {
        const std::filesystem::path rp(cfg.runner_path);
        std::error_code ec;
        if (!rp.is_absolute()) {
            errors_out.push_back("runner_path must be an absolute path: " + cfg.runner_path);
        } else if (!std::filesystem::exists(rp, ec) || !std::filesystem::is_regular_file(rp, ec)) {
            errors_out.push_back("runner_path does not exist as a file: " + cfg.runner_path);
        } else {
#if defined(_WIN32)
            if (ToLowerAscii(rp.extension().string()) != ".exe") {
                errors_out.push_back("runner_path must have .exe extension: " + cfg.runner_path);
            }
#endif
            if (!opts.launcher_exe_path.empty() && PathsEqualCanonical(rp, opts.launcher_exe_path)) {
                errors_out.push_back("runner_path must not point to the launcher executable itself.");
            }
            if (!cfg.package_dir.empty() && IsPathInsideDir(rp, std::filesystem::path(cfg.package_dir))) {
                errors_out.push_back("runner_path must not reside inside package_dir.");
            }
            runner_dir = rp.parent_path();
        }
    }

    if (cfg.package_dir.empty()) {
        if (opts.require_package_dir) {
            errors_out.push_back("package_dir is required.");
        }
    } else {
        std::string pkg_err;
        if (!ValidatePackageDirectory(std::filesystem::path(cfg.package_dir), pkg_err)) {
            errors_out.push_back(pkg_err);
        }
    }

    auto check_root = [&](const char* name, const std::string& val) {
        if (val.empty()) {
            return;
        }
        const std::filesystem::path p(val);
        std::string dir_err;
        if (!IsDirectoryWritable(p, true, dir_err)) {
            errors_out.push_back(std::string(name) + ": " + dir_err);
            return;
        }
        if (!runner_dir.empty() && PathsEqualCanonical(p, runner_dir)) {
            errors_out.push_back(std::string(name) + " must not be the runner's own program folder.");
        }
    };

    check_root("cache_root", cfg.cache_root);
    check_root("data_root", cfg.data_root);
    check_root("save_root", cfg.save_root);

    return errors_out.empty();
}

bool AtomicWriteFile(
    const std::filesystem::path& dest,
    std::string_view content,
    std::string& error_out,
    int max_retries) {
    error_out.clear();
    if (dest.empty()) {
        error_out = "Destination path is empty.";
        return false;
    }

    std::error_code ec;
    const std::filesystem::path parent = dest.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            error_out = "Cannot create parent directory '" + parent.string() + "': " + ec.message();
            return false;
        }
    }

    static std::atomic<std::uint64_t> tmp_seq{0};
    const std::string tmp_name =
        dest.filename().string() + ".tmp." + std::to_string(CurrentPid()) + "." +
        std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path = parent.empty() ? std::filesystem::path(tmp_name) : (parent / tmp_name);

    {
        std::FILE* fp = nullptr;
#if defined(_WIN32)
        FILE* raw_fp = nullptr;
        if (_wfopen_s(&raw_fp, tmp_path.c_str(), L"wb") == 0) {
            fp = raw_fp;
        }
#else
        fp = std::fopen(tmp_path.c_str(), "wb");
#endif
        if (fp == nullptr) {
            error_out = "Failed to open temporary file for atomic write: " + tmp_path.string();
            return false;
        }
        std::size_t written = 0;
        if (!content.empty()) {
            written = std::fwrite(content.data(), 1, content.size(), fp);
        }
        const bool write_ok = (written == content.size()) && (std::fflush(fp) == 0);
        if (write_ok) {
#if defined(_WIN32)
            _commit(_fileno(fp));
#else
            fsync(fileno(fp));
#endif
        }
        std::fclose(fp);
        if (!write_ok) {
            std::filesystem::remove(tmp_path, ec);
            error_out = "Failed to write/flush temporary file: " + tmp_path.string();
            return false;
        }
    }

    const int attempts = (std::max)(1, max_retries);
    for (int attempt = 0; attempt < attempts; ++attempt) {
#if defined(_WIN32)
        if (MoveFileExW(
                tmp_path.c_str(),
                dest.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        const DWORD last_err = GetLastError();
        if (attempt + 1 < attempts &&
            (last_err == ERROR_ACCESS_DENIED || last_err == ERROR_SHARING_VIOLATION)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15 * (attempt + 1)));
            continue;
        }
        std::filesystem::remove(tmp_path, ec);
        error_out = "Atomic replace failed (Win32 error " + std::to_string(last_err) + ") for: " + dest.string();
        return false;
#else
        std::filesystem::rename(tmp_path, dest, ec);
        if (!ec) {
            return true;
        }
        if (attempt + 1 < attempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15 * (attempt + 1)));
            continue;
        }
        std::filesystem::remove(tmp_path, ec);
        error_out = "Atomic rename failed: " + ec.message();
        return false;
#endif
    }
    return false;
}

ConfigLoadResult LoadConfigFromFile(
    const std::filesystem::path& path,
    const ConfigValidationOptions& opts) {
    (void)opts;
    ConfigLoadResult res;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        res.ok = true;
        res.modified_on_load = false;
        res.config = LauncherConfig{};
        return res;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        res.error = "Cannot open config file: " + path.string();
        return res;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    res = LoadConfigFromString(ss.str());
    if (!res.ok) {
        return res;
    }

    // LC-3: Rewrite only when at least one value actually changed on load.
    if (res.modified_on_load) {
        std::string write_err;
        if (!AtomicWriteFile(path, SerializeConfig(res.config), write_err)) {
            res.warnings.push_back("Could not persist clamped config: " + write_err);
        }
    }
    return res;
}

bool SaveConfigToFile(
    const std::filesystem::path& path,
    const LauncherConfig& cfg,
    const ConfigValidationOptions& opts,
    std::vector<std::string>& errors_out) {
    if (!ValidateConfigForSave(cfg, opts, errors_out)) {
        return false;
    }
    std::string write_err;
    if (!AtomicWriteFile(path, SerializeConfig(cfg), write_err)) {
        errors_out.push_back(write_err);
        return false;
    }
    return true;
}

std::filesystem::path DefaultLauncherDataDir() {
#if defined(_WIN32)
    auto get_env = [](const char* name) -> std::string {
        DWORD len = GetEnvironmentVariableA(name, nullptr, 0);
        if (len == 0) {
            return {};
        }
        std::string buf(static_cast<std::size_t>(len), '\0');
        DWORD written = GetEnvironmentVariableA(name, buf.data(), len);
        if (written == 0 || written >= len) {
            return {};
        }
        buf.resize(written);
        return buf;
    };
    const std::string local_app_data = get_env("LOCALAPPDATA");
    if (!local_app_data.empty()) {
        return std::filesystem::path(local_app_data) / "Blackwall" / "Lilith";
    }
    const std::string user_profile = get_env("USERPROFILE");
    if (!user_profile.empty()) {
        return std::filesystem::path(user_profile) / "AppData" / "Local" / "Blackwall" / "Lilith";
    }
    return std::filesystem::current_path() / "lilith-data";
#else
    const char* xdg = std::getenv("XDG_DATA_HOME");
    if (xdg != nullptr && xdg[0] != '\0') {
        return std::filesystem::path(xdg) / "blackwall-lilith";
    }
    const char* home = std::getenv("HOME");
    if (home != nullptr && home[0] != '\0') {
        return std::filesystem::path(home) / ".local" / "share" / "blackwall-lilith";
    }
    return std::filesystem::current_path() / "lilith-data";
#endif
}

std::filesystem::path DefaultConfigPath() {
    return DefaultLauncherDataDir() / "lilith_config.json";
}

std::filesystem::path EngineProfileDir(const std::filesystem::path& data_root, std::string_view engine) {
    const std::filesystem::path base = data_root.empty() ? DefaultLauncherDataDir() : data_root;
    const std::string subdir = (engine == "compatibility") ? "compatibility" : "blackwall";
    return base / "profiles" / subdir;
}

}  // namespace lilith
