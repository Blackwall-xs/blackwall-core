// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_XAPU)
#    define BLACKWALL_XAPU_API __declspec(dllexport)
#  else
#    define BLACKWALL_XAPU_API __declspec(dllimport)
#  endif
#  define BLACKWALL_XAPU_CALL __stdcall
#else
#  define BLACKWALL_XAPU_API
#  define BLACKWALL_XAPU_CALL
#endif

extern "C" {

typedef struct XAPU_CONNECT_INPUT {
    uint32_t Size;
    uint32_t Flags;
    uint32_t MaxPendingCommands;
    uint32_t Reserved;
} XAPU_CONNECT_INPUT;

typedef struct XAPU_CONNECT_OUTPUT {
    uint32_t Size;
    uint32_t MaxCommands;
    uint32_t Capabilities;
    uint32_t Reserved;
} XAPU_CONNECT_OUTPUT;

typedef struct XAPU_COMMAND_ID {
    uint32_t CommandType;
    uint32_t StreamId;
    uint64_t UserContext;
    const void* InputBuffer;
    uint32_t InputSize;
    void* OutputBuffer;
    uint32_t OutputSize;
} XAPU_COMMAND_ID;

typedef struct XAPU_RESULT {
    uint32_t StreamId;
    int32_t Status;
    uint64_t UserContext;
    uint32_t BytesWritten;
    uint32_t Reserved;
} XAPU_RESULT;

typedef struct XAPU_CONNECTION* XAPU_CONNECTION_HANDLE;

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuConnect(
    const XAPU_CONNECT_INPUT* input,
    XAPU_CONNECT_OUTPUT* output,
    XAPU_CONNECTION_HANDLE* out_handle);

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuDisconnect(
    XAPU_CONNECTION_HANDLE handle);

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuEnqueueCommand(
    XAPU_CONNECTION_HANDLE handle,
    const XAPU_COMMAND_ID* command,
    uint32_t* out_total);

BLACKWALL_XAPU_API int32_t BLACKWALL_XAPU_CALL XApuDequeueResult(
    XAPU_CONNECTION_HANDLE handle,
    XAPU_RESULT* out_result);

BLACKWALL_XAPU_API uint32_t BLACKWALL_XAPU_CALL XApuGetResultCount(
    XAPU_CONNECTION_HANDLE handle,
    uint32_t* out_total);

}  // extern "C"
