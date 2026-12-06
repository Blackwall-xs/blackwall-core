// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M2: the harness's translation cache.
//
// The cache holds one ADR 0004 rung decision per distinct range shape. It is
// the harness's own cache and not a shipped runner cache: a cold run starts it
// empty and a warm run starts it full, which is the difference the M2 task asks
// a report to carry. A hit reuses a decision; a miss translates through the
// policy, which is where the rung is actually chosen.

#include <map>
#include <utility>

#include "blackwall/bench/benchmark.h"

namespace blackwall::bench {

bool operator<(const TranslationKey& left, const TranslationKey& right) noexcept {
    if (left.range_class != right.range_class) {
        return left.range_class < right.range_class;
    }
    if (left.shape != right.shape) {
        return left.shape < right.shape;
    }
    if (left.texture_row_major != right.texture_row_major) {
        return left.texture_row_major < right.texture_row_major;
    }
    if (left.cross_adapter_flag != right.cross_adapter_flag) {
        return left.cross_adapter_flag < right.cross_adapter_flag;
    }
    if (left.gpu_write_target != right.gpu_write_target) {
        return left.gpu_write_target < right.gpu_write_target;
    }
    return left.size < right.size;
}

TranslationKey MakeTranslationKey(const XMemRangeDescriptor& range) noexcept {
    TranslationKey key{};
    key.range_class = range.range_class;
    key.shape = range.shape;
    key.texture_row_major = range.texture_row_major;
    key.cross_adapter_flag = range.cross_adapter_flag;
    key.gpu_write_target = range.gpu_write_target;
    key.size = range.size;
    return key;
}

bool TranslationCache::Lookup(const TranslationKey& key, XMemRangeServed& out) const {
    const auto found = entries_.find(key);
    if (found == entries_.end()) {
        return false;
    }
    out = found->second;
    return true;
}

void TranslationCache::Store(const TranslationKey& key, const XMemRangeServed& served) {
    entries_.insert_or_assign(key, served);
}

XMemRangeServed ResolveRange(XMemRangePolicy& policy, TranslationCache& cache,
                             const XMemRangeDescriptor& range, CacheStats& stats) {
    const TranslationKey key = MakeTranslationKey(range);
    XMemRangeServed served{};
    if (cache.Lookup(key, served)) {
        ++stats.hits;
        return served;
    }
    ++stats.misses;
    served = policy.Apply(range);
    cache.Store(key, served);
    return served;
}

}  // namespace blackwall::bench
