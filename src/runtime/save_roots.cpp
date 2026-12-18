// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/save_roots.h"

#include <cstdio>
#include <cstdlib>
#include <system_error>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace fs = std::filesystem;

namespace blackwall {

namespace {

// Creates `dir` and every missing parent. False when the directory does not
// exist afterwards or the filesystem refused the call.
bool EnsureDirectory(const fs::path& dir) {
    if (dir.empty()) {
        return false;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        return false;
    }
    const bool is_dir = fs::is_directory(dir, ec);
    return is_dir && !ec;
}

// True for a name the save shim reserves: a staging file. Not a blob.
bool IsReservedSaveMetadataName(const std::string& name) {
    return name.find(kSaveStagingMarker) != std::string::npos;
}

// Reads an environment variable without the CRT's deprecated getenv (this
// source is compiled with warnings as errors). Returns false when unset.
bool ReadEnvValue(const char* name, std::string* out) {
#if defined(_WIN32)
    char* buffer = nullptr;
    size_t size = 0;
    if (_dupenv_s(&buffer, &size, name) != 0 || !buffer) {
        if (buffer) {
            std::free(buffer);
        }
        return false;
    }
    out->assign(buffer);
    std::free(buffer);
    return true;
#else
    const char* raw = std::getenv(name);
    if (!raw) {
        return false;
    }
    out->assign(raw);
    return true;
#endif
}

}  // namespace

std::string SaveUserKey(uint64_t xuid) {
    char buffer[17] = {};
    std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(xuid));
    return std::string(buffer);
}

std::string SanitizeSaveName(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? "default" : out;
}

bool IsSaveMetadataName(const std::string& name) {
    return IsReservedSaveMetadataName(name);
}

fs::path EnvSaveRoot() {
    std::string raw;
    if (!ReadEnvValue("BLACKWALL_SAVE_ROOT", &raw) || raw.empty()) {
        return fs::path();
    }
    return fs::path(raw);
}

fs::path LocalAppDataRoot() {
    std::string value;
#if defined(_WIN32)
    if (ReadEnvValue("LOCALAPPDATA", &value) && !value.empty()) {
        return fs::path(value);
    }
    return fs::path(".");
#else
    if (ReadEnvValue("XDG_DATA_HOME", &value) && !value.empty()) {
        return fs::path(value);
    }
    if (ReadEnvValue("HOME", &value) && !value.empty()) {
        return fs::path(value) / ".local" / "share";
    }
    return fs::path(".") / ".local" / "share";
#endif
}

fs::path TempRoot() {
    std::error_code ec;
    const fs::path path = fs::temp_directory_path(ec);
    if (ec || path.empty()) {
        return fs::path(".");
    }
    return path;
}

fs::path ResolveSaveRoot(const std::string& configuration_id, uint64_t xuid,
                         const fs::path& env_root) {
    const std::string sanitized = SanitizeSaveName(configuration_id);
    if (!env_root.empty()) {
        return env_root / sanitized;
    }
    return LocalAppDataRoot() / "Blackwall" / "saves" / SaveUserKey(xuid) / sanitized;
}

fs::path ResolvePlsRoot(uint64_t xuid, const fs::path& env_root) {
    if (!env_root.empty()) {
        return env_root / "pls";
    }
    return LocalAppDataRoot() / "Blackwall" / "pls" / SaveUserKey(xuid);
}

fs::path ResolveLegacySaveRoot(const std::string& configuration_id) {
    return TempRoot() / "blackwall_saves" / SanitizeSaveName(configuration_id);
}

fs::path ResolveLegacyPlsRoot() {
#if defined(_WIN32)
    std::string tmp;
    if (ReadEnvValue("TEMP", &tmp) && !tmp.empty()) {
        return fs::path(tmp) / "blackwall_pls";
    }
    return fs::path(".") / "blackwall_pls";
#else
    return TempRoot() / "blackwall_pls";
#endif
}

