// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/core/atomic_write.h"
#include "blackwall/gdk/xgameruntime_abi.h"
#include "blackwall/kernel/guest_virtual_query.h"
#include "blackwall/kernel/xmemory.h"
#include "blackwall/loader/console_insn.h"
#include "blackwall/runtime/av_trace.h"
#include "blackwall/runtime/console_alloc.h"
#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/save_roots.h"
#include "blackwall/runtime/save_evidence.h"
#include "blackwall/runtime/save_journal.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#  include <io.h>
#  include <windows.h>
#endif

#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/kernel/xmem_sections_detail.h"
#include "blackwall/kernel/xruntime.h"
#include "xgr_api_tables.h"
#include "xgr_task_queue.h"
#include "xwinrt_activation.h"

namespace fs = std::filesystem;

namespace {

bool TraceEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_TRACE");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

// ---------------------------------------------------------------------------
// Global handle registry (for XSystemIsHandleValid)
// ---------------------------------------------------------------------------
std::mutex g_valid_handles_mutex;
std::unordered_set<void*> g_valid_handles;

void RegisterValidHandle(void* handle) {
    if (!handle) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_valid_handles_mutex);
    g_valid_handles.insert(handle);
}

void UnregisterValidHandle(void* handle) {
    if (!handle) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_valid_handles_mutex);
    g_valid_handles.erase(handle);
}

bool IsRegisteredHandle(void* handle) {
    if (!handle) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_valid_handles_mutex);
    return g_valid_handles.count(handle) > 0;
}

// ---------------------------------------------------------------------------
// Helper for copying C strings into GDK output buffers
// ---------------------------------------------------------------------------
XGameResult CopyStringToBuffer(const std::string& src,
                               size_t dst_size,
                               char* dst,
                               size_t* used) {
    const size_t required = src.size() + 1;
    if (used) {
        *used = required;
    }
    if (!dst || dst_size < required) {
        return XGR_E_NOT_SUFFICIENT_BUFFER;
    }
    std::memcpy(dst, src.c_str(), required);
    return XGR_S_OK;
}

// ---------------------------------------------------------------------------
// Async helpers for HLE-implemented operations (engine: xgr_task_queue.cpp)
// ---------------------------------------------------------------------------
using XAsyncState = xgr::HleAsyncState;

XGameResult BeginAsyncOperation(XAsyncBlock* async,
                                std::function<void(XAsyncState*)> work_fn) {
    return xgr::BeginHleAsync(async, std::move(work_fn));
}

void CompleteAsyncState(XAsyncState* state, XGameResult hr, size_t result_size = 0) {
    xgr::CompleteHleAsync(state, hr, result_size);
}

std::shared_ptr<XAsyncState> GetAsyncState(XAsyncBlock* async) {
    return xgr::GetHleAsyncState(async);
}

// ---------------------------------------------------------------------------
// XUser implementation
// ---------------------------------------------------------------------------
}  // namespace

struct XUser {
    std::atomic<int32_t> ref_count{1};
    uint64_t xuid = 0x00090000005CA001ull;
    uint64_t local_id = 1;
    std::string gamertag_classic = "BlackwallUser";
    std::string gamertag_modern = "Blackwall";
    std::string gamertag_suffix = "1001";
    std::string gamertag_unique = "Blackwall#1001";
    XUserState state = XUserState_SignedIn;
    XUserAgeGroup age_group = XUserAgeGroup_Adult;
    bool is_guest = false;
};

struct XUserSignOutDeferral {
    std::atomic<int32_t> ref_count{1};
};

// ---------------------------------------------------------------------------
// XGameSave implementation (real persistent local-disk containers & blobs)
// ---------------------------------------------------------------------------
constexpr uint64_t kSaveQuotaBytes = 256ull * 1024ull * 1024ull;  // 256 MiB

struct XGameSaveProvider {
    std::atomic<int32_t> ref_count{1};
    std::string config_id;
    fs::path root_dir;
    uint64_t max_quota_bytes = kSaveQuotaBytes;
    // Host volume free space recorded when the provider opened, so the quota
    // answer is bounded by the real disk without a volume query per call.
    bool volume_known = false;
    uint64_t volume_available_free = 0;
    // Issue #742: this provider session in the save evidence page, zero while
    // the save evidence switch is unset.
    blackwall::save_evidence::SaveEvidenceProviderToken evidence_token;
    std::mutex mutex;
};

struct XGameSaveContainer {
    std::atomic<int32_t> ref_count{1};
    XGameSaveProvider* provider = nullptr;
    std::string name;
    fs::path dir_path;
};

struct XGameSaveUpdate {
    std::atomic<int32_t> ref_count{1};
    XGameSaveContainer* container = nullptr;
    std::string display_name;
    std::map<std::string, std::vector<uint8_t>> pending_writes;
    std::vector<std::string> pending_deletes;
};

namespace {

std::string SanitizeSaveName(const std::string& raw) {
    return blackwall::SanitizeSaveName(raw);
}

// A name of only dots resolves to the directory itself or its parent.
bool IsValidSaveName(const char* name) {
    return name && name[std::strspn(name, ".")] != '\0';
}

uint64_t SaveUserXuid(XUserHandle user) {
    uint64_t xuid = 0;
    if (user && XUserGetId(user, &xuid) == XGR_S_OK && xuid != 0) {
        return xuid;
    }
    return blackwall::kDefaultSaveUserXuid;
}

uint64_t DefaultSignedInXuid() {
    blackwall::XUserProfile profile;
    if (blackwall::XGameRuntimeHle::Instance().GetDefaultUser(profile) && profile.xuid != 0) {
        return profile.xuid;
    }
    return blackwall::kDefaultSaveUserXuid;
}

// The provider root for one user and configuration. Explicit
// BLACKWALL_SAVE_ROOT keeps the old layout and skips the legacy migration; the
// default layout copies the legacy temp tree once per configuration into the
// default signed-in user's root only, because the legacy layout had no user
// folder. An empty path means the migration failed and the open must not
// proceed silently.
fs::path SaveRootForXuid(uint64_t xuid, const std::string& config_id) {
    const fs::path env_root = blackwall::EnvSaveRoot();
    const fs::path root = blackwall::ResolveSaveRoot(config_id, xuid, env_root);
    if (env_root.empty() && xuid == DefaultSignedInXuid()) {
        const blackwall::MigrationOutcome outcome = blackwall::MigrateLegacyRootOnce(
            blackwall::ResolveLegacySaveRoot(config_id), root);
        if (outcome == blackwall::MigrationOutcome::kFailed) {
            return fs::path();
        }
    }
    return root;
}

fs::path SaveRootForUser(XUserHandle user, const std::string& config_id) {
    return SaveRootForXuid(SaveUserXuid(user), config_id);
}

// ---------------------------------------------------------------------------
// Crash-safe blob updates
//
// An update stages every blob it writes under a temporary name in the same
// container directory, flushes it to disk, writes one update journal (issue
// #849: update id, ordered blob list, old and new content hashes), and only
// then moves each staged file over its destination in one replace. A process
// that ends during the staging phase leaves every committed blob as it was,
// plus at most a few staging files. A process that ends between two replaces
// leaves the journal and the remaining staged files, and the next provider or
// container open replays the journal. The staging marker and the journal
// marker make both recognisable as metadata: neither ever counts as a blob,
// never counts against the quota, and the next open sweeps the remaining
// staging files away. The journal itself is removed once the last replace and
// the deletes have completed.
// ---------------------------------------------------------------------------
std::atomic<uint64_t> g_save_staging_counter{0};
std::atomic<uint64_t> g_save_journal_update_counter{0};

// True for a staging file only, so the sweep never removes the journal.
bool IsSaveStagingName(const std::string& name) {
    return name.find(blackwall::kSaveStagingMarker) != std::string::npos;
}

fs::path StagingPathFor(const fs::path& final_path) {
    const uint64_t serial = g_save_staging_counter.fetch_add(1, std::memory_order_relaxed);
    return fs::path(final_path.string() + blackwall::kSaveStagingMarker +
                    std::to_string(serial));
}

// Removes the staging files an interrupted update left in one container.
void SweepStagingFiles(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
        return;
    }
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec) &&
            IsSaveStagingName(entry.path().filename().string())) {
            std::error_code remove_ec;
            fs::remove(entry.path(), remove_ec);
        }
    }
}

// Sweeps every container directory under a provider root.
void SweepContainerStagingFiles(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return;
    }
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (entry.is_directory(ec)) {
            SweepStagingFiles(entry.path());
        }
    }
}

// Writes one blob beside its destination and flushes it to disk, so the bytes
// are on the volume before the replace can expose them.
bool WriteStagedBlob(const fs::path& staging_path, const std::vector<uint8_t>& bytes) {
#if defined(_WIN32)
    std::FILE* file = nullptr;
    if (_wfopen_s(&file, staging_path.wstring().c_str(), L"wb") != 0 || !file) {
        return false;
    }
#else
    std::FILE* file = std::fopen(staging_path.string().c_str(), "wb");
    if (!file) {
        return false;
    }
#endif
    bool ok = bytes.empty() ||
              std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    if (std::fflush(file) != 0) {
        ok = false;
    }
#if defined(_WIN32)
    if (ok && _commit(_fileno(file)) != 0) {
        ok = false;
    }
#endif
    if (std::fclose(file) != 0) {
        ok = false;
    }
    return ok;
}

// Plain positive decimal only; zero, an empty value or anything else is 0.
uint64_t ParsePositiveDecimal(const char* raw) {
    if (!raw || !*raw) {
        return 0;
    }
    uint64_t value = 0;
    for (const char* p = raw; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
        const uint64_t digit = static_cast<uint64_t>(*p - '0');
        if (value > (UINT64_MAX - digit) / 10) {
            return 0;
        }
        value = value * 10 + digit;
    }
    return value;
}

uint64_t ExistingBlobSize(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        return 0;
    }
    const uint64_t size = static_cast<uint64_t>(fs::file_size(path, ec));
    return ec ? 0 : size;
}

// Issue #849: one journal resolution per open of a container that carries a
// journal. A complete journal is rolled forward, an incomplete one (a torn
// write) is rolled back and a malformed or unusable one is refused; each is
// counted once and logged once.
enum class FileHashState { kAbsent, kPresent, kFailed };

FileHashState HashRegularFile(const fs::path& path, uint64_t* out_hash) {
    if (out_hash) {
        *out_hash = 0;
    }
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) {
        return FileHashState::kFailed;
    }
    if (!exists) {
        return FileHashState::kAbsent;
    }
    ec.clear();
    if (!fs::is_regular_file(path, ec) || ec) {
        return FileHashState::kFailed;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return FileHashState::kFailed;
    }
    uint64_t hash = blackwall::kSaveJournalHashBasis;
    char buffer[65536];
    while (in) {
        in.read(buffer, sizeof(buffer));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            hash = blackwall::SaveJournalHashUpdate(hash, buffer, static_cast<size_t>(got));
        }
    }
    if (!in.eof()) {
        return FileHashState::kFailed;
    }
    if (out_hash) {
        *out_hash = hash;
    }
    return FileHashState::kPresent;
}

void LogSaveJournalAction(const char* action, uint64_t update_id, size_t blobs) {
    char line[160] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][save-journal] action=%s update_id=%016llx blobs=%zu\n", action,
                  static_cast<unsigned long long>(update_id), blobs);
    std::fputs(line, stderr);
    std::fflush(stderr);
}

enum class SaveJournalResolution { kNone, kReplayed, kRolledBack, kRefused };

SaveJournalResolution ResolveContainerJournal(const fs::path& dir) {
    const fs::path journal_path = dir / blackwall::kSaveJournalFileName;
    std::error_code ec;
    const bool exists = fs::exists(journal_path, ec);
    if (ec || !exists) {
        return SaveJournalResolution::kNone;
    }
    blackwall::SaveJournal journal;
    const blackwall::SaveJournalParseResult parsed =
        blackwall::ReadSaveJournalFile(journal_path, &journal);
    if (parsed == blackwall::SaveJournalParseResult::kIncomplete) {
        // A torn write precedes the first replace, so every committed blob is
        // still the old one: drop the journal and the staged debris.
        std::error_code cleanup_ec;
        fs::remove(journal_path, cleanup_ec);
        SweepStagingFiles(dir);
        blackwall::SaveJournalNoteRolledBack();
        LogSaveJournalAction("roll_back", journal.update_id, journal.blobs.size());
        return SaveJournalResolution::kRolledBack;
    }
    if (parsed != blackwall::SaveJournalParseResult::kComplete) {
        std::error_code cleanup_ec;
        fs::remove(journal_path, cleanup_ec);
        SweepStagingFiles(dir);
        blackwall::SaveJournalNoteRefused();
        LogSaveJournalAction("refused", 0, 0);
        return SaveJournalResolution::kRefused;
    }

    // Roll forward every entry of the complete journal in its recorded order.
    bool ok = true;
    for (const blackwall::SaveJournalBlob& blob : journal.blobs) {
        const fs::path final_path = dir / blob.name;
        uint64_t dest_hash = 0;
        const FileHashState dest_state = HashRegularFile(final_path, &dest_hash);
        if (dest_state == FileHashState::kFailed) {
            ok = false;
            break;
        }
        if (!blob.new_present) {
            // Delete entry: an already absent destination is the finished state.
            if (dest_state == FileHashState::kPresent) {
                if (!blob.old_present || dest_hash != blob.old_hash) {
                    ok = false;
                    break;
                }
                std::error_code remove_ec;
                fs::remove(final_path, remove_ec);
                if (remove_ec) {
                    ok = false;
                    break;
                }
            }
            continue;
        }
        if (dest_state == FileHashState::kPresent && dest_hash == blob.new_hash) {
            continue;  // already replaced before the interruption
        }
        const bool matches_old =
            blob.old_present
                ? (dest_state == FileHashState::kPresent && dest_hash == blob.old_hash)
                : (dest_state == FileHashState::kAbsent);
        if (!matches_old) {
            ok = false;
            break;
        }
        // Find the staged replacement carrying the new bytes, and drop any
        // duplicate staging files of the same destination.
        const std::string staging_prefix = blob.name + blackwall::kSaveStagingMarker;
        fs::path chosen;
        std::vector<fs::path> extras;
        std::error_code iter_ec;
        for (const auto& entry : fs::directory_iterator(dir, iter_ec)) {
            if (iter_ec) {
                break;
            }
            if (!entry.is_regular_file(iter_ec)) {
                continue;
            }
            const std::string name = entry.path().filename().string();
            if (name.rfind(staging_prefix, 0) != 0) {
                continue;
            }
            if (chosen.empty()) {
                uint64_t staged_hash = 0;
                if (HashRegularFile(entry.path(), &staged_hash) == FileHashState::kPresent &&
                    staged_hash == blob.new_hash) {
                    chosen = entry.path();
                    continue;
                }
            }
            extras.push_back(entry.path());
        }
        if (iter_ec || chosen.empty()) {
            ok = false;
            break;
        }
        const blackwall::AtomicWriteOutcome replaced = blackwall::ReplaceFileWithRetry(
            chosen.string(), final_path.string());
        for (const fs::path& extra : extras) {
            std::error_code extra_ec;
            fs::remove(extra, extra_ec);
        }
        if (!replaced.ok) {
            ok = false;
            break;
        }
    }
    if (!ok) {
        // The staged bytes no longer complete the journal: refuse it rather
        // than replay it again on every open, and keep what disk holds.
        std::error_code cleanup_ec;
        fs::remove(journal_path, cleanup_ec);
        SweepStagingFiles(dir);
        blackwall::SaveJournalNoteRefused();
        LogSaveJournalAction("refused", journal.update_id, journal.blobs.size());
        return SaveJournalResolution::kRefused;
    }
    std::error_code remove_ec;
    fs::remove(journal_path, remove_ec);
    SweepStagingFiles(dir);
    blackwall::SaveJournalNoteReplayed();
    LogSaveJournalAction("roll_forward", journal.update_id, journal.blobs.size());
    return SaveJournalResolution::kReplayed;
}

// Resolves the journal of every container under a provider root before any
// staging debris is swept.
void ResolveContainerJournalsInRoot(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return;
    }
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (entry.is_directory(ec)) {
            ResolveContainerJournal(entry.path());
        }
    }
}

// Bytes the provider would hold once the update is committed: `base_size`
// committed bytes everywhere under the root, with this container's blobs
// adjusted for the pending replaces and deletes. Staging files never count.
uint64_t ProjectedDirectorySize(uint64_t base_size,
                                const fs::path& container_dir,
                                const XGameSaveUpdate& update) {
    uint64_t projected = base_size;
    for (const auto& del_name : update.pending_deletes) {
        if (update.pending_writes.count(del_name) != 0) {
            continue;  // a later write of the same blob wins, so the delete frees nothing
        }
        const uint64_t old_size =
            ExistingBlobSize(container_dir / SanitizeSaveName(del_name));
        projected = old_size >= projected ? 0 : projected - old_size;
    }
    for (const auto& [blob_name, bytes] : update.pending_writes) {
        const uint64_t old_size =
            ExistingBlobSize(container_dir / SanitizeSaveName(blob_name));
        projected = old_size >= projected ? 0 : projected - old_size;
        const uint64_t added = static_cast<uint64_t>(bytes.size());
        projected = added > UINT64_MAX - projected ? UINT64_MAX : projected + added;
    }
    return projected;
}

// ---------------------------------------------------------------------------
// XPackage locale
// ---------------------------------------------------------------------------
std::string HostLocaleName() {
#if defined(_WIN32)
    wchar_t wide[LOCALE_NAME_MAX_LENGTH] = {};
    if (GetUserDefaultLocaleName(wide, LOCALE_NAME_MAX_LENGTH) > 0) {
        std::string name;
        for (const wchar_t* p = wide; *p; ++p) {
            name.push_back(static_cast<char>(*p));  // locale names are ASCII
        }
        if (!name.empty()) {
            return name;
        }
    }
#endif
    return "en-US";
}

// The languages MicrosoftGame.config declares, in file order.
std::vector<std::string> PackageLanguages() {
    std::vector<std::string> languages;
    const char* root = std::getenv("BLACKWALL_PACKAGE_ROOT");
    if (!root || !*root) {
        return languages;
    }
    std::string xml;
    for (const char* name : {"MicrosoftGame.Config", "MicrosoftGame.config"}) {
        std::ifstream in(fs::path(root) / name, std::ios::binary);
        if (in) {
            xml.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            break;
        }
    }
    // The template's commented-out examples are not declarations.
    for (size_t open; (open = xml.find("<!--")) != std::string::npos;) {
        const size_t close = xml.find("-->", open + 4);
        xml.erase(open, close == std::string::npos ? std::string::npos : close + 3 - open);
    }
    for (size_t pos = 0; (pos = xml.find("<Resource", pos)) != std::string::npos;) {
        pos += 9;
        const size_t end = xml.find('>', pos);
        if (end == std::string::npos) {
            break;
        }
        if (!std::isspace(static_cast<unsigned char>(xml[pos]))) {
            continue;  // <Resources>
        }
        const std::string tag = xml.substr(pos, end - pos);
        const size_t attr = tag.find("Language");
        const size_t quote = attr == std::string::npos ? attr : tag.find_first_of("\"'", attr);
        const size_t close = quote == std::string::npos ? quote : tag.find(tag[quote], quote + 1);
        if (close != std::string::npos) {
            languages.push_back(tag.substr(quote + 1, close - quote - 1));
        }
    }
    return languages;
}

bool SameText(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

// The declared language that serves `locale`: the same name, else the same
// language of another region, else the package's first language.
std::string MatchPackageLanguage(const std::string& locale, const std::vector<std::string>& languages) {
    if (languages.empty()) {
        return locale;
    }
    for (const auto& language : languages) {
        if (SameText(language, locale)) {
            return language;
        }
    }
    const std::string primary = locale.substr(0, locale.find('-'));
    for (const auto& language : languages) {
        if (SameText(language.substr(0, language.find('-')), primary)) {
            return language;
        }
    }
    return languages.front();
}

// ---------------------------------------------------------------------------
// XMem hooks
// ---------------------------------------------------------------------------
std::mutex g_mem_hooks_mutex;
XMemAllocFunction* g_mem_alloc_hook = nullptr;
XMemFreeFunction* g_mem_free_hook = nullptr;

// ---------------------------------------------------------------------------
// XThread TLS flag
// ---------------------------------------------------------------------------
thread_local bool g_thread_time_sensitive = false;

// Issue #310: how many device resources this thread has seen created through
// the d3d12_xs shim (committed and placed resources the shim served from PC
// memory). The allocator-window diagnostic reads it through the window
// registry below to tell a zero-progress window from a thread that never
// asked the window's backend for anything. Per-thread state, not a global
// map, so the counter costs one increment on threads no window watches.
thread_local uint64_t g_thread_device_resource_creations = 0;

}  // namespace

std::string blackwall::xgr::StoredSaveName(const std::string& name) { return SanitizeSaveName(name); }

