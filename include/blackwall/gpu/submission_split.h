// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <vector>

// F81: dependency-closed submission splitting.
//
// A title that hands the queue one large batch of command lists in a single
// submission keeps the GPU idle while the CPU is still recording the tail of
// that batch: nothing reaches the hardware until the whole array is handed
// over. Splitting the batch into 2-3 groups submitted in order lets the GPU
// start on the first group while the CPU finishes preparing the later ones,
// without breaking the queue ordering a title holds its work to - the groups
// are contiguous runs of the same lists, submitted to the same queue in the
// same order.
//
// A boundary between two lists may only be cut where it is dependency-closed.
// The dependencies this stage knows are the bottom-of-pipe records (stage F8):
// the addresses a list writes after its submission and the addresses a list
// waits on before it runs. A boundary is closed when no write of one address
// falls on one side of it while a wait for that same address falls on the
// other, in either direction, and when the list starting the later group is
// already an F28 split point (the queue splits the submission there anyway).
// Where the runner holds no per-list dependency records at all, every interior
// boundary is closed: multiple `ExecuteCommandLists` calls on one queue are
// strictly serialised, so nothing can reorder.
//
// The plan is pure and device-free: the shim hands in the per-list summary and
// executes the groups it gets back. The whole path is behind the
// `BLACKWALL_SPLIT_SUBMISSIONS` switch (off by default), so a run that does
// not ask for it submits exactly as before.

namespace blackwall::gpu {

/// The most groups one batch is cut into. Two or three: more than three
/// submissions per batch spends the gain on per-submission overhead.
constexpr uint32_t kDefaultSplitMaxGroups = 3;

/// The smallest group a plan may cut out. A group smaller than this costs
/// more in per-submission overhead than the overlap it buys.
constexpr uint32_t kDefaultSplitMinGroupSize = 4;

/// What the splitter needs to know about one list of a batch.
struct SplitListInfo {
    /// The addresses this list's bottom-of-pipe plan writes after the
    /// submission it belongs to.
    std::vector<uint64_t> write_addresses;
    /// The addresses this list's bottom-of-pipe plan waits on before it runs.
    std::vector<uint64_t> wait_addresses;
    /// The list recorded a GPU `WaitForValue`, which already splits the
    /// submission at its own boundary (stage F28).
    bool splits_on_wait = false;
};

/// The groups a batch is cut into, each a contiguous `[begin, end)` run over
/// the submitted lists, in submission order, covering the whole batch.
struct SubmissionSplitPlan {
    struct Group {
        uint32_t begin = 0;
        uint32_t end = 0;
    };

    std::vector<Group> groups;
    /// How many interior boundaries of the batch were dependency-closed.
    uint32_t closed_boundaries = 0;
    /// How many interior boundaries were refused because a write and a wait
    /// for the same address sat across them.
    uint32_t refused_boundaries = 0;

    bool split() const { return groups.size() > 1; }
};

/// The environment switch: "1" turns the splitting on, everything else
/// (including leaving the variable unset) leaves it off.
bool SubmissionSplitSwitchIsOn(const char* value);

/// The switch as the process environment holds it, read once per process.
bool SubmissionSplitEnabled();

/// Plans the groups a batch is cut into.
///
/// `max_groups` is capped at `kDefaultSplitMaxGroups` and `min_group_size`
/// has `kDefaultSplitMinGroupSize` as its floor, so a caller cannot ask for
/// a plan this stage does not stand behind. A batch shorter than twice the
/// minimum group size is never split, and a plan that cannot find enough
/// closed boundaries falls back to fewer groups rather than cutting a
/// dependency.
SubmissionSplitPlan PlanSubmissionGroups(
    const std::vector<SplitListInfo>& lists,
    uint32_t max_groups = kDefaultSplitMaxGroups,
    uint32_t min_group_size = kDefaultSplitMinGroupSize);

}  // namespace blackwall::gpu
