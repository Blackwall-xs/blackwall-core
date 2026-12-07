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
        CHECK_EQ(XApuDecodeOpusPacket(packet, sizeof(packet), pcm.data(), 480, &info),
                 static_cast<int32_t>(0x8A100002u));  // UNSUPPORTED_FRAME: audio, not DTX
        CHECK_EQ(info.Frames, 1u);
        CHECK_EQ(info.Samples, 480u);
        CHECK_EQ(info.FrameSizes[0], 4u);
        CHECK_EQ(info.UnsupportedFrames, 1u);
        CHECK(AllZero(pcm, info.Samples));
    }

    // code 1: two equal frames.
    {
        const uint8_t packet[] = {0x01u, 1, 2, 3, 4, 5, 6, 7, 8};
        XAPU_OPUS_INFO info{};
        std::vector<float> pcm(960, 0.0f);
        CHECK_EQ(XApuDecodeOpusPacket(packet, sizeof(packet), pcm.data(), 960, &info), 0x8A100002);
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
        CHECK_EQ(XApuDecodeOpusPacket(packet, sizeof(packet), pcm.data(), 960, &info), 0x8A100002);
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
                 0x8A100002);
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
                 0x8A100002);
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
                 0x8A100002);
        CHECK_EQ(info.Frames, 1u);
        CHECK_EQ(info.Padding, 2u);
        CHECK_EQ(info.FrameSizes[0], 5u);

        // A long padding run: a 255 byte adds 254 and continues.
        std::vector<uint8_t> long_pad = {0x03u, 0x41u, 0xFFu, 0x01u};
        for (int i = 0; i < 5; ++i) long_pad.push_back(static_cast<uint8_t>(i + 1));
        long_pad.resize(long_pad.size() + 255, 0xEE);
        CHECK_EQ(XApuDecodeOpusPacket(long_pad.data(), static_cast<uint32_t>(long_pad.size()), pcm.data(), 480,
                                      &info),
                 0x8A100002);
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

int main() {
    TestTocConfigs();
    TestFrameCountCodes();
    TestStereoAndCapacity();
    TestCommandQueue();
    if (g_failures != 0) {
        std::cerr << "[test_xapu_opus] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_xapu_opus] All xapu Opus/XMA2 queue checks passed.\n";
    return 0;
}
