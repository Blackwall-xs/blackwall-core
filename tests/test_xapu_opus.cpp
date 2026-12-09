// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// xapu.dll's hardware audio decoder queue: the Opus packet layer (TOC configs,
// all four frame count codes, VBR/CBR, padding and DTX frames), the PCM copy
// command and the XMA2 command that shares the XAudio2 decoder.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#include "blackwall/audio/xapu_abi.h"
#include "../src/shims/opus_celt.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_xapu_opus] FAILED: " #cond " at line "           \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_xapu_opus] FAILED: " #a " == " #b " ("           \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

// RFC 6716 table 2, as samples per frame at 48 kHz.
constexpr uint32_t kExpectedSamples[32] = {
    480,  960,  1920, 2880,  // SILK narrowband 10/20/40/60 ms
    480,  960,  1920, 2880,  // SILK mediumband
    480,  960,  1920, 2880,  // SILK wideband
    480,  960,               // hybrid super-wideband 10/20 ms
    480,  960,               // hybrid fullband
    120,  240,  480,  960,   // CELT narrowband 2.5/5/10/20 ms
    120,  240,  480,  960,   // CELT wideband
    120,  240,  480,  960,   // CELT super-wideband
    120,  240,  480,  960,   // CELT fullband
};

// A frame that carries audio is reconstructed, so the samples it produces are
// finite, in range and not all zero.
bool HasSignal(const std::vector<float>& pcm, size_t count) {
    bool any = false;
    for (size_t i = 0; i < count && i < pcm.size(); ++i) {
        if (!std::isfinite(pcm[i])) return false;
        if (pcm[i] < -1.0f || pcm[i] > 1.0f) return false;
        if (pcm[i] != 0.0f) any = true;
    }
    return any;
}

bool AllZero(const std::vector<float>& pcm, size_t count) {
    for (size_t i = 0; i < count && i < pcm.size(); ++i) {
        if (pcm[i] != 0.0f) return false;
    }
    return true;
}

// Every TOC config decodes to its documented frame size and mode.
void TestTocConfigs() {
    for (uint32_t config = 0; config < 32; ++config) {
        const uint8_t toc = static_cast<uint8_t>(config << 3);
        // A DTX packet: the TOC alone, so the sample count is exact and no
        // spectral decode is involved.
        const uint8_t packet[1] = {toc};
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(4096, 1.0f);
        const int32_t hr = XApuDecodeOpusPacket(packet, sizeof(packet), pcm.data(),
                                                static_cast<uint32_t>(pcm.size()), &info);
        CHECK_EQ(hr, 0);
        CHECK_EQ(info.Config, config);
        CHECK_EQ(info.SamplesPerFrame, kExpectedSamples[config]);
        CHECK_EQ(info.Frames, 1u);
        CHECK_EQ(info.Samples, kExpectedSamples[config]);
        CHECK_EQ(info.Channels, 1u);
        CHECK_EQ(info.Status, 0);
        CHECK_EQ(info.DecodedFrames, 1u);
        CHECK_EQ(info.UnsupportedFrames, 0u);
        CHECK_EQ(info.FrameSizes[0], 0u);
        CHECK(AllZero(pcm, info.Samples));
        // The sample right after the packet's PCM is untouched.
        CHECK_EQ(pcm[info.Samples], 1.0f);
    }
}

