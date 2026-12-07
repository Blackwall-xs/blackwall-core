// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "opus_packet.h"

namespace blackwall::audio::opus {
namespace {

// RFC 6716 table 2: config field -> (mode, bandwidth, frame duration in us).
struct ConfigEntry {
    Mode mode;
    Bandwidth bandwidth;
    uint32_t frame_us;
};

constexpr ConfigEntry kConfigs[32] = {
    // 0..11: SILK only, 10/20/40/60 ms, narrow / medium / wide band.
    {Mode::Silk, Bandwidth::Narrowband, 10000},  {Mode::Silk, Bandwidth::Narrowband, 20000},
    {Mode::Silk, Bandwidth::Narrowband, 40000},  {Mode::Silk, Bandwidth::Narrowband, 60000},
    {Mode::Silk, Bandwidth::Mediumband, 10000},  {Mode::Silk, Bandwidth::Mediumband, 20000},
    {Mode::Silk, Bandwidth::Mediumband, 40000},  {Mode::Silk, Bandwidth::Mediumband, 60000},
    {Mode::Silk, Bandwidth::Wideband, 10000},    {Mode::Silk, Bandwidth::Wideband, 20000},
    {Mode::Silk, Bandwidth::Wideband, 40000},    {Mode::Silk, Bandwidth::Wideband, 60000},
    // 12..15: hybrid, 10/20 ms, super-wide / full band.
    {Mode::Hybrid, Bandwidth::SuperWideband, 10000}, {Mode::Hybrid, Bandwidth::SuperWideband, 20000},
    {Mode::Hybrid, Bandwidth::Fullband, 10000},      {Mode::Hybrid, Bandwidth::Fullband, 20000},
    // 16..31: CELT only, 2.5/5/10/20 ms.
    {Mode::Celt, Bandwidth::Narrowband, 2500},    {Mode::Celt, Bandwidth::Narrowband, 5000},
    {Mode::Celt, Bandwidth::Narrowband, 10000},   {Mode::Celt, Bandwidth::Narrowband, 20000},
    {Mode::Celt, Bandwidth::Wideband, 2500},      {Mode::Celt, Bandwidth::Wideband, 5000},
    {Mode::Celt, Bandwidth::Wideband, 10000},     {Mode::Celt, Bandwidth::Wideband, 20000},
    {Mode::Celt, Bandwidth::SuperWideband, 2500}, {Mode::Celt, Bandwidth::SuperWideband, 5000},
    {Mode::Celt, Bandwidth::SuperWideband, 10000}, {Mode::Celt, Bandwidth::SuperWideband, 20000},
    {Mode::Celt, Bandwidth::Fullband, 2500},      {Mode::Celt, Bandwidth::Fullband, 5000},
    {Mode::Celt, Bandwidth::Fullband, 10000},     {Mode::Celt, Bandwidth::Fullband, 20000},
};

constexpr uint32_t kPaddingLongByte = 255;
constexpr uint32_t kPaddingLongStep = 254;
constexpr uint32_t kFrameLengthSmallMax = 252;

// RFC 6716 section 3.2.2: a frame length below 252 fits in one byte, a longer one
// continues into a second byte in four byte steps.
uint32_t ReadFrameLength(const uint8_t* data, uint32_t available, uint32_t* length, uint32_t* consumed) {
    if (available < 1) return 0;
    const uint32_t first = data[0];
    if (first < kFrameLengthSmallMax) {
        *length = first;
        *consumed = 1;
        return 1;
    }
    if (available < 2) return 0;
    *length = first + (static_cast<uint32_t>(data[1]) << 2);
    *consumed = 2;
    return 1;
}

}  // namespace

void DecodeConfig(uint32_t toc_config, Config* config) {
    if (config == nullptr) return;
    const uint32_t index = toc_config & 31u;
    const ConfigEntry& entry = kConfigs[index];
    config->toc_config = index;
    config->mode = entry.mode;
    config->bandwidth = entry.bandwidth;
    config->frame_us = entry.frame_us;
    config->samples_per_frame = kOutputSampleRate * entry.frame_us / 1000000u;
}

ParseResult ParsePacket(const uint8_t* data, uint32_t size, Packet* out) {
    if (out == nullptr) return ParseResult::Empty;
    *out = Packet{};
    if (data == nullptr || size == 0) return ParseResult::Empty;

    const uint8_t toc = data[0];
    DecodeConfig(toc >> 3, &out->config);
    out->stereo = (toc & 0x04u) != 0;
    const uint32_t code = toc & 0x03u;

    uint32_t pos = 1;
    uint32_t frame_count = 0;
    uint32_t vbr = 0;
    uint32_t padding = 0;

    if (code == 0) {
        // One frame that takes the rest of the packet. An empty one is a DTX
        // frame the decoder renders as silence.
        frame_count = 1;
        out->frames[0].data = data + pos;
        out->frames[0].size = size - pos;
    } else if (code == 1) {
        // Two frames of the same size.
        const uint32_t payload = size - pos;
        if ((payload & 1u) != 0) return ParseResult::InvalidLength;
        frame_count = 2;
        out->frames[0] = Frame{data + pos, payload / 2};
        out->frames[1] = Frame{data + pos + payload / 2, payload / 2};
    } else if (code == 2) {
        // Two frames, the first one's length written out.
        uint32_t length = 0;
        uint32_t consumed = 0;
        if (!ReadFrameLength(data + pos, size - pos, &length, &consumed)) return ParseResult::Truncated;
        pos += consumed;
        const uint32_t payload = size - pos;
        if (length > payload) return ParseResult::InvalidLength;
        frame_count = 2;
        out->frames[0] = Frame{data + pos, length};
        out->frames[1] = Frame{data + pos + length, payload - length};
    } else {
        // Arbitrary frame count with a flags byte.
        if (size - pos < 1) return ParseResult::Truncated;
        const uint8_t flags = data[pos++];
        vbr = (flags & 0x80u) != 0 ? 1u : 0u;
        const bool has_padding = (flags & 0x40u) != 0;
        frame_count = flags & 0x3Fu;
        if (frame_count == 0 || frame_count > kMaxFrames) return ParseResult::InvalidFrameCount;

        if (has_padding) {
            // Padding runs: every 255 byte adds 254 and continues, the final
            // byte (0..254) adds its value and ends the run.
            uint32_t length = 0;
            for (;;) {
                if (pos >= size) return ParseResult::Truncated;
                const uint32_t byte = data[pos++];
                if (byte == kPaddingLongByte) {
                    length += kPaddingLongStep;
                } else {
                    length += byte;
                    break;
                }
            }
            padding = length;
        }
        uint32_t payload = size - pos;
        if (padding > payload) return ParseResult::InvalidLength;
        payload -= padding;

        if (vbr) {
            uint32_t lengths[kMaxFrames]{};
            uint32_t offset = 0;
            uint32_t total = 0;
            for (uint32_t i = 0; i + 1 < frame_count; ++i) {
                uint32_t length = 0;
                uint32_t consumed = 0;
                if (offset > payload ||
                    !ReadFrameLength(data + pos + offset, payload - offset, &length, &consumed)) {
                    return ParseResult::Truncated;
                }
                offset += consumed;
                lengths[i] = length;
                total += length;
            }
            if (offset > payload || total > payload - offset) return ParseResult::InvalidLength;
            const uint32_t base = pos + offset;
            uint32_t cursor = 0;
            for (uint32_t i = 0; i + 1 < frame_count; ++i) {
                out->frames[i] = Frame{data + base + cursor, lengths[i]};
                cursor += lengths[i];
            }
            out->frames[frame_count - 1] = Frame{data + base + cursor, payload - offset - cursor};
        } else {
            if (payload % frame_count != 0) return ParseResult::InvalidLength;
            const uint32_t each = payload / frame_count;
            for (uint32_t i = 0; i < frame_count; ++i) {
                out->frames[i] = Frame{data + pos + i * each, each};
            }
        }
    }

    if (frame_count > kMaxFrames) return ParseResult::InvalidFrameCount;
    out->frame_count = frame_count;
    out->vbr = vbr != 0;
    out->padding = padding;
    out->samples = frame_count * out->config.samples_per_frame;
    return ParseResult::Ok;
}

const char* ToString(ParseResult result) {
    switch (result) {
        case ParseResult::Ok: return "ok";
        case ParseResult::Empty: return "empty packet";
        case ParseResult::Truncated: return "truncated packet";
        case ParseResult::InvalidLength: return "frame lengths do not match the payload";
        case ParseResult::InvalidFrameCount: return "invalid frame count";
    }
    return "unknown";
}

const char* ToString(Mode mode) {
    switch (mode) {
        case Mode::Silk: return "SILK";
        case Mode::Hybrid: return "hybrid";
        case Mode::Celt: return "CELT";
    }
    return "unknown";
}

const char* ToString(Bandwidth bandwidth) {
    switch (bandwidth) {
        case Bandwidth::Narrowband: return "narrowband";
        case Bandwidth::Mediumband: return "mediumband";
        case Bandwidth::Wideband: return "wideband";
        case Bandwidth::SuperWideband: return "super-wideband";
        case Bandwidth::Fullband: return "fullband";
    }
    return "unknown";
}

}  // namespace blackwall::audio::opus