extern "C" {

// ===========================================================================
// XGameRuntimeInit.h
// ===========================================================================
XGameResult XGameRuntimeInitialize() {
    auto st = blackwall::XGameRuntimeHle::Instance().Initialize(
        blackwall::DeviceType::XboxScarlettAnaconda);
    if (!st.ok()) {
        return XGR_E_FAIL;
    }
    xgr::EnsureProcessTaskQueue();
    return XGR_S_OK;
}

XGameResult XGameRuntimeInitializeWithOptions(const XGameRuntimeOptions* /*options*/) {
    return XGameRuntimeInitialize();
}

void XGameRuntimeUninitialize() {
    xgr::ShutdownTaskSystem();
    blackwall::XGameRuntimeHle::Instance().Shutdown();
}

XGameResult XGameRuntimeIsFeatureAvailable(XGameRuntimeFeature feature, bool* isAvailable) {
    if (!isAvailable) {
        return XGR_E_POINTER;
    }
    switch (feature) {
        case XGameRuntimeFeature_XTaskQueue:
        case XGameRuntimeFeature_XAsync:
        case XGameRuntimeFeature_XUser:
        case XGameRuntimeFeature_XGameSave:
        case XGameRuntimeFeature_XSystem:
        case XGameRuntimeFeature_XMem:
        case XGameRuntimeFeature_XThread:
            *isAvailable = true;
            return XGR_S_OK;
        default:
            *isAvailable = false;
            return XGR_S_OK;
    }
}

// ===========================================================================
// XSystem.h
// ===========================================================================
uint32_t XSystemGetDeviceType() {
    return static_cast<uint32_t>(blackwall::XGameRuntimeHle::Instance().GetDeviceType());
}

XSystemAnalyticsInfo XSystemGetAnalyticsInfo() {
    XSystemAnalyticsInfo info{};
    info.osVersion.major = 10;
    info.osVersion.minor = 0;
    info.osVersion.build = 26100;
    info.osVersion.revision = 2499;
    info.hostingOsVersion = info.osVersion;
    std::strncpy(info.family, "Xbox", sizeof(info.family) - 1);
    std::strncpy(info.form, "Xbox Series X", sizeof(info.form) - 1);
    return info;
}

XSystemRuntimeInfo XSystemGetRuntimeInfo() {
    XSystemRuntimeInfo info{};
    info.runtimeVersion.major = 10;
    info.runtimeVersion.minor = 0;
    info.runtimeVersion.build = 26100;
    info.runtimeVersion.revision = 2499;
    info.availableVersion = info.runtimeVersion;
    return info;
}

XGameResult XSystemGetAppSpecificDeviceId(
    size_t appSpecificDeviceIdSize,
    char* appSpecificDeviceId,
    size_t* appSpecificDeviceIdUsed) {
    return CopyStringToBuffer(
        "BLACKWALL-DEV-00000001-ANACONDA",
        appSpecificDeviceIdSize,
        appSpecificDeviceId,
        appSpecificDeviceIdUsed);
}

XGameResult XSystemGetConsoleId(
    size_t consoleIdSize,
    char* consoleId,
    size_t* consoleIdUsed) {
    return CopyStringToBuffer(
        "BLACKWALL.CONSOLE.0001.0000",
        consoleIdSize,
        consoleId,
        consoleIdUsed);
}

XGameResult XSystemGetXboxLiveSandboxId(
    size_t sandboxIdSize,
    char* sandboxId,
    size_t* sandboxIdUsed) {
    return CopyStringToBuffer(
        "RETAIL",
        sandboxIdSize,
        sandboxId,
        sandboxIdUsed);
}

bool XSystemIsHandleValid(void* handle) {
    return IsRegisteredHandle(handle) || xgr::IsTaskQueueHandle(handle);
}

void* XSystemGetProcessHandle() {
#if defined(_WIN32)
    return static_cast<void*>(GetCurrentProcess());
#else
    return nullptr;
#endif
}

uint32_t XSystemGetConsoleType() {
    return XSystemGetDeviceType();
}

// ===========================================================================
// XUser.h
// ===========================================================================
namespace {
std::mutex g_users_mutex;
std::vector<XUser*> g_active_users;
std::atomic<uint64_t> g_user_change_tokens{0};

// Minimal valid 1x1 RGBA PNG for offline gamer picture queries.
constexpr uint8_t kSyntheticGamerPicPng[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00,
    0x0A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00,
    0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49,
    0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

// Test hook for the per-user save-root fixtures: BLACKWALL_USER_XUID, a plain
// positive decimal or 0x-prefixed hex id, overrides the default profile's id
// on a newly created handle. Unset, zero or an unparseable value keeps the
// default id.
uint64_t OptionalUserXuidOverride() {
    const char* raw = std::getenv("BLACKWALL_USER_XUID");
    if (!raw || !*raw) return 0;
    unsigned base = 10;
    if (raw[0] == '0' && (raw[1] == 'x' || raw[1] == 'X')) {
        base = 16;
        raw += 2;
    }
    if (*raw == '\0') return 0;
    uint64_t value = 0;
    for (const char* p = raw; *p; ++p) {
        unsigned digit = 0;
        if (*p >= '0' && *p <= '9') {
            digit = static_cast<unsigned>(*p - '0');
        } else if (base == 16 && *p >= 'a' && *p <= 'f') {
            digit = static_cast<unsigned>(*p - 'a') + 10u;
        } else if (base == 16 && *p >= 'A' && *p <= 'F') {
            digit = static_cast<unsigned>(*p - 'A') + 10u;
        } else {
            return 0;
        }
        if (digit >= base) return 0;
        if (value > (UINT64_MAX - digit) / base) return 0;
        value = value * base + digit;
    }
    return value;
}

XUser* CreateDefaultUserHandle() {
    auto* user = new (std::nothrow) XUser();
    if (!user) return nullptr;
    blackwall::XUserProfile profile;
    if (blackwall::XGameRuntimeHle::Instance().GetDefaultUser(profile)) {
        user->xuid = profile.xuid;
        user->gamertag_classic = profile.gamertag;
    }
    const uint64_t override_xuid = OptionalUserXuidOverride();
    if (override_xuid != 0) {
        user->xuid = override_xuid;
    }
    RegisterValidHandle(user);
    std::lock_guard<std::mutex> lock(g_users_mutex);
    g_active_users.push_back(user);
    return user;
}

XGameResult CompleteSimpleAsyncResult(XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    const XGameResult hr = XAsyncGetStatus(async, true);
    if (hr == XGR_S_OK) {
        xgr::ReleaseHleAsyncResult(async);
    }
    return hr;
}

XGameResult GetAsyncPayloadSize(XAsyncBlock* async, size_t* buffer_size) {
    if (!async || !buffer_size) return XGR_E_INVALIDARG;
    const XGameResult hr = XAsyncGetStatus(async, true);
    if (hr != XGR_S_OK) {
        *buffer_size = 0;
        return hr;
    }
    auto state = GetAsyncState(async);
    if (!state) {
        *buffer_size = 0;
        return XGR_E_FAIL;
    }
    *buffer_size = state->result_size;
    return XGR_S_OK;
}

XGameResult CopyAsyncPayloadBytes(XAsyncBlock* async, size_t buffer_size, void* buffer,
                                  size_t* buffer_used, std::vector<uint8_t>* out_copy = nullptr) {
    if (!async || !buffer) return XGR_E_INVALIDARG;
    const XGameResult hr = XAsyncGetStatus(async, true);
    if (hr != XGR_S_OK) return hr;
    auto state = GetAsyncState(async);
    if (!state) return XGR_E_FAIL;
    const size_t required = state->result_payload.size();
    if (buffer_size < required) return XGR_E_NOT_SUFFICIENT_BUFFER;
    if (required > 0) {
        std::memcpy(buffer, state->result_payload.data(), required);
    }
    if (buffer_used) *buffer_used = required;
    if (out_copy) *out_copy = state->result_payload;
    xgr::ReleaseHleAsyncResult(async);
    return XGR_S_OK;
}
}  // namespace

XGameResult XUserAddAsync(XUserAddOptions /*options*/, XAsyncBlock* async) {
    if (!async) {
        return XGR_E_INVALIDARG;
    }
    return BeginAsyncOperation(async, [](XAsyncState* st) {
        XUser* user = CreateDefaultUserHandle();
        if (!user) {
            CompleteAsyncState(st, XGR_E_OUTOFMEMORY, 0);
            return;
        }
        st->result_handle = user;
        CompleteAsyncState(st, XGR_S_OK, sizeof(XUserHandle));
    });
}

XGameResult XUserAddResult(XAsyncBlock* async, XUserHandle* newUser) {
    if (!async || !newUser) {
        return XGR_E_INVALIDARG;
    }
    XGameResult hr = XAsyncGetStatus(async, true);
    if (hr != XGR_S_OK) {
        *newUser = nullptr;
        return hr;
    }
    auto state = GetAsyncState(async);
    if (!state || !state->result_handle) {
        *newUser = nullptr;
        return XGR_E_FAIL;
    }
    *newUser = static_cast<XUserHandle>(state->result_handle);
    xgr::ReleaseHleAsyncResult(async);
    return XGR_S_OK;
}

XGameResult XUserDuplicateHandle(XUserHandle handle, XUserHandle* duplicatedHandle) {
    if (!handle || !duplicatedHandle) {
        return XGR_E_INVALIDARG;
    }
    handle->ref_count.fetch_add(1, std::memory_order_relaxed);
    *duplicatedHandle = handle;
    return XGR_S_OK;
}

void XUserCloseHandle(XUserHandle user) {
    if (!user) {
        return;
    }
    if (user->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        {
            std::lock_guard<std::mutex> lock(g_users_mutex);
            g_active_users.erase(
                std::remove(g_active_users.begin(), g_active_users.end(), user),
                g_active_users.end());
        }
        UnregisterValidHandle(user);
        delete user;
    }
}

int32_t XUserCompare(XUserHandle user1, XUserHandle user2) {
    if (user1 == user2) return 0;
    uint64_t id1 = 0;
    uint64_t id2 = 0;
    const bool has1 = user1 && XUserGetId(user1, &id1) == XGR_S_OK;
    const bool has2 = user2 && XUserGetId(user2, &id2) == XGR_S_OK;
    if (has1 != has2) return has1 ? 1 : -1;
    return id1 == id2 ? 0 : (id1 < id2 ? -1 : 1);
}

XGameResult XUserGetId(XUserHandle user, uint64_t* userId) {
    if (!user || !userId) {
        return XGR_E_INVALIDARG;
    }
    *userId = user->xuid;
    return XGR_S_OK;
}

XGameResult XUserGetLocalId(XUserHandle user, XUserLocalId* userLocalId) {
    if (!user || !userLocalId) {
        return XGR_E_INVALIDARG;
    }
    userLocalId->value = user->local_id;
    return XGR_S_OK;
}

XGameResult XUserGetGamertag(
    XUserHandle user,
    XUserGamertagComponent gamertagComponent,
    size_t gamertagSize,
    char* gamertag,
    size_t* gamertagUsed) {
    if (!user) {
        return XGR_E_INVALIDARG;
    }
    const std::string* src = &user->gamertag_classic;
    switch (gamertagComponent) {
        case XUserGamertagComponent_Classic:
            src = &user->gamertag_classic;
            break;
        case XUserGamertagComponent_Modern:
            src = &user->gamertag_modern;
            break;
        case XUserGamertagComponent_ModernSuffix:
            src = &user->gamertag_suffix;
            break;
        case XUserGamertagComponent_UniqueModern:
            src = &user->gamertag_unique;
            break;
        default:
            return XGR_E_INVALIDARG;
    }
    return CopyStringToBuffer(*src, gamertagSize, gamertag, gamertagUsed);
}

XGameResult XUserGetState(XUserHandle user, XUserState* state) {
    if (!user || !state) {
        return XGR_E_INVALIDARG;
    }
    *state = user->state;
    return XGR_S_OK;
}

XGameResult XUserGetAgeGroup(XUserHandle user, XUserAgeGroup* ageGroup) {
    if (!user || !ageGroup) {
        return XGR_E_INVALIDARG;
    }
    *ageGroup = user->age_group;
    return XGR_S_OK;
}

XGameResult XUserGetIsGuest(XUserHandle user, bool* isGuest) {
    if (!user || !isGuest) {
        return XGR_E_INVALIDARG;
    }
    *isGuest = user->is_guest;
    return XGR_S_OK;
}

XGameResult XUserGetMaxUsers(uint32_t* maxUsers) {
    if (!maxUsers) {
        return XGR_E_POINTER;
    }
    *maxUsers = 16;
    return XGR_S_OK;
}

XGameResult XUserCheckPrivilege(
    XUserHandle user,
    XUserPrivilegeOptions /*options*/,
    XUserPrivilege /*privilege*/,
    bool* hasPrivilege,
    XUserPrivilegeDenyReason* reason) {
    if (!user || !hasPrivilege) {
        return XGR_E_INVALIDARG;
    }
    *hasPrivilege = true;
    if (reason) {
        *reason = XUserPrivilegeDenyReason_None;
    }
    return XGR_S_OK;
}

XGameResult XUserGetDefaultXuid(uint64_t* out_xuid) {
    if (!out_xuid) {
        return XGR_E_INVALIDARG;
    }
    blackwall::XUserProfile user;
    if (!blackwall::XGameRuntimeHle::Instance().GetDefaultUser(user)) {
        return XGR_E_GAMERUNTIME_NOT_INITIALIZED;
    }
    *out_xuid = user.xuid;
    return XGR_S_OK;
}

XGameResult XUserFindUserByLocalId(XUserLocalId userLocalId, XUserHandle* handle) {
    if (!handle) return XGR_E_INVALIDARG;
    *handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_users_mutex);
        for (XUser* u : g_active_users) {
            if (u && u->local_id == userLocalId.value) {
                u->ref_count.fetch_add(1, std::memory_order_relaxed);
                *handle = u;
                return XGR_S_OK;
            }
        }
    }
    if (userLocalId.value == 1) {
        *handle = CreateDefaultUserHandle();
        return *handle ? XGR_S_OK : XGR_E_OUTOFMEMORY;
    }
    return XGR_E_FAIL;
}

XGameResult XUserFindUserById(uint64_t userId, XUserHandle* handle) {
    if (!handle) return XGR_E_INVALIDARG;
    *handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_users_mutex);
        for (XUser* u : g_active_users) {
            if (u && u->xuid == userId) {
                u->ref_count.fetch_add(1, std::memory_order_relaxed);
                *handle = u;
                return XGR_S_OK;
            }
        }
    }
    uint64_t default_xuid = 0;
    if (XUserGetDefaultXuid(&default_xuid) == XGR_S_OK && userId == default_xuid) {
        *handle = CreateDefaultUserHandle();
        return *handle ? XGR_S_OK : XGR_E_OUTOFMEMORY;
    }
    return XGR_E_FAIL;
}

XGameResult XUserGetGamerPictureAsync(
    XUserHandle user,
    XUserGamerPictureSize /*pictureSize*/,
    XAsyncBlock* async) {
    if (!user || !async) return XGR_E_INVALIDARG;
    return BeginAsyncOperation(async, [](XAsyncState* st) {
        st->result_payload.assign(
            kSyntheticGamerPicPng,
            kSyntheticGamerPicPng + sizeof(kSyntheticGamerPicPng));
        CompleteAsyncState(st, XGR_S_OK, st->result_payload.size());
    });
}

XGameResult XUserGetGamerPictureResultSize(XAsyncBlock* async, size_t* bufferSize) {
    return GetAsyncPayloadSize(async, bufferSize);
}

XGameResult XUserGetGamerPictureResult(
    XAsyncBlock* async,
    size_t bufferSize,
    void* buffer,
    size_t* bufferUsed) {
    return CopyAsyncPayloadBytes(async, bufferSize, buffer, bufferUsed);
}

XGameResult XUserResolvePrivilegeWithUiAsync(
    XUserHandle user,
    XUserPrivilegeOptions /*options*/,
    XUserPrivilege /*privilege*/,
    XAsyncBlock* async) {
    if (!user || !async) return XGR_E_INVALIDARG;
    return BeginAsyncOperation(async, [](XAsyncState* st) {
        CompleteAsyncState(st, XGR_S_OK, 0);
    });
}

XGameResult XUserResolvePrivilegeWithUiResult(XAsyncBlock* async) {
    return CompleteSimpleAsyncResult(async);
}

XGameResult XUserGetTokenAndSignatureAsync(
    XUserHandle user,
    XUserGetTokenAndSignatureOptions /*options*/,
    const char* method,
    const char* url,
    size_t /*headerCount*/,
    const XUserGetTokenAndSignatureHttpHeader* /*headers*/,
    size_t /*bodySize*/,
    const void* /*bodyBuffer*/,
    XAsyncBlock* async) {
    if (!user || !method || !url || !async) return XGR_E_INVALIDARG;
    const uint64_t xuid = user->xuid;
    return BeginAsyncOperation(async, [xuid](XAsyncState* st) {
        char token_buf[96]{};
        std::snprintf(token_buf, sizeof(token_buf), "XBL3.0 x=%016llx;BlackwallOfflineToken",
                      static_cast<unsigned long long>(xuid));
        constexpr char kSig[] = "BlackwallOfflineSignature";
        const size_t tok_sz = std::strlen(token_buf) + 1;
        const size_t sig_sz = sizeof(kSig);
        const size_t total = sizeof(XUserGetTokenAndSignatureData) + tok_sz + sig_sz;

        st->result_payload.resize(total);
        auto* hdr = reinterpret_cast<XUserGetTokenAndSignatureData*>(st->result_payload.data());
        hdr->tokenSize = tok_sz;
        hdr->signatureSize = sig_sz;
        hdr->token = nullptr;
        hdr->signature = nullptr;
        std::memcpy(st->result_payload.data() + sizeof(*hdr), token_buf, tok_sz);
        std::memcpy(st->result_payload.data() + sizeof(*hdr) + tok_sz, kSig, sig_sz);
        CompleteAsyncState(st, XGR_S_OK, total);
    });
}

XGameResult XUserGetTokenAndSignatureResultSize(XAsyncBlock* async, size_t* bufferSize) {
    return GetAsyncPayloadSize(async, bufferSize);
}

XGameResult XUserGetTokenAndSignatureResult(
    XAsyncBlock* async,
    size_t bufferSize,
    void* buffer,
    XUserGetTokenAndSignatureData** ptrToBuffer,
    size_t* bufferUsed) {
    if (!ptrToBuffer) return XGR_E_INVALIDARG;
    const XGameResult hr = CopyAsyncPayloadBytes(async, bufferSize, buffer, bufferUsed);
    if (hr != XGR_S_OK) {
        *ptrToBuffer = nullptr;
        return hr;
    }
    auto* hdr = static_cast<XUserGetTokenAndSignatureData*>(buffer);
    auto* base = static_cast<const char*>(buffer);
    hdr->token = base + sizeof(*hdr);
    hdr->signature = hdr->token + hdr->tokenSize;
    *ptrToBuffer = hdr;
    return XGR_S_OK;
}

XGameResult XUserGetTokenAndSignatureUtf16Async(
    XUserHandle user,
    XUserGetTokenAndSignatureOptions /*options*/,
    const wchar_t* method,
    const wchar_t* url,
    size_t /*headerCount*/,
    const XUserGetTokenAndSignatureUtf16HttpHeader* /*headers*/,
    size_t /*bodySize*/,
    const void* /*bodyBuffer*/,
    XAsyncBlock* async) {
    if (!user || !method || !url || !async) return XGR_E_INVALIDARG;
    const uint64_t xuid = user->xuid;
    return BeginAsyncOperation(async, [xuid](XAsyncState* st) {
        wchar_t token_buf[96]{};
        std::swprintf(token_buf, 96, L"XBL3.0 x=%016llx;BlackwallOfflineToken",
                      static_cast<unsigned long long>(xuid));
        constexpr wchar_t kSig[] = L"BlackwallOfflineSignature";
        const size_t tok_sz = (std::wcslen(token_buf) + 1) * sizeof(wchar_t);
        const size_t sig_sz = sizeof(kSig);
        const size_t total = sizeof(XUserGetTokenAndSignatureUtf16Data) + tok_sz + sig_sz;

        st->result_payload.resize(total);
        auto* hdr = reinterpret_cast<XUserGetTokenAndSignatureUtf16Data*>(st->result_payload.data());
        hdr->tokenSize = tok_sz;
        hdr->signatureSize = sig_sz;
        hdr->token = nullptr;
        hdr->signature = nullptr;
        std::memcpy(st->result_payload.data() + sizeof(*hdr), token_buf, tok_sz);
        std::memcpy(st->result_payload.data() + sizeof(*hdr) + tok_sz, kSig, sig_sz);
        CompleteAsyncState(st, XGR_S_OK, total);
    });
}

XGameResult XUserGetTokenAndSignatureUtf16ResultSize(XAsyncBlock* async, size_t* bufferSize) {
    return GetAsyncPayloadSize(async, bufferSize);
}

XGameResult XUserGetTokenAndSignatureUtf16Result(
    XAsyncBlock* async,
    size_t bufferSize,
    void* buffer,
    XUserGetTokenAndSignatureUtf16Data** ptrToBuffer,
    size_t* bufferUsed) {
    if (!ptrToBuffer) return XGR_E_INVALIDARG;
    const XGameResult hr = CopyAsyncPayloadBytes(async, bufferSize, buffer, bufferUsed);
    if (hr != XGR_S_OK) {
        *ptrToBuffer = nullptr;
        return hr;
    }
    auto* hdr = static_cast<XUserGetTokenAndSignatureUtf16Data*>(buffer);
    auto* base = static_cast<const uint8_t*>(buffer);
    hdr->token = reinterpret_cast<const wchar_t*>(base + sizeof(*hdr));
    hdr->signature = reinterpret_cast<const wchar_t*>(base + sizeof(*hdr) + hdr->tokenSize);
    *ptrToBuffer = hdr;
    return XGR_S_OK;
}

XGameResult XUserResolveIssueWithUiAsync(XUserHandle user, const char* url, XAsyncBlock* async) {
    if (!user || !url || !async) return XGR_E_INVALIDARG;
    return BeginAsyncOperation(async, [](XAsyncState* st) {
        CompleteAsyncState(st, XGR_S_OK, 0);
    });
}

XGameResult XUserResolveIssueWithUiResult(XAsyncBlock* async) {
    return CompleteSimpleAsyncResult(async);
}

XGameResult XUserResolveIssueWithUiUtf16Async(XUserHandle user, const wchar_t* url, XAsyncBlock* async) {
    if (!user || !url || !async) return XGR_E_INVALIDARG;
    return BeginAsyncOperation(async, [](XAsyncState* st) {
        CompleteAsyncState(st, XGR_S_OK, 0);
    });
}

XGameResult XUserResolveIssueWithUiUtf16Result(XAsyncBlock* async) {
    return CompleteSimpleAsyncResult(async);
}

XGameResult XUserRegisterForChangeEvent(
    XTaskQueueHandle /*queue*/,
    void* /*context*/,
    XUserChangeEventCallback* callback,
    XTaskQueueRegistrationToken* token) {
    if (!callback || !token) return XGR_E_INVALIDARG;
    std::memset(token, 0, sizeof(*token));
    const uint64_t id = g_user_change_tokens.fetch_add(1, std::memory_order_relaxed) + 1;
    std::memcpy(token, &id, sizeof(id) < sizeof(*token) ? sizeof(id) : sizeof(*token));
    return XGR_S_OK;
}

bool XUserUnregisterForChangeEvent(XTaskQueueRegistrationToken token, bool /*wait*/) {
    uint64_t id = 0;
    std::memcpy(&id, &token, sizeof(id) < sizeof(token) ? sizeof(id) : sizeof(token));
    return id != 0 && id <= g_user_change_tokens.load(std::memory_order_relaxed);
}

XGameResult XUserGetSignOutDeferral(XUserSignOutDeferralHandle* deferral) {
    if (!deferral) return XGR_E_INVALIDARG;
    auto* handle = new (std::nothrow) XUserSignOutDeferral();
    if (!handle) {
        *deferral = nullptr;
        return XGR_E_OUTOFMEMORY;
    }
    *deferral = handle;
    return XGR_S_OK;
}

void XUserCloseSignOutDeferralHandle(XUserSignOutDeferralHandle deferral) {
    if (!deferral) return;
    if (deferral->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete deferral;
    }
}

// ===========================================================================
// XGameSave.h
// ===========================================================================
XGameResult XGameSaveInitializeProvider(
    XUserHandle requestingUser,
    const char* configurationId,
    bool /*syncOnDemand*/,
    XGameSaveProviderHandle* provider) {
    if (!requestingUser || !IsValidSaveName(configurationId) || !provider) {
        return XGR_E_INVALIDARG;
    }
    auto* p = new (std::nothrow) XGameSaveProvider();
    if (!p) {
        return XGR_E_OUTOFMEMORY;
    }
    p->config_id = configurationId;
    p->root_dir = SaveRootForUser(requestingUser, p->config_id);
    if (p->root_dir.empty()) {
        delete p;
        return XGR_E_FAIL;
    }
    std::error_code ec;
    fs::create_directories(p->root_dir, ec);
    if (ec) {
        delete p;
        return XGR_E_FAIL;
    }
    // One host volume query per open; the quota answer is bounded by it.
    blackwall::VolumeSpace volume;
    if (blackwall::QueryVolumeSpace(p->root_dir, &volume)) {
        p->volume_known = true;
        p->volume_available_free = volume.available_free_bytes;
    }
    const uint64_t quota_override =
        ParsePositiveDecimal(std::getenv("BLACKWALL_SAVE_QUOTA_BYTES"));
    if (quota_override != 0) {
        p->max_quota_bytes = quota_override;
    }
    // An interrupted update can leave a journal and staging files behind;
    // opening the provider resolves every journal first (a complete one
    // needs its staged files to roll forward), then sweeps the debris so a
    // restart starts from committed blobs only.
    ResolveContainerJournalsInRoot(p->root_dir);
    SweepContainerStagingFiles(p->root_dir);
    p->evidence_token = blackwall::save_evidence::SaveEvidenceNoteProviderOpened(
        p->config_id, p->root_dir.string());
    RegisterValidHandle(p);
    *provider = p;
    return XGR_S_OK;
}

XGameResult XGameSaveInitializeProviderAsync(
    XUserHandle requestingUser,
    const char* configurationId,
    bool syncOnDemand,
    XAsyncBlock* async) {
    if (!requestingUser || !configurationId || !async) {
        return XGR_E_INVALIDARG;
    }
    std::string cfg = configurationId;
    requestingUser->ref_count.fetch_add(1, std::memory_order_relaxed);
    const XGameResult hr = BeginAsyncOperation(
        async, [requestingUser, cfg, syncOnDemand](XAsyncState* st) {
            XGameSaveProviderHandle prov = nullptr;
            const XGameResult init_hr = XGameSaveInitializeProvider(
                requestingUser, cfg.c_str(), syncOnDemand, &prov);
            XUserCloseHandle(requestingUser);
            st->result_handle = prov;
            CompleteAsyncState(st, init_hr, sizeof(XGameSaveProviderHandle));
        });
    if (hr != XGR_S_OK) {
        XUserCloseHandle(requestingUser);
    }
    return hr;
}

XGameResult XGameSaveInitializeProviderResult(
    XAsyncBlock* async,
    XGameSaveProviderHandle* provider) {
    if (!async || !provider) {
        return XGR_E_INVALIDARG;
    }
    XGameResult hr = XAsyncGetStatus(async, true);
    if (hr != XGR_S_OK) {
        *provider = nullptr;
        return hr;
    }
    auto state = GetAsyncState(async);
    if (!state || !state->result_handle) {
        *provider = nullptr;
        return XGR_E_FAIL;
    }
    *provider = static_cast<XGameSaveProviderHandle>(state->result_handle);
    xgr::ReleaseHleAsyncResult(async);
    return XGR_S_OK;
}

void XGameSaveCloseProvider(XGameSaveProviderHandle provider) {
    if (!provider) {
        return;
    }
    if (provider->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        UnregisterValidHandle(provider);
        delete provider;
    }
}

XGameResult XGameSaveGetRemainingQuota(
    XGameSaveProviderHandle provider,
    int64_t* remainingQuota) {
    if (!provider || !remainingQuota) {
        return XGR_E_INVALIDARG;
    }
    std::lock_guard<std::mutex> lock(provider->mutex);
    blackwall::SaveSpaceFigures figures;
    if (!blackwall::ComputeSaveSpace(provider->root_dir, provider->max_quota_bytes,
                                     provider->volume_available_free,
                                     provider->volume_known, &figures)) {
        return XGR_E_FAIL;
    }
    *remainingQuota = static_cast<int64_t>(figures.remaining_bytes);
    return XGR_S_OK;
}

