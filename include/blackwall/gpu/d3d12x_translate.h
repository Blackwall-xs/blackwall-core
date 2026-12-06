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
// sets one, the source rectangle the copy must use.
struct PresentPlane {
    std::uint64_t token = 0;
    std::uint32_t resource_count = 0;
    const void* first_resource = nullptr;
    bool has_source_rect = false;
    Rect source_rect;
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

}  // namespace blackwall::gpu::d3d12x
