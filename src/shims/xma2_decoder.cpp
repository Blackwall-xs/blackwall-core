// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "xma2_decoder.h"
#include "xma2_avx2.h"
#include "xma2_tables.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace blackwall::xma2 {

namespace {

std::atomic<int> g_avx2_override{-1};

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
bool Avx2AccelerationActive() {
    if (!avx2::CpuSupportsAvx2()) return false;
    const int mode = g_avx2_override.load(std::memory_order_relaxed);
    if (mode == 0) return false;
    if (mode > 0) return true;
    static const bool env_disabled = [] {
        const char* value = std::getenv("BLACKWALL_XMA_NO_AVX2");
        return value && value[0] != '\0' && value[0] != '0';
    }();
    return !env_disabled;
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void SetAvx2DispatchOverride(int mode) {
    g_avx2_override.store(mode == 0 ? 0 : (mode > 0 ? 1 : -1), std::memory_order_relaxed);
}

namespace {

inline constexpr uint32_t kLengthBits = 15;
inline constexpr double kPi = 3.14159265358979323846;

uint32_t Log2Floor(size_t v) {
    if (v <= 1) return 0;
    uint32_t r = 0;
    while ((v >> (r + 1)) != 0) ++r;
    return r;
}

int16_t ToI16(float v) {
    const float scaled = std::round(v * 32768.0f);
    if (scaled >= 32767.0f) return 32767;
    if (scaled <= -32768.0f) return -32768;
    return static_cast<int16_t>(scaled);
}

struct Cursor {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;

    bool Bit(uint32_t& out) {
        if ((pos % kPacketBits) == 0) {
            const size_t previous = pos / kPacketBits;
            if (previous > 0) {
                PacketHeader prev_hdr{};
                if (!ParsePacketHeader(data, len, previous - 1, prev_hdr)) return false;
                pos = (previous + prev_hdr.skip) * kPacketBits;
            }
            pos += kHeaderBits;
        }
        const size_t byte_idx = pos / 8;
        if (byte_idx >= len) return false;
        out = static_cast<uint32_t>((data[byte_idx] >> (7 - (pos % 8))) & 1u);
        ++pos;
        return true;
    }

    bool ReadBits(uint32_t n, uint32_t& out) {
        uint32_t v = 0;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t b = 0;
            if (!Bit(b)) return false;
            v = (v << 1) | b;
        }
        out = v;
        return true;
    }

    bool ReadByte(uint8_t& out) {
        const size_t in_packet = pos % kPacketBits;
        if (in_packet == 0 || in_packet > kPacketBits - 8) {
            uint32_t v = 0;
            if (!ReadBits(8, v)) return false;
            out = static_cast<uint8_t>(v);
            return true;
        }
        const size_t at = pos / 8;
        if (at + 1 >= len) {
            if (at >= len) return false;
            if ((pos % 8) != 0) return false;
            out = data[at];
            pos += 8;
            return true;
        }
        const size_t shift = pos % 8;
        out = (shift == 0)
                  ? data[at]
                  : static_cast<uint8_t>((data[at] << shift) | (data[at + 1] >> (8 - shift)));
        pos += 8;
        return true;
    }
};

bool NextFrame(const uint8_t* data, size_t len, size_t start, size_t end, bool& has_next, size_t& out_next) {
    has_next = false;
    const size_t index = start / kPacketBits;
    PacketHeader header{};
    if (!ParsePacketHeader(data, len, index, header)) return true;

    size_t at = index * kPacketBits + kHeaderBits + header.first_frame_bit;
    uint32_t number = 0;
    while (at < start) {
        Cursor c{data, len, at};
        uint32_t bits = 0;
        if (!c.ReadBits(kLengthBits, bits) || bits <= kLengthBits) return true;
        at += bits;
        ++number;
    }

    const bool last = (number + 1) >= header.frames;
    PacketHeader end_hdr{};
    const size_t end_pkt = end / kPacketBits;
    const bool ends_in_pkt_without_frames =
        (end_pkt != index) && ((end % kPacketBits) != 0) &&
        (!ParsePacketHeader(data, len, end_pkt, end_hdr) || end_hdr.frames == 0);

    if ((end % kPacketBits) == 0 || (last && end_pkt == index) || ends_in_pkt_without_frames) {
        if (end == 0) return true;
        const size_t prev_idx = (end - 1) / kPacketBits;
        PacketHeader prev_hdr{};
        if (!ParsePacketHeader(data, len, prev_idx, prev_hdr)) return true;
        size_t next = prev_idx + 1 + prev_hdr.skip;
        PacketHeader next_hdr{};
        if (!ParsePacketHeader(data, len, next, next_hdr)) return true;
        while (next_hdr.frames == 0) {
            next += 1 + next_hdr.skip;
            if (!ParsePacketHeader(data, len, next, next_hdr)) return true;
        }
        end = next * kPacketBits + kHeaderBits + next_hdr.first_frame_bit;
    }

    if ((end / 8) < len) {
        has_next = true;
        out_next = end;
    }
    return true;
}

}  // namespace

struct Decoder::Bits {
    const uint8_t* data = nullptr;
    size_t byte_len = 0;
    size_t pos = 0;
    size_t end = 0;

