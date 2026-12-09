// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_XAPU 1
#include "blackwall/audio/xapu_abi.h"

#include "opus_celt.h"
#include "opus_packet.h"
#include "xma2_decoder.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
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

// Renders every frame of a parsed packet into interleaved float PCM.
//
// A DTX frame (zero payload bytes) carries no audio by definition and decodes to
// exact silence. A frame that does carry audio goes through the spectral decoder:
// the frame's own range-coded band envelope states what the spectrum holds and
// the inverse MDCT with the previous frame's overlap turns it into samples. A
// SILK-only frame has no spectral layer, so its gains drive the time-domain
// excitation the same way. Both paths are this provider's reconstruction (see
// src/shims/opus_celt.h), so `UnsupportedFrames` counts only frames the shim
// could not render at all.
void RenderOpusPacket(
    const Packet& packet,
    blackwall::audio::opus::CeltDecoder* decoder,
    std::vector<float>& rendered,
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
    rendered.assign(static_cast<size_t>(packet.samples) * channels, 0.0f);

    uint32_t written = 0;
    for (uint32_t i = 0; i < packet.frame_count && i < blackwall::audio::opus::kMaxFrames; ++i) {
        const blackwall::audio::opus::Frame& frame = packet.frames[i];
        const uint32_t frame_samples = packet.config.samples_per_frame;
        info->FrameSamples[i] = frame_samples;
        info->FrameSizes[i] = frame.size;
        if (written + frame_samples > packet.samples) break;
        float* destination = rendered.data() + static_cast<size_t>(written) * channels;
        if (frame.size == 0 || frame.data == nullptr) {
            // DTX: no payload, exact silence.
            ++info->DecodedFrames;
        } else {
            blackwall::audio::opus::RangeDecoder range;
            range.Init(frame.data, frame.size);
            bool ok = false;
            if (packet.config.mode == blackwall::audio::opus::Mode::Silk) {
                float gain = 0.0f;
                ok = blackwall::audio::opus::SynthesizeSilkExcitation(
                    range, frame_samples, channels, blackwall::audio::opus::kOutputSampleRate, destination,
                    &gain);
            } else if (decoder != nullptr) {
                ok = decoder->DecodeSpectralBands(range, frame_samples, written == 0 && i == 0,
                                                 packet.stereo, destination, frame_samples);
            }
            if (ok) {
                ++info->DecodedFrames;
            } else {
                ++info->UnsupportedFrames;
            }
        }
        written += frame_samples;
    }
    info->Status = info->UnsupportedFrames > 0 ? XAPU_STATUS_UNSUPPORTED_FRAME : XAPU_STATUS_OK;
}

// Decodes one Opus packet. `pcm_capacity_frames` is the room per channel, and
// `decoder` carries the overlap and the envelope prediction of the stream the
// packet belongs to (a packet decoded without one starts a stream of its own).
int32_t DecodeOpusInto(
    const uint8_t* data,
    uint32_t size,
    float* pcm,
    uint32_t pcm_capacity_frames,
    XAPU_OPUS_INFO* info,
    blackwall::audio::opus::CeltDecoder* decoder) {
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
    std::unique_ptr<blackwall::audio::opus::CeltDecoder> own_decoder;
    if (decoder == nullptr) {
        own_decoder = std::make_unique<blackwall::audio::opus::CeltDecoder>(ChannelsOf(packet),
                                                                           blackwall::audio::opus::kOutputSampleRate);
        decoder = own_decoder.get();
    }
    std::vector<float> rendered;
    RenderOpusPacket(packet, decoder, rendered, info);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][xapu] Opus packet: " << blackwall::audio::opus::ToString(packet.config.mode)
                  << ' ' << blackwall::audio::opus::ToString(packet.config.bandwidth) << ", "
                  << packet.config.frame_us / 1000 << " ms x " << packet.frame_count << " frame(s), "
                  << (packet.stereo ? "stereo" : "mono") << ", " << packet.samples << " samples, "
                  << info->DecodedFrames << " rendered";
        std::cerr << ", peak band " << decoder->peak_band_db() << " dB";
        std::cerr << "\n";
    }
    if (pcm == nullptr || pcm_capacity_frames < packet.samples) return XAPU_STATUS_BUFFER_TOO_SMALL;
    std::memcpy(pcm, rendered.data(), rendered.size() * sizeof(float));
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
    // One spectral decoder per stream: an Opus stream's consecutive packets share
    // the previous frame's band envelope and the overlap of its transform, and a
    // second stream's packets must not touch them.
    std::map<uint32_t, std::unique_ptr<blackwall::audio::opus::CeltDecoder>> opus_streams;
};

// The decoder of `stream`, made on first use with the packet's own channel count.
blackwall::audio::opus::CeltDecoder* StreamDecoder(
    XAPU_CONNECTION* connection, uint32_t stream, uint32_t channels) {
    auto& slot = connection->opus_streams[stream];
    if (!slot || slot->channels() != (channels == 0 ? 1u : channels)) {
        slot = std::make_unique<blackwall::audio::opus::CeltDecoder>(
            channels == 0 ? 1u : channels, blackwall::audio::opus::kOutputSampleRate);
    }
    return slot.get();
}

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
            blackwall::audio::opus::CeltDecoder* stream_decoder = nullptr;
            {
                std::lock_guard<std::mutex> stream_lock(handle->mutex);
                stream_decoder = StreamDecoder(handle, command->StreamId, channels);
            }
            res.Status = DecodeOpusInto(static_cast<const uint8_t*>(command->InputBuffer), command->InputSize,
                                        static_cast<float*>(command->OutputBuffer), capacity_frames, &info,
                                        stream_decoder);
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
                                      report, nullptr);
    if (TraceEnabled() && hr == XAPU_STATUS_INVALID_PACKET) {
        std::cerr << "[Blackwall][xapu] XApuDecodeOpusPacket(" << packetSize << " bytes) rejected\n";
    }
    return hr;
}

}  // extern "C"
