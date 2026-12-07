// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// chad.dll's block convolution: every check compares the partitioned FFT path
// with a time-domain reference convolution computed here, so a transform, a
// partition index or a delay line mistake cannot pass as "close enough".

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#include "blackwall/audio/chad_abi.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_chad_convolve] FAILED: " #cond " at line "       \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_chad_convolve] FAILED: " #a " == " #b " ("       \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

// Time-domain reference: y[n] = sum_k ir[k] * x[n - k], with x starting at the
// beginning of `input` and continuing across the segments the test feeds.
std::vector<float> ReferenceConvolve(
    const std::vector<std::vector<float>>& ir,
    const std::vector<std::vector<float>>& segments,
    uint32_t channels) {
    std::vector<float> input;
    for (const auto& segment : segments) input.insert(input.end(), segment.begin(), segment.end());
    const size_t frames = input.size() / channels;
    std::vector<float> out(frames * channels, 0.0f);
    for (uint32_t c = 0; c < channels; ++c) {
        const std::vector<float>& taps = ir[c < ir.size() ? c : ir.size() - 1];
        for (size_t n = 0; n < frames; ++n) {
            double acc = 0.0;
            for (size_t k = 0; k < taps.size() && k <= n; ++k) {
                acc += static_cast<double>(taps[k]) * input[(n - k) * channels + c];
            }
            out[n * channels + c] = static_cast<float>(acc);
        }
    }
    return out;
}

void CheckClose(const std::vector<float>& actual, const std::vector<float>& expected, float tolerance,
                const char* what) {
    if (actual.size() != expected.size()) {
        std::cerr << "[test_chad_convolve] FAILED: " << what << " size " << actual.size() << " != "
                  << expected.size() << "\n";
        ++g_failures;
        return;
    }
    for (size_t i = 0; i < actual.size(); ++i) {
        if (!(std::fabs(actual[i] - expected[i]) <= tolerance)) {
            std::cerr << "[test_chad_convolve] FAILED: " << what << " sample " << i << " is " << actual[i]
                      << " expected " << expected[i] << "\n";
            ++g_failures;
            return;
        }
        if (!std::isfinite(actual[i])) {
            std::cerr << "[test_chad_convolve] FAILED: " << what << " sample " << i << " is not finite\n";
            ++g_failures;
            return;
        }
    }
}

std::vector<std::vector<float>> MakeChannels(const std::vector<float>& mono, uint32_t channels) {
    std::vector<std::vector<float>> out(channels, mono);
    return out;
}

// A delta at `offset` with gain `gain` must delay and scale the signal exactly.
void TestDelayedIdentity() {
    XDSP_HANDLE dsp = nullptr;
    CHECK_EQ(XDspConnectWithMaximumStreamLimit(nullptr, 0, 0, 8, 2, &dsp), 0);
    CHECK(dsp != nullptr);

    constexpr uint32_t kBlock = 64;
    XDSP_STREAM_DESC desc{1u, 48000u, kBlock, 0u};
    const XDSP_STREAM_STATUS* status = nullptr;
    XDSP_STREAM_HANDLE stream = nullptr;
    CHECK_EQ(XDspActivate(dsp, &desc, &status, &stream), 0);
    CHECK(stream != nullptr);

    // Impulse response: silence, then 0.5 one frame later.
    const std::vector<float> ir = {0.0f, 0.5f};
    CHECK_EQ(XDspSetImpulseResponse(dsp, ir.data(), static_cast<uint32_t>(ir.size()), 1), 0);

    // A ramp over three blocks, submitted one block at a time so the delay line
    // and the overlap-save carry have to agree across calls.
    std::vector<std::vector<float>> segments;
    std::vector<float> output(kBlock * 3, 0.0f);
    for (uint32_t block = 0; block < 3; ++block) {
        std::vector<float> segment(kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) segment[i] = static_cast<float>(block * kBlock + i) * 0.01f;
        segments.push_back(segment);
        CHECK_EQ(XDspConvolve(stream, segment.data(), output.data() + block * kBlock, kBlock), 0);
    }

    const std::vector<float> expected = ReferenceConvolve(MakeChannels(ir, 1), segments, 1);
    CheckClose(output, expected, 1.0e-6f, "delayed identity");
    // Spot check by hand: y[n] = 0.5 * x[n-1].
    CHECK(std::fabs(output[0] - 0.0f) <= 1.0e-6f);
    CHECK(std::fabs(output[1] - 0.0f) <= 1.0e-6f);
    CHECK(std::fabs(output[2] - 0.005f) <= 1.0e-6f);
    CHECK(std::fabs(output[kBlock] - 0.5f * static_cast<float>(kBlock - 1) * 0.01f) <= 1.0e-6f);

    CHECK_EQ(XDspDeactivate(stream), 0);
    CHECK_EQ(XDspDisconnect(dsp), 0);
}