    uint32_t Peek32() const {
        uint64_t v = 0;
        const size_t byte = pos / 8;
        for (size_t i = 0; i < 5; ++i) {
            const uint8_t b = (byte + i < byte_len) ? data[byte + i] : 0;
            v = (v << 8) | b;
        }
        return static_cast<uint32_t>((v << (24 + (pos % 8))) >> 32);
    }

    uint32_t Read(uint32_t n) {
        if (n == 0) return 0;
        const uint32_t v = Peek32() >> (32 - n);
        pos += n;
        return v;
    }

    bool Bit() { return Read(1) != 0; }

    int32_t Signed(uint32_t n) {
        return static_cast<int32_t>(Read(n) << (32 - n)) >> (32 - n);
    }

    bool Overread() const { return pos > end; }
};

namespace {

struct VlcEntry {
    uint32_t code = 0;
    uint8_t len = 0;
    int32_t sym = 0;
};

struct Vlc {
    std::vector<VlcEntry> codes;

    template <typename IterFn>
    static Vlc Build(size_t count, IterFn&& fn) {
        Vlc v;
        v.codes.reserve(count);
        uint64_t code = 0;
        for (size_t i = 0; i < count; ++i) {
            int32_t sym = 0;
            uint8_t len = 0;
            fn(i, sym, len);
            v.codes.push_back({static_cast<uint32_t>(code), len, sym});
            code += uint64_t{1} << (32 - len);
        }
        return v;
    }

    int32_t Read(uint32_t peek, size_t& pos) const {
        size_t lo = 0;
        size_t hi = codes.size();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (codes[mid].code <= peek) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        const auto& e = codes[lo > 0 ? lo - 1 : 0];
        pos += e.len;
        return e.sym;
    }
};

struct Codes {
    Vlc scale;
    Vlc scale_rl;
    Vlc coef[2];
    Vlc vec4;
    Vlc vec2;
    Vlc vec1;
};

const Codes& GetCodes() {
    static const Codes kCodes = []() {
        Codes c;
        c.scale = Vlc::Build(std::size(SCALE), [](size_t i, int32_t& s, uint8_t& l) {
            s = static_cast<int32_t>(SCALE[i].sym) - 60;
            l = SCALE[i].len;
        });
        c.scale_rl = Vlc::Build(std::size(SCALE_RL), [](size_t i, int32_t& s, uint8_t& l) {
            s = static_cast<int32_t>(SCALE_RL[i].sym);
            l = SCALE_RL[i].len;
        });
        c.coef[0] = Vlc::Build(std::size(COEF0_SYMS), [](size_t i, int32_t& s, uint8_t& l) {
            s = static_cast<int32_t>(COEF0_SYMS[i]);
            l = COEF0_LENS[i];
        });
        c.coef[1] = Vlc::Build(std::size(COEF1), [](size_t i, int32_t& s, uint8_t& l) {
            s = static_cast<int32_t>(COEF1[i].sym);
            l = COEF1[i].len;
        });
        c.vec4 = Vlc::Build(std::size(VEC4_SYMS), [](size_t i, int32_t& s, uint8_t& l) {
            s = static_cast<int32_t>(VEC4_SYMS[i]) - 1;
            l = VEC4_LENS[i];
        });
        c.vec2 = Vlc::Build(std::size(VEC2), [](size_t i, int32_t& s, uint8_t& l) {
            s = static_cast<int32_t>(VEC2[i].sym) - 1;
            l = VEC2[i].len;
        });
        c.vec1 = Vlc::Build(std::size(VEC1), [](size_t i, int32_t& s, uint8_t& l) {
            s = static_cast<int32_t>(VEC1[i].sym);
            l = VEC1[i].len;
        });
        return c;
    }();
    return kCodes;
}

template <typename B>
uint32_t LargeValue(B& b) {
    uint32_t n = 8;
    if (b.Bit()) {
        n += 8;
        if (b.Bit()) {
            n += 8;
            if (b.Bit()) n += 7;
        }
    }
    return b.Read(n);
}

struct Rotations {
    std::vector<double> pre_re, pre_im, post_re, post_im, twiddle_re, twiddle_im;
    std::vector<uint16_t> reversed;

