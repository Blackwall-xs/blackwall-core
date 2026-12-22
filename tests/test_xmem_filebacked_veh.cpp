// F1 - file-backed XMem physical sections and the read-only dirty-page watch.
// Synthetic addresses and pages only; no game data.
//
// What is checked here:
//  * a store made with file-backed sections puts each 2 MiB cluster in a file
//    of its own, and frees the file when the cluster is trimmed;
//  * the pagefile-backed store makes no file and names its backing;
//  * a view of a physical page is protected read-only, a write to it is
//    answered by the exception handler and the bytes land in the frame;
//  * the frames a title wrote are reported once and only once, and a write
//    through a second view of the same frame is a write to that frame;
//  * nothing is watched, and no write faults, when the run did not ask for it.
#include "sx_check.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "blackwall/core/config.h"
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable: 4201)
#  include "blackwall/gdk/xgameruntime_abi.h"
#  pragma warning(pop)
#else
#  include "blackwall/gdk/xgameruntime_abi.h"
#endif
#include "blackwall/kernel/guest_virtual_query.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/kernel/xmem_mapping.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

using namespace blackwall;

constexpr uintptr_t kHintA = 0x0000015200000000ull;
constexpr uintptr_t kHintB = 0x0000015300000000ull;
constexpr uintptr_t kHintC = 0x0000015400000000ull;

#if defined(_WIN32)

bool FileExists(const std::string& path) {
    const DWORD attributes = GetFileAttributesA(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES;
}

uint64_t FileSize(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

std::string TestDirectory() {
    return std::string(BLACKWALL_BINARY_DIR) + "\\xmem_sections_test";
}

void SetTestEnv(const char* name, const char* value) {
    SetEnvironmentVariableA(name, value);
    _putenv_s(name, value ? value : "");
}

void ClearGuestXMemEnv() {
    SetTestEnv("BLACKWALL_XMEM_MAPPING", nullptr);
    SetTestEnv("BLACKWALL_XMEM_OPEN_HEAP", nullptr);
    SetTestEnv("BLACKWALL_XMEM_VEH_WATCH", nullptr);
    SetTestEnv("BLACKWALL_XMEM_FILEBACKED", nullptr);
    SetTestEnv("BLACKWALL_XMEM_SECTION_DIR", nullptr);
}

size_t CountSectionFiles(const std::string& directory) {
    WIN32_FIND_DATAA found{};
    const std::string pattern = directory + "\\blackwall-xmem-*.sec";
    HANDLE search = FindFirstFileA(pattern.c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) {
        return 0;
    }
    size_t count = 0;
    do {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ++count;
        }
    } while (FindNextFileA(search, &found));
    FindClose(search);
    return count;
}

uint64_t FirstSectionFileSize(const std::string& directory) {
    WIN32_FIND_DATAA found{};
    const std::string pattern = directory + "\\blackwall-xmem-*.sec";
    HANDLE search = FindFirstFileA(pattern.c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) {
        return 0;
    }
    const uint64_t size =
        (static_cast<uint64_t>(found.nFileSizeHigh) << 32) | found.nFileSizeLow;
    FindClose(search);
    return size;
}

XMEM_GUEST_SECTION_STATS GuestSectionStats() {
    XMEM_GUEST_SECTION_STATS stats{};
    SX_REQUIRE(BlackwallXMemGuestSectionStats(&stats) == XGR_S_OK);
    return stats;
}

constexpr uint32_t kGuestReserve64kFlags = 0x00002000u | 0x20400000u;

bool MakeAndEmptyDirectory(const std::string& directory) {
    CreateDirectoryA(directory.c_str(), nullptr);
    WIN32_FIND_DATAA found{};
    const std::string pattern = directory + "\\*";
    HANDLE search = FindFirstFileA(pattern.c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) {
        return true;
    }
    do {
        if (std::strcmp(found.cFileName, ".") == 0 || std::strcmp(found.cFileName, "..") == 0) {
            continue;
        }
        DeleteFileA((directory + "\\" + found.cFileName).c_str());
    } while (FindNextFileA(search, &found));
    FindClose(search);
    return true;
}

void FillPage(uint8_t* page, uint8_t seed) {
    for (size_t i = 0; i < kXMemPageBytes; ++i) {
        page[i] = static_cast<uint8_t>(seed + i * 7);
    }
}

// An exact-host-VA mapping needs a placeholder reservation at the address, so
// every test reserves the range it maps into with the allocator first.
bool ReserveAt(XMemVirtualAllocator& allocator, uintptr_t address, size_t bytes) {
    void* reserved = nullptr;
    const Status st = allocator.Reserve(reinterpret_cast<void*>(address), bytes,
                                       XMemPageSize::Page64KB, &reserved);
    return st.ok() && reinterpret_cast<uintptr_t>(reserved) == address;
}

// ---------------------------------------------------------------------------
// File-backed sections
// ---------------------------------------------------------------------------

void TestFileBackedSections() {
    const std::string directory = TestDirectory();
    SX_REQUIRE(MakeAndEmptyDirectory(directory));

    XMemSectionOptions options;
    options.file_backed_sections = true;
    options.directory = directory;
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull, options);
    SX_REQUIRE(store.ClusterCount() == 4);
    SX_REQUIRE(std::strcmp(store.SectionBackingName(), "file-backed") == 0);
    SX_REQUIRE(store.FileBackedSectionCount() == 0);  // no cluster has a section yet
    SX_REQUIRE(store.SectionPath(1).empty());

    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);
    SX_REQUIRE(ReserveAt(allocator, kHintA, kXMemPageBytes));
    // A whole 2 MiB cluster: PFN 0, the invalid frame, belongs to cluster 0 for
    // good, so cluster 0 is never trimmed and its file never goes.
    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocateCluster(pages).ok());
    SX_REQUIRE(pages.size() == kXMemClusterPages);
    const XMemPfn pfn = pages.front();
    SX_REQUIRE(allocator.Map(reinterpret_cast<void*>(kHintA), std::vector<XMemPfn>{pfn}).ok());

    // The section is a file of the cluster's own size, and the page's bytes are
    // the bytes the file holds: a write through the view is a write to the file.
    const std::string path = store.SectionPath(pfn);
    SX_REQUIRE(!path.empty());
    SX_REQUIRE(path.rfind(directory + "\\", 0) == 0);
    SX_REQUIRE(FileExists(path));
    SX_REQUIRE(FileSize(path) == kXMemClusterBytes);
    SX_REQUIRE(store.FileBackedSectionCount() == 1);

    auto* view = reinterpret_cast<uint8_t*>(kHintA);
    FillPage(view, 0x11);
    std::vector<uint8_t> readback(kXMemPageBytes, 0);
    SX_REQUIRE(store.CopyPageFromStore(pfn, readback.data(), readback.size()).ok());
    SX_REQUIRE(std::memcmp(readback.data(), view, kXMemPageBytes) == 0);

    // Trimming the cluster trims the file: the view goes, the last page of the
    // cluster returns to the store, the section is closed with it and the file
    // goes with the section.
    SX_REQUIRE(allocator.Unmap(reinterpret_cast<void*>(kHintA), kXMemPageBytes).ok());
    SX_REQUIRE(store.FreePages(pages).ok());
    SX_REQUIRE(store.FileBackedSectionCount() == 0);
    SX_REQUIRE(!FileExists(path));
}