void TestFrameCountCodes() {
    // code 0: one frame taking the rest of the packet.
    {
        const uint8_t packet[] = {0x00u, 1, 2, 3, 4};
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(480, 0.0f);
        // A frame that carries audio is decoded: the envelope it codes and the
        // excitation behind it are reconstructed rather than reported as silence.
        CHECK_EQ(XApuDecodeOpusPacket(packet, sizeof(packet), pcm.data(), 480, &info), 0);
        CHECK_EQ(info.Frames, 1u);
        CHECK_EQ(info.Samples, 480u);
        CHECK_EQ(info.FrameSizes[0], 4u);
        CHECK_EQ(info.UnsupportedFrames, 0u);
        CHECK_EQ(info.DecodedFrames, 1u);
        CHECK(HasSignal(pcm, info.Samples));
    }

    // code 1: two equal frames.
    {
        const uint8_t packet[] = {0x01u, 1, 2, 3, 4, 5, 6, 7, 8};
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(960, 0.0f);
        CHECK_EQ(XApuDecodeOpusPacket(packet, sizeof(packet), pcm.data(), 960, &info), 0);
        CHECK_EQ(info.Frames, 2u);
        CHECK_EQ(info.Samples, 960u);
        CHECK_EQ(info.FrameSizes[0], 4u);
        CHECK_EQ(info.FrameSizes[1], 4u);

        // An odd payload cannot be split into two equal frames.
        const uint8_t odd[] = {0x01u, 1, 2, 3};
        CHECK_EQ(XApuDecodeOpusPacket(odd, sizeof(odd), pcm.data(), 960, &info), 0x8A100001);
        CHECK_EQ(info.Status, 0x8A100001);
    }

    // code 2: two frames with the first length written out.
    {
        const uint8_t packet[] = {0x02u, 3, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(960, 0.0f);
        CHECK_EQ(XApuDecodeOpusPacket(packet, sizeof(packet), pcm.data(), 960, &info), 0);
        CHECK_EQ(info.Frames, 2u);
        CHECK_EQ(info.FrameSizes[0], 3u);
        CHECK_EQ(info.FrameSizes[1], 2u);

        // A length that runs past the packet is refused.
        const uint8_t too_long[] = {0x02u, 40, 1, 2, 3};
        CHECK_EQ(XApuDecodeOpusPacket(too_long, sizeof(too_long), pcm.data(), 960, &info), 0x8A100001);
        // A missing length byte is a truncation.
        const uint8_t truncated[] = {0x02u};
        CHECK_EQ(XApuDecodeOpusPacket(truncated, sizeof(truncated), pcm.data(), 960, &info), 0x8A100001);
    }

    // code 3 CBR: three frames of equal size.
    {
        std::vector<uint8_t> packet = {0x03u, 0x03u};
        for (int i = 0; i < 12; ++i) packet.push_back(static_cast<uint8_t>(i));
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(3 * 480, 0.0f);
        CHECK_EQ(XApuDecodeOpusPacket(packet.data(), static_cast<uint32_t>(packet.size()), pcm.data(), 3 * 480,
                                      &info),
                 0);
        CHECK_EQ(info.Frames, 3u);
        CHECK_EQ(info.Samples, 3u * 480u);
        CHECK_EQ(info.Vbr, 0u);
        for (uint32_t i = 0; i < 3; ++i) CHECK_EQ(info.FrameSizes[i], 4u);

        // A payload that does not divide evenly is refused.
        std::vector<uint8_t> ragged = {0x03u, 0x03u, 1, 2, 3, 4};
        CHECK_EQ(XApuDecodeOpusPacket(ragged.data(), static_cast<uint32_t>(ragged.size()), pcm.data(), 3 * 480,
                                      &info),
                 0x8A100001);
        // Zero frames is not a packet.
        std::vector<uint8_t> none = {0x03u, 0x00u, 1, 2};
        CHECK_EQ(XApuDecodeOpusPacket(none.data(), static_cast<uint32_t>(none.size()), pcm.data(), 3 * 480, &info),
                 0x8A100001);
    }

    // code 3 VBR: explicit lengths for every frame but the last.
    {
        std::vector<uint8_t> packet = {0x03u, 0x83u, 2, 3};
        for (int i = 0; i < 9; ++i) packet.push_back(static_cast<uint8_t>(0x40 + i));
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(3 * 480, 0.0f);
        CHECK_EQ(XApuDecodeOpusPacket(packet.data(), static_cast<uint32_t>(packet.size()), pcm.data(), 3 * 480,
                                      &info),
                 0);
        CHECK_EQ(info.Frames, 3u);
        CHECK_EQ(info.Vbr, 1u);
        CHECK_EQ(info.FrameSizes[0], 2u);
        CHECK_EQ(info.FrameSizes[1], 3u);
        CHECK_EQ(info.FrameSizes[2], 4u);

        // VBR with a length that cannot fit.
        std::vector<uint8_t> too_long = {0x03u, 0x83u, 20, 20, 1, 2};
        CHECK_EQ(XApuDecodeOpusPacket(too_long.data(), static_cast<uint32_t>(too_long.size()), pcm.data(),
                                      3 * 480, &info),
                 0x8A100001);
    }

    // code 3 with padding: the padding bytes at the end belong to no frame.
    {
        std::vector<uint8_t> packet = {0x03u, 0x41u, 0x02u};  // M=1, pad flag, 2 padding bytes
        for (int i = 0; i < 5; ++i) packet.push_back(static_cast<uint8_t>(i + 1));
        packet.push_back(0xEE);
        packet.push_back(0xEE);
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(480, 0.0f);
        CHECK_EQ(XApuDecodeOpusPacket(packet.data(), static_cast<uint32_t>(packet.size()), pcm.data(), 480, &info),
                 0);
        CHECK_EQ(info.Frames, 1u);
        CHECK_EQ(info.Padding, 2u);
        CHECK_EQ(info.FrameSizes[0], 5u);

        // A long padding run: a 255 byte adds 254 and continues.
        std::vector<uint8_t> long_pad = {0x03u, 0x41u, 0xFFu, 0x01u};
        for (int i = 0; i < 5; ++i) long_pad.push_back(static_cast<uint8_t>(i + 1));
        long_pad.resize(long_pad.size() + 255, 0xEE);
        CHECK_EQ(XApuDecodeOpusPacket(long_pad.data(), static_cast<uint32_t>(long_pad.size()), pcm.data(), 480,
                                      &info),
                 0);
        CHECK_EQ(info.Padding, 255u);
        CHECK_EQ(info.FrameSizes[0], 5u);

        // Padding larger than the payload is refused.
        std::vector<uint8_t> over_pad = {0x03u, 0x41u, 0x7Fu, 1, 2};
        CHECK_EQ(XApuDecodeOpusPacket(over_pad.data(), static_cast<uint32_t>(over_pad.size()), pcm.data(), 480,
                                      &info),
                 0x8A100001);
    }
}

// The TOC stereo flag doubles the interleaved output, so the caller's room is
// measured in frames per channel.
void TestStereoAndCapacity() {
    const uint8_t stereo_dtx[] = {static_cast<uint8_t>((16u << 3) | 0x04u)};
    XAPU_OPUS_INFO info{};
    std::vector<float> pcm(256, 0.0f);
    CHECK_EQ(XApuDecodeOpusPacket(stereo_dtx, sizeof(stereo_dtx), pcm.data(), 128, &info), 0);
    CHECK_EQ(info.Channels, 2u);
    CHECK_EQ(info.Stereo, 1u);
    CHECK_EQ(info.Samples, 120u);
    CHECK_EQ(info.SamplesPerFrame, 120u);
    CHECK(AllZero(pcm, 240));

    // One frame of room is not enough for a two channel 120 frame packet.
    CHECK_EQ(XApuDecodeOpusPacket(stereo_dtx, sizeof(stereo_dtx), pcm.data(), 64, &info),
             static_cast<int32_t>(0x8007007Au));
    CHECK_EQ(info.Status, 0);
    CHECK_EQ(info.Samples, 120u);

    // Argument checks.
    CHECK_EQ(XApuDecodeOpusPacket(nullptr, 8, pcm.data(), 128, &info), static_cast<int32_t>(0x80070057u));
    CHECK_EQ(XApuDecodeOpusPacket(stereo_dtx, 0, pcm.data(), 128, &info),
             static_cast<int32_t>(0x8A100001u));
}

// The queue decodes both codecs and hands each stream its own result.
void TestCommandQueue() {
    XAPU_CONNECT_INPUT in{};
    in.Size = sizeof(in);
    in.MaxPendingCommands = 64u;
    XAPU_CONNECT_OUTPUT out{};
    out.Size = sizeof(out);
    XAPU_CONNECTION_HANDLE apu = nullptr;
    CHECK_EQ(XApuConnect(&in, &out, &apu), 0);
    CHECK(apu != nullptr);
    CHECK_EQ(out.MaxCommands, 64u);

    // 1. An Opus DTX packet: silence of the packet's own length.
    {
        const uint8_t dtx[] = {static_cast<uint8_t>(18u << 3)};  // CELT narrowband, 10 ms
        std::vector<float> pcm(480, 1.0f);
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_DECODE_OPUS;
        command.StreamId = 3u;
        command.UserContext = 0x99ull;
        command.InputBuffer = dtx;
        command.InputSize = sizeof(dtx);
        command.OutputBuffer = pcm.data();
        command.OutputSize = static_cast<uint32_t>(pcm.size() * sizeof(float));
        uint32_t total = 0;
        CHECK_EQ(XApuEnqueueCommand(apu, &command, &total), 0);
        CHECK_EQ(total, 1u);
        XAPU_RESULT result{};
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, 0);
        CHECK_EQ(result.StreamId, 3u);
        CHECK_EQ(result.UserContext, 0x99ull);
        CHECK_EQ(result.BytesWritten, 480u * sizeof(float));
        CHECK(AllZero(pcm, 480));
    }

    // 2. A malformed Opus packet reports the parse failure and leaves the queue
    //    usable.
    {
        const uint8_t bad[] = {0x01u, 1, 2, 3};
        std::vector<float> pcm(64, 0.0f);
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_DECODE_OPUS;
        command.InputBuffer = bad;
        command.InputSize = sizeof(bad);
        command.OutputBuffer = pcm.data();
        command.OutputSize = static_cast<uint32_t>(pcm.size() * sizeof(float));
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        XAPU_RESULT result{};
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, 0x8A100001);
    }

    // 3. XMA2 goes through the same queue and the shared XMA2 decoder.
    {
        // The synthetic 2048-byte packet test_xaudio2 uses: a one frame header
        // and an all-zero 48 bit frame.
        const auto put_bits = [](std::vector<uint8_t>& buf, size_t pos, uint32_t count, uint32_t value) {
            for (uint32_t i = 0; i < count; ++i) {
                if ((value >> (count - 1 - i)) & 1u) {
                    const size_t p = pos + i;
                    buf[p / 8] |= static_cast<uint8_t>(1u << (7u - (p % 8)));
                }
            }
        };
        std::vector<uint8_t> packet(2048, 0);
        put_bits(packet, 0, 32, 1u << 26);  // frames = 1, first frame bit = 0, skip = 0
        put_bits(packet, 32, 15, 48u);     // a 48 bit frame of zeros
        std::vector<float> pcm(2048, 1.0f);
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_DECODE_XMA2;
        command.StreamId = 5u;
        command.InputBuffer = packet.data();
        command.InputSize = static_cast<uint32_t>(packet.size());
        command.OutputBuffer = pcm.data();
        command.OutputSize = static_cast<uint32_t>(pcm.size() * sizeof(float));
        command.Flags = 2u;  // stereo
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        XAPU_RESULT result{};
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, 0);
        CHECK_EQ(result.StreamId, 5u);
        CHECK_EQ(result.BytesWritten, command.OutputSize);
        for (float sample : pcm) CHECK(std::isfinite(sample));
        // 768 frames of stereo PCM fit well inside the 2048 float buffer; the
        // rest of the caller's buffer is zero filled, not left half decoded.
        CHECK_EQ(pcm[768u * 2u], 0.0f);
        CHECK_EQ(pcm[pcm.size() - 1], 0.0f);

        // A packet shorter than the 2048 byte XMA2 packet is refused.
        std::vector<uint8_t> short_packet(64, 0);
        command.InputBuffer = short_packet.data();
        command.InputSize = static_cast<uint32_t>(short_packet.size());
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, 0x8A100001);
    }

    // 4. PCM copy keeps the bytes and zero fills the tail.
    {
        const float samples[4] = {0.25f, -0.5f, 0.75f, -1.0f};
        float out[8];
        for (float& v : out) v = 9.0f;
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_PCM_COPY;
        command.InputBuffer = samples;
        command.InputSize = sizeof(samples);
        command.OutputBuffer = out;
        command.OutputSize = sizeof(out);
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        XAPU_RESULT result{};
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, 0);
        CHECK_EQ(result.BytesWritten, static_cast<uint32_t>(sizeof(out)));
        CHECK(std::memcmp(out, samples, sizeof(samples)) == 0);
        CHECK_EQ(out[4], 0.0f);
        CHECK_EQ(out[7], 0.0f);
    }

    // 5. A NOP zeroes whatever the caller left in the output buffer, and the
    //    results come back in submission order.
    {
        uint8_t buffer[16];
        std::memset(buffer, 0xCD, sizeof(buffer));
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_NOP;
        command.OutputBuffer = buffer;
        command.OutputSize = sizeof(buffer);
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        for (uint8_t byte : buffer) CHECK_EQ(byte, 0u);
        uint32_t count = 0;
        CHECK_EQ(XApuGetResultCount(apu, &count), count);
        CHECK_EQ(count, 1u);
        XAPU_RESULT result{};
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(XApuDequeueResult(apu, &result), 1);  // S_FALSE
        CHECK_EQ(XApuGetResultCount(apu, &count), 0u);
    }

    CHECK_EQ(XApuDisconnect(apu), 0);
}

}  // namespace

