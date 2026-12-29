// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/unbuffered_file.h"

#include <mutex>
#include <unordered_map>

namespace blackwall::runtime::unbuffered_file {
#if defined(_WIN32)
namespace {

struct Record {
    DWORD desired_access = 0;
    DWORD share_mode = 0;
    // The buffered reopen of the same file, made on the first fallback and
    // kept for the life of the original handle. Null until then.
    HANDLE buffered = nullptr;
    // Where the next synchronous replay reads from. The original unbuffered
    // handle cannot advance its own pointer by an unaligned distance, so the
    // fallback keeps the position here instead; valid once a synchronous
    // replay has run.
    LARGE_INTEGER logical_position{};
    bool logical_valid = false;
};

std::mutex& StateMutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<HANDLE, Record>& Records() {
    static std::unordered_map<HANDLE, Record> records;
    return records;
}

uint64_t g_fallback_count = 0;

using ReOpenFileFn = HANDLE(WINAPI*)(HANDLE, DWORD, DWORD, DWORD);

ReOpenFileFn HostReOpenFile() {
    static ReOpenFileFn fn = []() -> ReOpenFileFn {
        const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        return kernel32 ? reinterpret_cast<ReOpenFileFn>(
                              reinterpret_cast<void*>(GetProcAddress(kernel32, "ReOpenFile")))
                        : nullptr;
    }();
    return fn;
}

// Releases a record's buffered reopen, if one exists, and drops the record.
// The caller holds the state mutex.
void DropRecord(HANDLE handle) {
    auto& records = Records();
    const auto it = records.find(handle);
    if (it == records.end()) {
        return;
    }
    if (it->second.buffered != nullptr) {
        CloseHandle(it->second.buffered);
    }
    records.erase(it);
}

// The caller's OVERLAPPED as a completed host request leaves it: the status
// in Internal, the byte count in InternalHigh and the event signalled, so a
// caller blocked on GetOverlappedResult or WaitForSingleObject sees the
// request finish.
void CompleteOverlapped(LPOVERLAPPED overlapped, DWORD status, DWORD bytes) {
    if (!overlapped) {
        return;
    }
    overlapped->Internal = static_cast<ULONG_PTR>(status);
    overlapped->InternalHigh = static_cast<ULONG_PTR>(bytes);
    if (overlapped->hEvent) {
        SetEvent(overlapped->hEvent);
    }
}

LARGE_INTEGER OffsetOf(const OVERLAPPED& overlapped) {
    LARGE_INTEGER offset{};
    offset.QuadPart = (static_cast<ULONGLONG>(overlapped.OffsetHigh) << 32) |
                      static_cast<ULONGLONG>(overlapped.Offset);
    return offset;
}

// Positions `handle` at `offset` from the start of the file. False when the
// host refuses, with the thread's last error left as the host left it.
bool SeekTo(HANDLE handle, LARGE_INTEGER offset) {
    LARGE_INTEGER moved{};
    const BOOL ok = SetFilePointerEx(handle, offset, &moved, FILE_BEGIN);
    return ok != FALSE;
}

LARGE_INTEGER PositionOf(HANDLE handle, bool* ok) {
    LARGE_INTEGER position{};
    position.QuadPart = -1;
    LARGE_INTEGER zero{};
    zero.QuadPart = 0;
    if (!SetFilePointerEx(handle, zero, &position, FILE_CURRENT)) {
        *ok = false;
    } else {
        *ok = true;
    }
    return position;
}

// Replays a synchronous read on the buffered handle. The start is whichever
// is further: the original handle's live position (a native aligned read or
// an aligned seek the guest performed moved it) or the logical position the
// previous replay left, since the original handle cannot hold an unaligned
// one. The whole call runs under the state mutex, so two concurrent replays
// of one handle cannot both serve the same range.
BOOL ReplaySync(HANDLE original, Record& record, LPVOID buffer, DWORD length,
                LPDWORD read) {
    bool positioned = false;
    LARGE_INTEGER start = PositionOf(original, &positioned);
    if (!positioned) {
        return FALSE;
    }
    if (record.logical_valid && record.logical_position.QuadPart > start.QuadPart) {
        start = record.logical_position;
    }
    if (!SeekTo(record.buffered, start)) {
        return FALSE;
    }
    DWORD got = 0;
    const BOOL ok = ReadFile(record.buffered, buffer, length, &got, nullptr);
    if (!ok) {
        return FALSE;
    }
    if (read) {
        *read = got;
    }
    record.logical_position.QuadPart = start.QuadPart + static_cast<LONGLONG>(got);
    record.logical_valid = true;
    return TRUE;
}

// Replays an overlapped read on the buffered handle (a synchronous one,
// since ReOpenFile with no flags drops the overlapped flag) at the caller's
// offset, then completes the caller's OVERLAPPED: a real end of file is
// ERROR_HANDLE_EOF with the event signalled, anything else is its host
// status. A zero-byte read at or past the end of the file is EOF, which is
// what a synchronous handle reports and what an overlapped caller reads out
// of the completion status.
BOOL ReplayOverlapped(HANDLE buffered, LPVOID buffer, DWORD length, LPDWORD read,
                      LPOVERLAPPED overlapped) {
    if (!SeekTo(buffered, OffsetOf(*overlapped))) {
        const DWORD seek_error = GetLastError();
        CompleteOverlapped(overlapped, seek_error, 0);
        SetLastError(seek_error);
        return FALSE;
    }
    DWORD got = 0;
    const BOOL ok = ReadFile(buffered, buffer, length, &got, nullptr);
    if (!ok) {
        const DWORD error = GetLastError();
        CompleteOverlapped(overlapped, error, 0);
        SetLastError(error);
        return FALSE;
    }
    if (got == 0 && length != 0) {
        CompleteOverlapped(overlapped, ERROR_HANDLE_EOF, 0);
        SetLastError(ERROR_HANDLE_EOF);
        return FALSE;
    }
    if (read) {
        *read = got;
    }
    CompleteOverlapped(overlapped, NO_ERROR, got);
    SetLastError(NO_ERROR);
    return TRUE;
}

}  // namespace

void NoteGuestOpen(HANDLE handle, DWORD desired_access, DWORD share_mode, DWORD flags) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return;
    }
    if ((flags & FILE_FLAG_NO_BUFFERING) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(StateMutex());
    // A handle value the host handed out again after a close replaces the
    // stale record; the old buffered reopen, if any, would never be closed
    // by the guest that closed the old handle.
    DropRecord(handle);
    Record record;
    record.desired_access = desired_access;
    record.share_mode = share_mode;
    Records()[handle] = record;
}