    explicit Rotations(size_t n) {
        const size_t m = n / 2;
        pre_re.resize(m);
        pre_im.resize(m);
        post_re.resize(m);
        post_im.resize(m);
        for (size_t k = 0; k < m; ++k) {
            const double a = -kPi * static_cast<double>(k) / static_cast<double>(n);
            pre_re[k] = std::cos(a);
            pre_im[k] = std::sin(a);
            const double pa = -kPi * static_cast<double>(4 * k + 1) / static_cast<double>(4 * n);
            post_re[k] = std::cos(pa);
            post_im[k] = std::sin(pa);
        }
        reversed.resize(m);
        for (size_t i = 0; i < m; ++i) reversed[i] = static_cast<uint16_t>(i);
        size_t j = 0;
        for (size_t i = 1; i < m; ++i) {
            size_t bit = m >> 1;
            while ((j & bit) != 0) {
                j ^= bit;
                bit >>= 1;
            }
            j |= bit;
            if (i < j) std::swap(reversed[i], reversed[j]);
        }
        for (size_t len = 2; len <= m; len <<= 1) {
            const double ang = -2.0 * kPi / static_cast<double>(len);
            const double wc = std::cos(ang);
            const double ws = std::sin(ang);
            double cr = 1.0, ci = 0.0;
            for (size_t k = 0; k < len / 2; ++k) {
                twiddle_re.push_back(cr);
                twiddle_im.push_back(ci);
                const double ncr = cr * wc - ci * ws;
                const double nci = cr * ws + ci * wc;
                cr = ncr;
                ci = nci;
            }
        }
    }

