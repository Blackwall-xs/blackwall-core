// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #623: durable per-user save and persistent-storage roots with honest
// space figures. Root resolution and the one-time copy-on-open migration are
// checked on the portable helpers, and the shim is driven end to end: two user
// handles with distinct ids get distinct container folders and cannot read
// each other's containers, the legacy temp tree is copied (never deleted) by
// the first open and not re-copied by the second, and the PLS space query
// reads the filesystem instead of answering fixed constants.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable: 4201)
#  include "blackwall/gdk/xgameruntime_abi.h"
#  pragma warning(pop)
#else
#  include "blackwall/gdk/xgameruntime_abi.h"
#endif

#include "blackwall/runtime/hle_api.h"
#include "blackwall/runtime/save_journal.h"
#include "blackwall/runtime/save_roots.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "[test_save_roots] FAILED: " #cond " at line "        \
                      << __LINE__ << "\n";                                     \
            ++g_failures;                                                      \
            return false;                                                      \
        }                                                                      \
    } while (0)

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

void PlantFile(const fs::path& path, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

bool ReadFileText(const fs::path& path, std::string* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool SamePath(const fs::path& a, const fs::path& b) {
    return a.lexically_normal() == b.lexically_normal();
}

// ---------------------------------------------------------------------------
// Portable helper checks
// ---------------------------------------------------------------------------

bool RootResolution() {
    const fs::path explicit_root = fs::path("sandbox_explicit_root");
    const uint64_t user_a = 0x00090000005CA001ull;
    const uint64_t user_b = 0x00090000005CA002ull;

    CHECK(blackwall::SaveUserKey(user_a) == "00090000005ca001");
    CHECK(blackwall::SaveUserKey(user_b) == "00090000005ca002");
    CHECK(blackwall::SaveUserKey(user_a) != blackwall::SaveUserKey(user_b));
    CHECK(blackwall::SanitizeSaveName("a/b:c") == "a_b_c");
    CHECK(blackwall::SanitizeSaveName("") == "default");
    CHECK(blackwall::SanitizeSaveName("cfg-1.2") == "cfg-1.2");

    // An explicit BLACKWALL_SAVE_ROOT keeps the old layout for saves and PLS.
    CHECK(SamePath(blackwall::ResolveSaveRoot("a/b", user_a, explicit_root),
                   explicit_root / "a_b"));
    CHECK(SamePath(blackwall::ResolvePlsRoot(user_a, explicit_root), explicit_root / "pls"));

    // The default layout is per user under the local application data root.
    SetEnvVar("LOCALAPPDATA", "sandbox_localappdata");
    const fs::path base = blackwall::LocalAppDataRoot();
    CHECK(SamePath(base, fs::path("sandbox_localappdata")));
    const fs::path save_a = blackwall::ResolveSaveRoot("cfg-1", user_a, fs::path());
    const fs::path save_b = blackwall::ResolveSaveRoot("cfg-1", user_b, fs::path());
    CHECK(SamePath(save_a, base / "Blackwall" / "saves" / "00090000005ca001" / "cfg-1"));
    CHECK(SamePath(save_b, base / "Blackwall" / "saves" / "00090000005ca002" / "cfg-1"));
    CHECK(!SamePath(save_a, save_b));
    CHECK(SamePath(blackwall::ResolvePlsRoot(user_a, fs::path()),
                   base / "Blackwall" / "pls" / "00090000005ca001"));
    CHECK(SamePath(blackwall::ResolvePlsRoot(user_b, fs::path()),
                   base / "Blackwall" / "pls" / "00090000005ca002"));

    // Metadata names: staging files are not blobs; the marker is a sibling file.
    CHECK(blackwall::IsSaveMetadataName("slot.dat.bwsave-tmp3"));
    CHECK(!blackwall::IsSaveMetadataName("slot.dat"));
    CHECK(std::string(blackwall::kSaveMigrationMarkerSuffix) == ".blackwall-migrated");
    return true;
}

bool DirectoryMeasurement(const fs::path& sandbox) {
    const fs::path dir = sandbox / "measure";
    PlantFile(dir / "a.bin", std::string(100, 'a'));
    PlantFile(dir / "sub" / "b.bin", std::string(200, 'b'));
    PlantFile(dir / "junk.bwsave-tmp1", std::string(500, 'c'));

    uint64_t bytes = 0;
    CHECK(blackwall::MeasureDirectoryBytesBounded(dir, &bytes));
    CHECK(bytes == 300u);  // the staging file never counts

    // A cap smaller than the entry count is refused, never answered partially.
    CHECK(!blackwall::MeasureDirectoryBytesBounded(dir, &bytes, 2));

    // A missing directory measures zero bytes and is not an error.
    uint64_t absent = 1;
    CHECK(blackwall::MeasureDirectoryBytesBounded(sandbox / "absent_dir", &absent));
    CHECK(absent == 0u);

    // A file is not a directory.
    CHECK(!blackwall::MeasureDirectoryBytesBounded(dir / "a.bin", &bytes));

    // Volume figures of a real directory, and an honest refusal for a path
    // that does not exist.
    blackwall::VolumeSpace volume;
    CHECK(blackwall::QueryVolumeSpace(sandbox, &volume));
    CHECK(volume.total_bytes > 0u);
    CHECK(volume.free_bytes <= volume.total_bytes);
    CHECK(volume.available_free_bytes <= volume.total_bytes);
    CHECK(!blackwall::QueryVolumeSpace(sandbox / "absent_dir", &volume));

    // The save quota is quota minus used, bounded by the host free space when
    // that figure is known.
    blackwall::SaveSpaceFigures figures;
    CHECK(blackwall::ComputeSaveSpace(dir, 1000, 0, false, &figures));
    CHECK(figures.used_bytes == 300u);
    CHECK(figures.remaining_bytes == 700u);
    CHECK(!figures.volume_bounded);
    CHECK(blackwall::ComputeSaveSpace(dir, 1000, 5000, true, &figures));
    CHECK(figures.remaining_bytes == 700u);
    CHECK(!figures.volume_bounded);
    CHECK(blackwall::ComputeSaveSpace(dir, 1000, 100, true, &figures));
    CHECK(figures.remaining_bytes == 100u);
    CHECK(figures.volume_bounded);
    CHECK(blackwall::ComputeSaveSpace(dir, 100, 0, false, &figures));
    CHECK(figures.remaining_bytes == 0u);

    // PLS figures read the folder and the volume and change when a file is
    // written there.
    const fs::path pls_dir = sandbox / "pls_measure";
    CHECK(fs::create_directories(pls_dir));
    blackwall::PlsSpaceFigures pls_before;
    CHECK(blackwall::ComputePlsSpace(pls_dir, &pls_before));
    CHECK(pls_before.used_bytes == 0u);
    CHECK(pls_before.total_bytes > 0u);
    PlantFile(pls_dir / "scratch.bin", std::string(4096, 'p'));
    blackwall::PlsSpaceFigures pls_after;
    CHECK(blackwall::ComputePlsSpace(pls_dir, &pls_after));
    CHECK(pls_after.used_bytes == 4096u);
    CHECK(pls_after.used_bytes != pls_before.used_bytes);
    CHECK(!blackwall::ComputePlsSpace(sandbox / "absent_pls", &pls_after));
    return true;
}

bool MigrationCopiesOnce(const fs::path& sandbox) {
    const fs::path legacy = sandbox / "migration" / "legacy";
    const fs::path dest = sandbox / "migration" / "dest" / "cfg";
    const fs::path marker = fs::path(dest.string() + blackwall::kSaveMigrationMarkerSuffix);

    // No legacy tree: nothing copied and no marker written.
    CHECK(blackwall::MigrateLegacyRootOnce(legacy, dest) ==
          blackwall::MigrationOutcome::kNoLegacyTree);
    CHECK(!fs::exists(dest));
    CHECK(!fs::exists(marker));

    PlantFile(legacy / "slot_0" / "profile.dat", "old-profile");
    PlantFile(legacy / "slot_0" / "world.dat", "old-world");
    PlantFile(legacy / "slot_1" / "deep" / "nested.dat", "nested-bytes");
    // Debris in the legacy tree is not migrated.
    PlantFile(legacy / "slot_0" / "partial.dat.bwsave-tmp1", "debris");

    CHECK(blackwall::MigrateLegacyRootOnce(legacy, dest) ==
          blackwall::MigrationOutcome::kCopied);
    std::string text;
    CHECK(ReadFileText(dest / "slot_0" / "profile.dat", &text) && text == "old-profile");
    CHECK(ReadFileText(dest / "slot_0" / "world.dat", &text) && text == "old-world");
    CHECK(ReadFileText(dest / "slot_1" / "deep" / "nested.dat", &text) && text == "nested-bytes");
    CHECK(!fs::exists(dest / "slot_0" / "partial.dat.bwsave-tmp1"));
    CHECK(fs::exists(marker));

    // The old tree is untouched in the same pass.
    CHECK(ReadFileText(legacy / "slot_0" / "profile.dat", &text) && text == "old-profile");
    CHECK(ReadFileText(legacy / "slot_0" / "world.dat", &text) && text == "old-world");
    CHECK(fs::exists(legacy / "slot_0" / "partial.dat.bwsave-tmp1"));

    // A second open (marker present) copies nothing, even with new files in
    // the legacy tree.
    PlantFile(legacy / "slot_0" / "later.dat", "later-bytes");
    CHECK(blackwall::MigrateLegacyRootOnce(legacy, dest) ==
          blackwall::MigrationOutcome::kAlreadyMigrated);
    CHECK(!fs::exists(dest / "slot_0" / "later.dat"));
    CHECK(fs::exists(legacy / "slot_0" / "later.dat"));

    // An existing file in the destination is never overwritten by the copy.
    const fs::path dest2 = sandbox / "migration" / "dest2" / "cfg";
    PlantFile(dest2 / "slot_0" / "profile.dat", "newer-profile");
    CHECK(blackwall::MigrateLegacyRootOnce(legacy, dest2) ==
          blackwall::MigrationOutcome::kCopied);
    CHECK(ReadFileText(dest2 / "slot_0" / "profile.dat", &text) && text == "newer-profile");
    CHECK(ReadFileText(dest2 / "slot_0" / "world.dat", &text) && text == "old-world");
    return true;
}

// ---------------------------------------------------------------------------
// Shim-level checks
// ---------------------------------------------------------------------------

struct TestGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

constexpr TestGuid kApiStorage = {
    0xF4FAF4D4u, 0x2D04u, 0x4FCEu, {0xB3, 0xE0, 0x47, 0x4A, 0x71, 0x3A, 0x3E, 0x84}};
constexpr TestGuid kIidStorage2026 = {
    0x41A4E10Cu, 0x5A7Eu, 0x41D9u, {0x8C, 0x37, 0x37, 0xBD, 0xE6, 0x2A, 0x07, 0xD6}};

struct SpaceInfo {
    uint64_t availableFreeBytes;
    uint64_t totalFreeBytes;
    uint64_t usedBytes;
    uint64_t totalBytes;
};

template <typename Fn>
Fn LoadVtableSlot(void* obj, size_t byte_offset) {
    auto* vtbl_base = *reinterpret_cast<const uint8_t* const*>(obj);
    void* fn_ptr = nullptr;
    std::memcpy(&fn_ptr, vtbl_base + byte_offset, sizeof(fn_ptr));
    return reinterpret_cast<Fn>(fn_ptr);
}

using FnRelease = uint32_t(BLACKWALL_GDK_CALLBACK*)(void*);
using FnPathSize = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, size_t*);
using FnPath = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, size_t, char*, size_t*);
using FnSpaceInfo = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, SpaceInfo*);

