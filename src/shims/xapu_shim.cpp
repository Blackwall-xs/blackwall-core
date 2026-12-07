// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_XAPU 1
#include "blackwall/audio/xapu_abi.h"

#include "opus_packet.h"
#include "xma2_decoder.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <new>
#include <vector>

namespace {

constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_OUTOFMEMORY = static_cast<int32_t>(0x8007000Eu);

using blackwall::audio::opus::Packet;
using blackwall::audio::opus::ParseResult;

bool TraceEnabled() {
    const char* v = std::getenv("BLACKWALL_TRACE");
    return v && v[0] != '\0' && v[0] != '0';
}

uint32_t ChannelsOf(const Packet& packet) {
    return packet.stereo ? 2u : 1u;
}

// Fills the report a caller sees for a parsed packet and renders its PCM.
//
// A DTX frame (zero payload bytes) carries no audio by definition and decodes to
// exact silence. A frame that does carry audio is parsed, sized and accounted
// for; its spectral bands are not reconstructed yet, so it renders as silence
// and is counted as unsupported instead of being passed off as audio.
void RenderOpusPacket(
    const Packet& packet,
    float* pcm,
    uint32_t pcm_capacity_frames,
    XAPU_OPUS_INFO* info) {
    const uint32_t channels = ChannelsOf(packet);
    info->Config = packet.config.toc_config;
    info->Frames = packet.frame_count;
    info->SamplesPerFrame = packet.config.samples_per_frame;
    info->Samples = packet.samples;
    info->Channels = channels;
    info->Padding = packet.padding;
    info->Stereo = packet.stereo ? 1u : 0u;
    info->Vbr = packet.vbr ? 1u : 0u;
    for (uint32_t i = 0; i < packet.frame_count && i < 48u; ++i) {
        info->FrameSamples[i] = packet.config.samples_per_frame;
        info->FrameSizes[i] = packet.frames[i].size;
        if (packet.frames[i].size == 0) {
            ++info->DecodedFrames;
        } else {
            ++info->UnsupportedFrames;
        }
    }
    info->Status = info->UnsupportedFrames > 0 ? XAPU_STATUS_UNSUPPORTED_FRAME : XAPU_STATUS_OK;

    if (pcm != nullptr && pcm_capacity_frames >= packet.samples) {
        std::memset(pcm, 0, static_cast<size_t>(packet.samples) * channels * sizeof(float));
    }
}

// Decodes one Opus command. `pcm_capacity_frames` is the room per channel.
int32_t DecodeOpusInto(
    const uint8_t* data,
    uint32_t size,
    float* pcm,
    uint32_t pcm_capacity_frames,
    XAPU_OPUS_INFO* info) {
    *info = XAPU_OPUS_INFO{};
    Packet packet;
    const ParseResult parsed = blackwall::audio::opus::ParsePacket(data, size, &packet);
    if (parsed != ParseResult::Ok) {
        info->Status = XAPU_STATUS_INVALID_PACKET;
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][xapu] Opus packet rejected: "
                      << blackwall::audio::opus::ToString(parsed) << " (" << size << " bytes)\n";
        }
        return XAPU_STATUS_INVALID_PACKET;
    }
    RenderOpusPacket(packet, pcm, pcm_capacity_frames, info);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xapu] Opus packet: " << blackwall::audio::opus::ToString(packet.config.mode)
                  << ' ' << blackwall::audio::opus::ToString(packet.config.bandwidth) << ", "
                  << packet.config.frame_us / 1000 << " ms x " << packet.frame_count << " frame(s), "
                  << (packet.stereo ? "stereo" : "mono") << ", " << packet.samples << " samples"
                  << (info->UnsupportedFrames ? " (spectral decode not implemented)" : "") << "\n";
    }
    if (pcm == nullptr || pcm_capacity_frames < packet.samples) return XAPU_STATUS_BUFFER_TOO_SMALL;
    return info->Status;
}

