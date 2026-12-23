// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/live_frame_capture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "../runtime/diag_process_state.h"

namespace blackwall::gpu::capture {
namespace {

// A plain positive decimal and nothing else: `12abc`, a negative value, an
// implausible count and an empty string are all off, so a typo arms no capture.
unsigned ParseFrameCount(const char* text) {
    if (text == nullptr || *text == '\0') return 0;
    unsigned value = 0;
    for (const char* at = text; *at != '\0'; ++at) {
        if (*at < '0' || *at > '9') return 0;
        if (value > 100000u) return 0;
        value = value * 10u + static_cast<unsigned>(*at - '0');
    }
    return value > 100000u ? 0u : value;
}

}  // namespace

LiveCaptureSwitch ReadLiveCaptureSwitch() {
    LiveCaptureSwitch state;
    state.frames = ParseFrameCount(std::getenv("BLACKWALL_CAPTURE_FRAMES"));
    const char* path = std::getenv("BLACKWALL_CAPTURE_PATH");
    if (path != nullptr) state.path = path;
    return state;
}

std::uint64_t ShaderDigest(const void* data, std::size_t size) {
    // FNV-1a, 64 bit, the same constants replay::HashBytes uses.
    std::uint64_t hash = 1469598103934665603ull;
    if (data == nullptr) return hash;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t index = 0; index < size; ++index) {
        hash ^= static_cast<std::uint64_t>(bytes[index]);
        hash *= 1099511628211ull;
    }
    return hash;
}

LiveFrameCapture::Config LiveFrameCapture::Config::FromEnvironment() {
    Config config;
    const LiveCaptureSwitch sw = ReadLiveCaptureSwitch();
    config.frames = sw.frames;
    config.path = sw.path;
    return config;
}

LiveFrameCapture::LiveFrameCapture() : config_(Config::FromEnvironment()), follow_environment_(true) {}

LiveFrameCapture::LiveFrameCapture(Config config)
    : config_(std::move(config)), follow_environment_(false) {}

LiveFrameCapture& LiveFrameCapture::Process() {
    static LiveFrameCapture process;
    return process;
}

void LiveFrameCapture::RefreshSwitch() {
    if (!follow_environment_) return;
    const LiveCaptureSwitch sw = ReadLiveCaptureSwitch();
    if (sw.frames == config_.frames && sw.path == config_.path) return;
    config_.frames = sw.frames;
    config_.path = sw.path;
    frames_written_ = 0;
    summary_ = LiveCaptureSummary{};
    frame_open_ = false;
    capped_ = false;
    dropped_ = 0;
}

void LiveFrameCapture::SetFrameSize(std::uint32_t width, std::uint32_t height) {
    std::lock_guard<std::mutex> lock(mutex_);
    width_ = width == 0 ? 1u : width;
    height_ = height == 0 ? 1u : height;
}

void LiveFrameCapture::SetClearColor(float red, float green, float blue, float alpha) {
    std::lock_guard<std::mutex> lock(mutex_);
    clear_color_[0] = red;
    clear_color_[1] = green;
    clear_color_[2] = blue;
    clear_color_[3] = alpha;
}

bool LiveFrameCapture::Wants() {
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshSwitch();
    if (frame_open_) return !capped_;
    return config_.frames != 0 && !config_.path.empty() && frames_written_ < config_.frames;
}

bool LiveFrameCapture::OpenFrame() {
    if (frame_open_) return true;
    RefreshSwitch();
    if (config_.frames == 0 || config_.path.empty() || frames_written_ >= config_.frames) {
        return false;
    }
    recorder_.BeginFrame("live-frame", width_, height_);
    recorder_.SetClearColor(clear_color_[0], clear_color_[1], clear_color_[2], clear_color_[3]);
    frame_open_ = true;
    capped_ = false;
    // The header and frame line, so the byte account bounds the whole file.
    frame_bytes_ = 320;
    dropped_ = 0;
    pipeline_ids_.clear();
    resource_ids_.clear();
    return true;
}