void TestPagefileBackedIsTheDefault() {
    // Nothing set: the pagefile-backed section of the runner as it was.
    XMemSectionOptions options;
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull, options);
    SX_REQUIRE(std::strcmp(store.SectionBackingName(), "pagefile-backed") == 0);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);
    SX_REQUIRE(ReserveAt(allocator, kHintB, kXMemPageBytes));
    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(1, pages).ok());
    SX_REQUIRE(allocator.Map(reinterpret_cast<void*>(kHintB), pages).ok());
    SX_REQUIRE(store.SectionPath(pages.front()).empty());
    SX_REQUIRE(store.FileBackedSectionCount() == 0);
    SX_REQUIRE(allocator.Unmap(reinterpret_cast<void*>(kHintB), kXMemPageBytes).ok());
    SX_REQUIRE(store.FreePages(pages).ok());
}

void TestSectionOptionsFromEnvironment() {
    // The switches are read once per options object, and the default is the
    // pagefile-backed, unwatched backing.
    SetEnvironmentVariableA("BLACKWALL_XMEM_SECTION_DIR", nullptr);
    SetEnvironmentVariableA("BLACKWALL_XMEM_FILEBACKED", nullptr);
    SetEnvironmentVariableA("BLACKWALL_XMEM_VEH_WATCH", nullptr);
    XMemSectionOptions plain = XMemSectionOptionsFromEnvironment();
    SX_REQUIRE(!plain.file_backed_sections);
    SX_REQUIRE(plain.directory.empty());
    SX_REQUIRE(!plain.dirty_page_tracking);

    SetEnvironmentVariableA("BLACKWALL_XMEM_SECTION_DIR", TestDirectory().c_str());
    SetEnvironmentVariableA("BLACKWALL_XMEM_VEH_WATCH", "1");
    XMemSectionOptions on = XMemSectionOptionsFromEnvironment();
    SX_REQUIRE(on.file_backed_sections);  // a directory alone asks for it
    SX_REQUIRE(on.directory == TestDirectory());
    SX_REQUIRE(on.dirty_page_tracking);

    SetEnvironmentVariableA("BLACKWALL_XMEM_FILEBACKED", "0");
    XMemSectionOptions off = XMemSectionOptionsFromEnvironment();
    SX_REQUIRE(!off.file_backed_sections);
    SX_REQUIRE(off.directory.empty());

    SetEnvironmentVariableA("BLACKWALL_XMEM_SECTION_DIR", nullptr);
    SetEnvironmentVariableA("BLACKWALL_XMEM_FILEBACKED", nullptr);
    SetEnvironmentVariableA("BLACKWALL_XMEM_VEH_WATCH", nullptr);
}

