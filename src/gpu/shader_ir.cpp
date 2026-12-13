// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_fallback_learn.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#include <d3dcompiler.h>
#endif

namespace blackwall {

namespace {

constexpr uint64_t kFnvOffset = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void WriteU32(uint8_t* p, uint32_t v) {
    std::memcpy(p, &v, sizeof(v));
}

bool IsXboxPrivateFourCC(const std::string& fourcc) {
    return fourcc == "XBOX" || fourcc == "XS2M" || fourcc == "XDBG" || fourcc == "XBIN";
}

// The hardware stage a container's own stage is a program of. A domain shader is
// the console's export shader (ES) record; a ray-tracing library holds mesh (MS)
// and amplification (AS) programs.
bool HwStageMatches(rdna2::HwStage hw, ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex: return hw == rdna2::HwStage::Vs;
        case ShaderStage::Pixel: return hw == rdna2::HwStage::Ps;
        case ShaderStage::Compute: return hw == rdna2::HwStage::Cs;
        case ShaderStage::Geometry: return hw == rdna2::HwStage::Gs;
        case ShaderStage::Hull: return hw == rdna2::HwStage::Hs;
        case ShaderStage::Domain: return hw == rdna2::HwStage::Es;
        case ShaderStage::Library: return hw == rdna2::HwStage::Ms || hw == rdna2::HwStage::As;
        case ShaderStage::Unknown: return false;
    }
    return false;
}

ShaderStage DecodeDxbcProgramType(uint16_t program_type) {
    switch (program_type) {
        case 0: return ShaderStage::Pixel;
        case 1: return ShaderStage::Vertex;
        case 2: return ShaderStage::Geometry;
        case 3: return ShaderStage::Hull;
        case 4: return ShaderStage::Domain;
        case 5: return ShaderStage::Compute;
        case 6: return ShaderStage::Library;
        default: return ShaderStage::Unknown;
    }
}

// The stage a container's PSV0 runtime info names.  The runtime info block
// begins after the chunk's own size word, and its stage byte sits at offset 24
// (`info[24] = p.stage` in the builder); 0xFF means the container names no
// stage this can read.
uint8_t ReadPsv0StageByte(const std::vector<uint8_t>& container) {
    if (container.size() < 32u ||
        std::memcmp(container.data(), "DXBC", 4) != 0) {
        return 0xFFu;
    }
    const uint32_t count = ReadU32(container.data() + 28);
    if (count > 512u || 32ull + 4ull * count > container.size()) {
        return 0xFFu;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(container.data() + 32 + 4 * i);
        if (off + 8 > container.size() || off + 8 + 28 > container.size()) continue;
        if (std::memcmp(container.data() + off, "PSV0", 4) != 0) continue;
        return container[off + 8 + 4 + 24];
    }
    return 0xFFu;
}

// The largest bare instruction stream the cache-record probe reads. The
// records the boot hands the slot carry stage programs of a few hundred bytes;
// anything larger was never one of those, and refusing to walk it keeps a
// malformed block from paying for a full decode.
constexpr size_t kMaxBareProgramBytes = 0x800u;

// Whether a block with no container magic is one of the pipeline cache's bare
// GFX10 stage programs (issue #301), and which stage it runs on. The block
// decodes as RDNA2 reachable from its first instruction, and the exports name
// the stage: a target in the colour range is a pixel program, one in the
// position range a vertex program. A hull program exports nothing (its patch
// constants go through LDS), so this read does not name one yet.
bool DecodeBareRdna2Stage(const uint8_t* code, size_t size, ShaderStage& out_stage) {
    out_stage = ShaderStage::Unknown;
    if (code == nullptr || size < 0x40u || (size & 3u) != 0u || size > kMaxBareProgramBytes) {
        return false;
    }
    std::vector<rdna2::Instruction> insts;
    if (!rdna2::DecodeProgram(code, size, insts).ok() || insts.empty()) {
        return false;
    }
    bool exports_colour = false;
    bool exports_position = false;
    for (const auto& inst : insts) {
        if (inst.encoding != rdna2::Encoding::Exp || inst.words.empty()) continue;
        const uint32_t target = (inst.words[0] >> 4) & 0x3Fu;
        if (target <= 7u) {
            exports_colour = true;
        } else if (target >= 12u && target <= 15u) {
            exports_position = true;
        }
    }
    // A colour export is a pixel program's alone. A position export without one
    // is a vertex program's; a domain program exports position too, and the two
    // are not told apart by their exports (a gap the issue tracks).
    if (exports_colour) {
        out_stage = ShaderStage::Pixel;
        return true;
    }
    if (exports_position) {
        out_stage = ShaderStage::Vertex;
        return true;
    }
    return false;
}

// The hardware stage a bare cache-record program runs on, from the stage the
// block's exports named above.
rdna2::HwStage HwStageOfBareProgram(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex: return rdna2::HwStage::Vs;
        case ShaderStage::Pixel: return rdna2::HwStage::Ps;
        case ShaderStage::Geometry: return rdna2::HwStage::Gs;
        case ShaderStage::Hull: return rdna2::HwStage::Hs;
        case ShaderStage::Domain: return rdna2::HwStage::Es;
        default: return rdna2::HwStage::Cs;
    }
}

