// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

// Stage F60, scope item 5: the VK_EXT_descriptor_heap path.
//
// The extension moves the console's bindless model onto Vulkan faithfully:
// descriptors live in device memory the shader indexes at run time, the way
// the console's own descriptor heaps work. Two pieces of that model are this
// module's own, and both are pure, so the tests drive them without a device:
//
//  * The gate. The extension is enabled only when the device reports it and
//    the extension quirk table (issue #206, scope item 4) leaves it on. The
//    table carries one row for VK_EXT_descriptor_heap today, so the gate is
//    closed everywhere until a driver triage lifts it; the row's reason
//    travels with it.
//  * The heaps. The resource heap hands out persistent slots: a slot keeps
//    its index for the heap's whole life, because the console's bindless
//    tables are long-lived and a recycled slot would alias a live descriptor
//    behind the title's back. The sampler heap interns by bytes: two
//    identical sampler descriptors share one slot, which is the byte
//    interning the console's sampler heaps get for free.

#include <cstdint>
#include <vector>

namespace blackwall::gpu::desc_heap {

// The gate decision for one device.
struct HeapGate {
    // The device reports VK_EXT_descriptor_heap.
    bool supported = false;
    // The quirk table covers this vendor and driver.
    bool banned = false;
    // The extension is enabled: supported, and not banned.
    bool enabled = false;
};

// The gate for one device, from the quirk table.
HeapGate GateDescriptorHeap(bool supported, uint32_t vendor_id, uint32_t driver_version);

// One run's heaps. The capacities are the run's own ceilings, not the
// extension's: a heap that asks for more than the device's
// maxDescriptorHeapEmbeddedSamplers or its heap size limits is refused at
// the gate the backend applies, and this module stays the accounting.
class DescriptorHeaps {
public:
    DescriptorHeaps() = default;
    DescriptorHeaps(uint32_t resource_capacity, uint32_t sampler_capacity);

    uint32_t resource_capacity() const noexcept { return resource_capacity_; }
    uint32_t sampler_capacity() const noexcept { return sampler_capacity_; }
    uint32_t resource_count() const noexcept { return resource_count_; }
    uint32_t sampler_count() const noexcept { return sampler_count_; }

    // Allocates the next resource slot. Slots are persistent: the answer is
    // a new index every call until the heap is full, and no slot is ever
    // handed twice while the heap lives.
    bool AllocateResource(uint32_t* out_slot);

    // Interns one sampler descriptor by its bytes and answers the slot it
    // lives in. The same bytes always answer the same slot, so a run that
    // repeats a sampler books it once.
    bool InternSampler(const void* bytes, uint32_t byte_count, uint32_t* out_slot);

    // The slot these sampler bytes already hold, or kNoSlot.
    uint32_t FindSampler(const void* bytes, uint32_t byte_count) const;

    // The answer FindSampler gives when the bytes are not in the heap.
    static constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

private:
    uint32_t resource_capacity_ = 0;
    uint32_t sampler_capacity_ = 0;
    uint32_t resource_count_ = 0;
    uint32_t sampler_count_ = 0;
    // The interned sampler bytes, one entry per occupied slot.
    std::vector<std::vector<uint8_t>> samplers_;
    // Open addressing over the sampler slots: the slot a hash chain starts
    // at, or kNoSlot when the bucket is empty.
    std::vector<uint32_t> buckets_;
};

}  // namespace blackwall::gpu::desc_heap