MigrationOutcome MigrateLegacyRootOnce(const fs::path& legacy, const fs::path& destination) {
    if (legacy.empty() || destination.empty()) {
        return MigrationOutcome::kFailed;
    }
    std::error_code ec;
    const fs::path marker = fs::path(destination.string() + kSaveMigrationMarkerSuffix);
    const bool marker_exists = fs::exists(marker, ec);
    if (ec) {
        return MigrationOutcome::kFailed;
    }
    if (marker_exists) {
        return MigrationOutcome::kAlreadyMigrated;
    }
    ec.clear();
    const bool legacy_exists = fs::exists(legacy, ec);
    if (ec) {
        return MigrationOutcome::kFailed;
    }
    if (!legacy_exists) {
        return MigrationOutcome::kNoLegacyTree;
    }
    ec.clear();
    const bool legacy_is_dir = fs::is_directory(legacy, ec);
    if (ec) {
        return MigrationOutcome::kFailed;
    }
    if (!legacy_is_dir) {
        return MigrationOutcome::kNoLegacyTree;
    }
    if (!EnsureDirectory(destination)) {
        return MigrationOutcome::kFailed;
    }

    // Copy every regular file under the legacy tree to the same relative path
    // in the destination. Missing destinations only; the legacy tree is read,
    // never changed and never deleted.
    size_t visited = 0;
    fs::recursive_directory_iterator it(legacy, ec);
    const fs::recursive_directory_iterator end;
    if (ec) {
        return MigrationOutcome::kFailed;
    }
    while (it != end) {
        if (++visited > kSaveWalkEntryCap) {
            return MigrationOutcome::kFailed;
        }
        const fs::path source = it->path();
        const std::string name = source.filename().string();
        if (IsReservedSaveMetadataName(name)) {
            it.increment(ec);
            if (ec) {
                return MigrationOutcome::kFailed;
            }
            continue;
        }
        std::error_code status_ec;
        const fs::file_status status = fs::symlink_status(source, status_ec);
        if (status_ec) {
            return MigrationOutcome::kFailed;
        }
        if (fs::is_symlink(status)) {
            it.disable_recursion_pending();
            it.increment(ec);
            if (ec) {
                return MigrationOutcome::kFailed;
            }
            continue;
        }
        const fs::path relative = source.lexically_relative(legacy);
        if (relative.empty()) {
            return MigrationOutcome::kFailed;
        }
        if (fs::is_directory(status)) {
            if (!EnsureDirectory(destination / relative)) {
                return MigrationOutcome::kFailed;
            }
        } else if (fs::is_regular_file(status)) {
            const fs::path target = destination / relative;
            std::error_code target_ec;
            const bool target_exists = fs::exists(target, target_ec);
            if (target_ec) {
                return MigrationOutcome::kFailed;
            }
            if (!target_exists) {
                std::error_code copy_ec;
                fs::copy_file(source, target, fs::copy_options::none, copy_ec);
                if (copy_ec) {
                    return MigrationOutcome::kFailed;
                }
            }
        }
        it.increment(ec);
        if (ec) {
            return MigrationOutcome::kFailed;
        }
    }

    // The marker goes last so an incomplete pass is retried on the next open.
    std::FILE* marker_file = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&marker_file, marker.wstring().c_str(), L"wb") != 0) {
        marker_file = nullptr;
    }
#else
    marker_file = std::fopen(marker.string().c_str(), "wb");
#endif
    if (!marker_file) {
        return MigrationOutcome::kFailed;
    }
    static constexpr char kMarkerText[] = "blackwall save migration v1\n";
    const size_t wrote = std::fwrite(kMarkerText, 1, sizeof(kMarkerText) - 1, marker_file);
    const bool closed = std::fclose(marker_file) == 0;
    if (wrote != sizeof(kMarkerText) - 1 || !closed) {
        return MigrationOutcome::kFailed;
    }
    return MigrationOutcome::kCopied;
}