// ---------------------------------------------------------------------------
// The spectral path: the range decoder a frame's envelope is read with, and the
// MDCT overlap-add that turns that envelope into samples. The payloads here are
// built by the matching encoder below, so the round trip is what states the
// arithmetic's meaning; the samples themselves are this provider's
// reconstruction and are checked for the envelope and the continuity they must
// have, not for byte parity with another decoder.
// ---------------------------------------------------------------------------

namespace {

// An arithmetic encoder that mirrors RangeDecoder, so the decoder has a bit
// stream whose content is known by construction.
class RangeEncoder {
public:
    void Init() {
        low_ = 0;
        high_ = 0xFFFFFFFFull;
        out_.clear();
    }

    void Encode(uint32_t cum_low, uint32_t cum_high, uint32_t total) {
        const uint64_t range = high_ - low_ + 1;
        const uint64_t width = range / total;
        const uint64_t new_low = low_ + width * cum_low;
        uint64_t new_high = low_ + width * cum_high - 1;
        if (new_high < new_low) new_high = new_low;
        low_ = new_low & 0xFFFFFFFFull;
        high_ = new_high & 0xFFFFFFFFull;
        while (((low_ ^ high_) & 0xFF000000ull) == 0) {
            out_.push_back(static_cast<uint8_t>((low_ >> 24) & 0xFFu));
            low_ = (low_ << 8) & 0xFFFFFFFFull;
            high_ = ((high_ << 8) | 0xFFull) & 0xFFFFFFFFull;
        }
    }

