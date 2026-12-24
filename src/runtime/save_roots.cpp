// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/save_roots.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <system_error>
#include <vector>

#include "blackwall/core/atomic_write.h"
#include "blackwall/runtime/save_evidence.h"
#include "blackwall/runtime/save_journal.h"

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

// True for a name the save shim reserves: a staging file or the update
// journal. Neither is a blob.
bool IsReservedSaveMetadataName(const std::string& name) {
    return name.find(kSaveStagingMarker) != std::string::npos ||
           name.find(kSaveJournalMarker) != std::string::npos ||
           name.find(kSaveIoJournalMarker) != std::string::npos;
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
    uint64_t sequence;
    uint32_t used;
};

// One line of the ledger beside the save root: the redacted entry id, the
// content hash, the byte count and the event sequence of one committed blob.
struct LedgerEntry {
    uint64_t entry_id;
    uint64_t content_hash;
    uint64_t bytes;
    uint64_t sequence;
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
    uint64_t ledger_ignored;
    // Issue #849: update journal resolutions, counted once each.
    uint64_t journal_replayed;
    uint64_t journal_rolled_back;
    uint64_t journal_refused;
    // Issue #1151: Win32 write redirection counters.
    uint64_t io_redirected;
    uint64_t io_refused;
    uint64_t io_writes;
    uint64_t io_closes;
    uint32_t present;
    uint32_t readback_ok;
    uint32_t restart_ok;
    uint32_t restart_cross_process;
    uint32_t ledger_loaded;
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
    page.ledger_ignored = 0;
    page.journal_replayed = 0;
    page.journal_rolled_back = 0;
    page.journal_refused = 0;
    page.io_redirected = 0;
    page.io_refused = 0;
    page.io_writes = 0;
    page.io_closes = 0;
    page.present = 0;
    page.readback_ok = 0;
    page.restart_ok = 0;
    page.restart_cross_process = 0;
    page.ledger_loaded = 0;
    page.next_slot = 0;
    page.key[0] = '\0';
    for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
        page.blobs[i] = RecordedBlob{};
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

// Issue #835: the ledger file sits beside the save root marker, the save root
// path with kSaveLedgerFileSuffix appended. Trailing separators are dropped so
// the file never lands inside a save root.
std::string LedgerPathForRoot(const std::string& root_path) {
    if (root_path.empty()) {
        return std::string();
    }
    std::string base = root_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\') &&
           !(base.size() == 3 && base[1] == ':')) {
        base.pop_back();
    }
    if (base.empty()) {
        return std::string();
    }
    base += kSaveLedgerFileSuffix;
    return base;
}

