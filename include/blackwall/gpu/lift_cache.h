// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #585 - translator identity, lifted-cache retirement and ownership.
//
// The lifted-DXIL cache (`rdna2::LiftCache`) keeps modules a translator
// produced. Two things have to hold for an entry to be safe to serve:
// it was lifted by the translator this build carries, and the device that
// asked for it still owns the cache. This header carries the value types and
// the ownership rules both sides use.
//
// Translator identity. A `TranslatorIdentity` is a value: the translator's
// fixed name and its core lowering version (the ABI version of the core
// lowering, not the per-pass versions, which stay scoped to the passes a
// program invokes). Its `digest` folds both and is carried in every lift key
// and in every entry header, so a module lifted under one identity can never
// be answered for another. Nothing about the translator is held by pointer.
//
// Ownership rules (issue #585):
//   1. One cache, one owner. A `LiftCache` is owned by the object that
//      constructed it: the D3D12 backend owns its own cache, and the D3D12.X
//      device proxy owns the cache it creates on first use. The cache stores
//      no pointer, reference or handle to any device or translator state;
//      its device binding is an opaque token.
//   2. Device teardown retires entries. The owner calls
//      `LiftCache::RetireForDeviceTeardown()` before the device is released.
//      Every in-memory entry is dropped and counted in `Stats().retired_entries`
//      and `Stats().device_teardowns`, the binding is dropped and the cache is
//      detached: it answers no lookup and takes no lift until it is bound to a
//      device again, so an entry cannot outlive the device that asked for it.
//   3. Translator reload retires entries. When the build's identity changes
//      (or a caller presents a new one), `LiftCache::ReloadTranslator()`
//      retires every in-memory entry of the old identity, counts it in
//      `Stats().identity_retirements`, and sweeps the cache directory of
//      entries carrying another identity (each deleted and counted in
//      `Stats().retired_disk_entries`).
//   4. Destruction order. The owner destroys the cache last, after device
//      teardown has retired its entries. Because the cache holds no device
//      pointer, device destruction leaves no dangling reference either way.
//
// There is no environment switch for this stage: the rules apply to every
// lift cache unconditionally.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace blackwall::gpu {

// The translator's fixed name, folded into the identity digest.
inline constexpr std::string_view kLiftTranslatorName = "blackwall.rdna2.dxil.lifter";
// The layout version of the identity record itself. A change to how the digest
// is formed from a name and a core version bumps this, so every key moves once.
inline constexpr uint32_t kLiftTranslatorIdentitySchema = 1;

// Who lifted a module and at which core lowering version. `digest` is the
// value carried in the lift key and the entry header.
struct TranslatorIdentity {
    std::string name = std::string(kLiftTranslatorName);
    uint32_t core_version = 0;
    uint64_t digest = 0;

    bool operator==(const TranslatorIdentity& other) const noexcept {
        return digest == other.digest && core_version == other.core_version && name == other.name;
    }
    bool operator!=(const TranslatorIdentity& other) const noexcept { return !(*this == other); }
};

// FNV-1a 64-bit over the identity schema, the name length, the name bytes and
// the core lowering version, with every field little-endian framed so two
// different field layouts cannot collide.
uint64_t TranslatorIdentityDigest(std::string_view name, uint32_t core_version);

// Builds an identity and fills its digest.
TranslatorIdentity MakeTranslatorIdentity(std::string name, uint32_t core_version);

// Allocates a process-unique opaque device token for a cache owner. The value
// is a counter, never an address, so a stored token cannot dangle. The first
// token is 1; 0 is reserved for "no device".
uint64_t NextLiftDeviceToken() noexcept;

// The device binding of one cache: an opaque token and whether it is bound.
// No pointer to the device is ever kept.
class LiftDeviceBinding {
public:
    // Binds to `device_token`. Rebinding to the same token is a no-op; binding
    // a different token while already bound is refused until the current one
    // is released.
    bool Bind(uint64_t device_token) noexcept;
    // Releases the binding if `device_token` is the bound one. A wrong token
    // leaves the binding untouched.
    bool Release(uint64_t device_token) noexcept;
    // Drops the binding whatever token it carries.
    bool ForceRelease() noexcept;

    bool bound() const noexcept { return bound_; }
    uint64_t token() const noexcept { return token_; }

private:
    uint64_t token_ = 0;
    bool bound_ = false;
};

}  // namespace blackwall::gpu
