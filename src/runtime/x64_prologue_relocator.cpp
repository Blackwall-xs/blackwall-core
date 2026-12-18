// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/x64_prologue_relocator.h"

#include <cstdint>
#include <vector>

namespace blackwall::runtime {

namespace {

// Legacy instruction prefixes.
bool IsLegacyPrefix(uint8_t b) {
    switch (b) {
        case 0x66:
        case 0x67:
        case 0xF0:
        case 0xF2:
        case 0xF3:
        case 0x2E:
        case 0x3E:
        case 0x26:
        case 0x36:
        case 0x64:
        case 0x65:
            return true;
        default:
            return false;
    }
}

bool IsRexPrefix(uint8_t b) { return (b & 0xF0) == 0x40; }

// Reads a little-endian signed int32 from `p`.
int32_t ReadDisp32(const uint8_t* p) {
    return static_cast<int32_t>(static_cast<uint32_t>(p[0]) |
                                (static_cast<uint32_t>(p[1]) << 8) |
                                (static_cast<uint32_t>(p[2]) << 16) |
                                (static_cast<uint32_t>(p[3]) << 24));
}

// Writes `v` as a little-endian int32 into `p`.
void WriteDisp32(uint8_t* p, int32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

}  // namespace

bool ValidatePrologueBytes(const uint8_t* code, size_t code_len,
                           const uint8_t* expected, const uint8_t* mask,
                           size_t expected_len) noexcept {
    if (code == nullptr || expected == nullptr || expected_len == 0 ||
        code_len < expected_len) {
        return false;
    }
    for (size_t i = 0; i < expected_len; ++i) {
        const uint8_t c = code[i];
        const uint8_t e = expected[i];
        if (mask != nullptr) {
            if ((c & mask[i]) != (e & mask[i])) {
                return false;
            }
        } else if (c != e) {
            return false;
        }
    }
    return true;
}

Status RelocateX64Prologue(const uint8_t* src_code, size_t src_len,
                           uint64_t src_va, uint64_t trampoline_va,
                           size_t min_patch_bytes, std::vector<uint8_t>* out_trampoline,
                           size_t* out_stolen_bytes) noexcept {
    if (src_code == nullptr || out_trampoline == nullptr || out_stolen_bytes == nullptr ||
        min_patch_bytes == 0 || src_len < min_patch_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "bad relocation input");
    }

    // Build the trampoline in a local buffer and hand it to the caller only
    // on success, so a failure leaves both output parameters untouched.
    std::vector<uint8_t> trampoline;
    size_t stolen_bytes = 0;
    size_t cursor = 0;

    while (stolen_bytes < min_patch_bytes) {
        if (cursor >= src_len) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "prologue too short for min_patch_bytes");
        }

        size_t insn_start = cursor;
        size_t remaining = src_len - cursor;