bool LiveFrameCapture::Afford(std::size_t bytes) {
    if (capped_) {
        ++dropped_;
        return false;
    }
    const std::size_t limit = config_.byte_cap > kLiveCaptureCapLineBytes
                                  ? config_.byte_cap - kLiveCaptureCapLineBytes
                                  : 0;
    if (bytes > limit || frame_bytes_ > limit - bytes) {
        capped_ = true;
        ++dropped_;
        return false;
    }
    frame_bytes_ += bytes;
    return true;
}

void LiveFrameCapture::RegisterPipeline(std::uint64_t key, const PipelineSnapshot& pipeline) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = registry_.find(key);
    if (found == registry_.end() && registry_.size() >= kLiveCapturePipelineRegistry) return;
    registry_[key] = pipeline;
}

std::uint32_t LiveFrameCapture::AddResource(std::uint64_t key, ResourceKind kind,
                                            std::string_view name, const void* bytes,
                                            std::size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame()) return 0;
    const auto found = resource_ids_.find(key);
    if (found != resource_ids_.end()) return found->second;
    const std::size_t count = size < config_.resource_cap ? size : config_.resource_cap;
    if (bytes == nullptr || count == 0) return 0;
    // One resource line and its hex data lines, which cost two characters a byte.
    if (!Afford(80 + 3 * count + name.size())) return 0;
    const std::uint32_t id = recorder_.AddResource(kind, name, bytes, count);
    resource_ids_.emplace(key, id);
    return id;
}

std::uint32_t LiveFrameCapture::PipelineId(std::uint64_t key) {
    const auto found = pipeline_ids_.find(key);
    if (found != pipeline_ids_.end()) return found->second;
    PipelineSnapshot snapshot;
    const auto registered = registry_.find(key);
    if (registered != registry_.end()) snapshot = registered->second;
    if (snapshot.vertex_stride == 0) snapshot.vertex_stride = vertex_stride_;
    const std::uint32_t id = recorder_.AddPipeline(snapshot);
    pipeline_ids_.emplace(key, id);
    return id;
}

void LiveFrameCapture::NoteVertexStride(std::uint32_t stride) {
    std::lock_guard<std::mutex> lock(mutex_);
    vertex_stride_ = stride;
}

void LiveFrameCapture::SetPipelineState(std::uint64_t pipeline_key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame()) return;
    const bool fresh = pipeline_ids_.find(pipeline_key) == pipeline_ids_.end();
    if (!Afford(fresh ? 400 : 160)) return;
    last_pipeline_ = PipelineId(pipeline_key);
    recorder_.SetPipelineState(last_pipeline_);
}

void LiveFrameCapture::SetGraphicsRootDescriptorTable(std::uint32_t root_parameter,
                                                      std::uint32_t descriptor_base,
                                                      std::uint32_t descriptor_count,
                                                      DescriptorKind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame() || !Afford(200)) return;
    recorder_.SetGraphicsRootDescriptorTable(root_parameter, descriptor_base, descriptor_count, kind);
}

void LiveFrameCapture::SetGraphicsRoot32BitConstants(std::uint32_t root_parameter,
                                                     std::uint32_t constant_offset,
                                                     const std::uint32_t* values,
                                                     std::uint32_t value_count) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (values == nullptr || value_count == 0) return;
    if (!OpenFrame() || !Afford(160 + 8 * static_cast<std::size_t>(value_count))) return;
    recorder_.SetGraphicsRoot32BitConstants(root_parameter, constant_offset, values, value_count);
}

void LiveFrameCapture::ResourceBarrier(std::uint64_t resource_key, const Barrier& barrier) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame()) return;
    // A barrier names a resource the capture must carry, or ReadCapture refuses
    // the file: only a resource a recorded draw already snapshotted is kept.
    const auto found = resource_ids_.find(resource_key);
    if (found == resource_ids_.end()) return;
    if (!Afford(200)) return;
    Barrier copy = barrier;
    copy.resource = found->second;
    recorder_.ResourceBarrier(copy);
}

void LiveFrameCapture::DrawIndexedInstanced(std::uint32_t index_count, std::uint32_t instance_count,
                                            std::uint32_t first_index, std::int32_t base_vertex,
                                            std::uint32_t first_instance) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame() || !Afford(160)) return;
    recorder_.DrawIndexedInstanced(index_count, instance_count, first_index, base_vertex,
                                   first_instance);
}

