// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the x86-64 prologue relocator (Issue #684).
// Device-free: only decodes and relocates bytes in memory.

#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/runtime/x64_prologue_relocator.h"
#include "sx_check.h"

namespace {

using blackwall::runtime::RelocateX64Prologue;
using blackwall::runtime::ValidatePrologueBytes;
using blackwall::Status;
using blackwall::StatusCode;

// Reads a little-endian uint32 from `p`.
uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// Reads a little-endian uint64 from `p`.
uint64_t ReadU64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

constexpr uint64_t kSrcVa = 0x1000ull;
constexpr uint64_t kTrampolineVa = 0x2000ull;

}  // namespace

int main() {
    // ------------------------------------------------------------------
    // ValidatePrologueBytes: exact match
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0x48, 0x8B, 0x05, 0x01, 0x00, 0x00, 0x00};
        SX_REQUIRE(ValidatePrologueBytes(code, 7, code, nullptr, 7));
        SX_REQUIRE(!ValidatePrologueBytes(code, 7, code, nullptr, 8)); // code too short
    }

    // ValidatePrologueBytes: masked wildcard match
    {
        const uint8_t code[] = {0x48, 0x8B, 0x05, 0x99, 0x00, 0x00, 0x00};
        const uint8_t expected[] = {0x48, 0x8B, 0x05, 0x00, 0x00, 0x00, 0x00};
        const uint8_t mask[] = {0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};
        SX_REQUIRE(ValidatePrologueBytes(code, 7, expected, mask, 7));
    }

    // ValidatePrologueBytes: mismatch fail-closed
    {
        const uint8_t code[] = {0x48, 0x8B, 0x05, 0x01, 0x00, 0x00, 0x00};
        const uint8_t expected[] = {0x48, 0x89, 0x05, 0x01, 0x00, 0x00, 0x00};
        SX_REQUIRE(!ValidatePrologueBytes(code, 7, expected, nullptr, 7));
    }

    // ValidatePrologueBytes: fail-closed inputs
    {
        const uint8_t code[] = {0x48, 0x8B, 0x05};
        const uint8_t expected[] = {0x48};
        SX_REQUIRE(!ValidatePrologueBytes(nullptr, 3, expected, nullptr, 1));
        SX_REQUIRE(!ValidatePrologueBytes(code, 3, nullptr, nullptr, 1));
        SX_REQUIRE(!ValidatePrologueBytes(code, 3, expected, nullptr, 0));
        SX_REQUIRE(!ValidatePrologueBytes(code, 2, expected, nullptr, 3));
    }

    // ------------------------------------------------------------------
    // Helper: relocate a single prologue instruction and check the result.
    // ------------------------------------------------------------------
    auto relocate_one = [](const uint8_t* code, size_t len, size_t min_patch,
                           std::vector<uint8_t>& out, size_t& stolen) {
        return RelocateX64Prologue(code, len, kSrcVa, kTrampolineVa, min_patch,
                                   &out, &stolen);
    };

    // ------------------------------------------------------------------
    // lea rax, [rip+disp32] -> 48 8D 05 <disp32>, target = 0x1100
    // insn_end = 7, old_disp32 = 0x1100 - 0x1000 - 7 = 0xF9
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0x48, 0x8D, 0x05, 0xF9, 0x00, 0x00, 0x00};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const blackwall::Status st = relocate_one(code, 7, 7, out, stolen);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(stolen == 7);
        // Copied instruction bytes, patched disp32, then jump-back stub.
        // Expected trampoline: 48 8D 05 <new_disp32> FF 25 00 00 00 00 <target8>
        // new_disp32 = 0x1100 - (0x2000 + 7) = -0xF07 = 0xFFFFF0F9
        SX_REQUIRE(out.size() == 7 + 6 + 8);
        SX_REQUIRE(out[0] == 0x48 && out[1] == 0x8D && out[2] == 0x05);
        SX_REQUIRE(ReadU32(&out[3]) == 0xFFFFF0F9u);
        // Jump-back stub.
        SX_REQUIRE(out[7] == 0xFF && out[8] == 0x25 &&
                   out[9] == 0x00 && out[10] == 0x00 &&
                   out[11] == 0x00 && out[12] == 0x00);
        SX_REQUIRE(ReadU64(&out[13]) == kSrcVa + 7);
    }

    // ------------------------------------------------------------------
    // mov rcx, [rip+disp32] -> 48 8B 0D <disp32>, target = 0x1200
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0x48, 0x8B, 0x0D, 0xFC, 0x01, 0x00, 0x00};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const blackwall::Status st = relocate_one(code, 7, 7, out, stolen);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(stolen == 7);
        // old_disp32 = 0x1FC, target = 0x1000 + 7 + 0x1FC = 0x1203,
        // relocated disp32 = 0x1203 - (0x2000 + 7) = 0xFFFFF1FC.
        SX_REQUIRE(ReadU32(&out[3]) == 0xFFFFF1FCu);
        SX_REQUIRE(out.size() == 21);
        SX_REQUIRE(ReadU64(&out[13]) == kSrcVa + 7);
    }

    // ------------------------------------------------------------------
    // call rel32 (E8), target = 0x1300
    // insn_end = 5, old_disp32 = 0x1300 - 0x1000 - 5 = 0x2FB
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0xE8, 0xFB, 0x02, 0x00, 0x00};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const blackwall::Status st = relocate_one(code, 5, 5, out, stolen);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(stolen == 5);
        SX_REQUIRE(out.size() == 5 + 6 + 8);
        SX_REQUIRE(out[0] == 0xE8);
        SX_REQUIRE(ReadU32(&out[1]) == 0xFFFFF2FBu); // 0x1300 - (0x2000 + 5)
        SX_REQUIRE(ReadU64(&out[11]) == kSrcVa + 5);
    }

    // ------------------------------------------------------------------
    // jmp rel32 (E9), target = 0x1400
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0xE9, 0xFB, 0x03, 0x00, 0x00};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const blackwall::Status st = relocate_one(code, 5, 5, out, stolen);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(stolen == 5);
        SX_REQUIRE(out[0] == 0xE9);
        SX_REQUIRE(ReadU32(&out[1]) == 0xFFFFF3FBu); // 0x1400 - (0x2000 + 5)
        SX_REQUIRE(ReadU64(&out[11]) == kSrcVa + 5);
    }

    // ------------------------------------------------------------------
    // jcc rel32 (0F 84), target = 0x1500
    // insn_end = 6, old_disp32 = 0x1500 - 0x1000 - 6 = 0x4FA
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0x0F, 0x84, 0xFA, 0x04, 0x00, 0x00};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const Status st = relocate_one(code, 6, 6, out, stolen);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(stolen == 6);
        SX_REQUIRE(out[0] == 0x0F && out[1] == 0x84);
        SX_REQUIRE(ReadU32(&out[2]) == 0xFFFFF4FAu); // 0x1500 - (0x2000 + 6)
        SX_REQUIRE(ReadU64(&out[12]) == kSrcVa + 6);
    }

    // ------------------------------------------------------------------
    // Verify relocated disp32 points to the exact original target_va:
    // trampoline_va + insn_end + new_disp32 == target_va
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0x48, 0x8D, 0x05, 0xF9, 0x00, 0x00, 0x00};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        SX_REQUIRE(RelocateX64Prologue(code, 7, kSrcVa, kTrampolineVa, 7, &out,
                                       &stolen)
                       .ok());
        const int32_t new_disp = static_cast<int32_t>(ReadU32(&out[3]));
        const uint64_t computed = kTrampolineVa + 7 + static_cast<uint64_t>(new_disp);
        SX_REQUIRE(computed == 0x1100ull);
    }

    // ------------------------------------------------------------------
    // Fail-closed: new_disp64 overflows int32 range
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0xE8, 0x00, 0x00, 0x00, 0x00};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const Status st = RelocateX64Prologue(
            code, 5, kSrcVa, 0xFFFFFFFFF000ull, 5, &out, &stolen);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(st.code == StatusCode::InvalidArgument);
    }

    // ------------------------------------------------------------------
    // Fail-closed: truncated instruction
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0x48, 0x8D, 0x05, 0xF9}; // lea, missing disp32 bytes
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const Status st = RelocateX64Prologue(code, 4, kSrcVa, kTrampolineVa, 7,
                                              &out, &stolen);
        SX_REQUIRE(!st.ok());
    }

    // ------------------------------------------------------------------
    // Fail-closed: unsupported / short branch instruction
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0xEB, 0x04}; // short jmp
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const Status st = RelocateX64Prologue(code, 2, kSrcVa, kTrampolineVa, 7,
                                              &out, &stolen);
        SX_REQUIRE(!st.ok());
    }
    {
        const uint8_t code[] = {0xCC}; // int3, unsupported
        std::vector<uint8_t> out;
        size_t stolen = 0;
        const Status st = RelocateX64Prologue(code, 1, kSrcVa, kTrampolineVa, 1,
                                              &out, &stolen);
        SX_REQUIRE(!st.ok());
    }

    // ------------------------------------------------------------------
    // Fail-closed: bad input
    // ------------------------------------------------------------------
    {
        const uint8_t code[] = {0x90};
        std::vector<uint8_t> out;
        size_t stolen = 0;
        SX_REQUIRE(!RelocateX64Prologue(nullptr, 1, kSrcVa, kTrampolineVa, 1,
                                        &out, &stolen)
                        .ok());
        SX_REQUIRE(!RelocateX64Prologue(code, 1, kSrcVa, kTrampolineVa, 1,
                                        nullptr, &stolen)
                        .ok());
        SX_REQUIRE(!RelocateX64Prologue(code, 1, kSrcVa, kTrampolineVa, 1,
                                        &out, nullptr)
                        .ok());
        SX_REQUIRE(!RelocateX64Prologue(code, 1, kSrcVa, kTrampolineVa, 0,
                                        &out, &stolen)
                        .ok());
        SX_REQUIRE(!RelocateX64Prologue(code, 1, kSrcVa, kTrampolineVa, 2,
                                        &out, &stolen)
                        .ok()); // src_len < min_patch_bytes
    }

    std::cout << "[test_x64_prologue_relocator] PASSED\n";
    return 0;
}
