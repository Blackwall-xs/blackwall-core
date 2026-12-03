#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::rdna2 {

enum class Encoding : uint8_t {
    Sop2,
    Sopk,
    Sop1,
    Sopc,
    Sopp,
    Smem,
    Vop2,
    Vop1,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ds,
    Mubuf,
    Mtbuf,
    Mimg,
    Exp,
    Flat,
    Global,
    Scratch,
};

struct Instruction {
    size_t offset = 0;
    Encoding encoding = Encoding::Sop1;
    uint16_t opcode = 0;
    std::vector<uint32_t> words;
    const char* name = nullptr;
};

const char* LookupOpcodeName(Encoding encoding, uint16_t opcode);

// Decodes all GFX10/RDNA2 instructions reachable via control flow from offset 0.
Status DecodeProgram(const uint8_t* code, size_t size, std::vector<Instruction>& out_insts);

}  // namespace blackwall::rdna2