void LiveFrameCapture::Dispatch(std::uint32_t groups_x, std::uint32_t groups_y,
                                std::uint32_t groups_z) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame() || !Afford(128)) return;
    recorder_.Dispatch(groups_x, groups_y, groups_z);
}

void LiveFrameCapture::ExecuteIndirect(IndirectKind kind, std::uint32_t argument_buffer_id,
                                       std::uint64_t offset, std::uint32_t max_command_count,
                                       std::uint32_t argument_stride) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame() || !Afford(160)) return;
    recorder_.ExecuteIndirect(kind, argument_buffer_id, offset, max_command_count, argument_stride);
}

void LiveFrameCapture::DispatchMesh(std::uint32_t groups_x, std::uint32_t groups_y,
                                    std::uint32_t groups_z) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame() || !Afford(128)) return;
    recorder_.DispatchMesh(groups_x, groups_y, groups_z);
}

void LiveFrameCapture::CopyBufferRegion(std::uint32_t source_id, std::uint64_t source_offset,
                                        std::uint32_t destination_id,
                                        std::uint64_t destination_offset, std::uint64_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame() || !Afford(160)) return;
    recorder_.CopyBufferRegion(source_id, source_offset, destination_id, destination_offset, size);
}

void LiveFrameCapture::SetMarker(std::string_view marker) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!OpenFrame() || !Afford(160 + 3 * marker.size())) return;
    recorder_.SetMarker(marker);
}

bool LiveFrameCapture::recording() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_open_ && !capped_;
}

LiveCaptureSummary LiveFrameCapture::summary() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return summary_;
}

Frame LiveFrameCapture::frame() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return recorder_.frame();
}

void LiveFrameCapture::FinishFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!frame_open_) return;
    const Frame& frame = recorder_.Finish();
    if (frame.calls.empty()) {
        // No boundary call was recorded, so there is no frame to write.
        frame_open_ = false;
        capped_ = false;
        return;
    }
    std::string text = WriteCapture(frame);
    if (capped_) {
        char line[192];
        std::snprintf(line, sizeof(line), "# capture-capped reason=byte-cap cap=%zu dropped=%llu\n",
                      config_.byte_cap, dropped_);
        text += line;
    }
    frames_written_ += 1;
    std::string target = config_.path;
    if (frames_written_ > 1) target += "." + std::to_string(frames_written_);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (out) {
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
    }
    summary_.frames = frames_written_;
    summary_.records += static_cast<unsigned long long>(frame.pipelines.size() +
                                                        frame.resources.size() + frame.calls.size());
    summary_.bytes += static_cast<unsigned long long>(text.size());
    summary_.capped = summary_.capped || capped_;
    std::fprintf(stderr,
                 "[Blackwall][capture] live frame capture: frames=%u records=%llu bytes=%llu "
                 "capped=%u path=%s\n",
                 summary_.frames, summary_.records, summary_.bytes, capped_ ? 1u : 0u,
                 target.c_str());
    frame_open_ = false;
    capped_ = false;
}

// ---------------------------------------------------------------------------
// Issue #1000: the 4-frame burst GPU flight recorder.
// ---------------------------------------------------------------------------
namespace {

std::atomic<GpuBurstFlightRecorder*>& GpuProcessRecorderSlot() noexcept {
    return diag_process::SharedDiagState().gpu_flight_recorder;
}

std::mutex& GpuProcessRecorderMutex() {
    static std::mutex mutex;
    return mutex;
}

}  // namespace

struct GpuBurstFlightRecorder::State {
    struct RingFrame {
        GpuFlightFrame frame{};
    };

    // The four-frame ring and its seqlock version: odd while a note or frame
    // boundary writes, even when stable, so Snapshot() can copy without a lock.
    std::array<RingFrame, kGpuFlightBurstFrames> ring{};
    std::atomic<uint64_t> version{0};
    std::atomic<bool> active{false};
    std::atomic<bool>* external_active = nullptr;
    std::atomic<uint64_t> bursts{0};
    SinkFn sink;
    std::mutex sink_mutex;
    // Serializes every record mutation so the ring, the cursor and the frame
    // counters cannot be torn by concurrent submission threads. Snapshots stay
    // lock free and use the version word as a seqlock.
    std::mutex write_mutex;