bool PlsPathString(void* table, std::string* out) {
    auto path_size = LoadVtableSlot<FnPathSize>(table, 3 * sizeof(void*));
    auto path = LoadVtableSlot<FnPath>(table, 4 * sizeof(void*));
    if (!path_size || !path) return false;
    size_t size = 0;
    if (path_size(table, &size) != XGR_S_OK || size < 2u) return false;
    std::string buffer(size, '\0');
    if (path(table, buffer.size(), buffer.data(), nullptr) != XGR_S_OK) return false;
    buffer.resize(std::strlen(buffer.c_str()));
    *out = buffer;
    return true;
}

bool PlsSpace(void* table, SpaceInfo* out) {
    auto space_info = LoadVtableSlot<FnSpaceInfo>(table, 5 * sizeof(void*));
    if (!space_info) return false;
    std::memset(out, 0, sizeof(*out));
    return space_info(table, out) == XGR_S_OK;
}

bool AddUserWithXuid(const char* xuid_override, XTaskQueueHandle queue,
                     XUserHandle* out) {
    SetEnvVar("BLACKWALL_USER_XUID", xuid_override);
    XAsyncBlock async{};
    async.queue = queue;
    const XGameResult hr = XUserAddAsync(XUserAddOptions_AddDefaultUserSilently, &async);
    const bool ok = hr == XGR_S_OK && XUserAddResult(&async, out) == XGR_S_OK && *out != nullptr;
    // The handle is created on the queue's worker, so the hook stays set until
    // the result is in hand.
    SetEnvVar("BLACKWALL_USER_XUID", nullptr);
    return ok;
}

