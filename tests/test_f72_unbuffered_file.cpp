// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The unbuffered `ReadFile` fallback (F72, issue #218).
//
// What has to hold:
//   * a `FILE_FLAG_NO_BUFFERING` open the guest makes is recorded, and a
//     plain open is not;
//   * a synchronous read the unbuffered handle refuses with
//     `ERROR_INVALID_PARAMETER` (an unaligned buffer, or a read past the end
//     of the file) is replayed on a buffered reopen of the same file and
//     answers the way the console did: bytes, or a clean end of file;
//   * the original handle's file pointer moves past what was read, so the
//     guest's own bookkeeping stays true;
//   * an overlapped read the unbuffered handle refuses completes the
//     caller's OVERLAPPED exactly as a completed host request would: status
//     in Internal, the byte count in InternalHigh, the event signalled, and
//     an end of file as ERROR_HANDLE_EOF;
//   * the buffered reopen dies with the guest handle (the CloseHandle hook),
//     and the table empties.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/runtime/hle_api.h"
#include "blackwall/runtime/unbuffered_file.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::fprintf(stderr, "[f72-unbuffered] FAILED: %s at %s:%d\n",      \
                         #cond, __FILE__, __LINE__);                            \
            ++g_failures;                                                       \
        }                                                                       \
    } while (0)

#define FAIL(msg)                                                               \
    do {                                                                        \
        std::fprintf(stderr, "[f72-unbuffered] FAILED: %s at %s:%d\n",          \
                     msg, __FILE__, __LINE__);                                  \
        ++g_failures;                                                           \
    } while (0)

using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using CloseHandleFn = BOOL(WINAPI*)(HANDLE);

void* OverrideFn(const char* dll, const char* symbol) {
    return blackwall::hle::LookupOverride(dll, symbol, false, 0);
}

const wchar_t* TempPath(wchar_t* buf) {
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    GetTempFileNameW(dir, L"f72ub", 0, buf);
    return buf;
}

// Writes `bytes` into a new temp file and returns its path.
std::wstring MakeFile(const std::vector<uint8_t>& bytes) {
    wchar_t path[MAX_PATH];
    TempPath(path);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(f != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    if (!bytes.empty()) {
        WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    }
    CloseHandle(f);
    CHECK(written == bytes.size() || bytes.empty());
    return path;
}

// A sector-aligned scratch buffer, since the unbuffered handle also rejects
// misaligned buffers for reads the fallback is not meant to answer for.
struct PageBuffer {
    PageBuffer() : data(nullptr) {
        data = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
                                                  PAGE_READWRITE));
    }
    ~PageBuffer() {
        if (data) {
            VirtualFree(data, 0, MEM_RELEASE);
        }
    }
    uint8_t* data;
};

}  // namespace

