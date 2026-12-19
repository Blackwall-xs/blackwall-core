// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/save_roots.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <system_error>

#include "blackwall/core/atomic_write.h"
#include "blackwall/runtime/save_evidence.h"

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

// ---------------------------------------------------------------------------
// Issue #742: the save evidence record and its producer
// ---------------------------------------------------------------------------

namespace save_evidence {

namespace {

// The bounded table of blobs written in this process. A read-back that names
// the same root, container and blob compares its bytes against the recorded
// digest; the table is bounded so a long run never grows it.
constexpr uint32_t kSaveEvidenceBlobSlots = 16;

struct RecordedBlob {
    uint64_t entry_id;
    uint64_t session;
    uint64_t bytes;
    uint64_t content_hash;
    uint32_t used;
};

// One page every module of the process maps, keyed by the process id, so the
// counts the xgameruntime DLL makes reach the runner and the test that read
// the snapshot. The lock guards every field beside the two atomics; save
// calls are rare, so the spin lock is never on a hot path.
struct SharedSaveEvidence {
    std::atomic<uint32_t> lock;
    std::atomic<uint32_t> armed;
    uint64_t sequence;
    uint64_t next_session;
    uint64_t write_count;
    uint64_t readback_count;
    uint64_t bytes_written;
    uint32_t present;
    uint32_t readback_ok;
    uint32_t restart_ok;
    uint32_t next_slot;
    char key[24];
    RecordedBlob blobs[kSaveEvidenceBlobSlots];
};

void ResetPage(SharedSaveEvidence& page) {
    page.sequence = 0;
    page.next_session = 0;
    page.write_count = 0;
    page.readback_count = 0;
    page.bytes_written = 0;
    page.present = 0;
    page.readback_ok = 0;
    page.restart_ok = 0;
    page.next_slot = 0;
    page.key[0] = '\0';
    for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
        page.blobs[i] = RecordedBlob{0, 0, 0, 0, 0};
    }
}

#if defined(_WIN32)

SharedSaveEvidence* SharedPage() {
    static SharedSaveEvidence* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallSaveEvidence-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedSaveEvidence), name.c_str());
        void* view = nullptr;
        if (mapping != nullptr && mapping != INVALID_HANDLE_VALUE) {
            view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedSaveEvidence));
        }
        // The mapping handle stays open for the life of the process so every
        // module that maps the same named section reaches the same memory.
        if (view != nullptr) {
            page = static_cast<SharedSaveEvidence*>(view);
        }
    });
    // A host that refused the mapping still counts, into this module's copy.
    static SharedSaveEvidence local{};
    return page != nullptr ? page : &local;
}

void LockPage(SharedSaveEvidence& page) {
    while (page.lock.exchange(1, std::memory_order_acquire) != 0) {
        YieldProcessor();
    }
}

void UnlockPage(SharedSaveEvidence& page) { page.lock.store(0, std::memory_order_release); }

#else

SharedSaveEvidence* SharedPage() {
    static SharedSaveEvidence local{};
    return &local;
}

void LockPage(SharedSaveEvidence&) {}
void UnlockPage(SharedSaveEvidence&) {}

#endif

// This module's own copy of the armed flag: -1 undecided, 0 off, 1 on. The
// page's flag is the source of truth, so a module whose cache says off still
// counts as soon as the runner or a test arms the page.
std::atomic<int> g_armed{-1};

bool EnvironmentArmed() {
    std::string raw;
    return ReadEnvValue(kSaveEvidenceSwitchName, &raw) && !raw.empty();
}

uint64_t Fnv1a64Update(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t Fnv1a64(const void* data, size_t size) {
    return Fnv1a64Update(14695981039346656037ull, data, size);
}

uint64_t Fnv1a64String(const std::string& text) {
    return Fnv1a64(text.data(), text.size());
}

// The table entry one root, container and blob name share. The root path is
// hashed and the names are folded in, so no path or name is ever stored.
uint64_t BlobEntryId(uint64_t root, const std::string& container, const std::string& blob) {
    uint64_t hash = Fnv1a64Update(14695981039346656037ull, &root, sizeof(root));
    hash = Fnv1a64Update(hash, container.data(), container.size());
    const uint8_t separator = 0xff;
    hash = Fnv1a64Update(hash, &separator, 1);
    hash = Fnv1a64Update(hash, blob.data(), blob.size());
    return hash;
}

}  // namespace

