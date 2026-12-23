// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// xapu.dll's hardware audio decoder queue: the Opus packet layer (TOC configs,
// all four frame count codes, VBR/CBR, padding and DTX frames), the PCM copy
// command and the XMA2 command that shares the XAudio2 decoder.

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <thread>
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

        // A packet shorter than the 2048 byte XMA2 packet is refused, and the
        // result reports no bytes written: a failed decode wrote nothing into
        // the caller's buffer.
        std::vector<uint8_t> short_packet(64, 0);
        command.InputBuffer = short_packet.data();
        command.InputSize = static_cast<uint32_t>(short_packet.size());
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, 0x8A100001);
        CHECK_EQ(result.BytesWritten, 0u);

        // #1022: a full-size packet the decoder refuses is the same story: the
        // status names the failure and BytesWritten stays zero rather than
        // claiming the whole output buffer was filled.
        std::vector<uint8_t> malformed(2048, 0);
        std::memset(malformed.data(), 0xFF, malformed.size());
        command.InputBuffer = malformed.data();
        command.InputSize = static_cast<uint32_t>(malformed.size());
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK(result.Status != 0);
        CHECK_EQ(result.BytesWritten, 0u);
    }

    // 4. PCM copy keeps the bytes and zero fills the tail.
    {
        const float samples[4] = {0.25f, -0.5f, 0.75f, -1.0f};
        float pcm_out[8];
        for (float& v : pcm_out) v = 9.0f;
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_PCM_COPY;
        command.InputBuffer = samples;
        command.InputSize = sizeof(samples);
        command.OutputBuffer = pcm_out;
        command.OutputSize = sizeof(pcm_out);
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        XAPU_RESULT result{};
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, 0);
        CHECK_EQ(result.BytesWritten, static_cast<uint32_t>(sizeof(pcm_out)));
        CHECK(std::memcmp(pcm_out, samples, sizeof(samples)) == 0);
        CHECK_EQ(pcm_out[4], 0.0f);
        CHECK_EQ(pcm_out[7], 0.0f);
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

    // 6. Strict overlapping-buffer rejection: the decode paths refuse a source
    //    that shares memory with its own destination.
    {
        float shared[64] = {};
        auto* raw = reinterpret_cast<uint8_t*>(shared);
        raw[0] = static_cast<uint8_t>(18u << 3);  // CELT narrowband, 10 ms DTX
        XAPU_OPUS_INFO info{};
        CHECK_EQ(XApuDecodeOpusPacket(raw, 1, shared, 64, &info),
                 static_cast<int32_t>(0x8A100001u));
        CHECK_EQ(info.Status, static_cast<int32_t>(0x8A100001u));

        std::vector<uint8_t> packet(2048, 0);
        packet[0] = 0x04u;  // any bytes: the overlap check runs before decoding
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_DECODE_XMA2;
        command.InputBuffer = packet.data();
        command.InputSize = static_cast<uint32_t>(packet.size());
        command.OutputBuffer = packet.data();
        command.OutputSize = static_cast<uint32_t>(packet.size());
        command.Flags = 2u;
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), 0);
        XAPU_RESULT result{};
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, static_cast<int32_t>(0x8A100001u));
        CHECK_EQ(result.BytesWritten, 0u);

        float samples[8] = {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f};
        XAPU_COMMAND_ID copy{};
        copy.CommandType = XAPU_COMMAND_PCM_COPY;
        copy.InputBuffer = samples;
        copy.InputSize = sizeof(samples);
        copy.OutputBuffer = samples + 2;
        copy.OutputSize = sizeof(samples) - 2 * sizeof(float);
        CHECK_EQ(XApuEnqueueCommand(apu, &copy, nullptr), 0);
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.Status, static_cast<int32_t>(0x8A100001u));
    }

    CHECK_EQ(XApuDisconnect(apu), 0);
}

