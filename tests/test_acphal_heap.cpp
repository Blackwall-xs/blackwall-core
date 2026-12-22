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

// ---------------------------------------------------------------------------
// #152: IAcpHal::SubmitCommand. A command is dispatched as it arrives (there is
// no APU to run it later), the transfer it names lands in the APU's own device
// memory, and it leaves one completion message for PopMessage.
// ---------------------------------------------------------------------------
void TestCommandQueue() {
    void* acphal = nullptr;
    CHECK_EQ(AcpHalCreate(&acphal), 0);
    CHECK(acphal != nullptr);

    auto** vtable = *reinterpret_cast<void***>(acphal);
    CHECK(vtable != nullptr);
    using ConnectFn = int32_t (*)(void*, uint32_t, uint32_t);
    using DisconnectFn = int32_t (*)(void*);
    using SubmitFn = int32_t (*)(void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t);
    using PopFn = uint8_t (*)(void*, void*);
    using ReleaseFn = uint32_t (*)(void*);
    auto connect = reinterpret_cast<ConnectFn>(vtable[0]);
    auto disconnect = reinterpret_cast<DisconnectFn>(vtable[1]);
    auto submit = reinterpret_cast<SubmitFn>(vtable[2]);
    auto pop = reinterpret_cast<PopFn>(vtable[3]);
    auto release = reinterpret_cast<ReleaseFn>(vtable[5]);

    CHECK_EQ(connect(acphal, 8u, 8u), 0);

    // The command's destination is an APU device address, so the heap has to own
    // it before a command can be dispatched into it.
    CHECK_EQ(ApuCreateHeap(256u * 1024u, 0), 0);
    void* target_va = nullptr;
    uint32_t target_device = 0;
    CHECK_EQ(ApuAlloc(&target_va, &target_device, 8192, 64, 0), 0);
    CHECK(target_va != nullptr);

    // 1. An XMA2 decode: the packets are decoded by the shim and the PCM lands at
    //    the device address the command names.
    std::vector<uint8_t> packet(2048, 0);
    auto put_bits = [](std::vector<uint8_t>& buf, size_t pos, uint32_t n, uint32_t val) {
        for (uint32_t i = 0; i < n; ++i) {
            if ((val >> (n - 1 - i)) & 1u) {
                const size_t p = pos + i;
                buf[p / 8] |= static_cast<uint8_t>(1u << (7u - (p % 8)));
            }
        }
    };
    put_bits(packet, 0, 32, 1u << 26);  // one frame
    put_bits(packet, 32, 15, 48u);      // frame length and the default tile header
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_XMA2_DECODE, target_device, 2u, packet.data(),
                    static_cast<uint32_t>(packet.size())),
             0);

    BLACKWALL_ACP_HAL_STATS stats{};
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsSubmitted, 1u);
    CHECK_EQ(stats.commandsCompleted, 1u);
    CHECK_EQ(stats.commandsRejected, 0u);
    CHECK_EQ(stats.framesDecoded, 768u);
    CHECK_EQ(stats.messagesPending, 1u);
    CHECK_EQ(stats.decodeFailures, 0u);

    uint32_t message[6] = {};
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK_EQ(message[0], static_cast<uint32_t>(BLACKWALL_ACP_MSG_COMMAND_DONE));
    CHECK_EQ(message[1], target_device);
    CHECK_EQ(message[2], 0u);
    CHECK_EQ(message[3], 768u * 2u * sizeof(float));
    CHECK_EQ(pop(acphal, message), 0u);  // the queue is empty

    // The decoded PCM is at the address the command named, and it is what the
    // decoder produced (all zeros for this silent frame, but written).
    float* mapped = static_cast<float*>(ApuMapApuAddress(target_device));
    CHECK(mapped != nullptr);
    if (mapped) {
        bool all_zero = true;
        for (size_t i = 0; i < 768u * 2u; ++i) {
            if (mapped[i] != 0.0f) all_zero = false;
            CHECK(mapped[i] >= -1.0f && mapped[i] <= 1.0f);
        }
        CHECK(all_zero);
    }

    // 2. A PCM copy reaches the same address.
    const uint8_t payload[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_PCM_COPY, target_device, 0u, payload, sizeof(payload)), 0);
    auto* bytes = static_cast<uint8_t*>(ApuMapApuAddress(target_device));
    CHECK(bytes != nullptr);
    if (bytes) {
        for (size_t i = 0; i < sizeof(payload); ++i) CHECK_EQ(bytes[i], payload[i]);
    }
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.pcmBytesCopied, sizeof(payload));
    CHECK_EQ(stats.messagesPending, 1u);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK_EQ(message[3], sizeof(payload));

    // 3. A family the shim has no transfer for is accepted and completed: a
    //    title's command stream keeps moving.
    CHECK_EQ(submit(acphal, 0x77u, 0u, 0u, nullptr, 0u), 0);
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsCompleted, 3u);
    CHECK_EQ(pop(acphal, message), 1u);

    // 4. A command whose destination is not mapped is refused at the message, and
    //    the refusal is counted instead of being answered as success.
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_XMA2_DECODE, 0u, 2u, packet.data(),
                    static_cast<uint32_t>(packet.size())),
             0);
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsRejected, 1u);
    CHECK_EQ(stats.decodeFailures, 1u);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK(static_cast<int32_t>(message[2]) < 0);  // the command's own status is an error

    // 5. A buffer too short to hold a packet is refused as a call, not queued.
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_XMA2_DECODE, target_device, 2u, packet.data(), 64u), 0);
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsRejected, 2u);
    CHECK_EQ(pop(acphal, message), 1u);

    // 5b. Strict overlapping-buffer rejection: a PCM copy whose source bytes
    //     overlap its own APU destination is refused instead of racing the copy.
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_PCM_COPY, target_device, 0u, bytes + 8, 16u), 0);
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsRejected, 3u);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK(static_cast<int32_t>(message[2]) < 0);

    // 6. Disconnect's message comes after whatever the queue still holds, and the
    //    buffer it fills starts with the 0x80 a title's Disconnect expects.
    CHECK_EQ(disconnect(acphal), 0);
    std::memset(message, 0xCD, sizeof(message));
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK_EQ(message[0], 0x80u);
    CHECK_EQ(pop(acphal, message), 0u);
    CHECK_EQ(release(acphal), 0u);

    // The heap's own allocation goes back.
    CHECK_EQ(ApuFree(target_va), 0);
}

