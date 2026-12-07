// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The COM-boundary recorder and the offline replayer, checked without a device.
//
// Every acceptance point of the frame capture and replay tool is a property of
// a capture file and of a replay, so nothing here needs a GPU, a title or a
// driver:
//
//   * a synthetic frame recorded at the boundary writes, reads back and writes
//     again byte for byte;
//   * the reader refuses a file it cannot trust instead of replaying half of
//     one;
//   * replaying the same capture twice gives the same framebuffer hash, and the
//     frame it draws is not the clear colour;
//   * a swapped shader changes the frame, and a swap to a variant in the same
//     class is reported as identical instead of inventing a difference;
//   * one texel's history names the draws that reached it and what they wrote;
//   * a device without a feature is told which call it cannot take.

#include "sx_check.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/frame_replay.h"
#include "blackwall/gpu/vulkan_bridge.h"

namespace {

using blackwall::gpu::bridge::Features;
using blackwall::gpu::capture::Barrier;
using blackwall::gpu::capture::BarrierAccess;
using blackwall::gpu::capture::BarrierSync;
using blackwall::gpu::capture::CallKind;
using blackwall::gpu::capture::Frame;
using blackwall::gpu::capture::IndirectKind;
using blackwall::gpu::capture::PipelineSnapshot;
using blackwall::gpu::capture::Recorder;
using blackwall::gpu::capture::ResourceKind;
using blackwall::gpu::capture::ResourceState;
using blackwall::gpu::replay::FrameResult;
using blackwall::gpu::replay::PixelEvent;
using blackwall::gpu::replay::ShaderStage;
using blackwall::gpu::replay::ShaderSwapDiff;

// The features the reference frame needs: everything the bridge can emit.
Features FullFeatures() {
    Features features;
    features.mesh_shader = true;
    return features;
}

std::uint32_t CountCalls(const Frame& frame, CallKind kind) {
    std::uint32_t count = 0;
    for (const auto& call : frame.calls) {
        if (call.kind == kind) ++count;
    }
    return count;
}

// --- 1. The recorded frame ---------------------------------------------------

void TestSyntheticFrameShape() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    SX_REQUIRE(!frame.name.empty());
    SX_REQUIRE(frame.width == 16 && frame.height == 16);
    SX_REQUIRE(frame.pipelines.size() == 3);
    SX_REQUIRE(frame.resources.size() == 7);
    SX_REQUIRE(frame.calls.size() >= 15);

    // The stream the reference frame records, kind by kind.
    SX_REQUIRE(CountCalls(frame, CallKind::kSetMarker) == 5);
    SX_REQUIRE(CountCalls(frame, CallKind::kSetPipelineState) == 3);
    SX_REQUIRE(CountCalls(frame, CallKind::kSetGraphicsRootDescriptorTable) == 2);
    SX_REQUIRE(CountCalls(frame, CallKind::kSetGraphicsRoot32BitConstants) == 2);
    SX_REQUIRE(CountCalls(frame, CallKind::kResourceBarrier) == 4);
    SX_REQUIRE(CountCalls(frame, CallKind::kExecuteIndirect) == 2);
    SX_REQUIRE(CountCalls(frame, CallKind::kCopyBufferRegion) == 1);
    SX_REQUIRE(CountCalls(frame, CallKind::kDispatchMesh) == 1);

    // The call sequence numbers are the recorder's, in order and from zero.
    for (std::size_t index = 0; index < frame.calls.size(); ++index) {
        SX_REQUIRE(frame.calls[index].sequence == index);
    }
    // One pipeline is the mesh one, and every pipeline is findable by id.
    bool saw_mesh = false;
    for (const PipelineSnapshot& pipeline : frame.pipelines) {
        SX_REQUIRE(frame.FindPipeline(pipeline.id) == &pipeline);
        if (pipeline.shaders.mesh) saw_mesh = true;
    }
    SX_REQUIRE(saw_mesh);
    // Every resource is findable and carries bytes.
    for (const auto& resource : frame.resources) {
        SX_REQUIRE(frame.FindResource(resource.id) == &resource);
        SX_REQUIRE(!resource.bytes.empty());
        SX_REQUIRE(!resource.name.empty());
    }
    SX_REQUIRE(frame.FindResource(999) == nullptr);
    SX_REQUIRE(frame.FindPipeline(999) == nullptr);
}