XGameResult XGameSaveGetRemainingQuotaAsync(
    XGameSaveProviderHandle provider,
    XAsyncBlock* async) {
    if (!provider || !async) {
        return XGR_E_INVALIDARG;
    }
    provider->ref_count.fetch_add(1, std::memory_order_relaxed);
    const XGameResult hr = BeginAsyncOperation(async, [provider](XAsyncState* st) {
        int64_t quota = 0;
        const XGameResult qhr = XGameSaveGetRemainingQuota(provider, &quota);
        XGameSaveCloseProvider(provider);
        if (qhr != XGR_S_OK) {
            CompleteAsyncState(st, qhr, 0);
            return;
        }
        st->result_payload.resize(sizeof(quota));
        std::memcpy(st->result_payload.data(), &quota, sizeof(quota));
        CompleteAsyncState(st, XGR_S_OK, sizeof(quota));
    });
    if (hr != XGR_S_OK) {
        XGameSaveCloseProvider(provider);
    }
    return hr;
}

XGameResult XGameSaveGetRemainingQuotaResult(
    XAsyncBlock* async,
    int64_t* remainingQuota) {
    if (!async || !remainingQuota) {
        return XGR_E_INVALIDARG;
    }
    size_t used = 0;
    return CopyAsyncPayloadBytes(async, sizeof(*remainingQuota), remainingQuota, &used);
}

XGameResult XGameSaveCreateContainer(
    XGameSaveProviderHandle provider,
    const char* name,
    XGameSaveContainerHandle* containerContext) {
    if (!provider || !IsValidSaveName(name) || !containerContext) {
        return XGR_E_INVALIDARG;
    }
    auto* c = new (std::nothrow) XGameSaveContainer();
    if (!c) {
        return XGR_E_OUTOFMEMORY;
    }
    provider->ref_count.fetch_add(1, std::memory_order_relaxed);
    c->provider = provider;
    c->name = name;
    c->dir_path = provider->root_dir / SanitizeSaveName(name);
    std::error_code ec;
    fs::create_directories(c->dir_path, ec);
    ResolveContainerJournal(c->dir_path);
    SweepStagingFiles(c->dir_path);
    RegisterValidHandle(c);
    *containerContext = c;
    return XGR_S_OK;
}

void XGameSaveCloseContainer(XGameSaveContainerHandle context) {
    if (!context) {
        return;
    }
    if (context->ref_count.fetch_sub(1, std::memory_order_acq_rel) != 1) {
        return;
    }
    XGameSaveProviderHandle prov = context->provider;
    UnregisterValidHandle(context);
    delete context;
    if (prov) {
        XGameSaveCloseProvider(prov);
    }
}

XGameResult XGameSaveDeleteContainer(
    XGameSaveProviderHandle provider,
    const char* name) {
    if (!provider || !IsValidSaveName(name)) {
        return XGR_E_INVALIDARG;
    }
    std::lock_guard<std::mutex> lock(provider->mutex);
    std::error_code ec;
    fs::remove_all(provider->root_dir / SanitizeSaveName(name), ec);
    return ec ? XGR_E_FAIL : XGR_S_OK;
}

XGameResult XGameSaveDeleteContainerAsync(
    XGameSaveProviderHandle provider,
    const char* name,
    XAsyncBlock* async) {
    if (!provider || !IsValidSaveName(name) || !async) {
        return XGR_E_INVALIDARG;
    }
    std::string container_name(name);
    provider->ref_count.fetch_add(1, std::memory_order_relaxed);
    const XGameResult hr = BeginAsyncOperation(async, [provider, container_name = std::move(container_name)](XAsyncState* st) {
        const XGameResult dhr = XGameSaveDeleteContainer(provider, container_name.c_str());
        XGameSaveCloseProvider(provider);
        CompleteAsyncState(st, dhr, 0);
    });
    if (hr != XGR_S_OK) {
        XGameSaveCloseProvider(provider);
    }
    return hr;
}

XGameResult XGameSaveDeleteContainerResult(XAsyncBlock* async) {
    return CompleteSimpleAsyncResult(async);
}

XGameResult XGameSaveEnumerateContainerInfo(
    XGameSaveProviderHandle provider,
    void* context,
    XGameSaveContainerInfoCallback* callback) {
    if (!provider || !callback) {
        return XGR_E_INVALIDARG;
    }
    struct Entry {
        std::string name;
        uint32_t blob_count;
        uint64_t total_size;
    };
    std::vector<Entry> entries;
    std::unique_lock<std::mutex> lock(provider->mutex);
    std::error_code ec;
    if (!fs::exists(provider->root_dir, ec)) {
        return XGR_S_OK;
    }
    for (const auto& entry : fs::directory_iterator(provider->root_dir, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const std::string cname = entry.path().filename().string();
        uint32_t blob_count = 0;
        uint64_t total_size = 0;
        for (const auto& f : fs::directory_iterator(entry.path(), ec)) {
            if (f.is_regular_file(ec) &&
                !blackwall::IsSaveMetadataName(f.path().filename().string())) {
                ++blob_count;
                total_size += f.file_size(ec);
            }
        }
        entries.push_back({cname, blob_count, total_size});
    }
    lock.unlock();
    for (const auto& entry : entries) {
        XGameSaveContainerInfo info{};
        info.name = entry.name.c_str();
        info.displayName = entry.name.c_str();
        info.blobCount = entry.blob_count;
        info.totalSize = entry.total_size;
        info.lastModifiedTime = 0;
        info.needsSync = false;
        if (!callback(&info, context)) {
            break;
        }
    }
    return XGR_S_OK;
}

XGameResult XGameSaveEnumerateContainerInfoByName(
    XGameSaveProviderHandle provider,
    const char* containerNamePrefix,
    void* context,
    XGameSaveContainerInfoCallback* callback) {
    if (!provider || !callback) {
        return XGR_E_INVALIDARG;
    }
    const std::string prefix = containerNamePrefix ? containerNamePrefix : "";
    struct FilterCtx {
        const std::string* prefix;
        void* user_context;
        XGameSaveContainerInfoCallback* user_callback;
    } filter_ctx{&prefix, context, callback};
    return XGameSaveEnumerateContainerInfo(
        provider,
        &filter_ctx,
        [](const XGameSaveContainerInfo* info, void* ctx) -> bool {
            auto* f = static_cast<FilterCtx*>(ctx);
            if (!f->prefix->empty()) {
                if (!info->name || std::strncmp(info->name, f->prefix->c_str(), f->prefix->size()) != 0) {
                    return true;
                }
            }
            return f->user_callback(info, f->user_context);
        });
}

XGameResult XGameSaveGetContainerInfo(
    XGameSaveProviderHandle provider,
    const char* containerName,
    void* context,
    XGameSaveContainerInfoCallback* callback) {
    if (!provider || !containerName || !*containerName || !callback) {
        return XGR_E_INVALIDARG;
    }
    struct ExactCtx {
        const char* target;
        void* user_context;
        XGameSaveContainerInfoCallback* user_callback;
        bool found = false;
    } exact_ctx{containerName, context, callback, false};
    const XGameResult hr = XGameSaveEnumerateContainerInfo(
        provider,
        &exact_ctx,
        [](const XGameSaveContainerInfo* info, void* ctx) -> bool {
            auto* e = static_cast<ExactCtx*>(ctx);
            if (info->name && std::strcmp(info->name, e->target) == 0) {
                e->found = true;
                e->user_callback(info, e->user_context);
                return false;
            }
            return true;
        });
    if (hr != XGR_S_OK) {
        return hr;
    }
    return exact_ctx.found ? XGR_S_OK : XGR_E_GS_CONTAINER_NOT_IN_SYNC;
}

XGameResult XGameSaveCreateUpdate(
    XGameSaveContainerHandle container,
    const char* displayName,
    XGameSaveUpdateHandle* updateContext) {
    if (!container || !updateContext) {
        return XGR_E_INVALIDARG;
    }
    auto* u = new (std::nothrow) XGameSaveUpdate();
    if (!u) {
        return XGR_E_OUTOFMEMORY;
    }
    container->ref_count.fetch_add(1, std::memory_order_relaxed);
    u->container = container;
    u->display_name = displayName ? displayName : container->name;
    RegisterValidHandle(u);
    *updateContext = u;
    return XGR_S_OK;
}

void XGameSaveCloseUpdate(XGameSaveUpdateHandle context) {
    if (!context) {
        return;
    }
    if (context->ref_count.fetch_sub(1, std::memory_order_acq_rel) != 1) {
        return;
    }
    XGameSaveContainerHandle container = context->container;
    UnregisterValidHandle(context);
    delete context;
    if (container) {
        XGameSaveCloseContainer(container);
    }
}

XGameResult XGameSaveSubmitBlobWrite(
    XGameSaveUpdateHandle updateContext,
    const char* blobName,
    const uint8_t* data,
    size_t byteCount) {
    if (!updateContext || !IsValidSaveName(blobName) || (!data && byteCount > 0)) {
        return XGR_E_INVALIDARG;
    }
    std::vector<uint8_t> copy;
    if (byteCount > 0) {
        copy.assign(data, data + byteCount);
    }
    updateContext->pending_writes[blobName] = std::move(copy);
    return XGR_S_OK;
}

XGameResult XGameSaveSubmitBlobDelete(
    XGameSaveUpdateHandle updateContext,
    const char* blobName) {
    if (!updateContext || !IsValidSaveName(blobName)) {
        return XGR_E_INVALIDARG;
    }
    updateContext->pending_writes.erase(blobName);
    updateContext->pending_deletes.emplace_back(blobName);
    return XGR_S_OK;
}

XGameResult XGameSaveSubmitUpdate(XGameSaveUpdateHandle updateContext) {
    if (!updateContext || !updateContext->container || !updateContext->container->provider) {
        return XGR_E_INVALIDARG;
    }
    auto* provider = updateContext->container->provider;
    const fs::path& dir = updateContext->container->dir_path;
    std::lock_guard<std::mutex> lock(provider->mutex);

    std::error_code ec;
    fs::create_directories(dir, ec);
    // A journal an earlier update of this container left behind is resolved
    // before this update touches anything, then the staging debris goes.
    ResolveContainerJournal(dir);
    SweepStagingFiles(dir);

    // The quota is settled before any temporary is created or any blob is
    // touched, so a refusal reports itself and leaves the data as it was. The
    // bounded walk fails honestly instead of refusing on a partial total.
    uint64_t used_now = 0;
    if (!blackwall::MeasureDirectoryBytesBounded(provider->root_dir, &used_now)) {
        return XGR_E_FAIL;
    }
    const uint64_t projected = ProjectedDirectorySize(used_now, dir, *updateContext);
    if (projected > provider->max_quota_bytes) {
        return XGR_E_GS_QUOTA_EXCEEDED;
    }
    if (provider->volume_known) {
        const uint64_t added = projected > used_now ? projected - used_now : 0;
        if (added > provider->volume_available_free) {
            return XGR_E_GS_QUOTA_EXCEEDED;
        }
    }

    // Stage every written blob beside its destination, flushed to disk.
    struct StagedBlob {
        fs::path staging_path;
        fs::path final_path;
        std::string destination_name;
        bool old_present = false;
        uint64_t old_hash = 0;
        uint64_t new_hash = 0;
    };
    std::vector<StagedBlob> staged;
    staged.reserve(updateContext->pending_writes.size());
    const uint64_t interrupt_after = ParsePositiveDecimal(
        std::getenv("BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS"));
    bool interrupted = false;
    for (const auto& [blob_name, bytes] : updateContext->pending_writes) {
        fs::path final_path = dir / SanitizeSaveName(blob_name);
        fs::path staging_path = StagingPathFor(final_path);
        if (!WriteStagedBlob(staging_path, bytes)) {
            std::error_code cleanup_ec;
            fs::remove(staging_path, cleanup_ec);
            for (const auto& staged_blob : staged) {
                fs::remove(staged_blob.staging_path, cleanup_ec);
            }
            return XGR_E_FAIL;
        }
        StagedBlob entry;
        entry.staging_path = std::move(staging_path);
        entry.final_path = final_path;
        entry.destination_name = final_path.filename().string();
        entry.new_hash = blackwall::SaveJournalHash(
            bytes.empty() ? nullptr : bytes.data(), bytes.size());
        uint64_t old_hash = 0;
        const FileHashState old_state = HashRegularFile(final_path, &old_hash);
        if (old_state == FileHashState::kFailed) {
            std::error_code cleanup_ec;
            fs::remove(entry.staging_path, cleanup_ec);
            for (const auto& staged_blob : staged) {
                fs::remove(staged_blob.staging_path, cleanup_ec);
            }
            return XGR_E_FAIL;
        }
        entry.old_present = old_state == FileHashState::kPresent;
        entry.old_hash = old_hash;
        // Two raw names can sanitize to one destination; the earlier staged
        // file of the same destination is superseded here so the journal lists
        // every destination once, in replace order.
        bool superseded = false;
        for (auto& earlier : staged) {
            if (earlier.destination_name == entry.destination_name) {
                std::error_code cleanup_ec;
                fs::remove(earlier.staging_path, cleanup_ec);
                earlier.staging_path = std::move(entry.staging_path);
                earlier.new_hash = entry.new_hash;
                superseded = true;
                break;
            }
        }
        if (!superseded) {
            staged.push_back(std::move(entry));
        }
        if (interrupt_after != 0 && staged.size() >= interrupt_after) {
            // Simulated interruption for the crash-safety test: the update
            // stops as if the process had ended before the journal is written.
            // Nothing is replaced and the staged files stay as the debris a
            // crash leaves for the next open to sweep.
            interrupted = true;
            break;
        }
    }
    if (interrupted) {
        return XGR_E_ABORT;
    }

    // Issue #849: one update journal before the first replace, naming the
    // update id, the ordered blob list and the old and new content hashes of
    // every blob. A clean update removes it after the last replace and the
    // deletes.
    blackwall::SaveJournal journal;
    journal.update_id =
        g_save_journal_update_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    for (const auto& staged_blob : staged) {
        blackwall::SaveJournalBlob entry;
        entry.name = staged_blob.destination_name;
        entry.old_present = staged_blob.old_present;
        entry.old_hash = staged_blob.old_hash;
        entry.new_present = true;
        entry.new_hash = staged_blob.new_hash;
        journal.blobs.push_back(std::move(entry));
    }
    for (const auto& del_name : updateContext->pending_deletes) {
        if (updateContext->pending_writes.count(del_name) != 0) {
            continue;
        }
        const std::string dest_name = SanitizeSaveName(del_name);
        uint64_t old_hash = 0;
        const FileHashState old_state = HashRegularFile(dir / dest_name, &old_hash);
        if (old_state != FileHashState::kPresent) {
            continue;  // a delete of a blob that does not exist changes nothing
        }
        blackwall::SaveJournalBlob entry;
        entry.name = dest_name;
        entry.old_present = true;
        entry.old_hash = old_hash;
        entry.new_present = false;
        journal.blobs.push_back(std::move(entry));
    }
    const fs::path journal_path = dir / blackwall::kSaveJournalFileName;
    const bool use_journal = !journal.blobs.empty();
    if (use_journal && !blackwall::WriteSaveJournalFile(journal_path, journal)) {
        std::error_code cleanup_ec;
        fs::remove(journal_path, cleanup_ec);
        for (const auto& staged_blob : staged) {
            fs::remove(staged_blob.staging_path, cleanup_ec);
        }
        return XGR_E_FAIL;
    }

    // Publish: one atomic replace per blob, so every destination is either the
    // complete old blob or the complete new one. The journal stays on disk
    // until the last replace and the deletes have completed.
    const uint64_t interrupt_after_published = ParsePositiveDecimal(
        std::getenv("BLACKWALL_SAVE_INTERRUPT_AFTER_PUBLISHED_BLOBS"));
    size_t published = 0;
    for (const auto& staged_blob : staged) {
        const blackwall::AtomicWriteOutcome replaced = blackwall::ReplaceFileWithRetry(
            staged_blob.staging_path.string(), staged_blob.final_path.string());
        if (!replaced.ok) {
            // Leave the journal and the remaining staged blobs for the next
            // open to roll forward or refuse.
            return XGR_E_FAIL;
        }
        ++published;
        if (interrupt_after_published != 0 && published >= interrupt_after_published) {
            // Simulated interruption for the crash-safety test: the update
            // stops between two replaces, as a crash does, with the journal
            // and the remaining staged files left for the next open.
            return XGR_E_ABORT;
        }
    }

    // Deletes run only once every replacement is in place, so a failure during
    // staging never removes data that the update did not replace.
    for (const auto& del_name : updateContext->pending_deletes) {
        if (updateContext->pending_writes.count(del_name) != 0) {
            continue;
        }
        std::error_code remove_ec;
        fs::remove(dir / SanitizeSaveName(del_name), remove_ec);
    }
    if (use_journal) {
        std::error_code remove_ec;
        fs::remove(journal_path, remove_ec);
    }
    // Issue #742: every committed blob feeds the save evidence record. Inert
    // while BLACKWALL_SAVE_EVIDENCE_OUT is unset.
    for (const auto& [blob_name, blob_bytes] : updateContext->pending_writes) {
        blackwall::save_evidence::SaveEvidenceNoteBlobWritten(
            provider->evidence_token, updateContext->container->name, blob_name,
            blob_bytes.empty() ? nullptr : blob_bytes.data(), blob_bytes.size());
    }
    return XGR_S_OK;
}

XGameResult XGameSaveSubmitUpdateAsync(
    XGameSaveUpdateHandle updateContext,
    XAsyncBlock* async) {
    if (!updateContext || !async) {
        return XGR_E_INVALIDARG;
    }
    updateContext->ref_count.fetch_add(1, std::memory_order_relaxed);
    const XGameResult hr = BeginAsyncOperation(async, [updateContext](XAsyncState* st) {
        const XGameResult submit_hr = XGameSaveSubmitUpdate(updateContext);
        XGameSaveCloseUpdate(updateContext);
        CompleteAsyncState(st, submit_hr, 0);
    });
    if (hr != XGR_S_OK) {
        XGameSaveCloseUpdate(updateContext);
    }
    return hr;
}

XGameResult XGameSaveSubmitUpdateResult(XAsyncBlock* async) {
    if (!async) {
        return XGR_E_INVALIDARG;
    }
    return XAsyncGetStatus(async, true);
}

XGameResult XGameSaveReadBlobData(
    XGameSaveContainerHandle container,
    const char** blobNames,
    uint32_t* countOfBlobs,
    size_t blobsSize,
    XGameSaveBlob* blobData) {
    if (!container || !blobNames || !countOfBlobs || !blobData) {
        return XGR_E_INVALIDARG;
    }
    auto* provider = container->provider;
    std::lock_guard<std::mutex> lock(provider->mutex);

    const uint32_t requested = *countOfBlobs;
    const size_t headers_bytes = sizeof(XGameSaveBlob) * requested;
    if (blobsSize < headers_bytes) {
        return XGR_E_GS_PROVIDED_BUFFER_TOO_SMALL;
    }

    uint8_t* base = reinterpret_cast<uint8_t*>(blobData);
    size_t cursor = headers_bytes;
    uint32_t read_count = 0;

    for (uint32_t i = 0; i < requested; ++i) {
        if (!IsValidSaveName(blobNames[i])) {
            return XGR_E_INVALIDARG;
        }
        const std::string name = blobNames[i];
        fs::path file_path = container->dir_path / SanitizeSaveName(name);
        std::ifstream ifs(file_path, std::ios::binary | std::ios::ate);
        if (!ifs) {
            return XGR_E_GS_BLOB_NOT_FOUND;
        }
        const std::streamsize fsize = ifs.tellg();
        if (fsize < 0) {
            return XGR_E_FAIL;
        }
        ifs.seekg(0, std::ios::beg);
        if (!ifs) {
            return XGR_E_FAIL;
        }

        const size_t name_len = name.size() + 1;
        const size_t data_len = static_cast<size_t>(fsize);
        if (cursor + name_len + data_len > blobsSize) {
            return XGR_E_GS_PROVIDED_BUFFER_TOO_SMALL;
        }

        char* name_dst = reinterpret_cast<char*>(base + cursor);
        std::memcpy(name_dst, name.c_str(), name_len);
        cursor += name_len;

        uint8_t* data_dst = base + cursor;
        if (data_len > 0) {
            ifs.read(reinterpret_cast<char*>(data_dst), fsize);
            if (!ifs) {
                return XGR_E_FAIL;
            }
        }
        cursor += data_len;

        blobData[i].info.name = name_dst;
        blobData[i].info.size = static_cast<uint32_t>(data_len);
        blobData[i].data = data_dst;
        ++read_count;
    }

    // Issue #742: every blob this call returned feeds the save evidence
    // record's read-back check. Inert while the switch is unset.
    for (uint32_t i = 0; i < read_count; ++i) {
        blackwall::save_evidence::SaveEvidenceNoteBlobRead(
            provider->evidence_token, container->name, blobNames[i], blobData[i].data,
            blobData[i].info.size);
    }

    *countOfBlobs = read_count;
    return XGR_S_OK;
}

XGameResult XGameSaveReadBlobDataAsync(
    XGameSaveContainerHandle container,
    const char** blobNames,
    uint32_t countOfBlobs,
    XAsyncBlock* async) {
    if (!container || !blobNames || !async) {
        return XGR_E_INVALIDARG;
    }
    std::vector<std::string> names;
    names.reserve(countOfBlobs);
    for (uint32_t i = 0; i < countOfBlobs; ++i) {
        if (!IsValidSaveName(blobNames[i])) {
            return XGR_E_INVALIDARG;
        }
        names.emplace_back(blobNames[i]);
    }

    container->ref_count.fetch_add(1, std::memory_order_relaxed);
    const XGameResult hr = BeginAsyncOperation(
        async, [container, names = std::move(names)](XAsyncState* st) {
        auto* provider = container->provider;
        std::unique_lock<std::mutex> lock(provider->mutex);

        // Compute packed payload size: [uint32_t count] + per-blob (name_len, data_len, name, data)
        // Also compute GDK caller buffer requirement for XGameSaveReadBlobDataResult.
        size_t required_gdk_size = sizeof(XGameSaveBlob) * names.size();
        std::vector<std::pair<std::string, std::vector<uint8_t>>> blobs;
        blobs.reserve(names.size());

        for (const auto& name : names) {
            fs::path file_path = container->dir_path / SanitizeSaveName(name);
            std::ifstream ifs(file_path, std::ios::binary | std::ios::ate);
            if (!ifs) {
                lock.unlock();
                XGameSaveCloseContainer(container);
                CompleteAsyncState(st, XGR_E_GS_BLOB_NOT_FOUND, 0);
                return;
            }
            const std::streamsize fsize = ifs.tellg();
            ifs.seekg(0, std::ios::beg);
            std::vector<uint8_t> bytes(static_cast<size_t>(fsize > 0 ? fsize : 0));
            if (!bytes.empty()) {
                ifs.read(reinterpret_cast<char*>(bytes.data()), fsize);
            }
            required_gdk_size += (name.size() + 1) + bytes.size();
            blobs.emplace_back(name, std::move(bytes));
        }

        // Issue #742: every blob read feeds the save evidence record's
        // read-back check. Inert while the switch is unset.
        for (const auto& [name, bytes] : blobs) {
            blackwall::save_evidence::SaveEvidenceNoteBlobRead(
                provider->evidence_token, container->name, name,
                bytes.empty() ? nullptr : bytes.data(), bytes.size());
        }

        // Serialize into st->result_payload for XGameSaveReadBlobDataResult.
        std::vector<uint8_t> packed;
        auto append = [&](const void* src, size_t n) {
            const auto* p = static_cast<const uint8_t*>(src);
            packed.insert(packed.end(), p, p + n);
        };
        uint32_t cnt = static_cast<uint32_t>(blobs.size());
        append(&cnt, sizeof(cnt));
        for (const auto& [name, bytes] : blobs) {
            uint32_t nlen = static_cast<uint32_t>(name.size() + 1);
            uint32_t dlen = static_cast<uint32_t>(bytes.size());
            append(&nlen, sizeof(nlen));
            append(&dlen, sizeof(dlen));
            append(name.c_str(), nlen);
            if (dlen > 0) {
                append(bytes.data(), dlen);
            }
        }
        st->result_payload = std::move(packed);
        lock.unlock();
        XGameSaveCloseContainer(container);
        CompleteAsyncState(st, XGR_S_OK, required_gdk_size);
    });
    if (hr != XGR_S_OK) {
        XGameSaveCloseContainer(container);
    }
    return hr;
}

XGameResult XGameSaveReadBlobDataResult(
    XAsyncBlock* async,
    size_t blobsSize,
    XGameSaveBlob* blobData,
    uint32_t* countOfBlobs) {
    if (!async || !blobData || !countOfBlobs) {
        return XGR_E_INVALIDARG;
    }
    XGameResult hr = XAsyncGetStatus(async, true);
    if (hr != XGR_S_OK) {
        return hr;
    }
    auto state = GetAsyncState(async);
    if (!state) {
        return XGR_E_INVALIDARG;
    }
    if (blobsSize < state->result_size) {
        return XGR_E_GS_PROVIDED_BUFFER_TOO_SMALL;
    }

    const auto& packed = state->result_payload;
    if (packed.size() < sizeof(uint32_t)) {
        return XGR_E_FAIL;
    }
    size_t p_off = 0;
    uint32_t cnt = 0;
    std::memcpy(&cnt, packed.data() + p_off, sizeof(cnt));
    p_off += sizeof(cnt);

    uint8_t* base = reinterpret_cast<uint8_t*>(blobData);
    size_t cursor = sizeof(XGameSaveBlob) * cnt;
    for (uint32_t i = 0; i < cnt; ++i) {
        uint32_t nlen = 0;
        uint32_t dlen = 0;
        std::memcpy(&nlen, packed.data() + p_off, sizeof(nlen));
        p_off += sizeof(nlen);
        std::memcpy(&dlen, packed.data() + p_off, sizeof(dlen));
        p_off += sizeof(dlen);

        char* name_dst = reinterpret_cast<char*>(base + cursor);
        std::memcpy(name_dst, packed.data() + p_off, nlen);
        p_off += nlen;
        cursor += nlen;

        uint8_t* data_dst = base + cursor;
        if (dlen > 0) {
            std::memcpy(data_dst, packed.data() + p_off, dlen);
            p_off += dlen;
            cursor += dlen;
        }

        blobData[i].info.name = name_dst;
        blobData[i].info.size = dlen;
        blobData[i].data = data_dst;
    }

    *countOfBlobs = cnt;
    xgr::ReleaseHleAsyncResult(async);
    return XGR_S_OK;
}

XGameResult XGameSaveEnumerateBlobInfo(
    XGameSaveContainerHandle container,
    void* context,
    XGameSaveBlobInfoCallback* callback) {
    if (!container || !callback) {
        return XGR_E_INVALIDARG;
    }
    auto* provider = container->provider;
    std::vector<std::pair<std::string, uint32_t>> entries;
    std::unique_lock<std::mutex> lock(provider->mutex);
    std::error_code ec;
    if (!fs::exists(container->dir_path, ec)) {
        return XGR_S_OK;
    }
    for (const auto& entry : fs::directory_iterator(container->dir_path, ec)) {
        if (!entry.is_regular_file(ec) ||
            blackwall::IsSaveMetadataName(entry.path().filename().string())) {
            continue;
        }
        entries.emplace_back(entry.path().filename().string(),
                             static_cast<uint32_t>(entry.file_size(ec)));
    }
    lock.unlock();
    for (const auto& [bname, size] : entries) {
        XGameSaveBlobInfo info{};
        info.name = bname.c_str();
        info.size = size;
        if (!callback(&info, context)) {
            break;
        }
    }
    return XGR_S_OK;
}

XGameResult XGameSaveEnumerateBlobInfoByName(
    XGameSaveContainerHandle container,
    const char* blobNamePrefix,
    void* context,
    XGameSaveBlobInfoCallback* callback) {
    if (!container || !callback) {
        return XGR_E_INVALIDARG;
    }
    const std::string prefix = blobNamePrefix ? blobNamePrefix : "";
    struct FilterCtx {
        const std::string* prefix;
        void* user_context;
        XGameSaveBlobInfoCallback* user_callback;
    } filter_ctx{&prefix, context, callback};
    return XGameSaveEnumerateBlobInfo(
        container,
        &filter_ctx,
        [](const XGameSaveBlobInfo* info, void* ctx) -> bool {
            auto* f = static_cast<FilterCtx*>(ctx);
            if (!f->prefix->empty()) {
                if (!info->name || std::strncmp(info->name, f->prefix->c_str(), f->prefix->size()) != 0) {
                    return true;
                }
            }
            return f->user_callback(info, f->user_context);
        });
}

// ===========================================================================
// XGameSaveFiles.h
// ===========================================================================
// The folder is the configuration's save directory itself: a title uses
// either containers or plain files, never both.
XGameResult XGameSaveFilesGetFolderWithUiAsync(
    XUserHandle requestingUser,
    const char* configurationId,
    XAsyncBlock* async) {
    if (!requestingUser || !configurationId || !*configurationId || !async) {
        return XGR_E_INVALIDARG;
    }
    std::string cfg = configurationId;
    const uint64_t xuid = SaveUserXuid(requestingUser);
    return BeginAsyncOperation(async, [xuid, cfg](XAsyncState* st) {
        std::string folder;
        try {
            const fs::path root = SaveRootForXuid(xuid, cfg);
            if (root.empty()) {
                CompleteAsyncState(st, XGR_E_FAIL, 0);
                return;
            }
            const fs::path dir = fs::absolute(root).make_preferred();
            fs::create_directories(dir);
            folder = dir.string();
        } catch (const std::exception&) {
            CompleteAsyncState(st, XGR_E_FAIL, 0);
            return;
        }
        st->result_payload.assign(folder.c_str(), folder.c_str() + folder.size() + 1);
        CompleteAsyncState(st, XGR_S_OK, st->result_payload.size());
    });
}

XGameResult XGameSaveFilesGetFolderWithUiResult(
    XAsyncBlock* async,
    size_t folderSize,
    char* folderResult) {
    if (!async || !folderResult) {
        return XGR_E_INVALIDARG;
    }
    // As on the console, an operation that has not finished is E_PENDING.
    XGameResult hr = XAsyncGetStatus(async, false);
    if (hr != XGR_S_OK) {
        return hr;
    }
    auto state = GetAsyncState(async);
    if (!state || state->result_payload.empty()) {
        return XGR_E_FAIL;
    }
    if (folderSize < state->result_payload.size()) {
        return XGR_E_GS_PROVIDED_BUFFER_TOO_SMALL;
    }
    std::memcpy(folderResult, state->result_payload.data(), state->result_payload.size());
    xgr::ReleaseHleAsyncResult(async);
    return XGR_S_OK;
}

XGameResult XGameSaveFilesGetRemainingQuota(
    XUserHandle userContext,
    const char* configurationId,
    int64_t* remainingQuota) {
    if (!remainingQuota) {
        return XGR_E_INVALIDARG;
    }
    *remainingQuota = 0;
    if (!userContext || !configurationId || !*configurationId) {
        return XGR_E_INVALIDARG;
    }
    const fs::path root = SaveRootForUser(userContext, configurationId);
    if (root.empty()) {
        return XGR_E_FAIL;
    }
    blackwall::VolumeSpace volume;
    const bool volume_known = blackwall::QueryVolumeSpace(root, &volume);
    blackwall::SaveSpaceFigures figures;
    if (!blackwall::ComputeSaveSpace(root, kSaveQuotaBytes,
                                     volume.available_free_bytes, volume_known,
                                     &figures)) {
        return XGR_E_FAIL;
    }
    *remainingQuota = static_cast<int64_t>(figures.remaining_bytes);
    return XGR_S_OK;
}

// ===========================================================================
// XPackage.h
// ===========================================================================
XGameResult XPackageGetUserLocale(size_t localeSize, char* locale) {
    if (!locale) {
        return XGR_E_POINTER;
    }
    std::string name;
    if (const char* forced = std::getenv("BLACKWALL_LOCALE"); forced && *forced) {
        name = forced;
    } else {
        name = MatchPackageLanguage(HostLocaleName(), PackageLanguages());
    }
    return CopyStringToBuffer(name, localeSize, locale, nullptr);
}

// ===========================================================================
// XMem.h
// ===========================================================================
void* XMemAllocDefault(size_t dwSize, uint64_t /*dwAttributes*/) {
    const size_t sz = dwSize == 0 ? 16 : dwSize;
    void* ptr = std::calloc(1, sz);
    return ptr;
}

void XMemFreeDefault(void* lpAddress, uint64_t /*dwAttributes*/) {
    std::free(lpAddress);
}

void* XMemAlloc(size_t dwSize, uint64_t dwAttributes) {
    XMemAllocFunction* hook = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mem_hooks_mutex);
        hook = g_mem_alloc_hook;
    }
    void* ptr = nullptr;
    if (hook) {
        ptr = hook(dwSize, dwAttributes);
    } else {
        ptr = XMemAllocDefault(dwSize, dwAttributes);
    }
    if (blackwall::AvTraceArmed()) {
        char detail[32] = {};
        std::snprintf(detail, sizeof(detail), "size=0x%zx", dwSize);
        blackwall::AvTraceRecord("XMemAlloc", detail, reinterpret_cast<uint64_t>(ptr));
    }
    return ptr;
}