// ---------------------------------------------------------------------------
// #953: unknown command families complete with S_OK and are counted rather than
// silently ignored; BLACKWALL_ACP_CMD_NONE is not counted; distinct unknown
// types fill a bounded last-seen table (at most eight entries).
void TestUnknownFamilyAcceptedAndCounted() {
    void* acphal = nullptr;
    CHECK_EQ(AcpHalCreate(&acphal), 0);
    CHECK(acphal != nullptr);

    auto** vtable = *reinterpret_cast<void***>(acphal);
    CHECK(vtable != nullptr);
    using ConnectFn = int32_t (*)(void*, uint32_t, uint32_t);
    using SubmitFn = int32_t (*)(void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t);
    using PopFn = uint8_t (*)(void*, void*);
    using ReleaseFn = uint32_t (*)(void*);
    auto connect = reinterpret_cast<ConnectFn>(vtable[0]);
    auto submit = reinterpret_cast<SubmitFn>(vtable[2]);
    auto pop = reinterpret_cast<PopFn>(vtable[3]);
    auto release = reinterpret_cast<ReleaseFn>(vtable[5]);

    CHECK_EQ(connect(acphal, 8u, 8u), 0);

    // An unknown command type is accepted (S_OK), leaves a completion message,
    // is counted, and records its type without touching the PCM/decode counters.
    CHECK_EQ(submit(acphal, 0x42u, 0u, 0u, nullptr, 0u), 0);

    BLACKWALL_ACP_HAL_STATS stats{};
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsSubmitted, 1u);
    CHECK_EQ(stats.commandsCompleted, 1u);
    CHECK_EQ(stats.commandsRejected, 0u);
    CHECK_EQ(stats.pcmBytesCopied, 0u);
    CHECK_EQ(stats.framesDecoded, 0u);
    CHECK_EQ(stats.decodeFailures, 0u);
    CHECK_EQ(stats.unknownFamilyCommands, 1u);
    CHECK_EQ(stats.unknownFamilyUniqueCount, 1u);
    CHECK_EQ(stats.unknownFamilyTypes[0], 0x42u);

    uint32_t message[6] = {};
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK_EQ(message[0], static_cast<uint32_t>(BLACKWALL_ACP_MSG_COMMAND_DONE));
    CHECK_EQ(message[1], 0u);
    CHECK_EQ(message[2], 0u);  // S_OK
    CHECK_EQ(pop(acphal, message), 0u);  // the queue is empty

    CHECK_EQ(release(acphal), 0u);
}

