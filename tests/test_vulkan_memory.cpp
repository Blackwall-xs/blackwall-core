// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1005: the device-free bookkeeping behind the Vulkan tiered slab
// allocator, the sparse virtual arena and VRAM trimming. No loader, display or
// GPU is needed, so the same source runs as the Windows CPU target and the
// portable Linux host target.

#include "sx_check.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "blackwall/gpu/vulkan_memory_allocator.h"

namespace {

using blackwall::gpu::vk::IsValidVulkanSparsePageSize;
using blackwall::gpu::vk::PlanVulkanMemory;
using blackwall::gpu::vk::VulkanMemoryPlan;
using blackwall::gpu::vk::VulkanMemorySlabsEnabledValue;
using blackwall::gpu::vk::VulkanMemoryTier;
using blackwall::gpu::vk::VulkanSlabAllocation;
using blackwall::gpu::vk::VulkanSlabHeap;
using blackwall::gpu::vk::VulkanSlabHeapStats;
using blackwall::gpu::vk::VulkanSlabTrim;
using blackwall::gpu::vk::VulkanSparseBinding;
using blackwall::gpu::vk::VulkanSparseVirtualArena;

void TestSwitchAndTierPlan() {
    SX_REQUIRE(VulkanMemorySlabsEnabledValue("1"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("0"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("true"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue(" 1"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("1 "));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue(""));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("on"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("true"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("false"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("off"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("no"));
    SX_REQUIRE(!VulkanMemorySlabsEnabledValue("11"));

    const VulkanMemoryPlan off = PlanVulkanMemory(false, true, 4096);
    SX_REQUIRE(!off.use_slab);
    SX_REQUIRE(off.direct_fallback);
    SX_REQUIRE(off.tier == VulkanMemoryTier::kReBarHostVisible);

    const VulkanMemoryPlan upload = PlanVulkanMemory(true, true, 65536);
    SX_REQUIRE(upload.use_slab);
    SX_REQUIRE(!upload.direct_fallback);
    SX_REQUIRE(upload.tier == VulkanMemoryTier::kReBarHostVisible);
    SX_REQUIRE(upload.slab_bytes == blackwall::gpu::vk::kVulkanReBarSlabBytes);

    const VulkanMemoryPlan card = PlanVulkanMemory(true, false, 65536);
    SX_REQUIRE(card.use_slab);
    SX_REQUIRE(card.tier == VulkanMemoryTier::kCardLocal);
    SX_REQUIRE(card.slab_bytes != upload.slab_bytes);

    const VulkanMemoryPlan large =
        PlanVulkanMemory(true, true, blackwall::gpu::vk::kVulkanReBarSlabBytes + 1);
    SX_REQUIRE(!large.use_slab);
    SX_REQUIRE(large.direct_fallback);

    const VulkanMemoryPlan empty = PlanVulkanMemory(true, false, 0);
    SX_REQUIRE(!empty.use_slab);
    SX_REQUIRE(!empty.direct_fallback);
}

void TestSlabSuballocationAndTrim() {
    // One 8 MiB slab holds 5000 small blocks with a single backing allocation,
    // far below the per-resource limit a direct vkAllocateMemory path hits.
    VulkanSlabHeap heap(8ull * 1024ull * 1024ull, 256);
    SX_REQUIRE(heap.SlabBytes() == 8ull * 1024ull * 1024ull);
    SX_REQUIRE(heap.MinAlignment() == 256);
    uint32_t slab_index = 99;
    SX_REQUIRE(heap.AddSlab(reinterpret_cast<void*>(0x1000), heap.SlabBytes(), &slab_index));
    SX_REQUIRE(slab_index == 0);

    std::vector<VulkanSlabAllocation> live;
    live.reserve(5000);
    for (int i = 0; i < 5000; ++i) {
        VulkanSlabAllocation allocation;
        SX_REQUIRE(heap.Allocate(1024, 64, &allocation));
        SX_REQUIRE(allocation.slab_index == 0);
        SX_REQUIRE((allocation.offset % 256) == 0);
        live.push_back(allocation);
    }
    SX_REQUIRE(heap.Stats().slab_count == 1);
    SX_REQUIRE(heap.Stats().allocations == 5000);
    SX_REQUIRE(heap.Stats().live_blocks == 5000);
    SX_REQUIRE(heap.Stats().used_bytes == 5000ull * 1024ull);
    SX_REQUIRE(heap.Stats().failed_allocations == 0);

    // Free a middle block and require the next allocation at the same offset.
    const VulkanSlabAllocation middle = live[2500];
    SX_REQUIRE(heap.Free(middle));
    VulkanSlabAllocation reused;
    SX_REQUIRE(heap.Allocate(1024, 256, &reused));
    SX_REQUIRE(reused.slab_index == middle.slab_index);
    SX_REQUIRE(reused.offset == middle.offset);

    // A mismatched free is refused without changing the live blocks.
    VulkanSlabAllocation wrong = middle;
    wrong.size += 1;
    SX_REQUIRE(!heap.Free(wrong));
    SX_REQUIRE(heap.Free(reused));
    SX_REQUIRE(!heap.Free(reused));

    for (const VulkanSlabAllocation& allocation : live) {
        if (allocation.offset != middle.offset) SX_REQUIRE(heap.Free(allocation));
    }
    SX_REQUIRE(heap.Stats().live_blocks == 0);
    SX_REQUIRE(heap.Stats().used_bytes == 0);
    SX_REQUIRE(heap.IsSlabEmpty(0));

    const VulkanSlabTrim trimmed = heap.Trim(0);
    SX_REQUIRE(trimmed.slab_count == 1);
    SX_REQUIRE(trimmed.bytes == heap.SlabBytes());
    SX_REQUIRE(trimmed.handles.size() == 1);
    SX_REQUIRE(trimmed.handles[0] == reinterpret_cast<void*>(0x1000));
    SX_REQUIRE(heap.Stats().slab_count == 0);
    SX_REQUIRE(heap.Stats().slab_bytes == 0);
    SX_REQUIRE(heap.Stats().trimmed_slabs == 1);

    // Two slabs: the target-bound trim leaves the live slab and its bytes.
    VulkanSlabHeap bounded(4096, 256);
    uint32_t first = 0;
    uint32_t second = 0;
    SX_REQUIRE(bounded.AddSlab(reinterpret_cast<void*>(0x2000), 4096, &first));
    SX_REQUIRE(bounded.AddSlab(reinterpret_cast<void*>(0x3000), 4096, &second));
    std::vector<VulkanSlabAllocation> first_blocks;
    std::vector<VulkanSlabAllocation> second_blocks;
    for (int i = 0; i < 4; ++i) {
        VulkanSlabAllocation allocation;
        SX_REQUIRE(bounded.Allocate(1024, 256, &allocation));
        SX_REQUIRE(allocation.slab_index == first);
        first_blocks.push_back(allocation);
    }
    for (int i = 0; i < 4; ++i) {
        VulkanSlabAllocation allocation;
        SX_REQUIRE(bounded.Allocate(1024, 256, &allocation));
        SX_REQUIRE(allocation.slab_index == second);
        second_blocks.push_back(allocation);
    }
    VulkanSlabAllocation refused;
    SX_REQUIRE(!bounded.Allocate(1024, 256, &refused));
    SX_REQUIRE(bounded.Stats().failed_allocations == 1);
    for (const VulkanSlabAllocation& block : first_blocks) SX_REQUIRE(bounded.Free(block));
    const VulkanSlabTrim one = bounded.Trim(4096);
    SX_REQUIRE(one.slab_count == 1);
    SX_REQUIRE(one.bytes == 4096);
    SX_REQUIRE(bounded.Stats().slab_bytes == 4096);
    SX_REQUIRE(bounded.Stats().slab_count == 1);
    const VulkanSlabTrim none = bounded.Trim(4096);
    SX_REQUIRE(none.slab_count == 0);
    for (const VulkanSlabAllocation& block : second_blocks) SX_REQUIRE(bounded.Free(block));
    const VulkanSlabTrim all = bounded.Trim(0);
    SX_REQUIRE(all.slab_count == 1);
    SX_REQUIRE(bounded.Stats().slab_count == 0);

    // DrainAll returns every live slab, including one with live blocks.
    VulkanSlabHeap drain(4096, 256);
    uint32_t drain_index = 0;
    SX_REQUIRE(drain.AddSlab(reinterpret_cast<void*>(0x4000), 4096, &drain_index));
    VulkanSlabAllocation live_block;
    SX_REQUIRE(drain.Allocate(512, 256, &live_block));
    const VulkanSlabTrim drained = drain.DrainAll();
    SX_REQUIRE(drained.slab_count == 1);
    SX_REQUIRE(drained.handles.size() == 1);
    SX_REQUIRE(drained.handles[0] == reinterpret_cast<void*>(0x4000));
    SX_REQUIRE(drain.Stats().slab_count == 0);
}

void TestSparseVirtualArena() {
    SX_REQUIRE(IsValidVulkanSparsePageSize(blackwall::gpu::vk::kVulkanSparsePage64K));
    SX_REQUIRE(IsValidVulkanSparsePageSize(blackwall::gpu::vk::kVulkanSparsePage2M));
    SX_REQUIRE(!IsValidVulkanSparsePageSize(4096));
    SX_REQUIRE(!IsValidVulkanSparsePageSize(0));

    constexpr uint64_t kPage = blackwall::gpu::vk::kVulkanSparsePage64K;
    VulkanSparseVirtualArena arena(1024 * 1024, kPage);
    SX_REQUIRE(arena.Valid());
    SX_REQUIRE(arena.Validate());

    // Bind two spans separated by a hole and reject misalignment, overflow,
    // overlap and empty bindings.
    SX_REQUIRE(arena.Bind(0, kPage, 11, 0));
    SX_REQUIRE(arena.Bind(3 * kPage, 2 * kPage, 22, 0x100000));
    SX_REQUIRE(!arena.Bind(2 * kPage, 2 * kPage, 33, 0));
    SX_REQUIRE(!arena.Bind(0, kPage, 44, 0));
    SX_REQUIRE(!arena.Bind(5 * kPage + 128, kPage, 44, 0));
    SX_REQUIRE(!arena.Bind(5 * kPage, kPage + 128, 44, 0));
    SX_REQUIRE(!arena.Bind(1024 * 1024, kPage, 44, 0));
    SX_REQUIRE(!arena.Bind(1024 * 1024 - kPage, 2 * kPage, 44, 0));
    SX_REQUIRE(!arena.Bind(5 * kPage, 0, 44, 0));
    SX_REQUIRE(arena.BoundBytes() == 3 * kPage);
    SX_REQUIRE(arena.HoleBytes() == 1024 * 1024 - 3 * kPage);
    SX_REQUIRE(arena.IsBound(0));
    SX_REQUIRE(arena.IsBound(kPage - 1));
    SX_REQUIRE(!arena.IsBound(kPage));
    SX_REQUIRE(arena.IsBound(3 * kPage));
    SX_REQUIRE(arena.IsBound(5 * kPage - 1));
    SX_REQUIRE(!arena.IsBound(5 * kPage));

    // A partial unbind splits the 128 KiB binding and reports the removed
    // slice with its adjusted memory offset.
    std::vector<VulkanSparseBinding> removed;
    SX_REQUIRE(arena.Unbind(4 * kPage, kPage, &removed));
    SX_REQUIRE(removed.size() == 1);
    SX_REQUIRE(removed[0].resource_offset == 4 * kPage);
    SX_REQUIRE(removed[0].size == kPage);
    SX_REQUIRE(removed[0].memory_id == 22);
    SX_REQUIRE(removed[0].memory_offset == 0x100000 + kPage);
    SX_REQUIRE(arena.Validate());
    SX_REQUIRE(arena.BoundBytes() == 2 * kPage);
    SX_REQUIRE(arena.IsBound(3 * kPage));
    SX_REQUIRE(arena.IsBound(4 * kPage - 1));
    SX_REQUIRE(!arena.IsBound(4 * kPage));
    SX_REQUIRE(!arena.IsBound(4 * kPage + kPage - 1));

    // Unbinding across a hole reports only the bound piece, and an unbound
    // range is refused.
    removed.clear();
    SX_REQUIRE(arena.Unbind(kPage, 3 * kPage, &removed));
    SX_REQUIRE(removed.size() == 1);
    SX_REQUIRE(removed[0].resource_offset == 3 * kPage);
    SX_REQUIRE(removed[0].size == kPage);
    SX_REQUIRE(removed[0].memory_offset == 0x100000);
    removed.clear();
    SX_REQUIRE(arena.Unbind(0, kPage, &removed));
    SX_REQUIRE(removed.size() == 1);
    SX_REQUIRE(!arena.Unbind(0, kPage, &removed));
    SX_REQUIRE(arena.BoundBytes() == 0);

    // The 2 MiB granule uses the same validation with its own page size.
    VulkanSparseVirtualArena large(8 * 1024 * 1024,
                                   blackwall::gpu::vk::kVulkanSparsePage2M);
    SX_REQUIRE(large.Valid());
    SX_REQUIRE(large.Bind(0, 4 * 1024 * 1024, 55, 0));
    SX_REQUIRE(!large.Bind(4 * 1024 * 1024, kPage, 66, 0));
    SX_REQUIRE(large.BoundBytes() == 4 * 1024 * 1024);
    SX_REQUIRE(large.HoleBytes() == 4 * 1024 * 1024);
    SX_REQUIRE(large.Unbind(2 * 1024 * 1024, 2 * 1024 * 1024, &removed));
    SX_REQUIRE(large.Validate());
    SX_REQUIRE(large.BoundBytes() == 2 * 1024 * 1024);

    VulkanSparseVirtualArena invalid(1024 * 1024, 4096);
    SX_REQUIRE(!invalid.Valid());
    SX_REQUIRE(!invalid.Bind(0, 4096, 1, 0));
}

// Issue #1061: concurrent allocate, free, trim and stats calls on one shared
// slab heap must not corrupt its slab list, live block map or counters.
void TestConcurrentSlabStress() {
    VulkanSlabHeap heap(64ull * 1024ull, 256ull);
    std::atomic<uint64_t> allocated{0};
    std::atomic<uint64_t> freed{0};
    std::atomic<uint64_t> add_slabs{0};

    auto worker = [&](int seed) {
        const uint64_t base = static_cast<uint64_t>(seed + 1) * 0x100000ull;
        uint64_t next_handle = 1;
        std::vector<VulkanSlabAllocation> live;
        live.reserve(512);
        for (int round = 0; round < 400; ++round) {
            if (heap.Stats().slab_count < 2) {
                uint32_t index = 0;
                void* handle = reinterpret_cast<void*>(base + (next_handle++) * 0x10ull);
                if (heap.AddSlab(handle, heap.SlabBytes(), &index)) {
                    ++add_slabs;
                }
            }
            VulkanSlabAllocation allocation;
            const uint64_t size = 256ull + static_cast<uint64_t>((round + seed) % 8) * 64ull;
            if (heap.Allocate(size, 256ull, &allocation)) {
                live.push_back(allocation);
                ++allocated;
            }
            if ((round % 5) == 4 && !live.empty()) {
                const VulkanSlabAllocation block = live.back();
                live.pop_back();
                if (heap.Free(block)) ++freed;
            }
            if ((round % 11) == 10) {
                const VulkanSlabTrim trim = heap.Trim(heap.SlabBytes());
                SX_REQUIRE(trim.slab_count == trim.handles.size());
                SX_REQUIRE(trim.bytes == trim.slab_count * heap.SlabBytes());
            }
            if ((round % 7) == 6) {
                const VulkanSlabHeapStats stats = heap.Stats();
                SX_REQUIRE(stats.live_blocks <= stats.allocations);
                SX_REQUIRE(stats.used_bytes <= stats.slab_bytes);
                SX_REQUIRE(stats.slab_bytes == stats.slab_count * heap.SlabBytes());
                SX_REQUIRE(stats.frees <= stats.allocations);
            }
        }
        for (const VulkanSlabAllocation& block : live) {
            if (heap.Free(block)) ++freed;
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) threads.emplace_back(worker, i);
    for (std::thread& thread : threads) thread.join();

    const VulkanSlabHeapStats before_trim = heap.Stats();
    SX_REQUIRE(before_trim.live_blocks == 0);
    SX_REQUIRE(before_trim.used_bytes == 0);
    SX_REQUIRE(before_trim.allocations == allocated.load());
    SX_REQUIRE(before_trim.frees == freed.load());
    SX_REQUIRE(before_trim.allocations == before_trim.frees);
    SX_REQUIRE(before_trim.allocations + before_trim.failed_allocations == 4u * 400u);
    SX_REQUIRE(add_slabs.load() > 0);

    const VulkanSlabTrim trimmed = heap.Trim(0);
    SX_REQUIRE(trimmed.slab_count > 0);
    const VulkanSlabHeapStats after_trim = heap.Stats();
    SX_REQUIRE(after_trim.slab_count == 0);
    SX_REQUIRE(after_trim.slab_bytes == 0);
    SX_REQUIRE(after_trim.live_blocks == 0);
    SX_REQUIRE(after_trim.used_bytes == 0);
    SX_REQUIRE(after_trim.trimmed_slabs > 0);
}

}  // namespace

int main() {
    TestSwitchAndTierPlan();
    TestSlabSuballocationAndTrim();
    TestSparseVirtualArena();
    TestConcurrentSlabStress();
    std::puts("test_vulkan_memory: all checks passed");
    return 0;
}
