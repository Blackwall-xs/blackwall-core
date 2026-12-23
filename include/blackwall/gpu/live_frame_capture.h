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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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

// ---------------------------------------------------------------------------
// Issue #1000: the 4-frame burst GPU flight recorder.
//
// A class B switch (`BLACKWALL_GPU_FLIGHT_RECORDER`, exact "1", off by default)
// arms a fixed four-frame burst graph of the command, barrier and pass nodes a
// submission records. While idle (the switch off and no anomaly burst window
// open) every hot-path note call is a single relaxed atomic load and a return:
// no allocation, no lock and no clock read. An anomaly trigger
// (`GpuBurstNoteAnomaly`) arms the following four frames whether or not the
// switch is on, closes the burst itself after the fourth frame and returns the
// hot path to idle. Nothing here names a title, a package or a capture.
inline constexpr char kGpuFlightRecorderSwitchName[] = "BLACKWALL_GPU_FLIGHT_RECORDER";
inline constexpr std::size_t kGpuFlightBurstFrames = 4;
inline constexpr std::size_t kGpuFlightBurstMaxNodes = 128;

// The anomaly tags a caller can raise to arm a burst.
inline constexpr uint64_t kGpuFlightAnomalyDeviceRemoved = 1;
inline constexpr uint64_t kGpuFlightAnomalyPresentRefused = 2;

enum class GpuFlightOpKind : uint8_t {
    Command = 0,
    Barrier = 1,
    Pass = 2,
};

const char* GpuFlightOpKindName(GpuFlightOpKind kind) noexcept;

// One node of the burst graph: a command, a barrier or a pass marker, with the
// pass segment it belongs to and its generic arguments.
struct GpuFlightNode {
    GpuFlightOpKind kind = GpuFlightOpKind::Command;
    uint32_t code = 0;
    uint32_t pass = 0;
    uint64_t resource = 0;
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
};

struct GpuFlightFrame {
    uint64_t frame = 0;
    uint32_t node_count = 0;
    uint32_t pass_count = 0;
    uint32_t dropped_nodes = 0;
    uint64_t anomaly = 0;
    std::array<GpuFlightNode, kGpuFlightBurstMaxNodes> nodes{};
};

struct GpuBurstSnapshot {
    uint64_t sequence = 0;
    bool switch_armed = false;
    uint64_t anomaly = 0;
    uint32_t frame_count = 0;
    std::array<GpuFlightFrame, kGpuFlightBurstFrames> frames{};
};

// The switch is exact "1"; absent, empty or any other value leaves it off.
bool GpuFlightRecorderSwitchOn(const char* value) noexcept;

// The bounded burst text: one `[Blackwall][gpu-flight]` header line, one line
// per captured frame and one line per node, oldest frame first.
std::string FormatGpuBurstSnapshot(const GpuBurstSnapshot& snapshot);

class GpuBurstFlightRecorder {
public:
    // Where a closed anomaly burst is sent when one is formatted.
    using SinkFn = std::function<void(const std::string&)>;

    GpuBurstFlightRecorder();
    ~GpuBurstFlightRecorder();
    GpuBurstFlightRecorder(const GpuBurstFlightRecorder&) = delete;
    GpuBurstFlightRecorder& operator=(const GpuBurstFlightRecorder&) = delete;

    // The switch armed path: with `armed` the four-frame ring captures
    // continuously. Setting it back to false drops the hot path to idle.
    void SetSwitchArmed(bool armed) noexcept;
    void SetSink(SinkFn sink);

    // Hot path. Each is a single relaxed atomic load when idle.
    void NoteCommand(uint32_t code, uint64_t resource, uint64_t arg0 = 0,
                     uint64_t arg1 = 0) noexcept;
    void NoteBarrier(uint32_t flags, uint64_t resource, uint64_t arg0 = 0,
                     uint64_t arg1 = 0) noexcept;
    void NotePass(uint32_t code, uint64_t pass_id) noexcept;
    // Closes the open frame; the fourth frame of an anomaly window closes the
    // burst and returns the recorder to idle when the switch is off.
    void FinishFrame() noexcept;
    // Arms a four-frame burst from the anomaly, whether or not the switch is on.
    void NoteAnomaly(uint64_t tag) noexcept;

    // True while the switch is armed or an anomaly burst window is open.
    bool active() const noexcept;
    uint64_t burst_count() const noexcept;
    // A copy of the four-frame ring, oldest frame first.
    GpuBurstSnapshot Snapshot() const noexcept;

    // The process-wide recorder, or nullptr with the switch off.
    static GpuBurstFlightRecorder* FromEnvironment();
    // The process-wide recorder, created even with the switch off so an anomaly
    // can arm a burst.
    static GpuBurstFlightRecorder* EnsureProcess();

private:
    struct State;
    std::unique_ptr<State> state_;
};

// The process-wide arming flag, resolved from the environment once. With the
// switch off and no anomaly burst window open a hot-path call is one relaxed
// atomic load and a return.
std::atomic<bool>& GpuFlightRecorderArmedFlag() noexcept;
inline bool GpuFlightRecorderArmed() noexcept {
    return GpuFlightRecorderArmedFlag().load(std::memory_order_relaxed);
}