    bool switch_armed = false;
    bool anomaly_window = false;
    uint32_t burst_remaining = 0;
    uint64_t burst_anomaly = 0;
    uint64_t frame_serial = 0;
    uint32_t cursor = 0;
    uint32_t frame_count = 0;
    uint32_t current_pass = 0;
    bool frame_open = false;

    void BeginWrite() noexcept { version.fetch_add(1, std::memory_order_relaxed); }
    void EndWrite() noexcept { version.fetch_add(1, std::memory_order_release); }

    void SetActive(bool on) noexcept {
        active.store(on, std::memory_order_relaxed);
        if (external_active != nullptr) external_active->store(on, std::memory_order_relaxed);
    }

    void StartFrameIfNeeded() noexcept {
        if (frame_open) return;
        RingFrame& slot = ring[cursor % kGpuFlightBurstFrames];
        slot.frame = GpuFlightFrame{};
        slot.frame.frame = ++frame_serial;
        slot.frame.anomaly = anomaly_window ? burst_anomaly : 0;
        current_pass = 0;
        frame_open = true;
    }

    void AppendNode(GpuFlightOpKind kind, uint32_t code, uint64_t resource, uint64_t arg0,
                    uint64_t arg1) noexcept {
        std::lock_guard<std::mutex> lock(write_mutex);
        BeginWrite();
        StartFrameIfNeeded();
        GpuFlightFrame& frame = ring[cursor % kGpuFlightBurstFrames].frame;
        if (frame.node_count < kGpuFlightBurstMaxNodes) {
            GpuFlightNode& node = frame.nodes[frame.node_count];
            node.kind = kind;
            node.code = code;
            node.pass = current_pass;
            node.resource = resource;
            node.arg0 = arg0;
            node.arg1 = arg1;
            ++frame.node_count;
        } else {
            ++frame.dropped_nodes;
        }
        EndWrite();
    }

    // Caller holds a stable (even) seqlock version or is the only writer.
    void CopyInto(GpuBurstSnapshot* out) const noexcept {
        out->switch_armed = switch_armed;
        out->anomaly = burst_anomaly;
        out->frame_count = frame_count;
        const uint32_t oldest = frame_count == kGpuFlightBurstFrames ? cursor : 0u;
        for (uint32_t i = 0; i < frame_count; ++i) {
            out->frames[i] = ring[(oldest + i) % kGpuFlightBurstFrames].frame;
        }
        for (uint32_t i = frame_count; i < kGpuFlightBurstFrames; ++i) {
            out->frames[i] = GpuFlightFrame{};
        }
    }

    GpuBurstSnapshot CopySnapshot() const noexcept {
        for (int attempt = 0; attempt < 1024; ++attempt) {
            const uint64_t before = version.load(std::memory_order_acquire);
            if ((before & 1u) != 0) {
                std::this_thread::yield();
                continue;
            }
            GpuBurstSnapshot candidate{};
            CopyInto(&candidate);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t after = version.load(std::memory_order_acquire);
            if (before == after) {
                candidate.sequence = bursts.load(std::memory_order_relaxed);
                return candidate;
            }
            std::this_thread::yield();
        }
        // Continuous writers starved every retry: answer an empty snapshot
        // rather than a torn one.
        GpuBurstSnapshot empty{};
        empty.sequence = bursts.load(std::memory_order_relaxed);
        return empty;
    }

    void Deliver(const std::string& text) {
        SinkFn sink_copy;
        {
            std::lock_guard<std::mutex> lock(sink_mutex);
            sink_copy = sink;
        }
        if (sink_copy) {
            sink_copy(text);
        } else {
            std::fprintf(stderr, "%s\n", text.c_str());
        }
    }
};