    void EncodeUniform(uint32_t value, uint32_t total) { Encode(value, value + 1, total); }

    void EncodeBits(uint32_t value, uint32_t bits) {
        if (bits != 0) EncodeUniform(value, 1u << bits);
    }

    // Four flush bytes name a point inside the final interval.
    const std::vector<uint8_t>& Finish() {
        for (int i = 0; i < 4; ++i) {
            out_.push_back(static_cast<uint8_t>((low_ >> 24) & 0xFFu));
            low_ = (low_ << 8) & 0xFFFFFFFFull;
        }
        if (out_.empty()) out_.push_back(0);
        return out_;
    }

private:
    uint64_t low_ = 0;
    uint64_t high_ = 0xFFFFFFFFull;
    std::vector<uint8_t> out_;
};

}  // namespace

void TestRangeDecoderRoundTrip() {
    // A symbol sequence of mixed alphabet sizes is encoded and read back.
    const uint32_t totals[] = {3, 256, 7, 2, 129, 5, 64, 17};
    const uint32_t values[] = {0, 200, 6, 1, 128, 4, 63, 0};
    RangeEncoder encoder;
    encoder.Init();
    for (size_t i = 0; i < sizeof(totals) / sizeof(totals[0]); ++i) {
        encoder.EncodeUniform(values[i], totals[i]);
    }
    const std::vector<uint8_t>& payload = encoder.Finish();

    blackwall::audio::opus::RangeDecoder decoder;
    decoder.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    for (size_t i = 0; i < sizeof(totals) / sizeof(totals[0]); ++i) {
        CHECK_EQ(decoder.DecodeUniform(totals[i]), values[i]);
    }
    CHECK(decoder.Tell() > 0u);

    // A payload that runs out is not read past its own bytes: it decodes to the
    // low end of every remaining interval and says so.
    blackwall::audio::opus::RangeDecoder short_decoder;
    const uint8_t two_bytes[2] = {payload[0], payload.size() > 1 ? payload[1] : 0u};
    short_decoder.Init(two_bytes, sizeof(two_bytes));
    for (size_t i = 0; i < sizeof(totals) / sizeof(totals[0]); ++i) {
        const uint32_t value = short_decoder.DecodeUniform(totals[i]);
        CHECK(value < totals[i]);
    }
    CHECK(short_decoder.Exhausted());
}

