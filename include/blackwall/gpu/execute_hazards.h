// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <vector>

#include "blackwall/gpu/d3d12x_translate.h"

// Issue #644: the RDNA 2 driver hazard gate for the submit path (gate 1 of 4).
//
// On an RDNA 2 driver a buffer an earlier list of one `ExecuteCommandLists` call
// promoted to a copy destination is left in a state that is invalid for the
// list that reads the same address as a root SRV, and the driver removes the
// device. A list that compares against an address (its bottom-of-pipe waits)
// and follows a list that writes that address in the same batch is therefore
// executed in an `ExecuteCommandLists` call of its own.
//
// The plan is pure and device-free: the shim hands in one record per submitted
// list, built from the list's bottom-of-pipe commands by
// `RecordExecuteListHazards`, and executes the call boundaries it gets back.
// With the gate off the whole batch is one call, exactly as before the gate
// existed.

namespace blackwall::gpu {

/// What one submitted list brings to the execute call: the addresses it
/// compares against and the addresses it writes, both read off its
/// bottom-of-pipe commands.
struct ExecuteListHazardSet {
    /// Addresses the list compares against: its bottom-of-pipe waits.
    std::vector<uint64_t> compare_set;
    /// Addresses the list writes: its bottom-of-pipe writes.
    std::vector<uint64_t> write_set;
};

/// The call boundaries one batch is executed with. `call_starts` holds the
/// index of the first list of every `ExecuteCommandLists` call, in ascending
/// order; the first is always 0 for a non-empty batch. With the gate off the
/// plan is the single call that covers the whole batch.
struct ExecuteCallPlan {
    std::vector<uint32_t> call_starts;
    /// How many lists were given an `ExecuteCommandLists` call of their own.
    uint32_t separated_lists = 0;

    uint32_t calls() const { return static_cast<uint32_t>(call_starts.size()); }
    bool separated() const { return call_starts.size() > 1u; }
    /// Whether the list at `index` starts a call.
    bool StartsCall(uint32_t index) const;
};

/// Records one list's hazard set from the bottom-of-pipe commands it carries:
/// a wait command is a comparison against its address, a write command a write
/// of it, and a timestamp command touches no address. An address that resolves
/// to no runner-owned memory is dropped, because a buffer outside the runner is
/// not in the state the gate reasons about.
ExecuteListHazardSet RecordExecuteListHazards(
    const std::vector<d3d12x::BottomOfPipeCommand>& commands);

/// Plans the `ExecuteCommandLists` calls of one batch.
///
/// With `gate_on` false every list stays in one call. With `gate_on` true, a
/// list whose compare set meets the write set of a list submitted earlier in
/// the same batch is given a call of its own: the batch is cut before it and
/// again after it, so neither the lists ahead of it share its call nor the
/// lists behind it. A conflict with a later list's write is not one the gate
/// acts on (the earlier list's compare does not promote anything), and a list
/// that both writes and compares one address does not conflict with itself.
ExecuteCallPlan PlanExecuteCalls(const std::vector<ExecuteListHazardSet>& lists, bool gate_on);

}  // namespace blackwall::gpu
