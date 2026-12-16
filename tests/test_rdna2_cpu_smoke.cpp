// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/rdna2_isa.h"
#include "sx_check.h"

#include <cstdint>
#include <string_view>
#include <vector>

int main() {
    // Test 1: LookupOpcodeName(Encoding::Sopp, 1) returns non-null "s_endpgm".
    const char* name = blackwall::rdna2::LookupOpcodeName(
        blackwall::rdna2::Encoding::Sopp, 1);
    SX_REQUIRE(name != nullptr);
    SX_REQUIRE(std::string_view(name) == "s_endpgm");

    // Test 2: DecodeProgram({0xBF800000u, 0xBF810000u}) (s_nop 0, s_endpgm)
    // returns ok() with 2 Encoding::Sopp instructions (opcode == 0, opcode == 1).
    const std::vector<uint32_t> code = {0xBF800000u, 0xBF810000u};
    std::vector<blackwall::rdna2::Instruction> insts;
    blackwall::Status status = blackwall::rdna2::DecodeProgram(
        reinterpret_cast<const uint8_t*>(code.data()), code.size() * sizeof(uint32_t), insts);
    SX_REQUIRE(status.ok());
    SX_REQUIRE(insts.size() == 2);
    SX_REQUIRE(insts[0].encoding == blackwall::rdna2::Encoding::Sopp);
    SX_REQUIRE(insts[0].opcode == 0);
    SX_REQUIRE(insts[1].encoding == blackwall::rdna2::Encoding::Sopp);
    SX_REQUIRE(insts[1].opcode == 1);

    // Test 3: DecodeProgram on a 3-byte truncated buffer returns !ok().
    const uint8_t truncated[] = {0xBF, 0x80, 0x00};
    std::vector<blackwall::rdna2::Instruction> insts2;
    blackwall::Status status2 = blackwall::rdna2::DecodeProgram(
        truncated, sizeof(truncated), insts2);
    SX_REQUIRE(!status2.ok());

    return 0;
}