// The PSV0 stage byte the override loader compares against the program it
// would replace: the six stages the ShaderStage enum spells.  A container
// naming one of the stages the enum does not carry (mesh, amplification) is
// not an override this loader accepts, which the error says.
bool Psv0StageMatches(uint8_t psv_stage, ShaderStage stage) {
    switch (psv_stage) {
        case 0u: return stage == ShaderStage::Pixel;
        case 1u: return stage == ShaderStage::Vertex;
        case 2u: return stage == ShaderStage::Geometry;
        case 3u: return stage == ShaderStage::Hull;
        case 4u: return stage == ShaderStage::Domain;
        case 5u: return stage == ShaderStage::Compute;
        case 6u: return stage == ShaderStage::Library;
        default: return false;
    }
}

}  // namespace

uint64_t HashShaderBytes(const uint8_t* data, size_t size) {
    uint64_t h = kFnvOffset;
    if (!data) {
        return h;
    }
    for (size_t i = 0; i < size; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= kFnvPrime;
    }
    return h;
}

Status InspectShaderContainer(const std::vector<uint8_t>& bytecode, ShaderModuleInfo& out_info) {
    out_info = ShaderModuleInfo{};
    out_info.byte_size = static_cast<uint32_t>(bytecode.size());
    out_info.content_hash = HashShaderBytes(bytecode.data(), bytecode.size());

    if (bytecode.size() >= 4 && std::memcmp(bytecode.data(), "XS2\0", 4) == 0) {
        out_info.kind = ShaderContainerKind::ScarlettRdna2;
        if (bytecode.size() >= 20 && std::memcmp(bytecode.data() + 4, "FSPX", 4) == 0) {
            const uint32_t entry_count = ReadU32(bytecode.data() + 12);
            if (entry_count > 64u) {
                return Status::Error(StatusCode::ShaderError, "Implausible FSPX entry count");
            }
            for (uint32_t i = 0; i < entry_count; ++i) {
                const size_t at = 20ull + static_cast<size_t>(i) * 16ull;
                if (at + 16ull > bytecode.size()) {
                    return Status::Error(StatusCode::ShaderError, "FSPX entry table truncated");
                }
                const uint32_t kind = ReadU32(bytecode.data() + at);
                const uint32_t off = ReadU32(bytecode.data() + at + 4);
                const uint32_t sz = ReadU32(bytecode.data() + at + 8);
                if (4ull + off + sz > bytecode.size()) {
                    return Status::Error(StatusCode::ShaderError, "FSPX entry out of bounds");
                }
                if (kind == 0u) {
                    out_info.stage = ShaderStage::Compute;
                } else if (kind == 6u) {
                    out_info.native_code_offset = 4u + off;
                    out_info.native_code_size = sz;
                }
            }
        } else if (bytecode.size() > 4) {
            out_info.native_code_offset = 4u;
            out_info.native_code_size = static_cast<uint32_t>(bytecode.size() - 4u);
        }
        return Status::Ok();
    }

    if (bytecode.size() >= 16 && std::memcmp(bytecode.data(), "FSPX", 4) == 0) {
        out_info.kind = ShaderContainerKind::ScarlettRdna2;
        const uint32_t entry_count = ReadU32(bytecode.data() + 8);
        if (entry_count > 64u) {
            return Status::Error(StatusCode::ShaderError, "Implausible FSPX entry count");
        }
        for (uint32_t i = 0; i < entry_count; ++i) {
            const size_t at = 16ull + static_cast<size_t>(i) * 16ull;
            if (at + 16ull > bytecode.size()) {
                return Status::Error(StatusCode::ShaderError, "FSPX entry table truncated");
            }
            const uint32_t kind = ReadU32(bytecode.data() + at);
            const uint32_t off = ReadU32(bytecode.data() + at + 4);
            const uint32_t sz = ReadU32(bytecode.data() + at + 8);
            if (static_cast<uint64_t>(off) + sz > bytecode.size()) {
                return Status::Error(StatusCode::ShaderError, "FSPX entry out of bounds");
            }
            if (kind == 0u) {
                out_info.stage = ShaderStage::Compute;
            } else if (kind == 6u) {
                out_info.native_code_offset = off;
                out_info.native_code_size = sz;
            }
        }
        return Status::Ok();
    }

    if (bytecode.size() < 32) {
        return Status::Error(StatusCode::ShaderError, "Shader container too small (< 32 bytes)");
    }

    if (std::memcmp(bytecode.data(), "DXBC", 4) == 0) {
        const uint32_t chunk_count = ReadU32(bytecode.data() + 28);
        out_info.chunk_count = chunk_count;
        out_info.kind = ShaderContainerKind::Dxbc;

        const size_t offsets_pos = 32;
        if (offsets_pos + static_cast<size_t>(chunk_count) * 4 > bytecode.size()) {
            return Status::Error(StatusCode::ShaderError, "DXBC chunk offset table truncated");
        }

        for (uint32_t i = 0; i < chunk_count; ++i) {
            const uint32_t chunk_off = ReadU32(bytecode.data() + offsets_pos + i * 4);
            if (static_cast<size_t>(chunk_off) + 8 > bytecode.size()) {
                continue;
            }
            std::string fourcc(reinterpret_cast<const char*>(bytecode.data() + chunk_off), 4);
            const uint32_t chunk_size = ReadU32(bytecode.data() + chunk_off + 4);
            const size_t data_off = static_cast<size_t>(chunk_off) + 8;

            if (fourcc == "DXIL" || fourcc == "ILDB") {
                out_info.kind = ShaderContainerKind::Dxil;
                if (data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                    const uint32_t ver_token = ReadU32(bytecode.data() + data_off);
                    const uint16_t prog_type = static_cast<uint16_t>((ver_token >> 16) & 0xFFFFu);
                    out_info.stage = DecodeDxbcProgramType(prog_type);
                    out_info.shader_model_major = (ver_token >> 4) & 0xFu;
                    out_info.shader_model_minor = ver_token & 0xFu;
                }
                // Check for Xbox XDAT table at +0x18 inside the DXIL part.
                if (chunk_size >= 36u && data_off + 36ull <= bytecode.size() &&
                    std::memcmp(bytecode.data() + data_off + 24, "XDAT", 4) == 0) {
                    out_info.has_xdat = true;
                    out_info.has_xbox_private_chunks = true;
                    // The table's program offsets are relative to this part, so
                    // this is the range a lift reads them out of.
                    out_info.xdat_part_offset = static_cast<uint32_t>(data_off);
                    out_info.xdat_part_size = chunk_size;
                    const uint32_t xdat_count = ReadU32(bytecode.data() + data_off + 28);
                    if (xdat_count > 64u) {
                        return Status::Error(StatusCode::ShaderError, "Implausible XDAT entry count");
                    }
                    out_info.xdat_entry_count = xdat_count;
                    for (uint32_t xi = 0; xi < xdat_count; ++xi) {
                        const size_t xat = data_off + 36ull + static_cast<size_t>(xi) * 12ull;
                        if (xat + 12ull > data_off + chunk_size || xat + 12ull > bytecode.size()) {
                            return Status::Error(StatusCode::ShaderError, "XDAT entry table truncated");
                        }
                        const uint32_t xoff = ReadU32(bytecode.data() + xat + 4);
                        const uint32_t xsz = ReadU32(bytecode.data() + xat + 8);
                        if (static_cast<uint64_t>(xoff) + xsz > chunk_size) {
                            return Status::Error(StatusCode::ShaderError, "XDAT entry out of bounds");
                        }
                    }
                }
            } else if ((fourcc == "SHEX" || fourcc == "SHDR") &&
                       data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                const uint32_t ver_token = ReadU32(bytecode.data() + data_off);
                const uint16_t prog_type = static_cast<uint16_t>((ver_token >> 16) & 0xFFFFu);
                out_info.stage = DecodeDxbcProgramType(prog_type);
                out_info.shader_model_major = (ver_token >> 4) & 0xFu;
                out_info.shader_model_minor = ver_token & 0xFu;
            } else if ((fourcc == "ISGN" || fourcc == "ISG1") &&
                       data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                out_info.input_param_count = ReadU32(bytecode.data() + data_off);
            } else if ((fourcc == "OSGN" || fourcc == "OSG1") &&
                       data_off + 4 <= bytecode.size() && chunk_size >= 4) {
                out_info.output_param_count = ReadU32(bytecode.data() + data_off);
            } else if (fourcc == "RDAT") {
                out_info.has_raytracing_exports = true;
                if (out_info.stage == ShaderStage::Unknown) {
                    out_info.stage = ShaderStage::Library;
                }
            } else if (fourcc == "RTS0") {
                out_info.has_embedded_root_signature = true;
            }

            if (IsXboxPrivateFourCC(fourcc)) {
                out_info.has_xbox_private_chunks = true;
            }

            out_info.chunk_fourccs.push_back(std::move(fourcc));
        }
        return Status::Ok();
    }

    if (std::memcmp(bytecode.data(), "XS2\0", 4) == 0) {
        out_info.kind = ShaderContainerKind::ScarlettRdna2;
        return Status::Ok();
    }

    // The pipeline cache's stage records carry their programs as bare GFX10
    // instruction streams, no container magic at the front (issue #301). A block
    // that decodes as RDNA2 and exports to a graphics target is one of those:
    // its whole span is the program, and the exports name its stage.
    ShaderStage bare_stage = ShaderStage::Unknown;
    if (bytecode.size() >= 0x40u && DecodeBareRdna2Stage(bytecode.data(), bytecode.size(), bare_stage)) {
        out_info.kind = ShaderContainerKind::RawRdna2Program;
        out_info.stage = bare_stage;
        out_info.native_code_offset = 0u;
        out_info.native_code_size = static_cast<uint32_t>(bytecode.size());
        return Status::Ok();
    }

    return Status::Error(StatusCode::UnsupportedFormat, "Unrecognized shader container magic");
}

