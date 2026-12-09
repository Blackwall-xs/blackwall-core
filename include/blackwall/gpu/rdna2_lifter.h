// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/rdna2_native.h"

namespace blackwall::rdna2 {

// How much of a program's own wave the DXIL may keep.  A console program that
// runs 64 lanes per wave and a PC GPU that runs 32 need the lifter to say which
// of the two it is emitting for, and by which mapping the 64 lanes fit in 32.
//
// The two mappings differ in how many guest lanes one host thread executes, and
// so in which cross-lane forms the lowering can serve exactly.
//
// `kSplit` is stage B4's emulation: guest lanes 0-31 are one host wave and
// 32-63 the other.  A form that reads across the halves has no host wave that
// holds both of its operands, so it is refused with a stated reason.
//
// `kPaired` is stage F5's: one host wave of 32 threads covers a whole 64-lane
// guest wave and each thread executes guest lane `n` and lane `n + 32`, so both
// halves' values are live in the thread and a cross-half read is a selection
// between them.  It needs a compute program whose thread group is a whole
// number of 32-thread host waves and whose x dimension is the whole group, and
// the caller dispatches half the guest's threads per group (see
// `PairedHostThread` in `rdna2_isa.h`).
enum class Wave64Pairing : uint8_t {
    kSplit = 0,
    kPaired = 1,
};

struct LiftOptions {
    // The wave size the DXIL will run on: 0 follows the program, 32 asks for
    // 32-lane host waves. A 64-lane program on 32-lane waves is emulated as two
    // host waves per guest wave, which the lowering refuses where it cannot be
    // exact instead of guessing.
    uint8_t host_wave_size = 0;
    // Which of the two emulations a 64-lane program on 32-lane host waves uses.
    // It changes nothing unless `host_wave_size` is 32 and the program is a
    // 64-lane one.
    Wave64Pairing wave64_pairing = Wave64Pairing::kSplit;
    // Run the module's optimization fixpoint (constant folding, the integer
    // identities, phi and branch simplification, dead-code elimination and
    // unreachable-block removal) before the module is written.  On by default
    // from stage N10; a caller that wants the translator's own instruction
    // stream can set it false.
    bool optimize = true;
};

// What a lift found out about the module it emitted, for a caller that has to
// wire the module up at run time (Tier 3, issue #96).
struct LiftReport {
    // The module names the per-draw spill arena: the UAV at register 1 that the
    // `scratch_*` lowering reads and writes.  A module that spills nothing names
    // no UAV there, so a caller binds the arena only where it is read.
    bool uses_spill_arena = false;
};

// What a lifted module says about its own run-time needs, read from the module
// rather than remembered beside it. The `PSV0` part of a container a lift emitted
// is the binding table of the module, so a module read back out of the lift cache
// is described exactly as a module a cold lift produced.
LiftReport ReportFromLiftedModule(const std::vector<uint8_t>& dxbc);

// Lifts a decoded RDNA2/GFX10 NativeProgram into a PC-compatible DXBC/DXIL container.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc);

// The same, for a caller that names the host's wave size.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options);

// The same, for a caller that wants to know what the module needs at run time.
Status LiftRdna2ToDxil(
    const NativeProgram& program,
    std::vector<uint8_t>& out_dxbc,
    const LiftOptions& options,
    LiftReport* report);

// The DXIL predicate the lowering of `s_absdiff_i32` compares its two operands
// with, as the `icmp` predicate code (38 is `sgt`, 34 `ugt`).  The ISA's
// instruction is the distance between two signed operands - it answers 2 for
// (1, -1) and 3 for (-1, 2) - so this has to stay the signed predicate: with
// the unsigned one the two readings agree only while both operands share a
// sign, which is the defect the form was reviewed for.
uint8_t AbsDiffI32Predicate();

// The number of dwords of local memory the lowering declares for a program that
// asks for `lds_bytes` of it, and the bound every `ds_*` access is clamped
// against (stage F5).  A program that declares none still needs one dword, so an
// access of a program that writes LDS anyway has an array to land in; a byte
// count that is not a whole number of dwords is rounded up.
uint32_t LiftLdsDwords(uint32_t lds_bytes);

// ---------------------------------------------------------------------------
// Lifted DXIL disk cache (stage C3)
// ---------------------------------------------------------------------------
//
// A lift is a pure function of what it reads: the program's own bytecode, the
// options that change the module it emits, and the shader contract a caller
// signs on top of both (the root layout a program is compiled against).  The
// same three inputs always produce the same DXIL container, so the container is
// worth keeping and reading back instead of lifting it again.
//
// Nothing else is assumed.  The key is a digest of all three inputs, and the
// entry that is written beside it repeats all three, so an entry written for one
// option set, one contract or one program can never be answered for another: a
// disagreement is a corrupt entry, not a hit.

// FNV-1a over a byte range, the checksum the cache's headers and payloads are
// validated with.  Published because an entry's checksums are, so a tool can
// read or repair one without guessing how they are computed.
constexpr uint64_t kLiftCacheFnvOffsetBasis = 1469598103934665603ull;
constexpr uint64_t kLiftCacheFnvPrime = 1099511628211ull;

uint64_t LiftCacheChecksum(const void* data, size_t size);

// The on-disk entry, in the order it sits in the file: this fixed header, then
// exactly `payload_bytes` of module.  Every field is validated on read.  An
// entry that fails any of the checks is deleted and rebuilt, never parsed.
//
// `checksum` covers the header with its own field taken as zero, so a flipped
// bit anywhere in the header is caught before any of it is believed.
struct LiftCacheEntryHeader {
    // "BWLIFTL1", and the only file name prefix the reader accepts.
    uint8_t magic[8];
    // The format version.  A file carrying another one is refused outright; the
    // layout is not guessed at across versions.
    uint32_t format_version;
    // sizeof(LiftCacheEntryHeader), so a header written by another build of
    // this format is refused rather than read at the wrong offsets.
    uint32_t header_bytes;
    uint64_t key;
    uint64_t code_digest;
    uint64_t options_digest;
    uint64_t contract_digest;
    uint64_t payload_bytes;
    uint64_t payload_checksum;
    uint64_t header_checksum;
};
static_assert(sizeof(LiftCacheEntryHeader) == 72, "the on-disk header is a fixed 72 bytes");

// What one lift is identified by.  `combined` is the digest the entry file is
// named and indexed by; the three parts are repeated in the entry so a collision
// or a hand-edited file is refused rather than served.
struct LiftKey {
    uint64_t code_digest = 0;
    uint64_t options_digest = 0;
    uint64_t contract_digest = 0;
    uint64_t combined = 0;

