// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/core/atomic_write.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <thread>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace blackwall {

namespace {

// A per-process counter so two writers of the same target from two threads never
// pick the same temporary name.
std::atomic<uint64_t> g_atomic_write_counter{0};

std::string TemporaryPath(const std::string& final_path) {
    return final_path + ".tmp" +
           std::to_string(g_atomic_write_counter.fetch_add(1, std::memory_order_relaxed));
}

unsigned RetryDelayMs(const AtomicWriteOptions& options, unsigned attempt) {
    // attempt is 1-based: the delay after the first failure is base_delay_ms.
    unsigned shift = attempt > 1 ? attempt - 1 : 0;
    if (shift > 6) shift = 6;
    const uint64_t delay = static_cast<uint64_t>(options.base_delay_ms) << shift;
    return static_cast<unsigned>(delay > 500 ? 500 : delay);
}

void SleepMs(unsigned ms) {
    if (ms == 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool ReplaceOnce(const std::string& temp_path, const std::string& final_path,
                 unsigned long* error) {
#if defined(_WIN32)
    const std::filesystem::path temp_fs(temp_path);
    const std::filesystem::path final_fs(final_path);
    if (MoveFileExW(temp_fs.wstring().c_str(), final_fs.wstring().c_str(),
                    MOVEFILE_REPLACE_EXISTING) != 0) {
        *error = 0;
        return true;
    }
    *error = static_cast<unsigned long>(GetLastError());
    return false;
#else
    if (std::rename(temp_path.c_str(), final_path.c_str()) == 0) {
        *error = 0;
        return true;
    }
    *error = static_cast<unsigned long>(errno);
    return false;
#endif
}

bool RemoveQuietly(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return !ec;
}

#if defined(_WIN32)
// Issue #1015: std::fopen reports a failure through errno (EACCES is 13, EBUSY
// is 16), while IsTransientReplaceError on Windows switches on Win32 codes
// (ERROR_ACCESS_DENIED is 5, ERROR_SHARING_VIOLATION is 32). Translate the
// errno values an open raises to the Win32 code so the temporary file shares
// the replace retry budget and last_error is the documented platform code.
unsigned long OpenErrorCode(int error_number) {
    switch (error_number) {
        case EACCES:
        case EPERM:
            return ERROR_ACCESS_DENIED;
        case EBUSY:
        case EAGAIN:
            return ERROR_SHARING_VIOLATION;
        case EEXIST:
            return ERROR_FILE_EXISTS;
        case ENOENT:
            return ERROR_FILE_NOT_FOUND;
        case ENOSPC:
            return ERROR_DISK_FULL;
        case EROFS:
            return ERROR_WRITE_PROTECT;
        default:
            return ERROR_GEN_FAILURE;
    }
}
#endif

}  // namespace

bool IsTransientReplaceError(unsigned long platform_error) {
#if defined(_WIN32)
    switch (platform_error) {
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_UNABLE_TO_MOVE_REPLACEMENT:
        case ERROR_UNABLE_TO_MOVE_REPLACEMENT_2:
            return true;
        default:
            return false;
    }
#else
    return platform_error == EACCES || platform_error == EBUSY || platform_error == EPERM ||
           platform_error == EAGAIN;
#endif
}

AtomicWriteOutcome ReplaceFileWithRetry(const std::string& temp_path,
                                        const std::string& final_path,
                                        const AtomicWriteOptions& options) {
    AtomicWriteOutcome outcome;
    const unsigned max_attempts = options.max_attempts == 0 ? 1u : options.max_attempts;
    for (unsigned attempt = 1; attempt <= max_attempts; ++attempt) {
        unsigned long error = 0;
        if (ReplaceOnce(temp_path, final_path, &error)) {
            outcome.ok = true;
            outcome.attempts = attempt;
            outcome.last_error = 0;
            return outcome;
        }
        outcome.attempts = attempt;
        outcome.last_error = error;
        if (!IsTransientReplaceError(error) || attempt == max_attempts) break;
        SleepMs(RetryDelayMs(options, attempt));
    }
    return outcome;
}

AtomicWriteOutcome WriteFileAtomicWithRetry(const std::string& final_path,
                                            const void* bytes,
                                            size_t size,
                                            const AtomicWriteOptions& options) {
    AtomicWriteOutcome outcome;
    const std::string temp_path = TemporaryPath(final_path);
    const unsigned max_attempts = options.max_attempts == 0 ? 1u : options.max_attempts;

    // The temporary file's own creation can be denied by the same scanner that
    // holds the target, so it shares the retry budget.
    for (unsigned attempt = 1; attempt <= max_attempts; ++attempt) {
        std::FILE* file = std::fopen(temp_path.c_str(), "wb");
        if (file == nullptr) {
#if defined(_WIN32)
            outcome.last_error = OpenErrorCode(errno);
#else
            outcome.last_error = static_cast<unsigned long>(errno);
#endif
            outcome.attempts = attempt;
            if (!IsTransientReplaceError(outcome.last_error) || attempt == max_attempts) {
                return outcome;
            }
            SleepMs(RetryDelayMs(options, attempt));
            continue;
        }
        bool ok = size == 0 || std::fwrite(bytes, 1, size, file) == size;
        if (std::fflush(file) != 0) ok = false;
#if defined(_WIN32)
        if (ok && _commit(_fileno(file)) != 0) ok = false;
#endif
        if (std::fclose(file) != 0) ok = false;
        if (!ok) {
            outcome.last_error = static_cast<unsigned long>(errno);
            outcome.attempts = attempt;
            RemoveQuietly(temp_path);
            return outcome;
        }
        const AtomicWriteOutcome replaced = ReplaceFileWithRetry(temp_path, final_path, options);
        // Issue #1015: the retries the open loop already spent count toward the
        // call's attempts, so a call that fails the open twice and the replace
        // four times reports six.
        outcome.attempts = (attempt - 1u) + replaced.attempts;
        outcome.last_error = replaced.last_error;
        if (replaced.ok) {
            outcome.ok = true;
            return outcome;
        }
        RemoveQuietly(temp_path);
        return outcome;
    }
    return outcome;
}

}  // namespace blackwall