// ---------------------------------------------------------------------------
// The read-only dirty-page watch
// ---------------------------------------------------------------------------

void TestDirtyPageWatch() {
    SX_REQUIRE(XMemDirtyPageWatch::Supported());
    const uint64_t faults_before = XMemDirtyPageWatch::Instance().HandledFaultCount();

    XMemSectionOptions options;
    options.dirty_page_tracking = true;
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull, options);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);

    void* reserved = nullptr;
    SX_REQUIRE(allocator.Reserve(reinterpret_cast<void*>(kHintC), 512 * 1024, XMemPageSize::Page64KB,
                                 &reserved).ok());
    SX_REQUIRE(reinterpret_cast<uintptr_t>(reserved) == kHintC);
    SX_REQUIRE(allocator.Commit(reserved, 256 * 1024, XMemPageSize::Page64KB).ok());

    // Every frame of the committed range is watched: sixteen host pages each.
    SX_REQUIRE(store.WatchedPageCount() == 4 * 16);

    // Nothing written: nothing dirty.
    std::vector<XMemPfn> dirty;
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.empty());

    // A write through the read-only view faults, the handler answers it, and
    // the bytes land where the title put them.
    auto* view = static_cast<uint8_t*>(reserved);
    FillPage(view + kXMemPageBytes, 0x40);
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    const XMemPfn written = dirty.front();
    SX_REQUIRE(store.IsAllocated(written));
    SX_REQUIRE(store.DirtyFaultCount() >= faults_before + 1);
    std::vector<uint8_t> readback(kXMemPageBytes, 0);
    SX_REQUIRE(store.CopyPageFromStore(written, readback.data(), readback.size()).ok());
    SX_REQUIRE(std::memcmp(readback.data(), view + kXMemPageBytes, kXMemPageBytes) == 0);

    // Reported once, then re-armed: the next ask has nothing.
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.empty());

    // A second write to the same frame, then a write to another frame.
    view[kXMemPageBytes * 2 + 5] ^= 0xFF;
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    view[kXMemPageBytes * 3 + 7] ^= 0xFF;
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.size() == 1);

    // A partial write inside one frame names that frame once, whatever the
    // number of host pages it touched.
    view[kXMemPageBytes * 3 + 100] ^= 0xFF;
    view[kXMemPageBytes * 3 + 9000] ^= 0xFF;
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.size() == 1);

    // The console aliases one physical page into as many addresses as it likes.
    // A write through the second view is a write to the same frame.
    SX_REQUIRE(ReserveAt(allocator, kHintB, kXMemPageBytes));
    std::vector<XMemPfn> alias_pages;
    SX_REQUIRE(store.AllocatePages(1, alias_pages).ok());
    const XMemPfn alias_pfn = alias_pages.front();
    SX_REQUIRE(store.MapPageAtIdentity(alias_pfn, reinterpret_cast<void*>(kHintB)).ok());
    auto* alias_view = reinterpret_cast<uint8_t*>(kHintB);
    FillPage(alias_view, 0x77);
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.size() == 1);
    SX_REQUIRE(dirty.front() == alias_pfn);
    std::vector<uint8_t> alias_readback(kXMemPageBytes, 0);
    SX_REQUIRE(store.CopyPageFromStore(alias_pfn, alias_readback.data(), alias_readback.size()).ok());
    SX_REQUIRE(std::memcmp(alias_readback.data(), alias_view, kXMemPageBytes) == 0);
    SX_REQUIRE(store.TakeDirtyPages(dirty).ok());
    SX_REQUIRE(dirty.empty());

    // Letting the view go takes its pages out of the watch; the frame stays
    // allocated and its contents stay in the store.
    store.ForgetDirtyWatch(reinterpret_cast<void*>(kHintB), kXMemPageBytes);
    // The alias view is not one the allocator bound, so it is dropped with the
    // host's own call; its placeholder reservation goes with the process.
    SX_REQUIRE(UnmapViewOfFile(reinterpret_cast<void*>(kHintB)) != FALSE);
    SX_REQUIRE(store.WatchedPageCount() == 4 * 16);
    SX_REQUIRE(allocator.Unmap(reinterpret_cast<void*>(kHintC), 256 * 1024).ok());
    SX_REQUIRE(store.WatchedPageCount() == 0);
    SX_REQUIRE(store.FreePages(alias_pages).ok());
}