// Decodes one 2048-byte XMA2 packet through the same decoder the XAudio2 shim
// uses, so both queues agree on the output.
int32_t DecodeXma2Command(const XAPU_COMMAND_ID& command, uint32_t channels) {
    if (channels == 0 || channels > 8) return kE_INVALIDARG;
    if (command.InputBuffer == nullptr || command.InputSize < blackwall::xma2::kPacketBytes) {
        return XAPU_STATUS_INVALID_PACKET;
    }
    std::vector<float> pcm;
    uint32_t frames = 0;
    if (!blackwall::xma2::DecodeXma2Packets(static_cast<const uint8_t*>(command.InputBuffer), command.InputSize,
                                            static_cast<uint16_t>(channels), 48000u, pcm, frames)) {
        return XAPU_STATUS_INVALID_PACKET;
    }
    auto* out = static_cast<float*>(command.OutputBuffer);
    if (out == nullptr || command.OutputSize == 0) return XAPU_STATUS_OK;
    const size_t capacity_samples = command.OutputSize / sizeof(float);
    const size_t samples = std::min(capacity_samples, pcm.size());
    std::memcpy(out, pcm.data(), samples * sizeof(float));
    if (samples < capacity_samples) {
        std::memset(out + samples, 0, (capacity_samples - samples) * sizeof(float));
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xapu] XMA2 packet decoded: " << frames << " frames x " << channels
                  << " channel(s)\n";
    }
    return samples < pcm.size() ? XAPU_STATUS_BUFFER_TOO_SMALL : XAPU_STATUS_OK;
}

}  // namespace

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
        return static_cast<int32_t>(0x80070057u);
    }
    auto* conn = new (std::nothrow) XAPU_CONNECTION();
    if (!conn) {
        return static_cast<int32_t>(0x8007000Eu);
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
    res.Status = XAPU_STATUS_OK;
    res.UserContext = command->UserContext;

    switch (command->CommandType) {
        case XAPU_COMMAND_DECODE_OPUS: {
            // The packet's own stereo flag decides the layout, so the room in
            // the output buffer is measured once it is parsed.
            Packet probe;
            const auto parsed = blackwall::audio::opus::ParsePacket(
                static_cast<const uint8_t*>(command->InputBuffer), command->InputSize, &probe);
            const uint32_t channels = parsed == ParseResult::Ok ? ChannelsOf(probe) : 1u;
            const uint32_t capacity_frames =
                command->OutputBuffer && command->OutputSize > 0
                    ? static_cast<uint32_t>(command->OutputSize / (sizeof(float) * channels))
                    : 0u;
            XAPU_OPUS_INFO info{};
            res.Status = DecodeOpusInto(static_cast<const uint8_t*>(command->InputBuffer), command->InputSize,
                                        static_cast<float*>(command->OutputBuffer), capacity_frames, &info);
            res.BytesWritten = static_cast<uint32_t>(
                std::min<size_t>(command->OutputSize, static_cast<size_t>(info.Samples) * info.Channels *
                                                          sizeof(float)));
            break;
        }
        case XAPU_COMMAND_DECODE_XMA2: {
            const uint32_t channels = command->Flags & 0xFFFFu;
            res.Status = DecodeXma2Command(*command, channels == 0 ? 2u : channels);
            res.BytesWritten = command->OutputSize;
            break;
        }
        case XAPU_COMMAND_PCM_COPY: {
            if (command->OutputBuffer && command->OutputSize > 0) {
                const uint32_t bytes =
                    command->InputBuffer ? std::min(command->OutputSize, command->InputSize) : 0u;
                if (bytes > 0) {
                    std::memcpy(command->OutputBuffer, command->InputBuffer, bytes);
                }
                if (bytes < command->OutputSize) {
                    std::memset(static_cast<uint8_t*>(command->OutputBuffer) + bytes, 0,
                                command->OutputSize - bytes);
                }
                res.BytesWritten = command->OutputSize;
            }
            break;
        }
        default: {
            // NOP and anything else: hand back silence of the requested size.
            if (command->OutputBuffer && command->OutputSize > 0) {
                std::memset(command->OutputBuffer, 0, command->OutputSize);
                res.BytesWritten = command->OutputSize;
            }
            break;
        }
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

int32_t BLACKWALL_XAPU_CALL XApuDecodeOpusPacket(
    const void* packet,
    uint32_t packetSize,
    float* pcm,
    uint32_t pcmCapacityFrames,
    XAPU_OPUS_INFO* info) {
    if (packet == nullptr && packetSize > 0) return kE_INVALIDARG;
    XAPU_OPUS_INFO local{};
    XAPU_OPUS_INFO* report = info ? info : &local;
    const int32_t hr = DecodeOpusInto(static_cast<const uint8_t*>(packet), packetSize, pcm, pcmCapacityFrames,
                                      report);
    if (TraceEnabled() && hr == XAPU_STATUS_INVALID_PACKET) {
        std::cerr << "[Blackwall][xapu] XApuDecodeOpusPacket(" << packetSize << " bytes) rejected\n";
    }
    return hr;
}

}  // extern "C"
