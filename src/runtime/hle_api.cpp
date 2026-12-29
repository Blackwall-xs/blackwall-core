// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/hle_api.h"
#include "blackwall/core/thread_placement.h"
#include "../loader/guest_modules.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/console_alloc.h"
#include "blackwall/runtime/console_reservation.h"
#include "blackwall/runtime/low4g_cushion.h"
#include "blackwall/loader/console_insn.h"
#include "blackwall/runtime/save_journal.h"
#include "blackwall/runtime/save_roots.h"
#include "blackwall/runtime/unbuffered_file.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/thread_dump.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <windows.h>
#  include <bcrypt.h>
#  include <winhttp.h>
#endif

namespace blackwall::hle {
namespace {

// ---------------------------------------------------------------------------
// The virtual drives over the title's folders
// ---------------------------------------------------------------------------

#if defined(_WIN32)

// The virtual drives live in one page mapped by every module of the process
// (named by the process id), because each shim links its own static copy of
// this library: a drive mounted by the runner or a test in the executable must
// resolve inside xcrdapi.dll and every other shim too. The spin lock is held
// only across a short fixed-size table copy.
constexpr size_t kSharedDriveRootChars = 2048;

struct SharedDriveSlot {
    volatile LONG present;
    uint32_t length;
    wchar_t root[kSharedDriveRootChars];
};

struct SharedDrivesPage {
    volatile LONG lock;
    SharedDriveSlot slots[26];
};

SharedDrivesPage* SharedDrivesPageForProcess() {
    static SharedDrivesPage* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        wchar_t name[64] = L"Local\\BlackwallHleDrives-";
        size_t at = 0;
        while (name[at] != L'\0') ++at;
        const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t digits[16] = {};
        size_t digit_count = 0;
        unsigned long value = pid;
        do {
            digits[digit_count++] = static_cast<wchar_t>(L'0' + value % 10ul);
            value /= 10ul;
        } while (value != 0ul);
        while (digit_count > 0 && at + 1 < sizeof(name) / sizeof(name[0])) {
            name[at++] = digits[--digit_count];
        }
        name[at] = L'\0';
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedDrivesPage), name);
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedDrivesPage));
            if (view != nullptr) page = static_cast<SharedDrivesPage*>(view);
        }
    });
    static SharedDrivesPage local{};
    return page != nullptr ? page : &local;
}

void LockSharedDrives(SharedDrivesPage& page) {
    while (InterlockedCompareExchange(&page.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

void UnlockSharedDrives(SharedDrivesPage& page) { InterlockedExchange(&page.lock, 0); }

bool LookupMountedDrive(wchar_t upper, std::wstring* root) {
    if (upper < L'A' || upper > L'Z') return false;
    SharedDrivesPage& page = *SharedDrivesPageForProcess();
    LockSharedDrives(page);
    const SharedDriveSlot& slot = page.slots[upper - L'A'];
    const bool found = slot.present != 0;
    if (found && root) {
        const size_t length = slot.length < kSharedDriveRootChars ? slot.length : 0;
        root->assign(slot.root, length);
    }
    UnlockSharedDrives(page);
    return found;
}

bool HasMountedDrive(wchar_t upper) {
    if (upper < L'A' || upper > L'Z') return false;
    SharedDrivesPage& page = *SharedDrivesPageForProcess();
    LockSharedDrives(page);
    const bool found = page.slots[upper - L'A'].present != 0;
    UnlockSharedDrives(page);
    return found;
}

void StoreMountedDrive(wchar_t upper, const std::wstring& root) {
    if (upper < L'A' || upper > L'Z') return;
    SharedDrivesPage& page = *SharedDrivesPageForProcess();
    LockSharedDrives(page);
    SharedDriveSlot& slot = page.slots[upper - L'A'];
    const size_t length = root.size() < kSharedDriveRootChars ? root.size() : kSharedDriveRootChars - 1;
    if (length != 0) std::memcpy(slot.root, root.data(), length * sizeof(wchar_t));
    slot.root[length] = L'\0';
    slot.length = static_cast<uint32_t>(length);
    slot.present = 1;
    UnlockSharedDrives(page);
}

void EraseMountedDrive(wchar_t upper) {
    if (upper < L'A' || upper > L'Z') return;
    SharedDrivesPage& page = *SharedDrivesPageForProcess();
    LockSharedDrives(page);
    SharedDriveSlot& slot = page.slots[upper - L'A'];
    slot.present = 0;
    slot.length = 0;
    slot.root[0] = L'\0';
    UnlockSharedDrives(page);
}

void ClearMountedDrives() {
    SharedDrivesPage& page = *SharedDrivesPageForProcess();
    LockSharedDrives(page);
    for (SharedDriveSlot& slot : page.slots) {
        slot.present = 0;
        slot.length = 0;
        slot.root[0] = L'\0';
    }
    UnlockSharedDrives(page);
}

#else

struct MountedDrive {
    char letter = 0;
    // The host folder, absolute, without a trailing separator.
    std::wstring root;
};

std::mutex& DrivesMutex() {
    static std::mutex m;
    return m;
}

std::vector<MountedDrive>& Drives() {
    static std::vector<MountedDrive> drives;
    return drives;
}

bool LookupMountedDrive(wchar_t upper, std::wstring* root) {
    std::lock_guard<std::mutex> lock(DrivesMutex());
    for (const MountedDrive& drive : Drives()) {
        if (drive.letter == static_cast<char>(upper)) {
            if (root) *root = drive.root;
            return true;
        }
    }
    return false;
}

bool HasMountedDrive(wchar_t upper) { return LookupMountedDrive(upper, nullptr); }

void StoreMountedDrive(wchar_t upper, const std::wstring& root) {
    std::lock_guard<std::mutex> lock(DrivesMutex());
    std::vector<MountedDrive>& drives = Drives();
    drives.erase(std::remove_if(drives.begin(), drives.end(),
                                [&](const MountedDrive& d) {
                                    return d.letter == static_cast<char>(upper);
                                }),
                 drives.end());
    drives.push_back(MountedDrive{static_cast<char>(upper), root});
}

void EraseMountedDrive(wchar_t upper) {
    std::lock_guard<std::mutex> lock(DrivesMutex());
    std::vector<MountedDrive>& drives = Drives();
    drives.erase(std::remove_if(drives.begin(), drives.end(),
                                [&](const MountedDrive& d) {
                                    return d.letter == static_cast<char>(upper);
                                }),
                 drives.end());
}

void ClearMountedDrives() {
    std::lock_guard<std::mutex> lock(DrivesMutex());
    Drives().clear();
}

#endif

bool g_series_x = true;

// Set once a caller in this process armed the affinity remap explicitly, so the
// environment (which belongs to the runner that spawned the shim) does not
// overwrite that choice.
std::atomic<bool> g_placement_configured{false};

// Set once the guest CPU topology was configured explicitly (or from the
// environment), so the environment read does not overwrite a test setting.
std::atomic<bool> g_guest_topology_configured{false};

bool IsSeparator(wchar_t c) { return c == L'\\' || c == L'/'; }

// The `\\?\` prefix, which turns off the host's own clean-up and lifts its
// MAX_PATH limit.
const wchar_t* const kVerbatim = L"\\\\?\\";

constexpr size_t kLongPath = 248;  // the host's limit for a directory

// The host folder `root` as an absolute path without trailing separators (a
// drive root keeps its own).  An empty root is the current directory, as it
// is to a path joined to it: the title's folder when the title is run by its
// file name alone.
std::wstring RootWide(const std::wstring& root) {
    std::wstring wide = root;
    if (wide.empty()) {
#if defined(_WIN32)
        wchar_t buffer[MAX_PATH + 1] = {};
        const DWORD len = GetCurrentDirectoryW(MAX_PATH, buffer);
        if (len > 0 && len <= MAX_PATH) {
            wide.assign(buffer, len);
        } else {
            wide = L".";
        }
#else
        wide = L".";
#endif
    }
#if defined(_WIN32)
    wchar_t full[MAX_PATH * 4 + 1] = {};
    const DWORD len = GetFullPathNameW(wide.c_str(), MAX_PATH * 4, full, nullptr);
    if (len > 0 && len <= MAX_PATH * 4) {
        wide.assign(full, len);
    }
#endif
    while (wide.size() > 3 && IsSeparator(wide.back())) {
        wide.pop_back();
    }
    return wide;
}

// The host path of `root` and the title's `tail`, in the `\\?\` form.  That
// form turns off the host's own clean-up, so `/` becomes `\` and `.` and
// `..` are resolved here (`..` stops at the root).
std::wstring Verbatim(const std::wstring& root, const std::wstring& tail) {
    std::wstring out;
    if (root.rfind(kVerbatim, 0) == 0) {
        out = root;
    } else if (root.rfind(L"\\\\", 0) == 0) {
        out = kVerbatim;
        out += L"UNC\\";
        out.append(root, 2, std::wstring::npos);
    } else {
        out = kVerbatim;
        out += root;
    }
    while (!out.empty() && out.back() == L'\\') {
        out.pop_back();
    }
    // The parts of the tail, with `.` and `..` resolved.
    std::vector<std::wstring> parts;
    size_t at = 0;
    while (at <= tail.size()) {
        size_t end = tail.find_first_of(L"\\/", at);
        if (end == std::wstring::npos) end = tail.size();
        const std::wstring part = tail.substr(at, end - at);
        if (part.empty()) {
            // nothing
        } else if (part == L".") {
            // nothing
        } else if (part == L"..") {
            if (!parts.empty()) {
                parts.pop_back();
            }
        } else {
            parts.push_back(part);
        }
        if (end >= tail.size()) {
            break;
        }
        at = end + 1;
    }
    for (const std::wstring& part : parts) {
        out.push_back(L'\\');
        out += part;
    }
    return out;
}

// The host path of a title path on a mounted drive; empty when the path is
// on none.
std::wstring TranslateOnto(const std::wstring& path) {
    std::wstring prefix;
    std::wstring rest = path;
    if (rest.rfind(kVerbatim, 0) == 0) {
        prefix = kVerbatim;
        rest = rest.substr(4);
    }
    if (rest.size() < 2 || rest[1] != L':') {
        return std::wstring();
    }
    const wchar_t letter = rest[0];
    if (!((letter >= L'A' && letter <= L'Z') || (letter >= L'a' && letter <= L'z'))) {
        return std::wstring();
    }
    const wchar_t upper = (letter >= L'a' && letter <= L'z')
                              ? static_cast<wchar_t>(letter - 32)
                              : letter;
    const std::wstring tail = rest.substr(2);
    std::wstring root;
    if (!LookupMountedDrive(upper, &root)) {
        return std::wstring();
    }
    // A long path takes the `\\?\` form, cleaned up as the host would.
    if (prefix.empty() && root.size() + tail.size() >= kLongPath) {
        return Verbatim(root, tail);
    }
    std::wstring out = prefix;
    out += root;
    // `X:` and `X:name` are relative to the root.
    if (tail.empty() || !IsSeparator(tail.front())) {
        out.push_back(L'\\');
    }
    const bool verbatim = !prefix.empty();
    for (wchar_t c : tail) {
        if (verbatim && c == L'/') {
            out.push_back(L'\\');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// The title path as the host sees it, and whether it was rewritten.
struct HostPath {
    const wchar_t* path = nullptr;  // the title's own path when not rewritten
    std::wstring rewritten;
    bool valid = false;

    const wchar_t* c_str() const { return rewritten.empty() ? path : rewritten.c_str(); }
};

HostPath HostPathOf(const wchar_t* path) {
    HostPath out;
    if (!path) {
        return out;
    }
    out.path = path;
    std::wstring wide(path);
    std::wstring host = TranslateOnto(wide);
    if (!host.empty()) {
        out.rewritten = std::move(host);
        out.valid = true;
    } else {
        out.valid = true;
    }
    return out;
}

// The narrow path of a title path on a mounted drive, decoded with the
// host's own code page (the host decodes it that way).
std::optional<std::wstring> NarrowHostPath(const char* path) {
    if (!path) {
        return std::nullopt;
    }
    const size_t len = std::strlen(path);
    if (len == 0) {
        return std::nullopt;
    }
    // The drive part is ASCII in every code page; decode only candidates.
    const char* body = path;
    if (len >= 4 && path[0] == '\\' && path[1] == '\\' && path[2] == '?' && path[3] == '\\') {
        body = path + 4;
    }
    const size_t body_len = len - static_cast<size_t>(body - path);
    if (body_len < 2 || body[1] != ':') {
        return std::nullopt;
    }
    const char letter = body[0];
    if (!((letter >= 'A' && letter <= 'Z') || (letter >= 'a' && letter <= 'z'))) {
        return std::nullopt;
    }
#if defined(_WIN32)
    const int wide_len = MultiByteToWideChar(CP_ACP, 0, body, static_cast<int>(body_len), nullptr, 0);
    if (wide_len <= 0) {
        return std::nullopt;
    }
    std::wstring wide(static_cast<size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_ACP, 0, body, static_cast<int>(body_len), wide.data(), wide_len);
    std::wstring host = TranslateOnto(wide);
    if (host.empty()) {
        return std::nullopt;
    }
    return host;
#else
    return std::nullopt;
#endif
}

// ---------------------------------------------------------------------------
// The host functions the hooks call
// ---------------------------------------------------------------------------

#if defined(_WIN32)

HMODULE HostModule(const char* name) {
    static std::mutex mutex;
    static std::vector<std::pair<std::string, HMODULE>> cache;
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& entry : cache) {
        if (entry.first == name) {
            return entry.second;
        }
    }
    HMODULE module = LoadLibraryA(name);
    cache.emplace_back(name, module);
    return module;
}

FARPROC HostProc(const char* dll, const char* name) {
    HMODULE module = HostModule(dll);
    if (!module) {
        return nullptr;
    }
    return GetProcAddress(module, name);
}

template <typename Fn>
Fn Proc(const char* dll, const char* name) {
    return reinterpret_cast<Fn>(HostProc(dll, name));
}

using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                       HANDLE);
using CreateFileAFn = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                       HANDLE);
using CreateFile2Fn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD, LPVOID);
using DeleteFileWFn = BOOL(WINAPI*)(LPCWSTR);
using DeleteFileAFn = BOOL(WINAPI*)(LPCSTR);
using RemoveDirectoryWFn = BOOL(WINAPI*)(LPCWSTR);
using SetFileAttributesWFn = BOOL(WINAPI*)(LPCWSTR, DWORD);
using GetFileAttributesWFn = DWORD(WINAPI*)(LPCWSTR);
using GetFileAttributesAFn = DWORD(WINAPI*)(LPCSTR);
using GetFileAttributesExWFn = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using GetDiskFreeSpaceExWFn = BOOL(WINAPI*)(LPCWSTR, ULARGE_INTEGER*, ULARGE_INTEGER*,
                                           ULARGE_INTEGER*);
using GetDiskFreeSpaceWFn = BOOL(WINAPI*)(LPCWSTR, DWORD*, DWORD*, DWORD*, DWORD*);
using FindFirstFileWFn = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using FindFirstFileExWFn = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS,
                                           LPVOID, DWORD);
using MoveFileExWFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, DWORD);
using SetCurrentDirectoryAFn = BOOL(WINAPI*)(LPCSTR);
using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using WriteFileFn = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);

CreateFileWFn HostCreateFileW() {
    static CreateFileWFn fn = Proc<CreateFileWFn>("kernel32.dll", "CreateFileW");
    return fn;
}
CreateFileAFn HostCreateFileA() {
    static CreateFileAFn fn = Proc<CreateFileAFn>("kernel32.dll", "CreateFileA");
    return fn;
}
CreateFile2Fn HostCreateFile2() {
    static CreateFile2Fn fn = Proc<CreateFile2Fn>("kernel32.dll", "CreateFile2");
    return fn;
}
DeleteFileWFn HostDeleteFileW() {
    static DeleteFileWFn fn = Proc<DeleteFileWFn>("kernel32.dll", "DeleteFileW");
    return fn;
}
DeleteFileAFn HostDeleteFileA() {
    static DeleteFileAFn fn = Proc<DeleteFileAFn>("kernel32.dll", "DeleteFileA");
    return fn;
}
RemoveDirectoryWFn HostRemoveDirectoryW() {
    static RemoveDirectoryWFn fn = Proc<RemoveDirectoryWFn>("kernel32.dll", "RemoveDirectoryW");
    return fn;
}
SetFileAttributesWFn HostSetFileAttributesW() {
    static SetFileAttributesWFn fn = Proc<SetFileAttributesWFn>("kernel32.dll", "SetFileAttributesW");
    return fn;
}
GetFileAttributesWFn HostGetFileAttributesW() {
    static GetFileAttributesWFn fn = Proc<GetFileAttributesWFn>("kernel32.dll", "GetFileAttributesW");
    return fn;
}
GetFileAttributesAFn HostGetFileAttributesA() {
    static GetFileAttributesAFn fn = Proc<GetFileAttributesAFn>("kernel32.dll", "GetFileAttributesA");
    return fn;
}
GetFileAttributesExWFn HostGetFileAttributesExW() {
    static GetFileAttributesExWFn fn =
        Proc<GetFileAttributesExWFn>("kernel32.dll", "GetFileAttributesExW");
    return fn;
}
GetDiskFreeSpaceExWFn HostGetDiskFreeSpaceExW() {
    static GetDiskFreeSpaceExWFn fn =
        Proc<GetDiskFreeSpaceExWFn>("kernel32.dll", "GetDiskFreeSpaceExW");
    return fn;
}
GetDiskFreeSpaceWFn HostGetDiskFreeSpaceW() {
    static GetDiskFreeSpaceWFn fn = Proc<GetDiskFreeSpaceWFn>("kernel32.dll", "GetDiskFreeSpaceW");
    return fn;
}
FindFirstFileWFn HostFindFirstFileW() {
    static FindFirstFileWFn fn = Proc<FindFirstFileWFn>("kernel32.dll", "FindFirstFileW");
    return fn;
}
FindFirstFileExWFn HostFindFirstFileExW() {
    static FindFirstFileExWFn fn = Proc<FindFirstFileExWFn>("kernel32.dll", "FindFirstFileExW");
    return fn;
}
MoveFileExWFn HostMoveFileExW() {
    static MoveFileExWFn fn = Proc<MoveFileExWFn>("kernel32.dll", "MoveFileExW");
    return fn;
}
SetCurrentDirectoryAFn HostSetCurrentDirectoryA() {
    static SetCurrentDirectoryAFn fn = Proc<SetCurrentDirectoryAFn>("kernel32.dll", "SetCurrentDirectoryA");
    return fn;
}
ReadFileFn HostReadFile() {
    static ReadFileFn fn = Proc<ReadFileFn>("kernel32.dll", "ReadFile");
    return fn;
}
WriteFileFn HostWriteFile() {
    static WriteFileFn fn = Proc<WriteFileFn>("kernel32.dll", "WriteFile");
    return fn;
}