    void Butterflies(double* re, double* im, size_t m) const {
        for (size_t len = 2; len <= m; len <<= 1) {
            const size_t half = len / 2;
            const double* wr = twiddle_re.data() + (half - 1);
            const double* wi = twiddle_im.data() + (half - 1);
            for (size_t start = 0; start < m; start += len) {
                for (size_t k = 0; k < half; ++k) {
                    const size_t a = start + k;
                    const size_t b = a + half;
                    const double tr = re[b] * wr[k] - im[b] * wi[k];
                    const double ti = re[b] * wi[k] + im[b] * wr[k];
                    re[b] = re[a] - tr;
                    im[b] = im[a] - ti;
                    re[a] += tr;
                    im[a] += ti;
                }
            }
        }
    }
};

const Rotations& GetRotations(size_t n) {
    static const Rotations r128(128), r256(256), r512(512);
    if (n == 128) return r128;
    if (n == 256) return r256;
    return r512;
}

void ImdctHalf(const float* input, size_t n, float* out, float scale) {
    if (n == 0) return;
    const size_t m = n / 2;
    const Rotations& rot = GetRotations(n);
    double re[kFrameSamples / 2]{};
    double im[kFrameSamples / 2]{};
    for (size_t k = 0; k < m; ++k) {
        const double a = input[2 * k];
        const double b = input[n - 1 - 2 * k];
        const size_t to = rot.reversed[k];
        re[to] = a * rot.pre_re[k] - b * rot.pre_im[k];
        im[to] = a * rot.pre_im[k] + b * rot.pre_re[k];
    }
    if (Avx2AccelerationActive()) {
        avx2::Butterflies(re, im, m, rot.twiddle_re.data(), rot.twiddle_im.data());
    } else {
        rot.Butterflies(re, im, m);
    }
    for (size_t k = 0; k < m; ++k) {
        const double wr = re[k] * rot.post_re[k] - im[k] * rot.post_im[k];
        const double wi = re[k] * rot.post_im[k] + im[k] * rot.post_re[k];
        out[n - 1 - 2 * k] = static_cast<float>(wr) * scale;
        out[2 * k] = -static_cast<float>(wi) * scale;
    }
}

const std::vector<float>& GetSineWindow(size_t n) {
    static const auto make_win = [](size_t len) {
        std::vector<float> w(len);
        for (size_t i = 0; i < len; ++i) {
            w[i] = static_cast<float>(std::sin((static_cast<double>(i) + 0.5) * kPi / (2.0 * static_cast<double>(len))));
        }
        return w;
    };
    static const std::vector<float> w128 = make_win(128);
    static const std::vector<float> w256 = make_win(256);
    static const std::vector<float> w512 = make_win(512);
    if (n == 128) return w128;
    if (n == 256) return w256;
    return w512;
}

}  // namespace

namespace detail {

void WindowOverlapBlock(float* block, size_t block_len, const float* window) {
    if (Avx2AccelerationActive()) {
        avx2::WindowOverlap(block, block_len, window);
        return;
    }
    const size_t half = block_len / 2;
    for (size_t k = 0; k < half; ++k) {
        const size_t i = k;
        const size_t j = 2 * half - 1 - k;
        const float s0 = block[i];
        const float s1 = block[j];
        const float wi = window[i];
        const float wj = window[j];
        block[i] = s0 * wj - s1 * wi;
        block[j] = s0 * wi + s1 * wj;
    }
}

void ImdctHalfBlock(const float* input, size_t n, float* out, float scale) {
    ImdctHalf(input, n, out, scale);
}

}  // namespace detail

bool ParsePacketHeader(const uint8_t* data, size_t len, size_t index, PacketHeader& out) {
    if (!data || index > (len / kPacketBytes)) return false;
    const size_t start = index * kPacketBytes;
    if (start + 4 > len) return false;
    const uint32_t h = (static_cast<uint32_t>(data[start]) << 24) |
                       (static_cast<uint32_t>(data[start + 1]) << 16) |
                       (static_cast<uint32_t>(data[start + 2]) << 8) |
                       static_cast<uint32_t>(data[start + 3]);
    out.frames = h >> 26;
    out.first_frame_bit = (h >> 11) & 0x7FFFu;
    out.skip = h & 0xFFu;
    return true;
}

bool ReadFrame(const uint8_t* data, size_t len, size_t start, Frame& out) {
    Cursor c{data, len, start};
    uint32_t bits = 0;
    if (!c.ReadBits(kLengthBits, bits) || bits <= kLengthBits || bits == 0x7FFFu) return false;

    out.data.clear();
    out.data.reserve((bits + 7) / 8);
    c = Cursor{data, len, start};
    for (size_t i = 0; i < bits / 8; ++i) {
        uint8_t byte = 0;
        if (!c.ReadByte(byte)) return false;
        out.data.push_back(byte);
    }
    const uint32_t tail = static_cast<uint32_t>(bits % 8);
    if (tail != 0) {
        uint32_t v = 0;
        if (!c.ReadBits(tail, v)) return false;
        out.data.push_back(static_cast<uint8_t>(v << (8 - tail)));
    }
    out.bits = bits;
    out.start = start;
    NextFrame(data, len, start, c.pos, out.has_next, out.next);
    return true;
}

Decoder::Decoder(size_t channels, uint32_t sample_rate) {
    channels_ = std::clamp<size_t>(channels, 1, 2);
    const uint32_t rate = (sample_rate > 44100) ? 48000u
                        : (sample_rate > 32000) ? 44100u
                        : (sample_rate > 24000) ? 32000u
                                                : 24000u;

    for (size_t i = 0; i < kBlockSizes; ++i) {
        const size_t subframe_len = kFrameSamples >> i;
        size_t* offsets = sfb_offsets_[i];
        offsets[0] = 0;
        size_t band = 1;
        for (size_t f = 0; f < std::size(CRITICAL_FREQ) && band < kMaxBands; ++f) {
            if (offsets[band - 1] >= subframe_len) break;
            const size_t offset = ((subframe_len * 2 * CRITICAL_FREQ[f]) / rate + 2) & ~size_t{3};
            if (offset > offsets[band - 1]) {
                offsets[band++] = offset;
            }
            if (offset >= subframe_len) break;
        }
        offsets[band - 1] = subframe_len;
        num_sfb_[i] = band - 1;
    }

    for (size_t i = 0; i < kBlockSizes; ++i) {
        for (size_t b = 0; b < num_sfb_[i]; ++b) {
            const size_t offset = ((sfb_offsets_[i][b] + sfb_offsets_[i][b + 1] - 1) << i) >> 1;
            for (size_t x = 0; x < kBlockSizes; ++x) {
                size_t v = 0;
                while (v + 1 < kMaxBands && (sfb_offsets_[x][v + 1] << x) < offset) ++v;
                sf_offsets_[i][x][b] = v;
            }
        }
    }
    Reset();
}

void Decoder::Reset() {
    ch_[0] = ChannelState{};
    ch_[1] = ChannelState{};
}

bool Decoder::DecodeFrame(const uint8_t* data, size_t byte_len, size_t bits, std::vector<int16_t>& out) {
    Bits b{data, byte_len, 0, std::min(bits, byte_len * 8)};
    const size_t len = b.Read(kLengthBits);
    const bool ok = DecodeInternal(b, len);
    if (!ok) {
        for (size_t c = 0; c < channels_; ++c) {
            std::memset(ch_[c].out, 0, sizeof(ch_[c].out));
        }
    }
    for (size_t i = 0; i < kFrameSamples; ++i) {
        for (size_t c = 0; c < channels_; ++c) {
            out.push_back(ToI16(ch_[c].out[i]));
        }
    }
    for (size_t c = 0; c < channels_; ++c) {
        std::memmove(ch_[c].out, ch_[c].out + kFrameSamples, (kFrameSamples / 2) * sizeof(float));
    }
    return ok;
}

void Decoder::Flush(std::vector<int16_t>& out) {
    for (size_t i = 0; i < kFrameSamples / 2; ++i) {
        for (size_t c = 0; c < channels_; ++c) {
            out.push_back(ToI16(ch_[c].out[i]));
        }
    }
    Reset();
}

bool Decoder::DecodeInternal(Bits& b, size_t len) {
    if (!TileHeader(b)) return false;
    if (channels_ > 1 && b.Bit() && b.Bit()) {
        b.Read(static_cast<uint32_t>(channels_ * channels_ * 4));
    }
    b.Read(8);  // DRC gain
    if (b.Bit()) {
        if (b.Bit()) b.Read(Log2Floor(kFrameSamples * 2));
        if (b.Bit()) b.Read(Log2Floor(kFrameSamples * 2));
    }
    parsed_all_subframes_ = false;
    for (size_t c = 0; c < channels_; ++c) {
        ch_[c].decoded_samples = 0;
        ch_[c].cur_subframe = 0;
        ch_[c].reuse_sf = false;
    }
    while (!parsed_all_subframes_) {
        if (!Subframe(b)) return false;
    }
    return !b.Overread() && b.pos <= len;
}

bool Decoder::SubframeLength(Bits& b, size_t offset, size_t& out_len) const {
    if (offset == kFrameSamples - kSubframeSamples) {
        out_len = kSubframeSamples;
        return true;
    }
    const uint32_t shift = b.Bit() ? (1u + b.Read(1)) : 0u;
    const size_t len = kFrameSamples >> shift;
    if (len < kSubframeSamples) return false;
    out_len = len;
    return true;
}

bool Decoder::TileHeader(Bits& b) {
    size_t num_samples[2]{};
    bool contains[2]{};
    size_t ch_for_sub = channels_;
    size_t min_ch_len = 0;
    for (size_t c = 0; c < channels_; ++c) ch_[c].num_subframes = 0;
    const bool fixed = b.Bit();
    for (;;) {
        for (size_t c = 0; c < channels_; ++c) {
            contains[c] = (num_samples[c] == min_ch_len) &&
                          (fixed || ch_for_sub == 1 || min_ch_len == kFrameSamples - kSubframeSamples || b.Bit());
        }
        size_t sub_len = 0;
        if (!SubframeLength(b, min_ch_len, sub_len)) return false;
        min_ch_len += sub_len;
        for (size_t c = 0; c < channels_; ++c) {
            ChannelState& ch = ch_[c];
            if (contains[c]) {
                if (ch.num_subframes >= kMaxSubframes) return false;
                ch.subframe_len[ch.num_subframes++] = sub_len;
                num_samples[c] += sub_len;
                if (num_samples[c] > kFrameSamples) return false;
            } else if (num_samples[c] <= min_ch_len) {
                if (num_samples[c] < min_ch_len) {
                    ch_for_sub = 0;
                    min_ch_len = num_samples[c];
                }
                ++ch_for_sub;
            }
        }
        if (min_ch_len >= kFrameSamples || b.Overread()) break;
    }
    return !b.Overread();
}

bool Decoder::ChannelTransform(Bits& b) {
    transform_ = false;
    if (channels_ == 1) return true;
    if (b.Bit()) return false;
    if (channels_for_cur_subframe_ == 2) {
        if (b.Bit()) {
            if (b.Bit()) return false;
        } else {
            transform_ = true;
        }
    }
    if (transform_) {
        if (!b.Bit()) {
            for (size_t i = 0; i < num_bands_; ++i) transform_band_[i] = b.Bit();
        } else {
            std::fill(std::begin(transform_band_), std::end(transform_band_), true);
        }
    }
    return true;
}

bool Decoder::ScaleFactors(Bits& b) {
    const Codes& codes = GetCodes();
    for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
        const size_t c = channel_indexes_[i];
        ChannelState& ch = ch_[c];
        const size_t* sf_offs = sf_offsets_[table_idx_][ch.table_idx];
        const size_t target = 1 - ch.scale_factor_idx;
        ch.scale_factors = target;
        if (ch.reuse_sf) {
            const int32_t* from = ch.saved_scale_factors[ch.scale_factor_idx];
            for (size_t band = 0; band < num_bands_; ++band) {
                ch.saved_scale_factors[target][band] = from[sf_offs[band]];
            }
        }
        if (ch.cur_subframe == 0 || b.Bit()) {
            if (!ch.reuse_sf) {
                ch.scale_factor_step = static_cast<int32_t>(b.Read(2)) + 1;
                int32_t val = 45 / ch.scale_factor_step;
                for (size_t band = 0; band < num_bands_; ++band) {
                    val += codes.scale.Read(b.Peek32(), b.pos);
                    ch.saved_scale_factors[target][band] = val;
                }
            } else {
                size_t band = 0;
                while (band < num_bands_) {
                    const int32_t idx = codes.scale_rl.Read(b.Peek32(), b.pos);
                    uint32_t skip = 0;
                    int32_t val = 0;
                    bool negative = false;
                    if (idx == 0) {
                        const uint32_t code = b.Read(14);
                        skip = (code & 0x3Fu) >> 1;
                        val = static_cast<int32_t>(code >> 6);
                        negative = (code & 1u) == 0;
                    } else if (idx == 1) {
                        break;
                    } else {
                        skip = SCALE_RL_RUN[idx];
                        val = SCALE_RL_LEVEL[idx];
                        negative = !b.Bit();
                    }
                    band += skip;
                    if (band >= num_bands_) return false;
                    ch.saved_scale_factors[target][band] += negative ? -val : val;
                    ++band;
                }
            }
            ch.scale_factor_idx = target;
            ch.table_idx = table_idx_;
            ch.reuse_sf = true;
        }
        int32_t max_sf = (num_bands_ > 0) ? ch.saved_scale_factors[ch.scale_factors][0] : 0;
        for (size_t band = 1; band < num_bands_; ++band) {
            max_sf = std::max(max_sf, ch.saved_scale_factors[ch.scale_factors][band]);
        }
        ch.max_scale_factor = max_sf;
    }
    return true;
}

