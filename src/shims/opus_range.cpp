// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "opus_range.h"

namespace blackwall::audio::opus {
namespace {

// The range coder's fixed-point layout, as RFC 6716 section 4.1 states it: a
// 32-bit code word split into whole 8-bit symbols plus 7 bits of carry-over
// precision that are re-read on every normalisation step.
constexpr uint32_t kCodeBits = 32;
constexpr uint32_t kSymBits = 8;
constexpr uint32_t kSymMax = (1u << kSymBits) - 1u;
constexpr uint32_t kCodeTop = 1u << (kCodeBits - 1);
constexpr uint32_t kCodeBot = kCodeTop >> kSymBits;
constexpr uint32_t kCodeExtra = (kCodeBits - 2) % kSymBits + 1;

// The raw-bit reader packs bits into a 32-bit window, and ec_dec_uint spends 8
// of those bits through the range coder before touching the raw window.
constexpr uint32_t kWindowSize = 32;
constexpr uint32_t kUIntBits = 8;
constexpr uint32_t kBitRes = 3;

// ec_laplace_decode()'s minimum-probability floor: every magnitude beyond the
// decaying part of the distribution gets probability 1/32768, and the tail is
// 16 symbols wide.
constexpr uint32_t kLaplaceLogMinP = 0;
constexpr uint32_t kLaplaceMinP = 1u << kLaplaceLogMinP;
constexpr uint32_t kLaplaceNMin = 16;

uint32_t MinU32(uint32_t a, uint32_t b) { return a < b ? a : b; }

// Frequency of the +1 magnitude symbol given the frequency of zero. The
// remaining probability mass after the zero symbol and both uniform tails is
// scaled by the decay factor, so successive magnitudes fall geometrically.
uint32_t LaplaceFreq1(uint32_t fs0, int32_t decay) {
    const uint32_t ft = 32768u - kLaplaceMinP * (2u * kLaplaceNMin) - fs0;
    return static_cast<uint32_t>((static_cast<int32_t>(ft) * (16384 - decay)) >> 15);
}

}  // namespace

uint32_t ILog(uint32_t x) {
    uint32_t n = 0;
    while (x != 0) {
        x >>= 1;
        ++n;
    }
    return n;
}

uint32_t RangeDecoder::ReadByte() {
    if (off_ < size_) return data_[off_++];
    exhausted_ = true;
    return 0;
}

uint32_t RangeDecoder::ReadByteFromEnd() {
    // The last byte of the frame holds the first raw bits, so the reader walks
    // backwards from the end and never revisits the range coder's own bytes
    // until it has consumed the whole frame.
    return end_offs_ < size_ ? data_[size_ - 1 - end_offs_++] : 0;
}

void RangeDecoder::Init(const uint8_t* data, uint32_t size) {
    data_ = data;
    size_ = size;
    off_ = 0;
    end_offs_ = 0;
    end_window_ = 0;
    nend_bits_ = 0;
    error_ = 0;
    exhausted_ = false;

    // Nine is the number of bits already accounted for before the first symbol:
    // the eight bits of the first byte less the seven that share the next
    // byte's low bits, plus the top bit of the code word.
    nbits_total_ = kCodeBits + 1 - ((kCodeBits - kCodeExtra) / kSymBits) * kSymBits;
    rng_ = 1u << kCodeExtra;
    rem_ = ReadByte();
    val_ = rng_ - 1 - (rem_ >> (kSymBits - kCodeExtra));
    ext_ = 0;

    Normalize();
}

void RangeDecoder::Normalize() {
    // Rescale until the interval fills the high-order symbol. Each step pulls
    // the next byte in and folds its top seven bits into the code word.
    while (rng_ <= kCodeBot) {
        nbits_total_ += kSymBits;
        rng_ <<= kSymBits;

        const uint32_t previous = rem_;
        rem_ = ReadByte();
        const uint32_t sym = ((previous << kSymBits) | rem_) >> (kSymBits - kCodeExtra);

        val_ = ((val_ << kSymBits) + (kSymMax & ~sym)) & (kCodeTop - 1);
    }
}

uint32_t RangeDecoder::Decode(uint32_t ft) {
    ext_ = rng_ / ft;
    const uint32_t s = val_ / ext_;
    return ft - MinU32(s + 1, ft);
}

uint32_t RangeDecoder::DecodeBin(uint32_t ftb) {
    // ftb bits of total frequency, so no division is needed.
    ext_ = rng_ >> ftb;
    const uint32_t s = val_ / ext_;
    const uint32_t ft = 1u << ftb;
    return ft - MinU32(s + 1, ft);
}

void RangeDecoder::Update(uint32_t fl, uint32_t fh, uint32_t ft) {
    const uint32_t s = ext_ * (ft - fh);
    val_ -= s;
    rng_ = fl > 0 ? ext_ * (fh - fl) : rng_ - s;
    Normalize();
}

void RangeDecoder::UpdateBin(uint32_t fl, uint32_t fh, uint32_t ftb) {
    Update(fl, fh, 1u << ftb);
}

bool RangeDecoder::DecodeBitLogp(uint32_t logp) {
    const uint32_t r = rng_;
    const uint32_t d = val_;
    const uint32_t s = r >> logp;
    const bool one = d < s;
    if (!one) {
        val_ = d - s;
    }
    rng_ = one ? s : r - s;
    Normalize();
    return one;
}

uint32_t RangeDecoder::DecodeICDF(const uint8_t* icdf, uint32_t ftb) {
    // The table is stored inverted (icdf[k] = ft - fh[k]) so the decoder can
    // walk it downwards against val without a subtraction per entry.
    const uint32_t r = rng_ >> ftb;
    const uint32_t d = val_;
    uint32_t s = rng_;
    uint32_t t = s;
    int32_t symbol = -1;
    do {
        t = s;
        s = r * icdf[++symbol];
    } while (d < s);

    val_ = d - s;
    rng_ = t - s;
    Normalize();
    return static_cast<uint32_t>(symbol);
}

uint32_t RangeDecoder::DecodeBits(uint32_t bits) {
    if (bits == 0 || bits > 31) {
        // ec_dec_bits() is never asked for more than 25 bits; refusing wider
        // requests keeps the shift below out of undefined behaviour.
        if (bits > 31) {
            error_ = 1;
        }
        return 0;
    }

    uint32_t window = end_window_;
    int available = nend_bits_;
    if (static_cast<uint32_t>(available) < bits) {
        do {
            window |= ReadByteFromEnd() << available;
            available += static_cast<int>(kSymBits);
        } while (available <= static_cast<int>(kWindowSize - kSymBits));
    }

    const uint32_t ret = window & ((1u << bits) - 1u);
    window >>= bits;
    available -= static_cast<int>(bits);
    end_window_ = window;
    nend_bits_ = available;
    nbits_total_ += bits;
    return ret;
}

uint32_t RangeDecoder::DecodeUInt(uint32_t ft) {
    if (ft <= 1) {
        // RFC 6716 leaves ec_dec_uint() undefined for ft <= 1; every CELT call
        // site guarantees ft >= 2, so treat the degenerate case as zero.
        return 0;
    }

    uint32_t value = ft - 1;
    int ftb = static_cast<int>(ILog(value));
    if (ftb > static_cast<int>(kUIntBits)) {
        ftb -= static_cast<int>(kUIntBits);
        const uint32_t high_ft = (value >> ftb) + 1;
        const uint32_t s = Decode(high_ft);
        Update(s, s + 1, high_ft);
        const uint32_t t = (s << ftb) | DecodeBits(static_cast<uint32_t>(ftb));
        if (t <= value) {
            return t;
        }
        error_ = 1;
        return value;
    }

    ++value;
    const uint32_t s = Decode(value);
    Update(s, s + 1, value);
    return s;
}

int32_t RangeDecoder::Laplace(uint32_t fs, uint32_t decay) {
    // Sample the zero-vs-nonzero split at 15 bits of precision, then walk the
    // decaying tail. `fl` is the bottom of the current interval and `fs` its
    // width; `fm` is the sampled point, so the walk stops once the point falls
    // below the interval bottom.
    const uint32_t fm = DecodeBin(15);
    uint32_t fl = 0;
    int32_t value = 0;

    if (fm >= fs) {
        ++value;
        fl = fs;
        fs = LaplaceFreq1(fs, static_cast<int32_t>(decay));
        if (fs < kLaplaceMinP) {
            fs = kLaplaceMinP;
        }

        while (fs > kLaplaceMinP && fm >= fl + 2 * fs) {
            fs *= 2;
            fl += fs;
            fs = ((fs - 2 * kLaplaceMinP) * decay) >> 15;
            fs += kLaplaceMinP;
            ++value;
        }

        if (fs <= kLaplaceMinP) {
            const uint32_t di = (fm - fl) >> (kLaplaceLogMinP + 1);
            value += static_cast<int32_t>(di);
            fl += 2 * di * kLaplaceMinP;
        }

        if (fm < fl + fs) {
            value = -value;
        } else {
            fl += fs;
        }
    }

    Update(fl, MinU32(fl + fs, 32768u), 32768u);
    return value;
}

uint32_t RangeDecoder::Tell() const {
    return nbits_total_ - ILog(rng_);
}

uint32_t RangeDecoder::TellFrac() const {
    // Three rounds of squaring refine the interval width to 1/8th bit; `l`
    // accumulates the integer part and the three fractional bits.
    const uint32_t nbits = nbits_total_ << kBitRes;
    uint32_t l = ILog(rng_);
    uint32_t r = rng_ >> (l - 16);
    for (uint32_t i = kBitRes; i-- > 0;) {
        r = (r * r) >> 15;
        const uint32_t b = r >> 16;
        l = (l << 1) | b;
        r >>= b;
    }
    return nbits - l;
}

}  // namespace blackwall::audio::opus