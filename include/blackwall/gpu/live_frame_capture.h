// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The live frame capture: the D3D12.X shim's command-list boundary calls
// mirrored into the recorder of frame_capture.h while `BLACKWALL_CAPTURE_FRAMES`
// arms it. Off by default (class B): with the switch unset every entry point of
// this header does nothing and the shim path is the one it was.
//
// A live capture frame is one command-list submission, closed at the queue's
// ExecuteCommandLists, not one present: a title that submits several lists
// between two presents becomes one frame per submission. Frame 1 writes to
// `BLACKWALL_CAPTURE_PATH`; frame N writes to the same path with `.<N>`
// appended. A frame is text in the capture format of frame_capture.h, bounded
// by a byte cap; once the cap is reached the rest of that frame is dropped and
// the capture ends with a named comment line the reader accepts and skips.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "blackwall/gpu/frame_capture.h"

namespace blackwall::gpu::capture {

// The text cap one captured frame may grow to, and the byte cap of one resource
// snapshot. A resource a recorded call reads is copied up to the per-resource
// cap and nothing past it, so a capture stays text and bounded.
inline constexpr std::size_t kLiveCaptureByteCap = 1u << 20;    // 1 MiB
inline constexpr std::size_t kLiveCaptureResourceBytes = 8192;  // 8 KiB
// The named line a capped frame ends with, reserved inside the byte cap.
inline constexpr std::size_t kLiveCaptureCapLineBytes = 128;
// How many pipeline snapshots the process registry keeps for a capture.
inline constexpr std::size_t kLiveCapturePipelineRegistry = 512;

// The two switches as the environment states them right now.
struct LiveCaptureSwitch {
    unsigned frames = 0;  // BLACKWALL_CAPTURE_FRAMES: a positive decimal; 0 or anything else is off
    std::string path;     // BLACKWALL_CAPTURE_PATH: an empty path leaves the capture off
};
LiveCaptureSwitch ReadLiveCaptureSwitch();

// True when the environment arms a live capture: frames above zero and a path.
inline bool LiveCaptureArmed() {
    const LiveCaptureSwitch sw = ReadLiveCaptureSwitch();
    return sw.frames != 0 && !sw.path.empty();
}

// FNV-1a over shader bytes: the digest a pipeline snapshot carries in place of
// the bytecode, so a capture pins the variant it ran and carries no shader code.
std::uint64_t ShaderDigest(const void* data, std::size_t size);

// What a live capture has written so far.
struct LiveCaptureSummary {
    unsigned frames = 0;
    unsigned long long records = 0;
    unsigned long long bytes = 0;
    bool capped = false;
};

// One live capture. The shim records into Process(); a test builds its own with
// an explicit configuration and no environment.
class LiveFrameCapture {
public:
    struct Config {
        unsigned frames = 0;
        std::string path;
        std::size_t byte_cap = kLiveCaptureByteCap;
        std::size_t resource_cap = kLiveCaptureResourceBytes;
        static Config FromEnvironment();
    };

    LiveFrameCapture();
    explicit LiveFrameCapture(Config config);

    // The process-wide capture the shim records into. It follows the
    // environment at each frame boundary, so a test can arm and disarm it.
    static LiveFrameCapture& Process();

    // The pending frame's size and clear colour, stated by the shim from the
    // viewport and the clear it sees before the first recorded call.
    void SetFrameSize(std::uint32_t width, std::uint32_t height);
    void SetClearColor(float red, float green, float blue, float alpha);

    // True when this capture has a frame open or another frame to open. The
    // shim checks this before reading any resource; switch off, it is false.
    bool Wants();

    // A pipeline snapshot is registered when a state is created and named by
    // its key when a list binds it.
    void RegisterPipeline(std::uint64_t key, const PipelineSnapshot& pipeline);

    // One resource, copied up to the per-resource cap, keyed by the object the
    // recorded call named. Answers the capture's resource id, 0 when dropped.
    std::uint32_t AddResource(std::uint64_t key, ResourceKind kind, std::string_view name,
                              const void* bytes, std::size_t size);

    // The boundary calls, in the vocabulary of frame_capture.h. Each opens the
    // frame on the first call that needs it while the switch allows a frame.
    void SetPipelineState(std::uint64_t pipeline_key);
    void NoteVertexStride(std::uint32_t stride);
    void SetGraphicsRootDescriptorTable(std::uint32_t root_parameter, std::uint32_t descriptor_base,
                                        std::uint32_t descriptor_count, DescriptorKind kind);
    void SetGraphicsRoot32BitConstants(std::uint32_t root_parameter, std::uint32_t constant_offset,
                                       const std::uint32_t* values, std::uint32_t value_count);
    void ResourceBarrier(std::uint64_t resource_key, const Barrier& barrier);
    void DrawIndexedInstanced(std::uint32_t index_count, std::uint32_t instance_count,
                              std::uint32_t first_index, std::int32_t base_vertex,
                              std::uint32_t first_instance);
    void Dispatch(std::uint32_t groups_x, std::uint32_t groups_y, std::uint32_t groups_z);
    void ExecuteIndirect(IndirectKind kind, std::uint32_t argument_buffer_id, std::uint64_t offset,
                         std::uint32_t max_command_count, std::uint32_t argument_stride);
    void DispatchMesh(std::uint32_t groups_x, std::uint32_t groups_y, std::uint32_t groups_z);
    void CopyBufferRegion(std::uint32_t source_id, std::uint64_t source_offset,
                          std::uint32_t destination_id, std::uint64_t destination_offset,
                          std::uint64_t size);
    void SetMarker(std::string_view marker);

    // Closes the open frame: writes its capture file and the summary line, and
    // counts the frame. A call with no recorded call open does nothing.
    void FinishFrame();

    // Issue #1018: the shim records from several threads, so every entry
    // point and every snapshot getter is serialized by the capture's mutex.
    bool recording() const;
    LiveCaptureSummary summary() const;
    Frame frame() const;

private:
    void RefreshSwitch();
    bool OpenFrame();
    bool Afford(std::size_t bytes);
    std::uint32_t PipelineId(std::uint64_t key);

    mutable std::mutex mutex_;
    Config config_;
    bool follow_environment_ = true;
    Recorder recorder_;
    LiveCaptureSummary summary_;
    unsigned frames_written_ = 0;
    bool frame_open_ = false;
    bool capped_ = false;
    std::size_t frame_bytes_ = 0;
    unsigned long long dropped_ = 0;
    std::uint32_t width_ = 1;
    std::uint32_t height_ = 1;
    float clear_color_[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t vertex_stride_ = 0;
    std::uint32_t last_pipeline_ = 0;
    std::unordered_map<std::uint64_t, PipelineSnapshot> registry_;
    std::unordered_map<std::uint64_t, std::uint32_t> pipeline_ids_;
    std::unordered_map<std::uint64_t, std::uint32_t> resource_ids_;
};

}  // namespace blackwall::gpu::capture