bool Decoder::Coefficients(Bits& b, size_t c) {
    const Codes& codes = GetCodes();
    const size_t table = b.Bit() ? 1 : 0;
    const uint16_t* run = (table == 1) ? COEF1_RUN : COEF0_RUN;
    const float* level = (table == 1) ? COEF1_LEVEL : COEF0_LEVEL;
    ChannelState& ch = ch_[c];
    bool rl_mode = false;
    size_t cur = 0;
    size_t num_zeros = 0;
    while ((transmit_num_vec_coeffs_ || !rl_mode) && cur + 3 < ch.num_vec_coeffs) {
        uint32_t vals[4]{};
        const int32_t idx = codes.vec4.Read(b.Peek32(), b.pos);
        if (idx < 0) {
            for (size_t i = 0; i < 4; i += 2) {
                const int32_t idx2 = codes.vec2.Read(b.Peek32(), b.pos);
                if (idx2 < 0) {
                    for (size_t j = 0; j < 2; ++j) {
                        uint32_t x = static_cast<uint32_t>(codes.vec1.Read(b.Peek32(), b.pos));
                        if (x == std::size(VEC1) - 1) x += LargeValue(b);
                        vals[i + j] = x;
                    }
                } else {
                    vals[i] = static_cast<uint32_t>(idx2 >> 4);
                    vals[i + 1] = static_cast<uint32_t>(idx2 & 0xF);
                }
            }
        } else {
            vals[0] = static_cast<uint32_t>(idx >> 12);
            vals[1] = static_cast<uint32_t>((idx >> 8) & 0xF);
            vals[2] = static_cast<uint32_t>((idx >> 4) & 0xF);
            vals[3] = static_cast<uint32_t>(idx & 0xF);
        }
        for (uint32_t v : vals) {
            if (v != 0) {
                const bool negative = !b.Bit();
                ch.coeffs[cur] = negative ? -static_cast<float>(v) : static_cast<float>(v);
                num_zeros = 0;
            } else {
                ch.coeffs[cur] = 0.0f;
                ++num_zeros;
                rl_mode = rl_mode || (num_zeros > (subframe_len_ >> 8));
            }
            ++cur;
        }
        if (b.Overread()) return false;
    }

    if (cur < subframe_len_) {
        std::fill(ch.coeffs + cur, ch.coeffs + subframe_len_, 0.0f);
        const size_t mask = subframe_len_ - 1;
        size_t offset = cur;
        while (offset < subframe_len_) {
            const int32_t code = codes.coef[table].Read(b.Peek32(), b.pos);
            if (code > 1) {
                offset += run[code];
                const bool negative = !b.Bit();
                const float v = level[code];
                ch.coeffs[offset & mask] = negative ? -v : v;
            } else if (code == 1) {
                break;
            } else {
                const int32_t value = static_cast<int32_t>(LargeValue(b));
                if (b.Bit()) {
                    if (b.Bit()) {
                        if (b.Bit()) break;
                        offset += b.Read(esc_len_) + 4;
                    } else {
                        offset += b.Read(2) + 1;
                    }
                }
                const bool negative = !b.Bit();
                ch.coeffs[offset & mask] = static_cast<float>(negative ? -value : value);
            }
            if (b.Overread()) return false;
            ++offset;
        }
    }
    return true;
}

