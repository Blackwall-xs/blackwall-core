// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "blackwall/io/dstorage_scheduler.h"

namespace blackwall::io {

uint32_t PriorityWeight(int8_t priority) {
    if (priority <= kQueuePriorityLow) return 1;
    if (priority == kQueuePriorityNormal) return 2;
    if (priority == kQueuePriorityHigh) return 4;
    return 8;
}

int WeightedRoundRobin::Add(int8_t priority) {
    Slot slot;
    slot.live = true;
    slot.priority = priority;
    slot.weight = PriorityWeight(priority);
    slot.credit = 0;
    for (size_t i = 0; i < slots_.size(); ++i) {
        if (!slots_[i].live) {
            slots_[i] = slot;
            return static_cast<int>(i);
        }
    }
    slots_.push_back(slot);
    return static_cast<int>(slots_.size()) - 1;
}

void WeightedRoundRobin::Remove(int slot) {
    if (!Has(slot)) return;
    slots_[static_cast<size_t>(slot)] = Slot{};
    // A removed slot keeps its place in the vector so the others keep their
    // numbers; the tail is dropped so the set does not grow for ever.
    while (!slots_.empty() && !slots_.back().live) slots_.pop_back();
}

bool WeightedRoundRobin::SetPriority(int slot, int8_t priority) {
    if (!Has(slot)) return false;
    Slot& entry = slots_[static_cast<size_t>(slot)];
    entry.priority = priority;
    entry.weight = PriorityWeight(priority);
    return true;
}

bool WeightedRoundRobin::Has(int slot) const {
    return slot >= 0 && static_cast<size_t>(slot) < slots_.size() &&
           slots_[static_cast<size_t>(slot)].live;
}

uint32_t WeightedRoundRobin::Weight(int slot) const {
    return Has(slot) ? slots_[static_cast<size_t>(slot)].weight : 0;
}

int8_t WeightedRoundRobin::Priority(int slot) const {
    return Has(slot) ? slots_[static_cast<size_t>(slot)].priority : kQueuePriorityNormal;
}

int WeightedRoundRobin::Next(const std::vector<uint8_t>& ready) {
    // Smooth weighted round robin: every queue with work gains its weight, the
    // one with the most credit is served, and it pays back the round's whole
    // weight, so a queue can never hold the engine for longer than its share. A
    // queue with nothing waiting loses any credit it had, so its share starts
    // again when work comes back.
    int64_t total = 0;
    int best = -1;
    for (size_t i = 0; i < slots_.size(); ++i) {
        Slot& slot = slots_[i];
        if (!slot.live) continue;
        const bool has_work = i < ready.size() && ready[i] != 0;
        if (!has_work) {
            slot.credit = 0;
            continue;
        }
        slot.credit += slot.weight;
        total += slot.weight;
        if (best < 0 || slot.credit > slots_[static_cast<size_t>(best)].credit) {
            best = static_cast<int>(i);
        }
    }
    if (best < 0) return -1;
    slots_[static_cast<size_t>(best)].credit -= total;
    return best;
}

}  // namespace blackwall::io