// Issue #1151: handles opened by a redirected title write, so a write and the
// close are recorded in the save journal beside the open. The mutex guards
// the table only; journal appends happen outside it.
struct RedirectedWriteHandle {
    std::string name;
    std::filesystem::path journal_path;
};

std::mutex g_redirected_write_mutex;
std::unordered_map<HANDLE, RedirectedWriteHandle> g_redirected_write_handles;

std::filesystem::path Win32WriteJournalPath() {
    const std::filesystem::path save_root = blackwall::ResolveSaveRoot(
        blackwall::Win32WriteConfigurationId(), blackwall::ConfiguredSaveUserXuid(),
        blackwall::EnvSaveRoot());
    return save_root / blackwall::kSaveIoJournalFileName;
}

// The redirected host path of a title write open, or empty when the open keeps
// the current translation. `name` receives the `/`-separated path below the
// save root when the open is redirected.
std::wstring RedirectWin32Write(const wchar_t* path, DWORD access, DWORD disposition,
                                std::string* name) {
    if (!(blackwall::Win32AccessWrites(access) ||
          blackwall::Win32DispositionWrites(disposition))) {
        return std::wstring();
    }
    if (!path) {
        return std::wstring();
    }
    std::wstring host = TranslateOnto(std::wstring(path));
    if (host.empty()) {
        host = std::wstring(path);
    }
    std::wstring destination;
    std::string relative;
    const blackwall::Win32WriteRoute route = blackwall::RouteWin32WriteOpen(
        host, blackwall::ConfiguredSaveUserXuid(), blackwall::Win32WriteConfigurationId(),
        &destination, &relative);
    if (route != blackwall::Win32WriteRoute::kRedirected) {
        return std::wstring();
    }
    if (name != nullptr) {
        *name = relative;
    }
    return destination;
}

void NoteRedirectedWriteOpen(HANDLE handle, const std::string& name, uint32_t access,
                             uint32_t disposition) {
    if (handle == INVALID_HANDLE_VALUE || handle == nullptr) {
        return;
    }
    const std::filesystem::path journal = Win32WriteJournalPath();
    {
        std::lock_guard<std::mutex> lock(g_redirected_write_mutex);
        g_redirected_write_handles[handle] = RedirectedWriteHandle{name, journal};
    }
    blackwall::SaveIoJournalRecord record;
    record.kind = blackwall::SaveIoJournalKind::kOpen;
    record.name = name;
    record.access = access;
    record.disposition = disposition;
    blackwall::AppendSaveIoJournalRecords(journal, {record});
    blackwall::SaveJournalNoteIoRedirected();
}

void NoteRedirectedWrite(HANDLE handle, uint64_t bytes) {
    std::string name;
    std::filesystem::path journal;
    {
        std::lock_guard<std::mutex> lock(g_redirected_write_mutex);
        const auto it = g_redirected_write_handles.find(handle);
        if (it == g_redirected_write_handles.end()) {
            return;
        }
        name = it->second.name;
        journal = it->second.journal_path;
    }
    blackwall::SaveIoJournalRecord record;
    record.kind = blackwall::SaveIoJournalKind::kWrite;
    record.name = name;
    record.bytes = bytes;
    blackwall::AppendSaveIoJournalRecords(journal, {record});
    blackwall::SaveJournalNoteIoWrite();
}

void NoteRedirectedClose(HANDLE handle) {
    std::string name;
    std::filesystem::path journal;
    {
        std::lock_guard<std::mutex> lock(g_redirected_write_mutex);
        const auto it = g_redirected_write_handles.find(handle);
        if (it == g_redirected_write_handles.end()) {
            return;
        }
        name = it->second.name;
        journal = it->second.journal_path;
        g_redirected_write_handles.erase(it);
    }
    blackwall::SaveIoJournalRecord record;
    record.kind = blackwall::SaveIoJournalKind::kClose;
    record.name = name;
    blackwall::AppendSaveIoJournalRecords(journal, {record});
    blackwall::SaveJournalNoteIoClose();
}

#endif  // _WIN32

// ---------------------------------------------------------------------------
// The file and CRT hooks
// ---------------------------------------------------------------------------

#if defined(_WIN32)

// The start-up trace's view of a file open: the path the title asked for and
// whether the host gave it a handle. Nothing here is the guest's business, so
// with the switch off it returns before it copies a byte, and a failed open's
// last-error code is put back after it has been recorded.
void TraceFileOpen(const wchar_t* path, HANDLE handle) {
    if (!BootTraceEnabled()) {
        return;
    }
    const bool opened = handle != INVALID_HANDLE_VALUE;
    const DWORD error = opened ? 0 : GetLastError();
    RecordBootFileOpened(std::wstring(path ? path : L""), opened, error);
    if (!opened) {
        SetLastError(error);
    }
}

std::wstring WidenAnsi(const char* text) {
    std::wstring wide;
    for (const char* p = text; p && *p; ++p) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
    }
    return wide;
}

extern "C" HANDLE WINAPI HleCreateFileW(LPCWSTR path, DWORD access, DWORD share,
                                         LPSECURITY_ATTRIBUTES security, DWORD disposition,
                                         DWORD flags, HANDLE template_file) {
    std::string redirected_name;
    const std::wstring redirected =
        RedirectWin32Write(path, access, disposition, &redirected_name);
    if (!redirected.empty()) {
        CreateFileWFn fn = HostCreateFileW();
        const HANDLE handle =
            fn ? fn(redirected.c_str(), access, share, security, disposition, flags, template_file)
               : INVALID_HANDLE_VALUE;
        TraceFileOpen(path, handle);
        if (handle != INVALID_HANDLE_VALUE) {
            NoteRedirectedWriteOpen(handle, redirected_name, access, disposition);
            runtime::unbuffered_file::NoteGuestOpen(handle, access, share, flags);
        }
        return handle;
    }
    const HostPath host = HostPathOf(path);
    CreateFileWFn fn = HostCreateFileW();
    const HANDLE handle =
        fn ? fn(host.c_str(), access, share, security, disposition, flags, template_file)
           : INVALID_HANDLE_VALUE;
    TraceFileOpen(path, handle);
    if (handle != INVALID_HANDLE_VALUE) {
        runtime::unbuffered_file::NoteGuestOpen(handle, access, share, flags);
    }
    return handle;
}

extern "C" HANDLE WINAPI HleCreateFileA(LPCSTR path, DWORD access, DWORD share,
                                         LPSECURITY_ATTRIBUTES security, DWORD disposition,
                                         DWORD flags, HANDLE template_file) {
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host) {
        CreateFileWFn fn = HostCreateFileW();
        const HANDLE handle =
            fn ? fn(host->c_str(), access, share, security, disposition, flags, template_file)
               : INVALID_HANDLE_VALUE;
        TraceFileOpen(host->c_str(), handle);
        if (handle != INVALID_HANDLE_VALUE) {
            runtime::unbuffered_file::NoteGuestOpen(handle, access, share, flags);
        }
        return handle;
    }
    CreateFileAFn fn = HostCreateFileA();
    const HANDLE handle =
        fn ? fn(path, access, share, security, disposition, flags, template_file)
           : INVALID_HANDLE_VALUE;
    if (BootTraceEnabled()) {
        const std::wstring wide_path = WidenAnsi(path);
        TraceFileOpen(wide_path.c_str(), handle);
    }
    if (handle != INVALID_HANDLE_VALUE) {
        runtime::unbuffered_file::NoteGuestOpen(handle, access, share, flags);
    }
    return handle;
}

extern "C" HANDLE WINAPI HleCreateFile2(LPCWSTR path, DWORD access, DWORD share, DWORD disposition,
                                         LPVOID params) {
    std::string redirected_name;
    const std::wstring redirected =
        RedirectWin32Write(path, access, disposition, &redirected_name);
    const bool use_redirect = !redirected.empty();
    const HostPath host = HostPathOf(path);
    CreateFile2Fn fn = HostCreateFile2();
    const HANDLE handle =
        fn ? fn(use_redirect ? redirected.c_str() : host.c_str(), access, share, disposition, params)
           : INVALID_HANDLE_VALUE;
    TraceFileOpen(path, handle);
    if (handle != INVALID_HANDLE_VALUE) {
        if (use_redirect) {
            NoteRedirectedWriteOpen(handle, redirected_name, access, disposition);
        }
        if (params != nullptr) {
            // CreateFile2 carries the buffering flags in `dwFileFlags`, the
            // third DWORD of the caller's parameter block (after the size and
            // the file attributes). Only that field is read, and only when the
            // block is large enough to hold it.
            const auto* parameters = static_cast<const CREATEFILE2_EXTENDED_PARAMETERS*>(params);
            if (parameters->dwSize >= sizeof(CREATEFILE2_EXTENDED_PARAMETERS)) {
                runtime::unbuffered_file::NoteGuestOpen(handle, access, share,
                                               parameters->dwFileFlags);
            }
        }
    }
    return handle;
}

extern "C" BOOL WINAPI HleDeleteFileW(LPCWSTR path) {
    const HostPath host = HostPathOf(path);
    DeleteFileWFn fn = HostDeleteFileW();
    return fn ? fn(host.c_str()) : FALSE;
}

extern "C" BOOL WINAPI HleDeleteFileA(LPCSTR path) {
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host) {
        DeleteFileWFn fn = HostDeleteFileW();
        return fn ? fn(host->c_str()) : FALSE;
    }
    DeleteFileAFn fn = HostDeleteFileA();
    return fn ? fn(path) : FALSE;
}

extern "C" BOOL WINAPI HleRemoveDirectoryW(LPCWSTR path) {
    const HostPath host = HostPathOf(path);
    RemoveDirectoryWFn fn = HostRemoveDirectoryW();
    return fn ? fn(host.c_str()) : FALSE;
}

extern "C" BOOL WINAPI HleSetFileAttributesW(LPCWSTR path, DWORD attributes) {
    const HostPath host = HostPathOf(path);
    SetFileAttributesWFn fn = HostSetFileAttributesW();
    return fn ? fn(host.c_str(), attributes) : FALSE;
}

extern "C" DWORD WINAPI HleGetFileAttributesW(LPCWSTR path) {
    const HostPath host = HostPathOf(path);
    GetFileAttributesWFn fn = HostGetFileAttributesW();
    return fn ? fn(host.c_str()) : INVALID_FILE_ATTRIBUTES;
}

extern "C" DWORD WINAPI HleGetFileAttributesA(LPCSTR path) {
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host) {
        GetFileAttributesWFn fn = HostGetFileAttributesW();
        return fn ? fn(host->c_str()) : INVALID_FILE_ATTRIBUTES;
    }
    GetFileAttributesAFn fn = HostGetFileAttributesA();
    return fn ? fn(path) : INVALID_FILE_ATTRIBUTES;
}

extern "C" BOOL WINAPI HleGetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS level,
                                              LPVOID info) {
    const HostPath host = HostPathOf(path);
    GetFileAttributesExWFn fn = HostGetFileAttributesExW();
    return fn ? fn(host.c_str(), level, info) : FALSE;
}

extern "C" BOOL WINAPI HleGetDiskFreeSpaceExW(LPCWSTR path, ULARGE_INTEGER* available,
                                              ULARGE_INTEGER* total, ULARGE_INTEGER* free_bytes) {
    const HostPath host = HostPathOf(path);
    GetDiskFreeSpaceExWFn fn = HostGetDiskFreeSpaceExW();
    return fn ? fn(host.c_str(), available, total, free_bytes) : FALSE;
}

extern "C" BOOL WINAPI HleGetDiskFreeSpaceW(LPCWSTR root, DWORD* sectors_per_cluster,
                                            DWORD* bytes_per_sector, DWORD* free_clusters,
                                            DWORD* clusters) {
    HostPath host = HostPathOf(root);
    // A volume root: a virtual drive answers for the host volume its folder
    // is on.
    if (!host.rewritten.empty() && host.rewritten.size() >= 3 && host.rewritten[1] == L':' &&
        IsSeparator(host.rewritten[2])) {
        host.rewritten = host.rewritten.substr(0, 3);
    }
    GetDiskFreeSpaceWFn fn = HostGetDiskFreeSpaceW();
    return fn ? fn(host.c_str(), sectors_per_cluster, bytes_per_sector, free_clusters, clusters)
              : FALSE;
}

extern "C" HANDLE WINAPI HleFindFirstFileW(LPCWSTR path, LPWIN32_FIND_DATAW data) {
    const HostPath host = HostPathOf(path);
    FindFirstFileWFn fn = HostFindFirstFileW();
    return fn ? fn(host.c_str(), data) : INVALID_HANDLE_VALUE;
}

extern "C" HANDLE WINAPI HleFindFirstFileExW(LPCWSTR path, FINDEX_INFO_LEVELS level, LPVOID data,
                                              FINDEX_SEARCH_OPS search, LPVOID filter, DWORD flags) {
    const HostPath host = HostPathOf(path);
    FindFirstFileExWFn fn = HostFindFirstFileExW();
    return fn ? fn(host.c_str(), level, data, search, filter, flags) : INVALID_HANDLE_VALUE;
}

extern "C" BOOL WINAPI HleMoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags) {
    const HostPath src = HostPathOf(from);
    const HostPath dst = HostPathOf(to);
    MoveFileExWFn fn = HostMoveFileExW();
    return fn ? fn(src.c_str(), dst.c_str(), flags) : FALSE;
}

extern "C" BOOL WINAPI HleSetCurrentDirectoryA(LPCSTR path) {
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host) {
        using WideFn = BOOL(WINAPI*)(LPCWSTR);
        static WideFn wide_fn = Proc<WideFn>("kernel32.dll", "SetCurrentDirectoryW");
        return wide_fn ? wide_fn(host->c_str()) : FALSE;
    }
    SetCurrentDirectoryAFn fn = HostSetCurrentDirectoryA();
    return fn ? fn(path) : FALSE;
}

extern "C" BOOL WINAPI HleReadFile(HANDLE file, LPVOID buffer, DWORD length, LPDWORD read,
                                   LPOVERLAPPED overlapped) {
    ReadFileFn fn = HostReadFile();
    if (!fn) {
        return FALSE;
    }
    const BOOL ok = fn(file, buffer, length, read, overlapped);
    if (ok) {
        return TRUE;
    }
    const DWORD error = GetLastError();
    if (error != ERROR_INVALID_PARAMETER) {
        SetLastError(error);
        return FALSE;
    }
    // An unbuffered handle refuses an unaligned or past-EOF read with
    // ERROR_INVALID_PARAMETER where the console returned bytes or an end of
    // file. The buffered reopen of the same file answers the way the guest
    // was written for.
    BOOL replayed = FALSE;
    if (runtime::unbuffered_file::TryBufferedFallback(file, buffer, length, read, overlapped,
                                             &replayed)) {
        return replayed;
    }
    SetLastError(error);
    return FALSE;
}

extern "C" BOOL WINAPI HleWriteFile(HANDLE handle, LPCVOID buffer, DWORD length, LPDWORD written,
                                    LPOVERLAPPED overlapped) {
    WriteFileFn fn = HostWriteFile();
    const BOOL ok = fn ? fn(handle, buffer, length, written, overlapped) : FALSE;
    if (ok) {
        NoteRedirectedWrite(handle, written != nullptr ? *written : length);
    }
    return ok;
}

extern "C" BOOL WINAPI HleCloseHandle(HANDLE handle) {
    // A guest handle this runner recorded (a FILE_FLAG_NO_BUFFERING open)
    // takes its buffered reopen with it, so neither outlives the file. A
    // redirected title write records its close in the save journal first.
    runtime::unbuffered_file::NoteGuestClose(handle);
    NoteRedirectedClose(handle);
    using CloseHandleFn = BOOL(WINAPI*)(HANDLE);
    static CloseHandleFn fn = Proc<CloseHandleFn>("kernel32.dll", "CloseHandle");
    return fn ? fn(handle) : FALSE;
}

// The MSVC C++ throw, raised by a guest whose CRT is linked against the
// host's vcruntime. The x64 raise protocol needs the image base of the
// throw site in the fourth exception parameter: the runtime itself gets it
// from RtlPcToFileHeader, which answers null for a manually mapped guest
// image, so a guest `throw` raised by the stock function carries base 0 and
// the ThrowInfo's image-relative fields resolve against nothing. The hook
// therefore builds the record itself, with the base answered the way the
// PC-to-image hook answers it. Before the exception goes up, the image the
// throw site lives in is made to unwind: the OS unwinder needs the image's
// function table registered, and an image whose table mapping never
// registered turns a `throw` into an unhandled crash instead of a catch.
// When no base can be established at all, the stock function is forwarded
// to, so the record is exactly the one the host runtime would have built.
// Forward declaration: the throw hook resolves the throw site's image base
// through the same PC-to-image path the RtlPcToFileHeader hook serves.
extern "C" PVOID WINAPI HleRtlPcToFileHeader(PVOID pc, PVOID* base_of_image);