const char* GpuFlightOpKindName(GpuFlightOpKind kind) noexcept {
    switch (kind) {
        case GpuFlightOpKind::Command: return "command";
        case GpuFlightOpKind::Barrier: return "barrier";
        case GpuFlightOpKind::Pass: return "pass";
    }
    return "unknown";
}

bool GpuFlightRecorderSwitchOn(const char* value) noexcept {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

std::atomic<bool>& GpuFlightRecorderArmedFlag() noexcept {
    auto& shared = diag_process::SharedDiagState();
    static const bool resolved = [] {
        auto& state = diag_process::SharedDiagState();
        bool expected = false;
        if (state.gpu_flight_resolved.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
            state.gpu_flight_armed.store(
                GpuFlightRecorderSwitchOn(std::getenv(kGpuFlightRecorderSwitchName)),
                std::memory_order_release);
        }
        return true;
    }();
    (void)resolved;
    return shared.gpu_flight_armed;
}

std::string FormatGpuBurstSnapshot(const GpuBurstSnapshot& snapshot) {
    std::string out;
    char line[224] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][gpu-flight] burst=%llu switch_armed=%u anomaly=%llu frames=%u",
                  static_cast<unsigned long long>(snapshot.sequence),
                  snapshot.switch_armed ? 1u : 0u,
                  static_cast<unsigned long long>(snapshot.anomaly),
                  static_cast<unsigned>(snapshot.frame_count));
    out += line;
    for (uint32_t f = 0; f < snapshot.frame_count; ++f) {
        const GpuFlightFrame& frame = snapshot.frames[f];
        std::snprintf(line, sizeof(line),
                      "\nburst_frame=%u frame=%llu passes=%u nodes=%u dropped=%u "
                      "anomaly=%llu",
                      static_cast<unsigned>(f), static_cast<unsigned long long>(frame.frame),
                      static_cast<unsigned>(frame.pass_count),
                      static_cast<unsigned>(frame.node_count),
                      static_cast<unsigned>(frame.dropped_nodes),
                      static_cast<unsigned long long>(frame.anomaly));
        out += line;
        for (uint32_t n = 0; n < frame.node_count; ++n) {
            const GpuFlightNode& node = frame.nodes[n];
            std::snprintf(line, sizeof(line),
                          "\n  node=%u kind=%s code=%u pass=%u resource=%llu arg0=%llu "
                          "arg1=%llu",
                          static_cast<unsigned>(n), GpuFlightOpKindName(node.kind),
                          static_cast<unsigned>(node.code), static_cast<unsigned>(node.pass),
                          static_cast<unsigned long long>(node.resource),
                          static_cast<unsigned long long>(node.arg0),
                          static_cast<unsigned long long>(node.arg1));
            out += line;
        }
    }
    return out;
}

GpuBurstFlightRecorder::GpuBurstFlightRecorder() : state_(std::make_unique<State>()) {}
GpuBurstFlightRecorder::~GpuBurstFlightRecorder() = default;

void GpuBurstFlightRecorder::SetSwitchArmed(bool armed) noexcept {
    if (!state_) return;
    State& state = *state_;
    bool keep_active = false;
    {
        std::lock_guard<std::mutex> lock(state.write_mutex);
        state.BeginWrite();
        state.switch_armed = armed;
        keep_active = state.anomaly_window;
        state.EndWrite();
    }
    if (armed || keep_active) {
        state.SetActive(true);
    } else {
        state.SetActive(false);
    }
}

void GpuBurstFlightRecorder::SetSink(SinkFn sink) {
    if (!state_) return;
    std::lock_guard<std::mutex> lock(state_->sink_mutex);
    state_->sink = std::move(sink);
}

void GpuBurstFlightRecorder::NoteCommand(uint32_t code, uint64_t resource, uint64_t arg0,
                                         uint64_t arg1) noexcept {
    if (!state_ || !state_->active.load(std::memory_order_relaxed)) return;
    state_->AppendNode(GpuFlightOpKind::Command, code, resource, arg0, arg1);
}

void GpuBurstFlightRecorder::NoteBarrier(uint32_t flags, uint64_t resource, uint64_t arg0,
                                         uint64_t arg1) noexcept {
    if (!state_ || !state_->active.load(std::memory_order_relaxed)) return;
    state_->AppendNode(GpuFlightOpKind::Barrier, flags, resource, arg0, arg1);
}

