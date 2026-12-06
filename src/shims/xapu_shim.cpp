// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_XAPU 1
#include "blackwall/audio/xapu_abi.h"

#include <cstring>
#include <deque>
#include <mutex>

struct XAPU_CONNECTION {
    std::mutex mutex;
    uint32_t max_commands = 256;
    std::deque<XAPU_RESULT> results;
};

extern "C" {

int32_t BLACKWALL_XAPU_CALL XApuConnect(
    const XAPU_CONNECT_INPUT* input,
    XAPU_CONNECT_OUTPUT* output,
    XAPU_CONNECTION_HANDLE* out_handle) {
    if (!out_handle) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    auto* conn = new (std::nothrow) XAPU_CONNECTION();
    if (!conn) {
        return static_cast<int32_t>(0x8007000Eu);  // E_OUTOFMEMORY
    }
    if (input && input->MaxPendingCommands > 0) {
        conn->max_commands = input->MaxPendingCommands;
    }
    if (output) {
        output->Size = sizeof(XAPU_CONNECT_OUTPUT);
        output->MaxCommands = conn->max_commands;
        output->Capabilities = 1u;
        output->Reserved = 0u;
    }
    *out_handle = conn;
    return 0;
}

int32_t BLACKWALL_XAPU_CALL XApuDisconnect(XAPU_CONNECTION_HANDLE handle) {
    if (!handle) {
        return static_cast<int32_t>(0x80070057u);
    }
    delete handle;
    return 0;
}

int32_t BLACKWALL_XAPU_CALL XApuEnqueueCommand(
    XAPU_CONNECTION_HANDLE handle,
    const XAPU_COMMAND_ID* command,
    uint32_t* out_total) {
    if (!handle || !command) {
        return static_cast<int32_t>(0x80070057u);
    }
    XAPU_RESULT res{};
    res.StreamId = command->StreamId;
    res.Status = 0;
    res.UserContext = command->UserContext;
    if (command->OutputBuffer && command->OutputSize > 0) {
        std::memset(command->OutputBuffer, 0, command->OutputSize);
        res.BytesWritten = command->OutputSize;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    handle->results.push_back(res);
    if (out_total) {
        *out_total = static_cast<uint32_t>(handle->results.size());
    }
    return 0;
}

int32_t BLACKWALL_XAPU_CALL XApuDequeueResult(
    XAPU_CONNECTION_HANDLE handle,
    XAPU_RESULT* out_result) {
    if (!handle || !out_result) {
        return static_cast<int32_t>(0x80070057u);
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (handle->results.empty()) {
        return 1;  // S_FALSE (no pending result)
    }
    *out_result = handle->results.front();
    handle->results.pop_front();
    return 0;
}

uint32_t BLACKWALL_XAPU_CALL XApuGetResultCount(
    XAPU_CONNECTION_HANDLE handle,
    uint32_t* out_total) {
    if (!handle) {
        if (out_total) *out_total = 0;
        return 0;
    }
    std::lock_guard<std::mutex> lock(handle->mutex);
    const uint32_t n = static_cast<uint32_t>(handle->results.size());
    if (out_total) *out_total = n;
    return n;
}

}  // extern "C"