// --- 2. The capture file -----------------------------------------------------

void TestCaptureRoundTrip() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    const std::string first = blackwall::gpu::capture::WriteCapture(frame);
    SX_REQUIRE(!first.empty());
    // A capture is text, and it names its own format on the first line.
    SX_REQUIRE(first.rfind("blackwall-capture 1\n", 0) == 0);

    Frame read;
    std::string error;
    SX_REQUIRE(blackwall::gpu::capture::ReadCapture(first, &read, &error));
    SX_REQUIRE(error.empty());
    SX_REQUIRE(read.calls.size() == frame.calls.size());
    SX_REQUIRE(read.resources.size() == frame.resources.size());
    SX_REQUIRE(read.pipelines.size() == frame.pipelines.size());
    SX_REQUIRE(read.width == frame.width && read.height == frame.height);
    SX_REQUIRE(read.name == frame.name);
    for (std::size_t index = 0; index < frame.resources.size(); ++index) {
        SX_REQUIRE(read.resources[index].bytes == frame.resources[index].bytes);
    }
    // Writing the file back is byte for byte the same: a capture has no clock.
    const std::string second = blackwall::gpu::capture::WriteCapture(read);
    SX_REQUIRE(first == second);
}

void TestMarkerWithSpacesSurvivesTheFile() {
    Recorder recorder;
    recorder.BeginFrame("markers", 4, 4);
    recorder.SetMarker("a marker with spaces \"and quotes\"");
    const Frame& frame = recorder.Finish();

    const std::string text = blackwall::gpu::capture::WriteCapture(frame);
    // One record stays one line whatever the marker holds.
    for (const char character : text) {
        SX_REQUIRE(character != '\r');
    }
    Frame read;
    std::string error;
    SX_REQUIRE(blackwall::gpu::capture::ReadCapture(text, &read, &error));
    SX_REQUIRE(read.calls.size() == 1);
    SX_REQUIRE(read.calls[0].marker == "a marker with spaces \"and quotes\"");
}

void TestReaderRefusesWhatItCannotTrust() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    const std::string text = blackwall::gpu::capture::WriteCapture(frame);
    Frame read;
    std::string error;

    // A capture from a different version of the format.
    std::string wrong_version = text;
    const std::size_t version_at = wrong_version.find("blackwall-capture 1");
    SX_REQUIRE(version_at != std::string::npos);
    wrong_version.replace(version_at, 19, "blackwall-capture 9");
    SX_REQUIRE(!blackwall::gpu::capture::ReadCapture(wrong_version, &read, &error));
    SX_REQUIRE(error.find("version") != std::string::npos);

    // A line the format does not know.
    SX_REQUIRE(!blackwall::gpu::capture::ReadCapture(text + "surprise line\n", &read, &error));
    SX_REQUIRE(error.find("unknown line") != std::string::npos);

    // A resource whose data was cut off: refused, never replayed as zeros.
    const std::size_t data_at = text.find("resource-data");
    SX_REQUIRE(data_at != std::string::npos);
    const std::size_t data_end = text.find('\n', data_at);
    std::string truncated = text;
    truncated.erase(data_at, data_end - data_at + 1);
    SX_REQUIRE(!blackwall::gpu::capture::ReadCapture(truncated, &read, &error));
    SX_REQUIRE(error.find("bytes") != std::string::npos);

    // A second frame line.
    const std::size_t frame_at = text.find("frame name=");
    SX_REQUIRE(frame_at != std::string::npos);
    const std::size_t frame_end = text.find('\n', frame_at);
    std::string two_frames = text;
    two_frames.insert(frame_end + 1, text.substr(frame_at, frame_end - frame_at + 1));
    SX_REQUIRE(!blackwall::gpu::capture::ReadCapture(two_frames, &read, &error));
    SX_REQUIRE(error.find("frame") != std::string::npos);

    // A call out of order: the sequence numbers are the reader's own check that
    // nothing was reordered or lost.
    std::string reordered = text;
    const std::size_t first_call = reordered.find("call seq=0 ");
    SX_REQUIRE(first_call != std::string::npos);
    reordered[first_call + 9] = '5';
    SX_REQUIRE(!blackwall::gpu::capture::ReadCapture(reordered, &read, &error));
    SX_REQUIRE(error.find("out of order") != std::string::npos);

    // And an empty file has no frame at all.
    SX_REQUIRE(!blackwall::gpu::capture::ReadCapture("", &read, &error));
}