bool SaveEvidenceArmed() {
    SharedSaveEvidence& page = *SharedPage();
    if (page.armed.load(std::memory_order_relaxed) != 0) {
        g_armed.store(1, std::memory_order_relaxed);
        return true;
    }
    int state = g_armed.load(std::memory_order_relaxed);
    if (state < 0) {
        state = EnvironmentArmed() ? 1 : 0;
        if (state != 0) {
            page.armed.store(1, std::memory_order_relaxed);
        }
        g_armed.store(state, std::memory_order_relaxed);
    }
    return state != 0;
}

void SaveEvidenceBeginRun() {
    SharedSaveEvidence& page = *SharedPage();
    if (page.armed.load(std::memory_order_relaxed) == 0 && !EnvironmentArmed()) {
        return;
    }
    page.armed.store(1, std::memory_order_relaxed);
    g_armed.store(1, std::memory_order_relaxed);
    LockPage(page);
    ResetPage(page);
    UnlockPage(page);
}

std::string SaveEvidenceKeyForConfiguration(const std::string& configuration_id) {
    const uint64_t digest = Fnv1a64String(configuration_id);
    char hex[kSaveEvidenceKeyHexDigits + 1] = {};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(digest));
    std::string key(kSaveEvidenceKeyPrefix);
    key += hex;
    return key;
}

SaveEvidenceProviderToken SaveEvidenceNoteProviderOpened(const std::string& configuration_id,
                                                         const std::string& root_path) {
    SaveEvidenceProviderToken token;
    if (!SaveEvidenceArmed()) {
        return token;
    }
    const uint64_t root_id = Fnv1a64String(root_path);
    SharedSaveEvidence& page = *SharedPage();
    LockPage(page);
    const uint64_t session = ++page.next_session;
    if (page.key[0] == '\0') {
        const std::string key = SaveEvidenceKeyForConfiguration(configuration_id);
        const size_t copy = key.size() < sizeof(page.key) - 1 ? key.size() : sizeof(page.key) - 1;
        std::memcpy(page.key, key.data(), copy);
        page.key[copy] = '\0';
    }
    page.present = 1;
    page.sequence += 1;
    token.session = session;
    token.root = root_id;
    UnlockPage(page);
    return token;
}

void SaveEvidenceNoteBlobWritten(const SaveEvidenceProviderToken& provider,
                                 const std::string& container, const std::string& blob,
                                 const uint8_t* bytes, size_t size) {
    if (provider.session == 0 || !SaveEvidenceArmed()) {
        return;
    }
    const uint64_t entry_id = BlobEntryId(provider.root, container, blob);
    const uint64_t digest = Fnv1a64(bytes, size);
    SharedSaveEvidence& page = *SharedPage();
    LockPage(page);
    page.present = 1;
    page.sequence += 1;
    page.write_count += 1;
    const uint64_t added = static_cast<uint64_t>(size);
    page.bytes_written = added > UINT64_MAX - page.bytes_written ? UINT64_MAX
                                                                 : page.bytes_written + added;
    uint32_t slot_index = kSaveEvidenceBlobSlots;
    for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
        if (page.blobs[i].used != 0 && page.blobs[i].entry_id == entry_id) {
            slot_index = i;
            break;
        }
    }
    if (slot_index == kSaveEvidenceBlobSlots) {
        slot_index = page.next_slot % kSaveEvidenceBlobSlots;
        page.next_slot = (slot_index + 1u) % kSaveEvidenceBlobSlots;
    }
    RecordedBlob& slot = page.blobs[slot_index];
    slot.entry_id = entry_id;
    slot.session = provider.session;
    slot.bytes = added;
    slot.content_hash = digest;
    slot.used = 1;
    UnlockPage(page);
}

