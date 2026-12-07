// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_CHAD 1
#include "blackwall/audio/chad_abi.h"

#include "chad_convolver.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace {

constexpr int32_t kS_OK = 0;
constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_OUTOFMEMORY = static_cast<int32_t>(0x8007000Eu);
constexpr int32_t kE_FAIL = static_cast<int32_t>(0x80004005u);

bool TraceEnabled() {
    const char* v = std::getenv("BLACKWALL_TRACE");
    return v && v[0] != '\0' && v[0] != '0';
}

}  // namespace

struct XDSP_INSTANCE {
    void* base = nullptr;
    uint32_t base_length = 0;
    uint32_t ir_seconds = 0;
    uint32_t max_streams = 0;
    uint32_t max_channels = 0;
    std::atomic<uint32_t> active_streams{0};
    std::mutex mu;
    // The impulse response a stream convolves with. Empty means pass-through.
    std::vector<float> ir;
    uint32_t ir_frames = 0;
    uint32_t ir_channels = 1;
    uint32_t ir_generation = 0;

    // The response handed to XDspConnectWithMaximumStreamLimit lives in the
    // instance's `base` blob; a title that loads its own with
    // XDspSetImpulseResponse overrides it.
    void AdoptBaseImpulseResponse(uint32_t sample_rate) {
        if (!base || base_length < sizeof(float)) return;
        uint32_t frames = base_length / static_cast<uint32_t>(sizeof(float));
        if (ir_seconds > 0 && sample_rate > 0) {
            const uint64_t wanted = static_cast<uint64_t>(ir_seconds) * sample_rate;
            frames = static_cast<uint32_t>(std::min<uint64_t>(frames, wanted));
        }
        if (frames == 0) return;
        const auto* samples = static_cast<const float*>(base);
        ir.assign(samples, samples + frames);
        ir_frames = frames;
        ir_channels = 1;
        ++ir_generation;
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][chad] impulse response from the instance base: " << frames
                      << " frames (" << (ir_seconds ? "ir_seconds bounded" : "whole blob") << ")\n";
        }
    }
};

struct XDSP_STREAM {
    XDSP_INSTANCE* owner = nullptr;
    XDSP_STREAM_DESC desc{};
    XDSP_STREAM_STATUS status{};
    std::atomic<uint32_t> next_ticket{1};
    std::mutex mu;
    blackwall::chad::BlockConvolver convolver;
    uint32_t configured_generation = 0;  // 0 = never configured
    bool configured = false;
};

namespace {

// Builds (or rebuilds) the stream's convolver when its format or the instance's
// impulse response changed since the last command.
bool EnsureConvolver(XDSP_STREAM* stream) {
    XDSP_INSTANCE* dsp = stream->owner;
    if (!dsp) return false;
    std::vector<float> ir;
    uint32_t ir_frames = 0;
    uint32_t ir_channels = 1;
    uint32_t generation = 0;
    {
        std::lock_guard<std::mutex> lk(dsp->mu);
        ir = dsp->ir;
        ir_frames = dsp->ir_frames;
        ir_channels = dsp->ir_channels;
        generation = dsp->ir_generation;
    }
    if (stream->configured && stream->configured_generation == generation) return true;

    const uint32_t channels = stream->desc.ChannelCount ? stream->desc.ChannelCount : 1u;
    const uint32_t block = stream->desc.BlockSamples ? stream->desc.BlockSamples : 256u;
    const uint32_t ir_channel_count = std::max<uint32_t>(1u, ir_channels);
    stream->convolver.Configure(channels, block, ir_frames ? ir.data() : nullptr, ir_frames, ir_channel_count);
    stream->configured = true;
    stream->configured_generation = generation;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][chad] stream configured: channels=" << channels
                  << ", block=" << stream->convolver.BlockFrames()
                  << ", ir=" << stream->convolver.IrFrames()
                  << " frames in " << stream->convolver.Partitions() << " partitions"
                  << (stream->convolver.Passthrough() ? " (pass-through)" : "")
                  << (stream->convolver.Truncated() ? " (response truncated to the partition limit)" : "")
                  << "\n";
    }
    return true;
}

