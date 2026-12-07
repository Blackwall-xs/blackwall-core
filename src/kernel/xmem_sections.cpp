// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/kernel/xmem_sections.h"
#include "blackwall/kernel/xmem_sections_detail.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(_WIN32)
#  include <unistd.h>
#endif

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall {

namespace {

// The value of an environment switch, or `fallback` when it is not set.
bool EnvFlag(const char* name, bool fallback) {
#if defined(_WIN32)
    char buffer[16] = {};
    const DWORD read = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    if (read == 0 || read >= sizeof(buffer)) {
        return fallback;
    }
    if (std::strcmp(buffer, "0") == 0 || _stricmp(buffer, "false") == 0) {
        return false;
    }
    if (std::strcmp(buffer, "1") == 0 || _stricmp(buffer, "true") == 0) {
        return true;
    }
    return fallback;
#else
    const char* value = std::getenv(name);
    if (!value || !*value) {
        return fallback;
    }
    if (std::strcmp(value, "0") == 0) {
        return false;
    }
    if (std::strcmp(value, "1") == 0) {
        return true;
    }
    return fallback;
#endif
}

std::string EnvString(const char* name) {
#if defined(_WIN32)
    char buffer[1024] = {};
    const DWORD read = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    if (read == 0 || read >= sizeof(buffer)) {
        return std::string();
    }
    return std::string(buffer, read);
#else
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
#endif
}

#if defined(_WIN32)
// The name of the next section file: the process, the section number and the
// store that asked for it, so two runs and two stores never share a name.
std::string NextSectionPath(const std::string& directory) {
    static std::atomic<uint64_t> counter{1};
    const uint64_t number = counter.fetch_add(1, std::memory_order_relaxed);
    std::string dir = directory;
    if (dir.empty()) {
#if defined(_WIN32)
        char temp[MAX_PATH] = {};
        const DWORD read = GetTempPathA(MAX_PATH, temp);
        if (read != 0 && read < MAX_PATH) {
            dir = temp;
        } else {
            dir = ".";
        }
#else
        const char* tmp = std::getenv("TMPDIR");
        dir = tmp && *tmp ? tmp : "/tmp";
#endif
    }
    while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) {
        dir.pop_back();
    }
#if defined(_WIN32)
    const unsigned long pid = GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    char name[96] = {};
    std::snprintf(name, sizeof(name), "blackwall-xmem-%lu-%llu.sec", pid,
                  static_cast<unsigned long long>(number));
    return dir + "\\" + name;
}
#endif  // _WIN32

}  // namespace

XMemSectionOptions XMemSectionOptionsFromEnvironment() {
    XMemSectionOptions options;
    options.directory = EnvString("BLACKWALL_XMEM_SECTION_DIR");
    // A directory alone asks for file-backed sections; the explicit switch can
    // turn them off again when a run wants the pagefile with a directory set.
    options.file_backed_sections = EnvFlag("BLACKWALL_XMEM_FILEBACKED", !options.directory.empty());
    if (!options.file_backed_sections) {
        options.directory.clear();
    }
    options.dirty_page_tracking = EnvFlag("BLACKWALL_XMEM_VEH_WATCH", false);
    return options;
}

const char* XMemSectionBackingName(const XMemSectionOptions& options) noexcept {
    return options.file_backed_sections ? "file-backed" : "pagefile-backed";
}

namespace detail {

Status CreateSectionBacking(size_t bytes, const XMemSectionOptions& options,
                           XMemSectionBacking& out) {
    out.section = nullptr;
    out.path.clear();
    if (bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A section needs a size");
    }
#if defined(_WIN32)
    const DWORD hi = static_cast<DWORD>((static_cast<uint64_t>(bytes) >> 32) & 0xFFFFFFFFu);
    const DWORD lo = static_cast<DWORD>(static_cast<uint64_t>(bytes) & 0xFFFFFFFFu);
    if (!options.file_backed_sections) {
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                            hi, lo, nullptr);
        if (!section) {
            return Status::Error(StatusCode::OutOfMemory,
                                 "CreateFileMappingW failed for a pagefile-backed section");
        }
        out.section = static_cast<void*>(section);
        return Status::Ok();
    }

    // The directory is made when it does not exist, so a run can name a fresh
    // one without a setup step. A directory that cannot be made is reported,
    // never replaced by the temporary one.
    if (!options.directory.empty()) {
        if (!CreateDirectoryA(options.directory.c_str(), nullptr) &&
            GetLastError() != ERROR_ALREADY_EXISTS) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "The file-backed section directory could not be made");
        }
    }

    HANDLE file = INVALID_HANDLE_VALUE;
    std::string path;
    for (int attempt = 0; attempt < 8 && file == INVALID_HANDLE_VALUE; ++attempt) {
        path = NextSectionPath(options.directory);
        file = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    if (file == INVALID_HANDLE_VALUE) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The file-backed section file could not be made");
    }
    LARGE_INTEGER size{};
    size.QuadPart = static_cast<LONGLONG>(bytes);
    if (!SetFilePointerEx(file, size, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) {
        CloseHandle(file);
        DeleteFileA(path.c_str());
        return Status::Error(StatusCode::DeviceError, "The section file could not be sized");
    }
    HANDLE section = CreateFileMappingW(file, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, 0, nullptr);
    if (!section) {
        CloseHandle(file);
        DeleteFileA(path.c_str());
        return Status::Error(StatusCode::OutOfMemory, "CreateFileMappingW failed for a file-backed section");
    }
    CloseHandle(file);
    out.section = static_cast<void*>(section);
    out.path = path;
    return Status::Ok();
#else
    void* buffer = std::calloc(1, bytes);
    if (!buffer) {
        return Status::Error(StatusCode::OutOfMemory, "The section backing could not be allocated");
    }
    out.section = buffer;
    (void)options;
    return Status::Ok();
#endif
}

void CloseSectionBacking(XMemSectionBacking& backing) noexcept {
    if (!backing.section) {
        backing.path.clear();
        return;
    }
#if defined(_WIN32)
    CloseHandle(static_cast<HANDLE>(backing.section));
    if (!backing.path.empty()) {
        // The mapping is closed, so the file holds nothing and goes: a trimmed
        // section is a file that is not there any more.
        DeleteFileA(backing.path.c_str());
    }
#else
    std::free(backing.section);
#endif
    backing.section = nullptr;
    backing.path.clear();
}

}  // namespace detail

}  // namespace blackwall
