// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// XGameSave persistence over the real local-disk containers: a blob overwrite
// leaves only the new bytes, the quota refuses an oversized update without
// touching the committed blobs, an update interrupted while staging leaves the
// previous complete save intact, staging debris is swept and never enumerated
// or charged, and a fresh provider reopened on the same root reads the blobs
// and their metadata back.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

// The GDK ABI header declares the console's anonymous struct/union forms,
// which MSVC warns about under its own extensions switch; this target is held
// to warnings-as-errors, so the warning is scoped to that include alone.
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable: 4201)
#  include "blackwall/gdk/xgameruntime_abi.h"
#  pragma warning(pop)
#else
#  include "blackwall/gdk/xgameruntime_abi.h"
#endif

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "[test_xgamesave_persistence] FAILED: " #cond         \
                      << " at line " << __LINE__ << "\n";                      \
            ++g_failures;                                                      \
            return false;                                                      \
        }                                                                      \
    } while (0)

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

constexpr const char* kStagingMarker = ".bwsave-tmp";
constexpr uint64_t kDefaultQuotaBytes = 256ull * 1024ull * 1024ull;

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

std::string Repeated(char c, size_t count) {
    return std::string(count, c);
}

XGameResult SubmitBlobs(XGameSaveContainerHandle container,
                        const std::vector<std::pair<std::string, std::string>>& blobs) {
    XGameSaveUpdateHandle update = nullptr;
    if (XGameSaveCreateUpdate(container, nullptr, &update) != XGR_S_OK || !update) {
        return XGR_E_FAIL;
    }
    XGameResult hr = XGR_S_OK;
    for (const auto& entry : blobs) {
        hr = XGameSaveSubmitBlobWrite(
            update, entry.first.c_str(),
            reinterpret_cast<const uint8_t*>(entry.second.data()),
            entry.second.size());
        if (hr != XGR_S_OK) {
            break;
        }
    }
    if (hr == XGR_S_OK) {
        hr = XGameSaveSubmitUpdate(update);
    }
    XGameSaveCloseUpdate(update);
    return hr;
}

XGameResult SubmitDelete(XGameSaveContainerHandle container, const std::string& name) {
    XGameSaveUpdateHandle update = nullptr;
    if (XGameSaveCreateUpdate(container, nullptr, &update) != XGR_S_OK || !update) {
        return XGR_E_FAIL;
    }
    XGameResult hr = XGameSaveSubmitBlobDelete(update, name.c_str());
    if (hr == XGR_S_OK) {
        hr = XGameSaveSubmitUpdate(update);
    }
    XGameSaveCloseUpdate(update);
    return hr;
}