void XMemFree(void* lpAddress, uint64_t dwAttributes) {
    XMemFreeFunction* hook = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mem_hooks_mutex);
        hook = g_mem_free_hook;
    }
    if (hook) {
        hook(lpAddress, dwAttributes);
        return;
    }
    XMemFreeDefault(lpAddress, dwAttributes);
}

XGameResult XMemSetAllocationHooks(
    XMemAllocFunction* allocFunc,
    XMemFreeFunction* freeFunc) {
    if ((allocFunc == nullptr) != (freeFunc == nullptr)) {
        return XGR_E_INVALIDARG;
    }
    std::lock_guard<std::mutex> lock(g_mem_hooks_mutex);
    g_mem_alloc_hook = allocFunc;
    g_mem_free_hook = freeFunc;
    return XGR_S_OK;
}

XGameResult XMemGetAllocationHooks(
    XMemAllocFunction** allocFunc,
    XMemFreeFunction** freeFunc) {
    if (!allocFunc || !freeFunc) {
        return XGR_E_POINTER;
    }
    std::lock_guard<std::mutex> lock(g_mem_hooks_mutex);
    *allocFunc = g_mem_alloc_hook ? g_mem_alloc_hook : &XMemAllocDefault;
    *freeFunc = g_mem_free_hook ? g_mem_free_hook : &XMemFreeDefault;
    return XGR_S_OK;
}

// Slices above this size are tracked without a host section. The title's GPU
// pool is one such pool: it is mapped into a plain reservation, so the section
// identity is never used, while a SEC_COMMIT section of that size charges every
// byte a second time and the host refuses the call with ERROR_NO_SYSTEM_RESOURCES.
// Pages tracked this way are materialized as plain zero pages when they are
// mapped. The same limit keeps XMemVirtualAlloc from taking the placeholder
// shape for a reservation that large: no section view will ever be mapped
// into it, so a plain reservation recorded in the registry below is enough.
constexpr uint64_t kXMemSectionBackedMaxBytes = 1ull * 1024ull * 1024ull * 1024ull;

// Console placeholder-style reservations. XMemVirtualAlloc with the console's
// 0x00040000 allocation bit reserves a region the title then splits into
// sub-regions with VirtualFree(addr, size, MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)
// and commits piece by piece afterwards. The host cannot commit inside a
// placeholder reservation, so the reservation is taken with plain MEM_RESERVE
// and the split is answered from this registry: the split itself is pure
// bookkeeping on the console too, because the pages only become usable once
// they are committed.
struct ConsoleReservation {
    void* base;
    size_t size;
};
std::mutex g_console_reservation_mutex;
std::vector<ConsoleReservation> g_console_reservations;

void RecordConsoleReservation(void* base, size_t size) {
    std::lock_guard<std::mutex> lock(g_console_reservation_mutex);
    g_console_reservations.push_back(ConsoleReservation{base, size});
}

extern "C" BLACKWALL_XGR_API BOOL __stdcall BlackwallConsoleReservationSplits(LPVOID address,
                                                                          SIZE_T size) {
    if (address == nullptr) {
        return FALSE;
    }
    std::lock_guard<std::mutex> lock(g_console_reservation_mutex);
    const uintptr_t lo = reinterpret_cast<uintptr_t>(address);
    const uintptr_t hi = lo + size;
    for (const ConsoleReservation& r : g_console_reservations) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(r.base);
        if (lo >= base && hi <= base + r.size) {
            return TRUE;
        }
    }
    return FALSE;
}

// True when [address, address+size) sits inside a console placeholder
// reservation this shim took as a plain host reservation. A commit the title
// asks for inside such a range has to land as a plain commit on the host
// reservation, because the split was bookkeeping only.
bool InConsoleReservation(const void* address, size_t size) {
    if (address == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_console_reservation_mutex);
    const uintptr_t lo = reinterpret_cast<uintptr_t>(address);
    const uintptr_t hi = lo + size;
    for (const ConsoleReservation& r : g_console_reservations) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(r.base);
        if (lo >= base && hi <= base + r.size) {
            return true;
        }
    }
    return false;
}

namespace {

// Issue #310: the routing-gap diagnostic. A title registers a per-thread
// allocator window and expects committed-resource backing to come through it;
// the d3d12_xs shim answers CreateCommittedResourceX / CreateCommittedResource
// / CreatePlacedResource from PC memory and returns S_OK, so the window's
// backend commits nothing and the title traps on its own invariant (its
// int3 assertion class). The full bridge needs a host-to-guest call primitive
// this runner does not have yet, so this is the diagnostic half: one line per
// released window that served zero committed bytes while its owning thread
// created device resources in between.
struct AllocatorWindow {
    void* base;                        // reservation base, the descriptor
    size_t size;                       // reservation bytes
    unsigned long owner_thread;        // thread that registered the window
    uint64_t created_at_register;      // owner's device-resource count then
    uint64_t commits_requested;        // commit requests the window received
    uint64_t served_bytes;             // committed bytes actually served
    bool saw_device_resource;          // owner created a resource in between
};

std::mutex g_allocator_window_mutex;
std::vector<AllocatorWindow> g_allocator_windows;
// The count the inert paths read before taking the mutex, so a process that
// never registers a window pays one relaxed load and nothing else.
std::atomic<size_t> g_allocator_window_live{0};

void RegisterAllocatorWindow(void* base, size_t size) {
    std::lock_guard<std::mutex> lock(g_allocator_window_mutex);
    g_allocator_windows.push_back(AllocatorWindow{
        base, size, GetCurrentThreadId(), g_thread_device_resource_creations,
        0, 0, false});
    g_allocator_window_live.fetch_add(1, std::memory_order_relaxed);
}

// The caller holds the mutex. The window a commit or a map request lands in
// owns the whole reservation range the request addresses.
AllocatorWindow* FindAllocatorWindowLocked(void* address) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(address);
    for (AllocatorWindow& w : g_allocator_windows) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(w.base);
        if (addr >= base && addr < base + w.size) {
            return &w;
        }
    }
    return nullptr;
}

// One commit request the title made inside an active window, served or not.
void NoteAllocatorWindowCommitRequest(void* address) {
    if (g_allocator_window_live.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_allocator_window_mutex);
    if (AllocatorWindow* w = FindAllocatorWindowLocked(address)) {
        w->commits_requested += 1;
    }
}

// Committed bytes the shim actually served into an active window, through the
// in-reservation commit path or the placeholder replacement path.
void NoteAllocatorWindowServed(void* address, size_t bytes) {
    if (g_allocator_window_live.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_allocator_window_mutex);
    if (AllocatorWindow* w = FindAllocatorWindowLocked(address)) {
        w->served_bytes += bytes;
    }
}

// A whole-reservation release ends the window. Exactly one diagnostic line,
// only when the window served zero committed bytes while its owning thread
// created device resources in between; every other release is silent and
// erased like any other.
void ReleaseAllocatorWindow(void* base) {
    if (base == nullptr ||
        g_allocator_window_live.load(std::memory_order_relaxed) == 0) {
        return;
    }
    AllocatorWindow w{};
    {
        std::lock_guard<std::mutex> lock(g_allocator_window_mutex);
        for (size_t i = 0; i < g_allocator_windows.size(); ++i) {
            if (g_allocator_windows[i].base == base) {
                w = g_allocator_windows[i];
                g_allocator_windows.erase(g_allocator_windows.begin() +
                                          static_cast<std::ptrdiff_t>(i));
                g_allocator_window_live.fetch_sub(1, std::memory_order_relaxed);
                break;
            }
        }
    }
    if (w.base == nullptr || w.served_bytes != 0 || !w.saw_device_resource) {
        return;
    }
    char line[192] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][xmem] allocator-window zero-progress: tid=%lu "
                  "base=%p bytes=0x%llX requested=%llu served=%llu\n",
                  w.owner_thread, w.base,
                  static_cast<unsigned long long>(w.size),
                  static_cast<unsigned long long>(w.commits_requested),
                  static_cast<unsigned long long>(w.served_bytes));
    std::fputs(line, stderr);
    std::fflush(stderr);
}

}  // namespace

// The d3d12_xs shim reports each committed or placed resource it served from
// PC memory here, so a window that received commits for none of them reads
// apart from one the title never used for resources. The increment is the
// per-thread state above; the window walk is inert when no window is live.
extern "C" BLACKWALL_XGR_API void BlackwallThreadDeviceResourceCreated(void) {
    g_thread_device_resource_creations += 1;
    if (g_allocator_window_live.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_allocator_window_mutex);
    const uint64_t created = g_thread_device_resource_creations;
    const unsigned long tid = GetCurrentThreadId();
    for (AllocatorWindow& w : g_allocator_windows) {
        if (w.owner_thread == tid && created > w.created_at_register) {
            w.saw_device_resource = true;
        }
    }
}

// The loader's shaped VirtualFree calls this for the whole-reservation release
// a title asks for directly, the release the export below never sees.
extern "C" BLACKWALL_XGR_API void __stdcall BlackwallAllocatorWindowRelease(
    LPVOID address) {
    ReleaseAllocatorWindow(address);
}

namespace {

// Issue #843: a failed guest XMemVirtualAlloc is counted once and keeps the
// host error it reported. The failure line prints on stderr and is never
// written to a relative file.
std::atomic<uint64_t> g_xmem_virtual_alloc_failures{0};
std::atomic<uint32_t> g_xmem_virtual_alloc_last_error{0};

#if defined(_WIN32)
void RecordXMemVirtualAllocFailure(uint32_t host_error) {
    g_xmem_virtual_alloc_failures.fetch_add(1, std::memory_order_relaxed);
    g_xmem_virtual_alloc_last_error.store(host_error, std::memory_order_relaxed);
}
#endif

}  // namespace

void* XMemVirtualAlloc(
    void* lpAddress,
    size_t dwSize,
    uint32_t flAllocationType,
    uint64_t /*dwXMemFlags*/,
    uint32_t flProtect) {
#if defined(_WIN32)
    // On the console MEM_LARGE_PAGES selects 2 MB pages, 0x20400000 selects
    // 64 KB pages, and MEM_GRAPHICS (0x10000000) marks GPU-visible memory.
    // Strip console-only bits before forwarding to Win32 VirtualAlloc.
    constexpr DWORD kPageSizeBits = 0x20400000u;
    constexpr DWORD kMemGraphicsBit = 0x10000000u;
    constexpr DWORD kMemReservePlaceholder = 0x00040000u;
    // A title passes console-only protect bits (0x2000 shader-visible, 0x20000
    // graphics) that the host rejects with ERROR_NOT_SUPPORTED. Keep only the
    // bits Win32 VirtualAlloc understands.
    constexpr DWORD kHostProtectMask = 0xFFu | PAGE_NOCACHE | PAGE_WRITECOMBINE | PAGE_GUARD;
    const bool console_2m_pages = (flAllocationType & 0x20000000u) != 0;
    // Issue #1074: the opt-in large-page support is read once per process. With
    // the switch off it reports armed false and no token probe or large-page
    // allocation is attempted.
    const blackwall::hle::LargePageSupport& large_page_support =
        blackwall::hle::HostLargePageSupport();
    // A placeholder reservation the title will split later: taken as a plain
    // reservation and recorded, see the registry above.
    const bool console_placeholder_split =
        (flAllocationType & kMemReservePlaceholder) != 0 &&
        (flAllocationType & kPageSizeBits) != kPageSizeBits && lpAddress == nullptr;
    const bool is_64k_reserve =
        ((flAllocationType & kPageSizeBits) == kPageSizeBits) && ((flAllocationType & MEM_COMMIT) == 0);
    // The protect the host can take, computed once here: the placeholder and
    // in-reservation commit paths below need it before the general path does.
    DWORD protect = flProtect ? static_cast<DWORD>(flProtect) : PAGE_READWRITE;
    protect &= kHostProtectMask;
    if ((protect & 0xFFu) == 0) protect |= PAGE_READWRITE;
    if (protect == PAGE_GUARD) protect = PAGE_READWRITE | PAGE_GUARD;
    if (is_64k_reserve) {
        using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, PVOID, ULONG);
        static const auto va2 = []() -> VirtualAlloc2Fn {
            HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
            return kb ? reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kb, "VirtualAlloc2")) : nullptr;
        }();
        const size_t size64k = (dwSize + 0xFFFFu) & ~static_cast<size_t>(0xFFFFu);
        // A commit the title asks for inside a reservation the runner kept as
        // a plain host reservation: the split was bookkeeping only, so the
        // piece becomes usable with a plain commit at the requested address.
        // A fresh commit makes the VEH emulator's cached permissions stale,
        // so the cache is invalidated like HleVirtualAlloc does for the same
        // reason.
        if (lpAddress != nullptr && InConsoleReservation(lpAddress, size64k)) {
            // Issue #310: the in-reservation commit path is one of the two
            // surfaces a window's backing is expected through. Count the
            // request before the host call and the bytes once they are real.
            NoteAllocatorWindowCommitRequest(lpAddress);
            void* p = VirtualAlloc(lpAddress, size64k, MEM_COMMIT, protect);
            if (p) {
                blackwall::console_insn::InvalidatePermissionCache();
                NoteAllocatorWindowServed(lpAddress, size64k);
                return p;
            }
            // fall through: the general path reports the error with its trace
        } else if (lpAddress == nullptr) {
            // A placeholder first: the placeholder keeps physical aliasing
            // (two views the title maps into the pool show the same bytes)
            // and the section identity, because XMemMapPhysicalPages frees
            // each run with MEM_PRESERVE_PLACEHOLDER and replaces it with a
            // section view. A plain MEM_RESERVE is the fallback on hosts
            // without VirtualAlloc2; the split registry answers for both
            // shapes (see RecordConsoleReservation), and a commit inside a
            // plain reservation lands as a plain host commit.
            // A reservation above kXMemSectionBackedMaxBytes never gets a
            // host section to map a view from, so the placeholder shape buys
            // nothing there and the host refuses a plain commit into it with
            // ERROR_INVALID_ADDRESS. Take those straight as a plain
            // reservation and record the range, so the later commits and the
            // split bookkeeping agree on the same registry entry.
            if (va2 && size64k <= kXMemSectionBackedMaxBytes) {
                void* p = va2(GetCurrentProcess(), lpAddress, size64k,
                              MEM_RESERVE | kMemReservePlaceholder, PAGE_NOACCESS, nullptr, 0);
                if (p) {
                    // Issue #310: this reservation is the per-thread allocator
                    // window the diagnostic tracks. Issue #697: the reservation
                    // changed the region a query reports, so the permission
                    // epoch moves with it.
                    blackwall::console_insn::InvalidatePermissionCache();
                    RegisterAllocatorWindow(p, size64k);
                    return p;
                }
            }
            void* p = VirtualAlloc(nullptr, size64k, MEM_RESERVE, PAGE_NOACCESS);
            if (p) {
                blackwall::console_insn::InvalidatePermissionCache();
                RecordConsoleReservation(p, size64k);
                RegisterAllocatorWindow(p, size64k);
                return p;
            }
        }
    }
    size_t page = 0x1000;
    if ((flAllocationType & kPageSizeBits) == kPageSizeBits) {
        page = 0x10000;
    } else if (console_2m_pages) {
        page = 0x200000;
    }
    // Issue #1074: an aligned 2 MB request takes the host's own large-page
    // minimum as its alignment when large pages are available, which is the
    // 2 MiB minimum on Windows today and may be larger on another host.
    if (console_2m_pages && large_page_support.available &&
        large_page_support.large_page_minimum > page &&
        large_page_support.large_page_minimum <=
            static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        page = static_cast<size_t>(large_page_support.large_page_minimum);
    }
    DWORD flAlloc = static_cast<DWORD>(flAllocationType) & ~(kPageSizeBits | kMemGraphicsBit);
    if (console_placeholder_split) {
        // MEM_RESERVE_PLACEHOLDER cannot combine with MEM_RESERVE on the host,
        // and the placeholder shape is unusable for the commits that follow.
        flAlloc &= ~kMemReservePlaceholder;
    }
    if (flAlloc == 0) flAlloc = MEM_RESERVE | MEM_COMMIT;
    if (!lpAddress && (flAlloc & MEM_COMMIT)) flAlloc |= MEM_RESERVE;
    const size_t size = (dwSize + page - 1) & ~(page - 1);
    if (TraceEnabled()) {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][xmem] VirtualAlloc addr=%p size=0x%llX type=0x%08X "
                      "hostType=0x%08X protect=0x%08X\n",
                      lpAddress, static_cast<unsigned long long>(dwSize), flAllocationType,
                      flAlloc, protect);
        std::fputs(line, stderr);
        std::fflush(stderr);
    }
    if (lpAddress || page <= 0x10000) {
        void* result = nullptr;
        uint32_t host_error = 0;
        if (console_2m_pages) {
            const blackwall::hle::ConsoleLargePageAllocation allocated =
                blackwall::hle::AllocateHostConsoleLargePage(
                    lpAddress, size, flAlloc, protect, true, large_page_support);
            result = allocated.address;
            host_error = allocated.fallback_error != 0 ? allocated.fallback_error
                                                       : allocated.first_error;
        } else {
            result = VirtualAlloc(lpAddress, size, flAlloc, protect);
            if (result == nullptr) host_error = static_cast<uint32_t>(GetLastError());
        }
        if (result != nullptr && console_placeholder_split) {
            RecordConsoleReservation(result, size);
        }
        if (result != nullptr) {
            // Issue #697: a fresh commit or a protection change reshapes the
            // region a query reports, so the permission epoch moves with it.
            blackwall::console_insn::InvalidatePermissionCache();
        }
        if (!result) {
            const DWORD err = static_cast<DWORD>(host_error != 0 ? host_error : GetLastError());
            char line[256];
            _snprintf_s(line, sizeof(line), _TRUNCATE,
                        "XMemVirtualAlloc FAIL addr=%p size=0x%llx type=0x%08x hostType=0x%08x "
                        "consoleProtect=0x%08x hostProtect=0x%08x err=%lu\n",
                        lpAddress, static_cast<unsigned long long>(size), flAllocationType,
                        flAlloc, flProtect, protect, err);
            std::fputs(line, stderr);
            std::fflush(stderr);
            RecordXMemVirtualAllocFailure(static_cast<uint32_t>(err));
        }
        return result;
    }
    // No address and more than the host's 64 KB granularity: find a free
    // range, then claim its aligned part. Another thread can take it in
    // between, hence the retries.
    DWORD last_err = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        void* probe = VirtualAlloc(nullptr, size + page, MEM_RESERVE, PAGE_NOACCESS);
        if (!probe) {
            last_err = GetLastError();
            break;
        }
        VirtualFree(probe, 0, MEM_RELEASE);
        const uintptr_t aligned = (reinterpret_cast<uintptr_t>(probe) + page - 1) & ~(page - 1);
        if (console_2m_pages) {
            const blackwall::hle::ConsoleLargePageAllocation allocated =
                blackwall::hle::AllocateHostConsoleLargePage(
                    reinterpret_cast<void*>(aligned), size, flAlloc, protect, true,
                    large_page_support);
            if (allocated.address != nullptr) {
                blackwall::console_insn::InvalidatePermissionCache();
                return allocated.address;
            }
            last_err = static_cast<DWORD>(
                allocated.fallback_error != 0
                    ? allocated.fallback_error
                    : (allocated.first_error != 0 ? allocated.first_error : GetLastError()));
            continue;
        }
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(aligned), size, flAlloc, protect)) {
            blackwall::console_insn::InvalidatePermissionCache();
            return p;
        }
        last_err = GetLastError();
    }
    {
        char line[256];
        _snprintf_s(line, sizeof(line), _TRUNCATE,
                    "XMemVirtualAlloc FAIL(aligned) size=0x%llx type=0x%08x hostType=0x%08x "
                    "consoleProtect=0x%08x hostProtect=0x%08x err=%lu\n",
                    static_cast<unsigned long long>(size), flAllocationType, flAlloc, flProtect,
                    protect, last_err);
        std::fputs(line, stderr);
        std::fflush(stderr);
        RecordXMemVirtualAllocFailure(static_cast<uint32_t>(last_err));
    }
    return nullptr;
