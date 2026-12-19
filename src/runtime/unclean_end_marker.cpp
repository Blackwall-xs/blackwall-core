// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #759: the runner-owned unclean-end marker. See the header for the
// contract.

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/unclean_end_marker.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

#include "blackwall/core/atomic_write.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace blackwall::runtime {

namespace {

std::string Trim(const std::string& text) {
    size_t start = 0;
    while (start < text.size() &&
           (text[start] == ' ' || text[start] == '\t' || text[start] == '\r')) {
        ++start;
    }
    size_t end = text.size();
    while (end > start &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) {
        --end;
    }
    return text.substr(start, end - start);
}

bool ParseDecimal(const std::string& text, uint64_t* out) {
    if (text.empty()) return false;
    uint64_t value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (out != nullptr) *out = value;
    return true;
}

bool IsBootIdToken(const std::string& text) {
    if (text.size() < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) return false;
    if (text.size() > 18) return false;
    for (size_t i = 2; i < text.size(); ++i) {
        const char ch = text[i];
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                         (ch >= 'A' && ch <= 'F');
        if (!hex) return false;
    }
    return true;
}

}  // namespace

std::string UncleanEndMarkerPath(const std::string& directory) {
    if (directory.empty()) return {};
    return (std::filesystem::path(directory) / kUncleanEndMarkerFileName).string();
}

std::string FormatUncleanEndMarker(const UncleanEndMarker& marker) {
    std::string out;
    out.reserve(128);
    out += "schema=";
    out += marker.schema;
    out += "\nboot_id=";
    out += marker.boot_id;
    out += "\nstarted_unix_ms=";
    out += std::to_string(static_cast<unsigned long long>(marker.started_unix_ms));
    out += "\nsafe_mode=";
    out += marker.safe_mode ? "1" : "0";
    out += "\n";
    return out;
}

bool ParseUncleanEndMarker(const std::string& text, UncleanEndMarker* out, std::string* error) {
    std::string local_error;
    std::string* err = error != nullptr ? error : &local_error;
    err->clear();
    if (out == nullptr) {
        *err = "no destination for the unclean-end marker";
        return false;
    }

    UncleanEndMarker marker;
    bool saw_schema = false;
    bool saw_boot_id = false;
    bool saw_started = false;
    bool saw_safe_mode = false;

    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string raw =
            (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? text.size() : nl + 1;
        const std::string line = Trim(raw);
        if (line.empty()) continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            *err = "unclean-end marker line is not key=value";
            return false;
        }
        const std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));
        bool* seen = nullptr;
        if (key == "schema") {
            seen = &saw_schema;
            marker.schema = value;
        } else if (key == "boot_id") {
            seen = &saw_boot_id;
            if (!IsBootIdToken(value)) {
                *err = "unclean-end marker boot_id is not a hex token";
                return false;
            }
            marker.boot_id = value;
        } else if (key == "started_unix_ms") {
            seen = &saw_started;
            if (!ParseDecimal(value, &marker.started_unix_ms)) {
                *err = "unclean-end marker started_unix_ms is not a decimal number";
                return false;
            }
        } else if (key == "safe_mode") {
            seen = &saw_safe_mode;
            if (value == "1") {
                marker.safe_mode = true;
            } else if (value == "0") {
                marker.safe_mode = false;
            } else {
                *err = "unclean-end marker safe_mode is not 0 or 1";
                return false;
            }
        } else {
            // A newer writer may add keys; an older reader ignores them.
            continue;
        }
        if (*seen) {
            *err = "unclean-end marker repeats key \"" + key + "\"";
            return false;
        }
        *seen = true;
    }

    if (!saw_schema) {
        *err = "unclean-end marker has no schema line";
        return false;
    }
    if (marker.schema != kUncleanEndMarkerSchema) {
        *err = "unknown unclean-end marker schema \"" + marker.schema + "\"";
        return false;
    }
    if (!saw_boot_id || !saw_started || !saw_safe_mode) {
        *err = "unclean-end marker is incomplete";
        return false;
    }
    *out = marker;
    return true;
}

UncleanEndMarker MakeUncleanEndMarker(bool safe_mode) {
    UncleanEndMarker marker;
    marker.schema = kUncleanEndMarkerSchema;
    marker.safe_mode = safe_mode;
    const auto now = std::chrono::system_clock::now();
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    marker.started_unix_ms = ms < 0 ? 0 : static_cast<uint64_t>(ms);

    static std::atomic<uint64_t> counter{0};
    const uint64_t sequence = counter.fetch_add(1, std::memory_order_relaxed);
    uint64_t token = 1469598103934665603ull;
    auto mix = [&token](uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            token ^= (value >> (i * 8)) & 0xFFu;
            token *= 1099511628211ull;
        }
    };
    mix(marker.started_unix_ms);
    mix(sequence);
#if defined(_WIN32)
    mix(static_cast<uint64_t>(GetCurrentProcessId()));
    mix(static_cast<uint64_t>(GetTickCount64()));
#else
    mix(static_cast<uint64_t>(getpid()));
#endif
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%016llX",
                  static_cast<unsigned long long>(token));
    marker.boot_id = buffer;
    return marker;
}

std::string UncleanEndDirFromEnvironment() {
    const char* value = std::getenv(kUncleanEndMarkerDirSwitch);
    if (value == nullptr) return {};
    return Trim(value);
}

Status WriteUncleanEndMarker(const std::string& directory, const UncleanEndMarker& marker) {
    if (directory.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "Unclean-end marker directory is empty");
    }
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        return Status::Error(StatusCode::IoError,
                             "Cannot create unclean-end marker directory: " + directory);
    }
    const std::string path = UncleanEndMarkerPath(directory);
    const std::string text = FormatUncleanEndMarker(marker);
    const AtomicWriteOutcome outcome = WriteFileAtomicWithRetry(path, text.data(), text.size());
    if (!outcome.ok) {
        return Status::Error(StatusCode::IoError, "Cannot write unclean-end marker: " + path);
    }
    return Status::Ok();
}

UncleanEndMarkerRead ReadUncleanEndMarker(const std::string& directory) {
    UncleanEndMarkerRead result;
    if (directory.empty()) return result;
    const std::string path = UncleanEndMarkerPath(directory);
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec || !exists) return result;
    result.found = true;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        result.error = "unclean-end marker cannot be read";
        return result;
    }
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    UncleanEndMarker marker;
    std::string error;
    if (!ParseUncleanEndMarker(text, &marker, &error)) {
        result.error = error;
        return result;
    }
    result.valid = true;
    result.boot_id = marker.boot_id;
    result.started_unix_ms = marker.started_unix_ms;
    result.safe_mode = marker.safe_mode;
    return result;
}

Status ClearUncleanEndMarker(const std::string& directory) {
    if (directory.empty()) return Status::Ok();
    const std::string path = UncleanEndMarkerPath(directory);
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        return Status::Error(StatusCode::IoError, "Cannot inspect unclean-end marker: " + path);
    }
    if (!exists) return Status::Ok();
    const bool removed = std::filesystem::remove(path, ec);
    if (ec || !removed) {
        return Status::Error(StatusCode::IoError, "Cannot delete unclean-end marker: " + path);
    }
    return Status::Ok();
}

}  // namespace blackwall::runtime
