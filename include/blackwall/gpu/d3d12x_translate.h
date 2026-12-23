// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The console's D3D12.X surface translated onto PC D3D12.
//
// The two APIs share their object model and their documentation, and differ in
// four places: creation, presentation, descriptors and memory. This layer
// holds the translation for the first three; memory belongs to the XMem
// mapping (N4).
//
// Two rules shape every type below.
//
//  * Roles, never positions. A console method is named by what it does
//    (`CreateCommandQueue`, `PresentX`), and the position it occupies in a
//    published table is derived at run time from the public declaration order
//    of the shared interfaces plus the anchor calls whose signatures cannot be
//    mistaken for another method's (the method of E2 section 3, steps M1 and
//    M5). No slot number, byte offset or structure size taken from a title
//    binary appears in this file or in its implementation.
//  * Nothing here needs a device. Every function is a decision over plain
//    values, so the whole layer is testable without a GPU and the shim keeps
//    the D3D12 calls. That split is what lets the translation be reviewed and
//    the shim stay thin.

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackwall::gpu::d3d12x {

// ---------------------------------------------------------------------------
// 1. Role maps
// ---------------------------------------------------------------------------
//
// The baseline order of each list is the declaration order of the public
// Direct3D 12 interfaces: `IUnknown`, then `ID3D12Object`, then each numbered
// interface appending its members, which is the order COM fixes for a vtable.
// The console's own methods are appended as an extension layer at the end,
// named but not positioned, exactly as the E2 finding describes them.

enum class DeviceRole : std::uint8_t {
    // IUnknown
    QueryInterface,
    AddRef,
    Release,
    // ID3D12Object
    GetPrivateData,
    SetPrivateData,
    SetPrivateDataInterface,
    SetName,
    // ID3D12Device: identity and capability
    GetNodeCount,
    GetAdapterLuid,
    CheckFeatureSupport,
    GetDeviceRemovedReason,
    GetDescriptorHandleIncrementSize,
    GetResourceAllocationInfo,
    GetCopyableFootprints,
    GetCustomHeapProperties,
    SetStablePowerState,
    // ID3D12Device: execution objects
    CreateCommandQueue,
    CreateCommandAllocator,
    CreateCommandList,
    CreateCommandSignature,
    CreateFence,
    // ID3D12Device: pipeline state
    CreateRootSignature,
    CreateGraphicsPipelineState,
    CreateComputePipelineState,
    // ID3D12Device: memory objects
    CreateHeap,
    CreateCommittedResource,
    CreatePlacedResource,
    CreateReservedResource,
    CreateQueryHeap,
    // ID3D12Device: descriptor heaps and views
    CreateDescriptorHeap,
    CreateConstantBufferView,
    CreateShaderResourceView,
    CreateUnorderedAccessView,
    CreateRenderTargetView,
    CreateDepthStencilView,
    CreateSampler,
    CopyDescriptors,
    CopyDescriptorsSimple,
    // ID3D12Device: residency
    MakeResident,
    Evict,
    // ID3D12Device: sharing
    CreateSharedHandle,
    OpenSharedHandle,
    OpenSharedHandleByName,
    // The numbered interfaces, in the layer order of the E2 finding.
    CreatePipelineLibrary,
    SetEventOnMultipleFenceCompletion,
    SetResidencyPriority,
    CreatePipelineState,
    OpenExistingHeapFromAddress,
    OpenExistingHeapFromFileMapping,
    EnqueueMakeResident,
    CreateCommandList1,
    CreateCommittedResource1,
    CreateHeap1,
    CreateReservedResource1,
    CreateProtectedResourceSession,
    CreateStateObject,
    AddToStateObject,
    GetRaytracingAccelerationStructurePrebuildInfo,
    EnumerateMetaCommands,
    EnumerateMetaCommandParameters,
    CreateMetaCommand,
    CreateLifetimeTracker,
    RemoveDevice,
    CheckDriverMatchingIdentifier,
    SetBackgroundProcessingMode,
    CreateShaderCacheSession,
    ShaderCacheControl,
    CreateCommandQueue1,
    GetResourceAllocationInfo2,
    CreateCommittedResource2,
    CreatePlacedResource1,
    GetCopyableFootprints1,
    CreateSamplerFeedbackUnorderedAccessView,
    // The console extension layer. Its members exist on the console device past
    // the shared prefix; the anchor step places the layer, not any single entry.
    ConsoleSetProcessDebugFlags,
    ConsoleWaitFrameEvent,
    ConsoleSetFrameInterval,
};

enum class QueueRole : std::uint8_t {
    // IUnknown
    QueryInterface,
    AddRef,
    Release,
    // ID3D12Object
    GetPrivateData,
    SetPrivateData,
    SetPrivateDataInterface,
    SetName,
    // ID3D12CommandQueue
    GetDevice,
    UpdateTileMappings,
    CopyTileMappings,
    ExecuteCommandLists,
    SetMarker,
    BeginEvent,
    EndEvent,
    Signal,
    Wait,
    GetTimestampFrequency,
    GetClockCalibration,
    GetDesc,
    // The console extension layer of the queue (E3 sections 3.2 and 6.1).
    ExecuteCommandListsX,
    SignalX,
    PresentX,
};

enum class DescriptorHeapRole : std::uint8_t {
    QueryInterface,
    AddRef,
    Release,
    GetPrivateData,
    SetPrivateData,
    SetPrivateDataInterface,
    SetName,
    GetDevice,
    GetCPUDescriptorHandleForHeapStart,
    GetGPUDescriptorHandleForHeapStart,
};

// The roles the mapping is allowed to anchor on: the call shape has a single
// documented reading, so a confirmed match cannot be confused with a
// neighbouring method (E2 section 3, step M5).
bool IsDeviceAnchor(DeviceRole role);
bool IsQueueAnchor(QueueRole role);

std::string_view DeviceRoleName(DeviceRole role);
std::string_view QueueRoleName(QueueRole role);

const std::vector<DeviceRole>& DeviceRoleBaseline();
const std::vector<QueueRole>& QueueRoleBaseline();
const std::vector<DescriptorHeapRole>& DescriptorHeapRoleBaseline();

// One anchor that the platform probe confirmed: the role, and the position the
// object actually answered it at. A position is measured at run time and is
// never written to a file.
template <typename Role>
struct RoleAnchor {
    Role role{};
    std::uint32_t slot = 0;
};

template <typename Role>
struct RoleSlot {
    Role role{};
    std::uint32_t slot = 0;
};

template <typename Role>
struct RoleMap {
    std::vector<RoleSlot<Role>> resolved;
    std::vector<Role> unresolved;
    // Human-readable statements about the table: an anchor that does not fit,
    // a segment whose length disagrees with the baseline. They name roles and
    // counts and never print a position, so a log or an issue can be pasted
    // without carrying a value measured from a title.
    std::vector<std::string> findings;
    // True while the roles after the last anchor rest on the last confirmed
    // offset rather than on an anchor of their own.
    bool trailing_segment_unconfirmed = false;
    // True when the anchors are all consistent and every role has a position.
    bool complete() const { return findings.empty() && unresolved.empty(); }
    std::optional<std::uint32_t> SlotOf(Role role) const {
        for (const RoleSlot<Role>& entry : resolved) {
            if (entry.role == role) return entry.slot;
        }
        return std::nullopt;
    }
    std::uint32_t MaxSlot() const {
        std::uint32_t top = 0;
        for (const RoleSlot<Role>& entry : resolved) {
            if (entry.slot > top) top = entry.slot;
        }
        return top;
    }
};

// Places every role from the baseline order and the confirmed anchors.
//
// The rules, in order:
//  * an anchor that is not an anchor role, or two anchors on one role, is a
//    finding and is dropped;
//  * roles between two anchors are placed only when the observed distance
//    between those anchors equals the baseline's own distance. A segment that
//    disagrees is a finding and its interior stays unresolved, because a
//    console table that inserts a method inside a shared layer can only be
//    settled by an anchor inside that layer;
//  * roles past the last anchor take the last confirmed offset and are marked
//    unconfirmed.
RoleMap<DeviceRole> ResolveDeviceRoles(const std::vector<RoleAnchor<DeviceRole>>& anchors);
RoleMap<QueueRole> ResolveQueueRoles(const std::vector<RoleAnchor<QueueRole>>& anchors);

// ---------------------------------------------------------------------------
// 2. Device creation
// ---------------------------------------------------------------------------

// The title's creation request, by role: the fields a GDK title fills in before
// it calls the console creation entry point.
struct ConsoleDeviceRequest {
    std::uint32_t version = 0;
    std::uint32_t process_debug_flags = 0;
    std::uint32_t graphics_queue_ring_bytes = 0;
    std::uint32_t graphics_scratch_bytes = 0;
    std::uint32_t compute_scratch_bytes = 0;
    bool prefer_warp = false;
};

// The features the runner asks the host for, in the order it asks for them.
enum class HostFeatureLevel : std::uint8_t { Level12_1, Level12_0, Level11_1, Level11_0 };

std::string_view HostFeatureLevelName(HostFeatureLevel level);

struct PcDevicePlan {
    bool enable_debug_layer = false;
    // Set when the title asked for the software adapter.
    bool prefer_warp_adapter = false;
    // The runner always keeps the software adapter as the last resort: a host
    // without a usable graphics adapter still has to boot.
    bool fall_back_to_warp = true;
    std::vector<HostFeatureLevel> feature_levels;
    // The console sizes the title named. The PC has no queue ring and no
    // scratch memory, so they are carried for the log and never applied.
    std::uint32_t console_ring_bytes = 0;
    std::uint32_t console_graphics_scratch_bytes = 0;
    std::uint32_t console_compute_scratch_bytes = 0;
    // Set when the request asks for something the host cannot express.
    std::vector<std::string> notes;
};

PcDevicePlan TranslateDeviceCreation(const ConsoleDeviceRequest& request);

// ---------------------------------------------------------------------------
// 3. Command queue operations
// ---------------------------------------------------------------------------

enum class QueueKind : std::uint8_t { Direct, Compute, Copy };
std::string_view QueueKindName(QueueKind kind);

// A fence is identified by the title's own object, and its values are the
// title's. The translation never renumbers either: a title compares the values
// it assigned (E3 section 5, rule 2).
struct FenceOp {
    std::uint64_t fence_id = 0;
    std::uint64_t value = 0;
    bool has_flush_word = false;
    std::uint32_t flush_word = 0;
};

struct PcFenceOp {
    bool forward = false;
    std::uint64_t fence_id = 0;
    std::uint64_t value = 0;
    // The console's cache-flush word. The PC runtime does its own visibility
    // work at submission, so the word is carried, logged and not acted on.
    bool flush_word_ignored = false;
    std::string diagnostic;
};

// The fences the runner handed out. A signal or a wait naming a fence outside
// this set is a defect in the shim, not a title behaviour, and dropping it
// would hang the title, so the translation refuses it loudly.
class FenceRegistry {
public:
    void Track(std::uint64_t fence_id);
    bool Tracks(std::uint64_t fence_id) const;
    std::size_t size() const { return tracked_.size(); }

private:
    std::map<std::uint64_t, bool> tracked_;
};

PcFenceOp TranslateSignal(const FenceOp& op, const FenceRegistry& fences);
PcFenceOp TranslateWait(const FenceOp& op, const FenceRegistry& fences);

struct Submission {
    std::size_t list_count = 0;
    bool has_extra_words = false;
    std::uint32_t extra_word_0 = 0;
    std::uint32_t extra_word_1 = 0;
};

struct PcSubmission {
    bool forward = false;
    std::size_t list_count = 0;
    // The console submission variant carries words after the count and the
    // array. They are logged and not acted on until a log shows the title
    // depending on them (E3 section 4.2).
    bool extra_words_logged = false;
    std::string diagnostic;
};

PcSubmission TranslateExecuteCommandLists(const Submission& submission);

// ---------------------------------------------------------------------------
// 4. PresentX
// ---------------------------------------------------------------------------

struct Rect {
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;
    bool empty() const { return right <= left || bottom <= top; }
    std::int32_t width() const { return right - left; }
    std::int32_t height() const { return bottom - top; }
};

// One display plane, by role: the frame token the title was handed, the number
// of resources the plane carries, the resources themselves and, when the title
// sets one, the source rectangle the copy must use. A present with more than one
// plane carries the HUD and UI layers the display controller composes on top of
// the frame, and each of those names where it goes in the back buffer.
struct PresentPlane {
    std::uint64_t token = 0;
    std::uint32_t resource_count = 0;
    const void* first_resource = nullptr;
    bool has_source_rect = false;
    Rect source_rect;
    bool has_destination_rect = false;
    Rect destination_rect;
    std::uint32_t source_width = 0;
    std::uint32_t source_height = 0;
};

struct ConsolePresent {
    std::size_t plane_count = 0;
    const PresentPlane* planes = nullptr;
    bool has_present_parameters = false;
    std::uint32_t immediate_threshold_percent = 0;
};

// What the runner's own swap chain and the presented resource look like right
// now. The caller fills it from the D3D12 descriptions it already holds.
struct PresentTarget {
    bool swap_chain_ready = false;
    bool flip_model = false;
    std::uint32_t back_buffer_width = 0;
    std::uint32_t back_buffer_height = 0;
    std::uint32_t back_buffer_format = 0;
    bool source_in_present_state = false;
    std::uint32_t source_width = 0;
    std::uint32_t source_height = 0;
    std::uint32_t source_format = 0;
};

enum class PresentPlanKind : std::uint8_t {
    // A present with no planes is a release: nothing is queued and that is not
    // an error (E3 section 6.1).
    Release,
    // One resource copy, formats and sizes equal: a single CopyResource.
    Blit,
    // A copy that needs the source rectangle, or that scales.
    BlitRegion,
    // The frame is dropped with a diagnostic: the swap chain or the resource
    // was not ready. The title keeps running.
    Deferred,
};

std::string_view PresentPlanKindName(PresentPlanKind kind);

struct PcPresentPlan {
    PresentPlanKind kind = PresentPlanKind::Deferred;
    std::size_t plane_index = 0;
    const void* source = nullptr;
    std::uint64_t token = 0;
    bool needs_source_transition = false;
    bool use_source_rect = false;
    Rect source_rect;
    std::uint32_t sync_interval = 1;
    std::vector<std::string> diagnostics;
};

PcPresentPlan PlanPresent(const ConsolePresent& present, const PresentTarget& target);

// One plane of a composed present: where it lands in the back buffer, whether the
// composition has to scale it, and whether it is drawn over the frame instead of
// replacing it.
struct PresentPlanePlacement {
    std::size_t plane_index = 0;
    Rect destination;
    bool scale = false;
    bool overlay = false;
    std::uint32_t source_width = 0;
    std::uint32_t source_height = 0;
};

// The most planes one present is composed from. The console's display controller
// takes four layers; a present that asks for more is composed from the first four
// and says so.
inline constexpr std::size_t kMaxPresentPlanes = 4;

// The colour space the chain is presented in: the HDR10 one when the frame is
// HDR, the sRGB one otherwise. The values are the DXGI_COLOR_SPACE_TYPE numbering
// so the caller can pass them straight to SetColorSpace1.
enum class PresentColorSpace : std::uint32_t {
    RgbFullG22NoneP709 = 0,
    RgbFullG2084NoneP2020 = 12,
};

struct PresentCompositionPlan {
    std::size_t plane_count = 0;
    PresentPlanePlacement planes[kMaxPresentPlanes];
    // Set when anything beyond the frame itself is composed.
    bool composed = false;
    // Set when at least one plane is not its destination's own size.
    bool scaled = false;
    // Set when the frame is 10-bit and the presenter asked for HDR10.
    bool hdr10 = false;
    PresentColorSpace color_space = PresentColorSpace::RgbFullG22NoneP709;
    std::vector<std::string> diagnostics;
};

// Plans the composition of a PresentX call: which planes are drawn over the frame,
// where each lands, which of them need scaling, and the colour space the chain is
// set to. `hdr_requested` is the presenter's own request (the console's HDR mode);
// a frame that is not 10-bit wide is never presented as HDR10.
PresentCompositionPlan PlanPresentComposition(const ConsolePresent& present,
                                             const PresentTarget& target,
                                             bool hdr_requested);

// ---------------------------------------------------------------------------
// 5. Descriptors
// ---------------------------------------------------------------------------

// The three strategies of the V3 proof of concept, in its own names.
enum class DescriptorStrategy : std::uint8_t {
    // A PC heap of the same kind and count, mirrored as the title writes.
    RealHeapPlusMirror,
    // The console bytes stay in the runner's memory and a PC descriptor is
    // built at bind time, in one place that can validate it.
    ShadowBindTime,
    // The title's address is also a valid PC address, so its bytes pass through.
    VaIdentity,
};

std::string_view DescriptorStrategyName(DescriptorStrategy strategy);

struct StrategyChoice {
    DescriptorStrategy effective = DescriptorStrategy::ShadowBindTime;
    std::vector<std::string> notes;
};

// Mirrors the V3 recommendation: bind-time translation is the base, because it
// is the single place where every descriptor can be checked; VA identity is
// used only when the address space really is shared, and a heap the title
// rewrites behind the runner's back is left to the mirror strategy.
StrategyChoice SelectDescriptorStrategy(DescriptorStrategy requested,
                                        bool va_identity_available,
                                        bool title_writes_heap_memory);

enum class DescriptorKind : std::uint8_t {
    ConstantBufferView,
    BufferShaderResource,
    TextureShaderResource,
    BufferUnorderedAccess,
    TextureUnorderedAccess,
    Sampler,
    RenderTargetView,
    DepthStencilView,
};

enum class DescriptorHeapClass : std::uint8_t { Views, Samplers, RenderTargets, DepthStencils };

DescriptorHeapClass HeapClassOf(DescriptorKind kind);
std::string_view DescriptorKindName(DescriptorKind kind);

struct HeapPlan {
    DescriptorHeapClass heap_class = DescriptorHeapClass::Views;
    // Only view and sampler heaps may be shader visible.
    bool shader_visible = false;
    // Strategy 1 keeps a PC heap and mirrors the title's writes into it.
    bool needs_mirror = false;
    // Strategy 2 builds descriptors into a scratch shader-visible heap.
    bool needs_scratch_heap = false;
    // A sampler handle cannot be resolved through a view heap's increment.
    bool separate_from_view_heap = false;
    // The host increment is queried from the device per heap type. Nothing in
    // this layer carries a descriptor size.
    bool increment_from_device = true;
};

HeapPlan PlanDescriptorHeap(DescriptorStrategy strategy, DescriptorKind kind, bool shader_visible);

// A region of title memory that holds descriptors, as the runner knows it. The
// increment is the console's, measured for the console build in scope, and is
// supplied by the caller rather than written here.
struct HeapRegion {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    std::uint32_t console_increment = 0;
    DescriptorKind kind = DescriptorKind::BufferShaderResource;
    // True for a heap object the runner created, false for title memory the
    // title filled with descriptors by hand.
    bool heap_object = true;
};

enum class HandleCase : std::uint8_t {
    // Inside a heap object the runner created: the index is arithmetic.
    KnownHeap,
    // Inside title memory that holds a table built by hand.
    HandBuiltTable,
    // Not accounted for: a diagnostic, never a crash (E4 section 4.4).
    Unmapped,
};

std::string_view HandleCaseName(HandleCase which);

struct HandleResolution {
    HandleCase which = HandleCase::Unmapped;
    std::size_t region = 0;
    std::uint64_t index = 0;
    std::string diagnostic;
};

HandleResolution ResolveHandle(std::uint64_t address, const std::vector<HeapRegion>& regions);

// A constant-buffer view, translated under the rules of E4 section 6.4: the
// title's address never reaches the host, the size is clamped to the resource,
// and a misaligned address is refused rather than left to the driver.
struct CbvRequest {
    std::uint64_t title_buffer_location = 0;
    std::uint64_t title_resource_base = 0;
    std::uint64_t pc_resource_gpu_va = 0;
    std::uint64_t pc_resource_size = 0;
    std::uint32_t requested_size = 0;
    std::uint32_t required_alignment = 0;
};

struct CbvTranslation {
    bool ok = false;
    std::uint64_t location = 0;
    std::uint32_t size = 0;
    std::uint64_t offset = 0;
    bool clamped = false;
    std::string diagnostic;
};

CbvTranslation TranslateConstantBufferView(const CbvRequest& request);

// Counts the occurrences of a diagnostic and lets the first one through: a
// per-draw flood hides the first sign of a translation gap.
class LoudOnce {
public:
    bool FirstSeen(const std::string& key);
    std::uint64_t Count(const std::string& key) const;
    std::size_t Distinct() const { return counts_.size(); }

private:
    std::map<std::string, std::uint64_t> counts_;
};

// ---------------------------------------------------------------------------
// 6. Shader translation
// ---------------------------------------------------------------------------

enum class ShaderStage : std::uint8_t { Vertex, Hull, Domain, Geometry, Pixel, Compute, Amplification, Mesh };
std::string_view ShaderStageName(ShaderStage stage);

struct ShaderBlob {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    bool empty() const { return data == nullptr || size == 0; }
};

struct ChunkInfo {
    std::string fourcc;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
};

// Reads the chunk table of a DXBC container, which is what the V1 translator
// emits and what the host accepts (E6 and the V1 task file).
std::vector<ChunkInfo> ParseDxbcChunks(ShaderBlob container);

struct ShaderIntegrationRequest {
    // The V1 output: a DXBC container whose DXIL part holds the program.
    ShaderBlob dxil;
    ShaderStage stage = ShaderStage::Pixel;
    std::string entry_point;
    std::uint32_t dxil_version = 0;
    // The bindings the translator read from the program's reflection.
    std::vector<DescriptorKind> bindings;
};

struct ShaderModule {
    bool ok = false;
    ShaderStage stage = ShaderStage::Pixel;
    std::string entry_point;
    // What a D3D12_SHADER_BYTECODE carries: the container, byte for byte.
    ShaderBlob bytecode;
    std::uint32_t dxil_version = 0;
    std::vector<std::string> diagnostics;
};

ShaderModule IntegrateTranslatedShader(const ShaderIntegrationRequest& request);

// The two heap groups a program's bindings need, in the order the PC API
// requires them: the view heap holds CBV, SRV and UAV together, and samplers
// live apart (E4 section 3.2).
struct BindingLayout {
    std::vector<DescriptorKind> views;
    std::vector<DescriptorKind> samplers;
    bool needs_view_heap = false;
    bool needs_sampler_heap = false;
};

BindingLayout PlanBindings(const std::vector<DescriptorKind>& bindings);

// ---------------------------------------------------------------------------
// 7. Extended console slots, rectangle lists and the bottom of the pipe
// ---------------------------------------------------------------------------
//
// The console's device and command list carry methods the PC API has none for:
// a derived pipeline state, an upload ring the title allocates from, an
// output-merger sample mask that changes between draws, rectangle primitive
// lists, and writes and waits on GPU memory at the bottom of the pipe. Each one
// is a decision here and a D3D12 call in the shim, so every rule below is
// checkable without an adapter.

// A target has at most 32 samples, so a mask is one 32-bit word.
constexpr std::uint32_t kMaxRasterizerSamples = 32;

// `OMSetSampleMaskX` with the mask the console's own default already holds.
constexpr std::uint32_t kFullSampleMask = 0xFFFFFFFFu;

struct SampleMaskRequest {
    // The mask the title set on the list.
    std::uint32_t mask = kFullSampleMask;
    // The sample count of the state the draw runs under.
    std::uint32_t sample_count = 1;
    bool pixel_shader_present = true;
};

// The PC API keeps the output-merger mask in the pipeline state and has no
// per-draw setter, so an override is honoured with a variant of the pipeline
// that carries the mask. The variant is the same state in every other respect.
enum class SampleMaskAction : std::uint8_t {
    // The state's own mask is already exactly this: nothing is bound.
    Keep,
    // A variant of the state carrying `mask` is bound for the draws that follow.
    BindVariant,
    // Nothing can carry the mask and the state keeps its own.
    Drop,
};

std::string_view SampleMaskActionName(SampleMaskAction action);

struct SampleMaskPlan {
    SampleMaskAction action = SampleMaskAction::Keep;
    // The mask the variant carries, with the samples the target does not have
    // dropped from it.
    std::uint32_t mask = kFullSampleMask;
    // The title's mask named a sample this target does not have.
    bool bits_dropped = false;
    std::string diagnostic;
};

SampleMaskPlan PlanSampleMaskOverride(const SampleMaskRequest& request);

// `CreateDerivedPipelineState` and `CreatePipelineStateX`: the console builds a
// state from one already built, with the parts the title names replaced, and
// carries a depth-acceleration hint the PC pipeline state has no field for.
enum class DerivedPipelineAction : std::uint8_t {
    // Nothing but the hint changed: the base object is handed back.
    ReuseBase,
    // The base's description with the overrides applied is built.
    RebuildFromBase,
    // The call cannot be honoured and answers with a diagnostic.
    Refuse,
};

std::string_view DerivedPipelineActionName(DerivedPipelineAction action);

struct DerivedPipelineRequest {
    bool has_base = false;
    // The shim kept the graphics description the base was built from, which is
    // what a rebuild needs.
    bool base_description_kept = false;
    std::uint32_t overridden_states = 0;
    // The console-only hi-Z request. The PC pipeline state expresses no such
    // thing, so it is carried, logged and not acted on.
    bool requests_depth_acceleration = false;
};

struct DerivedPipelinePlan {
    DerivedPipelineAction action = DerivedPipelineAction::Refuse;
    bool depth_acceleration_ignored = false;
    std::string diagnostic;
};

DerivedPipelinePlan PlanDerivedPipelineState(const DerivedPipelineRequest& request);

// `AllocateUploadMemory`: a slice of the console's upload ring. The host side is
// a committed upload heap the runner maps, and the slice is aligned to the
// placement the host requires.
constexpr std::uint64_t kUploadMemoryAlignment = 256;

struct UploadMemoryRequest {
    std::uint64_t bytes = 0;
    // The alignment the title named, 0 when it named none.
    std::uint64_t alignment = 0;
    // What the host slice still holds, when one is open.
    bool has_slice = false;
    std::uint64_t remaining_bytes = 0;
};

struct UploadMemoryPlan {
    bool ok = false;
    // The open slice had room, so no host heap is made.
    bool reuse_slice = false;
    // The alignment the slice is placed at, never below kUploadMemoryAlignment.
    std::uint64_t alignment = 0;
    // The bytes a new host heap has to hold.
    std::uint64_t size = 0;
    std::string diagnostic;
};

UploadMemoryPlan PlanUploadMemory(const UploadMemoryRequest& request);

// The rectangle and quad lists of the console's input assembler. Both name four
// vertices per primitive, which is one closed quad.
enum class ConsolePrimitiveTopology : std::uint8_t { TriangleList, RectangleList, QuadList };

std::string_view ConsolePrimitiveTopologyName(ConsolePrimitiveTopology topology);

// The topology the draw is issued with on the host.
enum class HostTopology : std::uint8_t { TriangleList, TriangleStrip };

struct RectListDraw {
    ConsolePrimitiveTopology topology = ConsolePrimitiveTopology::TriangleList;
    // The vertices the draw names, as the title passed them.
    std::uint64_t vertex_count = 0;
    std::uint64_t instance_count = 1;
    // The pipeline the draw runs under brings a geometry shader of its own.
    bool pipeline_has_geometry_shader = false;
};

// Issue #1077: one quad of a rectangle or quad list expands to two triangles
// over its own four vertices, named by six indices in the order 0,1,2 then
// 2,1,3. That is the triangle pair a four-vertex triangle strip builds, written
// out as explicit triangle-list indices so that no quad is connected to the
// next one.
inline constexpr std::uint32_t kRectListVerticesPerQuad = 4;
inline constexpr std::uint32_t kRectListIndicesPerQuad = 6;

enum class RectListAction : std::uint8_t {
    // The topology is already the host's: the draw is forwarded unchanged.
    Forward,
    // Four vertices per quad assemble the same coverage as a triangle strip, so
    // the draw is issued with that topology and nothing about the vertex stream
    // changes. No shader is added. A single quad is the only draw this serves:
    // a strip of more than four vertices connects one quad to the next.
    SubstituteStrip,
    // Issue #1077: the draw names more than one quad, or runs under a state
    // whose own geometry shader owns the primitive. Each quad is expanded on
    // its own into the two triangles of its four vertices (six indices per quad:
    // 0,1,2 then 2,1,3 over that quad's base vertex), taken as a triangle list
    // so quad i never connects to quad i+1 and a guest geometry shader is
    // handed the quad's two triangles rather than one long strip.
    ExpandQuads,
    // The draw cannot be expressed and is dropped with a diagnostic.
    Refuse,
};

std::string_view RectListActionName(RectListAction action);

struct RectListPlan {
    RectListAction action = RectListAction::Forward;
    HostTopology host_topology = HostTopology::TriangleList;
    // Issue #1077: the quads the draw names (`vertex_count / 4`), the indices
    // its explicit expansion writes (six per quad) and the per-quad draws that
    // expansion is issued as. All zero unless the action is `ExpandQuads`.
    std::uint32_t quad_count = 0;
    std::uint32_t index_count = 0;
    std::uint32_t expansion_draw_count = 0;
    std::string diagnostic;
};

RectListPlan PlanRectListDraw(const RectListDraw& draw);

// Issue #1077: writes the explicit triangle-list expansion of `quad_count`
// quads into `out`, six indices per quad: for quad i the indices
// `base+0, base+1, base+2, base+2, base+1, base+3`, where `base` is
// `first_vertex + 4*i`. The result is sized `quad_count * 6` and replaces any
// previous contents of `out`.
void BuildRectListIndices(std::uint32_t quad_count, std::uint32_t first_vertex,
                          std::vector<std::uint32_t>& out);

// `WriteValueImmediate` and `WaitOnAddress`: a GPU memory write and a wait for
// one, at the bottom of the pipe. The host writes a value with a copy from a
// staging buffer on the queue that submits, and waits with a queue wait on the
// fence that copy armed.
enum class BottomOfPipeOp : std::uint8_t { Write32, Write64, Wait32, Wait64, Timestamp };

std::string_view BottomOfPipeOpName(BottomOfPipeOp op);

struct BottomOfPipeCommand {
    BottomOfPipeOp op = BottomOfPipeOp::Write32;
    // The GPU virtual address the title named.
    std::uint64_t address = 0;
    // The value written, or the value waited for.
    std::uint64_t value = 0;
    // The runner owns the memory the address names.
    bool address_resolves = true;
};

// The values the runner has queued a write for, and the host fence that write is
// ordered behind. A wait is honoured only for a value that was written: a wait
// on a value nobody writes never completes on the console either, and hanging
// the title is worse than reporting it.
// The host fence a queued write is ordered behind, and the value that fence
// reaches once the write has run.
struct BottomOfPipeFence {
    std::uint64_t id = 0;
    std::uint64_t value = 0;
};

class BottomOfPipeFences {
public:
    void Arm(std::uint64_t address, std::uint64_t value, BottomOfPipeFence fence);
    bool Lookup(std::uint64_t address, std::uint64_t value, BottomOfPipeFence* fence) const;
    std::size_t size() const { return armed_.size(); }
    void Clear() { armed_.clear(); }

private:
    // address -> value -> the fence the write is ordered behind.
    std::map<std::uint64_t, std::map<std::uint64_t, BottomOfPipeFence>> armed_;
};

struct BottomOfPipePlan {
    // Applied after the submission's own work, in the order they were recorded.
    std::vector<BottomOfPipeCommand> writes;
    // Ordered before it, in the order they were recorded.
    std::vector<BottomOfPipeCommand> waits;
    std::uint32_t timestamps = 0;
    // A 32-bit write of a value wider than 32 bits keeps its low word.
    std::uint32_t truncated = 0;
    std::uint32_t refused = 0;
    std::vector<std::string> notes;
    bool ok() const { return refused == 0; }
};

BottomOfPipePlan PlanBottomOfPipe(const std::vector<BottomOfPipeCommand>& commands,
                                  const BottomOfPipeFences& fences);

// ---------------------------------------------------------------------------
// F44: bulk descriptor copies through the mirror, and the per-slot metadata a
// bindless table is published with.
//
// A console CopyDescriptors names runs of descriptors, and a run is copied as
// one host call only when both of its ends are host memory: a heap larger than
// the host's view limit is served through `DescriptorMirror`, whose host slots
// are not the console's order, so a run of more than one descriptor from such a
// heap has to be staged one descriptor at a time. Which it is, is a decision
// over plain values, so it is answered here and the shim keeps the D3D12 calls.

// One run of a bulk copy, resolved against the spans the runner knows.
enum class CopyRunRule : std::uint8_t {
    // Both ends are host memory: the run is one host copy of `count`
    // descriptors.
    Direct,
    // The run comes from a mirrored heap: each descriptor of it is placed by the
    // mirror and copied on its own, because two console slots of a mirrored heap
    // are not two consecutive host slots.
    StagePerDescriptor,
    // Not accounted for, or impossible for the host: refused rather than
    // translated, and never partly copied.
    Refused,
};

std::string_view CopyRunRuleName(CopyRunRule rule);

// One region a console descriptor handle can name. It is the mirror's view of a
// heap rather than the host's: `base` is the first handle address the title was
// handed, `increment` the console's stride and `mirrored` true for a heap the
// pool serves.
//
// A handle that names no span of any heap here is host memory: a heap the host
// made whole hands the title its own CPU start, so the handle the title computed
// from it is already the address the copy has to write. Such a run is `Direct`,
// which is why the span list only has to name the heaps the mirror serves.
struct DescriptorHeapSpan {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    std::uint32_t console_increment = 0;
    bool mirrored = true;
};

// The span index a run that named no span carries.
inline constexpr std::size_t kInvalidSpan = (std::size_t)-1;

// One destination or source run of a bulk copy.
struct CopyRunPlan {
    // A run that names no span of a mirrored heap is host memory and is copied
    // whole; one that names a mirrored heap is placed descriptor by descriptor.
    // A run nothing can answer keeps the refused default.
    CopyRunRule rule = CopyRunRule::Refused;
    // Index into the spans the plan was made over, or kInvalidSpan.
    std::size_t span = kInvalidSpan;
    // The console slot the run starts at inside its span.
    std::uint64_t first_slot = 0;
    std::uint64_t count = 0;
    std::string diagnostic;
};

// One contiguous copy the plan asks for: `count` descriptors, the destination
// starting `dst_offset` descriptors into destination run `dst_run` and the
// source starting `src_offset` descriptors into source run `src_run`.
//
// D3D12 reads the destination runs as one stream of descriptors and the source
// runs as another, then copies the two streams against each other. The run
// counts therefore need not match, and a destination range may be answered by
// the tail of one source range and the head of the next; a segment is where the
// two streams line up. Which is why a run is resolved once and then walked: a
// pair of runs of different lengths becomes as many segments as it takes.
struct CopySegment {
    // Index into the runs the caller named.
    std::size_t dst_run = 0;
    std::size_t src_run = 0;
    // Descriptors into that run.
    std::uint64_t dst_offset = 0;
    std::uint64_t src_offset = 0;
    std::uint64_t count = 0;
    // How each end of this segment is copied.
    CopyRunRule dst_rule = CopyRunRule::Refused;
    CopyRunRule src_rule = CopyRunRule::Refused;
    std::size_t dst_span = kInvalidSpan;
    std::size_t src_span = kInvalidSpan;
    // True when either end has to be placed by the mirror and copied on its own.
    bool staged() const {
        return dst_rule == CopyRunRule::StagePerDescriptor ||
               src_rule == CopyRunRule::StagePerDescriptor;
    }
};

// The whole plan for one CopyDescriptors call.
struct BulkCopyPlan {
    std::vector<CopySegment> segments;
    // The heap type the host is told: the shim's own clamp of the console's
    // `type_raw`, where anything past its three heap types names
    // D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV.
    std::uint32_t host_type = 0;
    // True when at least one descriptor of any segment has to be placed by the
    // mirror and copied on its own.
    bool needs_staging = false;
    // True when any run was refused, so the whole call is refused: a partly
    // translated copy leaves half a heap written, which is worse than none.
    bool any_refused = false;
    std::string diagnostic;
    bool ok() const { return !any_refused; }
};

// Plans one CopyDescriptors call. `starts` are the console CPU handle addresses
// (one per run) and `sizes` the descriptor counts per run; a null `sizes` names
// one descriptor per run, which is what D3D12 reads it as. The two run lists are
// walked as the two descriptor streams the host copies, so their counts need not
// match: only the total number of descriptors on each side has to. A run of no
// descriptors takes part in nothing and is not a refusal.
BulkCopyPlan PlanBulkDescriptorCopy(std::uint32_t num_dst_runs,
                                    const std::uint64_t* dst_starts,
                                    const std::uint32_t* dst_sizes,
                                    std::uint32_t num_src_runs,
                                    const std::uint64_t* src_starts,
                                    const std::uint32_t* src_sizes,
                                    std::uint32_t type_raw,
                                    const std::vector<DescriptorHeapSpan>& spans);

// The per-slot metadata a bindless table is published with, as a shader reads it
// through its table indirection: the shift of the alignment the host table's
// entries are placed at (t253) and the stride between two entries the shader
// indexes (t255), plus the marker a slot that names a top-level acceleration
// structure carries.
struct TableSlotMetadata {
    // log2 of the alignment a table entry is placed at.
    std::uint32_t alignment_shift = 0;
    // The bytes between two consecutive entries the shader indexes.
    std::uint32_t stride = 0;
    // True when the slot names a top-level acceleration structure, which the
    // host pipeline reads as a structure rather than as a view.
    bool rtas_structure_marker = false;
};

// The register the table-indirection metadata buffer is declared at in the host
// root signature: t253 in register space 0, the register the alignment shift is
// named for. Issue #772.
inline constexpr std::uint32_t kTableIndirectionMetadataRegister = 253u;
inline constexpr std::uint32_t kTableIndirectionMetadataRegisterSpace = 0u;
// The words one slot's metadata record occupies in the buffer: the alignment
// shift, the stride and the acceleration-structure marker, in that order.
inline constexpr std::uint32_t kTableIndirectionWordsPerSlot = 3u;

struct TableIndirectionPlan {
    std::vector<TableSlotMetadata> slots;
    // Issue #772: the host root parameter the metadata buffer is bound at. A
    // console signature keeps its own parameters in their console order, so the
    // metadata parameter is appended after them and takes the slot one past the
    // last console parameter. Only meaningful when `ok`.
    std::uint32_t root_parameter = 0xFFFFFFFFu;
    bool ok = false;
    std::string diagnostic;
};

// Plans the metadata of one bindless table: `slot_count` entries of `slot_bytes`
// bytes each (32 or 64, the console's own descriptor sizes). An entry's
// alignment is the descriptor's own size when that is a power of two the host
// tables are aligned to, and the stride between two entries is that same size,
// because a table a shader indexes is a run of descriptors and not a run of
// anything else. A slot count of zero, or a descriptor size that is neither 32
// nor 64, is refused rather than published with metadata nothing means.
// `console_parameters` is how many root parameters the console signature itself
// declares; the plan names the root parameter the metadata buffer binds at as
// the host slot after them, so no console parameter index moves.
TableIndirectionPlan PlanTableIndirection(std::uint32_t slot_count, std::uint32_t slot_bytes,
                                          std::uint32_t console_parameters = 0u);

// Issue #772: the words the metadata buffer of a planned table carries, in
// slot order and `kTableIndirectionWordsPerSlot` words per slot: the alignment
// shift, the stride and the acceleration-structure marker (1 when set, 0 when
// clear). An unplanned table encodes to no words.
std::vector<std::uint32_t> EncodeTableIndirectionMetadata(const TableIndirectionPlan& plan);

// ---------------------------------------------------------------------------
// F71: cross-dimension SRVs, console-only formats and derived pipeline states
// ---------------------------------------------------------------------------
//
// A title that grew up on the console names views, formats and pipeline
// states the desktop accepts differently or not at all, and a guess at the
// host's answer is what a DEVICE_REMOVED is made of. The decisions below are
// plain values in and plain values out, so the rules are testable without a
// device and the shim applies what they said.

// The dimensions the console's SRV description names, with the numeric values
// of the host's own enum, so the shim casts without a table.
enum class SrvDimension : std::uint32_t {
    Unknown = 0,
    Buffer = 1,
    Texture1D = 2,
    Texture1DArray = 3,
    Texture2D = 4,
    Texture2DArray = 5,
    Texture2DMS = 6,
    Texture2DMSArray = 7,
    Texture3D = 8,
    TextureCube = 9,
    TextureCubeArray = 10,
};

// The dimensions a host resource can have, with the host's numeric values.
enum class ResourceDimension : std::uint32_t {
    Unknown = 0,
    Buffer = 1,
    Texture1D = 2,
    Texture2D = 3,
    Texture3D = 4,
};

// The console-only formats this build translates, with the host values the
// translation names. These are the only numbers the layer holds; everything
// else is the view's own format value passed through.
inline constexpr std::uint32_t kFormatB5G6R5Unorm = 85;        // DXGI_FORMAT_B5G6R5_UNORM
inline constexpr std::uint32_t kFormatB5G5R5A1Unorm = 86;      // DXGI_FORMAT_B5G5R5A1_UNORM
inline constexpr std::uint32_t kFormatR9G9B9E5SharedExp = 67;  // DXGI_FORMAT_R9G9B9E5_SHAREDEXP
inline constexpr std::uint32_t kFormatR11G11B10Float = 26;     // DXGI_FORMAT_R11G11B10_FLOAT
inline constexpr std::uint32_t kFormatD32FloatS8X24Uint = 20;  // DXGI_FORMAT_D32_FLOAT_S8X24_UINT
inline constexpr std::uint32_t kFormatR32FloatX8X24Typeless = 21;  // DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
inline constexpr std::uint32_t kFormatX32TypelessG8X24Uint = 22;   // DXGI_FORMAT_X32_TYPELESS_G8X24_UINT
inline constexpr std::uint32_t kFormatR24G8Typeless = 44;      // DXGI_FORMAT_R24G8_TYPELESS
inline constexpr std::uint32_t kFormatD24UnormS8Uint = 45;     // DXGI_FORMAT_D24_UNORM_S8_UINT
inline constexpr std::uint32_t kFormatR24UnormX8Typeless = 46; // DXGI_FORMAT_R24_UNORM_X8_TYPELESS
inline constexpr std::uint32_t kFormatX24TypelessG8Uint = 47;  // DXGI_FORMAT_X24_TYPELESS_G8_UINT

// One component of a shader 4-component mapping, with the host's own codes:
// 0..3 name the memory components, 4 and 5 force a constant. The shim packs
// them with the host's own encode rule.
enum class SrvComponentMapping : std::uint32_t {
    FromMemory0 = 0,
    FromMemory1 = 1,
    FromMemory2 = 2,
    FromMemory3 = 3,
    ForceValue0 = 4,
    ForceValue1 = 5,
};

struct SrvTranslationRequest {
    // The host resource the view is made on.
    ResourceDimension resource_dimension = ResourceDimension::Unknown;
    std::uint32_t resource_format = 0;
    // The depth (3D) or array size the resource was created with, in layers.
    std::uint32_t resource_depth_or_array_size = 1;
    // The view the console asked for.
    SrvDimension view_dimension = SrvDimension::Unknown;
    std::uint32_t view_format = 0;
    // The 3D view's own fields, when view_dimension is Texture3D. A 2D view
    // of a 3D resource has no slice of its own, so the slice named in the
    // 2DArray form (or none) is what lands in the 3D W offset.
    std::uint32_t view_mip_slice = 0;       // Texture3D.MipSlice, or the 2D mip
    std::uint32_t view_array_slice = 0;     // Texture2DArray.FirstArraySlice
    std::uint32_t view_array_size = 1;      // Texture2DArray.ArraySize
    // The plane slice the view names, for the stencil-plane rule.
    std::uint32_t view_plane_slice = 0;
    // The component mapping the view already carries, as four codes.
    SrvComponentMapping component_mapping[4] = {
        SrvComponentMapping::FromMemory0, SrvComponentMapping::FromMemory1,
        SrvComponentMapping::FromMemory2, SrvComponentMapping::FromMemory3,
    };
};

enum class SrvTranslationAction : std::uint8_t {
    // The view is exactly what the host accepts: forward it untouched.
    Forward,
    // The view is rewritten into `plan`: dimension, format and mapping are
    // what the host accepts, and the bytes the shader reads are the console's.
    Translate,
    // The view cannot be served and creating it would be the first step of a
    // device removal: the shim writes nothing and counts the refusal.
    Refuse,
};

struct SrvTranslationPlan {
    SrvTranslationAction action = SrvTranslationAction::Forward;
    SrvDimension view_dimension = SrvDimension::Unknown;
    std::uint32_t view_format = 0;
    SrvComponentMapping component_mapping[4] = {
        SrvComponentMapping::FromMemory0, SrvComponentMapping::FromMemory1,
        SrvComponentMapping::FromMemory2, SrvComponentMapping::FromMemory3,
    };
    // The 3D view fields a translated Texture3D view takes. Meaningful only
    // when plan.view_dimension is Texture3D.
    std::uint32_t mip_slice = 0;
    std::uint32_t first_w_slice = 0;
    std::uint32_t w_size = 1;
    // What the translation did, for the run log.
    std::string note;
};

SrvTranslationPlan PlanSrvTranslation(const SrvTranslationRequest& request);

// The render-target stand-in for a console-only format: the host refuses an
// RTV on `R9G9B9E5_SHAREDEXP` outright, so a console render target in it is
// created as `R11G11B10_FLOAT` (the stand-in) and every view of it - SRV and
// RTV alike - names the stand-in. Returns the format the resource is created
// with, and says so in `note` when it moved.
std::uint32_t PlanRenderTargetResourceFormat(std::uint32_t console_format, std::string& note);

// The SRV format a view of a depth-stencil resource takes, when the view
// names a plane: plane 0 is the depth plane's typeless view format, plane 1
// the stencil plane's. A view format that is not one of the resource's own
// family passes through untouched.
struct StencilPlanePlan {
    bool apply = false;
    std::uint32_t view_format = 0;
    std::string note;
};

StencilPlanePlan PlanStencilPlaneSrvFormat(std::uint32_t resource_format,
                                           std::uint32_t requested_format,
                                           std::uint32_t plane_slice);

// Packs four component-mapping codes into the value the host descriptor
// carries, with the host's own encode rule (three bits per component, lowest
// component lowest, and the always-set bit at the top).
std::uint32_t EncodeSrvComponentMapping(const SrvComponentMapping (&mapping)[4]);

// ---------------------------------------------------------------------------
// F71: the placed-texture upload debounce
// ---------------------------------------------------------------------------
//
// A streamed texture writes a few rows at a time across a frame; uploading
// every write as it lands turns one streamed texture into many uploads. A
// CPU-written video frame is the opposite: one whole write per frame, which
// gains nothing from waiting. The decision takes how long writes have been
// pending and how much of the texture they cover, and answers upload or
// wait. `pending_ns` past the debounce uploads; coverage past the video
// fraction uploads at once, whatever the clock says.

inline constexpr std::uint64_t kDefaultTextureUploadDebounceNs = 250ull * 1000ull * 1000ull;
// The share of a texture's rows a single interval of writes has to cover
// before it is treated as a CPU-written frame and uploaded without waiting.
inline constexpr double kVideoFrameDirtyFraction = 0.75;

enum class TextureUploadTiming : std::uint8_t {
    // Nothing is pending: there is nothing to decide.
    None,
    // Take the dirty state and upload now.
    UploadNow,
    // Leave the dirty state for a later flush.
    KeepWaiting,
};

struct TextureUploadTimingRequest {
    // Time since the first write of the pending interval was seen. The max
    // uint64 means nothing is pending.
    std::uint64_t pending_ns = ~0ull;
    // The share of the texture's rows the pending writes cover.
    double dirty_row_fraction = 0.0;
    // The debounce the run configured; zero means no debounce, so every
    // pending write uploads at the next flush.
    std::uint64_t debounce_ns = 0;
};

TextureUploadTiming PlanTextureUploadTiming(const TextureUploadTimingRequest& request);

// ---------------------------------------------------------------------------
// Copy shape compatibility (issue #944)
// ---------------------------------------------------------------------------
//
// Both console copy entry points forwarded whatever two resources they were
// handed to the host, and the host refuses an unlike copy or removes the device.
// This plan is the device-free answer both entry points consult before they
// record a copy: the same dimension (or a placed footprint over a buffer), equal
// extents for a whole-resource copy or a region clipped inside both resources, a
// compatible format family, equal sample count, and mip and array bounds that
// exist on each resource.

enum class CopyPlanKind : std::uint8_t {
    CopyResource,
    CopyRegion,
    Refuse,
};

enum class CopyRefusalReason : std::uint32_t {
    None = 0,
    DimensionMismatch,
    BufferToTexture,
    TextureToBuffer,
    FormatFamilyMismatch,
    BcUncompressedMismatch,
    SampleCountMismatch,
    SubresourceOutOfRange,
    ExtentMismatch,
    EmptyRegion,
};

std::string_view CopyPlanKindName(CopyPlanKind kind);
std::string_view CopyRefusalReasonName(CopyRefusalReason reason);

// One side of a copy as plain values. `footprint` marks a placed footprint: a
// buffer resource whose bytes describe texture data, so its footprint carries the
// format and extents and it takes the dimension of the other side.
struct CopyShape {
    // ResourceDimension values: 1 buffer, 2 to 4 texture.
    std::uint32_t dimension = 0;
    std::uint32_t format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 1;
    std::uint32_t depth_or_array_size = 1;
    std::uint32_t mip_levels = 1;
    std::uint32_t sample_count = 1;
    std::uint32_t subresource = 0;
    bool footprint = false;
};

struct CopyBox {
    std::uint32_t left = 0;
    std::uint32_t top = 0;
    std::uint32_t front = 0;
    std::uint32_t right = 0;
    std::uint32_t bottom = 0;
    std::uint32_t back = 0;
};

struct CopyCompatibilityRequest {
    // false: a whole-resource copy. true: a region copy with the box and
    // destination origin below.
    bool region = false;
    CopyShape dst;
    CopyShape src;
    // A region copy with no source box copies the whole source subresource.
    bool has_source_box = false;
    CopyBox source_box;
    std::uint32_t dst_x = 0;
    std::uint32_t dst_y = 0;
    std::uint32_t dst_z = 0;
};

struct CopyCompatibilityPlan {
    CopyPlanKind kind = CopyPlanKind::Refuse;
    CopyRefusalReason reason = CopyRefusalReason::None;
    // Set when a region larger than either side was clipped to the
    // intersection; the destination origin and source box below are what the
    // shim records for that copy.
    bool clipped = false;
    std::uint32_t dst_x = 0;
    std::uint32_t dst_y = 0;
    std::uint32_t dst_z = 0;
    CopyBox source_box;
};

CopyCompatibilityPlan PlanCopyCompatibility(const CopyCompatibilityRequest& request);

// ---------------------------------------------------------------------------
// Resolve validation (issue #928)
// ---------------------------------------------------------------------------
//
// Both console resolve entry points handed the host whatever pair they were
// given. This plan is the device-free answer both entry points consult before
// they record a resolve: both resources are 2D textures, the source is
// multisampled and the destination is single-sampled, both subresources exist,
// and the rectangle lies inside the selected source mip. A matching pair (same
// base extents, array size and selected mip) records whole; an unlike pair
// records the region bounded by both selected mips.

enum class ResolvePlanKind : std::uint8_t {
    ResolveWhole,
    ResolveRegion,
    Refuse,
};

enum class ResolveRefusalReason : std::uint32_t {
    None = 0,
    NotTexture2D,
    SingleSampleSource,
    DestinationSampleCount,
    SubresourceOutOfRange,
    MipExtentOutsideRect,
};

std::string_view ResolvePlanKindName(ResolvePlanKind kind);
std::string_view ResolveRefusalReasonName(ResolveRefusalReason reason);

// One side of a resolve as plain values.
struct ResolveShape {
    // ResourceDimension values: 1 buffer, 2 to 4 texture.
    std::uint32_t dimension = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 1;
    std::uint32_t depth_or_array_size = 1;
    std::uint32_t mip_levels = 1;
    std::uint32_t sample_count = 1;
    std::uint32_t subresource = 0;
};

struct ResolveRect {
    std::uint32_t left = 0;
    std::uint32_t top = 0;
    std::uint32_t right = 0;
    std::uint32_t bottom = 0;
};

struct ResolveValidationRequest {
    ResolveShape dst;
    ResolveShape src;
    // A region resolve with no source rectangle names the whole selected
    // source mip.
    bool has_source_rect = false;
    ResolveRect source_rect;
};

struct ResolveValidationPlan {
    ResolvePlanKind kind = ResolvePlanKind::Refuse;
    ResolveRefusalReason reason = ResolveRefusalReason::None;
    // Selected mip index of each side (subresource modulo mip levels).
    std::uint32_t dst_mip = 0;
    std::uint32_t src_mip = 0;
    // The source rectangle the shim records. For a matching pair it is the
    // request's rectangle or the whole selected source mip; for an unlike pair
    // it is bounded by both selected mips.
    ResolveRect rect;
};

ResolveValidationPlan PlanResolveValidation(const ResolveValidationRequest& request);

}  // namespace blackwall::gpu::d3d12x