        // Legacy prefixes.
        size_t prefix_len = 0;
        bool has_66 = false;
        while (prefix_len < remaining && IsLegacyPrefix(src_code[cursor + prefix_len])) {
            if (src_code[cursor + prefix_len] == 0x66) {
                has_66 = true;
            }
            ++prefix_len;
        }
        cursor += prefix_len;
        if (cursor >= src_len) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "truncated instruction after prefixes");
        }

        // Optional REX.
        size_t rex_len = 0;
        bool rex_w = false;
        if (IsRexPrefix(src_code[cursor])) {
            rex_len = 1;
            rex_w = (src_code[cursor] & 0x08) != 0;
            ++cursor;
        }
        if (cursor >= src_len) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "truncated instruction after REX");
        }

        const uint8_t op = src_code[cursor];
        size_t opcode_bytes = 1;
        bool rel32_insn = false;
        size_t disp_offset = 0;   // offset from insn start to disp32 field
        size_t imm_size = 0;
        bool has_modrm = false;
        size_t modrm_offset = 0;

        auto fail = [&](StatusCode code, const char* msg) {
            return Status::Error(code, msg);
        };

        // Two-byte 0x0F escape.
        if (op == 0x0F) {
            opcode_bytes = 2;
            if (remaining < prefix_len + rex_len + 2) {
                return fail(StatusCode::InvalidArgument, "truncated 0x0F opcode");
            }
            const uint8_t op2 = src_code[cursor + 1];
            if (op2 >= 0x80 && op2 <= 0x8F) {
                // rel32 jcc.
                rel32_insn = true;
                disp_offset = prefix_len + rex_len + 2;
                imm_size = 0;
                opcode_bytes = 2;
            } else if (op2 == 0x1F) {
                // Multi-byte NOP with ModRM.
                has_modrm = true;
                modrm_offset = prefix_len + rex_len + 2;
            } else if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF ||
                       op2 == 0xAF) {
                has_modrm = true;
                modrm_offset = prefix_len + rex_len + 2;
            } else {
                return fail(StatusCode::NotImplemented, "unsupported 0x0F opcode");
            }
        } else {
            switch (op) {
                case 0x50:
                case 0x51:
                case 0x52:
                case 0x53:
                case 0x54:
                case 0x55:
                case 0x56:
                case 0x57:
                case 0x58:
                case 0x59:
                case 0x5A:
                case 0x5B:
                case 0x5C:
                case 0x5D:
                case 0x5E:
                case 0x5F:
                case 0x90:
                case 0xC3:
                    // 1-byte instructions: push/pop, nop, ret.
                    break;
                case 0xE8:
                case 0xE9:
                    // rel32 call/jmp.
                    rel32_insn = true;
                    disp_offset = prefix_len + rex_len + 1;
                    break;
                case 0xB8:
                case 0xB9:
                case 0xBA:
                case 0xBB:
                case 0xBC:
                case 0xBD:
                case 0xBE:
                case 0xBF:
                    // mov r, imm: imm16 with a 0x66 prefix, imm32 otherwise.
                    // REX.W would be imm64, which this decoder does not model
                    // and fails closed on instead of stealing half an immediate.
                    if (rex_w) {
                        return fail(StatusCode::NotImplemented,
                                    "REX.W mov imm64 not supported");
                    }
                    imm_size = has_66 ? 2 : 4;
                    break;
                case 0x81:
                case 0x83:
                case 0x89:
                case 0x8B:
                case 0x8D:
                case 0x85:
                case 0x31:
                case 0x33:
                case 0x39:
                case 0x3B:
                case 0x29:
                case 0x2B:
                case 0x01:
                case 0x03:
                case 0xC7:
                case 0xFF:
                    // ModRM + optional SIB + disp8/disp32 + imm8/imm32.
                    has_modrm = true;
                    modrm_offset = prefix_len + rex_len + 1;
                    break;
                case 0xEB:
                case 0x70:
                case 0x71:
                case 0x72:
                case 0x73:
                case 0x74:
                case 0x75:
                case 0x76:
                case 0x77:
                case 0x78:
                case 0x79:
                case 0x7A:
                case 0x7B:
                case 0x7C:
                case 0x7D:
                case 0x7E:
                case 0x7F:
                case 0xE0:
                case 0xE1:
                case 0xE2:
                case 0xE3:
                    return fail(StatusCode::InvalidArgument,
                                "short branch not supported in prologue");
                default:
                    return fail(StatusCode::NotImplemented, "unsupported opcode");
            }
        }

        // Compute full instruction length and locate ModRM.
        size_t insn_len = prefix_len + rex_len + opcode_bytes;
        size_t modrm_abs = insn_start + modrm_offset;
        bool has_sib = false;

        if (has_modrm) {
            // Strict guard: the ModRM byte sits at insn_start + insn_len, so it
            // exists only while insn_len < src_len - insn_start.
            if (insn_len >= src_len - insn_start) {
                return fail(StatusCode::InvalidArgument, "truncated ModRM");
            }
            const uint8_t modrm = src_code[modrm_abs];
            const uint8_t mod = (modrm >> 6) & 0x3;
            const uint8_t rm = modrm & 0x7;

            insn_len += 1;  // ModRM byte itself.

            // SIB.
            size_t disp_size = 0;
            if (mod != 0x3 && rm == 0x4) {
                has_sib = true;
                if (insn_len >= src_len - insn_start) {
                    return fail(StatusCode::InvalidArgument, "truncated SIB");
                }
                const uint8_t sib = src_code[insn_start + insn_len];
                insn_len += 1;
                const uint8_t sib_base = sib & 0x7;
                // mod==0 with SIB base==5 has no base register and always
                // carries a disp32, the absolute-address form.
                if (mod == 0x0 && sib_base == 0x5) {
                    disp_size = 4;
                }
            }

            // Displacement.
            if (mod == 0x0) {
                if (rm == 0x5) {
                    disp_size = 4;  // RIP-relative disp32.
                }
                // mod==0, rm!=5: no displacement except SIB no-base above.
            } else if (mod == 0x1) {
                disp_size = 1;  // disp8.
            } else if (mod == 0x2) {
                disp_size = 4;  // disp32.
            }
            insn_len += disp_size;

            // Immediate size: a 0x66 prefix halves the 32-bit immediate to 16
            // bits unless REX.W overrides it.
            const size_t modrm_imm32 = (has_66 && !rex_w) ? 2 : 4;
            if (op == 0xC7) {
                imm_size = modrm_imm32;
                insn_len += imm_size;
            } else if (op == 0x83) {
                imm_size = 1;
                insn_len += imm_size;
            } else if (op == 0x81) {
                imm_size = modrm_imm32;
                insn_len += imm_size;
            }
        }

        if (rel32_insn) {
            insn_len += 4;  // disp32.
        }
        if (imm_size > 0 && !has_modrm) {
            insn_len += imm_size;  // mov imm, standalone immediate.
        }

        // Bounds check the whole instruction.
        if (insn_start + insn_len > src_len) {
            return fail(StatusCode::InvalidArgument, "truncated instruction");
        }

        // RIP-relative ModRM target.
        bool rip_relative = false;
        size_t disp32_field_offset = 0;

        if (has_modrm) {
            const uint8_t modrm = src_code[modrm_abs];
            const uint8_t mod = (modrm >> 6) & 0x3;
            const uint8_t rm = modrm & 0x7;
            if (mod == 0x0 && rm == 0x5) {
                rip_relative = true;
                disp32_field_offset = insn_start + modrm_offset + 1 +
                                      (has_sib ? 1 : 0);
            }
        }

        size_t insn_end_offset = insn_start + insn_len;

        // Relocate RIP-relative / rel32 displacements.
        if (rip_relative || rel32_insn) {
            size_t disp_field = rel32_insn
                                    ? (insn_start + disp_offset)
                                    : disp32_field_offset;
            int32_t field_disp = ReadDisp32(src_code + disp_field);
            uint64_t target_va = src_va + insn_end_offset +
                                 static_cast<uint64_t>(field_disp);
            int64_t new_disp64 =
                static_cast<int64_t>(target_va) -
                static_cast<int64_t>(trampoline_va + insn_end_offset);
            if (new_disp64 < INT32_MIN || new_disp64 > INT32_MAX) {
                return fail(StatusCode::InvalidArgument,
                            "relocated displacement out of int32 range");
            }
            // Copy the instruction bytes, then patch the disp32 field in place.
            trampoline.insert(trampoline.end(), src_code + insn_start,
                              src_code + insn_start + insn_len);
            size_t tramp_disp_field = trampoline.size() - insn_len +
                                      (disp_field - insn_start);
            if ((disp_field - insn_start) + 4 > insn_len ||
                tramp_disp_field + 4 > trampoline.size()) {
                return fail(StatusCode::InvalidArgument,
                            "displacement field out of bounds");
            }
            WriteDisp32(&trampoline[tramp_disp_field],
                        static_cast<int32_t>(new_disp64));
        } else {
            trampoline.insert(trampoline.end(), src_code + insn_start,
                              src_code + insn_start + insn_len);
        }

        stolen_bytes += insn_len;
        cursor = insn_end_offset;
    }

    // Append jump-back stub: FF 25 00 00 00 00 + 8-byte little-endian target.
    const uint8_t jmp_stub[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    trampoline.insert(trampoline.end(), jmp_stub, jmp_stub + 6);
    uint64_t jump_target = src_va + stolen_bytes;
    for (int i = 0; i < 8; ++i) {
        trampoline.push_back(
            static_cast<uint8_t>((jump_target >> (8 * i)) & 0xFF));
    }

    out_trampoline->swap(trampoline);
    *out_stolen_bytes = stolen_bytes;
    return Status::Ok();
}

}  // namespace blackwall::runtime
