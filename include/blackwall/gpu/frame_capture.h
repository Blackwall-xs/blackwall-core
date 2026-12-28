// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The COM-boundary frame recorder.
//
// A title drives the console through `ID3D12GraphicsCommandList`. This module
// holds the same calls as plain records, so one frame's command stream and the
// resources those commands read can be written to a text capture and replayed
// later without the title, without a device and without Windows: the capture is
// what the translation and the replay are checked against.
//
// Two rules keep it reviewable:
//
//  * One record per boundary call. A record carries the values the call was
//    given, in the console's own units, and nothing the shim had to compute.
//  * A capture is text. Every record is one line, every resource snapshot is
//    hex, so a capture can be read, diffed and checked into a test by hand, and
//    no binary game data is needed to keep a regression around.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace blackwall::gpu::capture {

// --- The console's barrier vocabulary ---------------------------------------
//
// The D3D12.X enhanced barrier names its synchronisation and its access before
// and after the barrier instead of a single state. Both are recorded as the
// console names them; the translation to Vulkan is `vulkan_bridge`.

enum class BarrierSync : std::uint32_t {
    kNone = 0,
    kAll = 1,
    kDraw = 2,
    kCompute = 3,
    kCopy = 4,
    kVertexShading = 5,
    kPixelShading = 6,
    kRenderTarget = 7,
    kIndirectArgument = 8,
    kMeshShading = 9,
};

enum class BarrierAccess : std::uint32_t {
    kNone = 0,
    kAll = 1,
    kVertexBuffer = 2,
    kIndexBuffer = 3,
    kConstantBuffer = 4,
    kShaderResource = 5,
    kUnorderedAccess = 6,
    kRenderTarget = 7,
    kDepthStencil = 8,
    kIndirectArgument = 9,
    kCopySource = 10,
    kCopyDest = 11,
};

// The console's resource states, as `ResourceState` of the Vulkan translation
// spells them, so a capture holds the console's number and not Vulkan's.
enum class ResourceState : std::uint32_t {
    kCommon = 0,
    kVertexAndIndexBuffer = 1,
    kUnorderedAccess = 2,
    kDepthWrite = 3,
    kDepthRead = 4,
    kNonPixelShaderResource = 5,
    kPixelShaderResource = 6,
    kStreamOut = 7,
    kIndirectArgument = 8,
    kCopyDest = 9,
    kCopySource = 10,
    kResolveDest = 11,
    kResolveSource = 12,
    kPresent = 13,
    kGenericRead = 14,
};

// The console's descriptor kinds of a root table.
enum class DescriptorKind : std::uint32_t {
    kNone = 0,
    kConstantBuffer = 1,
    kConstantBufferView = 2,
    kShaderResource = 3,
    kUnorderedAccessView = 4,
    kSampler = 5,
    kInputAttachment = 6,
};

// What a resource snapshot is: a buffer that carries data, or a view of one.
enum class ResourceKind : std::uint32_t {
    kBuffer = 0,
    kVertexBuffer = 1,
    kIndexBuffer = 2,
    kIndirectArgument = 3,
    kStorageBuffer = 4,
};

// The console's calls this recorder keeps. The names are the command list's,
// so a capture reads as the stream the title recorded.
enum class CallKind : std::uint32_t {
    kSetPipelineState = 1,
    kSetGraphicsRootDescriptorTable = 2,
    kSetGraphicsRoot32BitConstants = 3,
    kResourceBarrier = 4,
    kDrawIndexedInstanced = 5,
    kDispatch = 6,
    kExecuteIndirect = 7,
    kDispatchMesh = 8,
    kCopyBufferRegion = 9,
    kSetMarker = 10,
};

// The names a capture file spells for each record kind, and the parse back.
std::string_view CallKindName(CallKind kind);
bool ParseCallKind(std::string_view name, CallKind* out);
std::string_view ResourceKindName(ResourceKind kind);
bool ParseResourceKind(std::string_view name, ResourceKind* out);

// The command signature of an `ExecuteIndirect` call.
enum class IndirectKind : std::uint32_t {
    kDrawIndexed = 0,
    kDispatch = 1,
    kDraw = 2,
    kDispatchMesh = 3,
};

// One barrier of a `ResourceBarrier` call.
struct Barrier {
    std::uint32_t resource = 0;
    BarrierSync sync_before = BarrierSync::kNone;
    BarrierSync sync_after = BarrierSync::kNone;
    BarrierAccess access_before = BarrierAccess::kNone;
    BarrierAccess access_after = BarrierAccess::kNone;
    ResourceState state_before = ResourceState::kCommon;
    ResourceState state_after = ResourceState::kCommon;
    // Whether the resource is a texture (the barrier is an image barrier).
    bool image = false;
};