std::string ShaderOverrideDirectory() {
    const char* value = std::getenv("BLACKWALL_SHADER_OVERRIDE_DIR");
    if (value == nullptr) return {};
    return std::string(value);
}

Status TryLoadShaderOverride(uint64_t shader_hash, ShaderStage stage,
                             const std::string& directory,
                             std::vector<uint8_t>& out_container, bool& out_found) {
    out_container.clear();
    out_found = false;
    if (directory.empty()) return Status::Ok();
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.dxil",
                  static_cast<unsigned long long>(shader_hash));
    const std::string path = directory + "/" + name;
    std::ifstream file(path, std::ios::binary);
    if (!file.good()) return Status::Ok();  // no override names this hash
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
    if (bytes.empty()) {
        return Status::Error(StatusCode::ShaderError,
                             "shader override " + path + " is empty");
    }
    if (bytes.size() < 32u || std::memcmp(bytes.data(), "DXBC", 4) != 0) {
        return Status::Error(StatusCode::ShaderError,
                             "shader override " + path + " is not a DXBC container");
    }
    // The container's own length word has to name the file's whole size: a
    // torn or appended file is refused here rather than served to a state that
    // would read past its end.
    const uint32_t declared_size = ReadU32(bytes.data() + 24);
    if (declared_size != bytes.size()) {
        return Status::Error(
            StatusCode::ShaderError,
            "shader override " + path + " is torn: the container names " +
                std::to_string(declared_size) + " bytes, the file holds " +
                std::to_string(bytes.size()));
    }
    const uint8_t psv_stage = ReadPsv0StageByte(bytes);
    if (psv_stage == 0xFFu) {
        return Status::Error(StatusCode::ShaderError,
                             "shader override " + path + " names no readable PSV0 stage");
    }
    if (!Psv0StageMatches(psv_stage, stage)) {
        return Status::Error(
            StatusCode::ShaderError,
            "shader override " + path + " is stage " + std::to_string(psv_stage) +
                ", the program it replaces is stage " +
                std::to_string(static_cast<uint32_t>(stage)));
    }
    out_container = std::move(bytes);
    out_found = true;
    return Status::Ok();
}

