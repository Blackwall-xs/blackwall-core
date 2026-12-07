// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "chad_convolver.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace blackwall::chad {
namespace {

constexpr float kTwoPi = 6.28318530717958647692f;

uint32_t NextPowerOfTwo(uint32_t value) {
    uint32_t result = 1;
    while (result < value) result <<= 1;
    return result;
}

}  // namespace

void Fft::Reset(uint32_t size) {
    size_ = size;
    reverse_.assign(size, 0);
    uint32_t log2 = 0;
    while ((1u << log2) < size) ++log2;
    for (uint32_t i = 0; i < size; ++i) {
        uint32_t r = 0;
        for (uint32_t bit = 0; bit < log2; ++bit) {
            if (i & (1u << bit)) r |= 1u << (log2 - 1 - bit);
        }
        reverse_[i] = r;
    }
    twiddles_.assign(size / 2 + 1, Complex{});
    for (uint32_t k = 0; k <= size / 2; ++k) {
        const float angle = -kTwoPi * static_cast<float>(k) / static_cast<float>(size);
        twiddles_[k] = Complex{std::cos(angle), std::sin(angle)};
    }
}

void Fft::Forward(std::vector<Complex>& data) const {
    if (size_ < 2 || data.size() < size_) return;
    for (uint32_t i = 0; i < size_; ++i) {
        const uint32_t j = reverse_[i];
        if (i < j) std::swap(data[i], data[j]);
    }
    for (uint32_t len = 2; len <= size_; len <<= 1) {
        const uint32_t half = len >> 1;
        const uint32_t step = size_ / len;
        for (uint32_t base = 0; base < size_; base += len) {
            for (uint32_t j = 0; j < half; ++j) {
                const Complex w = twiddles_[static_cast<size_t>(j) * step];
                const Complex a = data[base + j];
                const Complex b = data[base + j + half];
                const Complex t{b.re * w.re - b.im * w.im, b.re * w.im + b.im * w.re};
                data[base + j] = Complex{a.re + t.re, a.im + t.im};
                data[base + j + half] = Complex{a.re - t.re, a.im - t.im};
            }
        }
    }
}

void Fft::Inverse(std::vector<Complex>& data) const {
    if (size_ < 2 || data.size() < size_) return;
    for (uint32_t i = 0; i < size_; ++i) data[i].im = -data[i].im;
    Forward(data);
    const float scale = 1.0f / static_cast<float>(size_);
    for (uint32_t i = 0; i < size_; ++i) {
        data[i].re *= scale;
        data[i].im = -data[i].im * scale;
    }
}

bool BlockConvolver::Configure(
    uint32_t channels, uint32_t block_frames, const float* ir, uint32_t ir_frames, uint32_t ir_channels) {
    configured_ = false;
    passthrough_ = true;
    truncated_ = false;
    channels_ = channels;
    block_ = std::min(std::max<uint32_t>(16u, NextPowerOfTwo(std::max<uint32_t>(1u, block_frames))), kMaxBlock);
    ir_frames_ = ir_frames;
    partitions_ = 0;
    head_ = 0;
    pending_frames_ = 0;
    queued_frames_ = 0;

    if (channels_ == 0 || ir == nullptr || ir_frames == 0 || ir_channels == 0) {
        // No impulse response: the DSP still runs and passes the signal through.
        configured_ = true;
        return true;
    }

    partitions_ = (ir_frames + block_ - 1) / block_;
    if (partitions_ > kMaxPartitions) {
        partitions_ = kMaxPartitions;
        ir_frames_ = partitions_ * block_;
        truncated_ = true;
    }
    fft_size_ = block_ * 2;
    fft_.Reset(fft_size_);

    ir_spectra_.assign(channels_, std::vector<Complex>(static_cast<size_t>(partitions_) * fft_size_));
    delay_.assign(channels_, std::vector<Complex>(static_cast<size_t>(partitions_) * fft_size_));
    prev_.assign(channels_, std::vector<float>(block_, 0.0f));
    pending_.assign(static_cast<size_t>(block_) * channels_, 0.0f);
    output_.assign(static_cast<size_t>(block_) * channels_, 0.0f);
    scratch_.assign(static_cast<size_t>(block_) * channels_, 0.0f);
    work_.assign(fft_size_, Complex{});
    accum_.assign(fft_size_, Complex{});
    out_queue_.clear();
    out_queue_.reserve(static_cast<size_t>(block_) * channels_ * 2);

    const uint32_t usable_channels = std::min<uint32_t>(ir_channels, channels_);
    for (uint32_t c = 0; c < channels_; ++c) {
        // A mono impulse response applies to every channel; a multi-channel one
        // is matched channel for channel.
        const uint32_t source = usable_channels == 1 ? 0 : c;
        std::vector<Complex>& spectra = ir_spectra_[c];
        for (uint32_t p = 0; p < partitions_; ++p) {
            std::fill(work_.begin(), work_.end(), Complex{});
            const uint32_t first = p * block_;
            const uint32_t count = std::min(block_, ir_frames_ - first);
            for (uint32_t i = 0; i < count; ++i) {
                work_[i].re = ir[static_cast<size_t>(first + i) * ir_channels + source];
            }
            fft_.Forward(work_);
            std::memcpy(&spectra[static_cast<size_t>(p) * fft_size_], work_.data(),
                        fft_size_ * sizeof(Complex));
        }
    }

    passthrough_ = false;
    configured_ = true;
    return true;
}