// The shader digests a pipeline state was made with. A digest identifies the
// bytecode a capture ran; it is the FNV-1a of the bytes the title supplied, so
// a capture carries no shader code and still pins the variant it ran.
struct ShaderSet {
    std::uint64_t vertex_digest = 0;
    std::uint64_t pixel_digest = 0;
    std::uint64_t compute_digest = 0;
    bool mesh = false;
};

// One pipeline state a capture's draw or dispatch names.
struct PipelineSnapshot {
    std::uint32_t id = 0;
    ShaderSet shaders;
    // The console's primitive topology value, as the translation names it.
    std::uint32_t topology = 4;
    // The console's blend enable and the constant tint the replay uses when a
    // fragment stage's output cannot be evaluated offline.
    bool blend_enable = false;
    // The vertex stride of the input layout, in bytes.
    std::uint32_t vertex_stride = 0;
    // The bytes of the root constants the state's pipeline layout declares.
    std::uint32_t push_constant_bytes = 0;
};

// The bytes of one resource as the frame's commands left them when the capture
// was taken. A snapshot is what makes an offline replay possible: the commands
// name a resource, and the bytes are here.
struct ResourceSnapshot {
    std::uint32_t id = 0;
    ResourceKind kind = ResourceKind::kBuffer;
    std::string name;
    std::vector<std::uint8_t> bytes;
};

// One recorded boundary call. The record is a plain aggregate: a field a kind
// does not use stays at its default, which is what lets one text line describe
// every kind without a tagged union a capture cannot read back.
struct FrameCall {
    CallKind kind = CallKind::kSetMarker;
    std::uint32_t sequence = 0;

    // kSetPipelineState: the pipeline snapshot the call selected.
    std::uint32_t pipeline = 0;

    // kSetGraphicsRootDescriptorTable: the root parameter, the base descriptor
    // of the table in the console's bindless heap, how many descriptors the
    // table spans, and what kind they are.
    std::uint32_t root_parameter = 0;
    std::uint32_t descriptor_base = 0;
    std::uint32_t descriptor_count = 0;
    DescriptorKind descriptor_kind = DescriptorKind::kNone;

    // kSetGraphicsRoot32BitConstants: where the constants land in the root
    // signature and their bytes.
    std::uint32_t constant_offset = 0;
    std::vector<std::uint32_t> constants;

    // kResourceBarrier.
    Barrier barrier;

    // kDrawIndexedInstanced.
    std::uint32_t index_count = 0;
    std::uint32_t instance_count = 1;
    std::uint32_t first_index = 0;
    std::int32_t base_vertex = 0;
    std::uint32_t first_instance = 0;

    // kDispatch, kDispatchMesh.
    std::uint32_t groups[3] = {0, 0, 0};

    // kExecuteIndirect and kCopyBufferRegion.
    std::uint32_t resource = 0;
    std::uint32_t resource_destination = 0;
    IndirectKind indirect_kind = IndirectKind::kDrawIndexed;
    std::uint64_t offset = 0;
    std::uint64_t destination_offset = 0;
    std::uint64_t size = 0;
    std::uint32_t max_command_count = 0;
    std::uint32_t argument_stride = 0;

    // kSetMarker: what the title named the marker, if anything.
    std::string marker;
};

// One captured frame: the size of its render target, the clear colour, the
// resource and pipeline snapshots its calls name, and the calls in order.
struct Frame {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    float clear_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    std::string name;
    std::vector<PipelineSnapshot> pipelines;
    std::vector<ResourceSnapshot> resources;
    std::vector<FrameCall> calls;

    const ResourceSnapshot* FindResource(std::uint32_t id) const;
    const PipelineSnapshot* FindPipeline(std::uint32_t id) const;
};

// The recorder the shim and the tests call in place of the command list.
//
// Every method appends one record; nothing here needs a device, and nothing
// here forwards to one. A recording shim calls the host's command list itself.
class Recorder {
public:
    void BeginFrame(std::string_view name, std::uint32_t width, std::uint32_t height);
    void SetClearColor(float red, float green, float blue, float alpha);

    std::uint32_t AddResource(ResourceKind kind, std::string_view name, const void* data,
                              std::size_t size);
    std::uint32_t AddPipeline(const PipelineSnapshot& pipeline);