XGameResult SubmitDeleteAndWrite(XGameSaveContainerHandle container,
                                 const std::string& delete_name,
                                 const std::string& write_name,
                                 const std::string& bytes) {
    XGameSaveUpdateHandle update = nullptr;
    if (XGameSaveCreateUpdate(container, nullptr, &update) != XGR_S_OK || !update) {
        return XGR_E_FAIL;
    }
    XGameResult hr = XGameSaveSubmitBlobDelete(update, delete_name.c_str());
    if (hr == XGR_S_OK) {
        hr = XGameSaveSubmitBlobWrite(
            update, write_name.c_str(),
            reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    }
    if (hr == XGR_S_OK) {
        hr = XGameSaveSubmitUpdate(update);
    }
    XGameSaveCloseUpdate(update);
    return hr;
}

bool ReadBlob(XGameSaveContainerHandle container, const std::string& name,
              std::string* out) {
    const char* names[] = {name.c_str()};
    uint32_t count = 1;
    std::vector<uint8_t> buffer(sizeof(XGameSaveBlob) + name.size() + 1 + 4096, 0);
    auto* blob = reinterpret_cast<XGameSaveBlob*>(buffer.data());
    if (XGameSaveReadBlobData(container, names, &count, buffer.size(), blob) !=
        XGR_S_OK) {
        return false;
    }
    if (count != 1 || blob[0].info.name == nullptr ||
        name != blob[0].info.name) {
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

struct BlobEntry {
    std::string name;
    uint32_t size = 0;
};

bool EnumerateBlobs(XGameSaveContainerHandle container,
                    std::vector<BlobEntry>* out) {
    struct Ctx {
        std::vector<BlobEntry>* out;
    } ctx{out};
    out->clear();
    const XGameResult hr = XGameSaveEnumerateBlobInfo(
        container, &ctx,
        [](const XGameSaveBlobInfo* info, void* raw) -> bool {
            auto* c = static_cast<Ctx*>(raw);
            c->out->push_back({info->name ? info->name : "", info->size});
            return true;
        });
    return hr == XGR_S_OK;
}

struct ContainerMeta {
    bool found = false;
    std::string name;
    uint32_t blob_count = 0;
    uint64_t total_size = 0;
};

bool GetContainerMeta(XGameSaveProviderHandle provider, const std::string& container,
                      ContainerMeta* meta) {
    struct Ctx {
        ContainerMeta* meta;
    } ctx{meta};
    const XGameResult hr = XGameSaveGetContainerInfo(
        provider, container.c_str(), &ctx,
        [](const XGameSaveContainerInfo* info, void* raw) -> bool {
            auto* c = static_cast<Ctx*>(raw);
            c->meta->found = true;
            c->meta->name = info->name ? info->name : "";
            c->meta->blob_count = info->blobCount;
            c->meta->total_size = info->totalSize;
            return true;
        });
    return hr == XGR_S_OK && meta->found;
}

std::vector<std::string> ListDirFiles(const fs::path& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
        return names;
    }
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            names.push_back(entry.path().filename().string());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

size_t CountStagingFiles(const fs::path& dir) {
    size_t count = 0;
    for (const std::string& name : ListDirFiles(dir)) {
        if (name.find(kStagingMarker) != std::string::npos) {
            ++count;
        }
    }
    return count;
}

// Plants a file directly in a container directory, as a crashed or corrupted
// writer would leave behind.
void PlantFile(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

bool OpenProvider(XUserHandle user, const char* config_id,
                  XGameSaveProviderHandle* provider) {
    return XGameSaveInitializeProvider(user, config_id, false, provider) ==
               XGR_S_OK &&
           *provider != nullptr;
}

// Writes, updates, reopens a fresh provider and reads back the blobs and the
// container and blob metadata.
bool RestartPersistence(XUserHandle user, const fs::path& save_base) {
    const char* config = "00000000-0000-0000-0000-00005ca00566";
    const fs::path container_dir = save_base / config / "slot_0";
    const std::string profile_v1 = "v1 profile: level=1 hp=100";
    const std::string profile_v2 = "v2 profile: level=7 hp=55 gold=240";
    const std::string world = Repeated('W', 48);
    const std::string meta = "slot=0;rev=2";

    XGameSaveProviderHandle provider = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    XGameSaveContainerHandle container = nullptr;
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);

    CHECK(SubmitBlobs(container, {{"profile.dat", profile_v1},
                                  {"world.dat", world}}) == XGR_S_OK);
    CHECK(SubmitBlobs(container, {{"profile.dat", profile_v2},
                                  {"meta.dat", meta}}) == XGR_S_OK);
    CHECK(CountStagingFiles(container_dir) == 0u);

    // Close everything and reopen a fresh provider on the same root.
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);

    // Metadata: the container carries three blobs and their total size.
    const uint64_t expected_total =
        static_cast<uint64_t>(profile_v2.size() + world.size() + meta.size());
    ContainerMeta info;
    CHECK(GetContainerMeta(provider, "slot_0", &info));
    CHECK(info.name == "slot_0");
    CHECK(info.blob_count == 3u);
    CHECK(info.total_size == expected_total);

    std::vector<BlobEntry> blobs;
    CHECK(EnumerateBlobs(container, &blobs));
    CHECK(blobs.size() == 3u);
    std::sort(blobs.begin(), blobs.end(),
              [](const BlobEntry& a, const BlobEntry& b) { return a.name < b.name; });
    CHECK(blobs[0].name == "meta.dat" && blobs[0].size == meta.size());
    CHECK(blobs[1].name == "profile.dat" && blobs[1].size == profile_v2.size());
    CHECK(blobs[2].name == "world.dat" && blobs[2].size == world.size());

    int64_t remaining = 0;
    CHECK(XGameSaveGetRemainingQuota(provider, &remaining) == XGR_S_OK);
    CHECK(remaining == static_cast<int64_t>(kDefaultQuotaBytes - expected_total));

    // The overwritten blob reads back the second version, byte for byte.
    std::string read;
    CHECK(ReadBlob(container, "profile.dat", &read));
    CHECK(read == profile_v2);
    CHECK(ReadBlob(container, "world.dat", &read));
    CHECK(read == world);
    CHECK(ReadBlob(container, "meta.dat", &read));
    CHECK(read == meta);

    // A delete update persists across another restart.
    CHECK(SubmitDelete(container, "meta.dat") == XGR_S_OK);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(EnumerateBlobs(container, &blobs));
    CHECK(blobs.size() == 2u);
    CHECK(BlobMissing(container, "meta.dat"));
    CHECK(ReadBlob(container, "profile.dat", &read) && read == profile_v2);

    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    return true;
}

// The quota refuses an oversized update before anything is written or deleted,
// and the committed blobs survive every refusal.
bool QuotaEnforcement(XUserHandle user, const fs::path& save_base) {
    const char* config = "00000000-0000-0000-0000-00005ca00567";
    const fs::path container_dir = save_base / config / "slot_0";
    SetEnvVar("BLACKWALL_SAVE_QUOTA_BYTES", "128");

    XGameSaveProviderHandle provider = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    XGameSaveContainerHandle container = nullptr;
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);

    const std::string a100 = Repeated('A', 100);
    CHECK(SubmitBlobs(container, {{"a.dat", a100}}) == XGR_S_OK);
    int64_t remaining = -1;
    CHECK(XGameSaveGetRemainingQuota(provider, &remaining) == XGR_S_OK);
    CHECK(remaining == 28);

    // A new blob past the quota is refused and nothing changes.
    CHECK(SubmitBlobs(container, {{"b.dat", Repeated('B', 40)}}) ==
          XGR_E_GS_QUOTA_EXCEEDED);
    CHECK(CountStagingFiles(container_dir) == 0u);
    std::string read;
    CHECK(ReadBlob(container, "a.dat", &read) && read == a100);
    CHECK(BlobMissing(container, "b.dat"));

    // An overwrite that would grow past the quota is refused the same way.
    CHECK(SubmitBlobs(container, {{"a.dat", Repeated('C', 200)}}) ==
          XGR_E_GS_QUOTA_EXCEEDED);
    CHECK(ReadBlob(container, "a.dat", &read) && read == a100);

    // An update that fits exactly is accepted, and one byte more is refused.
    CHECK(SubmitBlobs(container, {{"a.dat", Repeated('D', 20)},
                                  {"b.dat", Repeated('E', 100)}}) == XGR_S_OK);
    CHECK(XGameSaveGetRemainingQuota(provider, &remaining) == XGR_S_OK);
    CHECK(remaining == 8);
    CHECK(SubmitBlobs(container, {{"c.dat", Repeated('F', 8)}}) == XGR_S_OK);
    CHECK(XGameSaveGetRemainingQuota(provider, &remaining) == XGR_S_OK);
    CHECK(remaining == 0);
    CHECK(SubmitBlobs(container, {{"over.dat", Repeated('G', 1)}}) ==
          XGR_E_GS_QUOTA_EXCEEDED);

    // At the ceiling a replace that shrinks the blob is still accepted.
    const std::string small = "tiny";
    CHECK(SubmitBlobs(container, {{"c.dat", small}}) == XGR_S_OK);
    CHECK(ReadBlob(container, "c.dat", &read) && read == small);
    CHECK(XGameSaveGetRemainingQuota(provider, &remaining) == XGR_S_OK);
    CHECK(remaining == 4);

    // A delete and a write in one update are weighed together: the bytes the
    // delete frees are available to that same update, and a refusal leaves
    // the blob the delete would have removed in place.
    const std::string b100 = Repeated('E', 100);
    CHECK(SubmitDeleteAndWrite(container, "b.dat", "d.dat", Repeated('H', 108)) ==
          XGR_E_GS_QUOTA_EXCEEDED);
    CHECK(ReadBlob(container, "b.dat", &read) && read == b100);
    CHECK(BlobMissing(container, "d.dat"));
    CHECK(SubmitDeleteAndWrite(container, "b.dat", "d.dat", Repeated('H', 100)) ==
          XGR_S_OK);
    CHECK(XGameSaveGetRemainingQuota(provider, &remaining) == XGR_S_OK);
    CHECK(remaining == 4);
    CHECK(BlobMissing(container, "b.dat"));
    CHECK(ReadBlob(container, "d.dat", &read) && read == Repeated('H', 100));

    std::vector<BlobEntry> blobs;
    CHECK(EnumerateBlobs(container, &blobs));
    CHECK(blobs.size() == 3u);
    ContainerMeta info;
    CHECK(GetContainerMeta(provider, "slot_0", &info));
    CHECK(info.blob_count == 3u);
    CHECK(info.total_size == 124ull);
    CHECK(CountStagingFiles(container_dir) == 0u);

    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    SetEnvVar("BLACKWALL_SAVE_QUOTA_BYTES", nullptr);
    return true;
}

// An update stopped during staging leaves the previous complete save intact;
// the debris it leaves is swept on the next open and was never counted.
bool MidWriteInterruption(XUserHandle user, const fs::path& save_base) {
    const char* config = "00000000-0000-0000-0000-00005ca00568";
    const fs::path container_dir = save_base / config / "slot_0";
    const std::string old_profile = "old-save-AAA";
    const std::string old_world = "old-world-data";
    const std::string new_profile = "new-save-BBB";
    const std::string new_world = "new-world-data";

    XGameSaveProviderHandle provider = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    XGameSaveContainerHandle container = nullptr;
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(SubmitBlobs(container, {{"profile.dat", old_profile},
                                  {"world.dat", old_world}}) == XGR_S_OK);
    int64_t quota_before = 0;
    CHECK(XGameSaveGetRemainingQuota(provider, &quota_before) == XGR_S_OK);
    const size_t files_before = ListDirFiles(container_dir).size();

    // Stop the update after the first blob is staged, before any replace.
    SetEnvVar("BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS", "1");
    const XGameResult interrupted =
        SubmitBlobs(container, {{"profile.dat", new_profile},
                                {"world.dat", new_world}});
    SetEnvVar("BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS", nullptr);
    CHECK(interrupted == XGR_E_ABORT);

    // Every committed blob still holds the previous version.
    std::string read;
    CHECK(ReadBlob(container, "profile.dat", &read) && read == old_profile);
    CHECK(ReadBlob(container, "world.dat", &read) && read == old_world);
    // The staging file the interruption left exists, but is not a blob.
    CHECK(CountStagingFiles(container_dir) == 1u);
    CHECK(ListDirFiles(container_dir).size() == files_before + 1u);
    std::vector<BlobEntry> blobs;
    CHECK(EnumerateBlobs(container, &blobs));
    CHECK(blobs.size() == 2u);
    ContainerMeta info;
    CHECK(GetContainerMeta(provider, "slot_0", &info));
    CHECK(info.blob_count == 2u);
    CHECK(info.total_size == old_profile.size() + old_world.size());
    int64_t quota_mid = 0;
    CHECK(XGameSaveGetRemainingQuota(provider, &quota_mid) == XGR_S_OK);
    CHECK(quota_mid == quota_before);

    // Restart: a fresh provider sweeps the debris and reads the old save.
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    CHECK(OpenProvider(user, config, &provider));
    CHECK(CountStagingFiles(container_dir) == 0u);
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(ReadBlob(container, "profile.dat", &read) && read == old_profile);
    CHECK(ReadBlob(container, "world.dat", &read) && read == old_world);
    int64_t quota_restarted = 0;
    CHECK(XGameSaveGetRemainingQuota(provider, &quota_restarted) == XGR_S_OK);
    CHECK(quota_restarted == quota_before);

    // The same update, allowed to finish, publishes both new blobs.
    CHECK(SubmitBlobs(container, {{"profile.dat", new_profile},
                                  {"world.dat", new_world}}) == XGR_S_OK);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(ReadBlob(container, "profile.dat", &read) && read == new_profile);
    CHECK(ReadBlob(container, "world.dat", &read) && read == new_world);

    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    return true;
}

// Leftover and corrupt staging files are swept, excluded from enumeration and
// from the quota, and never shadow the committed blob beside them.
bool CorruptStagingCleanup(XUserHandle user, const fs::path& save_base) {
    const char* config = "00000000-0000-0000-0000-00005ca00569";
    const fs::path container_dir = save_base / config / "slot_0";
    const std::string committed = "committed-bytes";

    XGameSaveProviderHandle provider = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    XGameSaveContainerHandle container = nullptr;
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(SubmitBlobs(container, {{"slot.dat", committed}}) == XGR_S_OK);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);

    // Debris a crash or a damaged disk could leave: a partial sibling of the
    // committed blob and a staging file with no destination at all.
    const fs::path partial = container_dir / "slot.dat.bwsave-tmp7";
    const fs::path orphan = container_dir / "orphan.bin.bwsave-tmp9";
    PlantFile(partial, Repeated('\x5A', 37));
    PlantFile(orphan, std::string("\0\1\2garbage", 10));

    CHECK(OpenProvider(user, config, &provider));
    // Opening the provider sweeps every container directory.
    CHECK(!fs::exists(partial));
    CHECK(!fs::exists(orphan));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);

    // The committed blob reads its own bytes, not the corrupt sibling.
    std::string read;
    CHECK(ReadBlob(container, "slot.dat", &read) && read == committed);
    std::vector<BlobEntry> blobs;
    CHECK(EnumerateBlobs(container, &blobs));
    CHECK(blobs.size() == 1u);
    CHECK(blobs[0].name == "slot.dat" && blobs[0].size == committed.size());
    ContainerMeta info;
    CHECK(GetContainerMeta(provider, "slot_0", &info));
    CHECK(info.blob_count == 1u);
    CHECK(info.total_size == committed.size());
    int64_t remaining = 0;
    CHECK(XGameSaveGetRemainingQuota(provider, &remaining) == XGR_S_OK);
    CHECK(remaining == static_cast<int64_t>(kDefaultQuotaBytes - committed.size()));

    // Debris planted while the provider is open is swept by the next update of
    // the same container and never shows up as a blob.
    const fs::path late = container_dir / "late.dat.bwsave-tmp3";
    PlantFile(late, Repeated('\x7F', 64));
    CHECK(EnumerateBlobs(container, &blobs));
    CHECK(blobs.size() == 1u);
    CHECK(SubmitBlobs(container, {{"slot.dat", "second-version"}}) == XGR_S_OK);
    CHECK(!fs::exists(late));
    CHECK(CountStagingFiles(container_dir) == 0u);
    CHECK(ReadBlob(container, "slot.dat", &read) && read == "second-version");

    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    return true;
}

}  // namespace