void GpuBurstFlightRecorder::NotePass(uint32_t code, uint64_t pass_id) noexcept {
    if (!state_ || !state_->active.load(std::memory_order_relaxed)) return;
    State& state = *state_;
    std::lock_guard<std::mutex> lock(state.write_mutex);
    state.BeginWrite();
    state.StartFrameIfNeeded();
    GpuFlightFrame& frame = state.ring[state.cursor % kGpuFlightBurstFrames].frame;
    const uint32_t pass_index = frame.pass_count;
    if (frame.node_count < kGpuFlightBurstMaxNodes) {
        GpuFlightNode& node = frame.nodes[frame.node_count];
        node.kind = GpuFlightOpKind::Pass;
        node.code = code;
        node.pass = pass_index;
        node.resource = pass_id;
        ++frame.node_count;
    } else {
        ++frame.dropped_nodes;
    }
    ++frame.pass_count;
    state.current_pass = pass_index;
    state.EndWrite();
}

void GpuBurstFlightRecorder::FinishFrame() noexcept {
    if (!state_ || !state_->active.load(std::memory_order_relaxed)) return;
    State& state = *state_;
    bool closed_burst = false;
    bool switch_armed = false;
    GpuBurstSnapshot snapshot{};
    {
        std::lock_guard<std::mutex> lock(state.write_mutex);
        state.BeginWrite();
        state.StartFrameIfNeeded();
        state.frame_open = false;
        if (state.frame_count < kGpuFlightBurstFrames) ++state.frame_count;
        state.cursor = (state.cursor + 1) % kGpuFlightBurstFrames;
        if (state.anomaly_window) {
            if (state.burst_remaining > 0) --state.burst_remaining;
            if (state.burst_remaining == 0) {
                state.anomaly_window = false;
                closed_burst = true;
                state.bursts.fetch_add(1, std::memory_order_relaxed);
            }
        }
        state.EndWrite();
        if (closed_burst) {
            switch_armed = state.switch_armed;
            snapshot = state.CopySnapshot();
            // Return the hot path to idle when the switch is off. With the
            // switch armed the recorder stays live; the burst is delivered
            // either way.
            if (!switch_armed) state.SetActive(false);
        }
    }
    if (!closed_burst) return;
    // The anomaly window closed: hand the copied burst to the sink.
    state.Deliver(FormatGpuBurstSnapshot(snapshot));
}

void GpuBurstFlightRecorder::NoteAnomaly(uint64_t tag) noexcept {
    if (!state_) return;
    State& state = *state_;
    std::lock_guard<std::mutex> lock(state.write_mutex);
    state.BeginWrite();
    for (State::RingFrame& slot : state.ring) slot.frame = GpuFlightFrame{};
    state.frame_count = 0;
    state.cursor = 0;
    state.frame_open = false;
    state.current_pass = 0;
    state.burst_anomaly = tag;
    state.anomaly_window = true;
    state.burst_remaining = static_cast<uint32_t>(kGpuFlightBurstFrames);
    state.EndWrite();
    state.SetActive(true);
}

bool GpuBurstFlightRecorder::active() const noexcept {
    return state_ && state_->active.load(std::memory_order_relaxed);
}

uint64_t GpuBurstFlightRecorder::burst_count() const noexcept {
    return state_ ? state_->bursts.load(std::memory_order_relaxed) : 0;
}

GpuBurstSnapshot GpuBurstFlightRecorder::Snapshot() const noexcept {
    if (!state_) return GpuBurstSnapshot{};
    return state_->CopySnapshot();
}

GpuBurstFlightRecorder* GpuBurstFlightRecorder::FromEnvironment() {
    std::atomic<GpuBurstFlightRecorder*>& slot = GpuProcessRecorderSlot();
    GpuBurstFlightRecorder* existing = slot.load(std::memory_order_acquire);
    if (existing != nullptr) return existing;
    (void)GpuFlightRecorderArmedFlag();
    if (!GpuFlightRecorderArmed()) return nullptr;
    return EnsureProcess();
}