// Inserts or updates one slot of the bounded table. A commit (replace_existing
// true) always writes its own session; a ledger load (false) never overwrites
// an entry this process already committed, so a same-process provider reopen
// keeps the process-scope verdict. A loaded entry carries session 0, the
// marker of an earlier process.
void StoreBlobLocked(SharedSaveEvidence& page, uint64_t entry_id, uint64_t session,
                     uint64_t bytes, uint64_t hash, uint64_t sequence,
                     bool replace_existing) {
    uint32_t slot_index = kSaveEvidenceBlobSlots;
    for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
        if (page.blobs[i].used != 0 && page.blobs[i].entry_id == entry_id) {
            if (!replace_existing && page.blobs[i].session != 0) {
                return;
            }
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
    slot.session = session;
    slot.bytes = bytes;
    slot.content_hash = hash;
    slot.sequence = sequence;
    slot.used = 1;
}

bool ParseHex64(const std::string& token, uint64_t* out) {
    if (token.size() != 16 || out == nullptr) {
        return false;
    }
    uint64_t value = 0;
    for (char ch : token) {
        uint64_t digit = 0;
        if (ch >= '0' && ch <= '9') {
            digit = static_cast<uint64_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            digit = static_cast<uint64_t>(ch - 'a') + 10u;
        } else if (ch >= 'A' && ch <= 'F') {
            digit = static_cast<uint64_t>(ch - 'A') + 10u;
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    *out = value;
    return true;
}

bool ParseDecimal64(const std::string& token, uint64_t* out) {
    if (token.empty() || out == nullptr) {
        return false;
    }
    uint64_t value = 0;
    for (char ch : token) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (value > (UINT64_MAX - digit) / 10u) {
            return false;
        }
        value = value * 10u + digit;
    }
    *out = value;
    return true;
}

bool ParseLedgerLine(const std::string& line, LedgerEntry* entry) {
    std::string tokens[4];
    size_t count = 0;
    size_t start = 0;
    while (start <= line.size()) {
        const size_t space = line.find(' ', start);
        const std::string token =
            (space == std::string::npos) ? line.substr(start) : line.substr(start, space - start);
        if (count >= 4 || token.empty()) {
            return false;
        }
        tokens[count++] = token;
        if (space == std::string::npos) {
            break;
        }
        start = space + 1;
    }
    if (count != 4) {
        return false;
    }
    return ParseHex64(tokens[0], &entry->entry_id) &&
           ParseHex64(tokens[1], &entry->content_hash) &&
           ParseDecimal64(tokens[2], &entry->bytes) &&
           ParseDecimal64(tokens[3], &entry->sequence);
}

// A ledger with a wrong or missing header is ignored whole and counted once;
// a malformed or truncated line is ignored and counted on its own, so the
// complete lines before it stay usable.
void ParseLedgerText(const std::string& text, std::vector<LedgerEntry>* entries,
                     uint64_t* ignored) {
    size_t pos = 0;
    bool first_line = true;
    while (pos <= text.size()) {
        const size_t newline = text.find('\n', pos);
        std::string line = (newline == std::string::npos) ? text.substr(pos)
                                                          : text.substr(pos, newline - pos);
        pos = (newline == std::string::npos) ? text.size() + 1 : newline + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (first_line) {
            first_line = false;
            if (line != kSaveLedgerHeader) {
                *ignored += 1;
                return;
            }
            continue;
        }
        if (line.empty()) {
            continue;
        }
        LedgerEntry entry{};
        if (!ParseLedgerLine(line, &entry)) {
            *ignored += 1;
            continue;
        }
        entries->push_back(entry);
    }
}

constexpr uint64_t kSaveLedgerMaxBytes = 8u * 1024u;

void ReadLedgerFile(const std::string& ledger_path, std::vector<LedgerEntry>* entries,
                    uint64_t* ignored) {
    const fs::path path(ledger_path);
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) {
        *ignored += 1;
        return;
    }
    if (!exists) {
        return;
    }
    const std::uintmax_t size = fs::file_size(path, ec);
    if (ec || size > kSaveLedgerMaxBytes) {
        *ignored += 1;
        return;
    }
    std::FILE* file = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&file, path.wstring().c_str(), L"rb") != 0) {
        file = nullptr;
    }
#else
    file = std::fopen(path.string().c_str(), "rb");
#endif
    if (!file) {
        *ignored += 1;
        return;
    }
    std::string text;
    text.resize(static_cast<size_t>(size));
    size_t read = 0;
    if (!text.empty()) {
        read = std::fread(&text[0], 1, text.size(), file);
    }
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    if (failed || read != text.size()) {
        *ignored += 1;
        return;
    }
    ParseLedgerText(text, entries, ignored);
}

// Reads the ledger once per run and merges each entry into the shared table as
// a foreign entry (session 0). An entry this process already committed stays
// authoritative; a ledger that is truncated or malformed is ignored and its
// ignored lines counted.
void LoadLedgerOnce(const std::string& ledger_path) {
    if (ledger_path.empty()) {
        return;
    }
    static std::mutex ledger_load_mutex;
    std::lock_guard<std::mutex> guard(ledger_load_mutex);
    SharedSaveEvidence& page = *SharedPage();
    LockPage(page);
    const bool already = page.ledger_loaded != 0;
    UnlockPage(page);
    if (already) {
        return;
    }
    std::vector<LedgerEntry> entries;
    uint64_t ignored = 0;
    try {
        ReadLedgerFile(ledger_path, &entries, &ignored);
    } catch (...) {
        ignored += 1;
    }
    LockPage(page);
    for (const LedgerEntry& entry : entries) {
        StoreBlobLocked(page, entry.entry_id, 0, entry.bytes, entry.content_hash,
                        entry.sequence, false);
    }
    page.ledger_ignored += ignored;
    page.ledger_loaded = 1;
    UnlockPage(page);
    runtime::ChildRunStateNoteSaveLedgerIgnored(ignored);
}

