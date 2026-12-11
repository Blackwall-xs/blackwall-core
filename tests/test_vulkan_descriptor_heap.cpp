// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

// Stage F60, scope item 5: the VK_EXT_descriptor_heap path's own pieces.
//
// The gate is driven against the quirk table (which bans the extension on
// every driver observed so far, so the gate is closed even where a device
// reports it), and the heaps are driven on their own contracts: persistent
// resource slots that never repeat, and sampler slots interned by bytes.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "blackwall/gpu/vulkan_descriptor_heap.h"
#include "blackwall/gpu/vulkan_quirks.h"

namespace {

using blackwall::gpu::desc_heap::DescriptorHeaps;
using blackwall::gpu::desc_heap::GateDescriptorHeap;
using blackwall::gpu::desc_heap::HeapGate;
using blackwall::gpu::kVendorAmd;
using blackwall::gpu::kVendorIntel;
using blackwall::gpu::kVendorNvidia;

void TestGate() {
    // The table carries a kVendorAny row for VK_EXT_descriptor_heap, so a
    // device that reports the extension is still closed on every vendor.
    const HeapGate amd = GateDescriptorHeap(true, kVendorAmd, 0u);
    SX_REQUIRE(amd.supported);
    SX_REQUIRE(amd.banned);
    SX_REQUIRE(!amd.enabled);
    const HeapGate nvidia = GateDescriptorHeap(true, kVendorNvidia, 0xFFFFFFFFu);
    SX_REQUIRE(nvidia.banned);
    SX_REQUIRE(!nvidia.enabled);
    const HeapGate intel = GateDescriptorHeap(true, kVendorIntel, 0u);
    SX_REQUIRE(!intel.enabled);

    // A device that does not report the extension is not banned, and still
    // not enabled: the two answers stay distinguishable.
    const HeapGate absent = GateDescriptorHeap(false, kVendorAmd, 0u);
    SX_REQUIRE(!absent.supported);
    SX_REQUIRE(!absent.banned);
    SX_REQUIRE(!absent.enabled);

    // The gate reads the same table the backend's device creation does, so
    // an unban row lands in both through one edit.
    SX_REQUIRE(blackwall::gpu::ExtensionBanned("VK_EXT_descriptor_heap", kVendorAmd, 0u));
}

void TestResourceSlotsArePersistent() {
    DescriptorHeaps heaps(4u, 0u);
    uint32_t slot = 0;
    SX_REQUIRE(heaps.AllocateResource(&slot));
    SX_REQUIRE(slot == 0u);
    SX_REQUIRE(heaps.AllocateResource(&slot));
    SX_REQUIRE(slot == 1u);
    SX_REQUIRE(heaps.resource_count() == 2u);

    // The heap refuses past its capacity, and the count it holds does not
    // move on a refusal.
    SX_REQUIRE(heaps.AllocateResource(&slot));
    SX_REQUIRE(heaps.AllocateResource(&slot));
    SX_REQUIRE(heaps.resource_count() == 4u);
    SX_REQUIRE(!heaps.AllocateResource(&slot));
    SX_REQUIRE(heaps.resource_count() == 4u);
    // A refusal without an out slot is the same refusal.
    SX_REQUIRE(!heaps.AllocateResource(nullptr));
}

void TestSamplerInterning() {
    DescriptorHeaps heaps(4u, 8u);
    const uint8_t sampler_a[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const uint8_t sampler_b[16] = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
    uint32_t slot = 0;
    SX_REQUIRE(heaps.InternSampler(sampler_a, sizeof(sampler_a), &slot));
    SX_REQUIRE(slot == 0u);
    SX_REQUIRE(heaps.InternSampler(sampler_b, sizeof(sampler_b), &slot));
    SX_REQUIRE(slot == 1u);

    // The same bytes intern to the slot they already hold, from a different
    // address: the interning is over the bytes, not the pointer.
    uint8_t sampler_a_copy[16];
    std::memcpy(sampler_a_copy, sampler_a, sizeof(sampler_a));
    SX_REQUIRE(heaps.InternSampler(sampler_a_copy, sizeof(sampler_a_copy), &slot));
    SX_REQUIRE(slot == 0u);
    SX_REQUIRE(heaps.sampler_count() == 2u);
    SX_REQUIRE(heaps.FindSampler(sampler_a, sizeof(sampler_a)) == 0u);
    SX_REQUIRE(heaps.FindSampler(sampler_b, sizeof(sampler_b)) == 1u);

    // A one-byte difference is a different sampler, wherever it sits.
    uint8_t sampler_a_tweak[16];
    std::memcpy(sampler_a_tweak, sampler_a, sizeof(sampler_a));
    sampler_a_tweak[7] ^= 0x40u;
    SX_REQUIRE(heaps.FindSampler(sampler_a_tweak, sizeof(sampler_a_tweak)) ==
               DescriptorHeaps::kNoSlot);
    SX_REQUIRE(heaps.InternSampler(sampler_a_tweak, sizeof(sampler_a_tweak), &slot));
    SX_REQUIRE(slot == 2u);

    // Different lengths of the same leading bytes are different descriptors.
    SX_REQUIRE(heaps.FindSampler(sampler_a, 8u) == DescriptorHeaps::kNoSlot);

    // The refusals: no bytes, zero bytes, and a full heap.
    SX_REQUIRE(!heaps.InternSampler(nullptr, 4u, &slot));
    SX_REQUIRE(!heaps.InternSampler(sampler_a, 0u, &slot));
    SX_REQUIRE(!heaps.InternSampler(sampler_a, 4u, nullptr));
    DescriptorHeaps tiny(1u, 1u);
    SX_REQUIRE(tiny.InternSampler(sampler_a, sizeof(sampler_a), &slot));
    SX_REQUIRE(!tiny.InternSampler(sampler_b, sizeof(sampler_b), &slot));
    SX_REQUIRE(tiny.sampler_count() == 1u);
    // A zero-capacity sampler heap answers nothing and interns nothing.
    DescriptorHeaps no_samplers(1u, 0u);
    SX_REQUIRE(no_samplers.FindSampler(sampler_a, sizeof(sampler_a)) ==
               DescriptorHeaps::kNoSlot);
    SX_REQUIRE(!no_samplers.InternSampler(sampler_a, sizeof(sampler_a), &slot));
}

void TestSamplerTableFills() {
    // A full table: distinct samplers take distinct slots until the capacity
    // is spent, and every one of them is still findable afterwards.
    constexpr uint32_t kCount = 64u;
    DescriptorHeaps heaps(4u, kCount);
    uint8_t bytes[8];
    for (uint32_t i = 0; i < kCount; ++i) {
        for (uint8_t& b : bytes) b = 0;
        bytes[0] = static_cast<uint8_t>(i);
        bytes[1] = static_cast<uint8_t>(i >> 8);
        uint32_t slot = 0;
        SX_REQUIRE(heaps.InternSampler(bytes, sizeof(bytes), &slot));
        SX_REQUIRE(slot == i);
    }
    for (uint32_t i = 0; i < kCount; ++i) {
        std::memset(bytes, 0, sizeof(bytes));
        bytes[0] = static_cast<uint8_t>(i);
        bytes[1] = static_cast<uint8_t>(i >> 8);
        SX_REQUIRE(heaps.FindSampler(bytes, sizeof(bytes)) == i);
    }
    // Full: one more distinct sampler is refused, and it is not findable.
    bytes[0] = 0xFFu;
    bytes[1] = 0xFFu;
    uint32_t slot = 0;
    SX_REQUIRE(!heaps.InternSampler(bytes, sizeof(bytes), &slot));
    SX_REQUIRE(heaps.FindSampler(bytes, sizeof(bytes)) == DescriptorHeaps::kNoSlot);
}

}  // namespace

int main() {
    TestGate();
    TestResourceSlotsArePersistent();
    TestSamplerInterning();
    TestSamplerTableFills();
    std::puts("test_vulkan_descriptor_heap: all checks passed");
    return 0;
}