int main() {
    const fs::path sandbox =
        fs::temp_directory_path() / "blackwall_test_xgamesave_persistence";
    const fs::path save_base = sandbox / "saves";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    fs::create_directories(sandbox, ec);
    SetEnvVar("BLACKWALL_SAVE_ROOT", save_base.string().c_str());
    SetEnvVar("BLACKWALL_SAVE_QUOTA_BYTES", nullptr);
    SetEnvVar("BLACKWALL_SAVE_INTERRUPT_AFTER_STAGED_BLOBS", nullptr);

    if (XGameRuntimeInitialize() != XGR_S_OK) {
        std::cerr << "[test_xgamesave_persistence] FAILED: runtime init\n";
        return 1;
    }

    XTaskQueueHandle queue = nullptr;
    if (XTaskQueueCreate(XTaskQueueDispatchMode_ThreadPool,
                         XTaskQueueDispatchMode_Manual, &queue) != XGR_S_OK) {
        std::cerr << "[test_xgamesave_persistence] FAILED: queue create\n";
        return 1;
    }
    XAsyncBlock user_async{};
    user_async.queue = queue;
    XUserHandle user = nullptr;
    if (XUserAddAsync(XUserAddOptions_AddDefaultUserSilently, &user_async) !=
            XGR_S_OK ||
        XUserAddResult(&user_async, &user) != XGR_S_OK || !user) {
        std::cerr << "[test_xgamesave_persistence] FAILED: user add\n";
        XTaskQueueCloseHandle(queue);
        return 1;
    }

    RestartPersistence(user, save_base);
    QuotaEnforcement(user, save_base);
    MidWriteInterruption(user, save_base);
    CorruptStagingCleanup(user, save_base);

    XUserCloseHandle(user);
    XTaskQueueCloseHandle(queue);
    fs::remove_all(sandbox, ec);
    if (g_failures != 0) {
        std::cerr << "[test_xgamesave_persistence] " << g_failures
                  << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_xgamesave_persistence] all checks passed\n";
    return 0;
}