#else
    (void)lpAddress;
    (void)flAllocationType;
    (void)flProtect;
    return std::calloc(1, dwSize == 0 ? 4096 : dwSize);
#endif
}

// Issue #843: the shim statistics path for guest allocation failures. The
// failure count and the last host error are read from here; the failure is
// reported on stderr and never written to a file.
extern "C" BLACKWALL_XGR_API XGameResult BlackwallXMemVirtualAllocStats(
    XMEM_VIRTUAL_ALLOC_STATS* pOutStats) {
    if (!pOutStats) {
        return XGR_E_POINTER;
    }
    pOutStats->Failures =
        g_xmem_virtual_alloc_failures.load(std::memory_order_relaxed);
    pOutStats->LastHostError =
        g_xmem_virtual_alloc_last_error.load(std::memory_order_relaxed);
    pOutStats->Reserved = 0;
    return XGR_S_OK;
}

bool XMemVirtualFree(void* address, size_t size, uint32_t freeType) {
    if (!address) {
        return false;
    }
#if defined(_WIN32)
    DWORD flFree = freeType ? static_cast<DWORD>(freeType) : MEM_RELEASE;
    // Issue #310: a whole-reservation MEM_RELEASE ends the window that base
    // registered, diagnostic or not.
    if (flFree & MEM_RELEASE) {
        ReleaseAllocatorWindow(address);
    }
    const bool freed = VirtualFree(address, flFree == MEM_RELEASE ? 0 : size, flFree) != 0;
    if (freed) {
        // Issue #697: the unmap or decommit reshaped the range a query reports.
        blackwall::console_insn::InvalidatePermissionCache();
    }
    return freed;
#else
    (void)size;
    (void)freeType;
    std::free(address);
    return true;
#endif
}

namespace {

// Issue #847: the section options the guest XMem allocator reads from the
// environment switches (BLACKWALL_XMEM_VEH_WATCH, BLACKWALL_XMEM_FILEBACKED
// and BLACKWALL_XMEM_SECTION_DIR). The unified manager builds its own options
// once, while every guest allocation and its range descriptor read the
// switches in effect for that allocation (issue #942), so a run that flips a
// switch observes the change on its next guest allocation.
void LoadGuestXMemSectionOptions(blackwall::XMemSectionOptions& out) {
    out = blackwall::XMemSectionOptionsFromEnvironment();
}

blackwall::UnifiedMemoryManager& GetUnifiedMem() {
    static blackwall::UnifiedMemoryManager mgr = []() {
        blackwall::XMemSectionOptions options;
        LoadGuestXMemSectionOptions(options);
        return blackwall::UnifiedMemoryManager(options);
    }();
    return mgr;
}

blackwall::XMemGuestAllocationRouter& GuestXMemRouter() {
    return blackwall::SharedXMemRuntime().GuestAllocations();
}

std::mutex g_xmem_map_mutex;
std::unordered_map<void*, uint64_t> g_xmem_ptr_to_gpu_va;

blackwall::MemoryPageSize ParseXMemPageSize(uint64_t page_bytes) {
    switch (page_bytes) {
        case 4096ull: return blackwall::MemoryPageSize::Page4KB;
        case 65536ull: return blackwall::MemoryPageSize::Page64KB;
        case 2ull * 1024ull * 1024ull: return blackwall::MemoryPageSize::Page2MB;
        case 4ull * 1024ull * 1024ull: return blackwall::MemoryPageSize::Page4MB;
        default: return blackwall::MemoryPageSize::Page64KB;
    }
}

}  // namespace

// Issue #942: the guest section statistics path. The counters are the shim's
// report of the watch protections and the file-backed backing it applied on
// the routed guest allocation path, beside the live state of the dirty watch.
extern "C" BLACKWALL_XGR_API XGameResult BlackwallXMemGuestSectionStats(
    XMEM_GUEST_SECTION_STATS* pOutStats) {
    if (!pOutStats) {
        return XGR_E_POINTER;
    }
    std::memset(pOutStats, 0, sizeof(*pOutStats));
    const blackwall::XMemGuestAllocationRouter::Stats stats =
        GuestXMemRouter().GetStats();
    const blackwall::XMemDirtyPageWatch& watch =
        blackwall::XMemDirtyPageWatch::Instance();
    pOutStats->FileBackedSections = stats.file_backed_sections;
    pOutStats->FileBackedFallbacks = stats.file_backed_fallbacks;
    pOutStats->ProtectedRanges = stats.protected_ranges;
    pOutStats->WatchedBytes = stats.watched_bytes;
    pOutStats->ProtectionFailures = stats.protection_failures;
    pOutStats->RegisteredRanges = watch.RegisteredRangeCount();
    pOutStats->WatchedPages = watch.WatchedPageCount();
    pOutStats->HandledFaults = watch.HandledFaultCount();
    return XGR_S_OK;
}

extern "C" BLACKWALL_XGR_API XGameResult BlackwallXMemGuestTakeDirty(
    uint64_t token,
    uint32_t* outIndices,
    uint32_t capacity,
    uint32_t* outCount) {
    if (!outCount || (capacity != 0 && !outIndices)) {
        return XGR_E_INVALIDARG;
    }
    *outCount = 0;
    std::vector<uint32_t> indices;
    const blackwall::Status taken =
        blackwall::XMemDirtyPageWatch::Instance().TakeDirty(token, indices);
    if (!taken.ok()) {
        return XGR_E_FAIL;
    }
    const uint32_t count =
        static_cast<uint32_t>(std::min<size_t>(indices.size(), capacity));
    for (uint32_t i = 0; i < count; ++i) {
        outIndices[i] = indices[i];
    }
    *outCount = count;
    return XGR_S_OK;
}

XGameResult XMemAllocatePhysical(
    size_t dwSize,
    uint64_t ullPageSize,
    uint32_t bGpuVisible,
    uint64_t* pOutPhysId) {
    if (!pOutPhysId || dwSize == 0) {
        return XGR_E_INVALIDARG;
    }
    *pOutPhysId = 0;
    const auto page = ParseXMemPageSize(ullPageSize);
    uint64_t phys_id = 0;
    const auto st = GetUnifiedMem().AllocatePhysical(dwSize, page, bGpuVisible != 0, phys_id);
    if (!st.ok()) {
        blackwall::AvTraceRecord("XMemAllocatePhysical", "failed", 0);
        return XGR_E_FAIL;
    }
    *pOutPhysId = phys_id;
    blackwall::AvTraceRecord("XMemAllocatePhysical", "phys-id", phys_id);
    return XGR_S_OK;
}

XGameResult XMemFreePhysical(uint64_t ullPhysId) {
    if (ullPhysId == 0) {
        return XGR_E_INVALIDARG;
    }
    const auto st = GetUnifiedMem().FreePhysical(ullPhysId);
    return st.ok() ? XGR_S_OK : XGR_E_INVALIDARG;
}

XGameResult XMemMapVirtual(
    uint64_t ullPhysId,
    size_t ullPhysOffset,
    size_t dwSize,
    uint32_t bWriteCombined,
    void** ppOutVirtual) {
    if (!ppOutVirtual || ullPhysId == 0 || dwSize == 0) {
        return XGR_E_INVALIDARG;
    }
    *ppOutVirtual = nullptr;
    blackwall::UnifiedMemoryBlock block{};
    const auto st = GetUnifiedMem().MapVirtual(
        ullPhysId, ullPhysOffset, dwSize, bWriteCombined != 0, block);
    if (!st.ok() || !block.host_ptr) {
        return XGR_E_INVALIDARG;
    }
    {
        std::lock_guard<std::mutex> lock(g_xmem_map_mutex);
        g_xmem_ptr_to_gpu_va[block.host_ptr] = block.gpu_va;
    }
    *ppOutVirtual = block.host_ptr;
    if (blackwall::AvTraceArmed()) {
        char detail[48] = {};
        std::snprintf(detail, sizeof(detail), "phys=0x%llx gpu-va=0x%llx",
                      static_cast<unsigned long long>(ullPhysId),
                      static_cast<unsigned long long>(block.gpu_va));
        blackwall::AvTraceRecord("XMemMapVirtual", detail,
                                 reinterpret_cast<uint64_t>(block.host_ptr));
    }
    return XGR_S_OK;
}

XGameResult XMemUnmapVirtual(void* lpAddress) {
    if (!lpAddress) {
        return XGR_E_INVALIDARG;
    }
    uint64_t gpu_va = 0;
    {
        std::lock_guard<std::mutex> lock(g_xmem_map_mutex);
        auto it = g_xmem_ptr_to_gpu_va.find(lpAddress);
        if (it == g_xmem_ptr_to_gpu_va.end()) {
            return XGR_E_INVALIDARG;
        }
        gpu_va = it->second;
        g_xmem_ptr_to_gpu_va.erase(it);
    }
    const auto st = GetUnifiedMem().UnmapVirtual(gpu_va);
    return st.ok() ? XGR_S_OK : XGR_E_FAIL;
}

XGameResult XMemGetPhysicalMemoryStats(XMEM_PHYSICAL_MEMORY_STATS* pOutStats) {
    if (!pOutStats) {
        return XGR_E_POINTER;
    }
    const auto& mgr = GetUnifiedMem();
    pOutStats->TotalPhysicalBytes = mgr.TotalPhysicalBytes();
    pOutStats->ActivePhysicalCount = mgr.ActivePhysicalCount();
    pOutStats->TotalVirtualMappedBytes = mgr.TotalAllocatedBytes();
    pOutStats->ActiveVirtualMappingCount = mgr.ActiveAllocationCount();
    return XGR_S_OK;
}

XGameResult XMemGetTitleMemoryInfo(XMEM_TITLE_MEMORY_INFO* pOutInfo) {
    if (!pOutInfo) {
        return XGR_E_POINTER;
    }
    constexpr uint64_t kScarlettTitlePoolBytes = 13824ull * 1024ull * 1024ull;  // 13.5 GiB
    const auto& mgr = GetUnifiedMem();
    const uint64_t phys = mgr.TotalPhysicalBytes();
    const uint64_t virt = mgr.TotalAllocatedBytes();
    pOutInfo->TotalTitleMemoryBytes = kScarlettTitlePoolBytes;
    pOutInfo->AllocatedPhysicalBytes = phys;
    pOutInfo->AllocatedVirtualBytes = virt;
    pOutInfo->AvailableMemoryBytes = (kScarlettTitlePoolBytes > phys) ? (kScarlettTitlePoolBytes - phys) : 0ull;
    return XGR_S_OK;
}

namespace {

constexpr size_t kXMemPageSize = 64u * 1024u;        // 64 KiB physical page
constexpr size_t kXMemFramesPerPage = kXMemPageSize / 4096u;  // 16 (4 KiB frames)
constexpr size_t kXMem2MiB = 2u * 1024u * 1024u;
constexpr uint64_t kXMemGpuOptimalBytes = 10ull * 1024ull * 1024ull * 1024ull;  // 10 GiB
constexpr uint64_t kXMemStandardBytes = 3584ull * 1024ull * 1024ull;            // 3.5 GiB

struct XMemSection {
#if defined(_WIN32)
    HANDLE handle = nullptr;
    std::string file_path;  // set when the section came from the file-backed directory
#endif
    size_t num_pages = 0;
    // Issue #942: the routed guest allocation's watch state. The token is the
    // guest frame base of the allocation (the same base its range descriptor
    // carries), the base and size are the registered allocation range, and
    // watch_armed is true only when the routed descriptor carried the watch.
    uint64_t watch_token = 0;
    uint64_t watch_base = 0;
    uint64_t watch_size = 0;
    bool watch_armed = false;
    std::vector<uint8_t> fallback_storage;
    ~XMemSection() {
#if defined(_WIN32)
        if (handle || !file_path.empty()) {
            blackwall::detail::XMemSectionBacking backing;
            backing.section = static_cast<void*>(handle);
            backing.path = std::move(file_path);
            blackwall::detail::CloseSectionBacking(backing);
            handle = nullptr;
            file_path.clear();
        }
#endif
    }
};

struct XMemPageSlice {
    std::shared_ptr<XMemSection> section;
    size_t index = 0;
};

struct XMemMappedView {
    size_t pages = 0;
    bool placeholder_view = false;  // backed by MapViewOfFile3, keeps a placeholder
    bool plain_commit = false;      // committed private pages, decommit on unmap
    // Issue #942: the view's mapped range is registered with the dirty watch
    // and its frames are protected while watch_registered holds. The sections
    // keep their backing (and file) alive for as long as the view names them.
    bool watch_registered = false;
    std::vector<std::shared_ptr<XMemSection>> sections;
};

struct XMemPageTable {
    std::mutex mutex;
    size_t next_frame = kXMemFramesPerPage;  // multiples of 16, starting at 16
    std::unordered_map<size_t, XMemPageSlice> pages;
    std::unordered_map<uintptr_t, XMemMappedView> mapped_views;
};

XMemPageTable& GetXMemPageTable() {
    static XMemPageTable table;
    return table;
}

// Issue #942: drops a mapped view's watch registration and read-only
// protection. The pages go back to writable before the view is unmapped or
// its section is freed; a watch that cannot be dropped still leaves the
// mapping path working, because nothing here throws.
void ReleaseMappedViewWatchLocked(uintptr_t base, XMemMappedView& view) {
    if (!view.watch_registered) {
        return;
    }
    const size_t view_bytes = view.pages * kXMemPageSize;
    blackwall::XMemDirtyPageWatch& watch = blackwall::XMemDirtyPageWatch::Instance();
    watch.Unwatch(reinterpret_cast<void*>(base), view_bytes);
    watch.UnregisterRange(static_cast<uint64_t>(base), static_cast<uint64_t>(view_bytes));
    view.watch_registered = false;
}

std::atomic<size_t> g_xmem_transferred_bytes{0};

#if defined(_WIN32)
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, PVOID, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, PVOID, ULONG);

struct XMemWin32Ext {
    MapViewOfFile3Fn map_view3 = nullptr;
    UnmapViewOfFile2Fn unmap_view2 = nullptr;
    VirtualAlloc2Fn virtual_alloc2 = nullptr;
    XMemWin32Ext() {
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        if (kb) {
            map_view3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kb, "MapViewOfFile3"));
            unmap_view2 = reinterpret_cast<UnmapViewOfFile2Fn>(GetProcAddress(kb, "UnmapViewOfFile2"));
            virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kb, "VirtualAlloc2"));
        }
    }
};

const XMemWin32Ext& GetXMemWin32Ext() {
    static XMemWin32Ext ext;
    return ext;
}
#endif

}  // namespace

int32_t XMemAllocatePhysicalPages(
    uint64_t dwXMemFlags,
    size_t* pNumberOfPages,
    size_t* pPageArray) {
    if (!pNumberOfPages || !pPageArray) {
        if (TraceEnabled()) {
            char line[160] = {};
            std::snprintf(line, sizeof(line),
                          "[Blackwall][xmem] AllocatePhysicalPages NULLARGS count=%p arr=%p\n",
                          static_cast<void*>(pNumberOfPages), static_cast<void*>(pPageArray));
            std::fputs(line, stderr);
            std::fflush(stderr);
        }
        return 0;
    }
    const size_t n = *pNumberOfPages;
    if (TraceEnabled()) {
        char line[160] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][xmem] AllocatePhysicalPages ENTER flags=0x%llX n=%zu\n",
                      static_cast<unsigned long long>(dwXMemFlags), n);
        std::fputs(line, stderr);
        std::fflush(stderr);
    }
    if (n == 0) {
        return 1;
    }
    auto section = std::make_shared<XMemSection>();
    section->num_pages = n;
    // F30: the pages this call hands out are recorded in the process-wide XMem
    // registry, which is the one place the memory layer and `d3d12_xs` both read.
    // The record is keyed by the first frame the call reports, so the free below
    // can name it without keeping a second table.
    const uint64_t total_bytes = static_cast<uint64_t>(n) * kXMemPageSize;
    // Issue #942: the guest physical-page section uses the unified manager's
    // section options (the file-backed directory when the switch armed). A
    // refused file-backed section falls back to the pagefile and counts the
    // fallback; with the switch off this is the pagefile-backed call it was.
    blackwall::XMemSectionOptions guest_options;
    LoadGuestXMemSectionOptions(guest_options);
#if defined(_WIN32)
    if (total_bytes <= kXMemSectionBackedMaxBytes) {
        blackwall::detail::XMemSectionBacking backing;
        blackwall::Status made = blackwall::detail::CreateSectionBacking(
            static_cast<size_t>(total_bytes), guest_options, backing);
        bool file_backed_fell_back = false;
        if (!made.ok() && guest_options.file_backed_sections) {
            blackwall::XMemSectionOptions pagefile_options;
            made = blackwall::detail::CreateSectionBacking(
                static_cast<size_t>(total_bytes), pagefile_options, backing);
            if (made.ok()) {
                file_backed_fell_back = true;
                if (TraceEnabled()) {
                    char line[224] = {};
                    std::snprintf(line, sizeof(line),
                                  "[Blackwall][xmem] AllocatePhysicalPages file-backed refused, "
                                  "pagefile fallback bytes=0x%llX\n",
                                  static_cast<unsigned long long>(total_bytes));
                    std::fputs(line, stderr);
                    std::fflush(stderr);
                }
            }
        }
        if (!made.ok()) {
            if (TraceEnabled()) {
                char line[192] = {};
                std::snprintf(line, sizeof(line),
                              "[Blackwall][xmem] AllocatePhysicalPages FAIL bytes=0x%llX err=%lu\n",
                              static_cast<unsigned long long>(total_bytes), GetLastError());
                std::fputs(line, stderr);
                std::fflush(stderr);
            }
            return 0;
        }
        section->handle = static_cast<HANDLE>(backing.section);
        section->file_path = std::move(backing.path);
        if (guest_options.file_backed_sections) {
            GuestXMemRouter().RecordFileBackedSection(file_backed_fell_back);
        }
    } else if (TraceEnabled()) {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][xmem] AllocatePhysicalPages host-less n=%zu bytes=0x%llX\n",
                      n, static_cast<unsigned long long>(total_bytes));
        std::fputs(line, stderr);
        std::fflush(stderr);
    }
#else
    section->fallback_storage.resize(static_cast<size_t>(total_bytes), 0);
#endif

    auto& tbl = GetXMemPageTable();
    size_t first_frame = 0;
    {
        std::lock_guard<std::mutex> lock(tbl.mutex);
        first_frame = tbl.next_frame;
        tbl.next_frame += n * kXMemFramesPerPage;
        for (size_t i = 0; i < n; ++i) {
            tbl.pages[first_frame + i * kXMemFramesPerPage] = XMemPageSlice{section, i};
        }
    }
    for (size_t i = 0; i < n; ++i) {
        pPageArray[i] = first_frame + i * kXMemFramesPerPage;
    }
    blackwall::SharedXMemPageRegistry().Register(
        static_cast<uint64_t>(pPageArray[0]), static_cast<uint64_t>(n) * kXMemPageSize,
        blackwall::kXMemPageRegistryKindHostPages, /*gpu_visible=*/true);
    // Issue #942: the allocation's guest frame base is both its watch token
    // and the base of the range the router registers with the dirty watch.
    section->watch_token =
        static_cast<uint64_t>(first_frame) * (kXMemPageSize / kXMemFramesPerPage);
    section->watch_base = section->watch_token;
    section->watch_size = total_bytes;
    // The plan the adapter gets is the plan these pages are served under; asking
    // for the shared runtime initializes it once, from DXGI, for both DLLs.
    blackwall::XMemRuntime& xmem_runtime = blackwall::SharedXMemRuntime();
    // Issue #638 and #847: when the mapping engine is enabled (or the existing
    // open-heap switch is), route this guest allocation's range descriptor
    // through the per-range policy, so rungs 1 and 2 are decided and counted as
    // well as the heap rung. The shim page table still serves the allocation;
    // only when the policy takes rung 3 and the existing-heaps probe accepts
    // the range is it recorded on an opened heap. The heap rung stays behind
    // BLACKWALL_XMEM_OPEN_HEAP: with it off the router records the rung and
    // falls through to the shim page table, counted. With neither switch armed
    // none of this runs and the path is unchanged.
    const bool xmem_engine_on = blackwall::XMemSwitchIsOn(std::getenv("BLACKWALL_XMEM_MAPPING"));
    const bool open_heap_on =
        blackwall::XMemOpenHeapSwitchIsOn(std::getenv("BLACKWALL_XMEM_OPEN_HEAP"));
    if (xmem_engine_on || open_heap_on) {
        blackwall::XMemGuestAllocationRouter& router = xmem_runtime.GuestAllocations();
        router.SetEnabled(true);
        if (open_heap_on && !router.HasHeapOpener()) {
            // Issue #767: the first rung 3 decision builds the live probe from
            // the registered process device; the support answer is cached per
            // device and a refusal leaves the shim path unchanged.
            router.SetHeapOpener(blackwall::MakeXMemLiveHeapOpener());
        }
        blackwall::XMemRangeDescriptor range = blackwall::MakeXMemGuestAllocationDescriptor(
            static_cast<uint64_t>(first_frame) * (kXMemPageSize / kXMemFramesPerPage), total_bytes,
            blackwall::XMemRangeClass::R2CpuAndGpu, guest_options);
#if defined(_WIN32)
        range.committed = section->handle != nullptr;
#else
        range.committed = !section->fallback_storage.empty();
#endif
        // The armed state of the dirty-page watch and file-backed switches is
        // logged once process-wide, and only when at least one is armed.
        static std::once_flag guest_options_logged;
        std::call_once(guest_options_logged, [&range]() {
            if (!range.dirty_page_watch && !range.file_backed_sections) {
                return;
            }
            char line[192] = {};
            std::snprintf(line, sizeof(line),
                          "[Blackwall][xmem] guest-allocation options watch=%s backing=%s\n",
                          range.dirty_page_watch ? "on" : "off",
                          range.file_backed_sections ? "file-backed" : "pagefile-backed");
            std::fputs(line, stderr);
            std::fflush(stderr);
        });
        const blackwall::XMemGuestAllocationRoute route = router.Route(range);
        // Issue #942: only a routed allocation whose descriptor carried the
        // watch arms protection for the section views mapped from it.
        section->watch_armed = route.observed && range.dirty_page_watch;
        if (TraceEnabled()) {
            char line[384] = {};
            std::snprintf(line, sizeof(line),
                          "[Blackwall][xmem] guest-route base=0x%llX bytes=0x%llX rung=%s "
                          "action=%s probe=%s placement=0x%llX+0x%llX heap=%s watch=%s "
                          "backing=%s\n",
                          static_cast<unsigned long long>(range.base),
                          static_cast<unsigned long long>(range.size),
                          blackwall::XMemRungName(route.served.rung),
                          blackwall::XMemGuestRouteActionName(route.action),
                          blackwall::XMemProbeOutcomeName(route.probe_outcome),
                          static_cast<unsigned long long>(route.placement.base),
                          static_cast<unsigned long long>(route.placement.size),
                          route.placement.heap ? "yes" : "no",
                          range.dirty_page_watch ? "on" : "off",
                          range.file_backed_sections ? "file-backed" : "pagefile-backed");
            std::fputs(line, stderr);
            std::fflush(stderr);
        }
    }
    if (TraceEnabled()) {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][xmem] AllocatePhysicalPages DONE n=%zu bytes=0x%llX first=%zu\n",
                      n, static_cast<unsigned long long>(total_bytes), first_frame);
        std::fputs(line, stderr);
        std::fflush(stderr);
    }
    return 1;
}