    void SetPipelineState(std::uint32_t pipeline);
    void SetGraphicsRootDescriptorTable(std::uint32_t root_parameter,
                                        std::uint32_t descriptor_base,
                                        std::uint32_t descriptor_count, DescriptorKind kind);
    void SetGraphicsRoot32BitConstants(std::uint32_t root_parameter,
                                       std::uint32_t constant_offset,
                                       const std::uint32_t* values, std::uint32_t value_count);
    void ResourceBarrier(const Barrier& barrier);
    void DrawIndexedInstanced(std::uint32_t index_count, std::uint32_t instance_count,
                              std::uint32_t first_index, std::int32_t base_vertex,
                              std::uint32_t first_instance);
    void Dispatch(std::uint32_t groups_x, std::uint32_t groups_y, std::uint32_t groups_z);
    void ExecuteIndirect(IndirectKind kind, std::uint32_t argument_buffer, std::uint64_t offset,
                         std::uint32_t max_command_count, std::uint32_t argument_stride);
    void DispatchMesh(std::uint32_t groups_x, std::uint32_t groups_y, std::uint32_t groups_z);
    void CopyBufferRegion(std::uint32_t source, std::uint64_t source_offset,
                          std::uint32_t destination, std::uint64_t destination_offset,
                          std::uint64_t size);
    void SetMarker(std::string_view marker);

    // The frame as recorded. The call sequence numbers are assigned here, so a
    // capture written twice from the same stream is byte-identical.
    const Frame& Finish();

    const Frame& frame() const noexcept { return frame_; }

private:
    FrameCall& Append(CallKind kind);

    Frame frame_;
};

// --- The capture file -------------------------------------------------------
//
// The format is line oriented: a header, then one line per pipeline, resource
// and call. The reader refuses a file whose header or line it does not know,
// so a capture written by a different build is an error instead of a silently
// empty frame.

std::string WriteCapture(const Frame& frame);
bool ReadCapture(std::string_view text, Frame* out, std::string* error);

// --- The synthetic frame ----------------------------------------------------
//
// A frame shaped like a title's: a bindless table, an enhanced barrier, an
// indirect dispatch, a mesh-shaded draw and an indexed graphics draw into the
// frame's target. It carries no game data; it exists so the recorder, the
// translation, the replay and the tool are exercised by the same stream.
Frame SyntheticTitleFrame();

// --- XDisplay screenshot formatter (issue #1227) ----------------------------
//
// The Capture table hands a readback of the last presented back buffer here.
// The formatter turns the linear readback into one size-capped BMP image and
// names the bounded failure instead of writing a partial file: an image over
// the cap is refused before any pixel is copied, and a pixel format the
// formatter does not support is refused with its own name. The cap is over the
// whole image file (header and padded rows), so the memory the capture path
// holds is bounded by the same number.

inline constexpr std::size_t kScreenshotMaxImageBytes = 16u << 20;  // 16 MiB
inline constexpr std::size_t kScreenshotBmpHeaderBytes = 54;
inline constexpr std::size_t kScreenshotRecordMaxBytes = 2048;

enum class ScreenshotPixelFormat : std::uint32_t {
    kRgba8 = 0,
    kBgra8 = 1,
    kUnsupported = 2,
};

// The named outcomes of a screenshot capture attempt. `kOk` is success; every
// other value is a fail-closed refusal with a documented name.
enum class ScreenshotStatus : std::uint32_t {
    kOk = 0,
    kNoSwapchain = 1,
    kUnsupportedFormat = 2,
    kOversize = 3,
    kInvalidReadback = 4,
    kNoRunDirectory = 5,
    kReadbackFailed = 6,
    kWriteFailed = 7,
    kBridgeUnavailable = 8,
};

const char* ScreenshotStatusName(ScreenshotStatus status) noexcept;
std::string_view ScreenshotPixelFormatName(ScreenshotPixelFormat format) noexcept;

struct ScreenshotFormatRequest {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // Row pitch of the readback in bytes, as the copy footprint reported it.
    std::uint32_t row_pitch = 0;
    ScreenshotPixelFormat format = ScreenshotPixelFormat::kUnsupported;
    std::size_t max_image_bytes = kScreenshotMaxImageBytes;
};

// Converts the readback into a bottom-up 24-bit BMP image. On success fills
// `out_image` with the complete file and answers kOk. Any refusal leaves
// `out_image` empty and writes nothing.
ScreenshotStatus FormatScreenshotBmp(const std::uint8_t* readback, std::size_t readback_bytes,
                                     const ScreenshotFormatRequest& request,
                                     std::vector<std::uint8_t>* out_image);

// The small text record written beside the image. It carries only the generic
// capture facts: the image file name, its dimensions, pixel format and size and
// the presented frame number. No path and no title name is recorded.
struct ScreenshotRecord {
    std::string image_name;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::string pixel_format;
    std::size_t image_bytes = 0;
    std::uint64_t frame = 0;
};
std::string FormatScreenshotRecord(const ScreenshotRecord& record);

}  // namespace blackwall::gpu::capture
