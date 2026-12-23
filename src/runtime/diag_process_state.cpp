// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "diag_process_state.h"

#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace blackwall::diag_process {
namespace {

DiagProcessSharedState* MapSharedState() noexcept {
#if defined(_WIN32)
    wchar_t name[64] = L"Local\\BlackwallDiagState-";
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
                                        static_cast<DWORD>(sizeof(DiagProcessSharedState)),
                                        name);
    if (mapping == nullptr) return nullptr;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                               sizeof(DiagProcessSharedState));
    if (view == nullptr) {
        CloseHandle(mapping);
        return nullptr;
    }
    return static_cast<DiagProcessSharedState*>(view);
#else
    char path[80] = {};
    const int written = std::snprintf(path, sizeof(path), "/blackwall-diag-state-%lu",
                                      static_cast<unsigned long>(getpid()));
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(path)) return nullptr;
    const int fd = shm_open(path, O_CREAT | O_RDWR, 0600);
    if (fd < 0) return nullptr;
    struct stat info;
    const bool existed = fstat(fd, &info) == 0 &&
                         info.st_size >= static_cast<off_t>(sizeof(DiagProcessSharedState));
    if (!existed && ftruncate(fd, static_cast<off_t>(sizeof(DiagProcessSharedState))) != 0) {
        close(fd);
        return nullptr;
    }
    void* view = mmap(nullptr, sizeof(DiagProcessSharedState), PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
    close(fd);
    if (view == MAP_FAILED) return nullptr;
    return static_cast<DiagProcessSharedState*>(view);
#endif
}

}  // namespace

DiagProcessSharedState& SharedDiagState() noexcept {
    static DiagProcessSharedState* mapped = MapSharedState();
    static DiagProcessSharedState local{};
    return mapped != nullptr ? *mapped : local;
}

}  // namespace blackwall::diag_process