// Rewrites the ledger from the shared table after a commit. Best-effort: a
// failed write is ignored and never reaches the save call.
void RewriteLedgerBestEffort(const std::string& ledger_path) {
    if (ledger_path.empty()) {
        return;
    }
    try {
        static std::mutex ledger_write_mutex;
        std::lock_guard<std::mutex> guard(ledger_write_mutex);
        SharedSaveEvidence& page = *SharedPage();
        RecordedBlob snapshot[kSaveEvidenceBlobSlots];
        LockPage(page);
        for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
            snapshot[i] = page.blobs[i];
        }
        UnlockPage(page);
        std::string text = kSaveLedgerHeader;
        text.push_back('\n');
        char line[96];
        for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
            if (snapshot[i].used == 0) {
                continue;
            }
            std::snprintf(line, sizeof(line), "%016llx %016llx %llu %llu\n",
                          static_cast<unsigned long long>(snapshot[i].entry_id),
                          static_cast<unsigned long long>(snapshot[i].content_hash),
                          static_cast<unsigned long long>(snapshot[i].bytes),
                          static_cast<unsigned long long>(snapshot[i].sequence));
            text += line;
        }
        WriteFileAtomicWithRetry(ledger_path, text.data(), text.size());
    } catch (...) {
        // The ledger is best-effort evidence; a failed write never fails a save.
    }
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
    // Issue #926: the guest save path mirrors its counters into the child
    // run-state page whenever the page is armed, even when the save evidence
    // switch itself is unset, so the parent can finalize the child record.
    const bool evidence_armed = SaveEvidenceArmed();
    const bool child_armed = runtime::ChildRunStateAttached();
    if (!evidence_armed && !child_armed) {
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
    runtime::ChildRunStateNoteSaveProviderOpened(page.key);
    if (evidence_armed) {
        token.ledger_path = LedgerPathForRoot(root_path);
        LoadLedgerOnce(token.ledger_path);
    }
    return token;
}