// ---------------------------------------------------------------------------
// Issue #1013: the watch's overlapping refcounts, the protection a handled
// fault restores, a refused protection, and the batched permission epoch
// ---------------------------------------------------------------------------

constexpr size_t kWatchPage = 4096;

DWORD ProtectionOf(const void* page) {
    MEMORY_BASIC_INFORMATION info{};
    const SIZE_T queried = VirtualQuery(page, &info, sizeof(info));
    SX_REQUIRE(queried == sizeof(info));
    return info.Protect;
}

// Writes one byte to `address` and reports whether the host raised an access
// violation. Kept in a function of its own: a function that holds __try may
// not also hold an object that needs unwinding.
bool WriteRaisesFault(void* address, uint8_t value) {
    __try {
        *static_cast<volatile uint8_t*>(address) = value;
        return false;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return true;
    }
}

void TestWatchOverlapRefcounting() {
    SX_REQUIRE(XMemDirtyPageWatch::Supported());
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const size_t pages_before = watch.WatchedPageCount();
    const uint64_t faults_before = watch.HandledFaultCount();
    const uint64_t token_first = 0x0000000010130001ull;
    const uint64_t token_second = 0x0000000010130002ull;

    auto* block = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 2 * kWatchPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    SX_REQUIRE(block != nullptr);

    // The first watch covers both pages; the second overlaps the page the
    // first already holds.
    SX_REQUIRE(watch.Watch(block, 2 * kWatchPage, token_first, 4).ok());
    SX_REQUIRE(watch.WatchedPageCount() == pages_before + 2);
    SX_REQUIRE(watch.Watch(block + kWatchPage, kWatchPage, token_second, 9).ok());
    // One entry per host page, not one per watch: the overlap shares the entry
    // and keeps the first watch's token and index.
    SX_REQUIRE(watch.WatchedPageCount() == pages_before + 2);
    SX_REQUIRE(watch.WatchedPageCountFor(token_first) == 2);
    SX_REQUIRE(watch.WatchedPageCountFor(token_second) == 0);

    // Dropping the overlapping watch leaves the page armed under the first.
    watch.Unwatch(block + kWatchPage, kWatchPage);
    SX_REQUIRE(watch.WatchedPageCount() == pages_before + 2);
    SX_REQUIRE(ProtectionOf(block + kWatchPage) == PAGE_READONLY);

    // A write still faults, is handled, and reports the first watch's index.
    block[kWatchPage] = 0x5A;
    SX_REQUIRE(block[kWatchPage] == 0x5A);
    SX_REQUIRE(watch.HandledFaultCount() == faults_before + 1);
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token_first, dirty).ok());
    SX_REQUIRE(dirty.size() == 1 && dirty[0] == 4);

    // The final unwatch releases both pages and puts their own protection back.
    watch.Unwatch(block, 2 * kWatchPage);
    SX_REQUIRE(watch.WatchedPageCount() == pages_before);
    SX_REQUIRE(ProtectionOf(block) == PAGE_READWRITE);
    SX_REQUIRE(ProtectionOf(block + kWatchPage) == PAGE_READWRITE);

    // A failed overlapping watch leaves no holder behind: the page it covered
    // is still held exactly once, so one unwatch releases it.
    void* pair = VirtualAlloc(nullptr, 2 * kWatchPage, MEM_RESERVE, PAGE_NOACCESS);
    SX_REQUIRE(pair != nullptr);
    SX_REQUIRE(VirtualAlloc(pair, kWatchPage, MEM_COMMIT, PAGE_READWRITE) == pair);
    const uint64_t token_roll = 0x0000000010130003ull;
    SX_REQUIRE(watch.Watch(pair, kWatchPage, token_roll, 2).ok());
    // The second page of `pair` is only reserved, so this call protects the
    // first page, fails on the second and rolls back the holder it added.
    const Status rolled = watch.Watch(pair, 2 * kWatchPage, token_first, 4);
    SX_REQUIRE(!rolled.ok());
    SX_REQUIRE(watch.WatchedPageCount() == pages_before + 1);
    SX_REQUIRE(ProtectionOf(pair) == PAGE_READONLY);
    watch.Unwatch(pair, kWatchPage);
    SX_REQUIRE(watch.WatchedPageCount() == pages_before);
    SX_REQUIRE(ProtectionOf(pair) == PAGE_READWRITE);

    VirtualFree(pair, 0, MEM_RELEASE);
    VirtualFree(block, 0, MEM_RELEASE);
}