void SaveEvidenceNoteBlobRead(const SaveEvidenceProviderToken& provider,
                              const std::string& container, const std::string& blob,
                              const uint8_t* bytes, size_t size) {
    if (provider.session == 0 || !SaveEvidenceArmed()) {
        return;
    }
    const uint64_t entry_id = BlobEntryId(provider.root, container, blob);
    const uint64_t digest = Fnv1a64(bytes, size);
    SharedSaveEvidence& page = *SharedPage();
    LockPage(page);
    page.present = 1;
    page.sequence += 1;
    page.readback_count += 1;
    for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
        const RecordedBlob& slot = page.blobs[i];
        if (slot.used == 0 || slot.entry_id != entry_id) {
            continue;
        }
        if (slot.bytes != static_cast<uint64_t>(size) || slot.content_hash != digest) {
            continue;
        }
        page.readback_ok = 1;
        if (slot.session != provider.session) {
            page.restart_ok = 1;
        }
    }
    UnlockPage(page);
}

SaveEvidenceSnapshot SnapshotSaveEvidence() {
    SaveEvidenceSnapshot out;
    SharedSaveEvidence& page = *SharedPage();
    LockPage(page);
    size_t key_length = 0;
    while (key_length < sizeof(page.key) && page.key[key_length] != '\0') {
        ++key_length;
    }
    out.key.assign(page.key, key_length);
    out.present = page.present != 0;
    out.write_count = page.write_count;
    out.readback_count = page.readback_count;
    out.bytes_written = page.bytes_written;
    out.sequence = page.sequence;
    out.readback_ok = page.readback_ok != 0;
    out.restart_ok = page.restart_ok != 0;
    UnlockPage(page);
    return out;
}

std::string FormatSaveEvidenceJson(const SaveEvidenceSnapshot& snapshot) {
    std::string out;
    out += "{\"schema\":\"";
    out += kSaveEvidenceSchema;
    out += "\",\"key\":\"";
    out += snapshot.key;
    out += "\",\"present\":";
    out += snapshot.present ? "true" : "false";
    out += ",\"write_count\":";
    out += std::to_string(snapshot.write_count);
    out += ",\"readback_count\":";
    out += std::to_string(snapshot.readback_count);
    out += ",\"bytes_written\":";
    out += std::to_string(snapshot.bytes_written);
    out += ",\"sequence\":";
    out += std::to_string(snapshot.sequence);
    out += ",\"readback_ok\":";
    out += snapshot.readback_ok ? "true" : "false";
    out += ",\"restart_ok\":";
    out += snapshot.restart_ok ? "true" : "false";
    out += "}";
    return out;
}

std::string FormatSaveEvidenceStatsLine(const SaveEvidenceSnapshot& snapshot,
                                        const std::string& document_path) {
    std::string line = "[Blackwall][save-evidence] present=";
    line += snapshot.present ? "yes" : "no";
    line += " writes=";
    line += std::to_string(snapshot.write_count);
    line += " readbacks=";
    line += std::to_string(snapshot.readback_count);
    line += " bytes_written=";
    line += std::to_string(snapshot.bytes_written);
    line += " sequence=";
    line += std::to_string(snapshot.sequence);
    line += " readback_ok=";
    line += snapshot.readback_ok ? "yes" : "no";
    line += " restart_ok=";
    line += snapshot.restart_ok ? "yes" : "no";
    line += " document=";
    line += document_path;
    return line;
}

bool WriteSaveEvidenceDocument(const std::string& path, const SaveEvidenceSnapshot& snapshot,
                               std::string* error) {
    std::string text = FormatSaveEvidenceJson(snapshot);
    text.push_back('\n');
    const AtomicWriteOutcome outcome = WriteFileAtomicWithRetry(path, text.data(), text.size());
    if (!outcome.ok) {
        if (error != nullptr) {
            char detail[64] = {};
            std::snprintf(detail, sizeof(detail), " (error %lu)", outcome.last_error);
            *error = "cannot write " + path + detail;
        }
        return false;
    }
    return true;
}

}  // namespace save_evidence

}  // namespace blackwall
