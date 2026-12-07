// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Opus packet layer for the xapu.dll hardware audio decoder queue: the TOC byte,
// the frame packing of all four frame count codes (1 frame, 2 equal frames,
// 2 explicit frames, 1..48 frames with VBR/CBR flags and padding), DTX frames
// and the 48 kHz sample accounting. This is the part of RFC 6716 section 3 that
// tells the decoder what the packet contains; the spectral band decode that
// follows it is not part of this file.
//
// Reference: RFC 6716, "Definition of the Opus Audio Codec", sections 3.1 (TOC
// byte), 3.2 (frame packing) and 3.3 (frame length coding).

#pragma once

#include <cstdint>

namespace blackwall::audio::opus {

enum class Mode : uint32_t { Silk = 0, Hybrid = 1, Celt = 2 };
enum class Bandwidth : uint32_t {
    Narrowband = 0,
    Mediumband = 1,
    Wideband = 2,
    SuperWideband = 3,
    Fullband = 4,
};

// Opus always decodes to 48 kHz here; the bandwidth says how much of that
// spectrum carries signal.
inline constexpr uint32_t kOutputSampleRate = 48000;
inline constexpr uint32_t kMaxFrames = 48;

struct Config {
    uint32_t toc_config = 0;  // 0..31, the TOC byte's top five bits
    Mode mode = Mode::Silk;
    Bandwidth bandwidth = Bandwidth::Narrowband;
    uint32_t frame_us = 0;            // 2500, 5000, 10000, 20000, 40000 or 60000
    uint32_t samples_per_frame = 0;   // at 48 kHz
};

struct Frame {
    const uint8_t* data = nullptr;  // null with size 0 for a DTX frame
    uint32_t size = 0;
};

struct Packet {
    Config config;
    bool stereo = false;
    uint32_t frame_count = 0;
    uint32_t padding = 0;   // padding bytes the packet removed from the payload
    bool vbr = false;
    uint32_t samples = 0;   // per channel at 48 kHz
    Frame frames[kMaxFrames];
};

enum class ParseResult : uint32_t {
    Ok = 0,
    Empty = 1,           // no bytes at all: nothing to decode
    Truncated = 2,       // a length or padding byte ran past the packet
    InvalidLength = 3,   // frame lengths do not add up to the payload
    InvalidFrameCount = 4,
};

// Maps the TOC byte's config field onto the mode, bandwidth and frame size of
// RFC 6716 table 2.
void DecodeConfig(uint32_t toc_config, Config* config);

// Parses one Opus packet. On failure `out` holds whatever was decoded so far and
// callers must not use it.
ParseResult ParsePacket(const uint8_t* data, uint32_t size, Packet* out);

const char* ToString(ParseResult result);
const char* ToString(Mode mode);
const char* ToString(Bandwidth bandwidth);

}  // namespace blackwall::audio::opus