int32_t XMemFreePhysicalPages(size_t numberOfPages, const size_t* pPageArray) {
    if (TraceEnabled()) {
        char line[160] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][xmem] FreePhysicalPages ENTER n=%zu p=%p\n",
                      numberOfPages, static_cast<const void*>(pPageArray));
        std::fputs(line, stderr);
        std::fflush(stderr);
    }
    if (!pPageArray) {
        return 0;
    }
    if (numberOfPages != 0) {
        blackwall::SharedXMemPageRegistry().Unregister(static_cast<uint64_t>(pPageArray[0]));
    }
    std::vector<XMemPageSlice> removed;
    removed.reserve(numberOfPages);
    auto& tbl = GetXMemPageTable();
    {
        std::lock_guard<std::mutex> lock(tbl.mutex);
        for (size_t i = 0; i < numberOfPages; ++i) {
            auto it = tbl.pages.find(pPageArray[i]);
            if (it != tbl.pages.end()) {
                removed.push_back(std::move(it->second));
                tbl.pages.erase(it);
            }
        }
        // Issue #942: a freed routed allocation unregisters its watch range
        // and any mapped view that still names its section loses its watch
        // protection and view registration. Nothing here throws.
        std::vector<std::shared_ptr<XMemSection>> freed_sections;
        for (const XMemPageSlice& slice : removed) {
            if (!slice.section) {
                continue;
            }
            bool seen = false;
            for (const auto& existing : freed_sections) {
                if (existing.get() == slice.section.get()) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                freed_sections.push_back(slice.section);
            }
        }
        blackwall::XMemDirtyPageWatch& watch = blackwall::XMemDirtyPageWatch::Instance();
        for (const auto& section : freed_sections) {
            bool still_live = false;
            for (const auto& entry : tbl.pages) {
                if (entry.second.section.get() == section.get()) {
                    still_live = true;
                    break;
                }
            }
            if (!still_live && section->watch_armed && section->watch_size != 0) {
                watch.UnregisterRange(section->watch_base, section->watch_size);
                section->watch_armed = false;
            }
        }
        for (auto& entry : tbl.mapped_views) {
            bool touches = false;
            for (const auto& view_section : entry.second.sections) {
                for (const auto& freed : freed_sections) {
                    if (view_section.get() == freed.get()) {
                        touches = true;
                        break;
                    }
                }
                if (touches) {
                    break;
                }
            }
            if (touches) {
                ReleaseMappedViewWatchLocked(entry.first, entry.second);
            }
        }
    }
    return 1;
}

void* XMemMapPhysicalPages(
    void* lpAddress,
    size_t numberOfPages,
    const size_t* pPageArray) {
    // Always reported: the memory-layout stage maps its
    // whole GPU pool through this export, so the entry line proves which
    // implementation the title's map calls reached.
    std::fprintf(stderr,
                 "[Blackwall][xmem-dll] XMemMapPhysicalPages ENTER a=%p n=%zu p=%p\n",
                 lpAddress, numberOfPages, reinterpret_cast<const void*>(pPageArray));
    std::fflush(stderr);
    if (!lpAddress) {
        return nullptr;
    }
    auto& tbl = GetXMemPageTable();
    const uintptr_t base = reinterpret_cast<uintptr_t>(lpAddress);

    if (!pPageArray) {
        // Unmap requested range
        bool unmapped = false;
        {
            std::lock_guard<std::mutex> lock(tbl.mutex);
            auto it = tbl.mapped_views.find(base);
            if (it != tbl.mapped_views.end()) {
                ReleaseMappedViewWatchLocked(base, it->second);
#if defined(_WIN32)
                if (it->second.placeholder_view && GetXMemWin32Ext().unmap_view2) {
                    constexpr ULONG kMemPreservePlaceholder = 0x00000002u;
                    GetXMemWin32Ext().unmap_view2(GetCurrentProcess(), lpAddress,
                                                  kMemPreservePlaceholder);
                } else if (it->second.plain_commit) {
                    // The range was committed piece by piece by this module (a
                    // console page-pool reservation); return the commit charge to
                    // the host now that the title has unmapped the pages.
                    VirtualFree(lpAddress, it->second.pages * kXMemPageSize, MEM_DECOMMIT);
                }
#endif
                tbl.mapped_views.erase(it);
                unmapped = true;
            }
        }
        // Issue #697: the unmap put the range back to reserved (or decommitted)
        // inside the host, so the permission epoch moves with it.
        if (unmapped) {
            blackwall::console_insn::InvalidatePermissionCache();
        }
        return lpAddress;
    }

    if (numberOfPages == 0) {
        return lpAddress;
    }

    std::vector<XMemPageSlice> slices;
    slices.reserve(numberOfPages);
    {
        std::lock_guard<std::mutex> lock(tbl.mutex);
        for (size_t i = 0; i < numberOfPages; ++i) {
            auto it = tbl.pages.find(pPageArray[i]);
            if (it == tbl.pages.end()) {
                if (TraceEnabled()) {
                    char line[160] = {};
                    std::snprintf(line, sizeof(line),
                                  "[Blackwall][xmem] MapPhysicalPages: unknown page frame "
                                  "addr=%p pages=%zu i=%zu frame=%zu\n",
                                  lpAddress, numberOfPages, i, pPageArray[i]);
                    std::fputs(line, stderr);
                    std::fflush(stderr);
                }
                return nullptr;
            }
            slices.push_back(it->second);
        }
    }

    // Issue #310: a map into an active window is a commit request its backend
    // should have served; the placeholder replacement and the plain-commit
    // fallback below are how the shim actually serves it.
    NoteAllocatorWindowCommitRequest(lpAddress);

    bool mapped_placeholder = false;
    bool committed_plain = false;
#if defined(_WIN32)
    // If the target address is a Windows placeholder, replace it with MapViewOfFile3.
    const auto& ext = GetXMemWin32Ext();
    if (ext.map_view3 || ext.virtual_alloc2) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(lpAddress, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_RESERVE) {
            constexpr ULONG kMemReplacePlaceholder = 0x00004000u;
            constexpr DWORD kMemPreservePlaceholder = 0x00000002u;
            size_t i = 0;
            bool all_ok = true;
            while (i < numberOfPages) {
                const auto& first = slices[i];
                size_t run = 1;
                while (i + run < numberOfPages &&
                       slices[i + run].section == first.section &&
                       slices[i + run].index == first.index + run) {
                    ++run;
                }
                void* target = reinterpret_cast<void*>(base + i * kXMemPageSize);
                const SIZE_T run_bytes = run * kXMemPageSize;
                if (!first.section->handle) {
                    // Tracked without a host section (the pool is larger than
                    // kXMemSectionBackedMaxBytes). The reservation holding it is
                    // a plain MEM_RESERVE (see XMemVirtualAlloc), so leave the
                    // range to the plain commit below; a replaced placeholder
                    // would only be available for a whole-placeholder range.
                    all_ok = false;
                    break;
                }
                const BOOL split = VirtualFree(target, run_bytes,
                                               MEM_RELEASE | kMemPreservePlaceholder);
                void* view = ext.map_view3(
                    first.section->handle,
                    GetCurrentProcess(),
                    target,
                    static_cast<ULONG64>(first.index * kXMemPageSize),
                    run_bytes,
                    kMemReplacePlaceholder,
                    PAGE_READWRITE,
                    nullptr,
                    0);
                if (view != target) {
                    // Issue #697: a split that succeeded reshaped the
                    // placeholder even though the replacement failed, so the
                    // permission epoch moves before this run gives up.
                    if (split != 0) {
                        blackwall::console_insn::InvalidatePermissionCache();
                    }
                    all_ok = false;
                    break;
                }
                // Issue #697: this run's placeholder was released and replaced
                // by a real view. Bump as soon as the host change lands, so a
                // failure on a later run cannot skip the bump (mapped_placeholder
                // ends false on that path and can no longer gate it).
                blackwall::console_insn::InvalidatePermissionCache();
                i += run;
            }
            mapped_placeholder = all_ok;
        }
    }
    // A console reservation the runner kept as a plain reservation (the
    // placeholder splits are bookkeeping only, see GuestVirtualFree) has no
    // placeholder to replace. The map used to answer success all the same and
    // leave the range with no backing at all, which is what left the title's
    // GPU pool unreadable. Commit the range instead, so the bytes the title
    // maps are real memory: the pages' section identity is not kept, and the
    // d3d12 side answers for that with its own buffer shadow.
    if (!mapped_placeholder) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(lpAddress, &mbi, sizeof(mbi)) != 0) {
            const uintptr_t range_end = base + numberOfPages * kXMemPageSize;
            uintptr_t cursor = base;
            bool all_ok = true;
            while (cursor < range_end) {
                MEMORY_BASIC_INFORMATION walk{};
                if (!VirtualQuery(reinterpret_cast<void*>(cursor), &walk, sizeof(walk))) {
                    all_ok = false;
                    break;
                }
                const uintptr_t block_end =
                    reinterpret_cast<uintptr_t>(walk.BaseAddress) + walk.RegionSize;
                const uintptr_t stop = block_end < range_end ? block_end : range_end;
                if (walk.State == MEM_RESERVE) {
                    const SIZE_T commit_bytes = static_cast<SIZE_T>(stop - cursor);
                    if (VirtualAlloc(reinterpret_cast<void*>(cursor), commit_bytes,
                                     MEM_COMMIT, PAGE_READWRITE) == nullptr) {
                        const DWORD commit_err = GetLastError();
                        // A placeholder reservation this module never split
                        // (the pool was reserved before the plain shape, or
                        // the placeholder view above failed) refuses a plain
                        // commit with ERROR_INVALID_ADDRESS. When the failing
                        // region is exactly the run being mapped and the page
                        // is tracked without a host section, release the
                        // placeholder whole and retake the range as one
                        // MEM_RESERVE|MEM_COMMIT block, so the map still lands
                        // on real pages. Anything else falls through to the
                        // trace, because releasing a region of unknown shape
                        // would risk the placeholders the pool still needs.
                        const size_t page_at =
                            static_cast<size_t>((cursor - base) / kXMemPageSize);
                        const bool hostless = page_at < slices.size() &&
                                              slices[page_at].section &&
                                              !slices[page_at].section->handle;
                        if (commit_err == ERROR_INVALID_ADDRESS && hostless &&
                            walk.AllocationBase == reinterpret_cast<void*>(cursor) &&
                            walk.RegionSize == commit_bytes) {
                            if (VirtualFree(walk.AllocationBase, 0, MEM_RELEASE) != 0) {
                                // Issue #697: the release reshaped the range
                                // even when the replacement below is refused,
                                // so the epoch moves with the host release.
                                blackwall::console_insn::InvalidatePermissionCache();
                                void* replaced = VirtualAlloc(
                                    reinterpret_cast<void*>(cursor), commit_bytes,
                                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                                if (replaced != nullptr) {
                                    blackwall::console_insn::InvalidatePermissionCache();
                                    committed_plain = true;
                                    cursor = stop;
                                    continue;
                                }
                            }
                        }
                        if (TraceEnabled()) {
                            char line[224] = {};
                            std::snprintf(line, sizeof(line),
                                          "[Blackwall][xmem] MapPhysicalPages: commit refused addr=%p "
                                          "bytes=0x%zX state=0x%zX type=0x%zX protect=0x%zX "
                                          "allocbase=%p err=%lu\n",
                                          reinterpret_cast<void*>(cursor),
                                          static_cast<size_t>(commit_bytes),
                                          static_cast<size_t>(walk.State),
                                          static_cast<size_t>(walk.Type),
                                          static_cast<size_t>(walk.Protect), walk.AllocationBase,
                                          commit_err);
                            std::fputs(line, stderr);
                            std::fflush(stderr);
                        }
                        all_ok = false;
                        break;
                    }
                    // Issue #697: the block just became committed. Bump here
                    // rather than after the loop, so a later block's failure
                    // and early return cannot leave the cache holding the
                    // pre-commit region.
                    blackwall::console_insn::InvalidatePermissionCache();
                    committed_plain = true;
                } else if (walk.State != MEM_COMMIT) {
                    all_ok = false;
                    break;
                }
                cursor = stop;
            }
            if (!all_ok) {
                char line[192] = {};
                std::snprintf(line, sizeof(line),
                              "[Blackwall][xmem] MapPhysicalPages: commit failed addr=%p "
                              "pages=%zu err=%lu\n",
                              lpAddress, numberOfPages, GetLastError());
                std::fputs(line, stderr);
                std::fflush(stderr);
                return nullptr;
            }
            // The pages just committed are new to the VEH emulator, so its
            // cached permissions are stale. Each successful commit above
            // already moved the permission epoch (Issue #697).
            if (committed_plain && TraceEnabled()) {
                char line[160] = {};
                std::snprintf(line, sizeof(line),
                              "[Blackwall][xmem] MapPhysicalPages: committed plain reservation "
                              "addr=%p pages=%zu\n",
                              lpAddress, numberOfPages);
                std::fputs(line, stderr);
                std::fflush(stderr);
            }
        }
    }
#endif

    // Issue #697: each successful placeholder replacement above moved the
    // permission epoch as soon as the host change landed.

    if (TraceEnabled()) {
        MEMORY_BASIC_INFORMATION probe{};
        const bool q = VirtualQuery(lpAddress, &probe, sizeof(probe)) != 0;
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][xmem-dll] XMemMapPhysicalPages DONE a=%p n=%zu "
                      "placeholder=%d committed=%d state=0x%zX q=%d\n",
                      lpAddress, numberOfPages, mapped_placeholder ? 1 : 0,
                      committed_plain ? 1 : 0,
                      q ? static_cast<size_t>(probe.State) : 0, q ? 1 : 0);
        std::fputs(line, stderr);
        std::fflush(stderr);
    }

    {
        XMemMappedView view{};
        view.pages = numberOfPages;
        view.placeholder_view = mapped_placeholder;
        view.plain_commit = committed_plain;
        bool any_watch_armed = false;
        for (const XMemPageSlice& slice : slices) {
            if (!slice.section) {
                continue;
            }
            bool seen = false;
            for (const auto& existing : view.sections) {
                if (existing.get() == slice.section.get()) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                view.sections.push_back(slice.section);
            }
            any_watch_armed = any_watch_armed || slice.section->watch_armed;
        }
        // Issue #942: after the section view exists, register its mapped range
        // with the dirty watch and protect each 64 KiB frame page by page.
        // A refused protection leaves the view writable and is counted; the
        // mapping itself still succeeds.
        if (any_watch_armed && (mapped_placeholder || committed_plain)) {
            blackwall::XMemDirtyPageWatch& watch = blackwall::XMemDirtyPageWatch::Instance();
            const size_t view_bytes = numberOfPages * kXMemPageSize;
            if (watch.RegisterRange(static_cast<uint64_t>(base),
                                    static_cast<uint64_t>(view_bytes)).ok()) {
                view.watch_registered = true;
            }
            blackwall::XMemGuestAllocationRouter& router = GuestXMemRouter();
            for (size_t i = 0; i < numberOfPages; ++i) {
                const XMemPageSlice& slice = slices[i];
                if (!slice.section || !slice.section->watch_armed) {
                    continue;
                }
                const blackwall::Status watched = watch.Watch(
                    reinterpret_cast<void*>(base + i * kXMemPageSize), kXMemPageSize,
                    slice.section->watch_token, static_cast<uint32_t>(slice.index));
                if (watched.ok()) {
                    router.RecordProtectedRange(kXMemPageSize);
                } else {
                    router.RecordProtectionFailure();
                }
            }
        }
        std::lock_guard<std::mutex> lock(tbl.mutex);
        tbl.mapped_views[base] = std::move(view);
    }
    // Issue #310: the map succeeded, so the window received committed bytes.
    NoteAllocatorWindowServed(lpAddress, numberOfPages * kXMemPageSize);
    return lpAddress;
}

int32_t XMemMapPhysicalPagesScatter(
    void* const* lpAddresses,
    size_t numberOfPages,
    const size_t* pPageArray) {
    if (!lpAddresses || !pPageArray) {
        return 0;
    }
    for (size_t i = 0; i < numberOfPages; ++i) {
        if (!lpAddresses[i]) {
            return 0;
        }
        if (pPageArray[i] == 0) {
            XMemMapPhysicalPages(lpAddresses[i], 1, nullptr);
        } else {
            if (!XMemMapPhysicalPages(lpAddresses[i], 1, &pPageArray[i])) {
                return 0;
            }
        }
    }
    return 1;
}

int32_t XMemVirtualQuery(
    void* hProcess,
    const void* lpAddress,
    XMEM_MEMORY_BASIC_INFORMATION* lpBuffer) {
    if (!lpBuffer) {
        return 0;
    }
    std::memset(lpBuffer, 0, sizeof(*lpBuffer));
#if defined(_WIN32)
    HANDLE proc = hProcess ? static_cast<HANDLE>(hProcess) : GetCurrentProcess();
    // Issue #697: the guest memory query runs in front of the process region
    // cache, with the address space handle as the cache ctx so one cache never
    // answers one address space with another's region. The cache drops every
    // slot when the permission epoch moves, so a map, unmap or protection
    // change invalidates it before the next answer.
    blackwall::VirtualRegionInfo region;
    if (!blackwall::QueryGuestAddressSpace(proc, reinterpret_cast<uintptr_t>(lpAddress),
                                           &region)
             .ok()) {
        return 0;
    }
    static_assert(sizeof(MEMORY_BASIC_INFORMATION) == 48, "x64 MEMORY_BASIC_INFORMATION is 48 bytes");
    lpBuffer->BaseAddress = reinterpret_cast<void*>(region.base_address);
    lpBuffer->AllocationBase = reinterpret_cast<void*>(region.allocation_base);
    lpBuffer->AllocationProtect = region.allocation_protect;
    // The PartitionId comes from the host MBI the cached region was read from;
    // Reserved0 is the host struct's padding, zero on a client host.
    lpBuffer->PartitionId = region.partition_id;
    lpBuffer->Reserved0 = 0;
    lpBuffer->RegionSize = static_cast<size_t>(region.region_size);
    lpBuffer->State = region.state;
    lpBuffer->Protect = region.protect;
    lpBuffer->Type = region.type;
    constexpr uint64_t kXMemFlagsGraphics = 3ull;
    lpBuffer->XMemFlags = (region.state == MEM_COMMIT) ? kXMemFlagsGraphics : 0ull;
    lpBuffer->TagCode = 0;
    return 1;
#else
    (void)hProcess;
    lpBuffer->BaseAddress = const_cast<void*>(lpAddress);
    lpBuffer->AllocationBase = const_cast<void*>(lpAddress);
    lpBuffer->RegionSize = kXMemPageSize;
    lpBuffer->State = 0x1000u;  // MEM_COMMIT
    lpBuffer->Protect = 0x04u;  // PAGE_READWRITE
    lpBuffer->XMemFlags = 3ull;
    return 1;
#endif
}

int32_t XMemGetWorkingSetStatistics(
    uint32_t /*dwWhich*/,
    XMEM_WORKING_SET_STATISTICS* lpStats) {
    if (!lpStats) {
        return 0;
    }
    std::memset(lpStats, 0, sizeof(*lpStats));
    const size_t transferred = g_xmem_transferred_bytes.load(std::memory_order_relaxed);
    const size_t total_limit = static_cast<size_t>(kXMemGpuOptimalBytes + kXMemStandardBytes);
    lpStats->TitleLimit = (total_limit > transferred) ? (total_limit - transferred) : 0u;
    lpStats->GpuOptimalLimit = static_cast<size_t>(kXMemGpuOptimalBytes);
    auto& tbl = GetXMemPageTable();
    {
        std::lock_guard<std::mutex> lock(tbl.mutex);
        lpStats->PhysicalPages = static_cast<uint32_t>(tbl.pages.size());
        lpStats->TitleUsed = tbl.pages.size() * kXMemPageSize +
                             static_cast<size_t>(GetUnifiedMem().TotalPhysicalBytes());
    }
    // F30: the shared registry is where the GPU-side heap ranges live, so they
    // are part of what the title holds rather than a number only the other DLL
    // knows about.
    const blackwall::XMemPageRegistrySnapshot registry =
        blackwall::SharedXMemPageRegistry().Snapshot();
    lpStats->TitleUsed += static_cast<size_t>(registry.gpu_bytes);
    return 1;
}

int32_t XMemTransferMemory(uint32_t dwKind, size_t dwSize) {
    constexpr uint32_t kTitleToSystem = 0u;
    if (dwSize == 0) {
        return 1;
    }
    if (dwKind != kTitleToSystem) {
        return 0;
    }
    const size_t aligned = ((dwSize + kXMem2MiB - 1u) / kXMem2MiB) * kXMem2MiB;
    size_t cur = g_xmem_transferred_bytes.load(std::memory_order_relaxed);
    while (true) {
        if (cur + aligned > static_cast<size_t>(kXMemStandardBytes)) {
            return 0;
        }
        if (g_xmem_transferred_bytes.compare_exchange_weak(cur, cur + aligned, std::memory_order_relaxed)) {
            return 1;
        }
    }
}

int32_t XMemIsToolsMemAvailable(void) {
    return 0;  // Retail console has no tools memory
}

int32_t XMemUnmapPhysicalPages(void* lpVirtualAddress, size_t numberOfPages) {
    (void)numberOfPages;
    if (!lpVirtualAddress) {
        return 0;
    }
#if defined(_WIN32)
    {
        auto& tbl = GetXMemPageTable();
        std::lock_guard<std::mutex> lock(tbl.mutex);
        const uintptr_t base = reinterpret_cast<uintptr_t>(lpVirtualAddress);
        auto it = tbl.mapped_views.find(base);
        if (it != tbl.mapped_views.end()) {
            ReleaseMappedViewWatchLocked(base, it->second);
            tbl.mapped_views.erase(it);
        }
    }
    const bool freed = VirtualFree(lpVirtualAddress, 0, MEM_RELEASE) != 0;
    if (freed) {
        // Issue #697: the released range no longer answers as committed.
        blackwall::console_insn::InvalidatePermissionCache();
    }
    return freed ? 1 : 0;
#else
    return 0;
#endif
}

size_t XMemGetPageSize(uint64_t dwXMemFlags) {
    constexpr uint64_t kXMem64KPages = 0x20000000ULL;
    constexpr uint64_t kXMem4MPages  = 0x40000000ULL;
    if ((dwXMemFlags & kXMem4MPages) != 0) {
        return 4u * 1024u * 1024u;
    }
    if ((dwXMemFlags & kXMem64KPages) != 0) {
        return 64u * 1024u;
    }
    return 4096u;
}

uint32_t XThreadGetCurrentThreadId(void) {
#if defined(_WIN32)
    return static_cast<uint32_t>(GetCurrentThreadId());
#else
    return static_cast<uint32_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
}

// ===========================================================================
// XThread.h & XGame.h
// ===========================================================================
bool XThreadIsTimeSensitive() {
    return g_thread_time_sensitive;
}

XGameResult XThreadSetTimeSensitive(bool isTimeSensitive) {
    g_thread_time_sensitive = isTimeSensitive;
    return XGR_S_OK;
}

void XThreadAssertNotTimeSensitive() {
    // Non-fatal in HLE; real console triggers a debug break if time-sensitive.
}

XGameResult XGameGetXboxTitleId(uint32_t* titleId) {
    if (!titleId) {
        return XGR_E_POINTER;
    }
    if (const char* env_tid = std::getenv("BLACKWALL_TITLE_ID"); env_tid && *env_tid) {
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(env_tid, &end, 16);
        if (end && end != env_tid) {
            *titleId = static_cast<uint32_t>(parsed);
            return XGR_S_OK;
        }
    }
    *titleId = 0x5CA00001u;
    return XGR_S_OK;
}