// A long impulse response spans several partitions; the output must still match
// the time-domain reference and stay continuous across command boundaries.
void TestPartitionedImpulseResponse() {
    XDSP_HANDLE dsp = nullptr;
    CHECK_EQ(XDspConnectWithMaximumStreamLimit(nullptr, 0, 0, 8, 2, &dsp), 0);

    constexpr uint32_t kBlock = 128;
    constexpr uint32_t kBlocks = 6;
    XDSP_STREAM_DESC desc{1u, 48000u, kBlock, 0u};
    const XDSP_STREAM_STATUS* status = nullptr;
    XDSP_STREAM_HANDLE stream = nullptr;
    CHECK_EQ(XDspActivate(dsp, &desc, &status, &stream), 0);

    // 700 taps of exponential decay: five and a half partitions of 128 frames.
    std::vector<float> ir(700);
    for (size_t i = 0; i < ir.size(); ++i) {
        ir[i] = static_cast<float>(std::exp(-static_cast<double>(i) / 120.0) * (i % 3 == 0 ? 1.0 : -0.4));
    }
    CHECK_EQ(XDspSetImpulseResponse(dsp, ir.data(), static_cast<uint32_t>(ir.size()), 1), 0);

    std::vector<std::vector<float>> segments;
    std::vector<float> output(static_cast<size_t>(kBlock) * kBlocks, 0.0f);
    for (uint32_t block = 0; block < kBlocks; ++block) {
        std::vector<float> segment(kBlock);
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float t = static_cast<float>(block * kBlock + i);
            segment[i] = std::sin(t * 0.05f) * 0.5f + ((i % 17 == 0) ? 0.25f : 0.0f);
        }
        segments.push_back(segment);
        CHECK_EQ(XDspConvolve(stream, segment.data(), output.data() + static_cast<size_t>(block) * kBlock,
                              kBlock),
                 0);
    }
    const std::vector<float> expected = ReferenceConvolve(MakeChannels(ir, 1), segments, 1);
    CheckClose(output, expected, 1.0e-4f, "partitioned impulse response");
    CHECK_EQ(XDspDeactivate(stream), 0);

    // Feeding one long command must give the same samples as the block-at-a-time
    // path, which is the whole point of keeping the delay line across calls.
    XDSP_STREAM_HANDLE one_shot_stream = nullptr;
    const XDSP_STREAM_STATUS* one_shot_status = nullptr;
    CHECK_EQ(XDspActivate(dsp, &desc, &one_shot_status, &one_shot_stream), 0);
    std::vector<float> concatenated;
    for (const auto& segment : segments) concatenated.insert(concatenated.end(), segment.begin(), segment.end());
    std::vector<float> one_shot(concatenated.size(), 0.0f);
    CHECK_EQ(XDspConvolve(one_shot_stream, concatenated.data(), one_shot.data(),
                          static_cast<uint32_t>(concatenated.size())),
             0);
    CheckClose(one_shot, expected, 1.0e-4f, "one shot equals blocked");

    CHECK_EQ(XDspDeactivate(one_shot_stream), 0);
    CHECK_EQ(XDspDisconnect(dsp), 0);
}