// --- 3. The replay -----------------------------------------------------------

void TestReplayIsDeterministic() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    const FrameResult first = blackwall::gpu::replay::Replay(frame, FullFeatures());
    const FrameResult second = blackwall::gpu::replay::Replay(frame, FullFeatures());
    SX_REQUIRE(first.complete);
    SX_REQUIRE(first.unsupported.empty());
    SX_REQUIRE(first.framebuffer_hash == second.framebuffer_hash);
    SX_REQUIRE(first.storage_hash == second.storage_hash);
    SX_REQUIRE(first.framebuffer == second.framebuffer);
    SX_REQUIRE(first.framebuffer.size() == 16u * 16u);
    SX_REQUIRE(first.draws == 2);
    SX_REQUIRE(first.dispatches == 1);
    // A replay also keeps the per-command entries the tool prints.
    SX_REQUIRE(!first.timings.empty());
    std::uint32_t written = 0;
    for (const auto& timing : first.timings) written += timing.pixels_written;
    SX_REQUIRE(written > 0);

    // A second capture of the same frame replays to the same hash: the file is
    // the fixed point, not the in-memory frame.
    const std::string text = blackwall::gpu::capture::WriteCapture(frame);
    Frame read;
    std::string error;
    SX_REQUIRE(blackwall::gpu::capture::ReadCapture(text, &read, &error));
    const FrameResult replayed = blackwall::gpu::replay::Replay(read, FullFeatures());
    SX_REQUIRE(replayed.framebuffer_hash == first.framebuffer_hash);
}

void TestReplayDrawsIntoTheTarget() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    const FrameResult replayed = blackwall::gpu::replay::Replay(frame, FullFeatures());
    FrameResult cleared;
    blackwall::gpu::replay::FillWithClear(&cleared, frame);
    // The frame is not its clear colour: something was drawn and shaded.
    SX_REQUIRE(replayed.framebuffer_hash != cleared.framebuffer_hash);
    std::uint32_t differing = 0;
    for (std::size_t texel = 0; texel < replayed.framebuffer.size(); ++texel) {
        if (replayed.framebuffer[texel] != cleared.framebuffer[texel]) ++differing;
    }
    SX_REQUIRE(differing > 0);

    // Without the mesh dispatch the graphics draw covers only its own half, so
    // part of the target is still the clear colour: the coverage the replay
    // reports is the draws' own, not a whole-frame overwrite.
    Frame without_mesh = frame;
    for (std::size_t index = 0; index < without_mesh.calls.size();) {
        if (without_mesh.calls[index].kind == CallKind::kDispatchMesh) {
            without_mesh.calls.erase(without_mesh.calls.begin() +
                                     static_cast<std::ptrdiff_t>(index));
            continue;
        }
        ++index;
    }
    const FrameResult graphics_only =
        blackwall::gpu::replay::Replay(without_mesh, FullFeatures());
    SX_REQUIRE(graphics_only.complete);
    std::uint32_t covered = 0;
    for (std::size_t texel = 0; texel < graphics_only.framebuffer.size(); ++texel) {
        if (graphics_only.framebuffer[texel] != cleared.framebuffer[texel]) ++covered;
    }
    SX_REQUIRE(covered > 0);
    SX_REQUIRE(covered < cleared.framebuffer.size());
}

