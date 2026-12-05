// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#if defined(BLACKWALL_BUILDING_ACPHAL)
#define BLACKWALL_ACP_API __declspec(dllexport)
#else
#define BLACKWALL_ACP_API __declspec(dllimport)
#endif
#define BLACKWALL_ACP_CALL __stdcall
#else
#define BLACKWALL_ACP_API __attribute__((visibility("default")))
#define BLACKWALL_ACP_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct APU_HEAP_STATE {
    uint32_t bytesFree;
    uint32_t bytesAllocated;
    uint32_t bytesLost;
    uint32_t maximumBlockSizeAvailable;
    uint32_t allocationCount;
} APU_HEAP_STATE;

typedef struct ACP_SHAPE_CONTEXT_COUNTS {
    uint32_t numSrcContexts;      // +0x00 (observed stride: 32 bytes)
    uint32_t numEqCompContexts;   // +0x04
    uint32_t numFiltVolContexts;  // +0x08
    uint32_t numDmaContexts;      // +0x0c (observed stride: 16 bytes)
    uint32_t numXmaContexts;      // +0x10 (observed stride: 64 bytes)
    uint32_t numPcmContexts;      // +0x14
    void* srcContexts;            // +0x18
    void* eqCompContexts;         // +0x20
    void* filtVolContexts;        // +0x28
    void* dmaContexts;            // +0x30
    void* xmaContexts;            // +0x38
    void* pcmContexts;            // +0x40
} ACP_SHAPE_CONTEXT_COUNTS;

// All 10 verified exports from EmbeddedXvd/Windows/System32/AcpHal.dll
BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL AcpHalAllocateShapeContexts(
    ACP_SHAPE_CONTEXT_COUNTS* numContexts);

BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL AcpHalCreate(
    void** acpHal);

BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL AcpHalReleaseShapeContexts(void);

BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL ApuAlloc(
    void** virtualAddress,
    uint32_t* physicalAddress,
    uint32_t sizeInBytes,
    uint32_t alignmentInBytes,
    uint32_t flags);

BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL ApuCreateHeap(
    uint32_t cachedSizeInBytes,
    uint32_t nonCachedSizeInBytes);

BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL ApuFree(
    void* virtualAddress);

BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL ApuHeapGetState(
    APU_HEAP_STATE* apuHeapState,
    uint32_t flags);

BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL ApuIsVirtualAddressValid(
    const void* virtualAddress,
    uint32_t sizeInBytes);

BLACKWALL_ACP_API void* BLACKWALL_ACP_CALL ApuMapApuAddress(
    uint32_t apuPhysicalAddress);

BLACKWALL_ACP_API uint32_t BLACKWALL_ACP_CALL ApuMapVirtualAddress(
    const void* virtualAddress);

#ifdef __cplusplus
}
#endif