void BlockConvolver::Reset() {
    for (auto& channel : delay_) std::fill(channel.begin(), channel.end(), Complex{});
    for (auto& channel : prev_) std::fill(channel.begin(), channel.end(), 0.0f);
    std::fill(pending_.begin(), pending_.end(), 0.0f);
    out_queue_.clear();
    pending_frames_ = 0;
    queued_frames_ = 0;
    head_ = 0;
}

void BlockConvolver::ProcessBlock(const float* pending, float* out_frames) {
    for (uint32_t c = 0; c < channels_; ++c) {
        // Overlap-save: the transform window is the previous block followed by
        // the current one, so the last B samples of the circular result are the
        // linear convolution outputs for the current block.
        for (uint32_t i = 0; i < block_; ++i) {
            work_[i] = Complex{prev_[c][i], 0.0f};
            work_[block_ + i] = Complex{pending[static_cast<size_t>(i) * channels_ + c], 0.0f};
        }
        fft_.Forward(work_);

        Complex* slot = &delay_[c][static_cast<size_t>(head_) * fft_size_];
        std::memcpy(slot, work_.data(), fft_size_ * sizeof(Complex));

        for (uint32_t k = 0; k < fft_size_; ++k) {
            Complex acc{};
            for (uint32_t p = 0; p < partitions_; ++p) {
                const uint32_t index = (head_ + partitions_ - p) % partitions_;
                const Complex d = delay_[c][static_cast<size_t>(index) * fft_size_ + k];
                const Complex h = ir_spectra_[c][static_cast<size_t>(p) * fft_size_ + k];
                acc.re += d.re * h.re - d.im * h.im;
                acc.im += d.re * h.im + d.im * h.re;
            }
            accum_[k] = acc;
        }
        fft_.Inverse(accum_);
        for (uint32_t i = 0; i < block_; ++i) {
            out_frames[static_cast<size_t>(i) * channels_ + c] = accum_[block_ + i].re;
        }
        for (uint32_t i = 0; i < block_; ++i) {
            prev_[c][i] = pending[static_cast<size_t>(i) * channels_ + c];
        }
    }
    head_ = (head_ + 1) % partitions_;
}

void BlockConvolver::Process(const float* input, float* output, uint32_t frames) {
    const size_t total = static_cast<size_t>(frames) * channels_;
    if (!configured_ || channels_ == 0) {
        std::memset(output, 0, total * sizeof(float));
        return;
    }
    if (passthrough_) {
        if (input != output && frames > 0) std::memmove(output, input, total * sizeof(float));
        return;
    }

    uint32_t consumed = 0;
    while (consumed < frames) {
        const uint32_t take = std::min(block_ - pending_frames_, frames - consumed);
        if (take > 0) {
            std::memcpy(&pending_[static_cast<size_t>(pending_frames_) * channels_],
                        &input[static_cast<size_t>(consumed) * channels_], take * channels_ * sizeof(float));
            pending_frames_ += take;
            consumed += take;
        }
        if (pending_frames_ < block_) break;
        ProcessBlock(pending_.data(), output_.data());
        pending_frames_ = 0;
        const size_t offset = out_queue_.size();
        out_queue_.resize(offset + static_cast<size_t>(block_) * channels_);
        std::memcpy(&out_queue_[offset], output_.data(), static_cast<size_t>(block_) * channels_ * sizeof(float));
        queued_frames_ += block_;
    }

    const uint32_t available = std::min(frames, queued_frames_);
    if (available > 0) {
        std::memcpy(output, out_queue_.data(), static_cast<size_t>(available) * channels_ * sizeof(float));
        const size_t remaining = static_cast<size_t>(queued_frames_ - available) * channels_;
        std::memmove(out_queue_.data(),
                     out_queue_.data() + static_cast<size_t>(available) * channels_,
                     remaining * sizeof(float));
        out_queue_.resize(remaining);
        queued_frames_ -= available;
    }
    if (available < frames) {
        std::memset(output + static_cast<size_t>(available) * channels_, 0,
                    static_cast<size_t>(frames - available) * channels_ * sizeof(float));
    }
}

}  // namespace blackwall::chad