void TestComputeAndCopyChangeTheBuffers() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    const FrameResult whole = blackwall::gpu::replay::Replay(frame, FullFeatures());

    // Without the indirect dispatch the buffers keep their captured bytes.
    Frame no_dispatch = frame;
    for (std::size_t index = 0; index < no_dispatch.calls.size();) {
        if (no_dispatch.calls[index].kind == CallKind::kExecuteIndirect &&
            no_dispatch.calls[index].indirect_kind == IndirectKind::kDispatch) {
            no_dispatch.calls.erase(no_dispatch.calls.begin() + static_cast<std::ptrdiff_t>(index));
            continue;
        }
        ++index;
    }
    const FrameResult dispatched = blackwall::gpu::replay::Replay(no_dispatch, FullFeatures());
    SX_REQUIRE(dispatched.storage_hash != whole.storage_hash);

    // Without the copy the readback buffer stays zeroed.
    Frame no_copy = frame;
    for (std::size_t index = 0; index < no_copy.calls.size();) {
        if (no_copy.calls[index].kind == CallKind::kCopyBufferRegion) {
            no_copy.calls.erase(no_copy.calls.begin() + static_cast<std::ptrdiff_t>(index));
            continue;
        }
        ++index;
    }
    const FrameResult copied = blackwall::gpu::replay::Replay(no_copy, FullFeatures());
    SX_REQUIRE(copied.storage_hash != whole.storage_hash);
}

void TestShaderSwapDiff() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    // A swap replaces the stage on every pipeline that has one, so the frame
    // used here is the graphics one alone: with the mesh dispatch out, the
    // colour stage has a single variant and the two cases are unambiguous.
    Frame graphics_only = frame;
    for (std::size_t index = 0; index < graphics_only.calls.size();) {
        if (graphics_only.calls[index].kind == CallKind::kDispatchMesh) {
            graphics_only.calls.erase(graphics_only.calls.begin() +
                                      static_cast<std::ptrdiff_t>(index));
            continue;
        }
        ++index;
    }

    // The pixel variant is the digest modulo the model's class count, so 0x11
    // lands in a different class than the recorded digest (0x55) and 0x10 in
    // the same one. The two cases are what a hot swap has to distinguish.
    const ShaderSwapDiff different = blackwall::gpu::replay::CompareShaderSwap(
        graphics_only, ShaderStage::kPixel, 0x11u, FullFeatures());
    SX_REQUIRE(!different.identical);
    SX_REQUIRE(different.differing_pixels > 0);
    SX_REQUIRE(different.reference_hash != different.swapped_hash);
    SX_REQUIRE(different.first_differing_texel < frame.width * frame.height);

    const ShaderSwapDiff same = blackwall::gpu::replay::CompareShaderSwap(
        graphics_only, ShaderStage::kPixel, 0x10u, FullFeatures());
    SX_REQUIRE(same.identical);
    SX_REQUIRE(same.differing_pixels == 0);
    SX_REQUIRE(same.reference_hash == same.swapped_hash);

    // The recorded vertex digest is in the model's first class, so swapping it
    // for another digest of that class leaves the frame alone.
    const ShaderSwapDiff vertex =
        blackwall::gpu::replay::CompareShaderSwap(frame, ShaderStage::kVertex, 0x12u, FullFeatures());
    SX_REQUIRE(vertex.reference_hash == vertex.swapped_hash);

    // A compute swap changes the kernel's multiplier, which shows in the buffer
    // hash rather than in the colour target.
    const FrameResult reference = blackwall::gpu::replay::Replay(frame, FullFeatures());
    Frame swapped = frame;
    for (PipelineSnapshot& pipeline : swapped.pipelines) {
        // 0x10 is in a different class than the recorded compute digest, so
        // the reference kernel multiplies by a different factor.
        if (pipeline.shaders.compute_digest != 0) pipeline.shaders.compute_digest = 0x10u;
    }
    const FrameResult after = blackwall::gpu::replay::Replay(swapped, FullFeatures());
    SX_REQUIRE(after.storage_hash != reference.storage_hash);
}