int32_t ConvolveLocked(XDSP_STREAM* stream, const float* input, float* output, uint32_t frame_count) {
    if (!stream || (!input && frame_count > 0) || (!output && frame_count > 0)) return kE_INVALIDARG;
    if (!EnsureConvolver(stream)) return kE_FAIL;
    stream->convolver.Process(input, output, frame_count);
    return kS_OK;
}

}  // namespace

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
    dsp->AdoptBaseImpulseResponse(48000u);
    *out_dsp = dsp;
    return kS_OK;
}

int32_t BLACKWALL_CHAD_CALL XDspDisconnect(XDSP_HANDLE dsp) {
    if (!dsp) {
        return static_cast<int32_t>(0x80070057u);
    }
    delete dsp;
    return kS_OK;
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
    if (st->desc.ChannelCount == 0) st->desc.ChannelCount = 1;
    if (st->desc.BlockSamples == 0) st->desc.BlockSamples = 256;
    st->status.Active = 1u;
    dsp->active_streams.fetch_add(1, std::memory_order_relaxed);
    if (out_status) *out_status = &st->status;
    *out_stream = st;
    return kS_OK;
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
    return kS_OK;
}

int32_t BLACKWALL_CHAD_CALL XDspSubmitCommand(
    XDSP_STREAM_HANDLE stream,
    const XDSP_COMMAND* command,
    uint32_t* out_ticket) {
    if (!stream || !command) {
        return static_cast<int32_t>(0x80070057u);
    }
    {
        std::lock_guard<std::mutex> lk(stream->mu);
        const uint32_t frames = command->SampleCount;
        if (command->OutputBuffer && frames > 0) {
            if (command->CommandType == XDSP_COMMAND_CONVOLVE) {
                const int32_t hr = ConvolveLocked(stream, command->InputBuffer, command->OutputBuffer, frames);
                if (hr != kS_OK) return hr;
            } else if (command->InputBuffer) {
                std::memmove(command->OutputBuffer, command->InputBuffer,
                             static_cast<size_t>(frames) * sizeof(float));
            } else {
                std::memset(command->OutputBuffer, 0, static_cast<size_t>(frames) * sizeof(float));
            }
        }
    }
    const uint32_t t = stream->next_ticket.fetch_add(1, std::memory_order_relaxed);
    stream->status.CompletedTicket = t;
    ++stream->status.SubmittedCommands;
    if (out_ticket) *out_ticket = t;
    return kS_OK;
}

int32_t BLACKWALL_CHAD_CALL XDspSetImpulseResponse(
    XDSP_HANDLE dsp,
    const float* ir,
    uint32_t irFrames,
    uint32_t irChannels) {
    if (!dsp) return kE_INVALIDARG;
    if (!ir || irFrames == 0) {
        std::lock_guard<std::mutex> lk(dsp->mu);
        dsp->ir.clear();
        dsp->ir_frames = 0;
        dsp->ir_channels = 1;
        ++dsp->ir_generation;
        if (TraceEnabled()) std::cerr << "[Blackwall][chad] impulse response cleared\n";
        return kS_OK;
    }
    const uint32_t channels = irChannels ? irChannels : 1u;
    const uint64_t samples = static_cast<uint64_t>(irFrames) * channels;
    if (samples > 0xFFFFFFFFull) return kE_INVALIDARG;
    try {
        std::lock_guard<std::mutex> lk(dsp->mu);
        dsp->ir.assign(ir, ir + samples);
        dsp->ir_frames = irFrames;
        dsp->ir_channels = channels;
        ++dsp->ir_generation;
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][chad] impulse response set: " << irFrames << " frames x "
                      << channels << " channel(s)\n";
        }
    } catch (const std::bad_alloc&) {
        return kE_OUTOFMEMORY;
    }
    return kS_OK;
}

int32_t BLACKWALL_CHAD_CALL XDspConvolve(
    XDSP_STREAM_HANDLE stream,
    const float* input,
    float* output,
    uint32_t frameCount) {
    if (!stream) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(stream->mu);
    return ConvolveLocked(stream, input, output, frameCount);
}

}  // extern "C"