extern "C" void __stdcall HleCxxThrowException(void* thrown, const void* throw_info) {
    const void* raise_site = _ReturnAddress();
    guest::EnsureModuleUnwindRegistered(raise_site);

    PVOID base_of_image = nullptr;
    uintptr_t image_base =
        reinterpret_cast<uintptr_t>(HleRtlPcToFileHeader(
            const_cast<PVOID>(raise_site), &base_of_image));
    if (image_base != 0) {
        // The record the host runtime builds on x64: the magic word, the
        // thrown object, the ThrowInfo and the image base its image-relative
        // fields resolve against. 0x81 is EXCEPTION_NONCONTINUABLE with the
        // flag bit the runtime sets beside it.
        uintptr_t information[4] = {0x19930520ull, reinterpret_cast<uintptr_t>(thrown),
                                    reinterpret_cast<uintptr_t>(throw_info), image_base};
        RaiseException(0xE06D7363u /* MSVC C++ throw code */, 0x81u, 4,
                       reinterpret_cast<const ULONG_PTR*>(information));
        return;
    }

    using CxxThrowFn = void(__stdcall*)(void*, const void*);
    static CxxThrowFn real = []() -> CxxThrowFn {
        const HMODULE vcruntime = GetModuleHandleW(L"vcruntime140.dll");
        return vcruntime ? reinterpret_cast<CxxThrowFn>(reinterpret_cast<void*>(
                               GetProcAddress(vcruntime, "_CxxThrowException")))
                         : nullptr;
    }();
    if (real != nullptr) {
        real(thrown, throw_info);
        return;
    }
    // Neither a base nor the runtime: raise the record with base 0, which is
    // what forwarding would have produced anyway, and let the unwinder
    // decide.
    uintptr_t information[4] = {0x19930520ull, reinterpret_cast<uintptr_t>(thrown),
                                reinterpret_cast<uintptr_t>(throw_info), 0ull};
    RaiseException(0xE06D7363u /* MSVC C++ throw code */, 0x81u, 4,
                   reinterpret_cast<const ULONG_PTR*>(information));
}

// RtlPcToFileHeader, which the C++ runtime and a stack walker both call to
// map a PC back to its image. The host function answers only for images the
// host loader knows, so a PC inside a manually mapped guest image gets null
// and an unwind that needs the image base stops. The hook registers the PC's
// guest image function table first (the same safety net the throw hook uses)
// and, when the host still has no answer, the guest module registry supplies
// the image base.
extern "C" PVOID WINAPI HleRtlPcToFileHeader(PVOID pc, PVOID* base_of_image) {
    guest::EnsureModuleUnwindRegistered(pc);
    using RtlPcFn = PVOID(WINAPI*)(PVOID, PVOID*);
    static RtlPcFn real = Proc<RtlPcFn>("kernel32.dll", "RtlPcToFileHeader");
    PVOID base = real ? real(pc, base_of_image) : nullptr;
    if (base != nullptr) {
        return base;
    }
    base = guest::FindModuleBase(pc);
    if (base != nullptr && base_of_image != nullptr) {
        *base_of_image = base;
    }
    return base;
}

// ---------------------------------------------------------------------------
// The console's VirtualAlloc
// ---------------------------------------------------------------------------

using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);

VirtualAllocFn HostVirtualAlloc() {
    static VirtualAllocFn fn = Proc<VirtualAllocFn>("kernel32.dll", "VirtualAlloc");
    return fn;
}

// VirtualAlloc2 with an address requirement, for a low reservation the host will
// not place at the exact address the title named. The structures are declared
// here in the shape the API documents, so the header the runner is built against
// does not have to carry the 1803 definitions.
struct AddressRequirements {
    void* lowest_starting_address;
    void* highest_ending_address;
    size_t alignment;
};

struct ExtendedParameter {
    uint64_t type;
    union {
        uint64_t value;
        void* pointer;
        size_t size;
    };
};

constexpr uint64_t kMemExtendedParameterAddressRequirements = 1;

void* VirtualAllocBelow4GiB(size_t size, uint32_t alloc_type, uint32_t protect) {
    using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                           ExtendedParameter*, ULONG);
    static VirtualAlloc2Fn va2 = []() -> VirtualAlloc2Fn {
        HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        return kernelbase ? reinterpret_cast<VirtualAlloc2Fn>(
                                GetProcAddress(kernelbase, "VirtualAlloc2"))
                          : nullptr;
    }();
    if (va2 != nullptr) {
        AddressRequirements requirements{};
        requirements.lowest_starting_address = reinterpret_cast<void*>(0x10000ull);
        requirements.highest_ending_address = reinterpret_cast<void*>(kLowAddressLimit - 1);
        ExtendedParameter parameter{};
        parameter.type = kMemExtendedParameterAddressRequirements;
        parameter.pointer = &requirements;
        void* placed = va2(GetCurrentProcess(), nullptr, size, alloc_type, protect, &parameter, 1);
        if (placed != nullptr) {
            return placed;
        }
    }
    return nullptr;
}

// A title's VirtualAlloc. The console's memory-type bits are translated instead
// of forwarded (a request carrying them is refused by the host outright), and a
// reservation the title wants below 4 GiB is placed there when the exact
// address is already taken, instead of failing the allocation.
extern "C" LPVOID WINAPI HleVirtualAlloc(LPVOID address, SIZE_T size, DWORD alloc_type,
                                        DWORD protect) {
    VirtualAllocFn host = HostVirtualAlloc();
    if (host == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    // Issue #1074: MEM_LARGE_PAGES is opt-in only. HostLargePageSupport reads
    // the class B switch once and probes SeLockMemoryPrivilege only when the
    // switch is armed; with it off the translated host type carries no large
    // page bit and the request takes the ordinary fallback commit.
    const LargePageSupport& large_page_support = HostLargePageSupport();
    const ConsoleAllocation request = TranslateConsoleAllocation(
        reinterpret_cast<uint64_t>(address), static_cast<uint64_t>(size),
        static_cast<uint32_t>(alloc_type), static_cast<uint32_t>(protect),
        large_page_support.armed);
    void* placed = nullptr;
    if (request.large_pages) {
        const ConsoleLargePageAllocation allocated = AllocateHostConsoleLargePage(
            address, size, request.host_alloc_type, request.host_protect, true,
            large_page_support);
        placed = allocated.address;
    } else {
        placed = host(address, size, request.host_alloc_type, request.host_protect);
    }
    if (placed != nullptr) {
        // F75 (#221): a fresh commit can make a region the VEH emulator's
        // thread-local permission cache still holds as reserved writable.
        blackwall::console_insn::InvalidatePermissionCache();
        return placed;
    }
    if (!request.low_4gib) {
        return nullptr;
    }
    constexpr uint32_t kHostMemLargePages = 0x20000000u;
    const uint32_t fallback_type = request.host_alloc_type & ~kHostMemLargePages;
    // The exact address is gone: place the same reservation below 4 GiB rather
    // than telling the title its memory does not exist.
    if (void* placed = VirtualAllocBelow4GiB(size, fallback_type, request.host_protect)) {
        blackwall::console_insn::InvalidatePermissionCache();
        return placed;
    }
    // No free run exists below 4 GiB. The cushion reserved before the host
    // D3D12 device was created may be holding the range the request needs, so
    // release it once and retry the same placement.
    if (blackwall::runtime::ReleaseLow4gCushionOnNoRoom(static_cast<uint64_t>(size))) {
        // Issue #646: the cushion row of the console reservation table is now
        // released too, so the table and the cushion state agree.
        blackwall::runtime::NoteConsoleRangeReleased(
            blackwall::runtime::ConsoleReservationPurpose::Low4gCushion);
        if (void* placed = VirtualAllocBelow4GiB(size, fallback_type, request.host_protect)) {
            blackwall::console_insn::InvalidatePermissionCache();
            return placed;
        }
    }
    return nullptr;
}

// F75 (#221): the title's VirtualProtect and VirtualFree, forwarded unchanged
// and followed by a permission-cache invalidation, so the Zen 2 VEH emulator
// never zeroes through a cached answer that is already stale.
extern "C" BOOL WINAPI HleVirtualProtect(LPVOID address, SIZE_T size, DWORD new_prot,
                                          DWORD* old_prot) {
    using VirtualProtectFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD*);
    static VirtualProtectFn fn = Proc<VirtualProtectFn>("kernel32.dll", "VirtualProtect");
    const BOOL ok = fn ? fn(address, size, new_prot, old_prot) : FALSE;
    if (ok) {
        blackwall::console_insn::InvalidatePermissionCache();
    }
    return ok;
}

extern "C" BOOL WINAPI HleVirtualFree(LPVOID address, SIZE_T size, DWORD free_type) {
    // Console sub-range release: the title's memory-layout
    // stage splits its placeholder reservation with VirtualFree(address, size,
    // MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER) and a nonzero size, which the host
    // rejects with ERROR_INVALID_PARAMETER, and init dies on the false answer
    // with nothing but the bootstrap assert. The routed-import answer already
    // carries the console shape (GuestVirtualFree); give this one the same
    // shape so the title's progress cannot depend on which import name it used.
    if (size != 0 && (free_type & MEM_RELEASE) != 0) {
        const BOOL shaped = static_cast<BOOL>(
            blackwall::guest::GuestVirtualFreeShape(address, size, free_type));
        blackwall::console_insn::InvalidatePermissionCache();
        return shaped;
    }
    using VirtualFreeFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
    static VirtualFreeFn fn = Proc<VirtualFreeFn>("kernel32.dll", "VirtualFree");
    const BOOL ok = fn ? fn(address, size, free_type) : FALSE;
    if (ok) {
        blackwall::console_insn::InvalidatePermissionCache();
    }
    return ok;
}

#endif  // _WIN32

// The C runtime's file calls.

extern "C" void* HleWfopen(const wchar_t* path, const wchar_t* mode) {
#if defined(_WIN32)
    using Fn = void*(*)(const wchar_t*, const wchar_t*);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_wfopen");
    const HostPath host = HostPathOf(path);
    return fn ? fn(host.c_str(), mode) : nullptr;
#else
    (void)path;
    (void)mode;
    return nullptr;
#endif
}

extern "C" int HleWfopenS(void** out, const wchar_t* path, const wchar_t* mode) {
#if defined(_WIN32)
    using Fn = int(*)(void**, const wchar_t*, const wchar_t*);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_wfopen_s");
    const HostPath host = HostPathOf(path);
    return fn ? fn(out, host.c_str(), mode) : -1;
#else
    (void)out;
    (void)path;
    (void)mode;
    return -1;
#endif
}

extern "C" void* HleWfsopen(const wchar_t* path, const wchar_t* mode, int share) {
#if defined(_WIN32)
    using Fn = void*(*)(const wchar_t*, const wchar_t*, int);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_wfsopen");
    const HostPath host = HostPathOf(path);
    return fn ? fn(host.c_str(), mode, share) : nullptr;
#else
    (void)path;
    (void)mode;
    (void)share;
    return nullptr;
#endif
}

extern "C" void* HleFopen(const char* path, const char* mode) {
#if defined(_WIN32)
    using Fn = void*(*)(const char*, const char*);
    using WideFn = void*(*)(const wchar_t*, const wchar_t*);
    static WideFn wide_fn = Proc<WideFn>("ucrtbase.dll", "_wfopen");
    static Fn fn = Proc<Fn>("ucrtbase.dll", "fopen");
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host && wide_fn) {
        // The mode string is ASCII in every code page.
        std::wstring wide_mode;
        for (const char* p = mode; p && *p; ++p) {
            wide_mode.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
        }
        wide_mode.push_back(L'\0');
        return wide_fn(host->c_str(), wide_mode.c_str());
    }
    return fn ? fn(path, mode) : nullptr;
#else
    (void)path;
    (void)mode;
    return nullptr;
#endif
}

extern "C" int HleFopenS(void** out, const char* path, const char* mode) {
#if defined(_WIN32)
    using Fn = int(*)(void**, const char*, const char*);
    using WideFn = int(*)(void**, const wchar_t*, const wchar_t*);
    static WideFn wide_fn = Proc<WideFn>("ucrtbase.dll", "_wfopen_s");
    static Fn fn = Proc<Fn>("ucrtbase.dll", "fopen_s");
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host && wide_fn) {
        std::wstring wide_mode;
        for (const char* p = mode; p && *p; ++p) {
            wide_mode.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
        }
        wide_mode.push_back(L'\0');
        return wide_fn(out, host->c_str(), wide_mode.c_str());
    }
    return fn ? fn(out, path, mode) : -1;
#else
    (void)out;
    (void)path;
    (void)mode;
    return -1;
#endif
}

extern "C" int HleOpen(const char* path, int flags, int mode) {
#if defined(_WIN32)
    using Fn = int(*)(const char*, int, int);
    using WideFn = int(*)(const wchar_t*, int, int);
    static WideFn wide_fn = Proc<WideFn>("ucrtbase.dll", "_wopen");
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_open");
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host && wide_fn) {
        return wide_fn(host->c_str(), flags, mode);
    }
    return fn ? fn(path, flags, mode) : -1;
#else
    (void)path;
    (void)flags;
    (void)mode;
    return -1;
#endif
}

extern "C" int HleWopen(const wchar_t* path, int flags, int mode) {
#if defined(_WIN32)
    using Fn = int(*)(const wchar_t*, int, int);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_wopen");
    const HostPath host = HostPathOf(path);
    return fn ? fn(host.c_str(), flags, mode) : -1;
#else
    (void)path;
    (void)flags;
    (void)mode;
    return -1;
#endif
}

extern "C" int HleWstat64(const wchar_t* path, void* stat) {
#if defined(_WIN32)
    using Fn = int(*)(const wchar_t*, void*);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_wstat64");
    const HostPath host = HostPathOf(path);
    return fn ? fn(host.c_str(), stat) : -1;
#else
    (void)path;
    (void)stat;
    return -1;
#endif
}

extern "C" int HleStat64i32(const char* path, void* stat) {
#if defined(_WIN32)
    using Fn = int(*)(const char*, void*);
    using WideFn = int(*)(const wchar_t*, void*);
    static WideFn wide_fn = Proc<WideFn>("ucrtbase.dll", "_wstat64i32");
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_stat64i32");
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host && wide_fn) {
        return wide_fn(host->c_str(), stat);
    }
    return fn ? fn(path, stat) : -1;
#else
    (void)path;
    (void)stat;
    return -1;
#endif
}

extern "C" int HleRemove(const char* path) {
#if defined(_WIN32)
    using Fn = int(*)(const char*);
    using WideFn = int(*)(const wchar_t*);
    static WideFn wide_fn = Proc<WideFn>("ucrtbase.dll", "_wremove");
    static Fn fn = Proc<Fn>("ucrtbase.dll", "remove");
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host && wide_fn) {
        return wide_fn(host->c_str());
    }
    return fn ? fn(path) : -1;
#else
    (void)path;
    return -1;
#endif
}

extern "C" int HleWchmod(const wchar_t* path, int mode) {
#if defined(_WIN32)
    using Fn = int(*)(const wchar_t*, int);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_wchmod");
    const HostPath host = HostPathOf(path);
    return fn ? fn(host.c_str(), mode) : -1;
#else
    (void)path;
    (void)mode;
    return -1;
#endif
}

extern "C" int HleWutime64(const wchar_t* path, void* times) {
#if defined(_WIN32)
    using Fn = int(*)(const wchar_t*, void*);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "_wutime64");
    const HostPath host = HostPathOf(path);
    return fn ? fn(host.c_str(), times) : -1;
#else
    (void)path;
    (void)times;
    return -1;
#endif
}

extern "C" size_t HleFread(void* buffer, size_t size, size_t count, void* stream) {
#if defined(_WIN32)
    using Fn = size_t(*)(void*, size_t, size_t, void*);
    static Fn fn = Proc<Fn>("ucrtbase.dll", "fread");
    return fn ? fn(buffer, size, count, stream) : 0;
#else
    (void)buffer;
    (void)size;
    (void)count;
    (void)stream;
    return 0;
#endif
}

// `_Fiopen(const wchar_t* path, ios_base::openmode, int protection)`.
extern "C" void* HleFiopenWide(const wchar_t* path, int mode, int protection) {
#if defined(_WIN32)
    using Fn = void*(*)(const wchar_t*, int, int);
    static Fn fn = Proc<Fn>("msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z");
    const HostPath host = HostPathOf(path);
    return fn ? fn(host.c_str(), mode, protection) : nullptr;
#else
    (void)path;
    (void)mode;
    (void)protection;
    return nullptr;
#endif
}

// `_Fiopen(const char* path, ios_base::openmode, int protection)`.
extern "C" void* HleFiopen(const char* path, int mode, int protection) {
#if defined(_WIN32)
    using Fn = void*(*)(const char*, int, int);
    using WideFn = void*(*)(const wchar_t*, int, int);
    static WideFn wide_fn = Proc<WideFn>("msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z");
    static Fn fn = Proc<Fn>("msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z");
    const std::optional<std::wstring> host = NarrowHostPath(path);
    if (host && wide_fn) {
        return wide_fn(host->c_str(), mode, protection);
    }
    return fn ? fn(path, mode, protection) : nullptr;
#else
    (void)path;
    (void)mode;
    (void)protection;
    return nullptr;
#endif
}

// ---------------------------------------------------------------------------
// The offline network
// ---------------------------------------------------------------------------

