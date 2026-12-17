// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #585 - translator identity and cache ownership values.
// Clean-room implementation of the identity digest, the opaque device token
// allocator and the device binding.

#include "blackwall/gpu/lift_cache.h"

#include <atomic>

namespace blackwall::gpu {

namespace {

constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

uint64_t FoldU64(uint64_t h, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        h ^= (value >> (i * 8)) & 0xFFull;
        h *= kFnvPrime;
    }
    return h;
}

uint64_t FoldU32(uint64_t h, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        h ^= (value >> (i * 8)) & 0xFFull;
        h *= kFnvPrime;
    }
    return h;
}

}  // namespace

uint64_t TranslatorIdentityDigest(std::string_view name, uint32_t core_version) {
    uint64_t h = kFnvOffsetBasis;
    h = FoldU32(h, kLiftTranslatorIdentitySchema);
    h = FoldU32(h, static_cast<uint32_t>(name.size()));
    for (char c : name) {
        h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
        h *= kFnvPrime;
    }
    h = FoldU32(h, core_version);
    return h;
}

TranslatorIdentity MakeTranslatorIdentity(std::string name, uint32_t core_version) {
    TranslatorIdentity identity;
    identity.name = std::move(name);
    identity.core_version = core_version;
    identity.digest = TranslatorIdentityDigest(identity.name, identity.core_version);
    return identity;
}

uint64_t NextLiftDeviceToken() noexcept {
    static std::atomic<uint64_t> next_token{0};
    return next_token.fetch_add(1, std::memory_order_relaxed) + 1;
}

bool LiftDeviceBinding::Bind(uint64_t device_token) noexcept {
    if (device_token == 0) return false;
    if (bound_) return token_ == device_token;
    token_ = device_token;
    bound_ = true;
    return true;
}

bool LiftDeviceBinding::Release(uint64_t device_token) noexcept {
    if (!bound_ || token_ != device_token) return false;
    token_ = 0;
    bound_ = false;
    return true;
}

bool LiftDeviceBinding::ForceRelease() noexcept {
    const bool was_bound = bound_;
    token_ = 0;
    bound_ = false;
    return was_bound;
}

}  // namespace blackwall::gpu
