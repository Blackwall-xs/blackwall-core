// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #1002: the AVX2 16-lane rANS BCPack decoder and the BMI2 BC7
// packed-history reconstruction path, pinned bit for bit against the scalar
// reference decoder over BC1, BC3, BC4, BC5, BC6H and BC7 vectors, including
// long fragments, multi-fragment lane boundaries and forced scalar fallback.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "bcpack_test_vectors.h"
#include "bcpack_tables.h"
#include "blackwall/io/bcpack.h"
#include "blackwall/io/dstorage_codec.h"
#include "sx_check.h"

namespace {

using blackwall::io::BcPackFastPathStats;
using blackwall::io::BcPackFormat;
using blackwall::io::BcPackHeader;
using blackwall::io::BcPackSymbols;

BcPackFormat FormatOf(uint32_t bc) {
    switch (bc) {
        case 1: return BcPackFormat::kBc1;
        case 3: return BcPackFormat::kBc3;
        case 4: return BcPackFormat::kBc4;
        case 5: return BcPackFormat::kBc5;
        case 6: return BcPackFormat::kBc6;
        default: return BcPackFormat::kBc7;
    }
}

void SetEnvValue(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

struct VectorResult {
    std::vector<uint8_t> stream;
    std::vector<uint8_t> records;
};

bool BuildVector(uint32_t bc, uint32_t blocks, uint32_t fragments, uint32_t seed,
                 VectorResult& out) {
    return bcpack_test::BuildBcPackVectorRetry(bc, blocks, fragments, seed, out.stream,
                                               out.records);
}

// Decodes a stream with the forced scalar decoder and with the accelerated
// decoder and requires byte-exact parity of the records, the consumed count
// and the reconstructed blocks.
void CheckParity(uint32_t bc, uint32_t blocks, uint32_t fragments, uint32_t seed,
                 bool require_vector, bool require_bc7_fast) {
    VectorResult vector;
    SX_REQUIRE(BuildVector(bc, blocks, fragments, seed, vector));
    BcPackHeader header;
    header.format = FormatOf(bc);
    header.block_count = blocks;

    blackwall::io::SetBcPackFastPathOverride(0);
    blackwall::io::ResetBcPackFastPathStats();
    BcPackSymbols scalar_symbols;
    SX_REQUIRE(blackwall::io::DecodeBcPackSymbols(vector.stream.data(), vector.stream.size(),
                                                  header, scalar_symbols)
                   .ok());
    std::vector<uint8_t> scalar_blocks;
    SX_REQUIRE(blackwall::io::DecodeBcPackBlocks(scalar_symbols, scalar_blocks).ok());
    const BcPackFastPathStats scalar_stats =
        blackwall::io::BcPackFastPathStatsSnapshot();
    SX_REQUIRE(scalar_stats.rans_vector_rounds == 0);
    SX_REQUIRE(scalar_stats.bc7_fast_blocks == 0);
    if (bc == 7) {
        SX_REQUIRE(scalar_stats.bc7_scalar_blocks == blocks);
    }

    blackwall::io::SetBcPackFastPathOverride(1);
    blackwall::io::ResetBcPackFastPathStats();
    BcPackSymbols fast_symbols;
    SX_REQUIRE(blackwall::io::DecodeBcPackSymbols(vector.stream.data(), vector.stream.size(),
                                                  header, fast_symbols)
                   .ok());
    std::vector<uint8_t> fast_blocks;
    SX_REQUIRE(blackwall::io::DecodeBcPackBlocks(fast_symbols, fast_blocks).ok());
    const BcPackFastPathStats fast_stats = blackwall::io::BcPackFastPathStatsSnapshot();

    SX_REQUIRE(scalar_symbols.records == vector.records);
    SX_REQUIRE(fast_symbols.records == scalar_symbols.records);
    SX_REQUIRE(fast_symbols.consumed == scalar_symbols.consumed);
    SX_REQUIRE(!scalar_blocks.empty());
    SX_REQUIRE(fast_blocks == scalar_blocks);

    const bool avx2 = blackwall::io::BcPackCpuSupportsAvx2();
    const bool bmi2 = blackwall::io::BcPackCpuSupportsBmi2();
    if (bc == 6 || bc == 7) {
        if (avx2) {
            SX_REQUIRE(fast_stats.rans_vector_rounds > 0);
            if (require_vector) {
                SX_REQUIRE(fast_stats.rans_scalar_rounds > 0);
            }
        } else {
            SX_REQUIRE(fast_stats.rans_vector_rounds == 0);
        }
    } else {
        SX_REQUIRE(fast_stats.rans_vector_rounds == 0);
    }
    if (bc == 7) {
        if (avx2 && bmi2) {
            SX_REQUIRE(fast_stats.bc7_fast_blocks == blocks);
            SX_REQUIRE(fast_stats.bc7_scalar_blocks == 0);
        } else {
            SX_REQUIRE(fast_stats.bc7_fast_blocks == 0);
            SX_REQUIRE(fast_stats.bc7_scalar_blocks == blocks);
        }
        if (require_bc7_fast) {
            SX_REQUIRE(!(avx2 && bmi2) || fast_stats.bc7_fast_blocks == blocks);
        }
    }
    (void)bmi2;
}

void TestSwitchAndDispatch() {
    const bool avx2 = blackwall::io::BcPackCpuSupportsAvx2();
    const bool bmi2 = blackwall::io::BcPackCpuSupportsBmi2();
    VectorResult vector;
    SX_REQUIRE(BuildVector(7, 24, 1, 0x1002u, vector));
    BcPackHeader header;
    header.format = BcPackFormat::kBc7;
    header.block_count = 24;

    // The switch is exact 1.  Every other spelling leaves the scalar path.
    blackwall::io::SetBcPackFastPathOverride(-1);
    SetEnvValue(blackwall::io::kBcPackAvx2Switch, "1");
    blackwall::io::ResetBcPackFastPathStats();
    BcPackSymbols symbols;
    SX_REQUIRE(blackwall::io::DecodeBcPackSymbols(vector.stream.data(), vector.stream.size(),
                                                  header, symbols)
                   .ok());
    std::vector<uint8_t> blocks;
    SX_REQUIRE(blackwall::io::DecodeBcPackBlocks(symbols, blocks).ok());
    BcPackFastPathStats stats = blackwall::io::BcPackFastPathStatsSnapshot();
    if (avx2) {
        SX_REQUIRE(stats.rans_vector_rounds > 0);
    }
    if (avx2 && bmi2) {
        SX_REQUIRE(stats.bc7_fast_blocks == 24);
    }

    for (const char* spelling : {"", "0", "true", "yes", "on"}) {
        SetEnvValue(blackwall::io::kBcPackAvx2Switch, spelling);
        blackwall::io::ResetBcPackFastPathStats();
        BcPackSymbols scalar_symbols;
        SX_REQUIRE(blackwall::io::DecodeBcPackSymbols(vector.stream.data(), vector.stream.size(),
                                                      header, scalar_symbols)
                       .ok());
        std::vector<uint8_t> scalar_blocks;
        SX_REQUIRE(blackwall::io::DecodeBcPackBlocks(scalar_symbols, scalar_blocks).ok());
        stats = blackwall::io::BcPackFastPathStatsSnapshot();
        SX_REQUIRE(stats.rans_vector_rounds == 0);
        SX_REQUIRE(stats.bc7_fast_blocks == 0);
        SX_REQUIRE(scalar_blocks == blocks);
    }
    SetEnvValue(blackwall::io::kBcPackAvx2Switch, nullptr);

    // The override forces scalar and accelerated independently of the switch.
    blackwall::io::SetBcPackFastPathOverride(0);
    SX_REQUIRE(blackwall::io::BcPackFastPathOverride() == 0);
    SX_REQUIRE(!blackwall::io::BcPackAccelerationEnabled());
    SX_REQUIRE(std::strcmp(blackwall::io::BcPackFastPathName(), "scalar") == 0);
    blackwall::io::SetBcPackFastPathOverride(1);
    SX_REQUIRE(blackwall::io::BcPackFastPathOverride() == 1);
    const char* name = blackwall::io::BcPackFastPathName();
    if (avx2 && bmi2) {
        SX_REQUIRE(std::strcmp(name, "avx2+bmi2") == 0);
    } else if (avx2) {
        SX_REQUIRE(std::strcmp(name, "avx2") == 0);
    } else {
        SX_REQUIRE(std::strcmp(name, "scalar") == 0);
    }
    blackwall::io::SetBcPackFastPathOverride(-1);
}

void TestErrorParity() {
    // A stream with an unused BC7 control word must fail identically on both
    // paths with the scalar message.
    size_t dead_index = 4096;
    for (size_t i = 0; i < 512; ++i) {
        if (kBcPackCtrl7[i] == 0) {
            dead_index = i;
            break;
        }
    }
    SX_REQUIRE(dead_index < 512);
    BcPackSymbols symbols;
    symbols.format = BcPackFormat::kBc7;
    symbols.block_count = 1;
    symbols.lanes = 16;
    symbols.per = 2;
    symbols.stride = 32;
    symbols.records.assign(32, 0);
    symbols.records[30] = static_cast<uint8_t>(dead_index & 31u);
    symbols.records[31] = static_cast<uint8_t>((dead_index >> 5) & 15u);

    blackwall::io::SetBcPackFastPathOverride(0);
    std::vector<uint8_t> scalar_blocks;
    const blackwall::Status scalar_status =
        blackwall::io::DecodeBcPackBlocks(symbols, scalar_blocks);
    blackwall::io::SetBcPackFastPathOverride(1);
    std::vector<uint8_t> fast_blocks;
    const blackwall::Status fast_status =
        blackwall::io::DecodeBcPackBlocks(symbols, fast_blocks);
    SX_REQUIRE(!scalar_status.ok());
    SX_REQUIRE(!fast_status.ok());
    SX_REQUIRE(scalar_status.code == fast_status.code);
    SX_REQUIRE(scalar_status.message == fast_status.message);
    blackwall::io::SetBcPackFastPathOverride(-1);

    // A truncated stream fails the same way on both paths.
    VectorResult vector;
    SX_REQUIRE(BuildVector(7, 16, 1, 0x7002u, vector));
    std::vector<uint8_t> truncated(vector.stream.begin(), vector.stream.end() - 3);
    BcPackHeader header;
    header.format = BcPackFormat::kBc7;
    header.block_count = 16;
    BcPackSymbols scalar_symbols;
    blackwall::io::SetBcPackFastPathOverride(0);
    const blackwall::Status scalar_sym = blackwall::io::DecodeBcPackSymbols(
        truncated.data(), truncated.size(), header, scalar_symbols);
    BcPackSymbols fast_symbols;
    blackwall::io::SetBcPackFastPathOverride(1);
    const blackwall::Status fast_sym = blackwall::io::DecodeBcPackSymbols(
        truncated.data(), truncated.size(), header, fast_symbols);
    SX_REQUIRE(scalar_sym.ok() == fast_sym.ok());
    SX_REQUIRE(scalar_sym.code == fast_sym.code);
    SX_REQUIRE(scalar_sym.message == fast_sym.message);
    if (!scalar_sym.ok()) {
        SX_REQUIRE(scalar_symbols.records == fast_symbols.records);
    }
    blackwall::io::SetBcPackFastPathOverride(-1);
}

// Issue #1079: the BC number dispatch for BC2 (16-byte blocks, DXGI 74) and
// BC6H_SF16 (BC number 8, the same BC6H record decoder, DXGI 96). BC2 has no
// rANS record decoder here and says so; BC6H_SF16 decodes bit for bit through
// the BC6H path.
void TestFormatDispatch() {
    uint32_t block_bytes = 0;
    uint32_t dxgi = 0;
    SX_REQUIRE(blackwall::io::DsBcPackBlockBytes(2u, &block_bytes) && block_bytes == 16u);
    SX_REQUIRE(blackwall::io::DsBcPackDxgiFormat(2u, &dxgi) && dxgi == 74u);
    SX_REQUIRE(blackwall::io::DsBcPackBlockBytes(8u, &block_bytes) && block_bytes == 16u);
    SX_REQUIRE(blackwall::io::DsBcPackDxgiFormat(8u, &dxgi) && dxgi == 96u);
    SX_REQUIRE(blackwall::io::DsBcPackDxgiFormat(6u, &dxgi) && dxgi == 95u);
    uint32_t block_count = 0;
    SX_REQUIRE(blackwall::io::DsBcPackBlockCount(2u, 32u, &block_count) && block_count == 2u);
    SX_REQUIRE(blackwall::io::DsBcPackBlockCount(8u, 32u, &block_count) && block_count == 2u);
    SX_REQUIRE(!blackwall::io::DsBcPackDxgiFormat(0u, &dxgi));
    SX_REQUIRE(!blackwall::io::DsBcPackDxgiFormat(9u, &dxgi));

    // BC2 has no record decoder, and the dispatch refuses it before touching
    // the stream.
    const uint8_t byte = 0;
    std::vector<uint8_t> bc2_blocks;
    const blackwall::Status bc2_status =
        blackwall::io::DsDecodeBcPack(2u, &byte, 1u, 1u, bc2_blocks);
    SX_REQUIRE(!bc2_status.ok());
    SX_REQUIRE(bc2_status.code == blackwall::StatusCode::UnsupportedFormat);
    SX_REQUIRE(bc2_blocks.empty());

    // BC6H_SF16 decodes the BC6H records identically to BC6H_UF16.
    VectorResult vector;
    SX_REQUIRE(BuildVector(6u, 16u, 1u, 0x8002u, vector));
    std::vector<uint8_t> uf16;
    std::vector<uint8_t> sf16;
    SX_REQUIRE(blackwall::io::DsDecodeBcPack(6u, vector.stream.data(), vector.stream.size(),
                                             16u, uf16).ok());
    SX_REQUIRE(blackwall::io::DsDecodeBcPack(8u, vector.stream.data(), vector.stream.size(),
                                             16u, sf16).ok());
    SX_REQUIRE(uf16.size() == 16u * 16u);
    SX_REQUIRE(uf16 == sf16);
}

}  // namespace

int main() {
    std::printf("[test_bcpack] avx2=%d bmi2=%d\n",
                blackwall::io::BcPackCpuSupportsAvx2() ? 1 : 0,
                blackwall::io::BcPackCpuSupportsBmi2() ? 1 : 0);
    TestSwitchAndDispatch();
    TestErrorParity();
    TestFormatDispatch();

    const uint32_t formats[] = {1, 3, 4, 5, 6, 7};
    for (uint32_t bc : formats) {
        // Short vectors: the fragment headers and the tail boundaries fall
        // back to the scalar schedule.
        CheckParity(bc, 8, 1, 0x1002u + bc, false, false);
        // Long vectors: the two-byte fragment length is used.
        CheckParity(bc, 320, 1, 0x2002u + bc, true, false);
        // Several fragments per lane: every fragment boundary returns to the
        // scalar schedule and the vector path re-enters after it.
        CheckParity(bc, 128, 3, 0x3002u + bc, true, false);
    }

    // Every unused and used BC7 control word layout over a history that wraps:
    // 512 blocks cycle through all 285 valid control words and cross the
    // 256-block reference history window.
    CheckParity(7, 512, 1, 0x4002u, true, true);
    CheckParity(7, 96, 4, 0x5002u, true, true);
    // BC6H covers all fourteen modes and the partition field.
    CheckParity(6, 512, 1, 0x6002u, true, true);

    blackwall::io::SetBcPackFastPathOverride(-1);
    blackwall::io::ResetBcPackFastPathStats();
    std::printf("[test_bcpack] BCPack fast path parity passed.\n");
    return 0;
}