void TestWatchHandlerProtectionPreserved() {
    SX_REQUIRE(XMemDirtyPageWatch::Supported());
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const uint64_t token = 0x0000000010130010ull;

    // An execute-read-write page and an execute-read page: a flat PAGE_READWRITE
    // restore would strip the execute class off either one.
    auto* exec_rw = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 2 * kWatchPage, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    SX_REQUIRE(exec_rw != nullptr);
    auto* exec_r = exec_rw + kWatchPage;
    DWORD previous = 0;
    SX_REQUIRE(VirtualProtect(exec_r, kWatchPage, PAGE_EXECUTE_READ, &previous) != 0);
    SX_REQUIRE(ProtectionOf(exec_rw) == PAGE_EXECUTE_READWRITE);
    SX_REQUIRE(ProtectionOf(exec_r) == PAGE_EXECUTE_READ);

    SX_REQUIRE(watch.Watch(exec_rw, 2 * kWatchPage, token, 1).ok());
    SX_REQUIRE(ProtectionOf(exec_rw) == PAGE_READONLY);
    SX_REQUIRE(ProtectionOf(exec_r) == PAGE_READONLY);
    exec_rw[0] = 0x11;
    exec_r[0] = 0x33;
    SX_REQUIRE(exec_rw[0] == 0x11);
    SX_REQUIRE(exec_r[0] == 0x33);
    // Each page got its own class back with write access added, not a flat
    // read-write protection.
    SX_REQUIRE(ProtectionOf(exec_rw) == PAGE_EXECUTE_READWRITE);
    SX_REQUIRE(ProtectionOf(exec_r) == PAGE_EXECUTE_READWRITE);
    watch.Unwatch(exec_rw, 2 * kWatchPage);
    VirtualFree(exec_rw, 0, MEM_RELEASE);

    // A write-copy view of a section page: the fault has to give the write-copy
    // class back, not a shared read-write mapping. A shared read-write mapping
    // would write the section page itself, which the second view of the same
    // page would then see; a write-copy fault lands in the view's own copy.
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(kWatchPage), nullptr);
    SX_REQUIRE(section != nullptr);
    auto* copy_a = static_cast<uint8_t*>(
        MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kWatchPage));
    auto* copy_b = static_cast<uint8_t*>(
        MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kWatchPage));
    SX_REQUIRE(copy_a != nullptr && copy_b != nullptr);
    SX_REQUIRE(copy_a[0] == 0x00);
    SX_REQUIRE(VirtualProtect(copy_a, kWatchPage, PAGE_WRITECOPY, &previous) != 0);
    SX_REQUIRE(VirtualProtect(copy_b, kWatchPage, PAGE_WRITECOPY, &previous) != 0);
    SX_REQUIRE(ProtectionOf(copy_a) == PAGE_WRITECOPY);
    SX_REQUIRE(watch.Watch(copy_a, kWatchPage, token, 2).ok());
    SX_REQUIRE(ProtectionOf(copy_a) == PAGE_READONLY);
    copy_a[0] = 0x22;
    SX_REQUIRE(copy_a[0] == 0x22);
    // The write is private to the watched view: the write-copy class survived
    // the fault and the second view still reads the shared section bytes.
    SX_REQUIRE(copy_b[0] == 0x00);

    watch.Forget(token);
    UnmapViewOfFile(copy_b);
    UnmapViewOfFile(copy_a);
    CloseHandle(section);
}

void TestWatchHandlerProtectionFailureIsClean() {
    SX_REQUIRE(XMemDirtyPageWatch::Supported());
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const uint64_t token = 0x0000000010130020ull;

    auto* page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kWatchPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    SX_REQUIRE(page != nullptr);
    SX_REQUIRE(watch.Watch(page, kWatchPage, token, 5).ok());
    SX_REQUIRE(ProtectionOf(page) == PAGE_READONLY);

    // The page leaves the committed set while its watch entry stays, so the
    // protection the handler asks for fails.
    SX_REQUIRE(VirtualFree(page, kWatchPage, MEM_DECOMMIT) != 0);
    const uint64_t rejected_before = watch.RejectedFaultCount();
    const uint64_t handled_before = watch.HandledFaultCount();
    SX_REQUIRE(WriteRaisesFault(page, 0x5A));

    // The fault passed on, the fault was rejected, nothing was counted as
    // handled, and the page is not reported dirty: the write never landed.
    SX_REQUIRE(watch.RejectedFaultCount() == rejected_before + 1);
    SX_REQUIRE(watch.HandledFaultCount() == handled_before);
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(dirty.empty());

    watch.Unwatch(page, kWatchPage);
    VirtualFree(page, 0, MEM_RELEASE);
}