Status TranslateXboxShaderToPc(
    const std::vector<uint8_t>& xbox_bytecode,
    ShaderTranslationResult& out_result,
    rdna2::LiftCache* lift_cache,
    uint64_t contract_digest,
    const gpu::LearnedShaderFallback* learned_fallback) {
    out_result = ShaderTranslationResult{};
    Status st = InspectShaderContainer(xbox_bytecode, out_result.source_info);
    if (!st.ok()) {
        return st;
    }

    // F46, issue #176: the opt-in per-hash override.  When the environment
    // names a directory and a file in it names this container's own hash, that
    // file is the module the translation answers, lifted or not - it is what
    // the caller put there on purpose.  A file that exists and fails a check
    // fails the translation, so a broken override is never silently skipped;
    // a hash with no file translates exactly as before.
    const std::string override_dir = ShaderOverrideDirectory();
    if (!override_dir.empty()) {
        std::vector<uint8_t> overridden;
        bool override_found = false;
        const Status override_st =
            TryLoadShaderOverride(out_result.source_info.content_hash,
                                  out_result.source_info.stage, override_dir,
                                  overridden, override_found);
        if (!override_st.ok()) return override_st;
        if (override_found) {
            out_result.pc_bytecode = std::move(overridden);
            out_result.translated_hash = HashShaderBytes(
                out_result.pc_bytecode.data(), out_result.pc_bytecode.size());
            return Status::Ok();
        }
    }

    // A container that names native RDNA2 programs - an XS2/FSPX scarlett blob, or
    // a DXBC container whose DXIL part carries an XDAT table - is translated by
    // lifting the program its table holds for the container's own stage. The DXIL
    // beside an XDAT table is the console's build of the module, not a PC one, so
    // passing it through would hand the host a container it refuses.
    if (out_result.source_info.kind == ShaderContainerKind::ScarlettRdna2 ||
        out_result.source_info.kind == ShaderContainerKind::RawRdna2Program ||
        out_result.source_info.has_xdat) {
        std::vector<rdna2::NativeProgram> progs;
        if (out_result.source_info.kind == ShaderContainerKind::ScarlettRdna2) {
            if (xbox_bytecode.size() >= 16 && std::memcmp(xbox_bytecode.data(), "FSPX", 4) == 0) {
                st = rdna2::ExtractNativePrograms(xbox_bytecode.data(), xbox_bytecode.size(), progs);
                if (!st.ok()) return st;
            } else if (xbox_bytecode.size() >= 20 && std::memcmp(xbox_bytecode.data() + 4, "FSPX", 4) == 0) {
                st = rdna2::ExtractNativePrograms(xbox_bytecode.data() + 4, xbox_bytecode.size() - 4, progs);
                if (!st.ok()) return st;
            }
        }
        if (progs.empty() && out_result.source_info.has_xdat) {
            const ShaderModuleInfo& info = out_result.source_info;
            if (static_cast<size_t>(info.xdat_part_offset) + info.xdat_part_size >
                xbox_bytecode.size()) {
                return Status::Error(StatusCode::ShaderError, "XDAT part out of bounds");
            }
            st = rdna2::ExtractNativePrograms(xbox_bytecode.data() + info.xdat_part_offset,
                                              info.xdat_part_size, progs);
            if (!st.ok()) return st;
        }
        const size_t bare_code_end =
            static_cast<size_t>(out_result.source_info.native_code_offset) +
            out_result.source_info.native_code_size;
        if (progs.empty() && out_result.source_info.native_code_size > 0 &&
            bare_code_end <= xbox_bytecode.size()) {
            rdna2::NativeProgram prog{};
            if (out_result.source_info.kind == ShaderContainerKind::RawRdna2Program) {
                // A bare cache-record program: the inspection already named its
                // stage from the program's own exports, so the block is the
                // program as it stands.
                prog.stage = HwStageOfBareProgram(out_result.source_info.stage);
            } else {
                // Infer stage from code content: exp with MRT targets (0-7) implies
                // pixel shader; exp with position targets (12-15) implies vertex
                // shader; otherwise default to compute.
                prog.stage = rdna2::HwStage::Cs;
                const uint8_t* code_start =
                    xbox_bytecode.data() + out_result.source_info.native_code_offset;
                const size_t code_len = out_result.source_info.native_code_size;
                for (size_t i = 0; i + 3 < code_len; i += 4) {
                    const uint32_t word = static_cast<uint32_t>(code_start[i]) |
                                          (static_cast<uint32_t>(code_start[i + 1]) << 8) |
                                          (static_cast<uint32_t>(code_start[i + 2]) << 16) |
                                          (static_cast<uint32_t>(code_start[i + 3]) << 24);
                    if ((word >> 26) == 0x3Eu) {  // exp instruction
                        const uint32_t target = word & 0x3Fu;
                        if (target < 8u) {
                            prog.stage = rdna2::HwStage::Ps;
                            break;
                        } else if (target >= 12u && target <= 15u) {
                            prog.stage = rdna2::HwStage::Vs;
                            break;
                        }
                    }
                }
            }
            prog.wave64 = true;
            prog.vgprs = 64;
            prog.sgprs = 64;
            prog.code.assign(xbox_bytecode.begin() + out_result.source_info.native_code_offset,
                             xbox_bytecode.begin() + bare_code_end);
            progs.push_back(std::move(prog));
        }
        if (progs.empty()) {
            return Status::Error(
                StatusCode::ShaderError,
                out_result.source_info.has_xdat
                    ? "The container's XDAT table names no native RDNA2 program"
                    : "No RDNA2 program found in Scarlett container");
        }
        // The stage the container declares is the program to lift. A table that
        // holds one program is that program whatever its record says, which is how
        // a container whose stage this build cannot decode is still translated.
        const rdna2::NativeProgram* chosen = nullptr;
        for (const auto& prog : progs) {
            if (HwStageMatches(prog.stage, out_result.source_info.stage)) {
                chosen = &prog;
                break;
            }
        }
        if (chosen == nullptr && progs.size() == 1) chosen = &progs[0];
        if (chosen == nullptr) {
            return Status::Error(StatusCode::ShaderError,
                                 "The container's native table holds no program for its stage");
        }
        rdna2::LiftReport report{};
        // Stage F49: a pixel shader this machine has already seen stop a device is
        // lifted with the quad-helper fallback the learned table asks for. The hash
        // is the console container's own, so an entry that named this shader names
        // it again on the next boot.
        rdna2::LiftOptions options{};
        // Stage F65: an Intel Xe-HPG or Xe2 driver reads a group-shared store
        // another wave wrote only after the module orders the group-shared
        // memory itself, so the lifted modules of a run on an Arc board fence
        // after their plain stores. `BLACKWALL_LDS_WAVE_FENCES` overrides the
        // probe: `1` fences on every host, `0` fences nowhere, and an unset
        // variable follows the adapter. The options are part of the lift
        // cache's contract digest, so a module cached before the probe named
        // an Arc board is never answered for one that needs the fence.
        {
            const char* override_value = std::getenv("BLACKWALL_LDS_WAVE_FENCES");
            const bool forced_on = override_value != nullptr && override_value[0] == '1';
            const bool forced_off = override_value != nullptr && override_value[0] == '0';
            if (forced_on) {
                options.lds_wave_fences = true;
            } else if (!forced_off) {
                options.lds_wave_fences =
                    HasProbedD3D12Capabilities() &&
                    D3D12NeedsLdsWaveFences(LastProbedD3D12Capabilities());
            }
        }
        const uint64_t container_hash = HashShaderBytes(xbox_bytecode.data(), xbox_bytecode.size());
        const rdna2::LiftOptions learned_options =
            gpu::ApplyLearnedQuadFallback(learned_fallback, container_hash, chosen->stage, options);
        out_result.learned_quad_fallback =
            learned_options.quad_helper_lanes != options.quad_helper_lanes;
        options = learned_options;
        if (lift_cache != nullptr) {
            // A cache hit answers the module an earlier lift emitted, so a title
            // that asks for the same state twice does not pay for the lift twice.
            st = lift_cache->Lift(*chosen, options, out_result.pc_bytecode, contract_digest,
                                   &report);
        } else {
            st = rdna2::LiftRdna2ToDxil(*chosen, out_result.pc_bytecode, options, &report);
        }
        if (!st.ok()) return st;
        out_result.uses_spill_arena = report.uses_spill_arena;
        out_result.translated_hash =
            HashShaderBytes(out_result.pc_bytecode.data(), out_result.pc_bytecode.size());
        return Status::Ok();
    }

    if (!out_result.source_info.has_xbox_private_chunks) {
        out_result.pc_bytecode = xbox_bytecode;
        out_result.translated_hash = out_result.source_info.content_hash;
        out_result.stripped_xbox_chunks = 0;
        return Status::Ok();
    }

    // Rebuild DXBC container without Xbox-private chunks while preserving all standard chunks.
    const uint32_t orig_count = ReadU32(xbox_bytecode.data() + 28);
    struct ChunkSlice {
        const uint8_t* ptr;
        size_t total_len;
    };
    std::vector<ChunkSlice> kept;
    kept.reserve(orig_count);

    for (uint32_t i = 0; i < orig_count; ++i) {
        const uint32_t off = ReadU32(xbox_bytecode.data() + 32 + i * 4);
        if (static_cast<size_t>(off) + 8 > xbox_bytecode.size()) {
            continue;
        }
        std::string fourcc(reinterpret_cast<const char*>(xbox_bytecode.data() + off), 4);
        const uint32_t sz = ReadU32(xbox_bytecode.data() + off + 4);
        const size_t total_len = 8ull + static_cast<size_t>(sz);
        if (static_cast<size_t>(off) + total_len > xbox_bytecode.size()) {
            return Status::Error(StatusCode::ShaderError, "DXBC chunk extends past end of buffer");
        }
        if (IsXboxPrivateFourCC(fourcc)) {
            ++out_result.stripped_xbox_chunks;
            continue;
        }
        kept.push_back({xbox_bytecode.data() + off, total_len});
    }

    const size_t header_and_table = 32ull + kept.size() * 4ull;
    size_t total_size = header_and_table;
    for (const auto& c : kept) {
        total_size += c.total_len;
    }

    out_result.pc_bytecode.resize(total_size, 0);
    // Copy DXBC magic + version fields (bytes 0..23), then write updated size + chunk count.
    std::memcpy(out_result.pc_bytecode.data(), xbox_bytecode.data(), 24);
    WriteU32(out_result.pc_bytecode.data() + 24, static_cast<uint32_t>(total_size));
    WriteU32(out_result.pc_bytecode.data() + 28, static_cast<uint32_t>(kept.size()));

    size_t cursor = header_and_table;
    for (size_t i = 0; i < kept.size(); ++i) {
        WriteU32(out_result.pc_bytecode.data() + 32 + i * 4, static_cast<uint32_t>(cursor));
        std::memcpy(out_result.pc_bytecode.data() + cursor, kept[i].ptr, kept[i].total_len);
        cursor += kept[i].total_len;
    }

    out_result.translated_hash =
        HashShaderBytes(out_result.pc_bytecode.data(), out_result.pc_bytecode.size());
    return Status::Ok();
}

