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
#include <string>
#include <vector>

#include "blackwall/core/status.h"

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

}  // namespace blackwall::gpu