// The active-path note helpers the process-wide helpers below call once the one
// relaxed atomic check passed.
void GpuBurstRecordCommand(uint32_t code, uint64_t resource, uint64_t arg0,
                           uint64_t arg1) noexcept;
void GpuBurstRecordBarrier(uint32_t flags, uint64_t resource, uint64_t arg0,
                           uint64_t arg1) noexcept;
void GpuBurstRecordPass(uint32_t code, uint64_t pass_id) noexcept;
void GpuBurstRecordFrameBoundary() noexcept;

// Process-wide hot-path helpers: one relaxed atomic load when idle.
inline void GpuBurstNoteCommand(uint32_t code, uint64_t resource, uint64_t arg0 = 0,
                                uint64_t arg1 = 0) noexcept {
    if (!GpuFlightRecorderArmed()) return;
    GpuBurstRecordCommand(code, resource, arg0, arg1);
}
inline void GpuBurstNoteBarrier(uint32_t flags, uint64_t resource, uint64_t arg0 = 0,
                                uint64_t arg1 = 0) noexcept {
    if (!GpuFlightRecorderArmed()) return;
    GpuBurstRecordBarrier(flags, resource, arg0, arg1);
}
inline void GpuBurstNotePass(uint32_t code, uint64_t pass_id) noexcept {
    if (!GpuFlightRecorderArmed()) return;
    GpuBurstRecordPass(code, pass_id);
}
inline void GpuBurstNoteFrameBoundary() noexcept {
    if (!GpuFlightRecorderArmed()) return;
    GpuBurstRecordFrameBoundary();
}
// An anomaly arms a four-frame burst whether or not the switch is on; the path
// is rare, so it resolves the process recorder with no hot-path constraint.
void GpuBurstNoteAnomaly(uint64_t tag) noexcept;

// ---------------------------------------------------------------------------
// Issue #1078: opt-in compute NaN/Inf and render-target flicker watchdog
// ---------------------------------------------------------------------------
//
// The watchdog is dormant until armed: with BLACKWALL_GPU_WATCHDOG unset or any
// value other than exact "1", every Observe call returns kNone, allocates
// nothing and moves no counter. Armed, a caller hands it the float values of a
// compute output or a render target: a NaN or infinity is finding kNaN or kInf,
// and a target whose values change by more than the flicker delta across a
// threshold fraction of samples between two observations is finding kFlicker.
// The per-target sample history is bounded, so a long run cannot grow the
// watchdog without limit.

inline constexpr char kGpuWatchdogSwitchName[] = "BLACKWALL_GPU_WATCHDOG";
inline constexpr uint32_t kGpuWatchdogDefaultFlickerPermille = 500;
inline constexpr float kGpuWatchdogDefaultFlickerDelta = 0.5f;
inline constexpr size_t kGpuWatchdogDefaultSamples = 256;
inline constexpr size_t kGpuWatchdogDefaultTargets = 64;

// Exact "1" only; anything else leaves the watchdog unarmed.
bool GpuWatchdogSwitchOn(const char* value) noexcept;
bool GpuWatchdogArmed();

enum class GpuWatchdogFinding : uint8_t {
    kNone = 0,
    kNaN = 1,
    kInf = 2,
    kFlicker = 3,
};

// "none", "nan", "inf" or "flicker".
const char* GpuWatchdogFindingName(GpuWatchdogFinding finding) noexcept;

struct GpuWatchdogConfig {
    uint32_t flicker_permille = kGpuWatchdogDefaultFlickerPermille;
    float flicker_delta = kGpuWatchdogDefaultFlickerDelta;
    size_t max_samples = kGpuWatchdogDefaultSamples;
    size_t max_targets = kGpuWatchdogDefaultTargets;
};

struct GpuWatchdogStats {
    uint64_t observations = 0;
    uint64_t nan_findings = 0;
    uint64_t inf_findings = 0;
    uint64_t flicker_findings = 0;
    uint64_t nan_values = 0;
    uint64_t inf_values = 0;
    uint64_t watched_targets = 0;
    uint64_t dropped_targets = 0;
    GpuWatchdogFinding last_finding = GpuWatchdogFinding::kNone;
    uint64_t last_target = 0;
    uint64_t last_frame = 0;
};

class GpuWatchdog {
public:
    GpuWatchdog();
    explicit GpuWatchdog(GpuWatchdogConfig config, bool armed = false);
    ~GpuWatchdog();
    GpuWatchdog(const GpuWatchdog&) = delete;
    GpuWatchdog& operator=(const GpuWatchdog&) = delete;

    void SetArmed(bool armed);
    bool armed() const;
    void BeginFrame(uint64_t frame);

    // A compute dispatch output and a render target input are watched apart,
    // even when both carry the same id.
    GpuWatchdogFinding ObserveComputeOutput(uint64_t pass_id, const float* values,
                                            size_t count);
    GpuWatchdogFinding ObserveRenderTarget(uint64_t target_id, const float* pixels,
                                           size_t count);

    void Reset();
    GpuWatchdogStats Stats() const;

    // The process-wide watchdog, armed from BLACKWALL_GPU_WATCHDOG.
    static GpuWatchdog& Process();

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace blackwall::gpu::capture
