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
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/bench/playability.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/run_evidence.h"
#include "blackwall/runtime/save_evidence.h"
#include "blackwall/runtime/save_journal.h"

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

// Issue #742: the save evidence producer. Armed by BLACKWALL_SAVE_EVIDENCE_OUT,
// the shim counts committed writes and read-backs in the process-shared page,
// the document is emitted, and a playability record folded from the live page
// passes save_present when a write was read back and a fresh provider reopened
// on the same root read it back byte for byte. A missing or truncated save
// fails the criterion.
bool SaveEvidenceRoundTrip(XUserHandle user, const fs::path& save_base,
                           const fs::path& sandbox) {
    namespace save_evidence = blackwall::save_evidence;
    using save_evidence::SaveEvidenceSnapshot;
    const char* config = "00000000-0000-0000-0000-00005ca00570";
    const fs::path document_path = sandbox / "save-evidence.json";
    SetEnvVar(save_evidence::kSaveEvidenceSwitchName, document_path.string().c_str());
    save_evidence::SaveEvidenceBeginRun();
    CHECK(save_evidence::SaveEvidenceArmed());

    const std::string profile = "v1 profile: level=1 hp=100";
    const std::string world = Repeated('W', 48);
    XGameSaveProviderHandle provider = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    XGameSaveContainerHandle container = nullptr;
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(SubmitBlobs(container, {{"profile.dat", profile}, {"world.dat", world}}) ==
          XGR_S_OK);

    // The two committed blobs are counted and no read-back has happened yet.
    const SaveEvidenceSnapshot after_write = save_evidence::SnapshotSaveEvidence();
    CHECK(after_write.present);
    CHECK(after_write.write_count == 2u);
    CHECK(after_write.bytes_written == profile.size() + world.size());
    CHECK(after_write.readback_count == 0u);
    CHECK(!after_write.readback_ok);
    CHECK(!after_write.restart_ok);
    CHECK(after_write.sequence == 3u);

    // Reading both blobs back in the same provider session passes the
    // read-back check and not the restart verdict.
    std::string read;
    CHECK(ReadBlob(container, "profile.dat", &read) && read == profile);
    CHECK(ReadBlob(container, "world.dat", &read) && read == world);
    const SaveEvidenceSnapshot after_read = save_evidence::SnapshotSaveEvidence();
    CHECK(after_read.readback_count == 2u);
    CHECK(after_read.readback_ok);
    CHECK(!after_read.restart_ok);
    CHECK(after_read.restart_scope == save_evidence::kSaveRestartScopeProcess);
    CHECK(after_read.sequence == 5u);
    CHECK(after_read.sequence > after_write.sequence);

    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;

    // A fresh provider on the same root reads both blobs back byte for byte.
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(ReadBlob(container, "profile.dat", &read) && read == profile);
    CHECK(ReadBlob(container, "world.dat", &read) && read == world);
    const SaveEvidenceSnapshot after_restart = save_evidence::SnapshotSaveEvidence();
    CHECK(after_restart.readback_count == 4u);
    CHECK(after_restart.readback_ok);
    CHECK(after_restart.restart_ok);
    CHECK(after_restart.restart_scope == save_evidence::kSaveRestartScopeProcess);
    CHECK(after_restart.sequence == 8u);
    CHECK(after_restart.sequence > after_read.sequence);

    // The key is generated and redacted: never the configuration id, never a
    // user path.
    const std::string expected_key =
        save_evidence::SaveEvidenceKeyForConfiguration(config);
    CHECK(after_restart.key == expected_key);
    CHECK(expected_key.rfind(save_evidence::kSaveEvidenceKeyPrefix, 0) == 0);
    CHECK(expected_key.size() ==
          std::string(save_evidence::kSaveEvidenceKeyPrefix).size() +
              save_evidence::kSaveEvidenceKeyHexDigits);
    for (size_t i = std::string(save_evidence::kSaveEvidenceKeyPrefix).size();
         i < expected_key.size(); ++i) {
        const char ch = expected_key[i];
        CHECK((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'));
    }

    // Emit the JSON document and check it parses with its schema.
    std::string error;
    CHECK(save_evidence::WriteSaveEvidenceDocument(document_path.string(), after_restart,
                                                   &error));
    std::ifstream document_file(document_path, std::ios::binary);
    CHECK(document_file.good());
    const std::string written((std::istreambuf_iterator<char>(document_file)),
                              std::istreambuf_iterator<char>());
    CHECK(written == save_evidence::FormatSaveEvidenceJson(after_restart) + "\n");
    CHECK(written.find("\"restart_scope\":\"process\"") != std::string::npos);
    CHECK(written.find(config) == std::string::npos);
    CHECK(written.find(save_base.string()) == std::string::npos);
    CHECK(written.find(sandbox.string()) == std::string::npos);
    blackwall::diag::Json save_doc;
    std::string parse_error;
    CHECK(blackwall::diag::Json::Parse(written, &save_doc, &parse_error));
    const blackwall::diag::Json* schema = save_doc.Find("schema");
    CHECK(schema != nullptr && schema->type == blackwall::diag::Json::Type::kString);
    CHECK(schema->text == save_evidence::kSaveEvidenceSchema);

    // The live accumulator folds the page into the playability record; the
    // verifier passes save_present and the whole record.
    const auto playability_record = [&]() {
        blackwall::RunEvidenceConfig record_config;
        record_config.title_id = "synthetic-save-round-trip";
        record_config.tier = blackwall::bench::PlayabilityTier::k60Fps;
        record_config.memory_budget_bytes = 8589934592ull;
        blackwall::RunEvidenceAccumulator accumulator(record_config);
        accumulator.MarkRunStart(0);
        accumulator.SetExitClass("clean");
        accumulator.SetInputPresent(true);
        accumulator.SetAudioPresent(true);
        accumulator.SampleMemoryBytes(128ull * 1024ull * 1024ull, 2048ull * 1024ull * 1024ull);
        for (int i = 0; i <= 3600; ++i) {
            accumulator.RecordPacerFrame(static_cast<int64_t>(i) * 1000000 / 60, true);
        }
        return accumulator.RecordJson();
    };
    const std::string record = playability_record();
    CHECK(record.find("\"save\":{") != std::string::npos);
    CHECK(record.find(config) == std::string::npos);
    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(record);
    CHECK(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    CHECK(verdict.passed());
    CHECK(verdict.missing_fields.empty());
    const blackwall::bench::PlayabilityCriterionResult* save_row =
        verdict.Find(blackwall::bench::PlayabilityCriterion::SavePresent);
    CHECK(save_row != nullptr && save_row->passed);

    // Truncate the saved blob on disk: a fresh run writes nothing and reads the
    // truncated bytes back, so save_present fails honestly.
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;
    const fs::path profile_path = save_base / config / "slot_0" / "profile.dat";
    {
        std::ofstream out(profile_path, std::ios::binary | std::ios::trunc);
        out.write(profile.data(), 4);
        CHECK(out.good());
    }
    save_evidence::SaveEvidenceBeginRun();
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(ReadBlob(container, "profile.dat", &read) && read == profile.substr(0, 4));
    const SaveEvidenceSnapshot truncated_snapshot = save_evidence::SnapshotSaveEvidence();
    CHECK(truncated_snapshot.present);
    CHECK(truncated_snapshot.write_count == 0u);
    CHECK(truncated_snapshot.readback_count == 1u);
    CHECK(!truncated_snapshot.readback_ok);
    CHECK(!truncated_snapshot.restart_ok);
    const blackwall::bench::PlayabilityVerdict truncated_verdict =
        blackwall::bench::VerifyPlayabilityEvidence(playability_record());
    CHECK(truncated_verdict.status == blackwall::bench::PlayabilityStatus::kCriteriaFailed);
    const blackwall::bench::PlayabilityCriterionResult* truncated_row =
        truncated_verdict.Find(blackwall::bench::PlayabilityCriterion::SavePresent);
    CHECK(truncated_row != nullptr && !truncated_row->passed);
    CHECK(truncated_row->detail.find("no written save was read back identically") !=
          std::string::npos);

    // A missing saved blob fails the same way.
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;
    std::error_code ec;
    fs::remove(profile_path, ec);
    CHECK(!ec);
    save_evidence::SaveEvidenceBeginRun();
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(!ReadBlob(container, "profile.dat", &read));
    const SaveEvidenceSnapshot missing_snapshot = save_evidence::SnapshotSaveEvidence();
    CHECK(missing_snapshot.present);
    CHECK(missing_snapshot.readback_count == 0u);
    CHECK(!missing_snapshot.readback_ok);
    CHECK(!missing_snapshot.restart_ok);
    const blackwall::bench::PlayabilityVerdict missing_verdict =
        blackwall::bench::VerifyPlayabilityEvidence(playability_record());
    CHECK(missing_verdict.status == blackwall::bench::PlayabilityStatus::kCriteriaFailed);
    const blackwall::bench::PlayabilityCriterionResult* missing_row =
        missing_verdict.Find(blackwall::bench::PlayabilityCriterion::SavePresent);
    CHECK(missing_row != nullptr && !missing_row->passed);

    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    SetEnvVar(save_evidence::kSaveEvidenceSwitchName, nullptr);
    return true;
}

// Issue #835: the save evidence ledger beside the save root. A blob committed
// in one simulated process is recorded in the ledger and a read-back in the
// next simulated process (a fresh page and session generation) reports
// restart_ok true with restart_scope cross_process; a truncated or malformed
// ledger is ignored and counted; and the ledger and the document carry no
// configuration id, title name or user path.
bool SaveEvidenceLedger(XUserHandle user, const fs::path& save_base,
                        const fs::path& sandbox) {
    namespace save_evidence = blackwall::save_evidence;
    using save_evidence::SaveEvidenceSnapshot;
    const char* config = "00000000-0000-0000-0000-00005ca00571";
    const fs::path ledger_path =
        save_base / (std::string(config) + save_evidence::kSaveLedgerFileSuffix);
    const fs::path document_path = sandbox / "save-evidence-ledger.json";
    SetEnvVar(save_evidence::kSaveEvidenceSwitchName, document_path.string().c_str());

    const std::string profile = "cross-process profile: level=3 hp=80";
    const std::string world = Repeated('L', 40);

    const auto read_file_text = [](const fs::path& path, std::string* out) {
        std::ifstream file(path, std::ios::binary);
        if (!file.good()) {
            return false;
        }
        *out = std::string((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
        return true;
    };

    // Process A: two blobs are committed and the ledger is written beside the
    // save root.
    save_evidence::SaveEvidenceBeginRun();
    CHECK(save_evidence::SaveEvidenceArmed());
    CHECK(!fs::exists(ledger_path));
    XGameSaveProviderHandle provider = nullptr;
    XGameSaveContainerHandle container = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    const SaveEvidenceSnapshot first_opened = save_evidence::SnapshotSaveEvidence();
    CHECK(first_opened.ledger_ignored == 0u);
    CHECK(first_opened.restart_scope == save_evidence::kSaveRestartScopeProcess);
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(SubmitBlobs(container, {{"profile.dat", profile}, {"world.dat", world}}) ==
          XGR_S_OK);
    const SaveEvidenceSnapshot after_write = save_evidence::SnapshotSaveEvidence();
    CHECK(after_write.write_count == 2u);
    CHECK(!after_write.restart_ok);
    CHECK(after_write.restart_scope == save_evidence::kSaveRestartScopeProcess);
    CHECK(fs::exists(ledger_path));
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;

    // The ledger holds only redacted ids, hashes, sizes and sequences: no
    // configuration id, name or path.
    std::string ledger_text;
    CHECK(read_file_text(ledger_path, &ledger_text));
    CHECK(ledger_text.rfind(save_evidence::kSaveLedgerHeader, 0) == 0);
    CHECK(ledger_text.find(config) == std::string::npos);
    CHECK(ledger_text.find(save_base.string()) == std::string::npos);
    CHECK(ledger_text.find(sandbox.string()) == std::string::npos);
    CHECK(ledger_text.find("profile.dat") == std::string::npos);
    CHECK(ledger_text.find("cross-process profile") == std::string::npos);
    {
        size_t line_count = 0;
        for (char ch : ledger_text) {
            if (ch == '\n') {
                ++line_count;
            }
        }
        CHECK(line_count == 3u);
    }

    // Process B: a fresh page (the run start of a new process) reads the
    // ledger when its provider opens and reads both blobs back. The ledger
    // entry was written by an earlier process, so the verdict is cross
    // process.
    save_evidence::SaveEvidenceBeginRun();
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    std::string read;
    CHECK(ReadBlob(container, "profile.dat", &read) && read == profile);
    CHECK(ReadBlob(container, "world.dat", &read) && read == world);
    const SaveEvidenceSnapshot second = save_evidence::SnapshotSaveEvidence();
    CHECK(second.present);
    CHECK(second.write_count == 0u);
    CHECK(second.readback_count == 2u);
    CHECK(second.readback_ok);
    CHECK(second.restart_ok);
    CHECK(second.restart_scope == save_evidence::kSaveRestartScopeCrossProcess);
    CHECK(second.ledger_ignored == 0u);
    const std::string second_document = save_evidence::FormatSaveEvidenceJson(second);
    CHECK(second_document.find("\"restart_ok\":true") != std::string::npos);
    CHECK(second_document.find("\"restart_scope\":\"cross_process\"") != std::string::npos);
    CHECK(second_document.find(config) == std::string::npos);
    CHECK(second_document.find(save_base.string()) == std::string::npos);
    CHECK(second_document.find(sandbox.string()) == std::string::npos);
    std::string error;
    CHECK(save_evidence::WriteSaveEvidenceDocument(document_path.string(), second, &error));
    std::string written;
    CHECK(read_file_text(document_path, &written));
    CHECK(written.find("\"restart_scope\":\"cross_process\"") != std::string::npos);
    CHECK(written.find(config) == std::string::npos);
    CHECK(written.find(save_base.string()) == std::string::npos);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;

    // Split the good ledger into its header and two entry lines.
    std::vector<std::string> lines;
    {
        size_t start = 0;
        while (start < ledger_text.size()) {
            const size_t newline = ledger_text.find('\n', start);
            if (newline == std::string::npos) {
                lines.push_back(ledger_text.substr(start));
                break;
            }
            lines.push_back(ledger_text.substr(start, newline - start));
            start = newline + 1;
        }
    }
    CHECK(lines.size() == 3u);

    // Valid prefix plus a truncated tail: the complete entry still matches and
    // the partial line is ignored and counted.
    PlantFile(ledger_path, lines[0] + "\n" + lines[1] + "\n" + lines[2].substr(0, 10));
    save_evidence::SaveEvidenceBeginRun();
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(ReadBlob(container, "profile.dat", &read));
    CHECK(ReadBlob(container, "world.dat", &read));
    const SaveEvidenceSnapshot prefix = save_evidence::SnapshotSaveEvidence();
    CHECK(prefix.readback_ok);
    CHECK(prefix.restart_ok);
    CHECK(prefix.restart_scope == save_evidence::kSaveRestartScopeCrossProcess);
    CHECK(prefix.ledger_ignored == 1u);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;

    // A ledger truncated inside its first entry line: nothing is trusted, the
    // partial line is ignored and counted, and no cross-process restart is
    // claimed.
    PlantFile(ledger_path, lines[0] + "\n" + lines[1].substr(0, 8));
    save_evidence::SaveEvidenceBeginRun();
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(ReadBlob(container, "profile.dat", &read));
    CHECK(ReadBlob(container, "world.dat", &read));
    const SaveEvidenceSnapshot truncated = save_evidence::SnapshotSaveEvidence();
    CHECK(!truncated.readback_ok);
    CHECK(!truncated.restart_ok);
    CHECK(truncated.restart_scope == save_evidence::kSaveRestartScopeProcess);
    CHECK(truncated.ledger_ignored == 1u);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;

    // A malformed header: the whole ledger is ignored and counted once, even
    // though a well-formed entry line follows it.
    PlantFile(ledger_path, std::string("not-a-ledger-header\n") + lines[1] + "\n");
    save_evidence::SaveEvidenceBeginRun();
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(ReadBlob(container, "profile.dat", &read));
    CHECK(ReadBlob(container, "world.dat", &read));
    const SaveEvidenceSnapshot malformed = save_evidence::SnapshotSaveEvidence();
    CHECK(!malformed.readback_ok);
    CHECK(!malformed.restart_ok);
    CHECK(malformed.restart_scope == save_evidence::kSaveRestartScopeProcess);
    CHECK(malformed.ledger_ignored == 1u);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;

    SetEnvVar(save_evidence::kSaveEvidenceSwitchName, nullptr);
    return true;
}

// Issue #849: a multi-blob update writes a journal in the container directory
// before its first replace and removes it after the last. An interruption
// between two replaces leaves the journal and the remaining staged blob for the
// next open to roll forward, an incomplete journal is rolled back, a malformed
// journal is refused and counted, and a clean update leaves no journal.
bool MultiBlobJournal(XUserHandle user, const fs::path& save_base) {
    const char* config = "00000000-0000-0000-0000-00005ca00572";
    const fs::path container_dir = save_base / config / "slot_0";
    const fs::path journal_path = container_dir / blackwall::kSaveJournalFileName;
    const std::string old_profile = "old-profile-A";
    const std::string old_world = "old-world-BB";
    const std::string new_profile = "new-profile-CCC";
    const std::string new_world = "new-world-DDDD";

    blackwall::ResetSaveJournal();
    const blackwall::SaveJournalStats initial = blackwall::SnapshotSaveJournal();
    CHECK(initial.replayed == 0u && initial.rolled_back == 0u && initial.refused == 0u);

    XGameSaveProviderHandle provider = nullptr;
    XGameSaveContainerHandle container = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    CHECK(SubmitBlobs(container, {{"profile.dat", old_profile},
                                  {"world.dat", old_world}}) == XGR_S_OK);
    CHECK(!fs::exists(journal_path));  // a clean update leaves no journal

    // Stop the update between the first and the second replace.
    SetEnvVar("BLACKWALL_SAVE_INTERRUPT_AFTER_PUBLISHED_BLOBS", "1");
    const XGameResult interrupted =
        SubmitBlobs(container, {{"profile.dat", new_profile},
                                {"world.dat", new_world}});
    SetEnvVar("BLACKWALL_SAVE_INTERRUPT_AFTER_PUBLISHED_BLOBS", nullptr);
    CHECK(interrupted == XGR_E_ABORT);

    // The journal exists with the ordered list, one staged blob is waiting,
    // and the journal is metadata: neither a blob, a blob count nor quota.
    CHECK(fs::exists(journal_path));
    CHECK(CountStagingFiles(container_dir) == 1u);
    std::string journal_text;
    {
        std::ifstream in(journal_path, std::ios::binary);
        CHECK(in.good());
        journal_text.assign((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
    }
    CHECK(journal_text.rfind(blackwall::kSaveJournalHeader, 0) == 0);
    CHECK(journal_text.find("count 2\n") != std::string::npos);
    CHECK(journal_text.find(save_base.string()) == std::string::npos);
    CHECK(journal_text.find(config) == std::string::npos);
    std::vector<BlobEntry> blobs;
    CHECK(EnumerateBlobs(container, &blobs));
    CHECK(blobs.size() == 2u);
    ContainerMeta info;
    CHECK(GetContainerMeta(provider, "slot_0", &info));
    CHECK(info.blob_count == 2u);
    CHECK(info.total_size == new_profile.size() + old_world.size());

    // The next open rolls the complete journal forward to the new state,
    // counted and logged once.
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;
    blackwall::ResetSaveJournal();
    CHECK(OpenProvider(user, config, &provider));
    blackwall::SaveJournalStats stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.replayed == 1u && stats.rolled_back == 0u && stats.refused == 0u);
    CHECK(!fs::exists(journal_path));
    CHECK(CountStagingFiles(container_dir) == 0u);
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);
    std::string read;
    CHECK(ReadBlob(container, "profile.dat", &read) && read == new_profile);
    CHECK(ReadBlob(container, "world.dat", &read) && read == new_world);
    // A further reopen finds no journal and counts nothing more.
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;
    CHECK(OpenProvider(user, config, &provider));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.replayed == 1u && stats.rolled_back == 0u && stats.refused == 0u);
    CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK);

    // A second container holds one committed blob for the roll-back and
    // refusal cases.
    const fs::path slot1_dir = save_base / config / "slot_1";
    const fs::path slot1_journal = slot1_dir / blackwall::kSaveJournalFileName;
    XGameSaveContainerHandle slot1 = nullptr;
    CHECK(XGameSaveCreateContainer(provider, "slot_1", &slot1) == XGR_S_OK);
    CHECK(SubmitBlobs(slot1, {{"journal-a.dat", "base-A"}}) == XGR_S_OK);
    CHECK(!fs::exists(slot1_journal));
    XGameSaveCloseContainer(slot1);
    XGameSaveCloseContainer(container);
    XGameSaveCloseProvider(provider);
    provider = nullptr;
    container = nullptr;

    // An incomplete journal (a torn write: a clean prefix of a real journal)
    // is rolled back on the next open: the committed blob stays and the
    // journal and staged debris are dropped.
    const std::string incomplete = journal_text.substr(0, journal_text.size() / 2);
    CHECK(incomplete.rfind(blackwall::kSaveJournalHeader, 0) == 0);
    CHECK(incomplete.find("\nend\n") == std::string::npos);
    PlantFile(slot1_journal, incomplete);
    PlantFile(slot1_dir / "journal-a.dat.bwsave-tmp41", "staged-not-published");
    blackwall::ResetSaveJournal();
    CHECK(OpenProvider(user, config, &provider));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.rolled_back == 1u && stats.replayed == 0u && stats.refused == 0u);
    CHECK(!fs::exists(slot1_journal));
    CHECK(CountStagingFiles(slot1_dir) == 0u);
    CHECK(XGameSaveCreateContainer(provider, "slot_1", &slot1) == XGR_S_OK);
    CHECK(ReadBlob(slot1, "journal-a.dat", &read) && read == "base-A");
    XGameSaveCloseContainer(slot1);
    slot1 = nullptr;
    XGameSaveCloseProvider(provider);
    provider = nullptr;

    // A malformed journal is refused and counted, and the committed blob is
    // left as it is.
    PlantFile(slot1_journal, "blackwall-save-journal v1\nupdate-id not-hex\n");
    PlantFile(slot1_dir / "journal-a.dat.bwsave-tmp42", "orphan-staged");
    blackwall::ResetSaveJournal();
    CHECK(OpenProvider(user, config, &provider));
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.refused == 1u && stats.replayed == 0u && stats.rolled_back == 0u);
    CHECK(!fs::exists(slot1_journal));
    CHECK(CountStagingFiles(slot1_dir) == 0u);
    CHECK(XGameSaveCreateContainer(provider, "slot_1", &slot1) == XGR_S_OK);
    CHECK(ReadBlob(slot1, "journal-a.dat", &read) && read == "base-A");

    // A complete journal planted while the provider is already open is
    // resolved by the container open, rolling a blob replace and a delete
    // forward.
    CHECK(SubmitBlobs(slot1, {{"journal-b.dat", "gone-B"}}) == XGR_S_OK);
    XGameSaveCloseContainer(slot1);
    slot1 = nullptr;
    blackwall::SaveJournal planted;
    planted.update_id = 0x849u;
    blackwall::SaveJournalBlob write_blob;
    write_blob.name = "journal-a.dat";
    write_blob.old_present = true;
    write_blob.old_hash = blackwall::SaveJournalHash("base-A", 6);
    write_blob.new_present = true;
    write_blob.new_hash = blackwall::SaveJournalHash("next-A", 6);
    planted.blobs.push_back(write_blob);
    blackwall::SaveJournalBlob delete_blob;
    delete_blob.name = "journal-b.dat";
    delete_blob.old_present = true;
    delete_blob.old_hash = blackwall::SaveJournalHash("gone-B", 6);
    delete_blob.new_present = false;
    planted.blobs.push_back(delete_blob);
    CHECK(blackwall::WriteSaveJournalFile(slot1_journal, planted));
    PlantFile(slot1_dir / "journal-a.dat.bwsave-tmp43", "next-A");
    blackwall::ResetSaveJournal();
    CHECK(XGameSaveCreateContainer(provider, "slot_1", &slot1) == XGR_S_OK);
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.replayed == 1u && stats.rolled_back == 0u && stats.refused == 0u);
    CHECK(!fs::exists(slot1_journal));
    CHECK(CountStagingFiles(slot1_dir) == 0u);
    CHECK(ReadBlob(slot1, "journal-a.dat", &read) && read == "next-A");
    CHECK(BlobMissing(slot1, "journal-b.dat"));

    XGameSaveCloseContainer(slot1);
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
    SetEnvVar("BLACKWALL_SAVE_INTERRUPT_AFTER_PUBLISHED_BLOBS", nullptr);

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

    // Issue #835: with the save evidence switch unset no ledger was written by
    // any of the runs above.
    {
        size_t ledger_files = 0;
        std::error_code walk_ec;
        for (const auto& entry : fs::recursive_directory_iterator(save_base, walk_ec)) {
            if (entry.is_regular_file(walk_ec) &&
                entry.path().filename().string().find(
                    blackwall::save_evidence::kSaveLedgerFileSuffix) != std::string::npos) {
                ++ledger_files;
            }
        }
        if (ledger_files != 0u) {
            std::cerr << "[test_xgamesave_persistence] FAILED: a save ledger exists with "
                         "the switch unset\n";
            return 1;
        }
    }

    SaveEvidenceRoundTrip(user, save_base, sandbox);
    SaveEvidenceLedger(user, save_base, sandbox);
    MultiBlobJournal(user, save_base);

    // Issue #849: no run left a journal file behind in any container.
    {
        size_t journal_files = 0;
        std::error_code walk_ec;
        for (const auto& entry : fs::recursive_directory_iterator(save_base, walk_ec)) {
            if (entry.is_regular_file(walk_ec) &&
                entry.path().filename().string() == blackwall::kSaveJournalFileName) {
                ++journal_files;
            }
        }
        if (journal_files != 0u) {
            std::cerr << "[test_xgamesave_persistence] FAILED: a save journal file was "
                         "left behind\n";
            return 1;
        }
    }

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