void SaveEvidenceNoteBlobWritten(const SaveEvidenceProviderToken& provider,
                                 const std::string& container, const std::string& blob,
                                 const uint8_t* bytes, size_t size) {
    if (provider.session == 0) {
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
    StoreBlobLocked(page, entry_id, provider.session, added, digest, page.sequence, true);
    UnlockPage(page);
    runtime::ChildRunStateNoteSaveBlobWritten(added);
    // Issue #835: persist the committed entry beside the save root, best-effort.
    RewriteLedgerBestEffort(provider.ledger_path);
}

void SaveEvidenceNoteBlobRead(const SaveEvidenceProviderToken& provider,
                              const std::string& container, const std::string& blob,
                              const uint8_t* bytes, size_t size) {
    if (provider.session == 0) {
        return;
    }
    const uint64_t entry_id = BlobEntryId(provider.root, container, blob);
    const uint64_t digest = Fnv1a64(bytes, size);
    SharedSaveEvidence& page = *SharedPage();
    LockPage(page);
    page.present = 1;
    page.sequence += 1;
    page.readback_count += 1;
    bool readback_ok = false;
    bool restart_ok = false;
    bool restart_cross_process = false;
    for (uint32_t i = 0; i < kSaveEvidenceBlobSlots; ++i) {
        const RecordedBlob& slot = page.blobs[i];
        if (slot.used == 0 || slot.entry_id != entry_id) {
            continue;
        }
        if (slot.bytes != static_cast<uint64_t>(size) || slot.content_hash != digest) {
            continue;
        }
        readback_ok = true;
        page.readback_ok = 1;
        if (slot.session != provider.session) {
            restart_ok = true;
            page.restart_ok = 1;
            if (slot.session == 0) {
                // Session 0 marks an entry loaded from the ledger, written by
                // an earlier provider session in a different process.
                restart_cross_process = true;
                page.restart_cross_process = 1;
            }
        }
    }
    UnlockPage(page);
    runtime::ChildRunStateNoteSaveBlobRead(readback_ok, restart_ok, restart_cross_process);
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
    out.restart_scope = page.restart_cross_process != 0 ? kSaveRestartScopeCrossProcess
                                                        : kSaveRestartScopeProcess;
    out.ledger_ignored = page.ledger_ignored;
    UnlockPage(page);
    return out;
}

SaveEvidenceSnapshot SnapshotSaveEvidenceForChild(
    const runtime::ChildRunStateSnapshot& child) {
    SaveEvidenceSnapshot out;
    if (!child.present) return out;
    const runtime::ChildSaveCounters& save = child.save;
    out.key = save.key;
    out.present = save.present;
    out.write_count = save.write_count;
    out.readback_count = save.readback_count;
    out.bytes_written = save.bytes_written;
    out.sequence = save.sequence;
    out.readback_ok = save.readback_ok;
    out.restart_ok = save.restart_ok;
    out.restart_scope = save.restart_cross_process ? kSaveRestartScopeCrossProcess
                                                   : kSaveRestartScopeProcess;
    out.ledger_ignored = save.ledger_ignored;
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
    out += ",\"restart_scope\":\"";
    out += snapshot.restart_scope == kSaveRestartScopeCrossProcess ? kSaveRestartScopeCrossProcess
                                                                   : kSaveRestartScopeProcess;
    out += "\",\"ledger_ignored\":";
    out += std::to_string(snapshot.ledger_ignored);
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
    line += " restart_scope=";
    line += snapshot.restart_scope == kSaveRestartScopeCrossProcess ? kSaveRestartScopeCrossProcess
                                                                   : kSaveRestartScopeProcess;
    line += " ledger_ignored=";
    line += std::to_string(snapshot.ledger_ignored);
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

// Issue #849: the update journal resolution counters share the save evidence
// page, so the shim module's resolutions reach the runner and the test that
// read them. Unarmed evidence leaves the page in place; these are always
// counted because crash recovery happens whether or not evidence is armed.
void SaveJournalNoteReplayed() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.journal_replayed += 1;
    save_evidence::UnlockPage(page);
}

void SaveJournalNoteRolledBack() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.journal_rolled_back += 1;
    save_evidence::UnlockPage(page);
}

void SaveJournalNoteRefused() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.journal_refused += 1;
    save_evidence::UnlockPage(page);
}

void SaveJournalNoteIoRedirected() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.io_redirected += 1;
    save_evidence::UnlockPage(page);
}

void SaveJournalNoteIoRefused() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.io_refused += 1;
    save_evidence::UnlockPage(page);
}

void SaveJournalNoteIoWrite() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.io_writes += 1;
    save_evidence::UnlockPage(page);
}

void SaveJournalNoteIoClose() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.io_closes += 1;
    save_evidence::UnlockPage(page);
}

SaveJournalStats SnapshotSaveJournal() {
    SaveJournalStats out;
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    out.replayed = page.journal_replayed;
    out.rolled_back = page.journal_rolled_back;
    out.refused = page.journal_refused;
    out.io_redirected = page.io_redirected;
    out.io_refused = page.io_refused;
    out.io_writes = page.io_writes;
    out.io_closes = page.io_closes;
    save_evidence::UnlockPage(page);
    return out;
}

void ResetSaveJournal() {
    auto& page = *save_evidence::SharedPage();
    save_evidence::LockPage(page);
    page.journal_replayed = 0;
    page.journal_rolled_back = 0;
    page.journal_refused = 0;
    page.io_redirected = 0;
    page.io_refused = 0;
    page.io_writes = 0;
    page.io_closes = 0;
    save_evidence::UnlockPage(page);
}