void TestPixelHistory() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();
    // The recorded triangle covers the left half of the target (the reference
    // vertex stage leaves the clip positions alone), and the mesh dispatch
    // covers everything at a depth the graphics draw already wrote over.
    const std::vector<PixelEvent> inside =
        blackwall::gpu::replay::PixelHistory(frame, 2, 8, FullFeatures());
    SX_REQUIRE(inside.size() == 2);
    SX_REQUIRE(inside[0].covered);
    SX_REQUIRE(inside[0].depth_passed);
    // The label is the marker the draw was recorded under, which is how a
    // timing entry names its window.
    SX_REQUIRE(inside[0].label == "graphics-begin");
    SX_REQUIRE(inside[0].color_before != inside[0].color_after);
    // The mesh dispatch reaches the texel and is rejected by the depth the
    // graphics draw left, so it writes nothing there.
    SX_REQUIRE(inside[1].covered);
    SX_REQUIRE(!inside[1].depth_passed);
    SX_REQUIRE(inside[1].color_before == inside[1].color_after);

    // The right half is only reached by the mesh dispatch.
    const std::vector<PixelEvent> outside =
        blackwall::gpu::replay::PixelHistory(frame, 12, 8, FullFeatures());
    SX_REQUIRE(outside.size() == 1);
    SX_REQUIRE(outside[0].covered && outside[0].depth_passed);

    // A texel outside the target has no history at all.
    SX_REQUIRE(blackwall::gpu::replay::PixelHistory(frame, 64, 64, FullFeatures()).empty());
}

void TestUnsupportedFeatureIsReported() {
    const Frame frame = blackwall::gpu::capture::SyntheticTitleFrame();

    Features no_mesh = FullFeatures();
    no_mesh.mesh_shader = false;
    const blackwall::gpu::bridge::Translation no_mesh_translation =
        blackwall::gpu::bridge::TranslateFrame(frame, no_mesh);
    SX_REQUIRE(!no_mesh_translation.complete);
    SX_REQUIRE(no_mesh_translation.unsupported.size() == 1);
    SX_REQUIRE(no_mesh_translation.unsupported[0].find("VK_EXT_mesh_shader") != std::string::npos);
    const FrameResult no_mesh_replay = blackwall::gpu::replay::Replay(frame, no_mesh);
    SX_REQUIRE(!no_mesh_replay.complete);
    SX_REQUIRE(!no_mesh_replay.unsupported.empty());

    Features no_indirect = FullFeatures();
    no_indirect.indirect_draw = false;
    const FrameResult no_indirect_replay = blackwall::gpu::replay::Replay(frame, no_indirect);
    SX_REQUIRE(!no_indirect_replay.complete);
    // Both indirect calls are named, not just the first.
    SX_REQUIRE(no_indirect_replay.unsupported.size() == 2);

    Features no_bindless = FullFeatures();
    no_bindless.bindless_descriptor_indexing = false;
    const FrameResult no_bindless_replay = blackwall::gpu::replay::Replay(frame, no_bindless);
    SX_REQUIRE(!no_bindless_replay.complete);
    SX_REQUIRE(no_bindless_replay.unsupported.size() == 2);
    SX_REQUIRE(no_bindless_replay.unsupported[0].find("descriptor indexing") != std::string::npos);
}

