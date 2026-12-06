// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_CHAD 1
#include "blackwall/audio/chad_abi.h"

#include <atomic>
#include <cstring>
#include <new>

struct XDSP_INSTANCE {
    void* base = nullptr;
    uint32_t base_length = 0;
    uint32_t ir_seconds = 0;
    uint32_t max_streams = 0;
    uint32_t max_channels = 0;
    std::atomic<uint32_t> active_streams{0};
};

struct XDSP_STREAM {
    XDSP_INSTANCE* owner = nullptr;
    XDSP_STREAM_DESC desc{};
    XDSP_STREAM_STATUS status{};
    std::atomic<uint32_t> next_ticket{1};
};

extern "C" {

int32_t BLACKWALL_CHAD_CALL XDspConnectWithMaximumStreamLimit(
    void* base,
    uint32_t base_length,
    uint32_t ir_seconds,
    uint32_t max_streams,
    uint32_t max_channels,
    XDSP_HANDLE* out_dsp) {
    if (!out_dsp) {
        return static_cast<int32_t>(0x80070057u);
    }
    auto* dsp = new (std::nothrow) XDSP_INSTANCE();
    if (!dsp) {
        return static_cast<int32_t>(0x8007000Eu);
    }
    dsp->base = base;
    dsp->base_length = base_length;
    dsp->ir_seconds = ir_seconds;
    dsp->max_streams = max_streams ? max_streams : 32u;
    dsp->max_channels = max_channels ? max_channels : 8u;
    *out_dsp = dsp;
    return 0;
}

int32_t BLACKWALL_CHAD_CALL XDspDisconnect(XDSP_HANDLE dsp) {
    if (!dsp) {
        return static_cast<int32_t>(0x80070057u);
    }
    delete dsp;
    return 0;
}

int32_t BLACKWALL_CHAD_CALL XDspActivate(
    XDSP_HANDLE dsp,
    const XDSP_STREAM_DESC* desc,
    const XDSP_STREAM_STATUS** out_status,
    XDSP_STREAM_HANDLE* out_stream) {
    if (!dsp || !out_stream) {
        return static_cast<int32_t>(0x80070057u);
    }
    auto* st = new (std::nothrow) XDSP_STREAM();
    if (!st) {
        return static_cast<int32_t>(0x8007000Eu);
    }
    st->owner = dsp;
    if (desc) st->desc = *desc;
    st->status.Active = 1u;
    dsp->active_streams.fetch_add(1, std::memory_order_relaxed);
    if (out_status) *out_status = &st->status;
    *out_stream = st;
    return 0;
}

int32_t BLACKWALL_CHAD_CALL XDspDeactivate(XDSP_STREAM_HANDLE stream) {
    if (!stream) {
        return static_cast<int32_t>(0x80070057u);
    }
    if (stream->owner) {
        stream->owner->active_streams.fetch_sub(1, std::memory_order_relaxed);
    }
    stream->status.Active = 0u;
    delete stream;
    return 0;
}

int32_t BLACKWALL_CHAD_CALL XDspSubmitCommand(
    XDSP_STREAM_HANDLE stream,
    const XDSP_COMMAND* command,
    uint32_t* out_ticket) {
    if (!stream || !command) {
        return static_cast<int32_t>(0x80070057u);
    }
    if (command->OutputBuffer && command->SampleCount > 0) {
        if (command->InputBuffer) {
            std::memcpy(command->OutputBuffer, command->InputBuffer,
                        static_cast<size_t>(command->SampleCount) * sizeof(float));
        } else {
            std::memset(command->OutputBuffer, 0,
                        static_cast<size_t>(command->SampleCount) * sizeof(float));
        }
    }
    const uint32_t t = stream->next_ticket.fetch_add(1, std::memory_order_relaxed);
    stream->status.CompletedTicket = t;
    ++stream->status.SubmittedCommands;
    if (out_ticket) *out_ticket = t;
    return 0;
}

}  // extern "C"