void XErrorReport(XGameResult hr, const char* msg) {
    std::fprintf(stderr, "[Blackwall][xgameruntime] XErrorReport(hr=0x%08X, msg=%s)\n",
                 static_cast<unsigned>(hr), msg ? msg : "<null>");
    std::fflush(stderr);
}

XGameResult InitializeApiImpl(uint32_t build, uint32_t revision) {
    std::fprintf(stderr, "[Blackwall][xgameruntime] InitializeApiImpl(build=%u, rev=%u)\n",
                 build, revision);
    std::fflush(stderr);
    return XGameRuntimeInitialize();
}

XGameResult InitializeApiImplEx(uint32_t build, uint32_t revision, uint64_t flags) {
    std::fprintf(stderr, "[Blackwall][xgameruntime] InitializeApiImplEx(build=%u, rev=%u, flags=0x%llX)\n",
                 build, revision, static_cast<unsigned long long>(flags));
    std::fflush(stderr);
    return XGameRuntimeInitialize();
}

XGameResult InitializeApiImplEx2(uint32_t build, uint32_t revision, uint64_t flags, const void* /*options*/) {
    std::fprintf(stderr, "[Blackwall][xgameruntime] InitializeApiImplEx2(build=%u, rev=%u, flags=0x%llX)\n",
                 build, revision, static_cast<unsigned long long>(flags));
    std::fflush(stderr);
    return XGameRuntimeInitialize();
}

static std::atomic<uint64_t> g_app_lifecycle_tokens{0xA9900001ull};

uint32_t RegisterAppStateChangeNotification(
    AppStateChangeRoutine* routine, void* /*context*/, uintptr_t* registration) {
    if (!routine || !registration) {
        return 87u;  // ERROR_INVALID_PARAMETER
    }
    *registration = static_cast<uintptr_t>(g_app_lifecycle_tokens.fetch_add(1));
    return 0u;  // ERROR_SUCCESS
}

void UnregisterAppStateChangeNotification(uintptr_t /*registration*/) {}

uint32_t RegisterAppConstrainedChangeNotification(
    AppStateChangeRoutine* routine, void* /*context*/, uintptr_t* registration) {
    if (!routine || !registration) {
        return 87u;  // ERROR_INVALID_PARAMETER
    }
    *registration = static_cast<uintptr_t>(g_app_lifecycle_tokens.fetch_add(1));
    return 0u;  // ERROR_SUCCESS
}

void UnregisterAppConstrainedChangeNotification(uintptr_t /*registration*/) {}

void UninitializeApiImpl() {
    std::fprintf(stderr, "[Blackwall][xgameruntime] UninitializeApiImpl()\n");
    std::fflush(stderr);
    XGameRuntimeUninitialize();
}

static void FormatGuid(const void* guid_ptr, char* out, size_t out_size) {
    if (!guid_ptr) {
        std::snprintf(out, out_size, "<null>");
        return;
    }
    const auto* b = reinterpret_cast<const uint8_t*>(guid_ptr);
    const uint32_t d1 = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
                        (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    const uint16_t d2 = static_cast<uint16_t>(b[4]) | (static_cast<uint16_t>(b[5]) << 8);
    const uint16_t d3 = static_cast<uint16_t>(b[6]) | (static_cast<uint16_t>(b[7]) << 8);
    std::snprintf(out, out_size, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                  d1, d2, d3, b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

}  // extern "C"

namespace {

struct XgrGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

static_assert(sizeof(XgrGuid) == 16, "GUID must be 16 bytes");

bool GuidEquals(const void* a_ptr, const XgrGuid& b) {
    if (!a_ptr) {
        return false;
    }
    return std::memcmp(a_ptr, &b, sizeof(XgrGuid)) == 0;
}

// Standard COM IUnknown IID: {00000000-0000-0000-C000-000000000046}
constexpr XgrGuid kIidIUnknown = {
    0x00000000u, 0x0000u, 0x0000u, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

// ApiImpl GUID {073B7DCB-1FCF-4030-94BE-E3C9EB623428}.
// Microsoft's interface name for this table is not asserted. The slot map below
// comes from the system xgameruntime.dll of the target package: its table has 32
// entries, and each of slots 3-30 is a thunk that drops `this` and tail-calls a
// flat function. A slot is given a public-header name only where the forwarded
// argument list matches that declaration and its position follows the order of
// XAsync.h, XAsyncProvider.h, XTaskQueue.h and XThread.h; the title's own call
// sites confirm slots 6, 12, 16, 17 and 29.
//    3 XAsyncGetStatus            4 XAsyncGetResultSize         5 XAsyncCancel
//    6 XAsyncRun                  7 XAsyncBegin                 8 (unidentified)
//    9 XAsyncSchedule            10 XAsyncComplete             11 XAsyncGetResult
//   12 XTaskQueueCreate          13 XTaskQueueCreateComposite  14 XTaskQueueGetPort
//   15 XTaskQueueDuplicateHandle 16 XTaskQueueDispatch         17 XTaskQueueCloseHandle
//   18 XTaskQueueSubmitCallback  19 XTaskQueueSubmitDelayedCallback
//   20 XTaskQueueRegisterWaiter  21 XTaskQueueUnregisterWaiter 22 XTaskQueueTerminate
//   23 XTaskQueueRegisterMonitor 24 XTaskQueueUnregisterMonitor
//   25 XTaskQueueGetCurrentProcessTaskQueue  26 XTaskQueueSetCurrentProcessTaskQueue
//   27 XThreadSetTimeSensitive   28 XThreadIsTimeSensitive     29 XThreadAssertNotTimeSensitive
//   30 (unidentified, no arguments)          31 (not a guest-callable method)
// Unidentified slots log the call and return E_NOTIMPL.
constexpr XgrGuid kGuidApiImpl073B7DCB = {
    0x073B7DCBu, 0x1FCFu, 0x4030u, {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}};

struct XgrApiImpl073B7DCBVtable {
    void* slots[32];
};

struct XgrApiImpl073B7DCB {
    const XgrApiImpl073B7DCBVtable* vtbl;
    std::atomic<uint32_t> ref_count{1};
};

XGameResult BLACKWALL_GDK_CALLBACK ApiImpl073B7DCB_QueryInterface(
    void* self_ptr,
    const void* riid,
    void** ppv) {
    if (!ppv) {
        return XGR_E_POINTER;
    }
    *ppv = nullptr;
    if (!self_ptr || !riid) {
        return XGR_E_INVALIDARG;
    }
    if (GuidEquals(riid, kGuidApiImpl073B7DCB) || GuidEquals(riid, kIidIUnknown)) {
        auto* self = static_cast<XgrApiImpl073B7DCB*>(self_ptr);
        self->ref_count.fetch_add(1, std::memory_order_relaxed);
        *ppv = self;
        return XGR_S_OK;
    }
    return static_cast<XGameResult>(0x80004002u);  // E_NOINTERFACE
}

uint32_t BLACKWALL_GDK_CALLBACK ApiImpl073B7DCB_AddRef(void* self_ptr) {
    if (!self_ptr) {
        return 0;
    }
    auto* self = static_cast<XgrApiImpl073B7DCB*>(self_ptr);
    return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t BLACKWALL_GDK_CALLBACK ApiImpl073B7DCB_Release(void* self_ptr) {
    if (!self_ptr) {
        return 0;
    }
    auto* self = static_cast<XgrApiImpl073B7DCB*>(self_ptr);
    // Process-lifetime singleton (the QueryApiImpl cache answers every later
    // query with the same object), so a release only drops the caller's
    // reference and never destroys.
    return self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
}

// The slots below ignore `this` and forward to the flat implementation, as the
// real table does. `S` is the slot's flat signature without the leading `this`.
template <typename R, typename... A>
struct ApiImplForward {
    template <R (*Fn)(A...)>
    static R BLACKWALL_GDK_CALLBACK Call(void* /*self*/, A... args) {
        return Fn(args...);
    }
};

#define XGR_FORWARD(ret, fn, ...) \
    reinterpret_cast<void*>(&ApiImplForward<ret, ##__VA_ARGS__>::template Call<&fn>)

XGameResult Slot12_TaskQueueCreate(uint32_t work_mode, uint32_t completion_mode,
                                   XTaskQueueHandle* queue) {
    return XTaskQueueCreate(static_cast<XTaskQueueDispatchMode>(work_mode),
                            static_cast<XTaskQueueDispatchMode>(completion_mode), queue);
}
XGameResult Slot14_GetPort(XTaskQueueHandle queue, uint32_t port, XTaskQueuePortHandle* out) {
    return XTaskQueueGetPort(queue, static_cast<XTaskQueuePort>(port), out);
}
bool Slot16_Dispatch(XTaskQueueHandle queue, uint32_t port, uint32_t timeout_ms) {
    return XTaskQueueDispatch(queue, static_cast<XTaskQueuePort>(port), timeout_ms);
}
XGameResult Slot18_Submit(XTaskQueueHandle queue, uint32_t port, void* context,
                          XTaskQueueCallback* callback) {
    return XTaskQueueSubmitCallback(queue, static_cast<XTaskQueuePort>(port), context, callback);
}
XGameResult Slot19_SubmitDelayed(XTaskQueueHandle queue, uint32_t port, uint32_t delay_ms,
                                 void* context, XTaskQueueCallback* callback) {
    return XTaskQueueSubmitDelayedCallback(queue, static_cast<XTaskQueuePort>(port), delay_ms,
                                           context, callback);
}
XGameResult Slot20_RegisterWaiter(XTaskQueueHandle queue, uint32_t port, void* wait_handle,
                                  void* context, XTaskQueueCallback* callback,
                                  XTaskQueueRegistrationToken* token) {
    return XTaskQueueRegisterWaiter(queue, static_cast<XTaskQueuePort>(port), wait_handle,
                                    context, callback, token);
}
void Slot21_UnregisterWaiter(XTaskQueueHandle queue, uint64_t token) {
    XTaskQueueUnregisterWaiter(queue, XTaskQueueRegistrationToken{token});
}
void Slot24_UnregisterMonitor(XTaskQueueHandle queue, uint64_t token) {
    XTaskQueueUnregisterMonitor(queue, XTaskQueueRegistrationToken{token});
}

template <uint32_t SlotIndex>
XGameResult BLACKWALL_GDK_CALLBACK ApiImpl073B7DCB_UnimplementedSlot(void* /*self_ptr*/) {
    std::fprintf(stderr,
                 "[Blackwall][xgameruntime] ApiImpl{073B7DCB}::+0x%X (slot %u) -> E_NOTIMPL\n",
                 SlotIndex * 8u,
                 SlotIndex);
    std::fflush(stderr);
    return static_cast<XGameResult>(0x80004001u);  // E_NOTIMPL
}

const XgrApiImpl073B7DCBVtable kApiImpl073B7DCBVtable = {{
    reinterpret_cast<void*>(&ApiImpl073B7DCB_QueryInterface),                             // 0
    reinterpret_cast<void*>(&ApiImpl073B7DCB_AddRef),                                     // 1
    reinterpret_cast<void*>(&ApiImpl073B7DCB_Release),                                    // 2
    XGR_FORWARD(XGameResult, XAsyncGetStatus, XAsyncBlock*, bool),                        // 3
    XGR_FORWARD(XGameResult, XAsyncGetResultSize, XAsyncBlock*, size_t*),                 // 4
    XGR_FORWARD(void, XAsyncCancel, XAsyncBlock*),                                        // 5
    XGR_FORWARD(XGameResult, XAsyncRun, XAsyncBlock*, XAsyncWork*),                       // 6
    XGR_FORWARD(XGameResult, XAsyncBegin, XAsyncBlock*, void*, const void*, const char*,
                XAsyncProvider*),                                                         // 7
    reinterpret_cast<void*>(&ApiImpl073B7DCB_UnimplementedSlot<8>),                       // 8
    XGR_FORWARD(XGameResult, XAsyncSchedule, XAsyncBlock*, uint32_t),                     // 9
    XGR_FORWARD(void, XAsyncComplete, XAsyncBlock*, XGameResult, size_t),                 // 10
    XGR_FORWARD(XGameResult, XAsyncGetResult, XAsyncBlock*, const void*, size_t, void*,
                size_t*),                                                                 // 11
    XGR_FORWARD(XGameResult, Slot12_TaskQueueCreate, uint32_t, uint32_t,
                XTaskQueueHandle*),                                                       // 12
    XGR_FORWARD(XGameResult, XTaskQueueCreateComposite, XTaskQueuePortHandle,
                XTaskQueuePortHandle, XTaskQueueHandle*),                                 // 13
    XGR_FORWARD(XGameResult, Slot14_GetPort, XTaskQueueHandle, uint32_t,
                XTaskQueuePortHandle*),                                                   // 14
    XGR_FORWARD(XGameResult, XTaskQueueDuplicateHandle, XTaskQueueHandle,
                XTaskQueueHandle*),                                                       // 15
    XGR_FORWARD(bool, Slot16_Dispatch, XTaskQueueHandle, uint32_t, uint32_t),             // 16
    XGR_FORWARD(void, XTaskQueueCloseHandle, XTaskQueueHandle),                           // 17
    XGR_FORWARD(XGameResult, Slot18_Submit, XTaskQueueHandle, uint32_t, void*,
                XTaskQueueCallback*),                                                     // 18
    XGR_FORWARD(XGameResult, Slot19_SubmitDelayed, XTaskQueueHandle, uint32_t, uint32_t,
                void*, XTaskQueueCallback*),                                              // 19
    XGR_FORWARD(XGameResult, Slot20_RegisterWaiter, XTaskQueueHandle, uint32_t, void*,
                void*, XTaskQueueCallback*, XTaskQueueRegistrationToken*),                // 20
    XGR_FORWARD(void, Slot21_UnregisterWaiter, XTaskQueueHandle, uint64_t),               // 21
    XGR_FORWARD(XGameResult, XTaskQueueTerminate, XTaskQueueHandle, bool, void*,
                XTaskQueueTerminatedCallback*),                                           // 22
    XGR_FORWARD(XGameResult, XTaskQueueRegisterMonitor, XTaskQueueHandle, void*,
                XTaskQueueMonitorCallback*, XTaskQueueRegistrationToken*),                // 23
    XGR_FORWARD(void, Slot24_UnregisterMonitor, XTaskQueueHandle, uint64_t),              // 24
    XGR_FORWARD(bool, XTaskQueueGetCurrentProcessTaskQueue, XTaskQueueHandle*),           // 25
    XGR_FORWARD(void, XTaskQueueSetCurrentProcessTaskQueue, XTaskQueueHandle),            // 26
    XGR_FORWARD(XGameResult, XThreadSetTimeSensitive, bool),                              // 27
    XGR_FORWARD(bool, XThreadIsTimeSensitive),                                            // 28
    XGR_FORWARD(void, XThreadAssertNotTimeSensitive),                                     // 29
    reinterpret_cast<void*>(&ApiImpl073B7DCB_UnimplementedSlot<30>),                      // 30
    reinterpret_cast<void*>(&ApiImpl073B7DCB_UnimplementedSlot<31>),                      // 31
}};

}  // namespace

extern "C" {

// The exported QueryApiImpl is the MASM entry shim (xgr_qapi_entry.asm): the
// title's start-up reuses rdx/r8 across this call, which only the assembly
// wrapper can guarantee. This body does the work; the wrapper restores rdx
// and r8 around it.

namespace {

// Walk a few words of the caller's stack. Every guest return address whose
// preceding byte is 0xE8 names the call that produced it, so the walk recovers
// the stub (and its callers) that asked for this api, even though the loader
// rewrites thunks at runtime and static reads of the image disagree with what
// executes.
void TraceCallerStack(const void* caller_rsp) {
    if (!caller_rsp) return;
    const auto* sp = static_cast<const unsigned long long*>(caller_rsp);
    int printed = 0;
    for (size_t i = 0; i < 32 && printed < 6; ++i) {
        const unsigned long long v = sp[i];
        if (v < blackwall::kGuestBase || v >= blackwall::kGuestLimit) continue;
        const unsigned char* site = reinterpret_cast<const unsigned char*>(v - 5);
        // The walk reads stack junk as candidate code pointers, so the byte
        // fetch is guarded: an uncommitted page must skip, not fault.
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(site, &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            continue;
        }
        if (site[0] != 0xE8u) continue;
        int32_t rel = 0;
        std::memcpy(&rel, site + 1, sizeof(rel));
        const unsigned long long callee = v + static_cast<unsigned long long>(rel);
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime]   caller stack[%zu] ret 0x%llX -> callee rva 0x%llX\n",
                     i, v, callee - blackwall::kGuestBase);
        ++printed;
    }
    std::fflush(stderr);
}

// The direct guest caller the MASM entry shim hands in r9: the return address
// into the stub that called QueryApiImpl. Two asks of one (api, iid) pair
// from different stages read apart in the trace by this field alone.
void FormatGuestCaller(const void* guest_caller, char* out, size_t cap) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(guest_caller);
    if (addr >= blackwall::kGuestBase && addr < blackwall::kGuestLimit) {
        std::snprintf(out, cap, "guest+0x%llX",
                      static_cast<unsigned long long>(addr - blackwall::kGuestBase));
    } else {
        std::snprintf(out, cap, "%p", guest_caller);
    }
}

}  // namespace

XGameResult QueryApiImplBody(const void* api_id, const void* riid, void** out_impl,
                             const void* guest_caller) {
    if (TraceEnabled()) {
        char caller_str[64] = {};
        FormatGuestCaller(guest_caller, caller_str, sizeof(caller_str));
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] QueryApiImpl ENTER api=%p riid=%p out=%p caller=%s\n",
                     api_id, riid, reinterpret_cast<void*>(out_impl), caller_str);
        std::fflush(stderr);
    }
    if (!api_id || !riid || !out_impl) {
        return XGR_E_POINTER;
    }
    *out_impl = nullptr;
    char api_str[64] = {};
    char iid_str[64] = {};
    FormatGuid(api_id, api_str, sizeof(api_str));
    FormatGuid(riid, iid_str, sizeof(iid_str));

    if (GuidEquals(api_id, kGuidApiImpl073B7DCB) &&
        (GuidEquals(riid, kGuidApiImpl073B7DCB) || GuidEquals(riid, kIidIUnknown))) {
        // COM pointer identity: the same (api, iid) pair answers with the same
        // object every call, so each requested iid has its own process-lifetime
        // instance, and a release drops the caller's reference only. {api, api}
        // and {api, IUnknown} stay distinct instances, as they always were.
        static std::mutex impl073b7dcb_mutex;
        static XgrApiImpl073B7DCB* impl073b7dcb_self = nullptr;  // riid == api id
        static XgrApiImpl073B7DCB* impl073b7dcb_unk = nullptr;   // riid == IUnknown
        XgrApiImpl073B7DCB*& slot = GuidEquals(riid, kIidIUnknown) ? impl073b7dcb_unk
                                                                   : impl073b7dcb_self;
        XgrApiImpl073B7DCB* impl = nullptr;
        {
            std::lock_guard<std::mutex> lock(impl073b7dcb_mutex);
            if (!slot) {
                slot = new (std::nothrow) XgrApiImpl073B7DCB();
                if (!slot) {
                    return XGR_E_OUTOFMEMORY;
                }
                slot->vtbl = &kApiImpl073B7DCBVtable;
            } else {
                slot->ref_count.fetch_add(1, std::memory_order_relaxed);
            }
            impl = slot;
        }
        *out_impl = impl;
        if (TraceEnabled()) {
            char caller_str[64] = {};
            FormatGuestCaller(guest_caller, caller_str, sizeof(caller_str));
            std::fprintf(stderr,
                         "[Blackwall][xgameruntime] QueryApiImpl(api=%s, iid=%s) -> S_OK (%p) tid=%lu caller=%s\n",
                         api_str, iid_str, static_cast<void*>(impl),
                         static_cast<unsigned long>(GetCurrentThreadId()), caller_str);
            std::fflush(stderr);
        }
        return XGR_S_OK;
    }

    // Every other area is a table in xgr_api_tables.cpp, which includes the
    // runtime's own {37E56907} XNetworking object.
    if (void* table = blackwall::xgr::CreateApiTable(api_id, riid)) {
        *out_impl = table;
        // Always reported: the tables a title asks for at start-up are few,
        // and a missing or wrong-shaped one is the difference between boot
        // and a crash, so the answer is in the trace whatever the flags say.
        // The caller rva names the call site, so two asks of one pair from
        // different stages read apart in the log.
        char caller_str[64] = {};
        FormatGuestCaller(guest_caller, caller_str, sizeof(caller_str));
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] QueryApiImpl(api=%s, iid=%s) -> S_OK (%p) tid=%lu caller=%s\n",
                     api_str, iid_str, table,
                     static_cast<unsigned long>(GetCurrentThreadId()), caller_str);
        std::fflush(stderr);
        return XGR_S_OK;
    }

    // A title often waits forever on an API it cannot get, so the first
    // request for each missing table is reported even without --trace.
    static std::mutex missing_mutex;
    static std::unordered_set<std::string> missing;
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(missing_mutex);
        first = missing.insert(std::string(api_str) + iid_str).second;
    }
    if (first || TraceEnabled()) {
        char caller_str[64] = {};
        FormatGuestCaller(guest_caller, caller_str, sizeof(caller_str));
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] QueryApiImpl(api=%s, iid=%s) -> E_NOINTERFACE caller=%s\n",
                     api_str, iid_str, caller_str);
        std::fflush(stderr);
    }
    return static_cast<XGameResult>(0x80004002u);
}

}  // extern "C"

// ===========================================================================
// XSAPI (Xbl*) & WinRT (XWinRT*) Offline HLE Services
// ===========================================================================struct XblContextObject {` onwards.
// Written to a side file first so the replacement is one exact operation.
//
struct XblContextObject {
    std::atomic<uint32_t> ref_count{1};
    uint64_t xuid = 0;
};

struct XblAchievementsResultObject {
    std::atomic<uint32_t> ref_count{1};
    std::vector<XblAchievement> items;
};

struct XblMultiplayerSessionObject {
    uint64_t xuid = 0;
    std::string scid;
    std::string template_name;
    std::string session_name;
    uint32_t visibility = 2;        // visible: the offline session is joinable
    uint32_t join_restriction = 0;  // unknown: the shim does not decide one
    uint32_t member_count = 0;
    bool closed = false;
    bool joined = false;
};

namespace {

std::mutex g_xbl_mutex;
bool g_xbl_initialized = false;
std::atomic<uint32_t> g_xbl_achievement_results_live{0};
std::string g_xbl_scid;
std::unordered_map<std::string, XblAchievement> g_xbl_achievements;
std::unordered_set<std::string> g_xbl_tracked_statistics;
bool g_xbl_presence_active = false;
std::string g_xbl_presence_text;
std::atomic<uint32_t> g_winrt_init_depth{0};

// Offline achievement persistence. When BLACKWALL_SAVE_ROOT names the profile
// storage, every achievement update is written to <root>/profile as one
// versioned record file through the atomic writer, and XblInitialize reads it
// back so achievement state survives XblCleanup and a later re-init. With no
// root configured the store stays in memory only, which is the behaviour the
// offline tests have always observed.
constexpr char kAchievementsStoreMagic[8] = {'B', 'W', 'X', 'B', 'A', 'C', 'H', '1'};
constexpr uint32_t kAchievementsRecordBytes = 72u;  // id[64] + percent u32 + state u32
constexpr uint32_t kMaxPersistedAchievements = 65536u;

fs::path AchievementsStorePath() {
    const fs::path root = blackwall::EnvSaveRoot();
    if (root.empty()) return fs::path();
    return root / "profile" / "xbl_achievements.bin";
}

void AppendU32Le(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

uint32_t ReadU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void PersistAchievementsLocked() {
    const fs::path path = AchievementsStorePath();
    if (path.empty()) return;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return;
    std::vector<std::string> ids;
    ids.reserve(g_xbl_achievements.size());
    for (const auto& kv : g_xbl_achievements) ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    std::vector<uint8_t> bytes;
    bytes.reserve(16u + ids.size() * kAchievementsRecordBytes);
    bytes.insert(bytes.end(), kAchievementsStoreMagic, kAchievementsStoreMagic + 8);
    AppendU32Le(bytes, static_cast<uint32_t>(ids.size()));
    AppendU32Le(bytes, 0u);
    for (const std::string& id : ids) {
        const XblAchievement& ach = g_xbl_achievements[id];
        uint8_t id_bytes[64] = {};
        std::memcpy(id_bytes, ach.id, sizeof(ach.id));
        id_bytes[63] = '\0';
        bytes.insert(bytes.end(), id_bytes, id_bytes + 64);
        AppendU32Le(bytes, ach.percentComplete);
        AppendU32Le(bytes, ach.progressState);
    }
    const blackwall::AtomicWriteOutcome outcome =
        blackwall::WriteFileAtomicWithRetry(path.string(), bytes.data(), bytes.size());
    (void)outcome;
}

void LoadAchievementsLocked() {
    const fs::path path = AchievementsStorePath();
    if (path.empty()) return;
    std::ifstream in(path, std::ios::binary);
    if (!in) return;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    if (bytes.size() < 16u) return;
    if (std::memcmp(bytes.data(), kAchievementsStoreMagic, 8) != 0) return;
    const uint32_t count = ReadU32Le(bytes.data() + 8);
    if (count > kMaxPersistedAchievements) return;
    if (bytes.size() != 16u + static_cast<size_t>(count) * kAchievementsRecordBytes) return;
    size_t offset = 16u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* record = bytes.data() + offset;
        offset += kAchievementsRecordBytes;
        char id[64] = {};
        std::memcpy(id, record, 63u);
        if (id[0] == '\0') continue;
        const uint32_t percent = ReadU32Le(record + 64);
        if (percent > 100u) continue;
        XblAchievement ach{};
        std::snprintf(ach.id, sizeof(ach.id), "%s", id);
        std::snprintf(ach.name, sizeof(ach.name), "Achievement %s", ach.id);
        ach.percentComplete = percent;
        ach.progressState = (percent >= 100u) ? 1u : (percent > 0u ? 3u : 2u);
        g_xbl_achievements[ach.id] = ach;
    }
}

// The value an offline statistic reads as. It is a function of the statistic's
// name only, so it is the same on every run and two different statistics do not
// collide; nothing is stored or sent anywhere.
std::string OfflineStatisticValue(const std::string& name) {
    uint64_t hash = 1469598103934665603ull;  // FNV-1a, 64-bit
    for (unsigned char c : name) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return std::to_string(hash % 1000000ull);
}

}  // namespace

