// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The weighted round-robin a DirectStorage queue's priority buys it.
//
// A title's queues are not equal: `DSTORAGE_QUEUE_DESC::Priority` states how much
// of the engine a queue may have, so the console's engine serves the queues in
// proportion to that priority instead of in the order they were submitted.  This
// file is that policy on its own, so it can be checked without a disk or a
// thread: `PriorityWeight` maps the SDK's priorities onto weights and
// `WeightedRoundRobin` names the next queue to serve over the queues that have
// work.
//
// The weights are the ratio the policy runs at: a low queue takes one turn for
// every two a normal queue takes, four a high queue takes and eight a realtime
// one takes.  A priority outside the SDK's range is held to the nearest end of
// it, so a hand-written desc cannot ask for more than realtime.

#include <cstdint>
#include <vector>

namespace blackwall::io {

// `DSTORAGE_PRIORITY`'s four values, which is what a queue's desc carries.
constexpr int8_t kQueuePriorityLow = -1;
constexpr int8_t kQueuePriorityNormal = 0;
constexpr int8_t kQueuePriorityHigh = 1;
constexpr int8_t kQueuePriorityRealtime = 2;

// The weight a priority is served with: 1, 2, 4 or 8.
uint32_t PriorityWeight(int8_t priority);

// What one queue's scheduling came to, for a caller that wants to see the policy
// rather than guess at it: the priority it was made with, the weight that buys,
// the turns it has been served and the entries still waiting.
struct QueueScheduleStats {
    int32_t priority = 0;
    uint32_t weight = 0;
    uint64_t turns = 0;
    uint32_t depth = 0;
    uint32_t slot = 0;
};

// Weighted round-robin over a fixed set of queues.
class WeightedRoundRobin {
  public:
    // Adds a queue and answers the slot it was given.
    int Add(int8_t priority);
    // Removes a queue's slot; a slot the set does not have is ignored.
    void Remove(int slot);
    bool SetPriority(int slot, int8_t priority);
    bool Has(int slot) const;

    // The next slot to serve, given one "has work" flag per slot, or -1 when no
    // slot has work.  Repeated calls over the same ready set give the weighted
    // sequence: with weights 1 and 3 the second slot is served three calls in
    // four, and the first slot's credit restarts while it has nothing waiting.
    int Next(const std::vector<uint8_t>& ready);

    uint32_t Weight(int slot) const;
    int8_t Priority(int slot) const;
    int Capacity() const { return static_cast<int>(slots_.size()); }

  private:
    struct Slot {
        bool live = false;
        int8_t priority = kQueuePriorityNormal;
        uint32_t weight = 1;
        int64_t credit = 0;
    };
    std::vector<Slot> slots_;
};

}  // namespace blackwall::io