void TestFrameCallNamesRoundTrip() {
    for (const CallKind kind :
         {CallKind::kSetPipelineState, CallKind::kSetGraphicsRootDescriptorTable,
          CallKind::kSetGraphicsRoot32BitConstants, CallKind::kResourceBarrier,
          CallKind::kDrawIndexedInstanced, CallKind::kDispatch, CallKind::kExecuteIndirect,
          CallKind::kDispatchMesh, CallKind::kCopyBufferRegion, CallKind::kSetMarker}) {
        const std::string name(blackwall::gpu::capture::CallKindName(kind));
        CallKind parsed = CallKind::kSetMarker;
        SX_REQUIRE(name != "Unknown");
        SX_REQUIRE(blackwall::gpu::capture::ParseCallKind(name, &parsed));
        SX_REQUIRE(parsed == kind);
    }
    for (const ResourceKind kind :
         {ResourceKind::kBuffer, ResourceKind::kVertexBuffer, ResourceKind::kIndexBuffer,
          ResourceKind::kIndirectArgument, ResourceKind::kStorageBuffer}) {
        const std::string name(blackwall::gpu::capture::ResourceKindName(kind));
        ResourceKind parsed = ResourceKind::kBuffer;
        SX_REQUIRE(name != "Unknown");
        SX_REQUIRE(blackwall::gpu::capture::ParseResourceKind(name, &parsed));
        SX_REQUIRE(parsed == kind);
    }
    CallKind parsed = CallKind::kSetMarker;
    SX_REQUIRE(!blackwall::gpu::capture::ParseCallKind("NotACall", &parsed));
    ResourceKind resource = ResourceKind::kBuffer;
    SX_REQUIRE(!blackwall::gpu::capture::ParseResourceKind("NotAResource", &resource));
}

void TestBarrierRecordSurvivesTheFile() {
    // A barrier's scopes are the console's, and all of them are written as
    // names so a capture reads as the stream the title recorded.
    Recorder recorder;
    recorder.BeginFrame("barriers", 8, 8);
    const std::uint32_t buffer = recorder.AddResource(ResourceKind::kStorageBuffer, "sb", nullptr, 16);
    Barrier barrier;
    barrier.resource = buffer;
    barrier.sync_before = BarrierSync::kPixelShading;
    barrier.sync_after = BarrierSync::kMeshShading;
    barrier.access_before = BarrierAccess::kRenderTarget;
    barrier.access_after = BarrierAccess::kUnorderedAccess;
    barrier.state_before = ResourceState::kPixelShaderResource;
    barrier.state_after = ResourceState::kUnorderedAccess;
    recorder.ResourceBarrier(barrier);
    const Frame& frame = recorder.Finish();

    const std::string text = blackwall::gpu::capture::WriteCapture(frame);
    SX_REQUIRE(text.find("sb=PixelShading") != std::string::npos);
    SX_REQUIRE(text.find("aa=UnorderedAccess") != std::string::npos);

    Frame read;
    std::string error;
    SX_REQUIRE(blackwall::gpu::capture::ReadCapture(text, &read, &error));
    SX_REQUIRE(read.calls.size() == 1);
    SX_REQUIRE(read.calls[0].barrier.sync_after == BarrierSync::kMeshShading);
    SX_REQUIRE(read.calls[0].barrier.access_before == BarrierAccess::kRenderTarget);
    SX_REQUIRE(read.calls[0].barrier.state_after == ResourceState::kUnorderedAccess);
}

}  // namespace

int main() {
    TestSyntheticFrameShape();
    TestCaptureRoundTrip();
    TestMarkerWithSpacesSurvivesTheFile();
    TestReaderRefusesWhatItCannotTrust();
    TestReplayIsDeterministic();
    TestReplayDrawsIntoTheTarget();
    TestComputeAndCopyChangeTheBuffers();
    TestShaderSwapDiff();
    TestPixelHistory();
    TestUnsupportedFeatureIsReported();
    TestFrameCallNamesRoundTrip();
    TestBarrierRecordSurvivesTheFile();
    std::printf("test_frame_capture: all checks passed\n");
    return 0;
}