GpuBurstFlightRecorder* GpuBurstFlightRecorder::EnsureProcess() {
    std::atomic<GpuBurstFlightRecorder*>& slot = GpuProcessRecorderSlot();
    GpuBurstFlightRecorder* existing = slot.load(std::memory_order_acquire);
    if (existing != nullptr) return existing;
    (void)GpuFlightRecorderArmedFlag();
    std::lock_guard<std::mutex> lock(GpuProcessRecorderMutex());
    existing = slot.load(std::memory_order_acquire);
    if (existing != nullptr) return existing;
    auto* recorder = new GpuBurstFlightRecorder();
    recorder->state_->external_active = &GpuFlightRecorderArmedFlag();
    recorder->SetSwitchArmed(GpuFlightRecorderArmed());
    slot.store(recorder, std::memory_order_release);
    return recorder;
}

void GpuBurstRecordCommand(uint32_t code, uint64_t resource, uint64_t arg0,
                           uint64_t arg1) noexcept {
    if (GpuBurstFlightRecorder* recorder =
            GpuProcessRecorderSlot().load(std::memory_order_acquire)) {
        recorder->NoteCommand(code, resource, arg0, arg1);
    }
}

void GpuBurstRecordBarrier(uint32_t flags, uint64_t resource, uint64_t arg0,
                           uint64_t arg1) noexcept {
    if (GpuBurstFlightRecorder* recorder =
            GpuProcessRecorderSlot().load(std::memory_order_acquire)) {
        recorder->NoteBarrier(flags, resource, arg0, arg1);
    }
}

void GpuBurstRecordPass(uint32_t code, uint64_t pass_id) noexcept {
    if (GpuBurstFlightRecorder* recorder =
            GpuProcessRecorderSlot().load(std::memory_order_acquire)) {
        recorder->NotePass(code, pass_id);
    }
}

void GpuBurstRecordFrameBoundary() noexcept {
    if (GpuBurstFlightRecorder* recorder =
            GpuProcessRecorderSlot().load(std::memory_order_acquire)) {
        recorder->FinishFrame();
    }
}

void GpuBurstNoteAnomaly(uint64_t tag) noexcept {
    if (GpuBurstFlightRecorder* recorder = GpuBurstFlightRecorder::EnsureProcess()) {
        recorder->NoteAnomaly(tag);
    }
}

// ---------------------------------------------------------------------------
// Issue #1078: opt-in compute NaN/Inf and render-target flicker watchdog
// ---------------------------------------------------------------------------
namespace {

constexpr uint64_t kGpuWatchdogComputeTargetBit = 1ull << 63;

uint64_t GpuWatchdogTargetKey(bool compute, uint64_t id) noexcept {
    return compute ? (id | kGpuWatchdogComputeTargetBit) : (id & ~kGpuWatchdogComputeTargetBit);
}

}  // namespace