constexpr int kSocketError = -1;
constexpr int kWsaEInval = 10022;
constexpr int kWsaEAddrNotAvail = 10049;
constexpr int kWsaENetUnreach = 10051;
constexpr int kWsaServiceNotFound = 10108;
constexpr int kWsaHostNotFound = 11001;
constexpr unsigned kErrorWinhttpCannotConnect = 12029;
constexpr unsigned kErrorWinhttpAutodetectionFailed = 12180;
constexpr unsigned short kAfInet = 2;
constexpr unsigned short kAfInet6 = 23;
constexpr int kNiNumericHost = 0x02;
constexpr int kNiNameReqd = 0x04;
constexpr unsigned kSioGetExtensionFunctionPointer = 0xC8000006u;
constexpr unsigned kSioGetMultipleExtensionFunctionPointer = 0xC8000024u;
constexpr unsigned kWinhttpAccessTypeNoProxy = 1;
constexpr unsigned kWinhttpOptionProxy = 38;

// Whether the two texts are the same, ignoring the case.
bool EqualsNoCase(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) {
        return a == b;
    }
    while (*a && *b) {
        wchar_t ca = *a;
        wchar_t cb = *b;
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca + 32);
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb + 32);
        if (ca != cb) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

// The socket addresses the hooks understand.
struct SocketAddr {
    bool valid = false;
    bool loopback = false;
    bool unspecified = false;
    bool ipv6 = false;
    unsigned port = 0;
    std::string text;
};

SocketAddr ParseSocketAddr(const uint8_t* addr, int len) {
    SocketAddr out;
    if (!addr || len < 4) {
        return out;
    }
    const unsigned char* b = addr;
    const unsigned port = (static_cast<unsigned>(b[2]) << 8) | b[3];
    const unsigned family = static_cast<unsigned>(b[0]) | (static_cast<unsigned>(b[1]) << 8);
    out.port = port;
    if (family == kAfInet && len >= 16) {
        out.valid = true;
        out.ipv6 = false;
        const unsigned char ip[4] = {b[4], b[5], b[6], b[7]};
        out.loopback = (ip[0] == 127 && ip[1] == 0 && ip[2] == 0 && ip[3] == 1) ||
                      (ip[0] == 127);
        out.unspecified = (ip[0] == 0 && ip[1] == 0 && ip[2] == 0 && ip[3] == 0);
        char text[32] = {};
        std::snprintf(text, sizeof(text), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
        out.text = text;
    } else if (family == kAfInet6 && len >= 28) {
        out.valid = true;
        out.ipv6 = true;
        // The address is the sixteen bytes at offset 8; ::1 is the loopback
        // one and :: the unspecified one.
        bool all_zero = true;
        for (int i = 8; i < 24; ++i) {
            if (b[i] != 0) {
                all_zero = false;
                break;
            }
        }
        out.unspecified = all_zero;
        bool is_one = all_zero;
        if (!all_zero) {
            is_one = true;
            for (int i = 8; i < 23; ++i) {
                if (b[i] != 0) {
                    is_one = false;
                    break;
                }
            }
            is_one = is_one && b[23] == 1;
        }
        out.loopback = is_one;
        char text[64] = {};
        std::snprintf(text, sizeof(text), "[%x:%x:%x:%x:%x:%x:%x:%x]:%u", b[8], b[9], b[10],
                      b[11], b[12], b[13], b[14], b[15], port);
        out.text = text;
    }
    return out;
}

// `localhost` or a loopback literal (bracketed IPv6 too).
// Parses an IPv4 literal (four decimal octets).
bool ParseIpv4(const std::string& text, unsigned* a, unsigned* b, unsigned* c, unsigned* d) {
    unsigned* parts[4] = {a, b, c, d};
    size_t at = 0;
    for (size_t part = 0; part < 4; ++part) {
        if (at >= text.size() || text[at] < '0' || text[at] > '9') {
            return false;
        }
        unsigned value = 0;
        size_t digits = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            value = value * 10 + static_cast<unsigned>(text[at] - '0');
            ++at;
            ++digits;
            if (digits > 3 || value > 255) {
                return false;
            }
        }
        *parts[part] = value;
        if (part < 3) {
            if (at >= text.size() || text[at] != '.') {
                return false;
            }
            ++at;
        }
    }
    return at == text.size();
}

bool IsLoopbackName(const std::string& name) {
    std::string bare = name;
    if (!bare.empty() && bare.front() == '[') {
        bare.erase(0, 1);
    }
    if (!bare.empty() && bare.back() == ']') {
        bare.pop_back();
    }
    if (bare.size() == 9) {
        bool local = true;
        for (size_t i = 0; i < bare.size(); ++i) {
            const char c = bare[i];
            const char want = "localhost"[i];
            if (c >= 'A' && c <= 'Z') {
                if (c + 32 != want) {
                    local = false;
                    break;
                }
            } else if (c != want) {
                local = false;
                break;
            }
        }
        if (local) {
            return true;
        }
    }
    // An IPv4 loopback literal.
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (ParseIpv4(bare, &a, &b, &c, &d) && a == 127) {
        return true;
    }
    // An IPv6 loopback literal.
    if (bare == "::1") {
        return true;
    }
    return false;
}

bool IsIpLiteral(const std::string& name) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (ParseIpv4(name, &a, &b, &c, &d)) {
        return true;
    }
    return name.find(':') != std::string::npos;
}

void SetWsaError(int code) {
#if defined(_WIN32)
    using Fn = void(WINAPI*)(int);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSASetLastError");
    if (fn) {
        fn(code);
    }
#else
    (void)code;
#endif
}

// The names the title asks for, once each.
void NoteOnce(const char* what, const std::string& destination) {
    static std::mutex mutex;
    static std::vector<std::pair<std::string, std::string>> seen;
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& entry : seen) {
        if (entry.first == what && entry.second == destination) {
            return;
        }
    }
    seen.emplace_back(what, destination);
#if defined(_WIN32)
    char line[512] = {};
    _snprintf_s(line, sizeof(line), _TRUNCATE, "[Blackwall][hle] %s: %s\n", what,
                destination.c_str());
    OutputDebugStringA(line);
#endif
}

// Whether the address is one the console without a network can reach.
bool Reachable(const char* what, const uint8_t* addr, int len) {
    const SocketAddr parsed = ParseSocketAddr(addr, len);
    if (parsed.valid && parsed.loopback) {
        return true;
    }
    NoteOnce(what, parsed.valid ? parsed.text : "not an IP address");
    SetWsaError(kWsaENetUnreach);
    return false;
}

// Connecting by name: only to loopback.  A name would need a lookup
// (`WSAHOST_NOT_FOUND`), an address a route (`WSAENETUNREACH`).
bool ReachableName(const std::string& name) {
    if (name.empty() || IsLoopbackName(name)) {
        return true;
    }
    NoteOnce("network connect blocked", name);
    SetWsaError(IsIpLiteral(name) ? kWsaENetUnreach : kWsaHostNotFound);
    return false;
}

// Names answered without asking the network: none, `localhost`, IP literals.
bool Resolvable(const std::string& name) {
    if (name.empty() || IsLoopbackName(name) || IsIpLiteral(name)) {
        return true;
    }
    NoteOnce("network name lookup blocked", name);
    SetWsaError(kWsaHostNotFound);
    return false;
}

// Reverse lookups ask DNS unless the address is loopback.
bool ReverseResolvable(const uint8_t* addr, int len, int family) {
    unsigned char ip[16] = {};
    size_t ip_len = 0;
    if (family == kAfInet && addr && len >= 4) {
        std::memcpy(ip, addr, 4);
        ip_len = 4;
    } else if (family == kAfInet6 && addr && len >= 16) {
        std::memcpy(ip, addr, 16);
        ip_len = 16;
    } else {
        NoteOnce("network reverse lookup blocked", "not an IP address");
        return false;
    }
    if (ip_len == 4) {
        if (ip[0] == 127) {
            return true;
        }
    } else {
        bool zero = true;
        for (int i = 0; i < 15; ++i) {
            if (ip[i] != 0) {
                zero = false;
                break;
            }
        }
        if (zero && ip[15] == 1) {
            return true;
        }
    }
    NoteOnce("network reverse lookup blocked", "an address off the machine");
    return false;
}

// The `getnameinfo` flags that keep a host name lookup on the machine.
bool NameInfoFlags(const uint8_t* sa, int len, bool host_wanted, int flags, int* out_flags) {
    if (!host_wanted || (flags & kNiNumericHost) != 0) {
        *out_flags = flags;
        return true;
    }
    const SocketAddr parsed = ParseSocketAddr(sa, len);
    if (!parsed.valid ||
        ReverseResolvable(sa, len, parsed.ipv6 ? kAfInet6 : kAfInet)) {
        *out_flags = flags;
        return true;
    }
    if ((flags & kNiNameReqd) != 0) {
        SetWsaError(kWsaHostNotFound);
        return false;
    }
    *out_flags = flags | kNiNumericHost;
    return true;
}

std::string NarrowText(const char* text) {
    return text ? std::string(text) : std::string();
}

std::string WideText(const wchar_t* text) {
    if (!text) {
        return std::string();
    }
    size_t len = 0;
    while (text[len] != 0) {
        ++len;
    }
    std::wstring wide(text, len);
#if defined(_WIN32)
    if (wide.empty()) {
        return std::string();
    }
    const int narrow = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (narrow <= 0) {
        return std::string();
    }
    std::string out(static_cast<size_t>(narrow), '\0');
    WideCharToMultiByte(CP_ACP, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), narrow,
                         nullptr, nullptr);
    return out;
#else
    return std::string(wide.begin(), wide.end());
#endif
}

#if defined(_WIN32)

extern "C" int WSAAPI HleConnect(SOCKET s, const sockaddr* name, int len) {
    using Fn = int(WSAAPI*)(SOCKET, const sockaddr*, int);
    static Fn fn = Proc<Fn>("ws2_32.dll", "connect");
    if (!Reachable("network connect blocked", reinterpret_cast<const uint8_t*>(name), len)) {
        return kSocketError;
    }
    return fn ? fn(s, name, len) : kSocketError;
}

extern "C" int WSAAPI HleWSAConnect(SOCKET s, const sockaddr* name, int len, const void* caller,
                                     void* callee, const void* sqos, const void* gqos) {
    using Fn = int(WSAAPI*)(SOCKET, const sockaddr*, int, const void*, void*, const void*, const void*);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSAConnect");
    if (!Reachable("network connect blocked", reinterpret_cast<const uint8_t*>(name), len)) {
        return kSocketError;
    }
    return fn ? fn(s, name, len, caller, callee, sqos, gqos) : kSocketError;
}

extern "C" int WSAAPI HleWSAConnectByNameA(SOCKET s, const char* node, const char* service,
                                            unsigned* local_len, void* local, unsigned* remote_len,
                                            void* remote, const void* timeout, void* reserved) {
    using Fn = int(WSAAPI*)(SOCKET, const char*, const char*, unsigned*, void*, unsigned*, void*,
                            const void*, void*);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSAConnectByNameA");
    if (!ReachableName(NarrowText(node))) {
        return 0;
    }
    return fn ? fn(s, node, service, local_len, local, remote_len, remote, timeout, reserved) : 0;
}

extern "C" int WSAAPI HleWSAConnectByNameW(SOCKET s, const wchar_t* node, const wchar_t* service,
                                            unsigned* local_len, void* local, unsigned* remote_len,
                                            void* remote, const void* timeout, void* reserved) {
    using Fn = int(WSAAPI*)(SOCKET, const wchar_t*, const wchar_t*, unsigned*, void*, unsigned*,
                            void*, const void*, void*);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSAConnectByNameW");
    if (!ReachableName(WideText(node))) {
        return 0;
    }
    return fn ? fn(s, node, service, local_len, local, remote_len, remote, timeout, reserved) : 0;
}

extern "C" int WSAAPI HleWSAConnectByList(SOCKET s, const void* list, unsigned* local_len,
                                           void* local, unsigned* remote_len, void* remote,
                                           const void* timeout, void* reserved) {
    using Fn = int(WSAAPI*)(SOCKET, const void*, unsigned*, void*, unsigned*, void*, const void*,
                            void*);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSAConnectByList");
    if (list) {
        // A `SOCKET_ADDRESS_LIST` is a count, then the addresses.
        const int count = *reinterpret_cast<const int*>(list);
        struct Entry {
            const uint8_t* addr;
            int len;
        };
        const Entry* entries = reinterpret_cast<const Entry*>(static_cast<const uint8_t*>(list) + 8);
        for (int i = 0; i < count; ++i) {
            if (!Reachable("network connect blocked", entries[i].addr, entries[i].len)) {
                return 0;
            }
        }
    }
    return fn ? fn(s, list, local_len, local, remote_len, remote, timeout, reserved) : 0;
}

extern "C" SOCKET WSAAPI HleWSAJoinLeaf(SOCKET s, const sockaddr* name, int len, const void* caller,
                                         void* callee, const void* sqos, const void* gqos,
                                         DWORD flags) {
    using Fn = SOCKET(WSAAPI*)(SOCKET, const sockaddr*, int, const void*, void*, const void*,
                               const void*, DWORD);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSAJoinLeaf");
    if (!Reachable("network connect blocked", reinterpret_cast<const uint8_t*>(name), len)) {
        return static_cast<SOCKET>(~0ull);
    }
    return fn ? fn(s, name, len, caller, callee, sqos, gqos, flags) : static_cast<SOCKET>(~0ull);
}

// `ConnectEx` as `WSAIoctl` hands it out: vetted, then the socket's own.
extern "C" int WSAAPI HleConnectEx(SOCKET s, const sockaddr* name, int len, const void* send,
                                   unsigned send_len, unsigned* sent, void* overlapped) {
    using Fn = int(WSAAPI*)(SOCKET, const sockaddr*, int, const void*, unsigned, unsigned*,
                            void*);
    if (!Reachable("network connect blocked", reinterpret_cast<const uint8_t*>(name), len)) {
        return 0;
    }
    using IoctlFn = int(WSAAPI*)(SOCKET, unsigned, void*, unsigned, void*, unsigned, unsigned*,
                                 void*, void*);
    static IoctlFn ioctl = Proc<IoctlFn>("ws2_32.dll", "WSAIoctl");
    if (!ioctl) {
        return 0;
    }
    // `IID_WSAID_CONNECTEX` (25a207b9-ddf3-4660-8ee9-76e58c74063e).
    static const unsigned char kConnectExGuid[16] = {
        0xb9, 0x07, 0xa2, 0x25, 0xf3, 0xdd, 0x60, 0x46,
        0x8e, 0xe9, 0x76, 0xe5, 0x8c, 0x74, 0x06, 0x3e};
    uintptr_t real = 0;
    unsigned size = 0;
    const int got = ioctl(s, kSioGetExtensionFunctionPointer,
                           const_cast<unsigned char*>(kConnectExGuid), sizeof(kConnectExGuid),
                           &real, sizeof(real), &size, nullptr, nullptr);
    if (got != 0 || real == 0) {
        return 0;
    }
    Fn connect_ex = reinterpret_cast<Fn>(real);
    return connect_ex(s, name, len, send, send_len, sent, overlapped);
}

extern "C" int WSAAPI HleWSAIoctl(SOCKET s, unsigned code, void* input, unsigned input_len,
                                   void* output, unsigned output_len, unsigned* returned,
                                   void* overlapped, void* completion) {
    using Fn = int(WSAAPI*)(SOCKET, unsigned, void*, unsigned, void*, unsigned, unsigned*, void*,
                            void*);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSAIoctl");
    if (code == kSioGetMultipleExtensionFunctionPointer) {
        SetWsaError(kWsaEInval);
        return kSocketError;
    }
    const int result = fn ? fn(s, code, input, input_len, output, output_len, returned, overlapped,
                                completion)
                          : kSocketError;
    if (result == 0 && code == kSioGetExtensionFunctionPointer && input_len >= 16 && output) {
        // The `ConnectEx` the socket hands out is the vetted one.
        static const unsigned char kConnectExGuid[16] = {
            0xb9, 0x07, 0xa2, 0x25, 0xf3, 0xdd, 0x60, 0x46,
            0x8e, 0xe9, 0x76, 0xe5, 0x8c, 0x74, 0x06, 0x3e};
        if (std::memcmp(input, kConnectExGuid, sizeof(kConnectExGuid)) == 0) {
            *reinterpret_cast<uintptr_t*>(output) = reinterpret_cast<uintptr_t>(&HleConnectEx);
        }
    }
    return result;
}

// Whether the socket is a stream, whose sends go to the peer `connect` vetted.
bool IsStreamSocket(SOCKET s) {
    using Fn = int(WSAAPI*)(SOCKET, int, int, char*, int*);
    static Fn fn = Proc<Fn>("ws2_32.dll", "getsockopt");
    if (!fn) {
        return false;
    }
    int kind = 0;
    int len = sizeof(kind);
    constexpr int kSolSocket = 0xffff;
    constexpr int kSoType = 0x1008;
    constexpr int kSockStream = 1;
    return fn(s, kSolSocket, kSoType, reinterpret_cast<char*>(&kind), &len) == 0 &&
           kind == kSockStream;
}

