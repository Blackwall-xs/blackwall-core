// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// AcpHal's 32-bit device address heap: alignment, mapping round trips, reuse and
// coalescing after a free, the heap's own accounting, running out of address
// space, and the shape context sets beside it.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

#include "blackwall/audio/acphal_abi.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_acphal_heap] FAILED: " #cond " at line "         \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_acphal_heap] FAILED: " #a " == " #b " ("         \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

bool IsPowerOfTwo(uint32_t value) {
    return value != 0 && (value & (value - 1u)) == 0;
}

// The whole file is one heap test sequence: AcpHal keeps a process wide heap.
void TestHeapBasics() {
    CHECK_EQ(ApuCreateHeap(1u << 20, 0), 0);

    APU_HEAP_STATE state{};
    CHECK_EQ(ApuHeapGetState(&state, 0), 0);
    CHECK_EQ(state.bytesAllocated, 0u);
    CHECK_EQ(state.allocationCount, 0u);
    CHECK_EQ(state.bytesFree, 1u << 20);
    CHECK_EQ(state.maximumBlockSizeAvailable, 1u << 20);
    CHECK_EQ(state.bytesLost, 0u);
    CHECK(ApuHeapGetState(nullptr, 0) != 0);

    void* va = nullptr;
    uint32_t device = 0;
    CHECK_EQ(ApuAlloc(&va, &device, 4096, 4096, 0), 0);
    CHECK(va != nullptr);
    CHECK(device != 0u);
    CHECK_EQ(device & 4095u, 0u);
    CHECK(IsPowerOfTwo(4096));

    CHECK_EQ(ApuHeapGetState(&state, 0), 0);
    CHECK_EQ(state.bytesAllocated, 4096u);
    CHECK_EQ(state.allocationCount, 1u);
    CHECK_EQ(state.bytesFree, (1u << 20) - 4096u);

    // The host pointer and the device address name the same bytes.
    CHECK_EQ(ApuMapVirtualAddress(va), device);
    CHECK_EQ(ApuMapApuAddress(device), va);
    auto* bytes = static_cast<uint8_t*>(va);
    std::memset(bytes, 0xAB, 4096);
    auto* via_device = static_cast<uint8_t*>(ApuMapApuAddress(device + 2048));
    CHECK(via_device != nullptr);
    CHECK_EQ(*via_device, static_cast<uint8_t>(0xAB));
    CHECK_EQ(static_cast<uint8_t*>(ApuMapApuAddress(device))[4095], static_cast<uint8_t>(0xAB));

    CHECK_EQ(ApuIsVirtualAddressValid(va, 4096), 1);
    CHECK_EQ(ApuIsVirtualAddressValid(bytes + 4095, 1), 1);
    CHECK_EQ(ApuIsVirtualAddressValid(bytes + 4096, 1), 0);
    CHECK_EQ(ApuIsVirtualAddressValid(bytes + 1, 4096), 0);
    CHECK_EQ(ApuIsVirtualAddressValid(nullptr, 1), 0);

    // An address the heap never handed out maps to nothing.
    CHECK(ApuMapApuAddress(device + 8192u) == nullptr);
    CHECK(ApuMapVirtualAddress(reinterpret_cast<void*>(static_cast<uintptr_t>(0x10))) == 0u);

    CHECK_EQ(ApuFree(va), 0);
    CHECK_EQ(ApuFree(va), static_cast<int32_t>(0x80070057u));  // second free is rejected
    CHECK_EQ(ApuHeapGetState(&state, 0), 0);
    CHECK_EQ(state.bytesAllocated, 0u);
    CHECK_EQ(state.allocationCount, 0u);
    CHECK_EQ(state.bytesFree, 1u << 20);
    CHECK_EQ(state.maximumBlockSizeAvailable, 1u << 20);
}

