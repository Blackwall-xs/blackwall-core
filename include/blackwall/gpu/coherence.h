// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The host's side of the console's memory model.
//
//  * a write watch: the pages the title wrote since the last time they were
//    asked for, so that only those are copied to the host's copy of the
//    memory (the console's shadow) and back;
//  * the shadow buffers themselves: the host's copy of the guest's memory,
//    keyed by the guest's GPU address;
//  * the ranges one submission copies from that copy to the host's resource,
//    and the range one readback copies back, bounded by the resource itself;
//  * the clamping of the arguments of an indirect draw or dispatch: the
//    console counts are bounded by the buffers they name, and a count past
//    the end would have the hardware read past it;
//  * the console's raw descriptors (32 or 64 bytes) decoded into the host's.

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {
class UnifiedMemoryManager;
struct XMemChange;
}  // namespace blackwall

namespace blackwall::gpu {

// A range of a region, in bytes from its start.
struct DirtyRange {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// A region of memory whose writes the host watches.
//
// The host's `MEM_WRITE_WATCH` pages report the writes of a thread that
// goes through them; the pages are watched one by one, so a region of
// `MEM_WRITE_WATCH` memory answers with the pages that were written since
// the last time they were asked for.
class WriteWatch {
public:
    WriteWatch() = default;
    ~WriteWatch();
    WriteWatch(const WriteWatch&) = delete;
    WriteWatch& operator=(const WriteWatch&) = delete;

    // Whether the host can watch writes at all.
    static bool Supported();

    // Allocates `size` bytes of watched memory.
    Status Allocate(size_t size);

    // Frees the memory.
    void Release();

    void* base() const { return base_; }
    size_t size() const { return size_; }
    bool allocated() const { return base_ != nullptr; }

    // The ranges the title wrote since the last call; the watch is reset,
    // so the next call reports only what was written after it.
    Status TakeDirtyRanges(std::vector<DirtyRange>& out);

private:
    void* base_ = nullptr;
    size_t size_ = 0;
};

// The host's copy of the guest's memory, keyed by the guest's GPU address.
//
// The console keeps a copy of the memory a shader may write to, so that a
// copy of the title's own (the CPU's view) and the GPU's agree; the host
// keeps the same for the memory the title fills and the GPU reads.
class ShadowBuffers {
public:
    ShadowBuffers() = default;
    ~ShadowBuffers();
    ShadowBuffers(const ShadowBuffers&) = delete;
    ShadowBuffers& operator=(const ShadowBuffers&) = delete;

    // The shadow of the `size` bytes of the guest's memory at `guest_va`,
    // made on the first ask.
    Status Acquire(uint64_t guest_va, uint64_t size, uint32_t* out_handle);

    // The ranges the title wrote into the guest's memory since the last
    // call, translated into the shadow's own coordinates.
    Status TakeDirtyRanges(uint64_t guest_va, std::vector<DirtyRange>& out);

    // The bytes of the guest's memory that the shadow holds, copied out.
    Status ReadBack(uint64_t guest_va, uint64_t offset, uint64_t size, void* dst);

    // Marks `[offset, offset + size)` of the shadow of the guest's memory at
    // `guest_va` as written. A caller that watches the pages a title wrote
    // itself - the memory layer's read-only watch over a section view, which
    // the host's write watch cannot cover - names them here, and the next
    // `TakeDirtyRanges` returns them beside its own.
    Status MarkDirty(uint64_t guest_va, uint64_t offset, uint64_t size);

    // The guest's memory is gone.
    void Forget(uint64_t guest_va);
    void Clear();

    // The number of shadows kept.
    size_t Count() const;

private:
    struct Entry {
        uint32_t handle = 0;
        uint64_t size = 0;
        uint64_t guest_va = 0;
        std::vector<DirtyRange> dirty;
        // The host's copy of the guest's memory.
        std::unique_ptr<WriteWatch> watch;
    };

