// F57 (issue #204) - the Windows commit-headroom OOM guard. The floor and the
// switch live in one place, the guard fires only below the floor, and a caller
// that injects its own query drives it without a machine that is actually out
// of commit.
#include "sx_check.h"

#include <cstdint>
#include <iostream>
#include <limits>

#include "blackwall/gpu/commit_headroom.h"

using namespace blackwall;
using blackwall::gpu::AvailableCommitBytes;
using blackwall::gpu::CommitHeadroomFloorFromValue;
using blackwall::gpu::CommitHeadroomGuard;
using blackwall::gpu::CommitHeadroomGuardSwitchIsOn;
using blackwall::gpu::kDefaultCommitHeadroomFloorBytes;

namespace {

constexpr std::uint64_t kGib = 1024ull * 1024ull * 1024ull;

}  // namespace

int main() {
    // The switch: "1" arms it, everything else leaves it off.
    SX_REQUIRE(CommitHeadroomGuardSwitchIsOn("1"));
    SX_REQUIRE(!CommitHeadroomGuardSwitchIsOn(nullptr));
    SX_REQUIRE(!CommitHeadroomGuardSwitchIsOn(""));
    SX_REQUIRE(!CommitHeadroomGuardSwitchIsOn("0"));
    SX_REQUIRE(!CommitHeadroomGuardSwitchIsOn("on"));

    // The floor: a plain decimal number of bytes, and nothing else.
    SX_REQUIRE(CommitHeadroomFloorFromValue(nullptr) == kDefaultCommitHeadroomFloorBytes);
    SX_REQUIRE(CommitHeadroomFloorFromValue("") == kDefaultCommitHeadroomFloorBytes);
    SX_REQUIRE(CommitHeadroomFloorFromValue("abc") == kDefaultCommitHeadroomFloorBytes);
    SX_REQUIRE(CommitHeadroomFloorFromValue("0") == kDefaultCommitHeadroomFloorBytes);
    SX_REQUIRE(CommitHeadroomFloorFromValue(" 4") == kDefaultCommitHeadroomFloorBytes);
    SX_REQUIRE(CommitHeadroomFloorFromValue("4GiB") == kDefaultCommitHeadroomFloorBytes);
    SX_REQUIRE(CommitHeadroomFloorFromValue("1073741824") == 1 * kGib);
    SX_REQUIRE(CommitHeadroomFloorFromValue("4294967296") == 4 * kGib);
    // A number past the range is not a floor either; the default stands.
    SX_REQUIRE(CommitHeadroomFloorFromValue("99999999999999999999999") ==
               kDefaultCommitHeadroomFloorBytes);

    // The guard over an injected query: below the floor it fires, at the floor
    // and above it does not, and the counts say which happened how often.
    {
        std::uint64_t available = 5 * kGib;
        int queries = 0;
        CommitHeadroomGuard guard(4 * kGib, [&available, &queries]() {
            ++queries;
            return available;
        });
        SX_REQUIRE(guard.floor_bytes() == 4 * kGib);
        SX_REQUIRE(!guard.BelowFloor());
        SX_REQUIRE(guard.AvailableBytes() == 5 * kGib);
        SX_REQUIRE(guard.checks() == 2 && guard.breaches() == 0);
        available = 3 * kGib;
        SX_REQUIRE(guard.BelowFloor());
        SX_REQUIRE(guard.breaches() == 1);
        available = 0;
        SX_REQUIRE(guard.BelowFloor());
        SX_REQUIRE(guard.breaches() == 2 && guard.checks() == 4);
    }

    // A floor of no bytes is not a floor, so a guard built with one cannot
    // fire: the parse refuses it and the default stands.
    {
        CommitHeadroomGuard guard(CommitHeadroomFloorFromValue("0"), []() { return 0; });
        SX_REQUIRE(guard.floor_bytes() == kDefaultCommitHeadroomFloorBytes);
        SX_REQUIRE(guard.BelowFloor());
    }

    // The default query answers something: on Windows the commit headroom this
    // process could still take, and where there is no answer the largest value
    // there is, which never fires the guard.
    SX_REQUIRE(AvailableCommitBytes() > 0);

    std::cout << "[test_f57_commit_headroom] all checks passed\n";
    return 0;
}