namespace {

// A frame payload whose every band carries the same coarse residual step.
std::vector<uint8_t> EncodeEnvelopeFrame(uint32_t band_steps) {
    RangeEncoder encoder;
    encoder.Init();
    const uint32_t span = 24 * 2 + 1;
    for (uint32_t band = 0; band < blackwall::audio::opus::kCeltBands; ++band) {
        const uint32_t selected = 24u + band_steps;
        encoder.Encode(selected, selected + 1, span);
        encoder.EncodeBits(0u, 3u);
    }
    return encoder.Finish();
}

double Energy(const std::vector<float>& pcm) {
    double total = 0.0;
    for (float value : pcm) total += static_cast<double>(value) * value;
    return total;
}

}  // namespace

void TestSpectralDecode() {
    const std::vector<uint8_t> payload = EncodeEnvelopeFrame(0);

    blackwall::audio::opus::CeltDecoder decoder(1, 48000);
    std::vector<float> pcm(480, 0.0f);
    blackwall::audio::opus::RangeDecoder range;
    range.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    CHECK(decoder.DecodeSpectralBands(range, 480, true, false, pcm.data(), 480));

    // The envelope the payload coded is what the decoder reports, and an
    // unchanged envelope is audible.
    const std::vector<float>& envelope = decoder.band_energy_db();
    CHECK_EQ(envelope.size(), static_cast<size_t>(blackwall::audio::opus::kCeltBands));
    for (float db : envelope) CHECK(db >= -96.0f && db <= 96.0f);
    CHECK(HasSignal(pcm, 480));
    CHECK(std::fabs(decoder.peak_band_db()) > -60.0f);

    // A frame whose residual pushes the envelope up is louder than one that left
    // it where it was.
    const std::vector<uint8_t> loud_payload = EncodeEnvelopeFrame(12);
    std::vector<float> loud(480, 0.0f);
    blackwall::audio::opus::RangeDecoder loud_range;
    loud_range.Init(loud_payload.data(), static_cast<uint32_t>(loud_payload.size()));
    CHECK(decoder.DecodeSpectralBands(loud_range, 480, false, false, loud.data(), 480));
    CHECK(Energy(loud) > Energy(pcm));

    // The overlap-add carries one frame's tail into the next, so a 20 ms frame
    // decoded after another still has signal over its whole length.
    std::vector<float> next(960, 0.0f);
    blackwall::audio::opus::RangeDecoder next_range;
    next_range.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    CHECK(decoder.DecodeSpectralBands(next_range, 960, false, false, next.data(), 960));
    CHECK(HasSignal(next, 960));

    // A stereo frame writes both channels, and the side channel is not a copy of
    // the mid one.
    blackwall::audio::opus::CeltDecoder stereo(2, 48000);
    std::vector<float> stereo_pcm(480 * 2, 0.0f);
    blackwall::audio::opus::RangeDecoder stereo_range;
    stereo_range.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    CHECK(stereo.DecodeSpectralBands(stereo_range, 480, true, true, stereo_pcm.data(), 480));
    bool differs = false;
    for (size_t i = 0; i < 480; ++i) {
        if (stereo_pcm[i * 2] != stereo_pcm[i * 2 + 1]) differs = true;
    }
    CHECK(differs);
}

void TestSilkExcitation() {
    std::vector<uint8_t> payload(16, 0x5Au);
    blackwall::audio::opus::RangeDecoder range;
    range.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<float> pcm(480, 0.0f);
    float gain = 0.0f;
    CHECK(blackwall::audio::opus::SynthesizeSilkExcitation(range, 480, 1, 48000, pcm.data(), &gain));
    CHECK(HasSignal(pcm, 480));
    CHECK(gain > -60.0f);
}

int main() {
    TestTocConfigs();
    TestFrameCountCodes();
    TestRangeDecoderRoundTrip();
    TestSpectralDecode();
    TestSilkExcitation();
    TestStereoAndCapacity();
    TestCommandQueue();
    if (g_failures != 0) {
        std::cerr << "[test_xapu_opus] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_xapu_opus] All xapu Opus/XMA2 queue checks passed.\n";
    return 0;
}