    bool operator==(const LiftKey& other) const noexcept {
        return combined == other.combined && code_digest == other.code_digest &&
               options_digest == other.options_digest && contract_digest == other.contract_digest;
    }
};

// The key a lift of `program` under `options` and `contract_digest` is stored
// under.  `contract_digest` is whatever the caller's own contract signs (a root
// layout, a binding model); passing 0 means the caller has none.
LiftKey MakeLiftKey(const NativeProgram& program, const LiftOptions& options,
                    uint64_t contract_digest = 0);

// What the cache did.  `hits` counts every answer that came from a memory or a
// disk entry, `misses` every lift the translator was asked for, `writes` every
// entry that reached the disk, and `corrupt_rejections` every entry that failed
// validation and was deleted.
struct LiftCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t corrupt_rejections = 0;
    uint64_t writes = 0;
};

// The lifted-DXIL cache of one directory: an in-memory table in front of a
// directory of entry files.  Thread safe.  A cache with no directory keeps its
// entries in memory only, which is what a caller that has no writable place to
// put them gets.
class LiftCache {
public:
    // The on-disk format this build reads and writes.
    static constexpr uint32_t kFormatVersion = 1;
    // The largest module one entry may hold.  A length word past this is refused
    // before anything is sized from it.
    static constexpr uint64_t kMaxEntryBytes = 64ull * 1024ull * 1024ull;
    // The file name suffix of an entry.
    static constexpr const char* kEntrySuffix = ".dxilcache";

    LiftCache() = default;
    explicit LiftCache(std::string directory);

    // Point the cache at a directory.  Entries already in memory are kept, so a
    // caller can set the directory after constructing the cache.  An empty
    // directory makes the cache memory-only and stops every write.
    void SetDirectory(std::string directory);
    std::string Directory() const;

    // Lifts `program` under `options`, answering from memory first, from the
    // disk entry second and from the translator last.  A miss, a rejected entry
    // or a failed write is not an error: the module is lifted and the entry is
    // healed.  The status is the translator's, so a program that cannot be
    // lifted still reports why.
    //
    // `report` (optional) is filled either way: a cold lift from the translator's
    // own report, a cached one from the module the entry holds, so a caller cannot
    // tell a hit from a miss by what the module says about itself.
    Status Lift(const NativeProgram& program, const LiftOptions& options,
                std::vector<uint8_t>& out_dxbc, uint64_t contract_digest = 0,
                LiftReport* report = nullptr);

    // The read half on its own: true when a validated entry was copied into
    // `out_dxbc`, false on a miss or on an entry that failed validation (which
    // is deleted).
    bool Lookup(const LiftKey& key, std::vector<uint8_t>& out_dxbc);

    // Warm-up.  `WarmUpFromDisk` reads every entry in the directory into the
    // memory table and answers how many were accepted.  `WarmUp` pre-lifts each
    // listed program (and so writes what it lifts), which is what a runner does
    // at boot for the shaders it knows it will need.
    uint32_t WarmUpFromDisk();
    uint32_t WarmUp(const std::vector<NativeProgram>& programs, const LiftOptions& options,
                    uint64_t contract_digest = 0);

    // Where an entry for `key` is read from and written to.
    std::string EntryPath(const LiftKey& key) const;

    LiftCacheStats Stats() const;
    size_t MemoryEntries() const;
    // Drops every memory entry.  The directory is left alone.
    void Clear();

private:
    // Reads one entry file and validates all of it.  `expected` is null for a
    // warm-up read, where the key comes from the file itself, and the key to
    // match otherwise.
    bool ReadEntry(const std::string& path, const LiftKey* expected, LiftKey* out_key,
                   std::vector<uint8_t>& out_dxbc);
    // Writes one entry atomically: a temporary file in the same directory first,
    // then a replace under a single call.  A crash leaves the old entry or none,
    // never half an entry.
    bool WriteEntry(const LiftKey& key, const std::vector<uint8_t>& dxbc);

    mutable std::mutex mutex_;
    std::string directory_;
    std::unordered_map<uint64_t, std::vector<uint8_t>> memory_;
    LiftCacheStats stats_;
};

}  // namespace blackwall::rdna2