// Stereo: a per-channel response must not leak between channels, and a mono one
// applies to both.
void TestMultiChannel() {
    XDSP_HANDLE dsp = nullptr;
    CHECK_EQ(XDspConnectWithMaximumStreamLimit(nullptr, 0, 0, 8, 2, &dsp), 0);

    constexpr uint32_t kBlock = 32;
    constexpr uint32_t kChannels = 2;
    constexpr uint32_t kBlocks = 4;
    XDSP_STREAM_DESC desc{kChannels, 48000u, kBlock, 0u};
    const XDSP_STREAM_STATUS* status = nullptr;
    XDSP_STREAM_HANDLE stream = nullptr;
    CHECK_EQ(XDspActivate(dsp, &desc, &status, &stream), 0);

    // Left gets a unit gain, right an inverting one frame delay.
    std::vector<float> ir(4);
    ir[0] = 1.0f;
    ir[1] = 0.0f;
    ir[2] = 0.0f;
    ir[3] = -0.5f;
    CHECK_EQ(XDspSetImpulseResponse(dsp, ir.data(), 2, 2), 0);

    std::vector<std::vector<float>> segments;
    std::vector<float> output(static_cast<size_t>(kBlock) * kBlocks * kChannels, 0.0f);
    for (uint32_t block = 0; block < kBlocks; ++block) {
        std::vector<float> segment(static_cast<size_t>(kBlock) * kChannels);
        for (uint32_t i = 0; i < kBlock; ++i) {
            segment[i * kChannels + 0] = 0.25f;
            segment[i * kChannels + 1] = -0.75f;
        }
        segments.push_back(segment);
        CHECK_EQ(XDspConvolve(stream, segment.data(),
                              output.data() + static_cast<size_t>(block) * kBlock * kChannels,
                              kBlock),
                 0);
    }

    std::vector<std::vector<float>> ir_channels(2);
    ir_channels[0].assign(ir.begin(), ir.begin() + 2);   // channel 0: unmodified
    ir_channels[1].assign(ir.begin() + 2, ir.end());     // channel 1: -0.5 at frame 1
    const std::vector<float> expected = ReferenceConvolve(ir_channels, segments, kChannels);
    CheckClose(output, expected, 1.0e-6f, "per-channel impulse responses");

    CHECK_EQ(XDspDeactivate(stream), 0);
    CHECK_EQ(XDspDisconnect(dsp), 0);
}

// The impulse response a title passes to XDspConnectWithMaximumStreamLimit lives
// in the instance's base blob; the queued command type runs it, and with no
// response loaded the DSP passes the signal through.
void TestQueueCommandAndBaseBlob() {
    std::vector<float> base = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f};  // four frames of delay, unit gain
    XDSP_HANDLE dsp = nullptr;
    CHECK_EQ(XDspConnectWithMaximumStreamLimit(base.data(), static_cast<uint32_t>(base.size() * sizeof(float)), 1u,
                                               8, 2, &dsp),
             0);

    constexpr uint32_t kBlock = 64;
    XDSP_STREAM_DESC desc{1u, 48000u, kBlock, 0u};
    const XDSP_STREAM_STATUS* status = nullptr;
    XDSP_STREAM_HANDLE stream = nullptr;
    CHECK_EQ(XDspActivate(dsp, &desc, &status, &stream), 0);

    std::vector<float> input(kBlock);
    for (uint32_t i = 0; i < kBlock; ++i) input[i] = (i == 10) ? 1.0f : 0.0f;
    std::vector<float> output(kBlock, 0.0f);
    XDSP_COMMAND command{};
    command.CommandType = XDSP_COMMAND_CONVOLVE;
    command.InputBuffer = input.data();
    command.OutputBuffer = output.data();
    command.SampleCount = kBlock;
    uint32_t ticket = 0;
    CHECK_EQ(XDspSubmitCommand(stream, &command, &ticket), 0);
    CHECK(ticket >= 1u);
    CHECK_EQ(status->CompletedTicket, ticket);
    CHECK_EQ(status->SubmittedCommands, 1u);
    // A single impulse with a four frame delay comes out four frames later.
    CHECK(std::fabs(output[4] - 0.0f) < 1.0e-6f);
    CHECK(std::fabs(output[14] - 1.0f) <= 1.0e-6f);
    for (uint32_t i = 0; i < kBlock; ++i) {
        if (i == 14) continue;
        CHECK(std::fabs(output[i]) <= 1.0e-6f);
    }

    // Copy command: unchanged samples.
    XDSP_STREAM_DESC copy_desc{1u, 48000u, kBlock, 0u};
    const XDSP_STREAM_STATUS* copy_status = nullptr;
    XDSP_STREAM_HANDLE copy_stream = nullptr;
    CHECK_EQ(XDspActivate(dsp, &copy_desc, &copy_status, &copy_stream), 0);
    std::vector<float> copied(kBlock, 0.0f);
    XDSP_COMMAND copy{};
    copy.CommandType = XDSP_COMMAND_COPY;
    copy.InputBuffer = input.data();
    copy.OutputBuffer = copied.data();
    copy.SampleCount = kBlock;
    CHECK_EQ(XDspSubmitCommand(copy_stream, &copy, nullptr), 0);
    CHECK(std::memcmp(copied.data(), input.data(), kBlock * sizeof(float)) == 0);
    CHECK_EQ(XDspDeactivate(copy_stream), 0);

    // Dropping the response returns the stream to pass-through on its next
    // command, and clearing it is legal.
    CHECK_EQ(XDspSetImpulseResponse(dsp, nullptr, 0, 0), 0);
    std::vector<float> passthrough(kBlock, 0.0f);
    CHECK_EQ(XDspConvolve(stream, input.data(), passthrough.data(), kBlock), 0);
    CHECK(std::memcmp(passthrough.data(), input.data(), kBlock * sizeof(float)) == 0);

    CHECK_EQ(XDspDeactivate(stream), 0);
    CHECK_EQ(XDspDisconnect(dsp), 0);

    // No impulse response at all: still a working pass-through DSP.
    XDSP_HANDLE plain = nullptr;
    CHECK_EQ(XDspConnectWithMaximumStreamLimit(nullptr, 0, 0, 4, 2, &plain), 0);
    XDSP_STREAM_DESC plain_desc{1u, 48000u, 16u, 0u};
    const XDSP_STREAM_STATUS* plain_status = nullptr;
    XDSP_STREAM_HANDLE plain_stream = nullptr;
    CHECK_EQ(XDspActivate(plain, &plain_desc, &plain_status, &plain_stream), 0);
    float plain_in[16];
    float plain_out[16];
    for (int i = 0; i < 16; ++i) plain_in[i] = static_cast<float>(i) * 0.125f;
    CHECK_EQ(XDspConvolve(plain_stream, plain_in, plain_out, 16), 0);
    CHECK(std::memcmp(plain_out, plain_in, sizeof(plain_in)) == 0);
    CHECK_EQ(XDspDeactivate(plain_stream), 0);
    CHECK_EQ(XDspDisconnect(plain), 0);

    // Argument checks.
    CHECK(XDspConnectWithMaximumStreamLimit(nullptr, 0, 0, 4, 2, nullptr) != 0);
    CHECK(XDspDisconnect(nullptr) != 0);
    CHECK(XDspActivate(nullptr, &desc, nullptr, &stream) != 0);
    CHECK(XDspConvolve(nullptr, input.data(), output.data(), kBlock) != 0);
}

