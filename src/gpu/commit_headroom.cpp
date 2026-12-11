// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/commit_headroom.h"

#include <cstdlib>
#include <limits>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall::gpu {

bool CommitHeadroomGuardSwitchIsOn(const char* value) {
    return value != nullptr && value[0] == '1';
}

std::uint64_t CommitHeadroomFloorFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') {
        return kDefaultCommitHeadroomFloorBytes;
    }
    // Plain digits only: a floor is a count of bytes, so a sign, a space or a
    // suffix is not a floor and is treated the same way an absent one is.
    std::uint64_t floor = 0;
    for (const char* digit = value; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9') {
            return kDefaultCommitHeadroomFloorBytes;
        }
        const auto value_of_digit = static_cast<std::uint64_t>(*digit - '0');
        if (floor > (std::numeric_limits<std::uint64_t>::max() - value_of_digit) / 10) {
            return kDefaultCommitHeadroomFloorBytes;
        }
        floor = floor * 10 + value_of_digit;
    }
    // A floor of no bytes would fire on every check, so it is not a floor.
    return floor == 0 ? kDefaultCommitHeadroomFloorBytes : floor;
}

std::uint64_t AvailableCommitBytes() {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) {
        return status.ullAvailPageFile;
    }
#endif
    // No answer, no eviction: the largest value there is never falls below a
    // floor a caller could configure.
    return std::numeric_limits<std::uint64_t>::max();
}

CommitHeadroomGuard::CommitHeadroomGuard(std::uint64_t floor_bytes, Query query)
    : floor_bytes_(floor_bytes), query_(query ? std::move(query) : AvailableCommitBytes) {}

std::uint64_t CommitHeadroomGuard::AvailableBytes() const {
    ++checks_;
    const std::uint64_t available = query_ ? query_() : AvailableCommitBytes();
    if (available < floor_bytes_) ++breaches_;
    return available;
}

bool CommitHeadroomGuard::BelowFloor() const {
    return AvailableBytes() < floor_bytes_;
}

std::uint64_t CommitHeadroomGuard::checks() const {
    return checks_;
}

std::uint64_t CommitHeadroomGuard::breaches() const {
    return breaches_;
}

}  // namespace blackwall::gpu
