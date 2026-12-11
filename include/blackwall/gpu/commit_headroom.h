// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F57 (issue #204) - the Windows commit-headroom OOM guard.
//
// A title that streams builds tens of thousands of pipeline states, and every
// state the host keeps resident is committed memory that stays committed until
// it is released. Warm-up is the worst of it: a boot that compiles its whole
// pipeline set before the first frame can push the process commit past what
// Windows is willing to hand out, and the failure shows up as a creation call
// that fails with an out-of-memory the runner had every chance to avoid.
//
// The guard here puts one number in front of the spend: the commit headroom
// this process still has. Windows answers it with `GlobalMemoryStatusEx`, whose
// `ullAvailPageFile` is exactly the commit charge the process could still take
// - physical memory plus page file not yet committed. When the headroom falls
// below a floor, the caller sheds cold resident graphics pipeline states (the
// residency tracker names them; the per-PSO blob cache has already written
// their driver blobs to disk) until the floor is met or nothing cold is left.
//
// The guard decides, it does not act. Shedding is the caller's move, because
// only the caller knows which states it holds and how to release them; the
// same split the residency tracker keeps.
//
// The floor is a run's choice. `kDefaultCommitHeadroomFloorBytes` is the one
// place the default is written down - 4 GiB - and the environment switch is
// how a run names another one. Off Windows there is no commit to ask about, so
// `AvailableCommitBytes` answers the largest value there is and the guard never
// fires; a test drives it through the query it injects instead.

#include <cstdint>
#include <functional>
#include <string_view>

namespace blackwall::gpu {

// Arms the guard: with the switch off nothing asks Windows anything, no floor
// is compared and no shed is ever demanded. Off by default, like the other
// switches in this tree that change what a creation path costs.
inline constexpr std::string_view kCommitHeadroomGuardEnvVar = "BLACKWALL_PSO_OOM_GUARD";

// The floor, in bytes, a run may name instead of the default.
inline constexpr std::string_view kCommitHeadroomFloorEnvVar = "BLACKWALL_COMMIT_HEADROOM_FLOOR_BYTES";

// The floor a run gets without asking: 4 GiB. A boot that keeps less commit
// headroom than this while it is still building states is one allocation burst
// away from a creation that fails.
inline constexpr std::uint64_t kDefaultCommitHeadroomFloorBytes = 4ull * 1024 * 1024 * 1024;

// "1" arms the guard; anything else, including an unset variable, leaves it
// off. The same spelling the other off-by-default switches in this tree read.
bool CommitHeadroomGuardSwitchIsOn(const char* value);

// The floor a published value names, in bytes. A value that is absent, empty,
// not a plain decimal number or zero is not a floor and leaves the default in
// place: a floor of no bytes would fire on every check and shed states for
// nothing.
std::uint64_t CommitHeadroomFloorFromValue(const char* value);

// The commit headroom this process could still take, in bytes. On Windows this
// is `GlobalMemoryStatusEx`'s `ullAvailPageFile`. A call that cannot be served
// answers the largest value there is, which is the answer that never fires the
// guard: a monitor that cannot measure must not evict on a guess.
std::uint64_t AvailableCommitBytes();

// One guard over the commit headroom.
//
// `query` is the measurement. The default asks Windows; a test injects its own,
// which is how a below-floor check is proven without a machine that is actually
// out of commit.
class CommitHeadroomGuard {
public:
    using Query = std::function<std::uint64_t()>;

    explicit CommitHeadroomGuard(
        std::uint64_t floor_bytes = kDefaultCommitHeadroomFloorBytes,
        Query query = AvailableCommitBytes);

    std::uint64_t floor_bytes() const noexcept { return floor_bytes_; }

    // The headroom the query answered last.
    std::uint64_t AvailableBytes() const;

    // True when the headroom is below the floor. Every call queries; a caller
    // that asks per creation throttles the question itself, because the query
    // is a system call and the answer does not change between two creations a
    // microsecond apart.
    bool BelowFloor() const;

    // The counts a run reports: how many times the headroom was asked, and how
    // many of those were below the floor.
    std::uint64_t checks() const;
    std::uint64_t breaches() const;

private:
    std::uint64_t floor_bytes_;
    Query query_;
    mutable std::uint64_t checks_ = 0;
    mutable std::uint64_t breaches_ = 0;
};

}  // namespace blackwall::gpu