Status CompileHlslToDxbc(
    const std::string& hlsl_source,
    const std::string& entry_point,
    const std::string& target,
    std::vector<uint8_t>& out_bytecode) {
    out_bytecode.clear();
#if defined(_WIN32)
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(
        hlsl_source.data(),
        hlsl_source.size(),
        "blackwall_inline.hlsl",
        nullptr,
        nullptr,
        entry_point.c_str(),
        target.c_str(),
        D3DCOMPILE_OPTIMIZATION_LEVEL1,
        0,
        &code,
        &errors);
    if (FAILED(hr) || !code) {
        std::string msg = "D3DCompile failed";
        if (errors && errors->GetBufferPointer() && errors->GetBufferSize() > 0) {
            msg += ": ";
            msg.append(
                static_cast<const char*>(errors->GetBufferPointer()),
                errors->GetBufferSize());
        }
        if (errors) errors->Release();
        if (code) code->Release();
        return Status::Error(StatusCode::ShaderError, msg);
    }
    const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
    out_bytecode.assign(bytes, bytes + code->GetBufferSize());
    code->Release();
    if (errors) errors->Release();
    return Status::Ok();
#else
    (void)hlsl_source;
    (void)entry_point;
    (void)target;
    return Status::Error(StatusCode::NotImplemented, "D3DCompile requires Windows");
#endif
}

bool ShaderCache::Lookup(uint64_t key, std::vector<uint8_t>& out_blob) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        ++misses_;
        return false;
    }
    ++hits_;
    out_blob = it->second;
    return true;
}

void ShaderCache::Store(uint64_t key, std::vector<uint8_t> blob) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[key] = std::move(blob);
}

void ShaderCache::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    hits_ = 0;
    misses_ = 0;
}

uint64_t ShaderCache::hits() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hits_;
}

uint64_t ShaderCache::misses() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return misses_;
}

size_t ShaderCache::entry_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

}  // namespace blackwall