void Decoder::InverseChannelTransform() {
    if (!transform_ || channels_for_cur_subframe_ != 2) return;
    const size_t* sfb = sfb_offsets_[table_idx_];
    for (size_t band = 0; band < num_bands_; ++band) {
        const size_t end = std::min(sfb[band + 1], subframe_len_);
        if (transform_band_[band]) {
            for (size_t y = sfb[band]; y < end; ++y) {
                const float l = ch_[0].coeffs[y];
                const float r = ch_[1].coeffs[y];
                ch_[0].coeffs[y] = l - r;
                ch_[1].coeffs[y] = l + r;
            }
        } else {
            constexpr float kScale = 181.0f / 128.0f;
            for (size_t y = sfb[band]; y < end; ++y) {
                ch_[0].coeffs[y] *= kScale;
                ch_[1].coeffs[y] *= kScale;
            }
        }
    }
}

bool Decoder::Subframe(Bits& b) {
    size_t offset = kFrameSamples;
    size_t subframe_len = kFrameSamples;
    size_t total_samples = kFrameSamples * channels_;
    for (size_t c = 0; c < channels_; ++c) {
        if (offset > ch_[c].decoded_samples) {
            offset = ch_[c].decoded_samples;
            const size_t idx = std::min(ch_[c].cur_subframe, kMaxSubframes - 1);
            subframe_len = ch_[c].subframe_len[idx];
        }
    }
    channels_for_cur_subframe_ = 0;
    for (size_t c = 0; c < channels_; ++c) {
        ChannelState& ch = ch_[c];
        total_samples -= ch.decoded_samples;
        if (offset == ch.decoded_samples && ch.cur_subframe < ch.num_subframes &&
            subframe_len == ch.subframe_len[ch.cur_subframe]) {
            total_samples -= subframe_len;
            ch.decoded_samples += subframe_len;
            channel_indexes_[channels_for_cur_subframe_++] = c;
        }
    }
    if (channels_for_cur_subframe_ == 0) return false;
    if (total_samples == 0) parsed_all_subframes_ = true;

    table_idx_ = Log2Floor(kFrameSamples / subframe_len);
    num_bands_ = num_sfb_[table_idx_];
    subframe_len_ = subframe_len;
    esc_len_ = Log2Floor(subframe_len - 1) + 1;

    if (b.Bit()) {
        size_t fill = b.Read(2);
        if (fill == 0) {
            const uint32_t len = b.Read(4);
            fill = b.Read(len) + 1;
        }
        b.pos += fill;
    }
    if (b.Bit()) return false;
    if (!ChannelTransform(b)) return false;

    bool transmit_coeffs = false;
    for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
        const size_t c = channel_indexes_[i];
        ch_[c].transmit_coefs = b.Bit();
        transmit_coeffs = transmit_coeffs || ch_[c].transmit_coefs;
    }
    if (transmit_coeffs) {
        transmit_num_vec_coeffs_ = b.Bit();
        if (transmit_num_vec_coeffs_) {
            const uint32_t num_bits = Log2Floor((subframe_len + 3) / 4) + 1;
            for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
                const size_t c = channel_indexes_[i];
                const size_t n = static_cast<size_t>(b.Read(num_bits)) << 2;
                if (n > subframe_len) return false;
                ch_[c].num_vec_coeffs = n;
            }
        } else {
            for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
                ch_[channel_indexes_[i]].num_vec_coeffs = subframe_len;
            }
        }
        int32_t quant_step = 90;
        int32_t step = b.Signed(6);
        quant_step += step;
        if (step == -32 || step == 31) {
            const bool negative = (step == -32);
            int32_t quant = 0;
            while (b.pos + 5 < b.end) {
                step = static_cast<int32_t>(b.Read(5));
                if (step != 31) break;
                quant += 31;
            }
            quant_step += negative ? -(quant + step) : (quant + step);
        }
        if (channels_for_cur_subframe_ == 1) {
            ch_[channel_indexes_[0]].quant_step = quant_step;
        } else {
            const uint32_t mod_len = b.Read(3);
            for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
                const size_t c = channel_indexes_[i];
                ch_[c].quant_step = quant_step;
                if (b.Bit()) {
                    ch_[c].quant_step += (mod_len > 0) ? (static_cast<int32_t>(b.Read(mod_len)) + 1) : 1;
                }
            }
        }
        if (!ScaleFactors(b)) return false;
    }

    for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
        const size_t c = channel_indexes_[i];
        if (ch_[c].transmit_coefs && b.pos < b.end) {
            if (!Coefficients(b, c)) return false;
        } else {
            std::fill(ch_[c].coeffs, ch_[c].coeffs + subframe_len, 0.0f);
        }
    }

    const size_t at = offset + kFrameSamples / 2;
    if (transmit_coeffs) {
        InverseChannelTransform();
        const float scale = 2.0f / static_cast<float>(subframe_len) / 32768.0f;
        const size_t* sfb = sfb_offsets_[table_idx_];
        float tmp[kFrameSamples]{};
        for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
            ChannelState& ch = ch_[channel_indexes_[i]];
            const int32_t* sf = ch.saved_scale_factors[ch.scale_factors];
            for (size_t band = 0; band < num_bands_; ++band) {
                const size_t end = std::min(sfb[band + 1], subframe_len);
                const int32_t exp = ch.quant_step - (ch.max_scale_factor - sf[band]) * ch.scale_factor_step;
                const float quant = std::pow(10.0f, static_cast<float>(exp) / 20.0f);
                for (size_t s = sfb[band]; s < end; ++s) tmp[s] = ch.coeffs[s] * quant;
            }
            ImdctHalf(tmp, subframe_len, ch.out + at, scale);
        }
    } else {
        for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
            std::fill(ch_[channel_indexes_[i]].out + at, ch_[channel_indexes_[i]].out + at + subframe_len, 0.0f);
        }
    }

    for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
        ChannelState& ch = ch_[channel_indexes_[i]];
        size_t winlen = ch.prev_block_len;
        size_t start = at - winlen / 2;
        if (subframe_len < winlen) {
            start += (winlen - subframe_len) / 2;
            winlen = subframe_len;
        }
        detail::WindowOverlapBlock(ch.out + start, winlen, GetSineWindow(winlen).data());
        ch.prev_block_len = subframe_len;
    }

    for (size_t i = 0; i < channels_for_cur_subframe_; ++i) {
        ChannelState& ch = ch_[channel_indexes_[i]];
        if (ch.cur_subframe >= ch.num_subframes) return false;
        ++ch.cur_subframe;
    }
    return !b.Overread();
}