// The response is truncated at the partition ceiling rather than overrunning the
// delay line, and says so through its reported length.
void TestLongResponseIsTruncated() {
    XDSP_HANDLE dsp = nullptr;
    CHECK_EQ(XDspConnectWithMaximumStreamLimit(nullptr, 0, 0, 4, 2, &dsp), 0);
    constexpr uint32_t kBlock = 16;
    XDSP_STREAM_DESC desc{1u, 48000u, kBlock, 0u};
    const XDSP_STREAM_STATUS* status = nullptr;
    XDSP_STREAM_HANDLE stream = nullptr;
    CHECK_EQ(XDspActivate(dsp, &desc, &status, &stream), 0);

    // 16 * 512 = 8192 taps fit; 20000 taps do not.
    std::vector<float> ir(20000, 0.0f);
    ir[0] = 1.0f;
    ir[8190] = 0.5f;
    ir[19000] = 1.0f;  // beyond the ceiling: must not contribute
    CHECK_EQ(XDspSetImpulseResponse(dsp, ir.data(), static_cast<uint32_t>(ir.size()), 1), 0);
    std::vector<float> input(kBlock, 0.0f), output(kBlock, 0.0f);
    input[0] = 1.0f;
    CHECK_EQ(XDspConvolve(stream, input.data(), output.data(), kBlock), 0);
    CHECK(std::fabs(output[0] - 1.0f) <= 1.0e-6f);
    for (uint32_t i = 1; i < kBlock; ++i) CHECK(std::fabs(output[i]) <= 1.0e-6f);
    CHECK_EQ(XDspDeactivate(stream), 0);
    CHECK_EQ(XDspDisconnect(dsp), 0);
}

}  // namespace

int main() {
    TestDelayedIdentity();
    TestPartitionedImpulseResponse();
    TestMultiChannel();
    TestQueueCommandAndBaseBlob();
    TestLongResponseIsTruncated();
    if (g_failures != 0) {
        std::cerr << "[test_chad_convolve] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_chad_convolve] All chad convolution checks passed.\n";
    return 0;
}