void NoteGuestClose(HANDLE handle) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return;
    }
    std::lock_guard<std::mutex> lock(StateMutex());
    DropRecord(handle);
}

bool TryBufferedFallback(HANDLE file, LPVOID buffer, DWORD length, LPDWORD read,
                         LPOVERLAPPED overlapped, BOOL* out_result) {
    if (out_result == nullptr || file == nullptr || file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const ReOpenFileFn reopen = HostReOpenFile();
    if (reopen == nullptr) {
        return false;
    }

    HANDLE buffered = nullptr;
    {
        std::lock_guard<std::mutex> lock(StateMutex());
        auto& records = Records();
        const auto it = records.find(file);
        if (it == records.end()) {
            return false;
        }
        // The whole replay runs under the state mutex: the record's logical
        // position is what keeps a chain of unaligned synchronous reads
        // moving, and two concurrent replays must not serve the same range.
        if (it->second.buffered != nullptr) {
            buffered = it->second.buffered;
        } else {
            // ReOpenFile keeps the file object and drops the buffering
            // contract: the same file, readable without alignment or EOF
            // restrictions. It must fail once the original handle is gone,
            // which is what keeps a record whose guest closed its handle
            // honestly.
            buffered = reopen(file, it->second.desired_access, it->second.share_mode, 0);
            if (buffered == nullptr || buffered == INVALID_HANDLE_VALUE) {
                // The host's own ERROR_INVALID_PARAMETER stands; nothing
                // here is better placed to explain it.
                records.erase(it);
                return false;
            }
            it->second.buffered = buffered;
        }
        ++g_fallback_count;

        *out_result = overlapped != nullptr
                          ? ReplayOverlapped(buffered, buffer, length, read, overlapped)
                          : ReplaySync(file, it->second, buffer, length, read);
        return true;
    }
}

size_t RegisteredHandleCount() {
    std::lock_guard<std::mutex> lock(StateMutex());
    return Records().size();
}

uint64_t FallbackCount() {
    std::lock_guard<std::mutex> lock(StateMutex());
    return g_fallback_count;
}

void ResetForTest() {
    std::lock_guard<std::mutex> lock(StateMutex());
    for (auto& entry : Records()) {
        if (entry.second.buffered != nullptr) {
            CloseHandle(entry.second.buffered);
        }
    }
    Records().clear();
}
#else
size_t RegisteredHandleCount() {
    return 0;
}

uint64_t FallbackCount() {
    return 0;
}

void ResetForTest() {}
#endif

}  // namespace blackwall::runtime::unbuffered_file
