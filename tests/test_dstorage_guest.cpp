// Drives the guest-facing DirectStorage objects the way a title does: one
// SPDX-License-Identifier: GPL-3.0-or-later
// imported function, then raw vtable slots and SDK-layout structures.
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

extern "C" __declspec(dllimport) int32_t WINAPI DStorageGetFactory(const void* riid, void** out);

#define SX_CHECK(...)                                                           \
    do {                                                                        \
        if (!(__VA_ARGS__)) {                                                   \
            std::cerr << "[test_dstorage_guest] FAILED: " #__VA_ARGS__          \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

template <typename Ret, typename... Args>
Ret VCall(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = Ret (WINAPI*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

struct Guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
const Guid kAnyIid = {0xfb3b54ac, 0xbf82, 0x463a, {0xb7, 0x77, 0x73, 0x19, 0x58, 0x37, 0x86, 0x4d}};

struct QueueDesc {
    uint64_t source_type;
    uint16_t capacity;
    int8_t priority;
    const char* name;
};

struct Request {
    uint64_t options;
    void* destination;
    uint64_t destination_page_offset;
    uint32_t destination_size;
    uint32_t reserved;
    void* source;
    uint64_t file_offset;
    uint32_t source_size;
    uint32_t intermediate_size;
    uint64_t cancellation_tag;
    const char* name;
};

constexpr uint64_t kSourceMemory = 1ull << 22;
constexpr uint64_t kZlib = 1ull << 0;
constexpr int kCreateQueue = 3, kOpenFile = 4, kCreateStatusArray = 5;
constexpr int kEnqueueRequest = 3, kEnqueueStatus = 4, kSubmit = 6;
constexpr int kFileClose = 3, kFileGetHandle = 4;
constexpr int kIsComplete = 3, kGetHResult = 4;
constexpr int kRelease = 2;

uint8_t Pattern(size_t i) { return static_cast<uint8_t>(i * 7 + (i >> 8) + 3); }

bool WaitComplete(void* status, uint32_t index) {
    for (int i = 0; i < 5000; ++i) {
        if (VCall<int32_t>(status, kIsComplete, index)) return true;
        Sleep(1);
    }
    return false;
}

Request FileRead(void* file, uint64_t offset, void* destination, uint32_t size) {
    Request r{};
    r.destination = destination;
    r.destination_size = size;
    r.source = file;
    r.file_offset = offset;
    r.source_size = size;
    r.name = "test read";
    return r;
}

bool Matches(const std::vector<uint8_t>& got, size_t offset) {
    for (size_t i = 0; i < got.size(); ++i) {
        if (got[i] != Pattern(offset + i)) return false;
    }
    return true;
}

}  // namespace

int main() {
    constexpr size_t kFileSize = 200000;
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    SX_CHECK(GetTempPathW(MAX_PATH, dir) != 0);
    SX_CHECK(GetTempFileNameW(dir, L"sxd", 0, path) != 0);
    {
        std::vector<uint8_t> content(kFileSize);
        for (size_t i = 0; i < kFileSize; ++i) content[i] = Pattern(i);
        const HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        SX_CHECK(h != INVALID_HANDLE_VALUE);
        DWORD written = 0;
        SX_CHECK(WriteFile(h, content.data(), static_cast<DWORD>(kFileSize), &written, nullptr) && written == kFileSize);
        CloseHandle(h);
    }

    void* factory = nullptr;
    SX_CHECK(DStorageGetFactory(&kAnyIid, &factory) == 0 && factory != nullptr);
    SX_CHECK(DStorageGetFactory(&kAnyIid, nullptr) < 0);
    void* again = nullptr;
    SX_CHECK(DStorageGetFactory(&kAnyIid, &again) == 0 && again == factory);
    VCall<uint32_t>(again, kRelease);

    QueueDesc desc{};
    desc.capacity = 0x80;
    desc.name = "test queue";
    void* queue = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &desc, &kAnyIid, &queue) == 0 && queue != nullptr);
    QueueDesc bad = desc;
    bad.capacity = 0x7F;
    void* none = &bad;
    SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &bad, &kAnyIid, &none) < 0 && none == nullptr);

    void* status = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kCreateStatusArray, 4u, "test status", &kAnyIid, &status) == 0 && status != nullptr);
    SX_CHECK(VCall<int32_t>(status, kIsComplete, 0u) != 0);
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);

    void* file = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kOpenFile, static_cast<const wchar_t*>(path), &kAnyIid, &file) == 0 && file != nullptr);
    void* missing = &bad;
    SX_CHECK(VCall<int32_t>(factory, kOpenFile, L"Z:\\no\\such\\file.bin", &kAnyIid, &missing) < 0 && missing == nullptr);

    // A title sizes the file through a handle it then closes itself.
    {
        const HANDLE h = VCall<HANDLE>(file, kFileGetHandle);
        SX_CHECK(h != nullptr && h != INVALID_HANDLE_VALUE);
        LARGE_INTEGER size{};
        SX_CHECK(GetFileSizeEx(h, &size) && size.QuadPart == static_cast<LONGLONG>(kFileSize));
        SX_CHECK(CloseHandle(h));
    }

    // Two reads and a status write; nothing runs before Submit.
    std::vector<uint8_t> a(1000), b(50000);
    Request ra = FileRead(file, 100, a.data(), static_cast<uint32_t>(a.size()));
    Request rb = FileRead(file, 123456, b.data(), static_cast<uint32_t>(b.size()));
    VCall<void>(queue, kEnqueueRequest, &ra);
    VCall<void>(queue, kEnqueueRequest, &rb);
    std::memset(&ra, 0xEE, sizeof(ra));  // the title may reuse the structure at once
    VCall<void>(queue, kEnqueueStatus, status, 0u);
    SX_CHECK(VCall<int32_t>(status, kIsComplete, 0u) == 0);
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == static_cast<int32_t>(0x8000000Au));
    Sleep(20);
    SX_CHECK(VCall<int32_t>(status, kIsComplete, 0u) == 0);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 0));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
    SX_CHECK(Matches(a, 100) && Matches(b, 123456));

    // A read past the end fails its status entry; the next batch is clean again.
    std::vector<uint8_t> c(64);
    Request rc = FileRead(file, kFileSize - 10, c.data(), static_cast<uint32_t>(c.size()));
    Request rd = FileRead(file, 0, a.data(), static_cast<uint32_t>(a.size()));
    VCall<void>(queue, kEnqueueRequest, &rc);
    VCall<void>(queue, kEnqueueRequest, &rd);
    VCall<void>(queue, kEnqueueStatus, status, 1u);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 1));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) < 0);
    SX_CHECK(Matches(a, 0));
    VCall<void>(queue, kEnqueueRequest, &rb);
    VCall<void>(queue, kEnqueueStatus, status, 2u);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 2));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 2u) == 0);

    // Decompression is not available: the request fails instead of copying raw bytes.
    Request rz = FileRead(file, 0, c.data(), static_cast<uint32_t>(c.size()));
    rz.options = kZlib;
    std::memset(c.data(), 0x5A, c.size());
    VCall<void>(queue, kEnqueueRequest, &rz);
    VCall<void>(queue, kEnqueueStatus, status, 3u);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 3));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 3u) == static_cast<int32_t>(0x80004001u));
    SX_CHECK(c[0] == 0x5A && c[63] == 0x5A);

    // More than half the capacity waiting (65 of 128 entries) submits without a Submit call.
    std::vector<uint8_t> many(64 * 16);
    for (uint32_t i = 0; i < 64; ++i) {
        Request r = FileRead(file, i * 1000, many.data() + i * 16, 16);
        VCall<void>(queue, kEnqueueRequest, &r);
    }
    Sleep(20);
    SX_CHECK(many[0] == 0 && many[15] == 0);
    VCall<void>(queue, kEnqueueStatus, status, 0u);
    SX_CHECK(WaitComplete(status, 0));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
    for (uint32_t i = 0; i < 64; ++i) {
        SX_CHECK(many[i * 16] == Pattern(i * 1000) && many[i * 16 + 15] == Pattern(i * 1000 + 15));
    }

    // Memory-sourced queue.
    QueueDesc mem_desc = desc;
    mem_desc.source_type = 1;
    void* mem_queue = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &mem_desc, &kAnyIid, &mem_queue) == 0 && mem_queue != nullptr);
    std::vector<uint8_t> src(4096), dst(4096);
    for (size_t i = 0; i < src.size(); ++i) src[i] = Pattern(i + 77);
    Request rm{};
    rm.options = kSourceMemory;
    rm.destination = dst.data();
    rm.destination_size = static_cast<uint32_t>(dst.size());
    rm.source = src.data();
    rm.source_size = static_cast<uint32_t>(src.size());
    VCall<void>(mem_queue, kEnqueueRequest, &rm);
    VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
    VCall<void>(mem_queue, kSubmit);
    SX_CHECK(WaitComplete(status, 1));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) == 0);
    SX_CHECK(dst == src);
    // A file request does not belong on it.
    VCall<void>(mem_queue, kEnqueueRequest, &rd);
    VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
    VCall<void>(mem_queue, kSubmit);
    SX_CHECK(WaitComplete(status, 1));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) < 0);

    // A request still queued keeps its file alive; a closed file fails its reads.
    VCall<void>(file, kFileClose);
    VCall<void>(queue, kEnqueueRequest, &rd);
    VCall<void>(queue, kEnqueueStatus, status, 2u);
    SX_CHECK(VCall<uint32_t>(file, kRelease) == 1);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 2));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 2u) < 0);

    SX_CHECK(VCall<uint32_t>(mem_queue, kRelease) == 0);
    SX_CHECK(VCall<uint32_t>(queue, kRelease) == 0);
    SX_CHECK(VCall<uint32_t>(status, kRelease) == 0);
    VCall<uint32_t>(factory, kRelease);
    SX_CHECK(DeleteFileW(path));

    std::cout << "[PASS] test_dstorage_guest (factory, file, queues, status array)\n";
    return 0;
}

#else

int main() {
    std::cout << "[SKIP] test_dstorage_guest (Windows only)\n";
    return 0;
}

#endif