// ---------------------------------------------------------------------------
// Issue #1151: Win32 write redirection into the per-user save root.
// ---------------------------------------------------------------------------

namespace {

bool Win32WriteSwitchEnabled() {
    std::string raw;
    return ReadEnvValue("BLACKWALL_WIN32_WRITE_SAVE_ROOT", &raw) && raw == "1";
}

wchar_t LowerAsciiWide(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
}

bool IsSeparatorWide(wchar_t c) { return c == L'\\' || c == L'/'; }

// The path without the `\\?\` prefix and without trailing separators, so a
// package root published with or without either compares the same.
std::wstring ComparableWide(const std::wstring& raw) {
    std::wstring path = raw;
    if (path.rfind(L"\\\\?\\", 0) == 0) {
        path.erase(0, 4);
    }
    while (path.size() > 1 && IsSeparatorWide(path.back())) {
        path.pop_back();
    }
    return path;
}

bool StartsWithNoCase(const std::wstring& path, const std::wstring& prefix, size_t* tail_at) {
    if (path.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (LowerAsciiWide(path[i]) != LowerAsciiWide(prefix[i])) {
            return false;
        }
    }
    *tail_at = prefix.size();
    return true;
}

std::wstring WidenUtf8(const std::string& text) {
#if defined(_WIN32)
    if (text.empty()) {
        return std::wstring();
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0);
    if (len <= 0) {
        return std::wstring();
    }
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), len);
    return wide;
#else
    std::wstring wide;
    wide.reserve(text.size());
    for (char ch : text) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    return wide;
#endif
}

std::string NarrowUtf8(const std::wstring& wide) {
#if defined(_WIN32)
    if (wide.empty()) {
        return std::string();
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return std::string();
    }
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len,
                        nullptr, nullptr);
    return out;
#else
    std::string out;
    out.reserve(wide.size());
    for (wchar_t ch : wide) {
        out.push_back(static_cast<char>(ch & 0x7f));
    }
    return out;
#endif
}

// Splits the path below the package root into clean segments. False when the
// tail is empty or carries a segment the redirect refuses: empty, a dot
// segment, a segment ending in a dot or a space (Windows strips the trailing
// character on resolution, so ".. " would walk out of the save root), a
// segment with a drive, stream or foreign separator character, or a name the
// save shim reserves as metadata.
bool CleanRelativeSegments(const std::wstring& tail, std::vector<std::wstring>* segments) {
    if (tail.empty()) {
        return false;
    }
    segments->clear();
    size_t at = 0;
    while (at <= tail.size()) {
        size_t end = tail.find_first_of(L"\\/", at);
        if (end == std::wstring::npos) end = tail.size();
        const std::wstring segment = tail.substr(at, end - at);
        if (segment.empty() || segment == L"." || segment == L".." ||
            segment.back() == L'.' || segment.back() == L' ' ||
            segment.find(L':') != std::wstring::npos ||
            segment.find_first_not_of(L'.') == std::wstring::npos) {
            return false;
        }
        if (IsSaveMetadataName(NarrowUtf8(segment))) {
            return false;
        }
        segments->push_back(segment);
        if (end >= tail.size()) {
            break;
        }
        at = end + 1;
    }
    return !segments->empty();
}

}  // namespace

bool Win32AccessWrites(uint32_t access) {
    constexpr uint32_t kWriteBits = 0x40000000u /*GENERIC_WRITE*/ | 0x00000002u /*FILE_WRITE_DATA*/ |
                                    0x00000004u /*FILE_APPEND_DATA*/ | 0x00000100u /*FILE_WRITE_ATTRIBUTES*/ |
                                    0x00000010u /*FILE_WRITE_EA*/;
    return (access & kWriteBits) != 0;
}

bool Win32DispositionWrites(uint32_t disposition) {
    return disposition == 1u /*CREATE_NEW*/ || disposition == 2u /*CREATE_ALWAYS*/ ||
           disposition == 4u /*OPEN_ALWAYS*/ || disposition == 5u /*TRUNCATE_EXISTING*/;
}