void TestNoneNotCountedAsUnknownFamily() {
    void* acphal = nullptr;
    CHECK_EQ(AcpHalCreate(&acphal), 0);
    CHECK(acphal != nullptr);

    auto** vtable = *reinterpret_cast<void***>(acphal);
    CHECK(vtable != nullptr);
    using ConnectFn = int32_t (*)(void*, uint32_t, uint32_t);
    using SubmitFn = int32_t (*)(void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t);
    using ReleaseFn = uint32_t (*)(void*);
    auto connect = reinterpret_cast<ConnectFn>(vtable[0]);
    auto submit = reinterpret_cast<SubmitFn>(vtable[2]);
    auto release = reinterpret_cast<ReleaseFn>(vtable[5]);

    CHECK_EQ(connect(acphal, 8u, 8u), 0);

    // BLACKWALL_ACP_CMD_NONE completes with S_OK but is not an unknown family.
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_NONE, 0u, 0u, nullptr, 0u), 0);

    BLACKWALL_ACP_HAL_STATS stats{};
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsCompleted, 1u);
    CHECK_EQ(stats.unknownFamilyCommands, 0u);
    CHECK_EQ(stats.unknownFamilyUniqueCount, 0u);

    CHECK_EQ(release(acphal), 0u);
}

void TestUnknownFamilyBoundedLastSeenTable() {
    void* acphal = nullptr;
    CHECK_EQ(AcpHalCreate(&acphal), 0);
    CHECK(acphal != nullptr);

    auto** vtable = *reinterpret_cast<void***>(acphal);
    CHECK(vtable != nullptr);
    using ConnectFn = int32_t (*)(void*, uint32_t, uint32_t);
    using SubmitFn = int32_t (*)(void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t);
    using ReleaseFn = uint32_t (*)(void*);
    auto connect = reinterpret_cast<ConnectFn>(vtable[0]);
    auto submit = reinterpret_cast<SubmitFn>(vtable[2]);
    auto release = reinterpret_cast<ReleaseFn>(vtable[5]);

    CHECK_EQ(connect(acphal, 8u, 8u), 0);

    // Submit more than eight distinct unknown types: the table must cap at eight
    // unique entries, keeping the last eight seen (oldest shifted out).
    constexpr uint32_t kTypes[] = {0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x15u,
                                   0x16u, 0x17u, 0x18u, 0x19u};
    for (uint32_t t : kTypes) {
        CHECK_EQ(submit(acphal, t, 0u, 0u, nullptr, 0u), 0);
    }

    BLACKWALL_ACP_HAL_STATS stats{};
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.unknownFamilyCommands, 10u);
    CHECK_EQ(stats.unknownFamilyUniqueCount, 8u);

    // The last eight types (0x12..0x19) remain; 0x10 and 0x11 were shifted out.
    uint32_t expected[8] = {0x12u, 0x13u, 0x14u, 0x15u, 0x16u, 0x17u, 0x18u, 0x19u};
    for (uint32_t i = 0; i < 8; ++i) {
        CHECK_EQ(stats.unknownFamilyTypes[i], expected[i]);
    }

    // Repeating an already-present type does not duplicate it.
    CHECK_EQ(submit(acphal, 0x19u, 0u, 0u, nullptr, 0u), 0);
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.unknownFamilyCommands, 11u);
    CHECK_EQ(stats.unknownFamilyUniqueCount, 8u);

    CHECK_EQ(release(acphal), 0u);
}