bool MeasureDirectoryBytesBounded(const fs::path& dir, uint64_t* out_bytes,
                                  size_t max_entries) {
    if (!out_bytes) {
        return false;
    }
    std::error_code ec;
    const bool exists = fs::exists(dir, ec);
    if (ec) {
        return false;
    }
    if (!exists) {
        *out_bytes = 0;
        return true;
    }
    ec.clear();
    const bool is_dir = fs::is_directory(dir, ec);
    if (ec || !is_dir) {
        return false;
    }

    uint64_t total = 0;
    size_t visited = 0;
    fs::recursive_directory_iterator it(dir, ec);
    const fs::recursive_directory_iterator end;
    if (ec) {
        return false;
    }
    while (it != end) {
        if (++visited > max_entries) {
            return false;
        }
        std::error_code status_ec;
        const fs::file_status status = fs::symlink_status(it->path(), status_ec);
        if (status_ec) {
            return false;
        }
        if (fs::is_symlink(status)) {
            it.disable_recursion_pending();
        } else if (fs::is_regular_file(status)) {
            if (!IsReservedSaveMetadataName(it->path().filename().string())) {
                std::error_code size_ec;
                const std::uintmax_t size = it->file_size(size_ec);
                if (size_ec) {
                    return false;
                }
                const uint64_t bytes = static_cast<uint64_t>(size);
                if (bytes > UINT64_MAX - total) {
                    return false;
                }
                total += bytes;
            }
        }
        it.increment(ec);
        if (ec) {
            return false;
        }
    }
    *out_bytes = total;
    return true;
}

bool QueryVolumeSpace(const fs::path& path, VolumeSpace* out) {
    if (!out || path.empty()) {
        return false;
    }
#if defined(_WIN32)
    ULARGE_INTEGER available{};
    ULARGE_INTEGER total{};
    ULARGE_INTEGER free_total{};
    if (GetDiskFreeSpaceExW(path.wstring().c_str(), &available, &total, &free_total) == 0) {
        return false;
    }
    out->available_free_bytes = static_cast<uint64_t>(available.QuadPart);
    out->total_bytes = static_cast<uint64_t>(total.QuadPart);
    out->free_bytes = static_cast<uint64_t>(free_total.QuadPart);
    return true;
#else
    std::error_code ec;
    const fs::space_info info = fs::space(path, ec);
    if (ec) {
        return false;
    }
    out->available_free_bytes = static_cast<uint64_t>(info.available);
    out->total_bytes = static_cast<uint64_t>(info.capacity);
    out->free_bytes = static_cast<uint64_t>(info.free);
    return true;
#endif
}

bool ComputeSaveSpace(const fs::path& root_dir, uint64_t quota_bytes,
                      uint64_t available_free_bytes, bool volume_known,
                      SaveSpaceFigures* out) {
    if (!out) {
        return false;
    }
    uint64_t used = 0;
    if (!MeasureDirectoryBytesBounded(root_dir, &used)) {
        return false;
    }
    SaveSpaceFigures figures;
    figures.used_bytes = used;
    figures.quota_bytes = quota_bytes;
    uint64_t remaining = used >= quota_bytes ? 0 : quota_bytes - used;
    if (volume_known && available_free_bytes < remaining) {
        remaining = available_free_bytes;
        figures.volume_bounded = true;
    }
    figures.remaining_bytes = remaining;
    *out = figures;
    return true;
}

bool ComputePlsSpace(const fs::path& pls_root, PlsSpaceFigures* out) {
    if (!out) {
        return false;
    }
    uint64_t used = 0;
    if (!MeasureDirectoryBytesBounded(pls_root, &used)) {
        return false;
    }
    VolumeSpace volume;
    if (!QueryVolumeSpace(pls_root, &volume)) {
        return false;
    }
    PlsSpaceFigures figures;
    figures.used_bytes = used;
    figures.available_free_bytes = volume.available_free_bytes;
    figures.total_free_bytes = volume.free_bytes;
    figures.total_bytes = volume.total_bytes;
    *out = figures;
    return true;
}

}  // namespace blackwall