void TestWatchEpochBatchedPerBurst() {
    SX_REQUIRE(XMemDirtyPageWatch::Supported());
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    const uint64_t token = 0x0000000010130030ull;

    auto* block = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4 * kWatchPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    SX_REQUIRE(block != nullptr);

    const uint64_t epoch_before = blackwall::GuestPermissionEpoch();
    SX_REQUIRE(watch.Watch(block, 4 * kWatchPage, token, 0).ok());
    const uint64_t epoch_watched = blackwall::GuestPermissionEpoch();
    SX_REQUIRE(epoch_watched > epoch_before);

    // Four watched host pages are written and each one faults once: the burst
    // moves the epoch once, not once per page.
    *static_cast<volatile uint8_t*>(block) = 0x01;
    *static_cast<volatile uint8_t*>(block + kWatchPage) = 0x02;
    *static_cast<volatile uint8_t*>(block + 2 * kWatchPage) = 0x03;
    *static_cast<volatile uint8_t*>(block + 3 * kWatchPage) = 0x04;
    const uint64_t epoch_written = blackwall::GuestPermissionEpoch();
    SX_REQUIRE(epoch_written == epoch_watched + 1);

    // The take re-arms the pages read-only and moves the epoch once more.
    std::vector<uint32_t> dirty;
    SX_REQUIRE(watch.TakeDirty(token, dirty).ok());
    SX_REQUIRE(!dirty.empty());
    const uint64_t epoch_taken = blackwall::GuestPermissionEpoch();
    SX_REQUIRE(epoch_taken > epoch_written);

    // The next burst bumps once again instead of riding on the take's bump.
    *static_cast<volatile uint8_t*>(block) = 0x05;
    SX_REQUIRE(blackwall::GuestPermissionEpoch() == epoch_taken + 1);

    watch.Unwatch(block, 4 * kWatchPage);
    VirtualFree(block, 0, MEM_RELEASE);
}

// ---------------------------------------------------------------------------
// Issue #942: the guest XMem allocation route protects mapped section views
// and uses the file-backed directory for the guest physical-page section.
// ---------------------------------------------------------------------------

void TestShimGuestSwitchesOff() {
    ClearGuestXMemEnv();
    const XMEM_GUEST_SECTION_STATS before = GuestSectionStats();
    size_t count = 1;
    size_t page = 0;
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count, &page) == 1);
    SX_REQUIRE(page != 0);
    void* reserve = XMemVirtualAlloc(nullptr, 65536u, kGuestReserve64kFlags, 3ull, 0x01u);
    SX_REQUIRE(reserve != nullptr);
    SX_REQUIRE(XMemMapPhysicalPages(reserve, 1, &page) == reserve);
    auto* view = static_cast<uint8_t*>(reserve);
    view[0] = 0x33;
    SX_REQUIRE(view[0] == 0x33);
    SX_REQUIRE(XMemMapPhysicalPages(reserve, 1, nullptr) == reserve);
    SX_REQUIRE(XMemVirtualFree(reserve, 0, MEM_RELEASE));
    SX_REQUIRE(XMemFreePhysicalPages(1, &page) == 1);
    const XMEM_GUEST_SECTION_STATS after = GuestSectionStats();
    SX_REQUIRE(after.FileBackedSections == before.FileBackedSections);
    SX_REQUIRE(after.FileBackedFallbacks == before.FileBackedFallbacks);
    SX_REQUIRE(after.ProtectedRanges == before.ProtectedRanges);
    SX_REQUIRE(after.WatchedBytes == before.WatchedBytes);
    SX_REQUIRE(after.ProtectionFailures == before.ProtectionFailures);
    SX_REQUIRE(after.RegisteredRanges == before.RegisteredRanges);
    SX_REQUIRE(after.WatchedPages == before.WatchedPages);
    SX_REQUIRE(after.HandledFaults == before.HandledFaults);
}

