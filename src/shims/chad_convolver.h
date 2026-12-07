// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// CPU block convolution for the chad.dll digital-signal-processor shim: a
// radix-2 FFT and a uniformly partitioned overlap-save convolver that applies a
// (possibly seconds long) impulse response to a stream of interleaved frames.
//
// The partition scheme is the usual one: the impulse response is cut into
// partitions of one block each, every partition is transformed once at setup,
// and the incoming signal keeps the spectra of its last P blocks in a
// frequency-domain delay line, so the work per block is one forward and one
// inverse transform plus P complex multiplies per bin instead of a time-domain
// dot product per sample.

#pragma once

#include <cstdint>
#include <vector>

namespace blackwall::chad {

struct Complex {
    float re = 0.0f;
    float im = 0.0f;
};

// In-place iterative radix-2 FFT for power-of-two sizes.
class Fft {
public:
    void Reset(uint32_t size);
    uint32_t Size() const { return size_; }
    void Forward(std::vector<Complex>& data) const;
    void Inverse(std::vector<Complex>& data) const;

private:
    uint32_t size_ = 0;
    std::vector<uint32_t> reverse_;
    std::vector<Complex> twiddles_;
};

// Streams interleaved float frames through a partitioned convolution.
//
// Process() emits exactly as many frames as it is given. A block is transformed
// once its last sample arrives, so a caller that always submits whole blocks
// sees sample-aligned output; a caller that stops mid-block gets the samples of
// the open block with the next call and the remaining frames of the current one
// silent. Nothing is ever dropped.
class BlockConvolver {
public:
    // Partitions per channel: 512 blocks of one block each covers 2 s of a
    // 48 kHz impulse response at the 256-frame block size.
    static constexpr uint32_t kMaxPartitions = 512;
    static constexpr uint32_t kMaxBlock = 4096;

    // `ir` holds `ir_frames * ir_channels` interleaved samples; a single
    // channel impulse response is applied to every channel.
    bool Configure(uint32_t channels, uint32_t block_frames, const float* ir, uint32_t ir_frames,
                   uint32_t ir_channels);
    bool Configured() const { return configured_; }
    uint32_t Channels() const { return channels_; }
    uint32_t BlockFrames() const { return block_; }
    uint32_t IrFrames() const { return ir_frames_; }
    uint32_t Partitions() const { return partitions_; }
    bool Truncated() const { return truncated_; }
    bool Passthrough() const { return passthrough_; }

    void Reset();
    void Process(const float* input, float* output, uint32_t frames);

private:
    void ProcessBlock(const float* pending, float* out_frames);

    bool configured_ = false;
    bool passthrough_ = true;
    bool truncated_ = false;
    uint32_t channels_ = 0;
    uint32_t block_ = 0;      // B; the FFT size is 2 * B
    uint32_t fft_size_ = 0;   // N = 2 * B
    uint32_t partitions_ = 0; // P
    uint32_t ir_frames_ = 0;
    uint32_t head_ = 0;       // frequency-domain delay line write index

    Fft fft_;
    std::vector<std::vector<Complex>> ir_spectra_;  // [channel][partition * N + bin]
    std::vector<std::vector<Complex>> delay_;       // [channel][partition * N + bin]
    std::vector<std::vector<float>> prev_;          // [channel][B]
    std::vector<float> pending_;                    // interleaved, B * channels
    std::vector<float> output_;                     // interleaved, B * channels
    std::vector<Complex> work_;                     // N
    std::vector<Complex> accum_;                    // N
    std::vector<float> scratch_;                    // interleaved, B * channels
    std::vector<float> out_queue_;                  // interleaved, at most 2 * B * channels
    uint32_t pending_frames_ = 0;
    uint32_t queued_frames_ = 0;
};

}  // namespace blackwall::chad