    Entry* Find(uint64_t guest_va);
    std::vector<std::unique_ptr<Entry>> entries_;
    uint32_t next_handle_ = 1;
};

// A range of a resource, in bytes from its start, that a submission or a
// readback has to copy.
struct ShadowUploadRange {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// The bytes one submission copies for one shadowed buffer.
//
// The console keeps the CPU's and the GPU's view of a buffer equal, so before a
// submission runs, the pages the title wrote since the last one are copied into
// the host's resource. Only those pages are copied: a buffer the title did not
// write costs no copy at all. Two ranges a few untouched bytes apart are joined,
// because one copy that spans the gap is cheaper than two commands.
//
// Each rule is applied here rather than left to the driver, which reports an
// out-of-range copy far from the title code that caused it:
//  - a resource size of zero is refused, and a range that starts at or past the
//    end of the resource is dropped, because it names no byte of it;
//  - a range that runs past the end is clamped to it, and one left with no
//    bytes is dropped;
//  - the ranges come back in order of offset, with nothing counted twice;
//  - `coalesce_bytes` is the gap two ranges may have and still be copied as one;
//  - `max_ranges` bounds how many copies one submission records. When the plan
//    would need more, the gap it is allowed to cross grows until the count fits,
//    so every dirty byte is still copied: a larger copy rather than a write the
//    GPU never sees. Zero means no bound.
Status PlanShadowUpload(
    uint64_t resource_size,
    const std::vector<DirtyRange>& dirty,
    uint64_t coalesce_bytes,
    size_t max_ranges,
    std::vector<ShadowUploadRange>& out);

// The range of a resource one readback copies back into the CPU's copy: the
// bytes asked for, clamped to the resource. A size of zero is the rest of the
// resource from `offset`.
//
// A readback reads what the GPU wrote, which the host's page watch does not
// report (a watched page reports the writes of a thread that goes through it,
// and a GPU write is not one), so the caller asks for the bytes explicitly. The
// bytes it names must be the resource's own: a start at or past the end is
// refused rather than clamped to nothing.
Status PlanShadowReadBack(
    uint64_t resource_size,
    uint64_t offset,
    uint64_t size,
    ShadowUploadRange& out);

// The kind of a console descriptor.
enum class ConsoleDescriptorKind : uint32_t {
    kSampler = 0,
    kShaderResource = 1,
    kUnorderedAccess = 2,
    kConstantBuffer = 3,
};

// The console's raw descriptor: 32 or 64 bytes of the title's own writing.
struct ConsoleDescriptor {
    ConsoleDescriptorKind kind = ConsoleDescriptorKind::kSampler;
    // The words of the descriptor, little-endian as the title wrote them.
    uint32_t words[27] = {};
    uint32_t word_count = 0;
    // The payload: the address and the size the descriptor names.
    uint64_t address = 0;
    uint64_t size = 0;
    uint32_t format = 0;
    uint32_t flags = 0;
};

// Whether the console's descriptor of `bytes` at `data` is one the host can
// use, and what it says.
Status DecodeConsoleDescriptor(
    const void* data,
    size_t bytes,
    ConsoleDescriptor& out);

// The host's sampler description of the console's: the console names the
// hardware's sampler fields, the host its own.
struct HostSamplerDesc {
    uint32_t filter = 0;            // the D3D12_FILTER bits
    uint32_t address_u = 3;         // wrap
    uint32_t address_v = 3;
    uint32_t address_w = 3;
    float mip_lod_bias = 0.0f;
    uint32_t max_anisotropy = 1;
    uint32_t comparison_func = 8;   // never
    float border_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float min_lod = 0.0f;
    float max_lod = 0.0f;
};

// The host's sampler of the console's sampler description (the 27 words the
// console's `CreateSamplerX` takes).
Status DecodeConsoleSampler(const uint32_t words[27], bool aniso_point_mip, HostSamplerDesc& out);

// The buffer view a decoded console descriptor becomes: the element
// arithmetic the host's buffer views take, which the console's raw size and
// stride do not match on their own.
//
// A stride of zero is a typed view, whose elements are one 32-bit value
// wide; a stride that is not a multiple of four is refused, because the host
// takes no such stride. The element count is bounded by the bytes the
// console sized the descriptor to, so a size that is not a multiple of the
// stride loses its tail. A descriptor of size zero names no elements.
struct HostBufferView {
    uint64_t buffer_location = 0;   // the address the descriptor names
    uint64_t size_in_bytes = 0;     // the bytes the descriptor covers
    uint32_t first_element = 0;
    uint32_t num_elements = 0;
    uint32_t structure_stride = 0;  // 0 for a typed view
};

Status TranslateConsoleBufferView(
    const ConsoleDescriptor& in,
    uint32_t element_stride,
    HostBufferView& out);

// The constant buffer view a decoded console descriptor becomes, under the
// rules the host's own views are held to: a size rounded down to the host's
// placement alignment of 256 bytes, a size of at most 65536 bytes, and a
// location that is refused when the host would not take it.
//
// `resource_size` is what the resource the descriptor names can hold; a
// requested size past it is clamped to it. A resource size of zero is taken
// as unknown, and then only the host's own maximum applies.
struct HostConstantBufferView {
    uint64_t buffer_location = 0;
    uint32_t size_in_bytes = 0;  // 0 until the tail of the buffer is reached
    bool clamped = false;        // the size was cut down to fit
};

Status TranslateConsoleConstantBufferView(
    const ConsoleDescriptor& in,
    uint64_t resource_size,
    HostConstantBufferView& out);

// The arguments of an indirect draw or dispatch, clamped to what the
// buffers they name can hold.
//
// `kind`: 0 = a draw, 1 = a dispatch, 2 = a dispatch of a mesh shader.
// `stride`: the size of one argument record.
// `count`: how many records the command may run.
// `args`: the arguments themselves.
// `buffer_sizes`: the sizes of the buffers the arguments name (the vertex
// and the index buffers of a draw), so that a count past their end is
// clamped to it.
Status ClampIndirectArguments(
    uint32_t kind,
    uint32_t stride,
    uint32_t count,
    uint32_t* args,
    const uint64_t* buffer_sizes,
    size_t buffer_count);

// ---------------------------------------------------------------------------
// The clamping of the indirect arguments the GPU writes
// ---------------------------------------------------------------------------
//
// `ClampIndirectArguments` above serves a record set the CPU can read, which is
// the console's own case: the title keeps its arguments in memory both sides
// see. A title that has its arguments written by a compute shader keeps them in
// a heap the CPU cannot map, so the same bounds have to be applied by a pass the
// GPU runs. What that pass needs is the shape of one record: how long it is,
// which of its words are counts, and what each of those is bounded by. That is
// the plan below, built out of the way the command signature names its own
// arguments, so a record that carries more than one argument (root constants
// ahead of a draw, say) is a record whose other words are never rewritten.

// The threads one group of the clamping program runs. The record a thread
// clamps is decided by its place in the dispatch, so this is also the unit a
// dispatch's coverage is counted in.
inline constexpr uint32_t kIndirectClampThreadsPerGroup = 64;

// The most thread groups one dimension of one dispatch may ask for, which is
// what makes a pass over a very large record set several dispatches.
inline constexpr uint32_t kIndirectClampMaxGroups = 65535;

// The most words of one record a clamping pass rewrites. A record of a draw
// carries two counts, a mesh dispatch three. A signature that would need more is
// refused rather than bounded only in part, because a count left unclamped is
// the count that reads past a buffer.
inline constexpr uint32_t kIndirectClampSiteCount = 4;

// One word of a record the pass rewrites: where it sits, in dwords from the
// start of the record, and the largest value it may hold.
struct IndirectClampSite {
    uint32_t offset_dwords = 0;
    uint32_t limit = 0;
};

// One argument of a command signature, in the order the signature names them.
// The byte sizes are the fixed ones the host's own argument types take, and a
// `kConstant` argument takes the number of dwords the title stated.
enum class IndirectArgument : uint32_t {
    kDraw = 0,                 // DrawArguments, 16 bytes
    kDrawIndexed = 1,          // DrawIndexedArguments, 20 bytes
    kDispatch = 2,             // DispatchArguments, 12 bytes
    kDispatchMesh = 3,         // DispatchMeshArguments, 12 bytes
    kVertexBufferView = 4,     // 16 bytes
    kIndexBufferView = 5,      // 4 bytes
    kConstant = 6,             // `constant_dwords` dwords
    kConstantBufferView = 7,   // 8 bytes
    kShaderResourceView = 8,   // 8 bytes
    kUnorderedAccessView = 9,  // 8 bytes
};

// One argument as the signature described it.
struct IndirectArgumentDesc {
    IndirectArgument type = IndirectArgument::kConstant;
    uint32_t constant_dwords = 0;  // the dwords a `kConstant` argument carries
};

// What a record's counts are bounded by. A bound of zero is no bound, and the
// count is then left exactly as the title's shader wrote it. `max_group_count`
// is the host's own ceiling on one dimension of a dispatch, which is what makes
// an out-of-range dispatch a removal of the device rather than a large draw.
struct IndirectClampLimits {
    uint32_t max_vertex_count = 0;
    uint32_t max_index_count = 0;
    uint32_t max_instance_count = 0;
    uint32_t max_group_count = kIndirectClampMaxGroups;
};

// What one GPU clamping pass has to do.
struct IndirectClampPlan {
    uint32_t kind = 0;      // 0 = a draw, 1 = a dispatch, 2 = a mesh dispatch
    uint32_t stride = 0;    // the bytes of one record
    uint32_t commands = 0;  // how many records the call may run
    uint64_t argument_bytes = 0;
    uint32_t site_count = 0;
    IndirectClampSite sites[kIndirectClampSiteCount] = {};
};

// The bounds of `commands` records of `stride` bytes, each described by the
// arguments the signature names, held to `limits`.
//
// The walk is over the signature's arguments in order, so the words that are
// not counts - the root constants a title puts ahead of a draw, the vertex
// buffer view it names - are never rewritten:
//  - a `DRAW` bounds its vertex count and its instance count;
//  - a `DRAW_INDEXED` bounds its index count and its instance count;
//  - a `DISPATCH` and a `DISPATCH_MESH` bound their three group counts.
// A record whose kinds disagree with `kind` is refused rather than bounded by a
// rule written for a different command.
//
// The size arithmetic is done in 64 bits, so a `commands` near the top of the
// range cannot wrap the bytes the record set occupies. A signature whose
// arguments run past the stride it states is refused: the words after the
// stride belong to the next record.
Status PlanIndirectClamp(
    uint32_t kind,
    uint32_t stride,
    uint32_t commands,
    const IndirectArgumentDesc* descs,
    size_t desc_count,
    const IndirectClampLimits& limits,
    IndirectClampPlan& out);

// The command count a count buffer holds, bounded by the most commands the call
// may run. A count past `max_count` is a call the host refuses and, on some
// drivers, one that runs records the title never wrote.
//
// The count buffer holds one 32-bit word at the offset the call names, so the
// plan for it is one site over a record of one dword.
struct IndirectCountClampPlan {
    uint32_t limit = 0;
    bool clamps = false;  // false when the count needs no bound at all
};

Status PlanIndirectCountClamp(uint32_t max_count, IndirectCountClampPlan& out);

// How many dispatches a clamping pass over `records` records takes. A pass over
// more records than one dispatch may cover is split, with the second dispatch
// starting where the first one stopped, rather than recorded as a dispatch the
// host rejects.
struct IndirectClampDispatches {
    uint32_t dispatches = 0;
    uint32_t thread_groups = 0;         // groups in one full dispatch
    uint32_t records_per_dispatch = 0;  // records one full dispatch covers
};

IndirectClampDispatches PlanIndirectClampDispatches(uint32_t records);

// The memory layer's changes, turned into the shadows the GPU reads from.
//
// The kernel's `UnifiedMemoryManager` knows what happens to the guest's memory:
// a block is allocated or freed, a physical region is mapped or unmapped, and -
// through its read-only page watch - which frames of a physical region the
// title wrote. The host's `MEM_WRITE_WATCH` cannot see a section view, so a
// title's write into the memory a shader reads is otherwise invisible until a
// submission copies the whole buffer. This adapter subscribes to those changes
// and keeps one shadow per mapped range, marking the shadow dirty with exactly
// the ranges the memory layer reported, so a submission copies the frames the
// title wrote and nothing else, and a freed or unmapped range's shadow goes
// with it.
class XMemShadowSync {
public:
    explicit XMemShadowSync(ShadowBuffers& shadows);
    ~XMemShadowSync();
    XMemShadowSync(const XMemShadowSync&) = delete;
    XMemShadowSync& operator=(const XMemShadowSync&) = delete;