extern "C" int WSAAPI HleSendTo(SOCKET s, const char* buf, int len, int flags,
                                const sockaddr* to, int to_len) {
    using Fn = int(WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
    static Fn fn = Proc<Fn>("ws2_32.dll", "sendto");
    if (to && !IsStreamSocket(s) &&
        !Reachable("network datagram blocked", reinterpret_cast<const uint8_t*>(to), to_len)) {
        return kSocketError;
    }
    return fn ? fn(s, buf, len, flags, to, to_len) : kSocketError;
}

extern "C" int WSAAPI HleWSASendTo(SOCKET s, LPWSABUF buffers, DWORD count, LPDWORD sent,
                                   DWORD flags, const sockaddr* to, int to_len, LPWSAOVERLAPPED
                                   overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE completion) {
    using Fn = int(WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int,
                            LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
    static Fn fn = Proc<Fn>("ws2_32.dll", "WSASendTo");
    if (to && !IsStreamSocket(s) &&
        !Reachable("network datagram blocked", reinterpret_cast<const uint8_t*>(to), to_len)) {
        return kSocketError;
    }
    return fn ? fn(s, buffers, count, sent, flags, to, to_len, overlapped, completion)
              : kSocketError;
}

extern "C" int WSAAPI HleBind(SOCKET s, const sockaddr* name, int len) {
    using Fn = int(WSAAPI*)(SOCKET, const sockaddr*, int);
    static Fn fn = Proc<Fn>("ws2_32.dll", "bind");
    const SocketAddr parsed = ParseSocketAddr(reinterpret_cast<const uint8_t*>(name), len);
    if (parsed.valid && parsed.loopback) {
        return fn ? fn(s, name, len) : kSocketError;
    }
    if (parsed.valid && parsed.unspecified) {
        // All interfaces become loopback, the only one an unplugged console
        // has.
        NoteOnce("network bind narrowed to loopback", parsed.text);
        std::vector<uint8_t> local(static_cast<size_t>(len), 0);
        if (len >= 16) {
            std::memcpy(local.data(), name, static_cast<size_t>(len));
            local[4] = 127;
            local[5] = 0;
            local[6] = 0;
            local[7] = 1;
        } else if (len >= 28) {
            std::memcpy(local.data(), name, static_cast<size_t>(len));
            local[23] = 1;
        }
        return fn ? fn(s, reinterpret_cast<const sockaddr*>(local.data()), len) : kSocketError;
    }
    NoteOnce("network bind blocked", parsed.valid ? parsed.text : "not an IP address");
    SetWsaError(kWsaEAddrNotAvail);
    return kSocketError;
}

int BlockedLookup(void** result) {
    if (result) {
        *result = nullptr;
    }
    return kWsaHostNotFound;
}

extern "C" int WSAAPI HleGetAddrInfo(const char* node, const char* service, const void* hints,
                                     void** result) {
    using Fn = int(WSAAPI*)(const char*, const char*, const void*, void**);
    static Fn fn = Proc<Fn>("ws2_32.dll", "getaddrinfo");
    if (!Resolvable(NarrowText(node))) {
        return BlockedLookup(result);
    }
    return fn ? fn(node, service, hints, result) : kWsaHostNotFound;
}

extern "C" int WSAAPI HleGetAddrInfoW(const wchar_t* node, const wchar_t* service, const void* hints,
                                      void** result) {
    using Fn = int(WSAAPI*)(const wchar_t*, const wchar_t*, const void*, void**);
    static Fn fn = Proc<Fn>("ws2_32.dll", "GetAddrInfoW");
    if (!Resolvable(WideText(node))) {
        return BlockedLookup(result);
    }
    return fn ? fn(node, service, hints, result) : kWsaHostNotFound;
}

extern "C" void* WSAAPI HleGetHostByName(const char* name) {
    using Fn = void*(WSAAPI*)(const char*);
    static Fn fn = Proc<Fn>("ws2_32.dll", "gethostbyname");
    if (!Resolvable(NarrowText(name))) {
        return nullptr;
    }
    return fn ? fn(name) : nullptr;
}

extern "C" void* WSAAPI HleGetHostByAddr(const char* addr, int len, int type) {
    using Fn = void*(WSAAPI*)(const char*, int, int);
    static Fn fn = Proc<Fn>("ws2_32.dll", "gethostbyaddr");
    if (!ReverseResolvable(reinterpret_cast<const uint8_t*>(addr), len, type)) {
        SetWsaError(kWsaHostNotFound);
        return nullptr;
    }
    return fn ? fn(addr, len, type) : nullptr;
}

extern "C" int WSAAPI HleGetNameInfo(const sockaddr* sa, int sa_len, char* host, unsigned host_len,
                                      char* serv, unsigned serv_len, int flags) {
    using Fn = int(WSAAPI*)(const sockaddr*, int, char*, unsigned, char*, unsigned, int);
    static Fn fn = Proc<Fn>("ws2_32.dll", "getnameinfo");
    int effective = flags;
    if (!NameInfoFlags(reinterpret_cast<const uint8_t*>(sa), sa_len, host != nullptr, flags,
                       &effective)) {
        return kWsaHostNotFound;
    }
    return fn ? fn(sa, sa_len, host, host_len, serv, serv_len, effective) : kWsaHostNotFound;
}

extern "C" int WSAAPI HleGetNameInfoW(const sockaddr* sa, int sa_len, wchar_t* host,
                                       unsigned host_len, wchar_t* serv, unsigned serv_len,
                                       int flags) {
    using Fn = int(WSAAPI*)(const sockaddr*, int, wchar_t*, unsigned, wchar_t*, unsigned, int);
    static Fn fn = Proc<Fn>("ws2_32.dll", "GetNameInfoW");
    int effective = flags;
    if (!NameInfoFlags(reinterpret_cast<const uint8_t*>(sa), sa_len, host != nullptr, flags,
                       &effective)) {
        return kWsaHostNotFound;
    }
    return fn ? fn(sa, sa_len, host, host_len, serv, serv_len, effective) : kWsaHostNotFound;
}

extern "C" int WSAAPI HleWsaLookupServiceBeginA(const void* restrictions, unsigned flags,
                                               void* lookup) {
    (void)restrictions;
    (void)flags;
    (void)lookup;
    NoteOnce("network name-space query blocked", "any");
    SetWsaError(kWsaServiceNotFound);
    return kSocketError;
}

extern "C" int WSAAPI HleWsaLookupServiceBeginW(const void* restrictions, unsigned flags,
                                               void* lookup) {
    return HleWsaLookupServiceBeginA(restrictions, flags, lookup);
}

// WinHTTP: the one door to a server.

extern "C" HINTERNET WINAPI HleWinHttpConnect(HINTERNET session, const wchar_t* server,
                                               unsigned short port, unsigned reserved) {
    using Fn = HINTERNET(WINAPI*)(HINTERNET, const wchar_t*, unsigned short, unsigned);
    static Fn fn = Proc<Fn>("winhttp.dll", "WinHttpConnect");
    const std::string name = WideText(server);
    if (!name.empty() && !IsLoopbackName(name)) {
        NoteOnce("HTTP connection blocked", name + ":" + std::to_string(port));
        SetLastError(kErrorWinhttpCannotConnect);
        return nullptr;
    }
    return fn ? fn(session, server, port, reserved) : nullptr;
}

extern "C" HINTERNET WINAPI HleWinHttpOpen(const wchar_t* agent, unsigned access,
                                            const wchar_t* proxy, const wchar_t* bypass,
                                            unsigned flags) {
    using Fn = HINTERNET(WINAPI*)(const wchar_t*, unsigned, const wchar_t*, const wchar_t*,
                                  unsigned);
    static Fn fn = Proc<Fn>("winhttp.dll", "WinHttpOpen");
    if (access != kWinhttpAccessTypeNoProxy) {
        NoteOnce("HTTP proxy ignored", "access type " + std::to_string(access));
    }
    return fn ? fn(agent, kWinhttpAccessTypeNoProxy, nullptr, nullptr, flags) : nullptr;
}

extern "C" BOOL WINAPI HleWinHttpSetOption(HINTERNET handle, unsigned option, const void* buffer,
                                           unsigned len) {
    using Fn = BOOL(WINAPI*)(HINTERNET, unsigned, const void*, unsigned);
    static Fn fn = Proc<Fn>("winhttp.dll", "WinHttpSetOption");
    if (option == kWinhttpOptionProxy) {
        NoteOnce("HTTP proxy ignored", "WINHTTP_OPTION_PROXY");
        return TRUE;
    }
    return fn ? fn(handle, option, buffer, len) : FALSE;
}

extern "C" BOOL WINAPI HleWinHttpDetectAutoProxyConfigUrl(unsigned flags, wchar_t** url) {
    (void)flags;
    (void)url;
    NoteOnce("HTTP proxy auto-detection blocked", "WPAD/PAC");
    SetLastError(kErrorWinhttpAutodetectionFailed);
    return FALSE;
}

extern "C" BOOL WINAPI HleWinHttpGetProxyForUrl(HINTERNET session, const wchar_t* url,
                                                const void* options, void* info) {
    (void)session;
    (void)url;
    (void)options;
    (void)info;
    NoteOnce("HTTP proxy auto-detection blocked", "WPAD/PAC");
    SetLastError(kErrorWinhttpAutodetectionFailed);
    return FALSE;
}

extern "C" unsigned HleWinHttpGetProxyForUrlEx(HINTERNET resolver, const wchar_t* url,
                                               const void* options, size_t context) {
    (void)resolver;
    (void)url;
    (void)options;
    (void)context;
    NoteOnce("HTTP proxy auto-detection blocked", "WPAD/PAC");
    return kErrorWinhttpAutodetectionFailed;
}

// ---------------------------------------------------------------------------
// The registry: the console's identity
// ---------------------------------------------------------------------------

// `HKEY_LOCAL_MACHINE` is sign-extended to 0xFFFFFFFF80000002 on x64 Windows.
HKEY LocalMachineKey() {
    return HKEY_LOCAL_MACHINE;
}

// Stands for the OEM key; never a host handle value.
unsigned char g_oem_key = 0;

HKEY OemKey() { return reinterpret_cast<HKEY>(&g_oem_key); }

bool IsOemPath(const wchar_t* sub) {
    if (!sub) {
        return false;
    }
    return EqualsNoCase(sub, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM");
}

// Opens our key for its path; the key has no subkeys.  `handled` says the
// call was ours: the host is not asked.
LSTATUS OpenOem(HKEY root, const wchar_t* sub, HKEY* out, bool* handled) {
    *handled = false;
    if (root == OemKey()) {
        *handled = true;
        return ERROR_FILE_NOT_FOUND;
    }
    if (root == LocalMachineKey() && IsOemPath(sub)) {
        *handled = true;
        if (out) {
            *out = OemKey();
        }
        return ERROR_SUCCESS;
    }
    return ERROR_FILE_NOT_FOUND;
}

extern "C" LSTATUS WINAPI HleRegOpenKeyW(HKEY root, const wchar_t* sub, HKEY* out) {
    using Fn = LSTATUS(WINAPI*)(HKEY, const wchar_t*, HKEY*);
    static Fn fn = Proc<Fn>("advapi32.dll", "RegOpenKeyW");
    bool handled = false;
    const LSTATUS ours = OpenOem(root, sub, out, &handled);
    if (handled) {
        return ours;
    }
    return fn ? fn(root, sub, out) : ERROR_FILE_NOT_FOUND;
}

extern "C" LSTATUS WINAPI HleRegOpenKeyExW(HKEY root, const wchar_t* sub, unsigned options,
                                           unsigned access, HKEY* out) {
    using Fn = LSTATUS(WINAPI*)(HKEY, const wchar_t*, unsigned, unsigned, HKEY*);
    static Fn fn = Proc<Fn>("advapi32.dll", "RegOpenKeyExW");
    bool handled = false;
    const LSTATUS ours = OpenOem(root, sub, out, &handled);
    if (handled) {
        return ours;
    }
    return fn ? fn(root, sub, options, access, out) : ERROR_FILE_NOT_FOUND;
}

// What the title's code maps to each model's device type.
DWORD ConsoleMode() { return g_series_x ? 0x64u : 0x60u; }

extern "C" LSTATUS WINAPI HleRegQueryValueExW(HKEY key, const wchar_t* name, LPDWORD reserved,
                                              LPDWORD kind, LPBYTE data, LPDWORD size) {
    using Fn = LSTATUS(WINAPI*)(HKEY, const wchar_t*, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
    static Fn fn = Proc<Fn>("advapi32.dll", "RegQueryValueExW");
    if (key != OemKey()) {
        return fn ? fn(key, name, reserved, kind, data, size) : ERROR_FILE_NOT_FOUND;
    }
    if (!name || !EqualsNoCase(name, L"ConsoleMode")) {
        return ERROR_FILE_NOT_FOUND;
    }
    if (data && !size) {
        return ERROR_INVALID_PARAMETER;
    }
    if (kind) {
        *kind = REG_DWORD;
    }
    if (!size) {
        return ERROR_SUCCESS;
    }
    const DWORD room = *size;
    *size = sizeof(DWORD);
    if (!data) {
        return ERROR_SUCCESS;
    }
    if (room < sizeof(DWORD)) {
        return ERROR_MORE_DATA;
    }
    *reinterpret_cast<DWORD*>(data) = ConsoleMode();
    return ERROR_SUCCESS;
}

extern "C" LSTATUS WINAPI HleRegCloseKey(HKEY key) {
    using Fn = LSTATUS(WINAPI*)(HKEY);
    static Fn fn = Proc<Fn>("advapi32.dll", "RegCloseKey");
    if (key == OemKey()) {
        return ERROR_SUCCESS;
    }
    return fn ? fn(key) : ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------
// The GUID calls of `rpcrt4.dll`
// ---------------------------------------------------------------------------

struct Guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

constexpr int kRpcOk = 0;
constexpr int kRpcInvalidStringUuid = 1705;
constexpr int kRpcOutOfMemory = 14;

Guid GuidFromBytes(const uint8_t* b) {
    Guid g{};
    std::memcpy(&g.data1, b, 4);
    std::memcpy(&g.data2, b + 4, 2);
    std::memcpy(&g.data3, b + 6, 2);
    std::memcpy(g.data4, b + 8, 8);
    return g;
}

bool RandomBytes(uint8_t* out, size_t len) {
#if defined(_WIN32)
    using Fn = NTSTATUS(WINAPI*)(void*, unsigned char*, unsigned long, unsigned long);
    static Fn fn = Proc<Fn>("bcrypt.dll", "BCryptGenRandom");
    if (!fn) {
        return false;
    }
    constexpr unsigned long kUseSystemPreferredRng = 0x00000002;
    return fn(nullptr, out, static_cast<unsigned long>(len), kUseSystemPreferredRng) >= 0;
#else
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    return true;
#endif
}

int CreateUuid(Guid* out) {
    if (!out) {
        return kRpcInvalidStringUuid;
    }
    uint8_t bytes[16] = {};
    if (!RandomBytes(bytes, sizeof(bytes))) {
        return kRpcOutOfMemory;
    }
    // A version four identifier: the version nibble and the variant bits.
    bytes[7] = static_cast<uint8_t>((bytes[7] & 0x0F) | 0x40);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80);
    *out = GuidFromBytes(bytes);
    return kRpcOk;
}

// `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` in lower case.
void FormatGuid(const Guid& g, char* out) {
    static const char kHex[] = "0123456789abcdef";
    // The pairs are written one by one; the last two bytes are the tenth.
    const uint64_t values[11] = {
        g.data1, g.data2, g.data3,
        g.data4[0], g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5],
        g.data4[6], g.data4[7]};
    const size_t ats[11] = {0, 9, 14, 19, 21, 24, 26, 28, 30, 32, 34};
    const int digits[11] = {8, 4, 4, 2, 2, 2, 2, 2, 2, 2, 2};
    for (int i = 0; i < 11; ++i) {
        for (int d = 0; d < digits[i]; ++d) {
            const int shift = 4 * (digits[i] - 1 - d);
            out[ats[i] + d] = kHex[(values[i] >> shift) & 0xF];
        }
    }
    out[8] = '-';
    out[13] = '-';
    out[18] = '-';
    out[23] = '-';
    out[36] = '\0';
}

// A GUID from its text, with or without braces and the dashes in place.
bool ParseGuid(const std::string& text, Guid* out) {
    const size_t MAX = 38;
    if (text.empty() || text.size() > MAX) {
        return false;
    }
    for (char c : text) {
        if (static_cast<unsigned char>(c) > 0x7F) {
            return false;
        }
    }
    std::string body = text;
    if (body.front() == '{') {
        if (body.size() < 2 || body.back() != '}') {
            return false;
        }
        body = body.substr(1, body.size() - 2);
    }
    if (body.size() != 36) {
        return false;
    }
    static const size_t kDashes[4] = {8, 13, 18, 23};
    uint8_t digits[32] = {};
    size_t d = 0;
    for (size_t i = 0; i < body.size(); ++i) {
        bool dash = false;
        for (size_t k = 0; k < 4; ++k) {
            if (kDashes[k] == i) {
                dash = true;
            }
        }
        const char c = body[i];
        if (dash) {
            if (c != '-') {
                return false;
            }
            continue;
        }
        uint8_t value = 0;
        if (c >= '0' && c <= '9') {
            value = static_cast<uint8_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            value = static_cast<uint8_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            value = static_cast<uint8_t>(c - 'A' + 10);
        } else {
            return false;
        }
        if (d >= sizeof(digits)) {
            return false;
        }
        digits[d++] = value;
    }
    if (d != sizeof(digits)) {
        return false;
    }
    const auto byte = [&](size_t i) -> uint8_t {
        return static_cast<uint8_t>((digits[2 * i] << 4) | digits[2 * i + 1]);
    };
    // The text is the number's big-endian form; the fields are words.
    out->data1 = (static_cast<uint32_t>(byte(0)) << 24) |
                 (static_cast<uint32_t>(byte(1)) << 16) |
                 (static_cast<uint32_t>(byte(2)) << 8) | static_cast<uint32_t>(byte(3));
    out->data2 = static_cast<uint16_t>((static_cast<uint16_t>(byte(4)) << 8) | byte(5));
    out->data3 = static_cast<uint16_t>((static_cast<uint16_t>(byte(6)) << 8) | byte(7));
    for (size_t i = 0; i < 8; ++i) {
        out->data4[i] = byte(8 + i);
    }
    return true;
}

extern "C" int WINAPI HleUuidCreate(Guid* uuid) { return CreateUuid(uuid); }

extern "C" int WINAPI HleUuidCreateSequential(Guid* uuid) { return CreateUuid(uuid); }

extern "C" int WINAPI HleUuidFromStringA(const char* text, Guid* uuid) {
    if (!text || !uuid) {
        return kRpcInvalidStringUuid;
    }
    Guid parsed{};
    if (!ParseGuid(std::string(text), &parsed)) {
        return kRpcInvalidStringUuid;
    }
    *uuid = parsed;
    return kRpcOk;
}

extern "C" int WINAPI HleUuidFromStringW(const wchar_t* text, Guid* uuid) {
    if (!text || !uuid) {
        return kRpcInvalidStringUuid;
    }
    Guid parsed{};
    if (!ParseGuid(WideText(text), &parsed)) {
        return kRpcInvalidStringUuid;
    }
    *uuid = parsed;
    return kRpcOk;
}

// An allocation only `RpcStringFreeA` and `RpcStringFreeW` give back: the
// length is kept in a word before the bytes.
void* AllocateString(const char* bytes, size_t len) {
    const size_t total = 8 + len;
    void* base = std::malloc(total);
    if (!base) {
        return nullptr;
    }
    *reinterpret_cast<uint64_t*>(base) = static_cast<uint64_t>(len);
    std::memcpy(static_cast<char*>(base) + 8, bytes, len);
    return static_cast<char*>(base) + 8;
}

void FreeString(void* pointer) {
    if (!pointer) {
        return;
    }
    char* base = static_cast<char*>(pointer) - 8;
    const uint64_t len = *reinterpret_cast<uint64_t*>(base);
    std::free(base);
    (void)len;
}

extern "C" int WINAPI HleUuidToStringA(const Guid* uuid, char** out) {
    if (!uuid || !out) {
        return kRpcInvalidStringUuid;
    }
    char text[37] = {};
    FormatGuid(*uuid, text);
    char* allocated = static_cast<char*>(AllocateString(text, 37));
    if (!allocated) {
        return kRpcOutOfMemory;
    }
    *out = allocated;
    return kRpcOk;
}

extern "C" int WINAPI HleUuidToStringW(const Guid* uuid, wchar_t** out) {
    if (!uuid || !out) {
        return kRpcInvalidStringUuid;
    }
    char text[37] = {};
    FormatGuid(*uuid, text);
    wchar_t wide[37] = {};
    for (int i = 0; i < 36; ++i) {
        wide[i] = static_cast<wchar_t>(static_cast<unsigned char>(text[i]));
    }
    wide[36] = L'\0';
    void* allocated = AllocateString(reinterpret_cast<const char*>(wide), sizeof(wide));
    if (!allocated) {
        return kRpcOutOfMemory;
    }
    *out = static_cast<wchar_t*>(allocated);
    return kRpcOk;
}

extern "C" int WINAPI HleRpcStringFreeA(char** string) {
    FreeString(string ? *string : nullptr);
    if (string) {
        *string = nullptr;
    }
    return kRpcOk;
}

extern "C" int WINAPI HleRpcStringFreeW(wchar_t** string) {
    FreeString(string ? *string : nullptr);
    if (string) {
        *string = nullptr;
    }
    return kRpcOk;
}

// ---------------------------------------------------------------------------
// The console's thread affinity calls
// ---------------------------------------------------------------------------

// A console title sets an affinity mask over the console's own cores and
// hardware threads. The host numbers its processors differently and may mix
// performance and efficiency cores, so each set guest bit is mapped onto its
// own host slot in the guest-visible topology rather than used as written. The
// switch and the core selection arrive through the environment when the title
// runs out of process: the shim is a separate DLL with its own copy of the
// library, and the placement service bridges its control block per process.
void ConfigurePlacementFromEnvironment() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (g_placement_configured.load(std::memory_order_relaxed)) return;
        const char* enabled = std::getenv("BLACKWALL_THREAD_PLACEMENT");
        const bool on = enabled != nullptr &&
                        (std::strcmp(enabled, "1") == 0 || std::strcmp(enabled, "on") == 0 ||
                         std::strcmp(enabled, "true") == 0);
        const char* cores = std::getenv("BLACKWALL_CORES");
        const char* reserved = std::getenv("BLACKWALL_RESERVED_CORES");
        ThreadPlacementService::Instance().Configure(on, cores != nullptr ? cores : "",
                                                     reserved != nullptr ? reserved : "");
    });
}