bool GpuWatchdogSwitchOn(const char* value) noexcept {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

bool GpuWatchdogArmed() {
    static const bool armed = [] {
        return GpuWatchdogSwitchOn(std::getenv(kGpuWatchdogSwitchName));
    }();
    return armed;
}

const char* GpuWatchdogFindingName(GpuWatchdogFinding finding) noexcept {
    switch (finding) {
        case GpuWatchdogFinding::kNone: return "none";
        case GpuWatchdogFinding::kNaN: return "nan";
        case GpuWatchdogFinding::kInf: return "inf";
        case GpuWatchdogFinding::kFlicker: return "flicker";
    }
    return "none";
}

struct GpuWatchdog::State {
    struct Target {
        std::vector<float> previous;
    };

    mutable std::mutex mutex;
    GpuWatchdogConfig config{};
    bool armed = false;
    uint64_t frame = 0;
    std::unordered_map<uint64_t, Target> targets;
    GpuWatchdogStats stats{};

    GpuWatchdogFinding Observe(bool compute, uint64_t target_id, const float* values,
                               size_t count) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!armed || values == nullptr || count == 0) return GpuWatchdogFinding::kNone;
        ++stats.observations;
        uint64_t nan_count = 0;
        uint64_t inf_count = 0;
        for (size_t i = 0; i < count; ++i) {
            const float value = values[i];
            if (std::isnan(value)) {
                ++nan_count;
            } else if (std::isinf(value)) {
                ++inf_count;
            }
        }
        stats.nan_values += nan_count;
        stats.inf_values += inf_count;
        GpuWatchdogFinding finding = GpuWatchdogFinding::kNone;
        if (nan_count != 0) {
            finding = GpuWatchdogFinding::kNaN;
        } else if (inf_count != 0) {
            finding = GpuWatchdogFinding::kInf;
        }

        const uint64_t key = GpuWatchdogTargetKey(compute, target_id);
        const size_t sample_count = std::min(count, config.max_samples);
        auto existing = targets.find(key);
        if (existing == targets.end() && targets.size() >= config.max_targets) {
            ++stats.dropped_targets;
        } else {
            if (existing == targets.end()) {
                existing = targets.emplace(key, Target{}).first;
                ++stats.watched_targets;
            }
            Target& target = existing->second;
            if (finding == GpuWatchdogFinding::kNone && !target.previous.empty()) {
                const size_t compare_count = std::min(sample_count, target.previous.size());
                if (compare_count != 0) {
                    size_t changed = 0;
                    for (size_t i = 0; i < compare_count; ++i) {
                        const float delta = std::fabs(values[i] - target.previous[i]);
                        if (!(delta <= config.flicker_delta)) ++changed;
                    }
                    if (changed != 0 &&
                        changed * 1000ull >=
                            compare_count * static_cast<uint64_t>(config.flicker_permille)) {
                        finding = GpuWatchdogFinding::kFlicker;
                    }
                }
            }
            target.previous.assign(values, values + sample_count);
        }

        if (finding != GpuWatchdogFinding::kNone) {
            switch (finding) {
                case GpuWatchdogFinding::kNaN: ++stats.nan_findings; break;
                case GpuWatchdogFinding::kInf: ++stats.inf_findings; break;
                case GpuWatchdogFinding::kFlicker: ++stats.flicker_findings; break;
                case GpuWatchdogFinding::kNone: break;
            }
            stats.last_finding = finding;
            stats.last_target = target_id;
            stats.last_frame = frame;
        }
        return finding;
    }
};

GpuWatchdog::GpuWatchdog() : GpuWatchdog(GpuWatchdogConfig{}, GpuWatchdogArmed()) {}

GpuWatchdog::GpuWatchdog(GpuWatchdogConfig config, bool armed) : state_(std::make_unique<State>()) {
    if (config.max_samples == 0) config.max_samples = kGpuWatchdogDefaultSamples;
    if (config.max_targets == 0) config.max_targets = kGpuWatchdogDefaultTargets;
    if (config.flicker_permille > 1000) config.flicker_permille = 1000;
    if (!(config.flicker_delta >= 0.0f)) config.flicker_delta = kGpuWatchdogDefaultFlickerDelta;
    state_->config = config;
    state_->armed = armed;
}

GpuWatchdog::~GpuWatchdog() = default;

void GpuWatchdog::SetArmed(bool armed) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->armed = armed;
    if (!armed) state_->targets.clear();
}

bool GpuWatchdog::armed() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->armed;
}

void GpuWatchdog::BeginFrame(uint64_t frame) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->frame = frame;
}

GpuWatchdogFinding GpuWatchdog::ObserveComputeOutput(uint64_t pass_id, const float* values,
                                                    size_t count) {
    return state_->Observe(true, pass_id, values, count);
}

GpuWatchdogFinding GpuWatchdog::ObserveRenderTarget(uint64_t target_id, const float* pixels,
                                                   size_t count) {
    return state_->Observe(false, target_id, pixels, count);
}

void GpuWatchdog::Reset() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->targets.clear();
    state_->frame = 0;
    state_->stats = GpuWatchdogStats{};
}

GpuWatchdogStats GpuWatchdog::Stats() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->stats;
}

GpuWatchdog& GpuWatchdog::Process() {
    static GpuWatchdog process;
    return process;
}

}  // namespace blackwall::gpu::capture