void TestShimGuestWatchRoute() {
    ClearGuestXMemEnv();
    SetTestEnv("BLACKWALL_XMEM_MAPPING", "1");
    SetTestEnv("BLACKWALL_XMEM_VEH_WATCH", "1");
    const XMEM_GUEST_SECTION_STATS before = GuestSectionStats();

    size_t count = 2;
    size_t pages[2] = {0, 0};
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count, pages) == 1);
    SX_REQUIRE(count == 2 && pages[0] != 0 && pages[1] != 0);
    const XMEM_GUEST_SECTION_STATS allocated = GuestSectionStats();
    SX_REQUIRE(allocated.RegisteredRanges == before.RegisteredRanges + 1);
    SX_REQUIRE(allocated.ProtectedRanges == before.ProtectedRanges);
    SX_REQUIRE(allocated.WatchedBytes == before.WatchedBytes);

    void* reserve = XMemVirtualAlloc(nullptr, 2u * 65536u, kGuestReserve64kFlags, 3ull, 0x01u);
    SX_REQUIRE(reserve != nullptr);
    SX_REQUIRE(XMemMapPhysicalPages(reserve, 2, pages) == reserve);
    const XMEM_GUEST_SECTION_STATS mapped = GuestSectionStats();
    SX_REQUIRE(mapped.RegisteredRanges == before.RegisteredRanges + 2);
    SX_REQUIRE(mapped.ProtectedRanges == before.ProtectedRanges + 2);
    SX_REQUIRE(mapped.WatchedBytes == before.WatchedBytes + 2u * 65536u);
    SX_REQUIRE(mapped.ProtectionFailures == before.ProtectionFailures);
    SX_REQUIRE(mapped.WatchedPages == before.WatchedPages + 2u * 16u);

    // A write through the protected section view faults, is answered by the
    // watch handler and lands in the view.
    auto* view = static_cast<uint8_t*>(reserve);
    view[65536] = 0x5A;
    SX_REQUIRE(view[65536] == 0x5A);
    const XMEM_GUEST_SECTION_STATS faulted = GuestSectionStats();
    SX_REQUIRE(faulted.HandledFaults > mapped.HandledFaults);

    const uint64_t token = static_cast<uint64_t>(pages[0]) * 4096ull;
    uint32_t dirty[4] = {0, 0, 0, 0};
    uint32_t dirty_count = 0;
    SX_REQUIRE(BlackwallXMemGuestTakeDirty(token, dirty, 4, &dirty_count) == XGR_S_OK);
    SX_REQUIRE(dirty_count == 1 && dirty[0] == 1);
    dirty_count = 99;
    SX_REQUIRE(BlackwallXMemGuestTakeDirty(token, dirty, 4, &dirty_count) == XGR_S_OK);
    SX_REQUIRE(dirty_count == 0);

    // The take re-armed the page: a second write faults again and is reported.
    view[65536] = 0xA5;
    SX_REQUIRE(view[65536] == 0xA5);
    SX_REQUIRE(BlackwallXMemGuestTakeDirty(token, dirty, 4, &dirty_count) == XGR_S_OK);
    SX_REQUIRE(dirty_count == 1 && dirty[0] == 1);

    SX_REQUIRE(XMemMapPhysicalPages(reserve, 2, nullptr) == reserve);
    const XMEM_GUEST_SECTION_STATS unmapped = GuestSectionStats();
    SX_REQUIRE(unmapped.RegisteredRanges == before.RegisteredRanges + 1);
    SX_REQUIRE(unmapped.WatchedPages == before.WatchedPages);
    SX_REQUIRE(XMemVirtualFree(reserve, 0, MEM_RELEASE));

    SX_REQUIRE(XMemFreePhysicalPages(2, pages) == 1);
    const XMEM_GUEST_SECTION_STATS freed = GuestSectionStats();
    SX_REQUIRE(freed.RegisteredRanges == before.RegisteredRanges);
    SX_REQUIRE(freed.WatchedPages == before.WatchedPages);
    SX_REQUIRE(freed.ProtectedRanges == mapped.ProtectedRanges);
    SX_REQUIRE(freed.WatchedBytes == mapped.WatchedBytes);
    SX_REQUIRE(freed.ProtectionFailures == before.ProtectionFailures);

    // A free with the view still mapped gives the view's registration and
    // protection back without needing the unmap first.
    const XMEM_GUEST_SECTION_STATS before_second = GuestSectionStats();
    size_t one_count = 1;
    size_t one_page = 0;
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &one_count, &one_page) == 1);
    void* second = XMemVirtualAlloc(nullptr, 65536u, kGuestReserve64kFlags, 3ull, 0x01u);
    SX_REQUIRE(second != nullptr);
    SX_REQUIRE(XMemMapPhysicalPages(second, 1, &one_page) == second);
    SX_REQUIRE(GuestSectionStats().RegisteredRanges == before_second.RegisteredRanges + 2);
    SX_REQUIRE(XMemFreePhysicalPages(1, &one_page) == 1);
    const XMEM_GUEST_SECTION_STATS freed_mapped = GuestSectionStats();
    SX_REQUIRE(freed_mapped.RegisteredRanges == before_second.RegisteredRanges);
    SX_REQUIRE(freed_mapped.WatchedPages == before_second.WatchedPages);
    SX_REQUIRE(XMemMapPhysicalPages(second, 1, nullptr) == second);
    SX_REQUIRE(XMemVirtualFree(second, 0, MEM_RELEASE));
    ClearGuestXMemEnv();
}