uint64_t ConfiguredSaveUserXuid() {
    std::string raw;
    if (!ReadEnvValue("BLACKWALL_USER_XUID", &raw) || raw.empty()) {
        return kDefaultSaveUserXuid;
    }
    uint64_t value = 0;
    size_t at = 0;
    int base = 10;
    if (raw.size() > 2 && raw[0] == '0' && (raw[1] == 'x' || raw[1] == 'X')) {
        base = 16;
        at = 2;
    }
    if (at >= raw.size()) {
        return kDefaultSaveUserXuid;
    }
    for (; at < raw.size(); ++at) {
        const char ch = raw[at];
        uint64_t digit = 0;
        if (ch >= '0' && ch <= '9') {
            digit = static_cast<uint64_t>(ch - '0');
        } else if (base == 16 && ch >= 'a' && ch <= 'f') {
            digit = static_cast<uint64_t>(ch - 'a') + 10u;
        } else if (base == 16 && ch >= 'A' && ch <= 'F') {
            digit = static_cast<uint64_t>(ch - 'A') + 10u;
        } else {
            return kDefaultSaveUserXuid;
        }
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / static_cast<uint64_t>(base)) {
            return kDefaultSaveUserXuid;
        }
        value = value * static_cast<uint64_t>(base) + digit;
    }
    return value == 0 ? kDefaultSaveUserXuid : value;
}

std::string Win32WriteConfigurationId() {
    std::string raw;
    if (!ReadEnvValue("BLACKWALL_TITLE_ID", &raw) || raw.empty()) {
        return "win32";
    }
    return SanitizeSaveName(raw);
}

Win32WriteRoute RouteWin32WriteOpen(const std::wstring& host_path, uint64_t xuid,
                                    const std::string& configuration_id,
                                    std::wstring* out_path, std::string* out_name) {
    if (!Win32WriteSwitchEnabled()) {
        return Win32WriteRoute::kUnchanged;
    }
    std::string package_root_raw;
    if (!ReadEnvValue("BLACKWALL_PACKAGE_ROOT", &package_root_raw) || package_root_raw.empty()) {
        return Win32WriteRoute::kUnchanged;
    }
    const std::wstring package_root = ComparableWide(WidenUtf8(package_root_raw));
    const std::wstring host = ComparableWide(host_path);
    if (package_root.empty()) {
        return Win32WriteRoute::kUnchanged;
    }
    size_t tail_at = 0;
    if (!StartsWithNoCase(host, package_root, &tail_at)) {
        return Win32WriteRoute::kUnchanged;
    }
    // The path must sit below the root: either the root itself (a directory
    // write, refused) or a path whose next character is a separator.
    std::wstring tail;
    if (host.size() > tail_at) {
        if (!IsSeparatorWide(host[tail_at])) {
            return Win32WriteRoute::kUnchanged;
        }
        tail = host.substr(tail_at + 1);
    }
    std::vector<std::wstring> segments;
    if (!CleanRelativeSegments(tail, &segments)) {
        SaveJournalNoteIoRefused();
        return Win32WriteRoute::kRefused;
    }
    const fs::path save_root =
        ResolveSaveRoot(configuration_id, xuid, EnvSaveRoot());
    fs::path destination = save_root;
    std::string relative_name;
    for (size_t i = 0; i < segments.size(); ++i) {
        destination /= segments[i];
        if (i != 0) {
            relative_name += '/';
        }
        relative_name += NarrowUtf8(segments[i]);
    }
    if (!EnsureDirectory(destination.parent_path())) {
        SaveJournalNoteIoRefused();
        return Win32WriteRoute::kRefused;
    }
    if (out_path != nullptr) {
        *out_path = destination.wstring();
    }
    if (out_name != nullptr) {
        *out_name = relative_name;
    }
    return Win32WriteRoute::kRedirected;
}

}  // namespace blackwall