    // Subscribes to `memory`, replacing whatever subscriber it had. The
    // manager must outlive the subscription or `Detach` must be called first.
    Status Attach(UnifiedMemoryManager& memory);
    void Detach();
    bool attached() const;

    // The shadow of the block or mapping at `guest_va`, made on the first ask.
    Status Acquire(uint64_t guest_va, uint64_t size);

    // The ranges of the block at `guest_va` the title wrote since the last
    // call: what the memory layer reported and what the shadow's own watch
    // saw, joined where they follow each other. A block nothing was written to
    // has none.
    Status TakeDirtyRanges(uint64_t guest_va, std::vector<DirtyRange>& out);

    // What the adapter did, for a log or a test. Every counter is a count of
    // changes the memory layer reported and the adapter acted on.
    struct Stats {
        uint64_t allocations = 0;
        uint64_t frees = 0;
        uint64_t mappings = 0;
        uint64_t unmappings = 0;
        uint64_t dirty_changes = 0;
        uint64_t dirty_bytes = 0;
        uint64_t shadows_dropped = 0;
    };

    Stats GetStats() const;

private:
    void OnChange(const XMemChange& change);

    // One view of a physical region: where it sits in the guest's address
    // space and which part of the region it covers.
    struct View {
        uint64_t gpu_va = 0;
        uint64_t phys_offset = 0;
        uint64_t size = 0;
    };

    ShadowBuffers& shadows_;
    UnifiedMemoryManager* memory_ = nullptr;
    // The views of each physical region, so a dirty frame of the region is
    // named in every view that covers it.
    std::unordered_map<uint64_t, std::vector<View>> views_;
    mutable std::mutex mutex_;
    Stats stats_;
};

}  // namespace blackwall::gpu
