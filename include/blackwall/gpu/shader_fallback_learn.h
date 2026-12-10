// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/gpu/rdna2_lifter.h"

// Stage F49: the pixel shaders this machine has learned to lift differently.
//
// Stage F25 gave a pixel program two ways to model a console `s_wqm_b32`: keep
// the mask the program found (`kInline`, because DXIL's own helper lanes keep a
// quad alive for derivatives) or end the wave at the `s_wqm` (`kImmediateExit`,
// the driver-compatibility fallback). Which one a driver needs is not something
// the module says; it is a property of the driver, and the only evidence this
// runner has is a device that was removed while a particular pixel shader was
// the last thing submitted.
//
// So the evidence is kept: when a removal is captured and a pixel shader can be
// named as the one that was running, its container hash goes into a small file
// under the user's local application data, and the next boot lifts that shader
// with `kImmediateExit`. The file is a hint, never a verdict: a shader it names
// still has to lift and still has to be accepted by `dxil.dll`, and an entry is
// dropped if the file it came from does not parse.
namespace blackwall::gpu {

// Why a pixel shader was learned: the removal the capture blamed it for.
enum class ShaderStallReason : uint32_t {
    kUnknown = 0,
    kDeviceHung = 1,     // DXGI_ERROR_DEVICE_HUNG
    kDeviceRemoved = 2,  // any other removal, with no page fault
    kPageFault = 3,      // DRED reported a page fault address
    kBarrierStall = 4,   // the stalled command was a barrier
};

const char* ShaderStallReasonName(ShaderStallReason reason);

// The reason a removal is blamed on, from the evidence the capture holds. This
// is the one place the mapping lives, so the shim and a test agree on it.
ShaderStallReason StallReasonOfRemoval(int32_t removal_reason, uint64_t page_fault_va,
                                       uint32_t stalled_op, bool stalled_op_known);

struct LearnedShaderEntry {
    uint64_t shader_hash = 0;  // the console container's hash, as the translation keys it
    ShaderStallReason reason = ShaderStallReason::kUnknown;
    uint32_t removals = 0;  // how many removals named this shader, saturated
};

// The learned-fallback table. One file, one entry per shader:
//
//   "BWLF", version, count, then per entry {hash, reason, removals}
//
// all little endian. Every read validates the magic, the version and the length
// against the count, and a file that fails any check is treated as absent: a
// table the runner cannot trust is worse than no table, because it would change
// how a shader is lifted on evidence nobody can read.
class LearnedShaderFallback {
public:
    // A removal is rare and a run learns one at a time, so the table is small on
    // purpose: the oldest-heard evidence is what gets dropped first.
    static constexpr uint32_t kMaxEntries = 64;
    static constexpr uint32_t kFormatVersion = 1;

    // Reads `path` over the table's current contents. Answers false, and leaves
    // the table empty, when the file is missing or does not validate.
    bool Load(const std::string& path);
    // Writes the table to `path`, creating the directory if it is missing, and
    // replacing the file in one step so a caller never reads half a table.
    bool Save(const std::string& path) const;

    // Records one removal against a shader hash. An entry already present counts
    // one more removal; a new one is added while there is room, and otherwise
    // takes the place of the least-named entry. A hash of 0 is refused, because
    // 0 is what a caller that never computed one passes.
    bool Record(uint64_t shader_hash, ShaderStallReason reason);

    bool Contains(uint64_t shader_hash) const;
    ShaderStallReason ReasonOf(uint64_t shader_hash) const;
    const std::vector<LearnedShaderEntry>& Entries() const { return entries_; }
    uint32_t Count() const { return static_cast<uint32_t>(entries_.size()); }
    void Clear() { entries_.clear(); }

    // Where a run learns when it names no file: `BLACKWALL_LEARNED_FALLBACK` when
    // it is set, otherwise `learned_fallback.bin` under the user's local
    // application data. Empty when neither is available, which turns learning and
    // reading both off rather than writing somewhere unexpected.
    static std::string DefaultPath();

private:
    std::vector<LearnedShaderEntry> entries_;
};

// The lift options a pixel program's container hash earns. A hash the table
// names turns the quad-helper fallback on for a pixel stage and changes nothing
// for any other stage, so a compute program a removal happened to blame keeps
// the lowering it had. A null table, or a hash it does not name, answers
// `options` unchanged.
rdna2::LiftOptions ApplyLearnedQuadFallback(const LearnedShaderFallback* learned,
                                            uint64_t shader_hash, rdna2::HwStage stage,
                                            rdna2::LiftOptions options);

}  // namespace blackwall::gpu
