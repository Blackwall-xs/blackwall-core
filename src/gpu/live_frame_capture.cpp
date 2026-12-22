// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/live_frame_capture.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>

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

}  // namespace blackwall::gpu::capture