void TestShimGuestFileBackedSection() {
    const std::string base = TestDirectory();
    SX_REQUIRE(MakeAndEmptyDirectory(base));
    const std::string directory = base + "\\guest_filebacked";
    CreateDirectoryA(directory.c_str(), nullptr);
    SX_REQUIRE(MakeAndEmptyDirectory(directory));

    ClearGuestXMemEnv();
    SetTestEnv("BLACKWALL_XMEM_SECTION_DIR", directory.c_str());
    SetTestEnv("BLACKWALL_XMEM_FILEBACKED", "1");
    const XMEM_GUEST_SECTION_STATS before = GuestSectionStats();
    SX_REQUIRE(CountSectionFiles(directory) == 0);
    size_t count = 1;
    size_t page = 0;
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count, &page) == 1);
    const XMEM_GUEST_SECTION_STATS created = GuestSectionStats();
    SX_REQUIRE(created.FileBackedSections == before.FileBackedSections + 1);
    SX_REQUIRE(created.FileBackedFallbacks == before.FileBackedFallbacks);
    SX_REQUIRE(CountSectionFiles(directory) == 1);
    SX_REQUIRE(FirstSectionFileSize(directory) == 65536u);
    SX_REQUIRE(XMemFreePhysicalPages(1, &page) == 1);
    SX_REQUIRE(CountSectionFiles(directory) == 0);

    // A directory that cannot be used refuses the file-backed section, falls
    // back to the pagefile, and counts the fallback.
    const std::string refused_path = base + "\\guest_not_a_directory";
    DeleteFileA(refused_path.c_str());
    HANDLE blocker = CreateFileA(refused_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    SX_REQUIRE(blocker != INVALID_HANDLE_VALUE);
    CloseHandle(blocker);
    SetTestEnv("BLACKWALL_XMEM_SECTION_DIR", refused_path.c_str());
    SetTestEnv("BLACKWALL_XMEM_FILEBACKED", "1");
    const XMEM_GUEST_SECTION_STATS before_refusal = GuestSectionStats();
    size_t count2 = 1;
    size_t page2 = 0;
    SX_REQUIRE(XMemAllocatePhysicalPages(3ull, &count2, &page2) == 1);
    const XMEM_GUEST_SECTION_STATS fell_back = GuestSectionStats();
    SX_REQUIRE(fell_back.FileBackedFallbacks == before_refusal.FileBackedFallbacks + 1);
    SX_REQUIRE(fell_back.FileBackedSections == before_refusal.FileBackedSections);
    SX_REQUIRE(XMemFreePhysicalPages(1, &page2) == 1);
    DeleteFileA(refused_path.c_str());
    ClearGuestXMemEnv();
}

void TestWatchIsOptIn() {
    // A store that was made without the watch refuses to report pages, and its
    // views are writable without a fault.
    XMemSectionOptions options;
    XMemPhysicalPageStore store(8ull * 1024ull * 1024ull, options);
    XMemMetrics metrics;
    XMemVirtualAllocator allocator(store, metrics);
    SX_REQUIRE(ReserveAt(allocator, kHintA, kXMemPageBytes));
    std::vector<XMemPfn> pages;
    SX_REQUIRE(store.AllocatePages(1, pages).ok());
    SX_REQUIRE(allocator.Map(reinterpret_cast<void*>(kHintA), pages).ok());
    auto* view = reinterpret_cast<uint8_t*>(kHintA);
    view[0] = 0x5A;  // no fault: nothing was protected
    SX_REQUIRE(view[0] == 0x5A);
    std::vector<XMemPfn> dirty;
    const Status taken = store.TakeDirtyPages(dirty);
    SX_REQUIRE(!taken.ok());
    SX_REQUIRE(taken.code == StatusCode::NotImplemented);
    SX_REQUIRE(store.WatchedPageCount() == 0);
    SX_REQUIRE(allocator.Unmap(reinterpret_cast<void*>(kHintA), kXMemPageBytes).ok());
    SX_REQUIRE(store.FreePages(pages).ok());
}

#else

void RunOnWindowsOnly() {
    std::printf("The file-backed sections and the read-only watch need Windows\n");
}

#endif

}  // namespace

int main() {
#if defined(_WIN32)
    TestSectionOptionsFromEnvironment();
    TestPagefileBackedIsTheDefault();
    TestFileBackedSections();
    TestWatchIsOptIn();
    TestDirtyPageWatch();
    TestWatchOverlapRefcounting();
    TestWatchHandlerProtectionPreserved();
    TestWatchHandlerProtectionFailureIsClean();
    TestWatchEpochBatchedPerBurst();
    TestShimGuestSwitchesOff();
    TestShimGuestWatchRoute();
    TestShimGuestFileBackedSection();
#else
    RunOnWindowsOnly();
#endif
    std::printf("test_xmem_filebacked_veh: ok\n");
    return 0;
}