bool OpenProvider(XUserHandle user, const char* config_id,
                  XGameSaveProviderHandle* provider) {
    return XGameSaveInitializeProvider(user, config_id, false, provider) == XGR_S_OK &&
           *provider != nullptr;
}

bool SubmitBlob(XGameSaveContainerHandle container, const char* name, const std::string& bytes) {
    XGameSaveUpdateHandle update = nullptr;
    if (XGameSaveCreateUpdate(container, nullptr, &update) != XGR_S_OK || !update) {
        return false;
    }
    XGameResult hr = XGameSaveSubmitBlobWrite(
        update, name, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    if (hr == XGR_S_OK) {
        hr = XGameSaveSubmitUpdate(update);
    }
    XGameSaveCloseUpdate(update);
    return hr == XGR_S_OK;
}

bool ReadBlob(XGameSaveContainerHandle container, const std::string& name, std::string* out) {
    const char* names[] = {name.c_str()};
    uint32_t count = 1;
    std::vector<uint8_t> buffer(sizeof(XGameSaveBlob) + name.size() + 1 + 4096, 0);
    auto* blob = reinterpret_cast<XGameSaveBlob*>(buffer.data());
    if (XGameSaveReadBlobData(container, names, &count, buffer.size(), blob) != XGR_S_OK) {
        return false;
    }
    if (count != 1 || blob[0].info.name == nullptr || name != blob[0].info.name) {
        return false;
    }
    out->assign(reinterpret_cast<const char*>(blob[0].data), blob[0].info.size);
    return true;
}

bool BlobMissing(XGameSaveContainerHandle container, const std::string& name) {
    const char* names[] = {name.c_str()};
    uint32_t count = 1;
    std::vector<uint8_t> buffer(sizeof(XGameSaveBlob) + name.size() + 64, 0);
    auto* blob = reinterpret_cast<XGameSaveBlob*>(buffer.data());
    return XGameSaveReadBlobData(container, names, &count, buffer.size(), blob) ==
           XGR_E_GS_BLOB_NOT_FOUND;
}

std::vector<std::string> ListBlobs(XGameSaveContainerHandle container) {
    struct Ctx {
        std::vector<std::string>* out;
    };
    std::vector<std::string> names;
    Ctx ctx{&names};
    const XGameResult hr = XGameSaveEnumerateBlobInfo(
        container, &ctx,
        [](const XGameSaveBlobInfo* info, void* raw) -> bool {
            auto* c = static_cast<Ctx*>(raw);
            c->out->push_back(info->name ? info->name : "");
            return true;
        });
    if (hr != XGR_S_OK) {
        return {};
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::vector<std::string> ListContainers(XGameSaveProviderHandle provider) {
    struct Ctx {
        std::vector<std::string>* out;
    };
    std::vector<std::string> names;
    Ctx ctx{&names};
    const XGameResult hr = XGameSaveEnumerateContainerInfo(
        provider, &ctx,
        [](const XGameSaveContainerInfo* info, void* raw) -> bool {
            auto* c = static_cast<Ctx*>(raw);
            c->out->push_back(info->name ? info->name : "");
            return true;
        });
    if (hr != XGR_S_OK) {
        return {};
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool ContainerKnown(XGameSaveProviderHandle provider, const std::string& container) {
    struct Ctx {
        bool found;
    } ctx{false};
    const XGameResult hr = XGameSaveGetContainerInfo(
        provider, container.c_str(), &ctx,
        [](const XGameSaveContainerInfo* /*info*/, void* raw) -> bool {
            static_cast<Ctx*>(raw)->found = true;
            return true;
        });
    return hr == XGR_S_OK && ctx.found;
}

bool ShimSavesUsePerUserRoots(const fs::path& sandbox, XTaskQueueHandle queue) {
    const fs::path local = sandbox / "localappdata";
    const fs::path temp = sandbox / "temp";
    std::error_code ec;
    fs::create_directories(local, ec);
    fs::create_directories(temp, ec);
    SetEnvVar("LOCALAPPDATA", local.string().c_str());
    SetEnvVar("TEMP", temp.string().c_str());
    SetEnvVar("TMP", temp.string().c_str());
    SetEnvVar("BLACKWALL_SAVE_ROOT", nullptr);

    const char* config = "00000000-0000-0000-0000-00005ca00623";
    // The legacy save sits in the old temp location with no user folder.
    const fs::path legacy_save = temp / "blackwall_saves" / config;
    PlantFile(legacy_save / "slot_0" / "profile.dat", "legacy-profile");

    XUserHandle user_a = nullptr;
    XUserHandle user_b = nullptr;
    CHECK(AddUserWithXuid(nullptr, queue, &user_a));
    CHECK(AddUserWithXuid("0x00090000005ca002", queue, &user_b));
    uint64_t xuid_a = 0;
    uint64_t xuid_b = 0;
    CHECK(XUserGetId(user_a, &xuid_a) == XGR_S_OK);
    CHECK(XUserGetId(user_b, &xuid_b) == XGR_S_OK);
    CHECK(xuid_a == blackwall::kDefaultSaveUserXuid);
    CHECK(xuid_b == 0x00090000005CA002ull);
    CHECK(xuid_a != xuid_b);
    CHECK(XUserCompare(user_a, user_b) != 0);

    const fs::path root_a = local / "Blackwall" / "saves" / "00090000005ca001" / config;
    const fs::path root_b = local / "Blackwall" / "saves" / "00090000005ca002" / config;
    CHECK(!SamePath(root_a, root_b));
    const fs::path marker_a = fs::path(root_a.string() + blackwall::kSaveMigrationMarkerSuffix);

    // First open of the default signed-in user copies the legacy tree once.
    XGameSaveProviderHandle provider_a = nullptr;
    CHECK(OpenProvider(user_a, config, &provider_a));
    std::string text;
    CHECK(ReadFileText(root_a / "slot_0" / "profile.dat", &text) && text == "legacy-profile");
    CHECK(fs::exists(marker_a));
    // Copy only: the old temp tree is untouched.
    CHECK(ReadFileText(legacy_save / "slot_0" / "profile.dat", &text) && text == "legacy-profile");

    // Second open with the marker present copies nothing new.
    PlantFile(legacy_save / "slot_0" / "second.dat", "second-legacy");
    XGameSaveCloseProvider(provider_a);
    provider_a = nullptr;
    CHECK(OpenProvider(user_a, config, &provider_a));
    CHECK(!fs::exists(root_a / "slot_0" / "second.dat"));
    CHECK(fs::exists(legacy_save / "slot_0" / "second.dat"));

    XGameSaveContainerHandle container_a = nullptr;
    CHECK(XGameSaveCreateContainer(provider_a, "slot_0", &container_a) == XGR_S_OK);
    std::vector<std::string> blobs_a = ListBlobs(container_a);
    CHECK(blobs_a.size() == 1u && blobs_a[0] == "profile.dat");
    CHECK(SubmitBlob(container_a, "user_a.dat", "user-a-save"));

    // The second user gets its own root and no legacy copy (the legacy tree
    // had no user folder), and cannot see the first user's container.
    XGameSaveProviderHandle provider_b = nullptr;
    CHECK(OpenProvider(user_b, config, &provider_b));
    CHECK(fs::is_directory(root_b));
    CHECK(!fs::exists(root_b / "slot_0" / "profile.dat"));
    CHECK(!ContainerKnown(provider_b, "slot_0"));
    CHECK(ListContainers(provider_b).empty());

    XGameSaveContainerHandle container_b = nullptr;
    CHECK(XGameSaveCreateContainer(provider_b, "slot_0", &container_b) == XGR_S_OK);
    CHECK(ListBlobs(container_b).empty());
    CHECK(BlobMissing(container_b, "user_a.dat"));
    CHECK(BlobMissing(container_b, "profile.dat"));

    // Both users write the same blob name; each reads back its own bytes.
    CHECK(SubmitBlob(container_b, "user_a.dat", "user-b-save"));
    CHECK(ReadBlob(container_b, "user_a.dat", &text) && text == "user-b-save");
    CHECK(ReadBlob(container_a, "user_a.dat", &text) && text == "user-a-save");
    CHECK(ReadBlob(container_a, "profile.dat", &text) && text == "legacy-profile");
    CHECK(fs::exists(root_a / "slot_0" / "user_a.dat"));
    CHECK(fs::exists(root_b / "slot_0" / "user_a.dat"));

    // The save quota reads the real folder and the plain-files API agrees.
    int64_t quota_a = 0;
    int64_t quota_files_a = 0;
    CHECK(XGameSaveGetRemainingQuota(provider_a, &quota_a) == XGR_S_OK);
    CHECK(XGameSaveFilesGetRemainingQuota(user_a, config, &quota_files_a) == XGR_S_OK);
    CHECK(quota_a == quota_files_a);
    const uint64_t used_a = static_cast<uint64_t>(fs::file_size(root_a / "slot_0" / "profile.dat")) +
                            static_cast<uint64_t>(fs::file_size(root_a / "slot_0" / "user_a.dat"));
    CHECK(quota_a == static_cast<int64_t>(blackwall::kDefaultSaveQuotaBytes - used_a));
    // No host volume clamp applies here: the sandbox volume has far more than
    // the 256 MiB quota free.
    CHECK(quota_a > 0);

    XGameSaveCloseContainer(container_b);
    XGameSaveCloseProvider(provider_b);
    XGameSaveCloseContainer(container_a);
    XGameSaveCloseProvider(provider_a);
    XUserCloseHandle(user_b);
    XUserCloseHandle(user_a);
    return true;
}

bool ShimPlsReadsFilesystem(const fs::path& sandbox) {
    // Explicit BLACKWALL_SAVE_ROOT keeps the old <root>\pls layout.
    const fs::path explicit_root = sandbox / "explicit_saves";
    SetEnvVar("BLACKWALL_SAVE_ROOT", explicit_root.string().c_str());
    void* pls = nullptr;
    CHECK(QueryApiImpl(&kApiStorage, &kIidStorage2026, &pls) == XGR_S_OK && pls != nullptr);
    std::string pls_path;
    CHECK(PlsPathString(pls, &pls_path));
    CHECK(SamePath(fs::path(pls_path), explicit_root / "pls"));
    CHECK(fs::is_directory(pls_path));

    SpaceInfo before{};
    CHECK(PlsSpace(pls, &before));
    CHECK(before.usedBytes == 0u);
    CHECK(before.totalBytes > 0u);
    // Not the old fixed 2 GiB / zero-used answer.
    CHECK(!(before.totalBytes == 2ull * 1024ull * 1024ull * 1024ull &&
            before.usedBytes == 0u));

    PlantFile(fs::path(pls_path) / "pls.bin", std::string(5120, 'x'));
    SpaceInfo after{};
    CHECK(PlsSpace(pls, &after));
    CHECK(after.usedBytes == 5120u);
    CHECK(after.usedBytes != before.usedBytes);
    CHECK(after.totalBytes == before.totalBytes);
    auto release = LoadVtableSlot<FnRelease>(pls, 2 * sizeof(void*));
    CHECK(release != nullptr);
    release(pls);

    // Default layout: the PLS folder is per default signed-in user under the
    // local application data root and migrates the legacy temp tree once.
    SetEnvVar("BLACKWALL_SAVE_ROOT", nullptr);
    const fs::path legacy_pls = sandbox / "temp" / "blackwall_pls";
    PlantFile(legacy_pls / "legacy_scratch.bin", "legacy-pls-data");

    void* pls_default = nullptr;
    CHECK(QueryApiImpl(&kApiStorage, &kIidStorage2026, &pls_default) == XGR_S_OK &&
          pls_default != nullptr);
    std::string default_path;
    CHECK(PlsPathString(pls_default, &default_path));
    const fs::path expected_pls =
        sandbox / "localappdata" / "Blackwall" / "pls" / "00090000005ca001";
    CHECK(SamePath(fs::path(default_path), expected_pls));
    std::string text;
    CHECK(ReadFileText(expected_pls / "legacy_scratch.bin", &text) &&
          text == "legacy-pls-data");
    CHECK(ReadFileText(legacy_pls / "legacy_scratch.bin", &text) &&
          text == "legacy-pls-data");
    CHECK(fs::exists(fs::path(expected_pls.string() + blackwall::kSaveMigrationMarkerSuffix)));

    SpaceInfo migrated{};
    CHECK(PlsSpace(pls_default, &migrated));
    CHECK(migrated.usedBytes >= 15u);

    // A later query on the same root copies nothing new from the legacy tree.
    PlantFile(legacy_pls / "later.bin", "later-pls");
    SpaceInfo repeated{};
    CHECK(PlsSpace(pls_default, &repeated));
    CHECK(!fs::exists(expected_pls / "later.bin"));
    CHECK(repeated.usedBytes == migrated.usedBytes);
    CHECK(release != nullptr);
    release(pls_default);
    return true;
}


// Issue #1151: a title write through the Win32 file APIs under the package root
// lands in the per-user save root and is journaled, a read of an existing save
// keeps the current translation, and a non-writable root or a malformed path
// leaves the open unchanged and counts a refusal.
bool Win32WriteRedirect(const fs::path& sandbox) {
#if defined(_WIN32)
    const fs::path local = sandbox / "redirect_local";
    const fs::path package = sandbox / "redirect_pkg";
    std::error_code ec;
    fs::create_directories(local, ec);
    fs::create_directories(package / "Saves", ec);
    if (ec) {
        return false;
    }

    SetEnvVar("BLACKWALL_SAVE_ROOT", nullptr);
    SetEnvVar("LOCALAPPDATA", local.string().c_str());
    SetEnvVar("BLACKWALL_USER_XUID", "0x00090000005ca002");
    SetEnvVar("BLACKWALL_TITLE_ID", "0x11510001");
    SetEnvVar("BLACKWALL_PACKAGE_ROOT", package.string().c_str());
    SetEnvVar("BLACKWALL_WIN32_WRITE_SAVE_ROOT", "1");
    blackwall::hle::UnmountAll();
    blackwall::hle::MountDriveAt('Q', package.wstring());
    blackwall::ResetSaveJournal();

    using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD,
                                           DWORD, HANDLE);
    using WriteFileFn = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
    using CloseHandleFn = BOOL(WINAPI*)(HANDLE);
    auto create_w = reinterpret_cast<CreateFileWFn>(
        blackwall::hle::LookupOverride("kernel32.dll", "CreateFileW", false, 0));
    auto write_f = reinterpret_cast<WriteFileFn>(
        blackwall::hle::LookupOverride("kernel32.dll", "WriteFile", false, 0));
    auto close_f = reinterpret_cast<CloseHandleFn>(
        blackwall::hle::LookupOverride("kernel32.dll", "CloseHandle", false, 0));
    CHECK(create_w != nullptr);
    CHECK(write_f != nullptr);
    CHECK(close_f != nullptr);
    if (!create_w || !write_f || !close_f) {
        return false;
    }

    const fs::path save_root = local / "Blackwall" / "saves" / "00090000005ca002" / "0x11510001";
    const fs::path redirected = save_root / "Saves" / "slot1.dat";
    const fs::path journal_path = save_root / blackwall::kSaveIoJournalFileName;

    // A write open through a mounted package root lands under the save root.
    HANDLE handle = create_w(L"Q:\\Saves\\slot1.dat", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(handle != INVALID_HANDLE_VALUE);
    CHECK(fs::exists(redirected));
    CHECK(!fs::exists(package / "Saves" / "slot1.dat"));
    const std::string payload = "redirected-bytes";
    DWORD written = 0;
    CHECK(write_f(handle, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr));
    CHECK(written == payload.size());
    CHECK(close_f(handle));
    std::string readback;
    CHECK(ReadFileText(redirected, &readback) && readback == payload);

    // The journal records the open, the write and the close of that handle.
    std::vector<blackwall::SaveIoJournalRecord> records;
    CHECK(blackwall::ReadSaveIoJournalFile(journal_path, &records));
    CHECK(records.size() == 3u);
    if (records.size() == 3u) {
        CHECK(records[0].kind == blackwall::SaveIoJournalKind::kOpen);
        CHECK(records[0].name == "Saves/slot1.dat");
        CHECK(records[0].access == GENERIC_WRITE);
        CHECK(records[0].disposition == CREATE_ALWAYS);
        CHECK(records[1].kind == blackwall::SaveIoJournalKind::kWrite);
        CHECK(records[1].name == "Saves/slot1.dat");
        CHECK(records[1].bytes == payload.size());
        CHECK(records[2].kind == blackwall::SaveIoJournalKind::kClose);
        CHECK(records[2].name == "Saves/slot1.dat");
    }
    blackwall::SaveJournalStats stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_redirected == 1u);
    CHECK(stats.io_writes == 1u);
    CHECK(stats.io_closes == 1u);
    CHECK(stats.io_refused == 0u);

    // A read-only open of an existing save keeps the current translation.
    PlantFile(package / "Saves" / "existing.dat", "read-back");
    HANDLE read_handle = create_w(L"Q:\\Saves\\existing.dat", GENERIC_READ, FILE_SHARE_READ,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(read_handle != INVALID_HANDLE_VALUE);
    CHECK(close_f(read_handle));
    CHECK(fs::exists(package / "Saves" / "existing.dat"));
    CHECK(!fs::exists(save_root / "Saves" / "existing.dat"));
    CHECK(blackwall::ReadSaveIoJournalFile(journal_path, &records));
    CHECK(records.size() == 3u);
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_redirected == 1u);
    CHECK(stats.io_refused == 0u);

    // A non-writable save root refuses the redirect and leaves the open on the
    // current translation.
    const fs::path blocked_root = sandbox / "redirect_blocked_root";
    PlantFile(blocked_root, "not-a-directory");
    SetEnvVar("BLACKWALL_SAVE_ROOT", blocked_root.string().c_str());
    HANDLE refused_handle = create_w(L"Q:\\Saves\\refused.dat", GENERIC_WRITE, 0, nullptr,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(refused_handle != INVALID_HANDLE_VALUE);
    if (refused_handle != INVALID_HANDLE_VALUE) {
        CHECK(close_f(refused_handle));
    }
    CHECK(fs::exists(package / "Saves" / "refused.dat"));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_refused == 1u);
    CHECK(stats.io_redirected == 1u);
    SetEnvVar("BLACKWALL_SAVE_ROOT", nullptr);

    // A malformed tail refuses the redirect and leaves the open unchanged.
    HANDLE escape_handle = create_w(L"Q:\\..\\escape.dat", GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(escape_handle != INVALID_HANDLE_VALUE);
    if (escape_handle != INVALID_HANDLE_VALUE) {
        CHECK(close_f(escape_handle));
    }
    CHECK(fs::exists(sandbox / "escape.dat"));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_refused == 2u);
    CHECK(stats.io_redirected == 1u);

    // A tail segment ending in a space is malformed: Windows strips the
    // trailing space on resolution, so ".. " resolves as ".." and walks out
    // of the save root. The redirect refuses it, leaves the open on the
    // current translation and counts a refusal.
    HANDLE space_handle = create_w(L"Q:\\.. \\escape-sp.dat", GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (space_handle != INVALID_HANDLE_VALUE) {
        CHECK(close_f(space_handle));
    }
    CHECK(!fs::exists(save_root / "escape-sp.dat"));
    CHECK(!fs::exists(save_root / "Saves" / "escape-sp.dat"));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_refused == 3u);
    CHECK(stats.io_redirected == 1u);
    CHECK(blackwall::ReadSaveIoJournalFile(journal_path, &records));
    CHECK(records.size() == 3u);

    // The same for a tail segment ending in a dot: the trailing dot is
    // stripped on resolution, so the segment must be refused, not redirected.
    fs::create_directories(package / "Saves" / "dotsave", ec);
    HANDLE dot_handle = create_w(L"Q:\\Saves\\dotsave.\\slot-dot.dat", GENERIC_WRITE, 0,
                                 nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dot_handle != INVALID_HANDLE_VALUE) {
        CHECK(close_f(dot_handle));
    }
    CHECK(!fs::exists(save_root / "Saves" / "dotsave."));
    CHECK(!fs::exists(save_root / "Saves" / "dotsave"));
    CHECK(fs::exists(package / "Saves" / "dotsave" / "slot-dot.dat"));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_refused == 4u);
    CHECK(stats.io_redirected == 1u);
    CHECK(blackwall::ReadSaveIoJournalFile(journal_path, &records));
    CHECK(records.size() == 3u);

    // With the switch off every write keeps the current translation and moves
    // no counter.
    SetEnvVar("BLACKWALL_WIN32_WRITE_SAVE_ROOT", "0");
    HANDLE off_handle = create_w(L"Q:\\Saves\\off.dat", GENERIC_WRITE, 0, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(off_handle != INVALID_HANDLE_VALUE);
    if (off_handle != INVALID_HANDLE_VALUE) {
        CHECK(close_f(off_handle));
    }
    CHECK(fs::exists(package / "Saves" / "off.dat"));
    CHECK(!fs::exists(save_root / "Saves" / "off.dat"));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_redirected == 1u);
    CHECK(stats.io_refused == 4u);
    CHECK(stats.io_writes == 1u);
    CHECK(stats.io_closes == 1u);

    SetEnvVar("BLACKWALL_WIN32_WRITE_SAVE_ROOT", nullptr);
    SetEnvVar("BLACKWALL_PACKAGE_ROOT", nullptr);
    SetEnvVar("BLACKWALL_TITLE_ID", nullptr);
    SetEnvVar("BLACKWALL_USER_XUID", nullptr);
    blackwall::hle::UnmountAll();
    return true;
#else
    (void)sandbox;
    return true;
#endif
}

}  // namespace

int main() {
    const fs::path sandbox = fs::temp_directory_path() / "blackwall_test_save_roots";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    fs::create_directories(sandbox, ec);
    SetEnvVar("BLACKWALL_SAVE_ROOT", nullptr);
    SetEnvVar("BLACKWALL_USER_XUID", nullptr);
    SetEnvVar("BLACKWALL_SAVE_QUOTA_BYTES", nullptr);
    SetEnvVar("BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS", nullptr);

    RootResolution();
    DirectoryMeasurement(sandbox);
    MigrationCopiesOnce(sandbox);

    const fs::path local = sandbox / "localappdata";
    const fs::path temp = sandbox / "temp";
    fs::create_directories(local, ec);
    fs::create_directories(temp, ec);
    SetEnvVar("LOCALAPPDATA", local.string().c_str());
    SetEnvVar("TEMP", temp.string().c_str());
    SetEnvVar("TMP", temp.string().c_str());

    if (XGameRuntimeInitialize() != XGR_S_OK) {
        std::cerr << "[test_save_roots] FAILED: runtime init\n";
        return 1;
    }
    if (InitializeApiImplEx(19041, 10002, 0) != XGR_S_OK) {
        std::cerr << "[test_save_roots] FAILED: api impl init\n";
        return 1;
    }
    XTaskQueueHandle queue = nullptr;
    if (XTaskQueueCreate(XTaskQueueDispatchMode_ThreadPool,
                         XTaskQueueDispatchMode_Manual, &queue) != XGR_S_OK) {
        std::cerr << "[test_save_roots] FAILED: queue create\n";
        return 1;
    }

    ShimSavesUsePerUserRoots(sandbox, queue);
    ShimPlsReadsFilesystem(sandbox);
    Win32WriteRedirect(sandbox);

    XTaskQueueCloseHandle(queue);
    XGameRuntimeUninitialize();
    fs::remove_all(sandbox, ec);
    if (g_failures != 0) {
        std::cerr << "[test_save_roots] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_save_roots] all checks passed\n";
    return 0;
}