bool DecodeXma2Packets(
    const uint8_t* data,
    size_t bytes,
    uint16_t channels,
    uint32_t sample_rate,
    std::vector<float>& out_pcm,
    uint32_t& out_frames) {
    PacketHeader hdr0{};
    if (!ParsePacketHeader(data, bytes, 0, hdr0)) return false;

    Decoder dec(channels, sample_rate);
    std::vector<int16_t> pcm_i16;
    Frame frame{};
    size_t at = kHeaderBits + hdr0.first_frame_bit;
    size_t decoded_frames = 0;
    const size_t max_frames = (bytes * 8) / 16 + 1;
    while (decoded_frames < max_frames && ReadFrame(data, bytes, at, frame)) {
        dec.DecodeFrame(frame.data.data(), frame.data.size(), frame.bits, pcm_i16);
        ++decoded_frames;
        if (!frame.has_next) break;
        at = frame.next;
    }
    if (decoded_frames == 0) return false;
    dec.Flush(pcm_i16);

    out_pcm.resize(pcm_i16.size());
    for (size_t i = 0; i < pcm_i16.size(); ++i) {
        out_pcm[i] = static_cast<float>(pcm_i16[i]) / 32768.0f;
    }
    out_frames = static_cast<uint32_t>(pcm_i16.size() / dec.Channels());
    return true;
}

}  // namespace blackwall::xma2
