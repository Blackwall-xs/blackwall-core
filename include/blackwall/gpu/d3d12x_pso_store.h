// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F71 - the retained pipeline descriptor store behind
// `CreateDerivedGraphicsPipelineStateX`.
//
// The console builds a pipeline state from one already built and keeps the
// parts of it the title names replaced. The host has no such call, so the
// runner rebuilds the state from the description it was built from - and
// that rebuild is only as good as the description it reads. This store is
// where the descriptions live: every graphics state the shim builds is
// retained here as a clone of its own description bytes, together with the
// shader blobs it names, so a derived state never reads a description the
// title may have freed.
//
// Two deduplications keep the store bounded:
//
//  * a description whose bytes and shader blobs are identical to one already
//    retained returns the id it already has, so a title that rebuilds the
//    same state twice retains one clone;
//  * a shader blob is retained once per distinct byte content, by hash, so a
//    title that builds a hundred states over the same vertex program stores
//    its bytes once.
//
// The store holds plain bytes and hashes, and decides nothing about D3D12;
// the shim reads a clone back and hands the host what it names.

#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::gpu::d3d12x {

// The shader stages a graphics state names, in the order the store indexes
// them. A stage the state has none of retains no blob.
inline constexpr size_t kGraphicsShaderStageCount = 5;  // VS, PS, GS, HS, DS

struct RetainedGraphicsPso {
    std::uint32_t id = 0;
    // The cloned description bytes, exactly as the caller passed them.
    std::vector<std::uint8_t> descriptor;
    // One blob id per stage, 0 for a stage the state has none of.
    std::uint32_t shader_blob_ids[kGraphicsShaderStageCount] = {};
};

class GraphicsPsoStore {
public:
    GraphicsPsoStore() = default;

    // Retains a description clone and its shader blobs, in the stage order
    // above. Two calls with the same descriptor bytes and the same blob
    // contents answer with the same id. A descriptor of zero bytes is
    // refused: a state with no description cannot be rebuilt from.
    Status Retain(const void* descriptor, size_t descriptor_bytes,
                  const std::vector<std::pair<const void*, size_t>>& shader_blobs,
                  std::uint32_t* out_id);

    // The retained state for an id, or null.
    const RetainedGraphicsPso* Find(std::uint32_t id) const;

    // The bytes of a retained shader blob. A blob id of zero, or one the
    // store never retained, is refused.
    Status ShaderBlob(std::uint32_t blob_id, std::vector<std::uint8_t>& out) const;

    size_t DescriptorCount() const;
    size_t ShaderBlobCount() const;
    std::uint64_t ShaderBlobBytes() const;
    void Clear();

private:
    struct Blob {
        std::uint64_t hash = 0;
        std::vector<std::uint8_t> bytes;
    };
    std::vector<RetainedGraphicsPso> descriptors_;  // index + 1 is the id
    std::vector<Blob> blobs_;                       // index + 1 is the blob id
    // Digest of (descriptor bytes, blob hashes) to the id it was retained as.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> seen_;
    // Device creation is free-threaded, so every access to the vectors is
    // guarded. A pointer Find returns is stable only until the next Retain
    // grows the descriptors, so a caller that keeps one across a Retain must
    // copy it; the shim reads its clone out immediately.
    mutable std::mutex mutex_;
};

// The decision over a `CreateDerivedGraphicsPipelineStateX` call. The base's
// description is retained by the store at the base's own creation, so the
// plan asks whether the id is real rather than whether somebody remembered
// to keep a pointer alive.
enum class DerivedPsoAction : std::uint8_t {
    // Nothing but a hint the host has no field for changed: the base object
    // is handed back.
    ReuseBase,
    // The base's retained description with the overrides applied is built.
    RebuildFromBase,
    // The call cannot be honoured and answers with the diagnostic.
    Refuse,
};

const char* DerivedPsoActionName(DerivedPsoAction action);

struct DerivedPsoRequest {
    bool has_base = false;
    // The id the store answered the base's creation with; 0 when the base was
    // built before this build kept descriptions, or is not a graphics state.
    std::uint32_t base_retained_id = 0;
    std::uint32_t overridden_states = 0;
    // The console-only hi-Z request, carried and logged, never applied.
    bool requests_depth_acceleration = false;
};

struct DerivedPsoPlan {
    DerivedPsoAction action = DerivedPsoAction::Refuse;
    bool depth_acceleration_ignored = false;
    std::string diagnostic;
};

DerivedPsoPlan PlanDerivedGraphicsPipelineStateX(const DerivedPsoRequest& request);

}  // namespace blackwall::gpu::d3d12x