// The console mask of the configured guest topology, for the "previous
// affinity" a title that never called the affinity API reads back. Defined in
// the CPU topology section below.
uint64_t GuestDefaultConsoleMask();

// Issue #1014: the console mask last set for a thread belongs to the target
// thread, not to the caller. A launcher or job thread that configures worker
// threads must see each target thread's own previous mask, so the map is keyed
// by the target thread id (or handle when no id is available). The map lives
// for the process and survives module unload order.
std::mutex& ConsoleAffinityMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<uint64_t, uint64_t>& ConsoleAffinityMasks() {
    static std::unordered_map<uint64_t, uint64_t>* masks =
        new std::unordered_map<uint64_t, uint64_t>();
    return *masks;
}

uint64_t TargetThreadAffinityKey(HANDLE thread) {
    DWORD thread_id = 0;
    if (thread == nullptr || thread == INVALID_HANDLE_VALUE || thread == GetCurrentThread()) {
        thread_id = GetCurrentThreadId();
    } else {
        thread_id = GetThreadId(thread);
    }
    if (thread_id != 0) {
        return static_cast<uint64_t>(thread_id);
    }
    return 0x100000000ull | static_cast<uint64_t>(reinterpret_cast<uintptr_t>(thread));
}

uint64_t SwapConsoleAffinityMask(uint64_t key, uint64_t next_mask, uint64_t default_mask) {
    std::lock_guard<std::mutex> lock(ConsoleAffinityMutex());
    std::unordered_map<uint64_t, uint64_t>& masks = ConsoleAffinityMasks();
    auto found = masks.find(key);
    const uint64_t previous = found != masks.end() ? found->second : default_mask;
    masks[key] = next_mask;
    return previous;
}

extern "C" DWORD_PTR WINAPI HleSetThreadAffinityMask(HANDLE thread, DWORD_PTR console_mask) {
    ConfigurePlacementFromEnvironment();
    ThreadPlacementService& service = ThreadPlacementService::Instance();
    using Fn = DWORD_PTR(WINAPI*)(HANDLE, DWORD_PTR);
    static Fn real = Proc<Fn>("kernel32.dll", "SetThreadAffinityMask");
    if (!service.enabled()) {
        return real != nullptr ? real(thread, console_mask) : 0;
    }
    const uint64_t tracking_key = TargetThreadAffinityKey(thread);
    const uint64_t previous =
        SwapConsoleAffinityMask(tracking_key, static_cast<uint64_t>(console_mask),
                                GuestDefaultConsoleMask());
    const AffinityRemap remap = service.Remap(static_cast<uint64_t>(console_mask));
    if (!remap.applied()) {
        // A mask that names nothing, or a topology that cannot take it: the
        // host's own scheduling is better than stranding the thread, and the
        // failure is counted so a report can say the remap did not happen.
        service.RecordRemap(false);
        const DWORD_PTR fallback = real != nullptr ? real(thread, console_mask) : 0;
        // The target's console mask was recorded before the remap, so a
        // successful pass-through still answers in the console's own terms.
        return fallback != 0 ? static_cast<DWORD_PTR>(previous) : 0;
    }
    const bool applied = ApplyAffinityMask(remap.group, remap.mask, thread);
    service.RecordRemap(applied);
    // The function answers with the target thread's previous affinity. That is
    // the console mask this hook remembers for that thread, in the console's
    // own terms.
    return applied ? static_cast<DWORD_PTR>(previous) : 0;
}

extern "C" BOOL WINAPI HleSetThreadGroupAffinity(
    HANDLE thread,
    const GROUP_AFFINITY* group_affinity,
    GROUP_AFFINITY* previous_group_affinity) {
    ConfigurePlacementFromEnvironment();
    ThreadPlacementService& service = ThreadPlacementService::Instance();
    using Fn = BOOL(WINAPI*)(HANDLE, const GROUP_AFFINITY*, GROUP_AFFINITY*);
    static Fn real = Proc<Fn>("kernel32.dll", "SetThreadGroupAffinity");
    if (!service.enabled() || group_affinity == nullptr) {
        return real != nullptr ? real(thread, group_affinity, previous_group_affinity) : FALSE;
    }
    // The group a console title names is the console's single group; only the
    // mask carries meaning, and it is counted like SetThreadAffinityMask's.
    const uint64_t tracking_key = TargetThreadAffinityKey(thread);
    const uint64_t next_mask = static_cast<uint64_t>(group_affinity->Mask);
    const uint64_t previous = SwapConsoleAffinityMask(tracking_key, next_mask,
                                                      GuestDefaultConsoleMask());
    const AffinityRemap remap = service.Remap(next_mask);
    if (!remap.applied()) {
        service.RecordRemap(false);
        return real != nullptr ? real(thread, group_affinity, previous_group_affinity) : FALSE;
    }
    const bool applied = ApplyAffinityMask(remap.group, remap.mask, thread);
    service.RecordRemap(applied);
    if (applied && previous_group_affinity != nullptr) {
        previous_group_affinity->Group = 0;
        previous_group_affinity->Mask = static_cast<KAFFINITY>(previous);
    }
    return applied ? TRUE : FALSE;
}

// ---------------------------------------------------------------------------
// The console's CPU topology queries
// ---------------------------------------------------------------------------

#if defined(_WIN32)
namespace {

std::mutex& GuestTopologyMutex() {
    static std::mutex m;
    return m;
}

GuestTopologySetting& GuestTopologyState() {
    static GuestTopologySetting state;
    return state;
}

void ConfigureGuestTopologyFromEnvironment() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (g_guest_topology_configured.load(std::memory_order_relaxed)) return;
        const char* spec = std::getenv("BLACKWALL_GUEST_CPU_TOPOLOGY");
        const GuestTopologySetting setting =
            ParseGuestCpuTopologySetting(spec != nullptr ? spec : "");
        std::lock_guard<std::mutex> lock(GuestTopologyMutex());
        GuestTopologyState() = setting;
    });
}

GuestTopologySetting CurrentGuestTopology() {
    ConfigureGuestTopologyFromEnvironment();
    std::lock_guard<std::mutex> lock(GuestTopologyMutex());
    return GuestTopologyState();
}

}  // namespace

uint64_t GuestDefaultConsoleMask() {
    const GuestTopologySetting setting = CurrentGuestTopology();
    return setting.enabled ? setting.topology.active_mask() : 0xFFFFull;
}

namespace {

// The public console reference lists 32 KiB L1 data and 512 KiB L2 per Zen 2
// core and an 8 MiB L3 shared across the single cache complex.
constexpr DWORD kGuestL1DataBytes = 32u * 1024u;
constexpr DWORD kGuestL2Bytes = 512u * 1024u;
constexpr DWORD kGuestL3Bytes = 8u * 1024u * 1024u;

void AppendExRecord(std::vector<uint8_t>& out, const void* record, DWORD size) {
    const size_t offset = out.size();
    out.resize(offset + size);
    std::memcpy(out.data() + offset, record, size);
}

void AppendExCache(std::vector<uint8_t>& out, BYTE level, BYTE associativity, WORD line_size,
                   DWORD cache_size, PROCESSOR_CACHE_TYPE type, uint64_t mask) {
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX record{};
    record.Relationship = RelationCache;
    record.Size = static_cast<DWORD>(offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache) +
                                     sizeof(CACHE_RELATIONSHIP));
    record.Cache.Level = level;
    record.Cache.Associativity = associativity;
    record.Cache.LineSize = line_size;
    record.Cache.CacheSize = cache_size;
    record.Cache.Type = type;
    record.Cache.GroupCount = 1;
    record.Cache.GroupMask.Mask = static_cast<KAFFINITY>(mask);
    record.Cache.GroupMask.Group = 0;
    AppendExRecord(out, &record, record.Size);
}

std::vector<uint8_t> BuildGuestRelationRecords(const GuestCpuTopology& topology,
                                               LOGICAL_PROCESSOR_RELATIONSHIP requested) {
    std::vector<uint8_t> out;
    const uint64_t all = topology.active_mask();
    const bool smt = topology.threads_per_core > 1;
    const auto wants = [&](LOGICAL_PROCESSOR_RELATIONSHIP relation) {
        return requested == RelationAll || requested == relation;
    };
    const DWORD processor_size = static_cast<DWORD>(
        offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor) + sizeof(PROCESSOR_RELATIONSHIP));
    const auto append_package = [&](LOGICAL_PROCESSOR_RELATIONSHIP relation) {
        if (!wants(relation)) return;
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX record{};
        record.Relationship = relation;
        record.Size = processor_size;
        record.Processor.Flags = smt ? LTP_PC_SMT : 0;
        record.Processor.GroupCount = 1;
        record.Processor.GroupMask[0].Mask = static_cast<KAFFINITY>(all);
        record.Processor.GroupMask[0].Group = 0;
        AppendExRecord(out, &record, record.Size);
    };

    if (wants(RelationProcessorCore)) {
        for (uint32_t core = 0; core < topology.physical_cores; ++core) {
            SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX record{};
            record.Relationship = RelationProcessorCore;
            record.Size = processor_size;
            record.Processor.Flags = smt ? LTP_PC_SMT : 0;
            record.Processor.GroupCount = 1;
            record.Processor.GroupMask[0].Mask = static_cast<KAFFINITY>(topology.core_mask(core));
            record.Processor.GroupMask[0].Group = 0;
            AppendExRecord(out, &record, record.Size);
        }
    }
    if (requested == RelationNumaNode || requested == RelationNumaNodeEx ||
        requested == RelationAll) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX record{};
        record.Relationship =
            requested == RelationNumaNodeEx ? RelationNumaNodeEx : RelationNumaNode;
        record.Size = static_cast<DWORD>(offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, NumaNode) +
                                         sizeof(NUMA_NODE_RELATIONSHIP));
        record.NumaNode.NodeNumber = 0;
        record.NumaNode.GroupCount = 1;
        record.NumaNode.GroupMask.Mask = static_cast<KAFFINITY>(all);
        record.NumaNode.GroupMask.Group = 0;
        AppendExRecord(out, &record, record.Size);
    }
    if (wants(RelationCache)) {
        for (uint32_t core = 0; core < topology.physical_cores; ++core) {
            AppendExCache(out, 1, 8, 64, kGuestL1DataBytes, CacheData, topology.core_mask(core));
        }
        for (uint32_t core = 0; core < topology.physical_cores; ++core) {
            AppendExCache(out, 2, 8, 64, kGuestL2Bytes, CacheUnified, topology.core_mask(core));
        }
        AppendExCache(out, 3, 16, 64, kGuestL3Bytes, CacheUnified, all);
    }
    append_package(RelationProcessorPackage);
    append_package(RelationProcessorDie);
    append_package(RelationProcessorModule);
    if (wants(RelationGroup)) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX record{};
        record.Relationship = RelationGroup;
        record.Size = static_cast<DWORD>(offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Group) +
                                         sizeof(GROUP_RELATIONSHIP));
        record.Group.MaximumGroupCount = 1;
        record.Group.ActiveGroupCount = 1;
        const BYTE logical = static_cast<BYTE>(std::min<uint32_t>(topology.logical_processor_count(), 255));
        record.Group.GroupInfo[0].MaximumProcessorCount = logical;
        record.Group.GroupInfo[0].ActiveProcessorCount = logical;
        record.Group.GroupInfo[0].ActiveProcessorMask = static_cast<KAFFINITY>(all);
        AppendExRecord(out, &record, record.Size);
    }
    return out;
}

std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> BuildGuestLegacyRecords(
    const GuestCpuTopology& topology) {
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> records;
    const uint64_t all = topology.active_mask();
    const bool smt = topology.threads_per_core > 1;
    for (uint32_t core = 0; core < topology.physical_cores; ++core) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION record{};
        record.ProcessorMask = static_cast<ULONG_PTR>(topology.core_mask(core));
        record.Relationship = RelationProcessorCore;
        record.ProcessorCore.Flags = smt ? 1 : 0;
        records.push_back(record);
    }
    {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION record{};
        record.ProcessorMask = static_cast<ULONG_PTR>(all);
        record.Relationship = RelationNumaNode;
        record.NumaNode.NodeNumber = 0;
        records.push_back(record);
    }
    const auto append_cache = [&](BYTE level, BYTE associativity, WORD line_size, DWORD cache_size,
                                  PROCESSOR_CACHE_TYPE type, uint64_t mask) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION record{};
        record.ProcessorMask = static_cast<ULONG_PTR>(mask);
        record.Relationship = RelationCache;
        record.Cache.Level = level;
        record.Cache.Associativity = associativity;
        record.Cache.LineSize = line_size;
        record.Cache.Size = cache_size;
        record.Cache.Type = type;
        records.push_back(record);
    };
    for (uint32_t core = 0; core < topology.physical_cores; ++core) {
        append_cache(1, 8, 64, kGuestL1DataBytes, CacheData, topology.core_mask(core));
    }
    for (uint32_t core = 0; core < topology.physical_cores; ++core) {
        append_cache(2, 8, 64, kGuestL2Bytes, CacheUnified, topology.core_mask(core));
    }
    append_cache(3, 16, 64, kGuestL3Bytes, CacheUnified, all);
    {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION record{};
        record.ProcessorMask = static_cast<ULONG_PTR>(all);
        record.Relationship = RelationProcessorPackage;
        record.ProcessorCore.Flags = 0;
        records.push_back(record);
    }
    return records;
}