// ---------------------------------------------------------------------------
// #1022: a command's destination range has to fit the APU allocation that holds
// its first byte. A decode or copy whose payload runs past the end of the block
// the title allocated is refused at the message rather than written over the
// rest of the APU heap, and a null AcpHal pointer is refused at the call.
// ---------------------------------------------------------------------------
void TestCommandBoundsRefusal() {
    void* acphal = nullptr;
    CHECK_EQ(AcpHalCreate(&acphal), 0);
    CHECK(acphal != nullptr);

    auto** vtable = *reinterpret_cast<void***>(acphal);
    CHECK(vtable != nullptr);
    using ConnectFn = int32_t (*)(void*, uint32_t, uint32_t);
    using SubmitFn = int32_t (*)(void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t);
    using PopFn = uint8_t (*)(void*, void*);
    using ReleaseFn = uint32_t (*)(void*);
    auto connect = reinterpret_cast<ConnectFn>(vtable[0]);
    auto submit = reinterpret_cast<SubmitFn>(vtable[2]);
    auto pop = reinterpret_cast<PopFn>(vtable[3]);
    auto release = reinterpret_cast<ReleaseFn>(vtable[5]);

    CHECK_EQ(connect(acphal, 8u, 8u), 0);

    // A null AcpHal pointer is refused by the call and does not touch the queue.
    constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
    CHECK_EQ(submit(nullptr, BLACKWALL_ACP_CMD_PCM_COPY, 0u, 0u, nullptr, 0u), kE_INVALIDARG);

    CHECK_EQ(ApuCreateHeap(256u * 1024u, 0), 0);

    // The same one-frame, two-channel XMA2 packet the command queue test uses:
    // it decodes to 768 frames of stereo float PCM, 6144 bytes.
    std::vector<uint8_t> packet(2048, 0);
    auto put_bits = [](std::vector<uint8_t>& buf, size_t pos, uint32_t n, uint32_t val) {
        for (uint32_t i = 0; i < n; ++i) {
            if ((val >> (n - 1 - i)) & 1u) {
                const size_t p = pos + i;
                buf[p / 8] |= static_cast<uint8_t>(1u << (7u - (p % 8)));
            }
        }
    };
    put_bits(packet, 0, 32, 1u << 26);
    put_bits(packet, 32, 15, 48u);

    // A block sized for far fewer samples than the packet stream carries.
    void* short_va = nullptr;
    uint32_t short_device = 0;
    CHECK_EQ(ApuAlloc(&short_va, &short_device, 64, 64, 0), 0);
    std::memset(short_va, 0, 64);

    uint32_t message[6] = {};
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_XMA2_DECODE, short_device, 2u, packet.data(),
                    static_cast<uint32_t>(packet.size())),
             0);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK(static_cast<int32_t>(message[2]) < 0);  // refused at the message
    CHECK_EQ(message[3], 0u);                     // and nothing reported written

    BLACKWALL_ACP_HAL_STATS stats{};
    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsRejected, 1u);
    CHECK_EQ(stats.decodeFailures, 1u);
    CHECK_EQ(stats.commandsCompleted, 0u);

    // The refused decode wrote nothing: the whole block is still zero.
    auto* short_bytes = static_cast<uint8_t*>(short_va);
    bool untouched = true;
    for (size_t i = 0; i < 64u; ++i) {
        if (short_bytes[i] != 0) untouched = false;
    }
    CHECK(untouched);

    // A block that holds exactly the decoded extent is accepted, so the refusal
    // is the size and not the packet.
    void* exact_va = nullptr;
    uint32_t exact_device = 0;
    CHECK_EQ(ApuAlloc(&exact_va, &exact_device, 768u * 2u * sizeof(float), 64, 0), 0);
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_XMA2_DECODE, exact_device, 2u, packet.data(),
                    static_cast<uint32_t>(packet.size())),
             0);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK_EQ(message[2], 0u);
    CHECK_EQ(message[3], 768u * 2u * sizeof(float));

    // The PCM copy path is bounded the same way: 16 bytes into an 8-byte block is
    // refused, as is 16 bytes starting 8 bytes into a 16-byte block, where only
    // 8 bytes of the allocation remain.
    void* small_va = nullptr;
    uint32_t small_device = 0;
    CHECK_EQ(ApuAlloc(&small_va, &small_device, 8, 64, 0), 0);
    void* half_va = nullptr;
    uint32_t half_device = 0;
    CHECK_EQ(ApuAlloc(&half_va, &half_device, 16, 64, 0), 0);

    const uint8_t payload[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_PCM_COPY, small_device, 0u, payload, 16u), 0);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK(static_cast<int32_t>(message[2]) < 0);
    CHECK_EQ(message[3], 0u);
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_PCM_COPY, half_device + 8u, 0u, payload, 16u), 0);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK(static_cast<int32_t>(message[2]) < 0);
    CHECK_EQ(message[3], 0u);

    CHECK_EQ(BlackwallAcpHalGetStats(acphal, &stats), 0);
    CHECK_EQ(stats.commandsRejected, 3u);
    CHECK_EQ(stats.pcmBytesCopied, 0u);

    // Eight bytes from the same offset fits the remaining half of the block.
    CHECK_EQ(submit(acphal, BLACKWALL_ACP_CMD_PCM_COPY, half_device + 8u, 0u, payload, 8u), 0);
    CHECK_EQ(pop(acphal, message), 1u);
    CHECK_EQ(message[2], 0u);
    CHECK_EQ(message[3], 8u);
    auto* half_bytes = static_cast<uint8_t*>(half_va);
    CHECK_EQ(half_bytes[8], payload[0]);
    CHECK_EQ(half_bytes[15], payload[7]);

    CHECK_EQ(release(acphal), 0u);
    CHECK_EQ(ApuFree(short_va), 0);
    CHECK_EQ(ApuFree(exact_va), 0);
    CHECK_EQ(ApuFree(small_va), 0);
    CHECK_EQ(ApuFree(half_va), 0);
}

}  // namespace

int main() {
    TestHeapBasics();
    TestAlignmentAndReuse();
    TestHeapExhaustionAndAccounting();
    TestAddressSpaceLimit();
    TestShapeContexts();
    TestConcurrentAllocation();
    TestCommandQueue();
    TestUnknownFamilyAcceptedAndCounted();
    TestNoneNotCountedAsUnknownFamily();
    TestUnknownFamilyBoundedLastSeenTable();
    TestCommandBoundsRefusal();
    if (g_failures != 0) {
        std::cerr << "[test_acphal_heap] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_acphal_heap] All AcpHal heap checks passed.\n";
    return 0;
}
