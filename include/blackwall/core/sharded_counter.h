// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace blackwall {

// Issue #404: 16-way sharded lock-free counters and indices.
//
// Counters that every worker bumps (DirectStorage request totals, command-list
// ids) used to share one atomic or one mutex. The sharded counter stripes the
// value over 16 cache-line-padded atomics selected by a caller hint - the
// address of a thread-local anchor by default - so two threads land on two
// cache lines and a read sums the 16 values without taking a lock.

// A per-thread address mixed to a stable shard hint. The low bits of an aligned
// stack address are not distinct enough on their own, so the value is folded.
inline uint64_t ShardHint() noexcept {
    static thread_local uint8_t anchor = 0;
    uint64_t value = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&anchor));
    value ^= value >> 17;
    value *= 0x9E3779B97F4A7C15ull;
    value ^= value >> 29;
    return value;
}

inline constexpr uint32_t kShardedCounterCount = 16;

template <uint32_t kShardCount = kShardedCounterCount>
class ShardedCounter {
public:
    static constexpr uint32_t kShards = kShardCount;
    static_assert(kShardCount != 0 && (kShardCount & (kShardCount - 1)) == 0,
                  "the shard count must be a power of two");

    ShardedCounter() = default;
    ShardedCounter(const ShardedCounter&) = delete;
    ShardedCounter& operator=(const ShardedCounter&) = delete;

    static uint32_t ShardFor(uint64_t hint) noexcept {
        return static_cast<uint32_t>(hint & (kShardCount - 1));
    }

    void Add(uint64_t delta, uint64_t hint) noexcept {
        if (delta == 0) {
            return;
        }
        shards_[ShardFor(hint)].value.fetch_add(delta, std::memory_order_relaxed);
    }

    void Add(uint64_t delta) noexcept { Add(delta, ShardHint()); }

    void Increment() noexcept { Add(1, ShardHint()); }
    void Increment(uint64_t hint) noexcept { Add(1, hint); }

    uint64_t Value() const noexcept {
        uint64_t total = 0;
        for (const Shard& shard : shards_) {
            total += shard.value.load(std::memory_order_relaxed);
        }
        return total;
    }

    // Resets every shard. Callers that reset while writers run must serialize
    // the reset themselves; the common use is a diagnostic or test reset.
    void Reset() noexcept {
        for (Shard& shard : shards_) {
            shard.value.store(0, std::memory_order_relaxed);
        }
    }

private:
    // Each shard occupies one cache-line-sized record (the padding keeps two
    // shards from sharing a line without depending on alignas diagnostics).
    struct Shard {
        std::atomic<uint64_t> value{0};
        unsigned char padding[56]{};
    };
    std::array<Shard, kShardCount> shards_{};
};

// A 16-way sharded source of unique monotonic-per-shard indices. The low four
// bits of the index name the shard and the remaining bits count that shard's
// hand-outs, so threads never touch a shared atomic and no two callers ever
// receive the same index. Indices start at 1 so zero stays an invalid value;
// global order is not promised, only uniqueness and per-shard ascent.
class ShardedIndex {
public:
    static constexpr uint32_t kShardCount = kShardedCounterCount;

    ShardedIndex() = default;
    ShardedIndex(const ShardedIndex&) = delete;
    ShardedIndex& operator=(const ShardedIndex&) = delete;

    uint64_t Next(uint64_t hint) noexcept {
        const uint32_t shard = static_cast<uint32_t>(hint & (kShardCount - 1));
        const uint64_t sequence =
            shards_[shard].next.fetch_add(1, std::memory_order_relaxed);
        return ((sequence << 4) | shard) + 1;
    }

    uint64_t Next() noexcept { return Next(ShardHint()); }

private:
    struct Shard {
        std::atomic<uint64_t> next{0};
        unsigned char padding[56]{};
    };
    std::array<Shard, kShardCount> shards_{};
};

}  // namespace blackwall