BOOL ServeGuestExRecords(const std::vector<uint8_t>& records,
                         PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buffer, PDWORD returned_length) {
    if (returned_length == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const DWORD required = static_cast<DWORD>(records.size());
    if (buffer == nullptr || *returned_length < required) {
        *returned_length = required;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (required != 0) std::memcpy(buffer, records.data(), required);
    *returned_length = required;
    return TRUE;
}

}  // namespace

extern "C" void WINAPI HleGetSystemInfo(LPSYSTEM_INFO info) {
    using Fn = void(WINAPI*)(LPSYSTEM_INFO);
    static Fn real = Proc<Fn>("kernel32.dll", "GetSystemInfo");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (real != nullptr) real(info);
    if (!setting.enabled || info == nullptr) return;
    info->dwNumberOfProcessors = setting.topology.logical_processor_count();
    info->dwActiveProcessorMask =
        static_cast<DWORD_PTR>(setting.topology.active_mask());
}

extern "C" void WINAPI HleGetNativeSystemInfo(LPSYSTEM_INFO info) {
    using Fn = void(WINAPI*)(LPSYSTEM_INFO);
    static Fn real = Proc<Fn>("kernel32.dll", "GetNativeSystemInfo");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (real != nullptr) real(info);
    if (!setting.enabled || info == nullptr) return;
    info->dwNumberOfProcessors = setting.topology.logical_processor_count();
    info->dwActiveProcessorMask =
        static_cast<DWORD_PTR>(setting.topology.active_mask());
}

extern "C" BOOL WINAPI HleGetLogicalProcessorInformation(
    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION buffer, PDWORD returned_length) {
    using Fn = BOOL(WINAPI*)(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION, PDWORD);
    static Fn real = Proc<Fn>("kernel32.dll", "GetLogicalProcessorInformation");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (!setting.enabled) {
        return real != nullptr ? real(buffer, returned_length) : FALSE;
    }
    if (returned_length == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> records =
        BuildGuestLegacyRecords(setting.topology);
    const DWORD required = static_cast<DWORD>(records.size() * sizeof(records.front()));
    if (buffer == nullptr || *returned_length < required) {
        *returned_length = required;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    std::memcpy(buffer, records.data(), required);
    *returned_length = required;
    return TRUE;
}

extern "C" BOOL WINAPI HleGetLogicalProcessorInformationEx(
    LOGICAL_PROCESSOR_RELATIONSHIP relationship,
    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buffer, PDWORD returned_length) {
    using Fn = BOOL(WINAPI*)(LOGICAL_PROCESSOR_RELATIONSHIP,
                             PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, PDWORD);
    static Fn real = Proc<Fn>("kernel32.dll", "GetLogicalProcessorInformationEx");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (!setting.enabled) {
        return real != nullptr ? real(relationship, buffer, returned_length) : FALSE;
    }
    const bool supported =
        relationship == RelationProcessorCore || relationship == RelationNumaNode ||
        relationship == RelationCache || relationship == RelationProcessorPackage ||
        relationship == RelationGroup || relationship == RelationProcessorDie ||
        relationship == RelationNumaNodeEx || relationship == RelationProcessorModule ||
        relationship == RelationAll;
    if (!supported) {
        // Never answer an unsupported relationship from the host: the host's
        // own topology is exactly what this hook exists to keep out of a title.
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const std::vector<uint8_t> records =
        BuildGuestRelationRecords(setting.topology, relationship);
    return ServeGuestExRecords(records, buffer, returned_length);
}

extern "C" DWORD WINAPI HleGetActiveProcessorCount(WORD group) {
    using Fn = DWORD(WINAPI*)(WORD);
    static Fn real = Proc<Fn>("kernel32.dll", "GetActiveProcessorCount");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (!setting.enabled) return real != nullptr ? real(group) : 0;
    if (group == 0 || group == ALL_PROCESSOR_GROUPS) {
        return static_cast<DWORD>(setting.topology.logical_processor_count());
    }
    return 0;
}

extern "C" DWORD WINAPI HleGetMaximumProcessorCount(WORD group) {
    using Fn = DWORD(WINAPI*)(WORD);
    static Fn real = Proc<Fn>("kernel32.dll", "GetMaximumProcessorCount");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (!setting.enabled) return real != nullptr ? real(group) : 0;
    if (group == 0 || group == ALL_PROCESSOR_GROUPS) {
        return static_cast<DWORD>(setting.topology.logical_processor_count());
    }
    return 0;
}

extern "C" WORD WINAPI HleGetActiveProcessorGroupCount() {
    using Fn = WORD(WINAPI*)();
    static Fn real = Proc<Fn>("kernel32.dll", "GetActiveProcessorGroupCount");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (!setting.enabled) return real != nullptr ? real() : 0;
    return 1;
}

extern "C" WORD WINAPI HleGetMaximumProcessorGroupCount() {
    using Fn = WORD(WINAPI*)();
    static Fn real = Proc<Fn>("kernel32.dll", "GetMaximumProcessorGroupCount");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (!setting.enabled) return real != nullptr ? real() : 0;
    return 1;
}

extern "C" BOOL WINAPI HleGetProcessAffinityMask(HANDLE process, PDWORD_PTR process_mask,
                                                  PDWORD_PTR system_mask) {
    using Fn = BOOL(WINAPI*)(HANDLE, PDWORD_PTR, PDWORD_PTR);
    static Fn real = Proc<Fn>("kernel32.dll", "GetProcessAffinityMask");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (!setting.enabled) {
        return real != nullptr ? real(process, process_mask, system_mask) : FALSE;
    }
    if (process_mask == nullptr || system_mask == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const DWORD_PTR mask = static_cast<DWORD_PTR>(setting.topology.active_mask());
    *process_mask = mask;
    *system_mask = mask;
    return TRUE;
}

extern "C" DWORD WINAPI HleGetCurrentProcessorNumber() {
    using Fn = DWORD(WINAPI*)();
    static Fn real = Proc<Fn>("kernel32.dll", "GetCurrentProcessorNumber");
    const GuestTopologySetting setting = CurrentGuestTopology();
    const DWORD host = real != nullptr ? real() : 0;
    if (!setting.enabled) return host;
    const uint32_t logical = setting.topology.logical_processor_count();
    return logical == 0 ? 0 : host % logical;
}

extern "C" void WINAPI HleGetCurrentProcessorNumberEx(PPROCESSOR_NUMBER processor_number) {
    using Fn = void(WINAPI*)(PPROCESSOR_NUMBER);
    static Fn real = Proc<Fn>("kernel32.dll", "GetCurrentProcessorNumberEx");
    const GuestTopologySetting setting = CurrentGuestTopology();
    if (real != nullptr) real(processor_number);
    if (!setting.enabled || processor_number == nullptr) return;
    const uint32_t logical = setting.topology.logical_processor_count();
    processor_number->Group = 0;
    if (logical != 0) processor_number->Number = static_cast<BYTE>(processor_number->Number % logical);
    processor_number->Reserved = 0;
}
#endif  // _WIN32

// ---------------------------------------------------------------------------
// The sync-object trace hooks
//
// The i328 boot stalls with twelve job-system threads parked on semaphores
// nothing signals. These hooks are the observation, not a behaviour change:
// every one calls the real host API through, and logs only when the run armed
// BLACKWALL_SYNC_TRACE. The caller line is the return address into the guest,
// which is what names the guest code that creates and signals the objects.
// ---------------------------------------------------------------------------

bool SyncTraceEnabled() {
    static bool enabled = [] {
        const char* text = std::getenv("BLACKWALL_SYNC_TRACE");
        return text != nullptr && text[0] == '1' && text[1] == '\0';
    }();
    return enabled;
}

// The caller a hook reports is the first return address on its own stack that
// lies inside the guest image. The direct return address is the tracing thunk
// the armed start-up trace put in the IAT slot (a host allocation), so the
// guest call site sits one frame above it; the walk finds whichever of the two
// applies. A caller outside the guest entirely (a shim or the runner itself)
// prints as its raw address.
uintptr_t SyncCallerAddress() {
    runtime::StackFrameRecord frames[16];
    const unsigned walked = runtime::CaptureOwnStack(frames, 16);
    for (unsigned i = 0; i < walked; ++i) {
        const uintptr_t address = static_cast<uintptr_t>(frames[i].rip);
        if (address >= kGuestBase && address < kGuestLimit) {
            return address;
        }
    }
    // No guest frame: the direct return address is the honest answer.
    const void* caller = _ReturnAddress();
    return reinterpret_cast<uintptr_t>(caller);
}

void SyncLog(const char* format, ...) {
    if (!SyncTraceEnabled()) return;
    char body[256];
    va_list args;
    va_start(args, format);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, format, args);
    va_end(args);
    char line[320];
    // The caller piece lands between the prefix and the body.
    const uintptr_t address = SyncCallerAddress();
    char caller_piece[40];
    if (address >= kGuestBase && address < kGuestLimit) {
        _snprintf_s(caller_piece, sizeof(caller_piece), _TRUNCATE, "caller=guest+0x%llX",
                    static_cast<unsigned long long>(address - kGuestBase));
    } else {
        _snprintf_s(caller_piece, sizeof(caller_piece), _TRUNCATE, "caller=%llX",
                    static_cast<unsigned long long>(address));
    }
    _snprintf_s(line, sizeof(line), _TRUNCATE, "[Blackwall][sync] %s %s\n", body,
                caller_piece);
    std::fputs(line, stderr);
    std::fflush(stderr);
}

extern "C" HANDLE WINAPI HleCreateSemaphoreExW(LPSECURITY_ATTRIBUTES attributes,
                                                LONG initial, LONG maximum,
                                                LPCWSTR name, DWORD flags,
                                                DWORD access) {
    using Fn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LONG, LONG, LPCWSTR, DWORD, DWORD);
    static Fn real = Proc<Fn>("kernel32.dll", "CreateSemaphoreExW");
    HANDLE result = real ? real(attributes, initial, maximum, name, flags, access) : nullptr;
    SyncLog("CreateSemaphoreExW initial=%ld max=%ld name=%p -> %p", initial, maximum,
            reinterpret_cast<const void*>(name), reinterpret_cast<void*>(result));
    return result;
}

extern "C" HANDLE WINAPI HleCreateSemaphoreW(LPSECURITY_ATTRIBUTES attributes, LONG initial,
                                              LONG maximum, LPCWSTR name) {
    using Fn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LONG, LONG, LPCWSTR);
    static Fn real = Proc<Fn>("kernelbase.dll", "CreateSemaphoreW");
    HANDLE result = real ? real(attributes, initial, maximum, name) : nullptr;
    SyncLog("CreateSemaphoreW initial=%ld max=%ld name=%p -> %p", initial, maximum,
            reinterpret_cast<const void*>(name), reinterpret_cast<void*>(result));
    return result;
}

extern "C" HANDLE WINAPI HleCreateEventW(LPSECURITY_ATTRIBUTES attributes, BOOL manual_reset,
                                          BOOL initial_state, LPCWSTR name) {
    using Fn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);
    static Fn real = Proc<Fn>("kernel32.dll", "CreateEventW");
    HANDLE result = real ? real(attributes, manual_reset, initial_state, name) : nullptr;
    SyncLog("CreateEventW manual=%d initial=%d name=%p -> %p", manual_reset, initial_state,
            reinterpret_cast<const void*>(name), reinterpret_cast<void*>(result));
    return result;
}

extern "C" HANDLE WINAPI HleCreateEventA(LPSECURITY_ATTRIBUTES attributes, BOOL manual_reset,
                                          BOOL initial_state, LPCSTR name) {
    using Fn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCSTR);
    static Fn real = Proc<Fn>("kernel32.dll", "CreateEventA");
    HANDLE result = real ? real(attributes, manual_reset, initial_state, name) : nullptr;
    SyncLog("CreateEventA manual=%d initial=%d name=%p -> %p", manual_reset, initial_state,
            reinterpret_cast<const void*>(name), reinterpret_cast<void*>(result));
    return result;
}

extern "C" BOOL WINAPI HleSetEvent(HANDLE event) {
    using Fn = BOOL(WINAPI*)(HANDLE);
    static Fn real = Proc<Fn>("kernel32.dll", "SetEvent");
    const BOOL result = real ? real(event) : FALSE;
    SyncLog("SetEvent handle=%p -> %d", reinterpret_cast<void*>(event),
            static_cast<int>(result));
    return result;
}

extern "C" BOOL WINAPI HleResetEvent(HANDLE event) {
    using Fn = BOOL(WINAPI*)(HANDLE);
    static Fn real = Proc<Fn>("kernel32.dll", "ResetEvent");
    const BOOL result = real ? real(event) : FALSE;
    SyncLog("ResetEvent handle=%p -> %d", reinterpret_cast<void*>(event),
            static_cast<int>(result));
    return result;
}

extern "C" BOOL WINAPI HleReleaseSemaphore(HANDLE semaphore, LONG count,
                                            LPLONG previous) {
    using Fn = BOOL(WINAPI*)(HANDLE, LONG, LPLONG);
    static Fn real = Proc<Fn>("kernel32.dll", "ReleaseSemaphore");
    const BOOL result = real ? real(semaphore, count, previous) : FALSE;
    SyncLog("ReleaseSemaphore handle=%p count=%ld -> %d",
            reinterpret_cast<void*>(semaphore), count, static_cast<int>(result));
    return result;
}

extern "C" HANDLE WINAPI HleCreateThread(LPSECURITY_ATTRIBUTES attributes, SIZE_T stack,
                                          LPTHREAD_START_ROUTINE start, LPVOID parameter,
                                          DWORD flags, LPDWORD id_out) {
    using Fn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, SIZE_T, LPTHREAD_START_ROUTINE,
                               LPVOID, DWORD, LPDWORD);
    static Fn real = Proc<Fn>("kernel32.dll", "CreateThread");
    HANDLE result =
        real ? real(attributes, stack, start, parameter, flags, id_out) : nullptr;
    SyncLog("CreateThread start=%p param=%p -> %p", reinterpret_cast<void*>(start),
            parameter, reinterpret_cast<void*>(result));
    return result;
}

#endif  // _WIN32

// ---------------------------------------------------------------------------
// The table of the overrides
// ---------------------------------------------------------------------------

struct Entry {
    const char* dll;
    const char* symbol;
    void* address;
};

