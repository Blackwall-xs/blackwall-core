// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The entropy coder of RFC 6716 section 4.1, as the CELT layer of an Opus
// packet drives it.
//
// This is the decoder half only: it reads symbols out of one frame's payload
// and reports how many bits it has consumed, including the raw bits that are
// packed backwards from the end of the same frame. Every operation here follows
// the integer arithmetic RFC 6716 specifies for the range coder so that a frame
// decoded by this class makes exactly the same decisions - which band gets how
// many bits, which pulse vector a code word stands for - as a frame decoded by
// any other RFC 6716 decoder. What it is not is a second implementation of the
// encoder: the encoder in tests/test_xapu_opus.cpp exists only to feed the
// decoder known symbol sequences and pin the arithmetic from both ends.

#pragma once

#include <cstdint>

namespace blackwall::audio::opus {

// One range decoder over one Opus frame payload. `Init` reads the first byte
// and normalises, after which every symbol costs exactly what RFC 6716 says it
// costs.
class RangeDecoder {
public:
    void Init(const uint8_t* data, uint32_t size);

    // ec_decode(): the 16-bit value fs that falls inside the symbol's interval.
    // The caller follows it with `Update` using the interval it found.
    uint32_t Decode(uint32_t ft);
    // ec_decode_bin(): `Decode` with ft = 2**ftb, without the division.
    uint32_t DecodeBin(uint32_t ftb);
    // ec_dec_update(): narrows the interval to [fl, fh) of `ft`.
    void Update(uint32_t fl, uint32_t fh, uint32_t ft);
    void UpdateBin(uint32_t fl, uint32_t fh, uint32_t ftb);

    // ec_dec_bit_logp(): one binary symbol whose "1" has probability 2**-logp.
    bool DecodeBitLogp(uint32_t logp);
    // ec_dec_icdf(): one symbol of the table-described context `icdf` with
    // ft = 2**ftb, where icdf[k] = 2**ftb - fh[k] and the table ends in 0.
    uint32_t DecodeICDF(const uint8_t* icdf, uint32_t ftb);
    // ec_dec_bits(): `bits` raw bits, least significant first, read backwards
    // from the end of the frame.
    uint32_t DecodeBits(uint32_t bits);
    // ec_dec_uint(): one of `ft` equiprobable values, using the range coder for
    // up to 8 high bits and raw bits for the rest.
    uint32_t DecodeUInt(uint32_t ft);
    // ec_laplace_decode(): a signed residual whose magnitude decays with
    // probability `decay`/16384 per step and whose zero symbol has frequency
    // `fs` out of 32768. This is the model the coarse band energy is read with.
    int32_t Laplace(uint32_t fs, uint32_t decay);

    // ec_tell(): a conservative whole-bit count of what this frame has used.
    uint32_t Tell() const;
    // ec_tell_frac(): the same count in 1/8th bits.
    uint32_t TellFrac() const;
    // The frame payload length this decoder was initialised over.
    uint32_t Size() const { return size_; }
    // Adds whole bits to the tell count without reading anything. The CELT
    // layer uses this once it has decided a frame is silent and must pretend
    // the remaining payload was consumed.
    void AdvanceTell(uint32_t whole_bits) {
        const uint32_t current = Tell();
        if (whole_bits > current) {
            nbits_total_ += whole_bits - current;
        }
    }

    // The range coder's own state word. The CELT layer uses it to seed the
    // pseudo-random folding noise, so it is part of the decoded output.
    uint32_t rng() const { return rng_; }

    bool Ok() const { return error_ == 0; }
    // True once the forward reader was asked for a byte the frame does not
    // hold. Reading past the end is not a fault - RFC 6716 lets the code word
    // carry its own eight-bit tail - so the byte reads as zero and the caller
    // can still tell that the frame has run out of entropy.
    bool Exhausted() const { return exhausted_; }

private:
    void Normalize();
    uint32_t ReadByte();
    uint32_t ReadByteFromEnd();

    const uint8_t* data_ = nullptr;
    uint32_t size_ = 0;
    uint32_t off_ = 0;      // next byte the range coder reads forward
    uint32_t end_offs_ = 0; // next byte the raw-bit reader takes from the back
    uint32_t rng_ = 0;
    uint32_t val_ = 0;
    uint32_t ext_ = 0;      // rng/ft of the last Decode, consumed by Update
    uint32_t rem_ = 0;      // the byte whose unused bits carry over
    uint32_t nbits_total_ = 0;
    uint32_t end_window_ = 0;
    int nend_bits_ = 0;
    uint32_t error_ = 0;
    bool exhausted_ = false;  // a forward byte read ran off the end
};

// The integer logarithm RFC 6716's bit accounting uses: the number of bits
// needed to hold `x`, so ILog(0) == 0 and ILog(1) == 1.
uint32_t ILog(uint32_t x);

}  // namespace blackwall::audio::opus