extern "C" {

XGameResult XblInitialize(const XblInitArgs* args) {
    std::lock_guard<std::mutex> lock(g_xbl_mutex);
    g_xbl_initialized = true;
    g_xbl_scid = (args && args->scid) ? args->scid : "00000000-0000-0000-0000-000000000000";
    g_xbl_achievements.clear();
    LoadAchievementsLocked();
    return XGR_S_OK;
}

void XblCleanup(void) {
    std::lock_guard<std::mutex> lock(g_xbl_mutex);
    g_xbl_initialized = false;
    g_xbl_achievements.clear();
    g_xbl_tracked_statistics.clear();
    g_xbl_presence_active = false;
    g_xbl_presence_text.clear();
}

XGameResult XblGetScid(size_t bufferSize, char* buffer, size_t* bufferUsed) {
    std::string scid;
    {
        std::lock_guard<std::mutex> lock(g_xbl_mutex);
        scid = g_xbl_scid;
    }
    return CopyStringToBuffer(scid, bufferSize, buffer, bufferUsed);
}

XGameResult XblIsInitialized(bool* isInitialized) {
    if (!isInitialized) return XGR_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_xbl_mutex);
    *isInitialized = g_xbl_initialized;
    return XGR_S_OK;
}

XGameResult XblContextCreateHandle(XUserHandle user, XblContextHandle* context) {
    if (!user || !context) return XGR_E_INVALIDARG;
    *context = nullptr;
    uint64_t xuid = 0;
    const XGameResult hr = XUserGetId(user, &xuid);
    if (hr != XGR_S_OK) return hr;
    auto* ctx = new (std::nothrow) XblContextObject();
    if (!ctx) return XGR_E_OUTOFMEMORY;
    ctx->xuid = xuid;
    *context = ctx;
    return XGR_S_OK;
}

void XblContextCloseHandle(XblContextHandle xboxLiveContextHandle) {
    if (!xboxLiveContextHandle) return;
    if (xboxLiveContextHandle->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete xboxLiveContextHandle;
    }
}

XGameResult XblContextDuplicateHandle(
    XblContextHandle xboxLiveContextHandle,
    XblContextHandle* duplicatedHandle) {
    if (!xboxLiveContextHandle || !duplicatedHandle) return XGR_E_INVALIDARG;
    xboxLiveContextHandle->ref_count.fetch_add(1, std::memory_order_relaxed);
    *duplicatedHandle = xboxLiveContextHandle;
    return XGR_S_OK;
}

XGameResult XblProfileGetUserProfileAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !async) return XGR_E_INVALIDARG;
    const uint64_t xuid = xboxUserId ? xboxUserId : xboxLiveContext->xuid;
    return BeginAsyncOperation(async, [xuid](XAsyncState* st) {
        st->result_payload.resize(sizeof(XblUserProfile));
        auto* prof = reinterpret_cast<XblUserProfile*>(st->result_payload.data());
        std::memset(prof, 0, sizeof(*prof));
        prof->xboxUserId = xuid;
        std::snprintf(prof->appDisplayName, sizeof(prof->appDisplayName), "%s", "Blackwall Player");
        std::snprintf(prof->gamertag, sizeof(prof->gamertag), "%s", "Blackwall");
        prof->gamerscore = 1000u;
        CompleteHleAsync(st, XGR_S_OK, sizeof(*prof));
    });
}

XGameResult XblProfileGetUserProfileResult(XAsyncBlock* async, XblUserProfile* profile) {
    if (!async || !profile) return XGR_E_INVALIDARG;
    size_t used = 0;
    return CopyAsyncPayloadBytes(async, sizeof(*profile), profile, &used);
}

XGameResult XblProfileGetGamertagAsync(
    XblContextHandle xboxLiveContext,
    uint64_t /*xboxUserId*/,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !async) return XGR_E_INVALIDARG;
    return BeginAsyncOperation(async, [](XAsyncState* st) {
        st->result_payload.assign({'B', 'l', 'a', 'c', 'k', 'w', 'a', 'l', 'l'});
        CompleteHleAsync(st, XGR_S_OK, st->result_payload.size());
    });
}

XGameResult XblProfileGetGamertagResult(
    XAsyncBlock* async,
    size_t bufferSize,
    char* buffer,
    size_t* bufferUsed) {
    if (!async || !buffer) return XGR_E_INVALIDARG;
    const XGameResult hr = XAsyncGetStatus(async, true);
    if (hr != XGR_S_OK) return hr;
    auto state = GetAsyncState(async);
    if (!state) return XGR_E_FAIL;
    const std::string gamertag(state->result_payload.begin(), state->result_payload.end());
    const size_t required = gamertag.size() + 1;
    if (bufferUsed) *bufferUsed = required;
    if (bufferSize < required) return XGR_E_NOT_SUFFICIENT_BUFFER;
    std::memcpy(buffer, gamertag.c_str(), required);
    xgr::ReleaseHleAsyncResult(async);
    return XGR_S_OK;
}

XGameResult XblPresenceSetPresenceAsync(
    XblContextHandle xboxLiveContext,
    bool isUserActive,
    const char* customStatus,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !async) return XGR_E_INVALIDARG;
    const std::string status = customStatus ? customStatus : "";
    return BeginAsyncOperation(async, [isUserActive, status](XAsyncState* st) {
        {
            std::lock_guard<std::mutex> lock(g_xbl_mutex);
            g_xbl_presence_active = isUserActive;
            g_xbl_presence_text = status;
        }
        CompleteHleAsync(st, XGR_S_OK, 0);
    });
}

XGameResult XblPresenceGetPresenceAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !async) return XGR_E_INVALIDARG;
    const uint64_t xuid = xboxUserId ? xboxUserId : xboxLiveContext->xuid;
    return BeginAsyncOperation(async, [xuid](XAsyncState* st) {
        XblPresenceRecord record{};
        {
            std::lock_guard<std::mutex> lock(g_xbl_mutex);
            record.xboxUserId = xuid;
            // Offline: the signed-in user is always present, and away when the
            // title last said the user is not active.
            record.presenceState = g_xbl_presence_active ? XblPresenceState_Online
                                                         : XblPresenceState_Away;
            std::snprintf(record.presenceText, sizeof(record.presenceText), "%s",
                          g_xbl_presence_text.c_str());
        }
        st->result_payload.assign(reinterpret_cast<const uint8_t*>(&record),
                                  reinterpret_cast<const uint8_t*>(&record) + sizeof(record));
        CompleteHleAsync(st, XGR_S_OK, sizeof(record));
    });
}

XGameResult XblPresenceGetPresenceResult(XAsyncBlock* async, XblPresenceRecord* record) {
    if (!async || !record) return XGR_E_INVALIDARG;
    size_t used = 0;
    return CopyAsyncPayloadBytes(async, sizeof(*record), record, &used);
}

XGameResult XblAchievementsUpdateAchievementAsync(
    XblContextHandle xboxLiveContext,
    uint64_t /*xboxUserId*/,
    const char* achievementId,
    uint32_t percentComplete,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !achievementId || achievementId[0] == '\0' || !async) {
        return XGR_E_INVALIDARG;
    }
    const std::string ach_id = achievementId;
    return BeginAsyncOperation(async, [ach_id, percentComplete](XAsyncState* st) {
        std::lock_guard<std::mutex> lock(g_xbl_mutex);
        auto& ach = g_xbl_achievements[ach_id];
        std::snprintf(ach.id, sizeof(ach.id), "%s", ach_id.c_str());
        std::snprintf(ach.name, sizeof(ach.name), "Achievement %s", ach_id.c_str());
        ach.percentComplete = std::min(percentComplete, 100u);
        ach.progressState = (ach.percentComplete >= 100u) ? 1u : (ach.percentComplete > 0u ? 3u : 2u);
        PersistAchievementsLocked();
        CompleteHleAsync(st, XGR_S_OK, 0);
    });
}

XGameResult XblAchievementsGetAchievementsForTitleIdAsync(
    XblContextHandle xboxLiveContext,
    uint64_t /*xboxUserId*/,
    uint32_t /*titleId*/,
    uint32_t /*type*/,
    bool unlockedOnly,
    uint32_t /*orderBy*/,
    uint32_t skipItems,
    uint32_t maxItems,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !async) return XGR_E_INVALIDARG;
    return BeginAsyncOperation(async, [unlockedOnly, skipItems, maxItems](XAsyncState* st) {
        auto* res = new (std::nothrow) XblAchievementsResultObject();
        if (!res) {
            CompleteHleAsync(st, XGR_E_OUTOFMEMORY, 0);
            return;
        }
        g_xbl_achievement_results_live.fetch_add(1, std::memory_order_relaxed);
        // The handle lives in the async state until the title collects it. If the
        // operation is aborted after the allocation, or the state is released
        // without the result being collected, close the handle instead of
        // leaking it. A successful result fetch clears the stored handle before
        // releasing the state, so ownership passes to the caller untouched.
        st->cleanup_fn = [](XAsyncState* state) {
            XblAchievementsResultHandle handle = nullptr;
            if (state->result_payload.size() >= sizeof(handle)) {
                std::memcpy(&handle, state->result_payload.data(), sizeof(handle));
            }
            if (handle) XblAchievementsResultCloseHandle(handle);
        };
        {
            std::lock_guard<std::mutex> lock(g_xbl_mutex);
            uint32_t skipped = 0;
            for (const auto& kv : g_xbl_achievements) {
                if (unlockedOnly && kv.second.progressState != 1u) continue;
                if (skipped < skipItems) { ++skipped; continue; }
                if (maxItems > 0 && res->items.size() >= maxItems) break;
                res->items.push_back(kv.second);
            }
        }
        st->result_payload.resize(sizeof(XblAchievementsResultHandle));
        std::memcpy(st->result_payload.data(), &res, sizeof(res));
        CompleteHleAsync(st, XGR_S_OK, sizeof(XblAchievementsResultHandle));
    });
}

XGameResult XblAchievementsGetAchievementsForTitleIdResult(
    XAsyncBlock* async,
    XblAchievementsResultHandle* result) {
    if (!async || !result) return XGR_E_INVALIDARG;
    *result = nullptr;
    const XGameResult hr = XAsyncGetStatus(async, true);
    if (hr != XGR_S_OK) return hr;
    auto state = GetAsyncState(async);
    if (!state || state->result_payload.size() < sizeof(*result)) return XGR_E_FAIL;
    XblAchievementsResultHandle handle = nullptr;
    std::memcpy(&handle, state->result_payload.data(), sizeof(handle));
    // Ownership moves to the caller. Clear the stored handle so the state's
    // cleanup hook does not close it when the state is released below.
    std::memset(state->result_payload.data(), 0, state->result_payload.size());
    xgr::ReleaseHleAsyncResult(async);
    *result = handle;
    return XGR_S_OK;
}

// Test-only diagnostic export, not part of the guest ABI header: the number of
// achievement result objects allocated by the shim that have not been released.
BLACKWALL_XGR_API uint32_t XblAchievementsLiveResultCountForTest(void) {
    return g_xbl_achievement_results_live.load(std::memory_order_relaxed);
}

XGameResult XblAchievementsResultGetAchievements(
    XblAchievementsResultHandle resultHandle,
    const XblAchievement** achievements,
    size_t* achievementsCount) {
    if (!resultHandle || !achievements || !achievementsCount) return XGR_E_INVALIDARG;
    *achievements = resultHandle->items.empty() ? nullptr : resultHandle->items.data();
    *achievementsCount = resultHandle->items.size();
    return XGR_S_OK;
}

XGameResult XblAchievementsResultDuplicateHandle(
    XblAchievementsResultHandle resultHandle,
    XblAchievementsResultHandle* duplicatedHandle) {
    if (!resultHandle || !duplicatedHandle) return XGR_E_INVALIDARG;
    resultHandle->ref_count.fetch_add(1, std::memory_order_relaxed);
    *duplicatedHandle = resultHandle;
    return XGR_S_OK;
}

void XblAchievementsResultCloseHandle(XblAchievementsResultHandle resultHandle) {
    if (!resultHandle) return;
    if (resultHandle->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        g_xbl_achievement_results_live.fetch_sub(1, std::memory_order_relaxed);
        delete resultHandle;
    }
}

XGameResult XblAchievementsGetAchievementAsync(
    XblContextHandle xboxLiveContext,
    uint64_t /*xboxUserId*/,
    const char* achievementId,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !achievementId || achievementId[0] == '\0' || !async) {
        return XGR_E_INVALIDARG;
    }
    const std::string ach_id = achievementId;
    return BeginAsyncOperation(async, [ach_id](XAsyncState* st) {
        XblAchievement ach{};
        {
            std::lock_guard<std::mutex> lock(g_xbl_mutex);
            const auto it = g_xbl_achievements.find(ach_id);
            if (it != g_xbl_achievements.end()) {
                ach = it->second;
            } else {
                // An achievement the title has not reported yet reads as not
                // started rather than as a failure, so a probe of one id does
                // not abort a boot that asks about the whole set afterwards.
                std::snprintf(ach.id, sizeof(ach.id), "%s", ach_id.c_str());
                std::snprintf(ach.name, sizeof(ach.name), "Achievement %s", ach_id.c_str());
                ach.progressState = 2u;
                ach.percentComplete = 0u;
            }
        }
        st->result_payload.assign(reinterpret_cast<const uint8_t*>(&ach),
                                  reinterpret_cast<const uint8_t*>(&ach) + sizeof(ach));
        CompleteHleAsync(st, XGR_S_OK, sizeof(ach));
    });
}

XGameResult XblAchievementsGetAchievementResult(
    XAsyncBlock* async,
    XblAchievement* achievement) {
    if (!async || !achievement) return XGR_E_INVALIDARG;
    size_t used = 0;
    return CopyAsyncPayloadBytes(async, sizeof(*achievement), achievement, &used);
}

XGameResult XblUserStatisticsTrackStatisticsAsync(
    XblContextHandle xboxLiveContext,
    uint64_t /*xboxUserId*/,
    const char* const* statisticNames,
    size_t statisticCount) {
    if (!xboxLiveContext || !statisticNames) return XGR_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_xbl_mutex);
    for (size_t i = 0; i < statisticCount; ++i) {
        if (!statisticNames[i] || statisticNames[i][0] == '\0') return XGR_E_INVALIDARG;
        g_xbl_tracked_statistics.insert(statisticNames[i]);
    }
    return XGR_S_OK;
}

XGameResult XblUserStatisticsGetSingleUserStatisticAsync(
    XblContextHandle xboxLiveContext,
    uint64_t /*xboxUserId*/,
    const char* statisticName,
    XAsyncBlock* async) {
    if (!xboxLiveContext || !statisticName || statisticName[0] == '\0' || !async) {
        return XGR_E_INVALIDARG;
    }
    const std::string name = statisticName;
    return BeginAsyncOperation(async, [name](XAsyncState* st) {
        XblStatistic stat{};
        std::snprintf(stat.name, sizeof(stat.name), "%s", name.c_str());
        const std::string value = OfflineStatisticValue(name);
        std::snprintf(stat.value, sizeof(stat.value), "%s", value.c_str());
        st->result_payload.assign(reinterpret_cast<const uint8_t*>(&stat),
                                  reinterpret_cast<const uint8_t*>(&stat) + sizeof(stat));
        CompleteHleAsync(st, XGR_S_OK, sizeof(stat));
    });
}

XGameResult XblUserStatisticsGetSingleUserStatisticResult(
    XAsyncBlock* async,
    XblStatistic* statistic) {
    if (!async || !statistic) return XGR_E_INVALIDARG;
    size_t used = 0;
    return CopyAsyncPayloadBytes(async, sizeof(*statistic), statistic, &used);
}

XGameResult XblMultiplayerCreateSessionHandle(
    uint64_t xuid,
    const char* scid,
    const char* sessionTemplateName,
    const char* sessionName,
    XblMultiplayerSessionHandle* handle) {
    if (!handle || !scid || !sessionTemplateName || !sessionName) return XGR_E_INVALIDARG;
    auto* sess = new (std::nothrow) XblMultiplayerSessionObject();
    if (!sess) return XGR_E_OUTOFMEMORY;
    sess->xuid = xuid;
    sess->scid = scid;
    sess->template_name = sessionTemplateName;
    sess->session_name = sessionName;
    *handle = sess;
    return XGR_S_OK;
}

XGameResult XblMultiplayerSessionJoin(
    XblMultiplayerSessionHandle handle,
    const char* /*memberCustomConstantsJson*/,
    bool /*initializeRequested*/,
    bool /*joinWithActiveStatus*/) {
    if (!handle) return XGR_E_INVALIDARG;
    handle->joined = true;
    // Offline: the local member is the only member of the session.
    handle->member_count = 1u;
    return XGR_S_OK;
}

XGameResult XblMultiplayerSessionLeave(XblMultiplayerSessionHandle handle) {
    if (!handle) return XGR_E_INVALIDARG;
    handle->joined = false;
    handle->member_count = 0u;
    return XGR_S_OK;
}

XGameResult XblMultiplayerSessionSetVisibility(
    XblMultiplayerSessionHandle handle,
    uint32_t visibility) {
    if (!handle) return XGR_E_INVALIDARG;
    handle->visibility = visibility;
    return XGR_S_OK;
}

XGameResult XblMultiplayerSessionSetJoinRestriction(
    XblMultiplayerSessionHandle handle,
    uint32_t joinRestriction) {
    if (!handle) return XGR_E_INVALIDARG;
    handle->join_restriction = joinRestriction;
    return XGR_S_OK;
}

XGameResult XblMultiplayerSessionSetClosed(
    XblMultiplayerSessionHandle handle,
    bool closed) {
    if (!handle) return XGR_E_INVALIDARG;
    handle->closed = closed;
    return XGR_S_OK;
}

XGameResult XblMultiplayerSessionSetMemberCount(
    XblMultiplayerSessionHandle handle,
    uint32_t memberCount) {
    if (!handle) return XGR_E_INVALIDARG;
    handle->member_count = memberCount;
    return XGR_S_OK;
}

XGameResult XblMultiplayerSessionGetState(
    XblMultiplayerSessionHandle handle,
    XblMultiplayerSessionState* state) {
    if (!handle || !state) return XGR_E_INVALIDARG;
    state->visibility = handle->visibility;
    state->joinRestriction = handle->join_restriction;
    state->memberCount = handle->member_count;
    state->closed = handle->closed;
    state->joined = handle->joined;
    return XGR_S_OK;
}

void XblMultiplayerSessionCloseHandle(XblMultiplayerSessionHandle handle) {
    delete handle;
}

XGameResult XWinRTInitialize(uint32_t /*initType*/) {
    g_winrt_init_depth.fetch_add(1, std::memory_order_relaxed);
    return XGR_S_OK;
}

void XWinRTUninitialize(void) {
    uint32_t cur = g_winrt_init_depth.load(std::memory_order_relaxed);
    while (cur > 0 && !g_winrt_init_depth.compare_exchange_weak(cur, cur - 1)) {}
}

XGameResult XWinRTCreateString(
    const char* sourceString,
    uint32_t length,
    XWinRTStringHandle* outString) {
    if (!outString) return XGR_E_POINTER;
    *outString = nullptr;
    if (!sourceString && length > 0) return XGR_E_INVALIDARG;
    const std::string text = (sourceString && length > 0) ? std::string(sourceString, length)
                                                          : std::string();
    return blackwall::xwinrt::CreateString(text, outString);
}

XGameResult XWinRTCreateStringReference(
    const char* sourceString,
    uint32_t length,
    XWinRTStringHandle* outString) {
    // The shim copies: there is no stack HSTRING_HEADER to point into, and a
    // handle that outlives the caller's buffer is the safer of the two.
    return XWinRTCreateString(sourceString, length, outString);
}

void XWinRTDeleteString(XWinRTStringHandle str) {
    blackwall::xwinrt::DeleteString(str);
}

const char* XWinRTGetStringRawBuffer(XWinRTStringHandle str, uint32_t* outLength) {
    const std::string& text = blackwall::xwinrt::TextOf(str);
    if (outLength) *outLength = static_cast<uint32_t>(text.size());
    return text.c_str();
}

XGameResult XWinRTDuplicateString(XWinRTStringHandle str, XWinRTStringHandle* outString) {
    if (!str) return XGR_E_POINTER;
    return blackwall::xwinrt::CreateString(str->text, outString);
}

XGameResult XWinRTCompareStringOrdinal(
    XWinRTStringHandle left,
    XWinRTStringHandle right,
    bool ignoreCase,
    int32_t* result) {
    if (!result) return XGR_E_POINTER;
    *result = 0;
    const std::string& lhs = blackwall::xwinrt::TextOf(left);
    const std::string& rhs = blackwall::xwinrt::TextOf(right);
    const size_t count = std::min(lhs.size(), rhs.size());
    for (size_t i = 0; i < count; ++i) {
        unsigned char a = static_cast<unsigned char>(lhs[i]);
        unsigned char b = static_cast<unsigned char>(rhs[i]);
        if (ignoreCase) {
            a = static_cast<unsigned char>(std::tolower(a));
            b = static_cast<unsigned char>(std::tolower(b));
        }
        if (a != b) {
            *result = (a < b) ? -1 : 1;
            return XGR_S_OK;
        }
    }
    if (lhs.size() != rhs.size()) {
        *result = (lhs.size() < rhs.size()) ? -1 : 1;
    }
    return XGR_S_OK;
}

bool XWinRTStringHasEmbeddedNull(XWinRTStringHandle str) {
    const std::string& text = blackwall::xwinrt::TextOf(str);
    return text.find('\0') != std::string::npos;
}

XGameResult XWinRTRegisterActivationFactory(
    const XWinRTActivationFactoryRegistration* registration) {
    if (!registration) return XGR_E_POINTER;
    return blackwall::xwinrt::RegisterFactory(*registration);
}

XGameResult XWinRTUnregisterActivationFactory(const char* activatableClassId) {
    if (!activatableClassId) return XGR_E_POINTER;
    return blackwall::xwinrt::UnregisterFactory(activatableClassId);
}

uint32_t XWinRTGetActivationFactoryCount(void) {
    return blackwall::xwinrt::FactoryCount();
}

XGameResult XWinRTGetActivationFactoryClassId(
    uint32_t index,
    size_t bufferSize,
    char* buffer,
    size_t* bufferUsed) {
    std::string class_id;
    if (!blackwall::xwinrt::FactoryClassId(index, &class_id)) {
        if (bufferUsed) *bufferUsed = 0;
        return XGR_E_NOTFOUND;
    }
    return CopyStringToBuffer(class_id, bufferSize, buffer, bufferUsed);
}

XGameResult XWinRTGetOfflineClassInfo(
    const XWinRTIInspectable* instance,
    XWinRTOfflineClassInfo* info) {
    return blackwall::xwinrt::GetOfflineClassInfo(instance, info);
}

XGameResult XWinRTTypedInterfaceIid(
    const char* activatableClassId,
    XWinRTGuid* iid) {
    if (!activatableClassId) return XGR_E_POINTER;
    return blackwall::xwinrt::TypedInterfaceIid(activatableClassId, iid);
}

XGameResult XWinRTGetActivationFactory(
    const char* activatableClassId,
    const void* iid,
    void** outFactory) {
    if (!activatableClassId || !iid || !outFactory) return XGR_E_POINTER;
    return blackwall::xwinrt::GetActivationFactory(
        activatableClassId, static_cast<const XWinRTGuid*>(iid), outFactory);
}

XGameResult XWinRTRoGetActivationFactory(
    XWinRTHString activatableClassId,
    const XWinRTGuid* iid,
    void** outFactory) {
    if (!activatableClassId) return XGR_E_POINTER;
    return blackwall::xwinrt::GetActivationFactory(
        blackwall::xwinrt::TextOf(activatableClassId), iid, outFactory);
}

}  // extern "C"