const Entry* Entries(size_t* count) {
    static const Entry kEntries[] = {
#if defined(_WIN32)
        // The virtual drives.
        {"kernel32.dll", "CreateFileW", reinterpret_cast<void*>(&HleCreateFileW)},
        {"kernel32.dll", "CreateFileA", reinterpret_cast<void*>(&HleCreateFileA)},
        {"kernel32.dll", "CreateFile2", reinterpret_cast<void*>(&HleCreateFile2)},
        {"kernel32.dll", "DeleteFileW", reinterpret_cast<void*>(&HleDeleteFileW)},
        {"kernel32.dll", "DeleteFileA", reinterpret_cast<void*>(&HleDeleteFileA)},
        {"kernel32.dll", "RemoveDirectoryW", reinterpret_cast<void*>(&HleRemoveDirectoryW)},
        {"kernel32.dll", "SetFileAttributesW", reinterpret_cast<void*>(&HleSetFileAttributesW)},
        {"kernel32.dll", "GetFileAttributesW", reinterpret_cast<void*>(&HleGetFileAttributesW)},
        {"kernel32.dll", "GetFileAttributesA", reinterpret_cast<void*>(&HleGetFileAttributesA)},
        {"kernel32.dll", "GetFileAttributesExW", reinterpret_cast<void*>(&HleGetFileAttributesExW)},
        {"kernel32.dll", "GetDiskFreeSpaceExW", reinterpret_cast<void*>(&HleGetDiskFreeSpaceExW)},
        {"kernel32.dll", "GetDiskFreeSpaceW", reinterpret_cast<void*>(&HleGetDiskFreeSpaceW)},
        {"kernel32.dll", "FindFirstFileW", reinterpret_cast<void*>(&HleFindFirstFileW)},
        {"kernel32.dll", "FindFirstFileExW", reinterpret_cast<void*>(&HleFindFirstFileExW)},
        {"kernel32.dll", "MoveFileExW", reinterpret_cast<void*>(&HleMoveFileExW)},
        {"kernel32.dll", "SetCurrentDirectoryA", reinterpret_cast<void*>(&HleSetCurrentDirectoryA)},
        {"kernel32.dll", "ReadFile", reinterpret_cast<void*>(&HleReadFile)},
        {"kernel32.dll", "WriteFile", reinterpret_cast<void*>(&HleWriteFile)},
        {"kernel32.dll", "CloseHandle", reinterpret_cast<void*>(&HleCloseHandle)},
        {"kernel32.dll", "RtlPcToFileHeader", reinterpret_cast<void*>(&HleRtlPcToFileHeader)},
        // The console's allocation types and its low-address habit.
        {"kernel32.dll", "VirtualAlloc", reinterpret_cast<void*>(&HleVirtualAlloc)},
        // F75 (#221): the permission changes the Zen 2 VEH emulator's
        // thread-local VirtualQuery cache has to hear about.
        {"kernel32.dll", "VirtualProtect", reinterpret_cast<void*>(&HleVirtualProtect)},
        {"kernel32.dll", "VirtualFree", reinterpret_cast<void*>(&HleVirtualFree)},
        // The console's thread affinity masks, re-planned onto the host's cores.
        {"kernel32.dll", "SetThreadAffinityMask",
         reinterpret_cast<void*>(&HleSetThreadAffinityMask)},
        {"kernel32.dll", "SetThreadGroupAffinity",
         reinterpret_cast<void*>(&HleSetThreadGroupAffinity)},
        // The console's CPU topology: the count and logical-processor tables a
        // title sizes its worker pools and masks from.
        {"kernel32.dll", "GetSystemInfo", reinterpret_cast<void*>(&HleGetSystemInfo)},
        {"kernel32.dll", "GetNativeSystemInfo",
         reinterpret_cast<void*>(&HleGetNativeSystemInfo)},
        {"kernel32.dll", "GetLogicalProcessorInformation",
         reinterpret_cast<void*>(&HleGetLogicalProcessorInformation)},
        {"kernel32.dll", "GetLogicalProcessorInformationEx",
         reinterpret_cast<void*>(&HleGetLogicalProcessorInformationEx)},
        {"kernel32.dll", "GetActiveProcessorCount",
         reinterpret_cast<void*>(&HleGetActiveProcessorCount)},
        {"kernel32.dll", "GetMaximumProcessorCount",
         reinterpret_cast<void*>(&HleGetMaximumProcessorCount)},
        {"kernel32.dll", "GetActiveProcessorGroupCount",
         reinterpret_cast<void*>(&HleGetActiveProcessorGroupCount)},
        {"kernel32.dll", "GetMaximumProcessorGroupCount",
         reinterpret_cast<void*>(&HleGetMaximumProcessorGroupCount)},
        {"kernel32.dll", "GetProcessAffinityMask",
         reinterpret_cast<void*>(&HleGetProcessAffinityMask)},
        {"kernel32.dll", "GetCurrentProcessorNumber",
         reinterpret_cast<void*>(&HleGetCurrentProcessorNumber)},
        {"kernel32.dll", "GetCurrentProcessorNumberEx",
         reinterpret_cast<void*>(&HleGetCurrentProcessorNumberEx)},
        // The sync-object trace hooks (BLACKWALL_SYNC_TRACE): pass-through
        // observation of the thread, semaphore and event calls the i328 boot
        // investigation needs, each logging its guest caller.
        {"kernel32.dll", "CreateThread", reinterpret_cast<void*>(&HleCreateThread)},
        {"kernel32.dll", "CreateSemaphoreExW",
         reinterpret_cast<void*>(&HleCreateSemaphoreExW)},
        {"kernelbase.dll", "CreateSemaphoreW",
         reinterpret_cast<void*>(&HleCreateSemaphoreW)},
        {"kernel32.dll", "CreateEventW", reinterpret_cast<void*>(&HleCreateEventW)},
        {"kernel32.dll", "CreateEventA", reinterpret_cast<void*>(&HleCreateEventA)},
        {"kernel32.dll", "SetEvent", reinterpret_cast<void*>(&HleSetEvent)},
        {"kernel32.dll", "ResetEvent", reinterpret_cast<void*>(&HleResetEvent)},
        {"kernel32.dll", "ReleaseSemaphore",
         reinterpret_cast<void*>(&HleReleaseSemaphore)},
#endif
        {"ucrtbase.dll", "_wfopen", reinterpret_cast<void*>(&HleWfopen)},
        {"ucrtbase.dll", "_wfopen_s", reinterpret_cast<void*>(&HleWfopenS)},
        {"ucrtbase.dll", "_wfsopen", reinterpret_cast<void*>(&HleWfsopen)},
        {"ucrtbase.dll", "fopen", reinterpret_cast<void*>(&HleFopen)},
        {"ucrtbase.dll", "fopen_s", reinterpret_cast<void*>(&HleFopenS)},
        {"ucrtbase.dll", "_open", reinterpret_cast<void*>(&HleOpen)},
        {"ucrtbase.dll", "_wopen", reinterpret_cast<void*>(&HleWopen)},
        {"ucrtbase.dll", "_wstat64", reinterpret_cast<void*>(&HleWstat64)},
        {"ucrtbase.dll", "_stat64i32", reinterpret_cast<void*>(&HleStat64i32)},
        {"ucrtbase.dll", "remove", reinterpret_cast<void*>(&HleRemove)},
        {"ucrtbase.dll", "_wchmod", reinterpret_cast<void*>(&HleWchmod)},
        {"ucrtbase.dll", "_wutime64", reinterpret_cast<void*>(&HleWutime64)},
        {"ucrtbase.dll", "fread", reinterpret_cast<void*>(&HleFread)},
#if defined(_WIN32)
        // The guest C++ throw, raised through the host runtime with the
        // throw site's image made to unwind first.
        {"vcruntime140.dll", "_CxxThrowException",
         reinterpret_cast<void*>(&HleCxxThrowException)},
#endif
        {"msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z",
         reinterpret_cast<void*>(&HleFiopenWide)},
        {"msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z",
         reinterpret_cast<void*>(&HleFiopen)},
#if defined(_WIN32)
        // The offline network.
        {"ws2_32.dll", "connect", reinterpret_cast<void*>(&HleConnect)},
        {"ws2_32.dll", "WSAConnect", reinterpret_cast<void*>(&HleWSAConnect)},
        {"ws2_32.dll", "WSAConnectByNameA", reinterpret_cast<void*>(&HleWSAConnectByNameA)},
        {"ws2_32.dll", "WSAConnectByNameW", reinterpret_cast<void*>(&HleWSAConnectByNameW)},
        {"ws2_32.dll", "WSAConnectByList", reinterpret_cast<void*>(&HleWSAConnectByList)},
        {"ws2_32.dll", "WSAJoinLeaf", reinterpret_cast<void*>(&HleWSAJoinLeaf)},
        {"ws2_32.dll", "WSAIoctl", reinterpret_cast<void*>(&HleWSAIoctl)},
        {"ws2_32.dll", "sendto", reinterpret_cast<void*>(&HleSendTo)},
        {"ws2_32.dll", "WSASendTo", reinterpret_cast<void*>(&HleWSASendTo)},
        {"ws2_32.dll", "bind", reinterpret_cast<void*>(&HleBind)},
        {"ws2_32.dll", "getaddrinfo", reinterpret_cast<void*>(&HleGetAddrInfo)},
        {"ws2_32.dll", "GetAddrInfoW", reinterpret_cast<void*>(&HleGetAddrInfoW)},
        {"ws2_32.dll", "gethostbyname", reinterpret_cast<void*>(&HleGetHostByName)},
        {"ws2_32.dll", "gethostbyaddr", reinterpret_cast<void*>(&HleGetHostByAddr)},
        {"ws2_32.dll", "getnameinfo", reinterpret_cast<void*>(&HleGetNameInfo)},
        {"ws2_32.dll", "GetNameInfoW", reinterpret_cast<void*>(&HleGetNameInfoW)},
        {"ws2_32.dll", "WSALookupServiceBeginA", reinterpret_cast<void*>(&HleWsaLookupServiceBeginA)},
        {"ws2_32.dll", "WSALookupServiceBeginW", reinterpret_cast<void*>(&HleWsaLookupServiceBeginW)},
        {"winhttp.dll", "WinHttpConnect", reinterpret_cast<void*>(&HleWinHttpConnect)},
        {"winhttp.dll", "WinHttpOpen", reinterpret_cast<void*>(&HleWinHttpOpen)},
        {"winhttp.dll", "WinHttpSetOption", reinterpret_cast<void*>(&HleWinHttpSetOption)},
        {"winhttp.dll", "WinHttpDetectAutoProxyConfigUrl",
         reinterpret_cast<void*>(&HleWinHttpDetectAutoProxyConfigUrl)},
        {"winhttp.dll", "WinHttpGetProxyForUrl", reinterpret_cast<void*>(&HleWinHttpGetProxyForUrl)},
        {"winhttp.dll", "WinHttpGetProxyForUrlEx", reinterpret_cast<void*>(&HleWinHttpGetProxyForUrlEx)},
        // The console's identity in the registry.
        {"advapi32.dll", "RegOpenKeyW", reinterpret_cast<void*>(&HleRegOpenKeyW)},
        {"advapi32.dll", "RegOpenKeyExW", reinterpret_cast<void*>(&HleRegOpenKeyExW)},
        {"advapi32.dll", "RegQueryValueExW", reinterpret_cast<void*>(&HleRegQueryValueExW)},
        {"advapi32.dll", "RegCloseKey", reinterpret_cast<void*>(&HleRegCloseKey)},
        // The GUID calls of `rpcrt4.dll`.
        {"rpcrt4.dll", "UuidCreate", reinterpret_cast<void*>(&HleUuidCreate)},
        {"rpcrt4.dll", "UuidCreateSequential", reinterpret_cast<void*>(&HleUuidCreateSequential)},
        {"rpcrt4.dll", "UuidFromStringA", reinterpret_cast<void*>(&HleUuidFromStringA)},
        {"rpcrt4.dll", "UuidFromStringW", reinterpret_cast<void*>(&HleUuidFromStringW)},
        {"rpcrt4.dll", "UuidToStringA", reinterpret_cast<void*>(&HleUuidToStringA)},
        {"rpcrt4.dll", "UuidToStringW", reinterpret_cast<void*>(&HleUuidToStringW)},
        {"rpcrt4.dll", "RpcStringFreeA", reinterpret_cast<void*>(&HleRpcStringFreeA)},
        {"rpcrt4.dll", "RpcStringFreeW", reinterpret_cast<void*>(&HleRpcStringFreeW)},
#endif  // _WIN32
    };
    *count = sizeof(kEntries) / sizeof(kEntries[0]);
    return kEntries;
}

// The Winsock imports by ordinal; the Winsock 1.1 numbers are fixed.
struct OrdinalEntry {
    const char* dll;
    uint16_t ordinal;
    const char* symbol;
};

const OrdinalEntry* OrdinalEntries(size_t* count) {
#if defined(_WIN32)
    static const OrdinalEntry kEntries[] = {
        {"ws2_32.dll", 2, "bind"},
        {"ws2_32.dll", 4, "connect"},
        {"ws2_32.dll", 20, "sendto"},
        {"ws2_32.dll", 51, "gethostbyaddr"},
        {"ws2_32.dll", 52, "gethostbyname"},
        {"ws2_32.dll", 102, "WSAAsyncGetHostByAddr"},
        {"ws2_32.dll", 103, "WSAAsyncGetHostByName"},
    };
    *count = sizeof(kEntries) / sizeof(kEntries[0]);
    return kEntries;
#else
    *count = 0;
    return nullptr;
#endif
}

}  // namespace

#if defined(_WIN32)
// The test entry points: the same hook bodies a guest IAT slot binds to.
void* TestCreateThread(void* attributes, size_t stack, void* start, void* parameter,
                       uint32_t flags, uint32_t* id_out) {
    return HleCreateThread(static_cast<LPSECURITY_ATTRIBUTES>(attributes), stack,
                           reinterpret_cast<LPTHREAD_START_ROUTINE>(start), parameter,
                           flags, reinterpret_cast<LPDWORD>(id_out));
}

void* TestCreateSemaphoreW(void* attributes, int32_t initial, int32_t maximum,
                           const wchar_t* name) {
    return HleCreateSemaphoreW(static_cast<LPSECURITY_ATTRIBUTES>(attributes), initial,
                               maximum, name);
}

int32_t TestSetEvent(void* event) {
    return static_cast<int32_t>(HleSetEvent(static_cast<HANDLE>(event)));
}

int32_t TestResetEvent(void* event) {
    return static_cast<int32_t>(HleResetEvent(static_cast<HANDLE>(event)));
}

int32_t TestReleaseSemaphore(void* semaphore, int32_t count, int32_t* previous) {
    LONG before = 0;
    const BOOL ok = HleReleaseSemaphore(static_cast<HANDLE>(semaphore), count, &before);
    if (previous) *previous = before;
    return static_cast<int32_t>(ok);
}

void SetGuestCpuTopologyForTest(uint32_t physical_cores, uint32_t threads_per_core, bool enabled) {
    g_guest_topology_configured.store(true, std::memory_order_relaxed);
    GuestTopologySetting setting;
    setting.topology.physical_cores = std::max<uint32_t>(1, physical_cores);
    setting.topology.threads_per_core = std::max<uint32_t>(1, threads_per_core);
    setting.topology.cache_complexes = kConsoleCacheComplexes;
    setting.enabled = enabled;
    setting.valid = true;
    std::lock_guard<std::mutex> lock(GuestTopologyMutex());
    GuestTopologyState() = setting;
}

void TestGetSystemInfo(void* system_info) {
    HleGetSystemInfo(static_cast<LPSYSTEM_INFO>(system_info));
}

void TestGetNativeSystemInfo(void* system_info) {
    HleGetNativeSystemInfo(static_cast<LPSYSTEM_INFO>(system_info));
}

uint8_t TestGetLogicalProcessorInformation(void* buffer, uint32_t* returned_length) {
    DWORD length = returned_length != nullptr ? static_cast<DWORD>(*returned_length) : 0;
    const BOOL ok = HleGetLogicalProcessorInformation(
        static_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION>(buffer), &length);
    if (returned_length != nullptr) *returned_length = length;
    return ok != FALSE ? 1 : 0;
}

uint8_t TestGetLogicalProcessorInformationEx(int32_t relationship, void* buffer,
                                             uint32_t* returned_length) {
    DWORD length = returned_length != nullptr ? static_cast<DWORD>(*returned_length) : 0;
    const BOOL ok = HleGetLogicalProcessorInformationEx(
        static_cast<LOGICAL_PROCESSOR_RELATIONSHIP>(relationship),
        static_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer), &length);
    if (returned_length != nullptr) *returned_length = length;
    return ok != FALSE ? 1 : 0;
}

uint32_t TestGetActiveProcessorCount(uint32_t group) {
    return static_cast<uint32_t>(HleGetActiveProcessorCount(static_cast<WORD>(group)));
}

uint32_t TestGetMaximumProcessorCount(uint32_t group) {
    return static_cast<uint32_t>(HleGetMaximumProcessorCount(static_cast<WORD>(group)));
}

uint32_t TestGetActiveProcessorGroupCount() {
    return static_cast<uint32_t>(HleGetActiveProcessorGroupCount());
}

uint32_t TestGetMaximumProcessorGroupCount() {
    return static_cast<uint32_t>(HleGetMaximumProcessorGroupCount());
}

uint8_t TestGetProcessAffinityMask(uint64_t* process_mask, uint64_t* system_mask) {
    DWORD_PTR process_value = 0;
    DWORD_PTR system_value = 0;
    const BOOL ok = HleGetProcessAffinityMask(GetCurrentProcess(), &process_value, &system_value);
    if (process_mask != nullptr) *process_mask = static_cast<uint64_t>(process_value);
    if (system_mask != nullptr) *system_mask = static_cast<uint64_t>(system_value);
    return ok != FALSE ? 1 : 0;
}

uint32_t TestGetCurrentProcessorNumber() {
    return static_cast<uint32_t>(HleGetCurrentProcessorNumber());
}

uint8_t TestGetCurrentProcessorNumberEx(void* processor_number) {
    if (processor_number == nullptr) return 0;
    HleGetCurrentProcessorNumberEx(static_cast<PPROCESSOR_NUMBER>(processor_number));
    return 1;
}

uint64_t TestSetThreadAffinityMask(void* thread_handle, uint64_t console_mask) {
    return static_cast<uint64_t>(HleSetThreadAffinityMask(
        static_cast<HANDLE>(thread_handle), static_cast<DWORD_PTR>(console_mask)));
}
#endif  // _WIN32

#if !defined(_WIN32)
void SetGuestCpuTopologyForTest(uint32_t, uint32_t, bool) {}
uint64_t TestSetThreadAffinityMask(void*, uint64_t) { return 0; }
#endif

void* LookupOverride(
    const std::string& dll_lower,
    const std::string& symbol,
    bool by_ordinal,
    uint16_t ordinal) {
    size_t count = 0;
    if (by_ordinal) {
        const OrdinalEntry* entries = OrdinalEntries(&count);
        for (size_t i = 0; i < count; ++i) {
            if (entries[i].dll == dll_lower && entries[i].ordinal == ordinal) {
                return LookupOverride(dll_lower, entries[i].symbol, false, 0);
            }
        }
        return nullptr;
    }
    const Entry* entries = Entries(&count);
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].dll == dll_lower && symbol == entries[i].symbol) {
            return entries[i].address;
        }
    }
    return nullptr;
}

void SetSeriesX(bool series_x) { g_series_x = series_x; }

bool IsSeriesX() { return g_series_x; }

void SetThreadPlacementEnabled(bool enabled, const std::string& core_selection,
                               const std::string& reserved_cores) {
    g_placement_configured.store(true, std::memory_order_relaxed);
    ThreadPlacementService::Instance().Configure(enabled, core_selection, reserved_cores);
}

bool ThreadPlacementEnabled() { return ThreadPlacementService::Instance().enabled(); }

bool MountDrive(char letter, const std::wstring& root) {
    if (letter < 'A' || letter > 'Z' || root.empty()) {
        return false;
    }
    const std::wstring wide = RootWide(root);
    if (HasMountedDrive(static_cast<wchar_t>(letter))) {
        return false;
    }
    // A letter the host uses itself is not taken.
#if defined(_WIN32)
    const DWORD mask = GetLogicalDrives();
    if ((mask >> (letter - 'A')) & 1u) {
        return false;
    }
#endif
    StoreMountedDrive(static_cast<wchar_t>(letter), wide);
    return true;
}

void MountDriveAt(char letter, const std::wstring& root) {
    if (letter < 'A' || letter > 'Z') {
        return;
    }
    const std::wstring wide = RootWide(root);
    EraseMountedDrive(static_cast<wchar_t>(letter));
    StoreMountedDrive(static_cast<wchar_t>(letter), wide);
}

void UnmountAll() { ClearMountedDrives(); }

std::wstring TranslatePath(const wchar_t* path) {
    if (!path) {
        return std::wstring();
    }
    return TranslateOnto(std::wstring(path));
}

}  // namespace blackwall::hle