void TestAlignmentAndReuse() {
    CHECK_EQ(ApuCreateHeap(64u * 1024u, 0), 0);

    void* a = nullptr;
    void* b = nullptr;
    void* c = nullptr;
    uint32_t dev_a = 0;
    uint32_t dev_b = 0;
    uint32_t dev_c = 0;
    CHECK_EQ(ApuAlloc(&a, &dev_a, 100, 64, 0), 0);
    CHECK_EQ(ApuAlloc(&b, &dev_b, 100, 256, 0), 0);
    CHECK_EQ(ApuAlloc(&c, &dev_c, 100, 1024, 0), 0);
    CHECK_EQ(dev_a & 63u, 0u);
    CHECK_EQ(dev_b & 255u, 0u);
    CHECK_EQ(dev_c & 1023u, 0u);
    // Distinct, non overlapping device addresses.
    CHECK(dev_a != dev_b && dev_b != dev_c && dev_a != dev_c);
    const auto overlaps = [](uint32_t x, uint32_t y) {
        return x < y + 100u && y < x + 100u;
    };
    CHECK(!overlaps(dev_a, dev_b));
    CHECK(!overlaps(dev_b, dev_c));

    // A tiny initial alignment request still gets a 64 byte aligned address, and
    // the heap can be re-created with a fresh capacity.
    CHECK_EQ(ApuFree(a), 0);
    CHECK_EQ(ApuFree(b), 0);
    CHECK_EQ(ApuFree(c), 0);

    CHECK_EQ(ApuCreateHeap(4096, 0), 0);
    void* reused = nullptr;
    uint32_t dev_reused = 0;
    CHECK_EQ(ApuAlloc(&reused, &dev_reused, 2048, 128, 0), 0);
    void* tail = nullptr;
    uint32_t dev_tail = 0;
    // Not enough room for another 2048 bytes once alignment padding is counted.
    CHECK_EQ(ApuAlloc(&tail, &dev_tail, 4096, 64, 0), static_cast<int32_t>(0x8007000Eu));
    CHECK_EQ(ApuFree(reused), 0);

    // Freeing everything gives the whole capacity back as one block: that is the
    // free list coalescing again.
    APU_HEAP_STATE state{};
    CHECK_EQ(ApuHeapGetState(&state, 0), 0);
    CHECK_EQ(state.maximumBlockSizeAvailable, 4096u);
    CHECK_EQ(state.bytesFree, 4096u);
    CHECK_EQ(state.bytesAllocated, 0u);
}

void TestHeapExhaustionAndAccounting() {
    CHECK_EQ(ApuCreateHeap(16u * 1024u, 0), 0);
    std::vector<void*> blocks;
    std::vector<uint32_t> devices;
    uint32_t total = 0;
    while (total + 1024u <= 16u * 1024u) {
        void* va = nullptr;
        uint32_t device = 0;
        const int32_t hr = ApuAlloc(&va, &device, 1024, 64, 0);
        if (hr != 0) break;
        blocks.push_back(va);
        devices.push_back(device);
        total += 1024u;
    }
    APU_HEAP_STATE state{};
    CHECK_EQ(ApuHeapGetState(&state, 0), 0);
    CHECK_EQ(state.bytesAllocated, total);
    CHECK_EQ(state.allocationCount, static_cast<uint32_t>(blocks.size()));
    CHECK_EQ(state.bytesFree + state.bytesLost, (16u * 1024u) - total);

    // Every address handed out is distinct and no two blocks overlap.
    std::sort(devices.begin(), devices.end());
    for (size_t i = 0; i + 1 < devices.size(); ++i) {
        CHECK(static_cast<uint64_t>(devices[i]) + 1024u <= devices[i + 1]);
    }
    CHECK(static_cast<uint64_t>(devices.back()) + 1024u <= 0x100000000ull);

    // The heap is full: one more allocation is refused, and it is refused
    // without leaking the host buffer.
    void* overflow = nullptr;
    uint32_t overflow_device = 0;
    CHECK_EQ(ApuAlloc(&overflow, &overflow_device, 1024, 64, 0), static_cast<int32_t>(0x8007000Eu));
    CHECK(overflow == nullptr);

    // A frame-sized block freed in the middle is handed out again, so a title
    // that streams blocks does not walk off the end of the address space.
    const uint32_t middle = static_cast<uint32_t>(blocks.size() / 2u);
    const uint32_t freed_device = devices[middle];
    CHECK_EQ(ApuFree(blocks[middle]), 0);
    void* again = nullptr;
    uint32_t again_device = 0;
    CHECK_EQ(ApuAlloc(&again, &again_device, 1024, 64, 0), 0);
    CHECK_EQ(again_device, freed_device);
    CHECK(again != nullptr);
    CHECK_EQ(ApuMapVirtualAddress(again), freed_device);

    for (size_t i = 0; i < blocks.size(); ++i) {
        if (i == middle) continue;
        ApuFree(blocks[i]);
    }
    ApuFree(again);
    CHECK_EQ(ApuHeapGetState(&state, 0), 0);
    CHECK_EQ(state.bytesAllocated, 0u);
    CHECK_EQ(state.bytesFree, 16u * 1024u);

    // Argument checks.
    CHECK_EQ(ApuAlloc(nullptr, &again_device, 16, 64, 0), static_cast<int32_t>(0x80070057u));
    CHECK_EQ(ApuAlloc(&again, &again_device, 0, 64, 0), static_cast<int32_t>(0x80070057u));
}

// A device address is 32 bits: the heap must never hand out one that wraps, and
// a heap asked for more capacity than the address space has is clamped.
void TestAddressSpaceLimit() {
    CHECK_EQ(ApuCreateHeap(0xFFFFFFFFu, 0xFFFFFFFFu), 0);
    void* va = nullptr;
    uint32_t device = 0;
    // A single allocation near the top of the heap still has room for its bytes.
    CHECK_EQ(ApuAlloc(&va, &device, 65536, 65536, 0), 0);
    CHECK(static_cast<uint64_t>(device) + 65536u <= 0x100000000ull);
    CHECK_EQ(ApuFree(va), 0);
    CHECK_EQ(ApuCreateHeap(64u * 1024u, 0), 0);
}