int main() {
    using namespace blackwall::runtime::unbuffered_file;

    auto read_fn = reinterpret_cast<ReadFileFn>(OverrideFn("kernel32.dll", "ReadFile"));
    auto close_fn = reinterpret_cast<CloseHandleFn>(OverrideFn("kernel32.dll", "CloseHandle"));
    CHECK(read_fn != nullptr);
    CHECK(close_fn != nullptr);

    ResetForTest();
    const uint64_t fallbacks_at_start = FallbackCount();

    // 8 KiB of pattern: two sectors at least, so reads can end inside it.
    std::vector<uint8_t> content(8192);
    for (size_t i = 0; i < content.size(); ++i) {
        content[i] = static_cast<uint8_t>(i * 31u + 7u);
    }
    const std::wstring path = MakeFile(content);

    // A plain open is not recorded.
    {
        HANDLE plain = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(plain != INVALID_HANDLE_VALUE);
        const size_t before = RegisteredHandleCount();
        NoteGuestOpen(plain, GENERIC_READ, FILE_SHARE_READ, FILE_ATTRIBUTE_NORMAL);
        CHECK(RegisteredHandleCount() == before);
        NoteGuestClose(plain);
        CloseHandle(plain);
    }

    // The unbuffered open is recorded.
    HANDLE unbuffered = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
    CHECK(unbuffered != INVALID_HANDLE_VALUE);
    const size_t before = RegisteredHandleCount();
    NoteGuestOpen(unbuffered, GENERIC_READ, FILE_SHARE_READ, FILE_FLAG_NO_BUFFERING);
    CHECK(RegisteredHandleCount() == before + 1);

    // An unbuffered handle really refuses the unaligned read the host way:
    // the contract the fallback exists to repair. This goes around the hook,
    // straight to the host ReadFile.
    auto raw_read = reinterpret_cast<ReadFileFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "ReadFile")));
    CHECK(raw_read != nullptr);
    {
        uint8_t small[100];
        DWORD got = 0;
        const BOOL ok = raw_read(unbuffered, small, sizeof(small), &got, nullptr);
        const DWORD error = GetLastError();
        CHECK(!ok);
        CHECK(error == ERROR_INVALID_PARAMETER);
    }

    // Synchronous fallback: the same unaligned read through the hook now
    // answers with bytes, and a following unaligned read continues from
    // where the first stopped. The original unbuffered handle cannot hold
    // an unaligned file pointer (the host refuses to move one by an
    // unaligned distance), so the fallback keeps its own logical position.
    {
        uint8_t small[100] = {};
        DWORD got = 0;
        const BOOL ok = read_fn(unbuffered, small, sizeof(small), &got, nullptr);
        CHECK(ok);
        CHECK(got == sizeof(small));
        for (size_t i = 0; i < sizeof(small); ++i) {
            if (small[i] != content[i]) {
                FAIL("sync fallback read wrong bytes");
                break;
            }
        }
        CHECK(FallbackCount() == fallbacks_at_start + 1);

        uint8_t next[100] = {};
        DWORD got2 = 0;
        CHECK(read_fn(unbuffered, next, sizeof(next), &got2, nullptr));
        CHECK(got2 == sizeof(next));
        for (size_t i = 0; i < sizeof(next); ++i) {
            if (next[i] != content[sizeof(small) + i]) {
                FAIL("sequential fallback read did not continue");
                break;
            }
        }
        CHECK(FallbackCount() == fallbacks_at_start + 2);
    }

    // Synchronous fallback past the end of the file: a short count, the way
    // a buffered handle answers, not ERROR_INVALID_PARAMETER. The seek is
    // the last full sector, so the read starts inside the file and asks for
    // more than is left. (The original unbuffered handle only accepts
    // aligned seeks, so an unaligned past-EOF case is the overlapped one
    // below, where the offset travels in the OVERLAPPED.)
    {
        LARGE_INTEGER last_sector{};
        last_sector.QuadPart = static_cast<LONGLONG>(content.size() - 512);
        CHECK(SetFilePointerEx(unbuffered, last_sector, nullptr, FILE_BEGIN));
        PageBuffer page;
        CHECK(page.data != nullptr);
        DWORD got = 0;
        const BOOL ok = read_fn(unbuffered, page.data, 1024, &got, nullptr);
        CHECK(ok);
        CHECK(got == 512);
        for (size_t i = 0; i < 512; ++i) {
            if (page.data[i] != content[content.size() - 512 + i]) {
                FAIL("past-EOF fallback read wrong bytes");
                break;
            }
        }
    }

    // Overlapped fallback: an unaligned offset the unbuffered handle refuses
    // completes on the buffered reopen with the caller's OVERLAPPED filled
    // in and the event signalled.
    {
        PageBuffer page;
        CHECK(page.data != nullptr);
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(ov.hEvent != nullptr);
        ov.Offset = 100;
        ov.OffsetHigh = 0;
        DWORD got = 0;
        const BOOL ok = read_fn(unbuffered, page.data, 200, &got, &ov);
        CHECK(ok);
        CHECK(got == 200);
        CHECK(WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0);
        CHECK(ov.Internal == NO_ERROR);
        CHECK(ov.InternalHigh == 200);
        for (size_t i = 0; i < 200; ++i) {
            if (page.data[i] != content[100 + i]) {
                FAIL("overlapped fallback read wrong bytes");
                break;
            }
        }
        CloseHandle(ov.hEvent);
    }

    // Overlapped fallback at and past the end of the file: ERROR_HANDLE_EOF,
    // the event signalled, nothing else touched.
    {
        PageBuffer page;
        CHECK(page.data != nullptr);
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(ov.hEvent != nullptr);
        ov.Offset = static_cast<DWORD>(content.size() + 1);
        ov.OffsetHigh = 0;
        DWORD got = 0xFFFFFFFFu;
        const BOOL ok = read_fn(unbuffered, page.data, 512, &got, &ov);
        CHECK(!ok);
        CHECK(GetLastError() == ERROR_HANDLE_EOF);
        CHECK(WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0);
        CHECK(ov.Internal == ERROR_HANDLE_EOF);
        CHECK(ov.InternalHigh == 0);
        CloseHandle(ov.hEvent);
    }

    // The buffered reopen dies with the guest handle: after the CloseHandle
    // hook runs, the record is gone and the table is empty.
    CHECK(close_fn(unbuffered));
    CHECK(RegisteredHandleCount() == 0);

    // Closing an unknown handle through the hook changes nothing.
    {
        HANDLE plain = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const size_t before_close = RegisteredHandleCount();
        CHECK(close_fn(plain));
        CHECK(RegisteredHandleCount() == before_close);
    }

    // CreateFile2 records the buffering flag from `dwFileFlags`, the third
    // DWORD of the parameter block (the second one is the file attributes),
    // so a CreateFile2 open is recorded and its reads are served the same
    // way a CreateFileW open is.
    {
        CREATEFILE2_EXTENDED_PARAMETERS params = {};
        params.dwSize = sizeof(params);
        params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        params.dwFileFlags = FILE_FLAG_NO_BUFFERING;
        using CreateFile2Fn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD,
                                              const CREATEFILE2_EXTENDED_PARAMETERS*);
        const auto create2_fn = reinterpret_cast<CreateFile2Fn>(
            OverrideFn("kernel32.dll", "CreateFile2"));
        CHECK(create2_fn != nullptr);
        if (create2_fn != nullptr) {
            const size_t before2 = RegisteredHandleCount();
            HANDLE opened = create2_fn(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                       OPEN_EXISTING, &params);
            CHECK(opened != INVALID_HANDLE_VALUE);
            if (opened != INVALID_HANDLE_VALUE) {
                CHECK(RegisteredHandleCount() == before2 + 1);
                uint8_t small[64] = {};
                DWORD got = 0;
                CHECK(read_fn(opened, small, sizeof(small), &got, nullptr));
                CHECK(got == sizeof(small));
                for (size_t i = 0; i < sizeof(small); ++i) {
                    if (small[i] != content[i]) {
                        FAIL("createfile2 fallback read wrong bytes");
                        break;
                    }
                }
                CHECK(close_fn(opened));
            }
            CHECK(RegisteredHandleCount() == before2);
        }
    }

    // CreateFileA through a translated virtual drive records the unbuffered
    // handle too, so an unaligned read falls back to the buffered reopen.
    {
        const std::wstring full(path);
        const size_t slash = full.find_last_of(L"\\/");
        CHECK(slash != std::wstring::npos);
        const std::wstring dir = full.substr(0, slash);
        const std::wstring name = full.substr(slash + 1);
        char narrow_name[512] = {};
        const int narrow_len = WideCharToMultiByte(CP_ACP, 0, name.c_str(), -1, narrow_name,
                                                   static_cast<int>(sizeof(narrow_name)), nullptr,
                                                   nullptr);
        CHECK(narrow_len > 0);
        blackwall::hle::MountDriveAt('Q', dir);
        const std::string virtual_path = std::string("Q:\\") + narrow_name;

        using CreateFileAFn = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD,
                                              DWORD, HANDLE);
        auto create_a = reinterpret_cast<CreateFileAFn>(
            OverrideFn("kernel32.dll", "CreateFileA"));
        CHECK(create_a != nullptr);
        if (create_a != nullptr) {
            const size_t before_a = RegisteredHandleCount();
            HANDLE opened_a = create_a(virtual_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
            CHECK(opened_a != INVALID_HANDLE_VALUE);
            if (opened_a != INVALID_HANDLE_VALUE) {
                CHECK(RegisteredHandleCount() == before_a + 1);
                uint8_t small[100] = {};
                DWORD got = 0;
                CHECK(read_fn(opened_a, small, sizeof(small), &got, nullptr));
                CHECK(got == sizeof(small));
                for (size_t i = 0; i < sizeof(small); ++i) {
                    if (small[i] != content[i]) {
                        FAIL("CreateFileA translated unbuffered read wrong bytes");
                        break;
                    }
                }
                CHECK(close_fn(opened_a));
            }
            CHECK(RegisteredHandleCount() == before_a);
        }
        blackwall::hle::UnmountAll();
    }

    // A buffered reopen outlives nothing: an entry whose original handle the
    // guest closed is dropped, not served stale bytes.
    {
        HANDLE stale = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
        CHECK(stale != INVALID_HANDLE_VALUE);
        NoteGuestOpen(stale, GENERIC_READ, FILE_SHARE_READ, FILE_FLAG_NO_BUFFERING);
        CHECK(RegisteredHandleCount() == 1);
        NoteGuestClose(stale);
        CHECK(RegisteredHandleCount() == 0);
        CloseHandle(stale);
    }

    DeleteFileW(path.c_str());
    ResetForTest();

    if (g_failures != 0) {
        std::fprintf(stderr, "[f72-unbuffered] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f72-unbuffered] all checks passed\n");
    return 0;
}