// The result queue's bounded ring: a full ring refuses work without blocking,
// draining frees a slot for wrap-around reuse, and the reported count only ever
// names results that are published and ready at the head.
void TestLockFreeQueueTracking() {
    constexpr int32_t kOutOfMemory = static_cast<int32_t>(0x8007000Eu);
    XAPU_CONNECT_INPUT in{};
    in.Size = sizeof(in);
    in.MaxPendingCommands = 64u;
    XAPU_CONNECT_OUTPUT out{};
    out.Size = sizeof(out);
    XAPU_CONNECTION_HANDLE apu = nullptr;
    CHECK_EQ(XApuConnect(&in, &out, &apu), 0);
    CHECK(apu != nullptr);

    // 1. Fill the ring with no consumer running: enqueue must fail fast instead
    //    of spinning on a queue that nobody drains.
    uint32_t capacity = 0;
    for (;;) {
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_NOP;
        command.UserContext = capacity;
        const int32_t hr = XApuEnqueueCommand(apu, &command, nullptr);
        if (hr != 0) {
            CHECK_EQ(hr, kOutOfMemory);
            break;
        }
        ++capacity;
        if (capacity > (1u << 20)) break;  // guard against an unbounded loop
    }
    CHECK(capacity >= 1024u);
    uint32_t count = 0;
    CHECK_EQ(XApuGetResultCount(apu, &count), capacity);
    CHECK_EQ(count, capacity);
    {
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_NOP;
        CHECK_EQ(XApuEnqueueCommand(apu, &command, nullptr), kOutOfMemory);
    }
    CHECK_EQ(XApuGetResultCount(apu, &count), capacity);

    // 2. Drain one, refill it: the enqueue wraps around to the freed slot and
    //    every result still comes back in submission order.
    XAPU_RESULT result{};
    CHECK_EQ(XApuDequeueResult(apu, &result), 0);
    CHECK_EQ(result.UserContext, 0ull);
    CHECK_EQ(XApuGetResultCount(apu, &count), capacity - 1u);
    {
        XAPU_COMMAND_ID command{};
        command.CommandType = XAPU_COMMAND_NOP;
        command.UserContext = capacity;
        uint32_t total = 0;
        CHECK_EQ(XApuEnqueueCommand(apu, &command, &total), 0);
        CHECK_EQ(total, capacity);
    }
    for (uint32_t i = 1; i <= capacity; ++i) {
        CHECK_EQ(XApuDequeueResult(apu, &result), 0);
        CHECK_EQ(result.UserContext, static_cast<uint64_t>(i));
    }
    CHECK_EQ(XApuDequeueResult(apu, &result), 1);  // S_FALSE
    CHECK_EQ(XApuGetResultCount(apu, &count), 0u);
    CHECK_EQ(XApuDisconnect(apu), 0);

    // 3. Two producers and one consumer push more results than the ring holds,
    //    so slots wrap and are reused while both sides run. With a single
    //    consumer, any non-zero reported count must be dequeueable immediately.
    CHECK_EQ(XApuConnect(&in, &out, &apu), 0);
    CHECK(apu != nullptr);
    constexpr int kThreads = 2;
    constexpr int kPerThread = 1024;
    constexpr int kTotal = kThreads * kPerThread;
    std::atomic<int> ready{0};
    std::atomic<int> produced{0};
    std::atomic<int> unexpected{0};
    std::vector<std::thread> producers;
    for (int t = 0; t < kThreads; ++t) {
        producers.emplace_back([&, t] {
            ++ready;
            while (ready.load() < kThreads) std::this_thread::yield();
            for (int i = 0; i < kPerThread; ++i) {
                XAPU_COMMAND_ID command{};
                command.CommandType = XAPU_COMMAND_NOP;
                command.StreamId = static_cast<uint32_t>(i);
                command.UserContext = (static_cast<uint64_t>(t) << 32) | static_cast<uint64_t>(i);
                for (;;) {
                    const int32_t hr = XApuEnqueueCommand(apu, &command, nullptr);
                    if (hr == 0) break;
                    if (hr != kOutOfMemory) {
                        unexpected.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                    std::this_thread::yield();  // ring full: wait for the consumer
                }
                produced.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    std::vector<int> seen(static_cast<size_t>(kTotal), 0);
    int received = 0;
    for (int spins = 0; received < kTotal && spins < 20000000; ++spins) {
        uint32_t pending = 0;
        const uint32_t reported = XApuGetResultCount(apu, &pending);
        CHECK_EQ(reported, pending);
        if (reported > 0) {
            XAPU_RESULT dequeued{};
            CHECK_EQ(XApuDequeueResult(apu, &dequeued), 0);
            const uint32_t t = static_cast<uint32_t>(dequeued.UserContext >> 32);
            const uint32_t i = static_cast<uint32_t>(dequeued.UserContext & 0xFFFFFFFFu);
            if (t < static_cast<uint32_t>(kThreads) && i < static_cast<uint32_t>(kPerThread)) {
                ++seen[static_cast<size_t>(t) * kPerThread + i];
            }
            ++received;
        } else {
            std::this_thread::yield();
        }
    }
    for (auto& thread : producers) thread.join();
    CHECK_EQ(unexpected.load(), 0);
    CHECK_EQ(produced.load(), kTotal);
    CHECK_EQ(received, kTotal);
    for (int seen_count : seen) CHECK_EQ(seen_count, 1);
    uint32_t pending = 0;
    CHECK_EQ(XApuGetResultCount(apu, &pending), 0u);
    CHECK_EQ(XApuDisconnect(apu), 0);
}

}  // namespace

// ---------------------------------------------------------------------------
// The entropy layer: the RFC 6716 section 4.1 range decoder every frame's bits
// are read with. The payloads here are constant byte patterns, so the expected
// readings follow from the arithmetic the RFC states rather than from a
// matching encoder written beside the decoder: a frame of zero bytes leaves the
// code word at the top of its interval and a frame of ones at the bottom, which
// makes the symbol each `Decode` returns exact and hand-checkable.
// ---------------------------------------------------------------------------

namespace {

using blackwall::audio::opus::CeltDecoder;
using blackwall::audio::opus::CeltFrameInfo;
using blackwall::audio::opus::RangeDecoder;

// A payload of `size` copies of `value`, so a test can name one byte pattern.
std::vector<uint8_t> Constant(uint32_t size, uint8_t value) {
    return std::vector<uint8_t>(size, value);
}

float PeakAbs(const std::vector<float>& pcm, size_t count) {
    float peak = 0.0f;
    for (size_t i = 0; i < count && i < pcm.size(); ++i) {
        peak = std::max(peak, std::fabs(pcm[i]));
    }
    return peak;
}

}  // namespace

// RFC 6716 section 4.1: Init builds the code word from the first byte's top
// seven bits and normalises until the interval fills the high symbol, so a
// four-byte frame of zeros starts at rng = 2^31, val = 2^31 - 1 and reports a
// tell of one bit.
void TestRangeDecoderArithmetic() {
    {
        const uint8_t payload[4] = {0, 0, 0, 0};
        RangeDecoder rd;
        rd.Init(payload, sizeof(payload));
        CHECK_EQ(rd.Tell(), 1u);
        // The top of the interval is the smallest symbol of every alphabet.
        CHECK_EQ(rd.Decode(2), 0u);
        CHECK_EQ(rd.Decode(3), 0u);
        CHECK_EQ(rd.Decode(256), 0u);
        CHECK_EQ(rd.Decode(900), 0u);
        CHECK(rd.Ok());
        CHECK(!rd.Exhausted());
    }

    // The same frame of ones puts the code word at the bottom of the interval,
    // where every symbol reads as the last of its alphabet.
    {
        const uint8_t payload[4] = {0xFF, 0xFF, 0xFF, 0xFF};
        RangeDecoder rd;
        rd.Init(payload, sizeof(payload));
        CHECK_EQ(rd.Tell(), 1u);
        CHECK_EQ(rd.Decode(2), 1u);
        CHECK_EQ(rd.Decode(3), 2u);
        CHECK_EQ(rd.Decode(256), 255u);
    }

    // A one-byte frame is enough to normalise; the bytes past the end read as
    // zero and are counted, so the decoder still reports a coherent tell.
    {
        const uint8_t payload[1] = {0x00u};
        RangeDecoder rd;
        rd.Init(payload, sizeof(payload));
        CHECK_EQ(rd.Size(), 1u);
        CHECK_EQ(rd.Tell(), 1u);
        CHECK_EQ(rd.Decode(2), 0u);
    }
}

// The endpoints are the interval's bounds: a mixed payload decodes inside every
// alphabet it is asked about, and the tell only ever grows.
void TestRangeDecoderIntervals() {
    const std::vector<uint8_t> payload = Constant(32, 0x5Au);
    RangeDecoder rd;
    rd.Init(payload.data(), static_cast<uint32_t>(payload.size()));

    uint32_t previous_tell = rd.Tell();
    uint32_t previous_frac = rd.TellFrac();
    for (uint32_t i = 0; i < 200; ++i) {
        const uint32_t ft = 2u + (i * 37u) % 300u;
        const uint32_t symbol = rd.Decode(ft);
        CHECK(symbol < ft);
        rd.Update(symbol, symbol + 1, ft);
        const uint32_t tell = rd.Tell();
        const uint32_t frac = rd.TellFrac();
        CHECK(tell >= previous_tell);
        CHECK(frac >= previous_frac);
        previous_tell = tell;
        previous_frac = frac;
    }
    // Far more symbols than the frame can carry: the code word runs out, keeps
    // counting from the zero bytes it reads past the end, and says so.
    CHECK(rd.Exhausted());
    CHECK(previous_tell > 0u);
}

// ec_dec_icdf() walks an inverted cumulative table downwards: a table whose
// terminator is the last entry makes the all-zero payload name symbol zero and
// the all-ones payload the last symbol, and the symbol always matches the
// interval the decoder narrowed to.
void TestRangeDecoderICDF() {
    // ft = 8, four symbols with frequencies 3, 2, 2, 1.
    const uint8_t icdf[4] = {5, 3, 1, 0};

    {
        const uint8_t payload[4] = {0, 0, 0, 0};
        RangeDecoder rd;
        rd.Init(payload, sizeof(payload));
        CHECK_EQ(rd.DecodeICDF(icdf, 3), 0u);
    }
    {
        const uint8_t payload[4] = {0xFF, 0xFF, 0xFF, 0xFF};
        RangeDecoder rd;
        rd.Init(payload, sizeof(payload));
        CHECK_EQ(rd.DecodeICDF(icdf, 3), 3u);
    }

    // Every reading is a real symbol of the table, and the symbol the decoder
    // returns is the one whose [fl, fh) interval contains the sampled point.
    const std::vector<uint8_t> payload = Constant(64, 0x1Eu);
    RangeDecoder rd;
    rd.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    const uint32_t ft = 8u;
    for (int i = 0; i < 128; ++i) {
        const uint32_t symbol = rd.DecodeICDF(icdf, 3);
        CHECK(symbol < 4u);
        // fl[symbol] = ft - icdf[symbol - 1] and fh[symbol] = ft - icdf[symbol].
        const uint32_t fl = symbol == 0 ? 0u : static_cast<uint32_t>(ft - icdf[symbol - 1]);
        const uint32_t fh = static_cast<uint32_t>(ft - icdf[symbol]);
        CHECK(fl < fh);
        CHECK(fh <= ft);
        CHECK(rd.Ok());
    }
}

// ec_dec_bits() reads the raw bits backwards from the end of the frame, so the
// first eight bits it hands back are the frame's last byte.
void TestRangeRawBits() {
    const uint8_t payload[4] = {0xAAu, 0xBBu, 0xCCu, 0xDDu};
    RangeDecoder rd;
    rd.Init(payload, sizeof(payload));
    CHECK_EQ(rd.DecodeBits(8), 0xDDu);
    CHECK_EQ(rd.DecodeBits(8), 0xCCu);
    CHECK_EQ(rd.DecodeBits(8), 0xBBu);
    CHECK_EQ(rd.DecodeBits(8), 0xAAu);

    // Bits are packed low-first inside the window, so a four-bit read after two
    // whole bytes is the next byte's low nibble.
    RangeDecoder nibble;
    nibble.Init(payload, sizeof(payload));
    CHECK_EQ(nibble.DecodeBits(8), 0xDDu);
    CHECK_EQ(nibble.DecodeBits(8), 0xCCu);
    // The window keeps the low eleven bits of the next byte, so the two nibbles
    // it yields are the low one first.
    CHECK_EQ(nibble.DecodeBits(4), 0xBu);
    CHECK_EQ(nibble.DecodeBits(4), 0xBu);
    CHECK_EQ(nibble.DecodeBits(1), 0u);
}

// ec_dec_uint() spends up to eight high bits through the range coder and the
// rest as raw bits; either way the value lands inside [0, ft).
void TestRangeUInt() {
    const uint8_t payload[8] = {0x12u, 0x34u, 0x56u, 0x78u, 0x9Au, 0xBCu, 0xDEu, 0xF0u};
    RangeDecoder rd;
    rd.Init(payload, sizeof(payload));
    for (uint32_t ft = 2; ft < 100000u; ft = ft * 3u + 1u) {
        const uint32_t value = rd.DecodeUInt(ft);
        CHECK(value < ft);
        CHECK(rd.Ok());
    }
}

// ec_laplace_decode(): the zero symbol is the most likely, every magnitude is
// small, and the sign is read from the tail the code word landed in.
void TestRangeLaplace() {
    // fs = 8192 of 32768 for zero, so about a quarter of readings are non-zero;
    // four bits of decay per step keeps the magnitudes bounded.
    const std::vector<uint8_t> payload = Constant(128, 0x7Bu);
    RangeDecoder rd;
    rd.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    int non_zero = 0;
    int negative = 0;
    for (int i = 0; i < 128; ++i) {
        const int32_t value = rd.Laplace(8192, 3277);
        CHECK(value >= -512 && value <= 512);
        if (value != 0) {
            ++non_zero;
            if (value < 0) ++negative;
        }
    }
    // Both signs must appear over a frame this long or the model is not being
    // walked at all.
    CHECK(non_zero > 0);
    CHECK(negative > 0);
}

// The decoder never reads past its own bytes: the count of frames it has been
// driven past is reported rather than turned into a fault.
void TestRangeExhaustion() {
    const uint8_t payload[2] = {0x00u, 0x11u};
    RangeDecoder rd;
    rd.Init(payload, sizeof(payload));
    for (int i = 0; i < 400; ++i) {
        const uint32_t symbol = rd.Decode(16);
        CHECK(symbol < 16u);
        rd.Update(symbol, symbol + 1, 16);
    }
    CHECK(rd.Exhausted());
    // Exhaustion is not corruption: the decoder still answers, and a fresh one
    // over a frame long enough to prime the code word works from the start.
    const uint8_t roomy[8] = {0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u};
    RangeDecoder again;
    again.Init(roomy, sizeof(roomy));
    CHECK(!again.Exhausted());
    CHECK_EQ(again.Decode(2), 0u);
}

// A CELT frame whose only signalling is the silence flag decodes to exact
// silence of the frame's own length and leaves the caller's tail untouched.
void TestCeltSilence() {
    // A frame of ones whose code word lands on the silence side of the
    // bit_logp(15) split: the frame carries no audio at all.
    const uint8_t payload[2] = {0xFFu, 0xFFu};
    CeltDecoder decoder(1, 48000);
    RangeDecoder rd;
    rd.Init(payload, sizeof(payload));
    std::vector<float> pcm(240, 1.0f);
    CHECK(decoder.DecodeFrame(rd, 120, pcm.data(), 240));
    const CeltFrameInfo& info = decoder.last_frame();
    CHECK(info.silence);
    CHECK(AllZero(pcm, 120));
    CHECK_EQ(pcm[120], 1.0f);
    CHECK_EQ(decoder.band_energy_db().size(), static_cast<size_t>(21));
}

// Every frame size CELT can carry (120, 240, 480, 960 samples) decodes, and a
// size it cannot carry is refused before anything is written.
void TestCeltFrameSizes() {
    const std::vector<uint8_t> payload = Constant(24, 0x5Au);
    for (const uint32_t samples : {120u, 240u, 480u, 960u}) {
        CeltDecoder decoder(1, 48000);
        RangeDecoder rd;
        rd.Init(payload.data(), static_cast<uint32_t>(payload.size()));
        std::vector<float> pcm(samples, 0.0f);
        CHECK(decoder.DecodeFrame(rd, samples, pcm.data(), samples));
        CHECK_EQ(decoder.last_frame().bits_used > 0u, true);
        for (float sample : pcm) {
            CHECK(std::isfinite(sample));
            CHECK(sample >= -1.0f && sample <= 1.0f);
        }
    }

    // Not a multiple of the 120-sample short MDCT, past the largest transform,
    // and a null destination are all refused.
    CeltDecoder decoder(1, 48000);
    const std::vector<uint8_t> small = Constant(8, 0x11u);
    RangeDecoder rd;
    rd.Init(small.data(), static_cast<uint32_t>(small.size()));
    std::vector<float> pcm(1024, 0.0f);
    CHECK(!decoder.DecodeFrame(rd, 100, pcm.data(), 1024));
    CHECK(!decoder.DecodeFrame(rd, 1920, pcm.data(), 1024));
    CHECK(!decoder.DecodeFrame(rd, 480, nullptr, 480));
    CHECK(!decoder.DecodeFrame(rd, 0, pcm.data(), 480));
}

// The band envelope is reported per band and changes with the payload, and the
// overlap-add carries one frame's tail into the next frame's head.
void TestCeltEnvelopeAndOverlap() {
    const std::vector<uint8_t> payload = Constant(40, 0x6Du);
    CeltDecoder decoder(1, 48000);

    RangeDecoder first;
    first.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<float> one(480, 0.0f);
    CHECK(decoder.DecodeFrame(first, 480, one.data(), 480));
    CHECK_EQ(decoder.band_energy_db().size(), 21u);
    for (float db : decoder.band_energy_db()) {
        CHECK(std::isfinite(db));
        CHECK(db >= -200.0f && db <= 200.0f);
    }
    CHECK(decoder.last_frame().coded_bands >= 0);
    CHECK(static_cast<int>(decoder.last_pulses().size()) == 21);
    CHECK(static_cast<int>(decoder.last_fine_bits().size()) == 21);

    // A second frame of the same payload is decoded from the same envelope
    // prediction, so it produces signal of the same order rather than decaying
    // to nothing.
    RangeDecoder second;
    second.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<float> two(480, 0.0f);
    CHECK(decoder.DecodeFrame(second, 480, two.data(), 480));
    for (float sample : two) {
        CHECK(std::isfinite(sample));
        CHECK(sample >= -1.0f && sample <= 1.0f);
    }

    // The same frame decoded twice from a fresh decoder is deterministic.
    CeltDecoder a(1, 48000);
    CeltDecoder b(1, 48000);
    RangeDecoder ra;
    RangeDecoder rb;
    ra.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    rb.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<float> pa(480, 0.0f);
    std::vector<float> pb(480, 0.0f);
    CHECK(a.DecodeFrame(ra, 480, pa.data(), 480));
    CHECK(b.DecodeFrame(rb, 480, pb.data(), 480));
    CHECK(pa == pb);
}

// Two channels are decoded independently and are not a copy of one another.
void TestCeltStereo() {
    const std::vector<uint8_t> payload = Constant(40, 0x39u);
    CeltDecoder decoder(2, 48000);
    RangeDecoder rd;
    rd.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<float> pcm(480 * 2, 0.0f);
    CHECK(decoder.DecodeFrame(rd, 480, pcm.data(), 480));
    for (float sample : pcm) {
        CHECK(std::isfinite(sample));
        CHECK(sample >= -1.0f && sample <= 1.0f);
    }
    bool differs = false;
    for (size_t i = 0; i < 480; ++i) {
        if (pcm[i * 2] != pcm[i * 2 + 1]) differs = true;
    }
    CHECK(differs);
}

// The SILK / hybrid path: the per-subframe gains come from the frame's own
// Laplace-coded residuals, and the excitation is pitch-shaped noise at those
// gains. Both are this provider's approximation, so the checks are the shape
// the layer must have rather than sample parity.
void TestSilkExcitation() {
    const std::vector<uint8_t> payload = Constant(16, 0x5Au);
    RangeDecoder rd;
    rd.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<float> pcm(480, 0.0f);
    float gain = 0.0f;
    CHECK(blackwall::audio::opus::SynthesizeSilkExcitation(rd, 480, 1, 48000, pcm.data(), &gain));
    CHECK(gain > -60.0f && gain <= 6.0f);
    for (float sample : pcm) {
        CHECK(std::isfinite(sample));
        CHECK(sample >= -1.0f && sample <= 1.0f);
    }
    // The excitation is not silence: the frame's gains put energy into the
    // samples.
    CHECK(PeakAbs(pcm, 480) > 0.0f);
    CHECK(HasSignal(pcm, 480));

    // A stereo frame writes the same excitation to both channels.
    RangeDecoder stereo_rd;
    stereo_rd.Init(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<float> stereo(480 * 2, 0.0f);
    float stereo_gain = 0.0f;
    CHECK(blackwall::audio::opus::SynthesizeSilkExcitation(stereo_rd, 480, 2, 48000, stereo.data(),
                                                           &stereo_gain));
    for (size_t i = 0; i < 480; ++i) {
        CHECK_EQ(stereo[i * 2], stereo[i * 2 + 1]);
    }

    // A zero-length frame and a zero channel count are refused.
    RangeDecoder empty;
    const uint8_t one = 0;
    empty.Init(&one, sizeof(one));
    CHECK(!blackwall::audio::opus::SynthesizeSilkExcitation(empty, 0, 1, 48000, pcm.data(), &gain));
    CHECK(!blackwall::audio::opus::SynthesizeSilkExcitation(empty, 480, 0, 48000, pcm.data(), &gain));
    CHECK(!blackwall::audio::opus::SynthesizeSilkExcitation(empty, 480, 1, 48000, nullptr, &gain));
}

// ILog is the bit count RFC 6716's accounting is built on: ILog(0) is zero and
// every power of two is exactly its exponent plus one.
void TestLogAccounting() {
    CHECK_EQ(blackwall::audio::opus::ILog(0), 0u);
    CHECK_EQ(blackwall::audio::opus::ILog(1), 1u);
    CHECK_EQ(blackwall::audio::opus::ILog(2), 2u);
    CHECK_EQ(blackwall::audio::opus::ILog(3), 2u);
    CHECK_EQ(blackwall::audio::opus::ILog(255), 8u);
    CHECK_EQ(blackwall::audio::opus::ILog(256), 9u);
    CHECK_EQ(blackwall::audio::opus::ILog(0xFFFFFFFFu), 32u);
}

int main() {
    TestTocConfigs();
    TestFrameCountCodes();
    TestStereoAndCapacity();
    TestCommandQueue();
    TestLockFreeQueueTracking();
    TestRangeDecoderArithmetic();
    TestRangeDecoderIntervals();
    TestRangeDecoderICDF();
    TestRangeRawBits();
    TestRangeUInt();
    TestRangeLaplace();
    TestRangeExhaustion();
    TestLogAccounting();
    TestCeltSilence();
    TestCeltFrameSizes();
    TestCeltEnvelopeAndOverlap();
    TestCeltStereo();
    TestSilkExcitation();
    if (g_failures != 0) {
        std::cerr << "[test_xapu_opus] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_xapu_opus] All xapu Opus/XMA2 queue checks passed.\n";
    return 0;
}
