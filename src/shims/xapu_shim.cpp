// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_XAPU 1
#include "blackwall/audio/xapu_abi.h"

#include "opus_celt.h"
#include "opus_packet.h"
#include "xma2_decoder.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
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

bool RangesOverlap(const void* a, size_t a_bytes, const void* b, size_t b_bytes) {
    if (a == nullptr || b == nullptr || a_bytes == 0 || b_bytes == 0) return false;
    const uintptr_t a0 = reinterpret_cast<uintptr_t>(a);
    const uintptr_t b0 = reinterpret_cast<uintptr_t>(b);
    const uintptr_t a1 = a0 + a_bytes;
    const uintptr_t b1 = b0 + b_bytes;
    if (a1 < a0 || b1 < b0) return true;
    return a0 < b1 && b0 < a1;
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
                ok = decoder->DecodeFrame(range, frame_samples, destination, frame_samples);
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
    info->Channels = ChannelsOf(packet);
    // Strict overlapping-buffer rejection: the packet bytes and the PCM the
    // decoder writes must not share memory, or the output write corrupts the
    // packet the range decoder is still reading.
    if (pcm != nullptr &&
        RangesOverlap(data, size, pcm, static_cast<size_t>(pcm_capacity_frames) * info->Channels *
                                             sizeof(float))) {
        info->Status = XAPU_STATUS_INVALID_PACKET;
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
    if (command.OutputBuffer != nullptr && command.OutputSize > 0 &&
        RangesOverlap(command.InputBuffer, command.InputSize, command.OutputBuffer, command.OutputSize)) {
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

// One result slot of the lock-free queue. `sequence` is the slot's own state:
// equal to the slot's global position when the producer may write it (empty),
// and position + 1 once the result is published for the consumer. A slot's
// state is the only thing touched, so a producer and a consumer never take a
// lock on each other's path.
struct XapuResultSlot {
    std::atomic<uint64_t> sequence{0};
    XAPU_RESULT result{};
};

struct XAPU_CONNECTION {
    // Guards the per-stream decoder table and serialises a stream's decode; the
    // result slots themselves are lock-free.
    std::mutex mutex;
    uint32_t max_commands = 256;
    uint32_t slot_capacity = 64;
    uint32_t slot_mask = 63;
    std::unique_ptr<XapuResultSlot[]> slots;
    std::atomic<uint64_t> enqueue_pos{0};
    std::atomic<uint64_t> dequeue_pos{0};
    // One spectral decoder per stream: an Opus stream's consecutive packets share
    // the previous frame's band envelope and the overlap of its transform, and a
    // second stream's packets must not touch them.
    std::map<uint32_t, std::unique_ptr<blackwall::audio::opus::CeltDecoder>> opus_streams;

    explicit XAPU_CONNECTION(uint32_t capacity) {
        uint32_t cap = 1024;
        while (cap < capacity && cap < (1u << 20)) cap <<= 1;
        slot_capacity = cap;
        slot_mask = cap - 1;
        slots.reset(new (std::nothrow) XapuResultSlot[cap]);
        if (slots) {
            for (uint32_t i = 0; i < cap; ++i) {
                slots[i].sequence.store(i, std::memory_order_relaxed);
            }
        }
    }
};

// Number of results that are published and ready to dequeue, counted from the
// slot sequences themselves. Walking from the head stops at the first slot not
// yet published, so the count can never report a result ahead of an unpublished
// head slot the way a separate counter pair could. A pop racing the snapshot
// only makes the count smaller, never larger.
uint32_t ResultCount(const XAPU_CONNECTION* connection) {
    if (!connection->slots) return 0;
    uint64_t pos = connection->dequeue_pos.load(std::memory_order_acquire);
    const uint64_t reserved = connection->enqueue_pos.load(std::memory_order_acquire);
    uint32_t ready = 0;
    while (pos < reserved) {
        const XapuResultSlot& slot = connection->slots[pos & connection->slot_mask];
        if (slot.sequence.load(std::memory_order_acquire) != pos + 1) break;
        ++pos;
        ++ready;
    }
    return ready;
}

// Reserves the next result position without waiting. Returns false when the
// ring is full, so an enqueue fails fast instead of blocking the calling thread
// on a consumer that is not draining results.
bool TryReserveSlot(XAPU_CONNECTION* connection, uint64_t* out_pos, XapuResultSlot** out_slot) {
    if (!connection->slots) return false;
    uint64_t pos = connection->enqueue_pos.load(std::memory_order_relaxed);
    for (;;) {
        XapuResultSlot* slot = &connection->slots[pos & connection->slot_mask];
        const uint64_t seq = slot->sequence.load(std::memory_order_acquire);
        const int64_t diff = static_cast<int64_t>(seq) - static_cast<int64_t>(pos);
        if (diff == 0) {
            if (connection->enqueue_pos.compare_exchange_weak(pos, pos + 1,
                                                              std::memory_order_relaxed)) {
                *out_pos = pos;
                *out_slot = slot;
                return true;
            }
        } else if (diff < 0) {
            return false;  // the bounded ring is full
        } else {
            pos = connection->enqueue_pos.load(std::memory_order_relaxed);
        }
    }
}

void PublishResult(XapuResultSlot* slot, uint64_t pos, const XAPU_RESULT& result) {
    slot->result = result;
    slot->sequence.store(pos + 1, std::memory_order_release);
}

bool PopResult(XAPU_CONNECTION* connection, XAPU_RESULT* out) {
    if (!connection->slots) return false;
    uint64_t pos = connection->dequeue_pos.load(std::memory_order_relaxed);
    for (;;) {
        XapuResultSlot* slot = &connection->slots[pos & connection->slot_mask];
        const uint64_t seq = slot->sequence.load(std::memory_order_acquire);
        const int64_t diff = static_cast<int64_t>(seq) - static_cast<int64_t>(pos + 1);
        if (diff == 0) {
            if (connection->dequeue_pos.compare_exchange_weak(pos, pos + 1,
                                                              std::memory_order_relaxed)) {
                *out = slot->result;
                slot->sequence.store(pos + connection->slot_capacity, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            pos = connection->dequeue_pos.load(std::memory_order_relaxed);
        }
    }
}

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
    uint32_t requested = 256;
    if (input && input->MaxPendingCommands > 0) requested = input->MaxPendingCommands;
    auto* conn = new (std::nothrow) XAPU_CONNECTION(requested);
    if (!conn || !conn->slots) {
        delete conn;
        return static_cast<int32_t>(0x8007000Eu);
    }
    conn->max_commands = requested;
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
    // Take a result slot before doing the work: a full queue fails fast without
    // touching the caller's output buffer, and the reserved position is what
    // the result is published under when the command finishes.
    uint64_t result_pos = 0;
    XapuResultSlot* result_slot = nullptr;
    if (!TryReserveSlot(handle, &result_pos, &result_slot)) {
        if (out_total) *out_total = ResultCount(handle);
        return kE_OUTOFMEMORY;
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
            {
                // The stream's decoder is stateful (overlap and envelope carry
                // between packets), so the stream lock is held across the decode
                // itself and two commands on the same stream cannot race it.
                std::lock_guard<std::mutex> stream_lock(handle->mutex);
                blackwall::audio::opus::CeltDecoder* stream_decoder =
                    StreamDecoder(handle, command->StreamId, channels);
                res.Status = DecodeOpusInto(static_cast<const uint8_t*>(command->InputBuffer),
                                            command->InputSize, static_cast<float*>(command->OutputBuffer),
                                            capacity_frames, &info, stream_decoder);
            }
            res.BytesWritten = static_cast<uint32_t>(
                std::min<size_t>(command->OutputSize, static_cast<size_t>(info.Samples) * info.Channels *
                                                          sizeof(float)));
            break;
        }
        case XAPU_COMMAND_DECODE_XMA2: {
            const uint32_t channels = command->Flags & 0xFFFFu;
            res.Status = DecodeXma2Command(*command, channels == 0 ? 2u : channels);
            // A decode that failed wrote nothing into the caller's buffer, so
            // the result reports zero bytes written instead of claiming the
            // whole output buffer was filled with audio.
            const bool filled = res.Status == XAPU_STATUS_OK ||
                                res.Status == XAPU_STATUS_BUFFER_TOO_SMALL;
            res.BytesWritten = filled ? command->OutputSize : 0u;
            break;
        }
        case XAPU_COMMAND_PCM_COPY: {
            if (command->OutputBuffer && command->OutputSize > 0) {
                const uint32_t bytes =
                    command->InputBuffer ? std::min(command->OutputSize, command->InputSize) : 0u;
                // Strict overlapping-buffer rejection: the APU's copy path does
                // not accept a source that overlaps its own destination.
                if (command->InputBuffer &&
                    RangesOverlap(command->InputBuffer, command->InputSize, command->OutputBuffer,
                                  command->OutputSize)) {
                    res.Status = XAPU_STATUS_INVALID_PACKET;
                    break;
                }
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

    PublishResult(result_slot, result_pos, res);
    if (out_total) {
        *out_total = ResultCount(handle);
    }
    return 0;
}

int32_t BLACKWALL_XAPU_CALL XApuDequeueResult(
    XAPU_CONNECTION_HANDLE handle,
    XAPU_RESULT* out_result) {
    if (!handle || !out_result) {
        return static_cast<int32_t>(0x80070057u);
    }
    if (!PopResult(handle, out_result)) {
        return 1;  // S_FALSE (no pending result)
    }
    return 0;
}

uint32_t BLACKWALL_XAPU_CALL XApuGetResultCount(
    XAPU_CONNECTION_HANDLE handle,
    uint32_t* out_total) {
    if (!handle) {
        if (out_total) *out_total = 0;
        return 0;
    }
    const uint32_t n = ResultCount(handle);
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