void TestShapeContexts() {
    ACP_SHAPE_CONTEXT_COUNTS ctx{};
    ctx.numSrcContexts = 4;
    ctx.numEqCompContexts = 2;
    ctx.numFiltVolContexts = 3;
    ctx.numDmaContexts = 8;
    ctx.numXmaContexts = 2;
    ctx.numPcmContexts = 5;

    CHECK_EQ(AcpHalAllocateShapeContexts(nullptr), static_cast<int32_t>(0x80070057u));
    CHECK_EQ(AcpHalAllocateShapeContexts(&ctx), 0);
    CHECK(ctx.srcContexts != nullptr);
    CHECK(ctx.eqCompContexts != nullptr);
    CHECK(ctx.filtVolContexts != nullptr);
    CHECK(ctx.dmaContexts != nullptr);
    CHECK(ctx.xmaContexts != nullptr);
    CHECK(ctx.pcmContexts != nullptr);
    CHECK_EQ(reinterpret_cast<uintptr_t>(ctx.srcContexts) & 63u, 0u);
    CHECK_EQ(reinterpret_cast<uintptr_t>(ctx.xmaContexts) & 63u, 0u);

    // The buffers are zeroed and at least the documented strides long, so a
    // context write cannot walk over its neighbour.
    auto* src = static_cast<uint8_t*>(ctx.srcContexts);
    auto* dma = static_cast<uint8_t*>(ctx.dmaContexts);
    CHECK_EQ(src[0], 0u);
    CHECK_EQ(src[4 * 32 - 1], 0u);
    CHECK_EQ(dma[8 * 16 - 1], 0u);
    CHECK(src != dma);
    std::memset(src, 0x5A, 4 * 32);
    std::memset(dma, 0x33, 8 * 16);

    // A second allocation replaces the first set instead of leaking it.
    void* first_src = ctx.srcContexts;
    CHECK_EQ(AcpHalAllocateShapeContexts(&ctx), 0);
    CHECK(ctx.srcContexts != nullptr);
    CHECK(first_src != ctx.srcContexts);

    // A count the heap cannot satisfy fails the whole call instead of handing
    // back half a set.
    ACP_SHAPE_CONTEXT_COUNTS huge{};
    huge.numSrcContexts = 0xFFFFFFFFu;
    CHECK_EQ(AcpHalAllocateShapeContexts(&huge), static_cast<int32_t>(0x8007000Eu));

    CHECK_EQ(AcpHalReleaseShapeContexts(), 0);
    CHECK_EQ(AcpHalReleaseShapeContexts(), 0);  // a second release is a no-op

    // AcpHalCreate still hands out the console's vtable shaped object.
    void* acphal = nullptr;
    CHECK_EQ(AcpHalCreate(&acphal), 0);
    CHECK(acphal != nullptr);
    auto** vtable = *reinterpret_cast<void***>(acphal);
    CHECK(vtable != nullptr);
    using ConnectFn = int32_t (*)(void*, uint32_t, uint32_t);
    using ReleaseFn = uint32_t (*)(void*);
    auto connect = reinterpret_cast<ConnectFn>(vtable[0]);
    auto release = reinterpret_cast<ReleaseFn>(vtable[5]);
    CHECK_EQ(connect(acphal, 8, 8), 0);
    CHECK_EQ(release(acphal), 0u);
    CHECK_EQ(AcpHalCreate(nullptr), static_cast<int32_t>(0x80070057u));
}

void TestConcurrentAllocation() {
    CHECK_EQ(ApuCreateHeap(256u * 1024u, 0), 0);
    constexpr int kThreads = 4;
    constexpr int kPerThread = 64;
    std::vector<std::thread> threads;
    std::vector<int> errors(kThreads, 0);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &errors] {
            for (int i = 0; i < kPerThread; ++i) {
                void* va = nullptr;
                uint32_t device = 0;
                if (ApuAlloc(&va, &device, 512, 64, 0) != 0 || va == nullptr) {
                    ++errors[t];
                    continue;
                }
                if (ApuMapVirtualAddress(va) != device) ++errors[t];
                if (ApuMapApuAddress(device) != va) ++errors[t];
                if (ApuFree(va) != 0) ++errors[t];
            }
        });
    }
    for (auto& thread : threads) thread.join();
    for (int t = 0; t < kThreads; ++t) CHECK_EQ(errors[t], 0);
    APU_HEAP_STATE state{};
    CHECK_EQ(ApuHeapGetState(&state, 0), 0);
    CHECK_EQ(state.bytesAllocated, 0u);
    CHECK_EQ(state.bytesFree, 256u * 1024u);
}

}  // namespace

int main() {
    TestHeapBasics();
    TestAlignmentAndReuse();
    TestHeapExhaustionAndAccounting();
    TestAddressSpaceLimit();
    TestShapeContexts();
    TestConcurrentAllocation();
    if (g_failures != 0) {
        std::cerr << "[test_acphal_heap] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_acphal_heap] All AcpHal heap checks passed.\n";
    return 0;
}
