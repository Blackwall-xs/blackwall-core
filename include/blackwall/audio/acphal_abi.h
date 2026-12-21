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

// The command families IAcpHal::SubmitCommand dispatches, carried in the type
// word's low byte. The console's own encoding is not in the public SDK, so a
// type the shim does not know is accepted and completed as a command this host
// has nothing to do for instead of being refused.
enum {
    // No payload: the command completes with no side effect.
    BLACKWALL_ACP_CMD_NONE = 0,
    // Copies `extra` bytes from `data` into the APU device address the command
    // id names, so a title's own PCM reaches APU memory.
    BLACKWALL_ACP_CMD_PCM_COPY = 1,
    // Decodes `extra` bytes of XMA2 packets from `data` into interleaved float
    // PCM at the device address the command id names. The flags' low 16 bits
    // carry the channel count (2 when zero).
    BLACKWALL_ACP_CMD_XMA2_DECODE = 2,
    // Upper bound on the distinct unknown command families the shim records in
    // its bounded last-seen table (stats.unknownFamilyTypes).
    BLACKWALL_ACP_HAL_UNKNOWN_FAMILY_MAX = 8,
};

// The kind word a message from IAcpHal::PopMessage starts with. A command's
// completion is `{kind, id, status, bytes_written, sequence}` in 24 bytes; a
// disconnect is the single word 0x80 in the same buffer, which is the value a
// title's Disconnect expects to read.
enum {
    BLACKWALL_ACP_MSG_COMMAND_DONE = 1,
    BLACKWALL_ACP_MSG_DISCONNECT = 0x80,
};

// What the command queue has done, so a run can tell a dispatched command from
// one that was dropped or refused.
typedef struct BLACKWALL_ACP_HAL_STATS {
    uint32_t commandsSubmitted;
    uint32_t commandsCompleted;
    uint32_t commandsRejected;
    uint32_t messagesDropped;
    uint32_t messagesPending;
    uint32_t decodeFailures;
    uint32_t pcmBytesCopied;
    uint32_t framesDecoded;
    uint32_t unknownFamilyCommands;
    uint32_t unknownFamilyUniqueCount;
    uint32_t unknownFamilyTypes[BLACKWALL_ACP_HAL_UNKNOWN_FAMILY_MAX];
} BLACKWALL_ACP_HAL_STATS;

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

// The command queue's counters. The entry point does not carry an Apu/AcpHal
// name prefix because it is the runner's own diagnostic, not a console export.
BLACKWALL_ACP_API int32_t BLACKWALL_ACP_CALL BlackwallAcpHalGetStats(
    void* acpHal,
    BLACKWALL_ACP_HAL_STATS* out_stats);

#ifdef __cplusplus
}
#endif
