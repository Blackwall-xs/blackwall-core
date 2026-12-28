// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #316: the console pipeline-cache records whose blocks the decoders
// refused, pinned on fixtures generated in this file - no game-derived byte
// is anywhere in it.
//
// The record class the i316 boot repro dumped carries four shapes the decode
// chain had not measured:
//
//   * the record's fixed-function block and its other lead structure blobs
//     are not shader code at all; feeding them to the shader translator only
//     produced a "Unrecognized shader container magic" line that named the
//     wrong refusal. They are skipped and counted as record structure now;
//   * the input-signature blob's size word names how far its element walk
//     runs past the count field, not the blob's own byte size - a blob with
//     one trailing pad byte was refused by the old whole-blob check;
//   * the stage metadata's kind rows name their binding by register AND by
//     class: this class' records give a sampler and a CBV the same register,
//     and the kind row that means the CBV was read as naming the sampler and
//     refused, which took the stage's whole metadata down;
//   * the pixel stages that write no colour target - the shadow-filter
//     stages - export through EXP target 8 (NULL), which the bare-program
//     stage probe did not recognise, so the record lost its pixel stage.
//
// Part A pins the four decodes without a device. Part B is live on WARP
// (the test device prefers it whatever the machine carries): a record built
// from the four shapes answers with a state, and a record whose stage block
// decodes to nothing is refused with its own answer - skipped and counted,
// never a null state handed back as a success.

#include <d3d12.h>
#include "skip_report.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/structural_validators.h"

#undef SX_CHECK
#undef SX_CHECK_EQ
#undef SX_REQUIRE

#define SX_CHECK(cond)                                                                \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::fprintf(stderr, "[test_d3d12_xs_cache_decoder] FAILED: %s at line %d\n", \
                         #cond, __LINE__);                                            \
            std::exit(1);                                                             \
        }                                                                             \
    } while (0)
#define SX_CHECK_EQ(a, b)                                                             \
    do {                                                                              \
        const auto _a = (a);                                                          \
        const auto _b = (b);                                                          \
        if (!(_a == _b)) {                                                            \
            std::fprintf(stderr, "[test_d3d12_xs_cache_decoder] FAILED: %s == %s at line %d\n", \
                         #a, #b, __LINE__);                                           \
            std::exit(1);                                                             \
        }                                                                             \
    } while (0)
#define SX_REQUIRE(cond) SX_CHECK(cond)

namespace {

auto push_u32(std::vector<uint8_t>& buf, uint32_t w) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
}

// The s_endpgm SOPP word the other tests spell.
constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);

// An EXP instruction exporting `target` from four defined sources with done,
// valid and the full component mask set - the shape a stage's own export has.
void push_exp(std::vector<uint8_t>& buf, uint32_t target) {
    push_u32(buf, (0x3Eu << 26) | (1u << 12) | (1u << 11) | (target << 4) | 0xFu);
    push_u32(buf, (13u << 24) | (12u << 16) | (11u << 8) | 10u);
}

// A bare GFX10 program of exactly `words` dwords that exports one target and
// ends. The trailing words are unreachable data, the way the console's own
// programs carry trailing constants.
std::vector<uint8_t> BareProgram(uint32_t export_target, size_t words = 16u) {
    std::vector<uint8_t> code;
    push_exp(code, export_target);
    push_u32(code, kEndpgm);
    while (code.size() < words * 4u) push_u32(code, 0xDEADBEEFu);
    code.resize(words * 4u);
    return code;
}

// The input-signature blob, built to the shape the boot's records carry: an
// eighty-byte header whose count field sits at 0x4C, whose size word at 0x38
// names how far the element walk runs past the count field, and one element
// per attribute - a length-prefixed name and a twenty-four-byte tail whose
// second word is the format and whose later words state the byte offset.
std::vector<uint8_t> InputSignatureBlob(const std::vector<const char*>& names,
                                        size_t trailing_pad_bytes = 0u) {
    std::vector<uint8_t> blob;
    blob.resize(80u, 0u);
    const auto put_word = [&blob](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i) blob[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    };
    put_word(0x4Cu, static_cast<uint32_t>(names.size()));
    uint32_t format = 1u;
    for (const char* name : names) {
        const uint32_t name_len = static_cast<uint32_t>(std::strlen(name)) + 1u;
        push_u32(blob, name_len);
        for (const char* p = name; *p != '\0'; ++p) blob.push_back(static_cast<uint8_t>(*p));
        blob.push_back(0u);
        const size_t tail_at = blob.size();
        for (int i = 0; i < 24; ++i) blob.push_back(0u);
        put_word(tail_at + 4u, format);  // the tail's format word
        if (blob.size() > 80u + 37u) put_word(tail_at + 20u, 12u);  // the byte offset
        format += 1u;
    }
    put_word(0x38u, static_cast<uint32_t>(blob.size()) - 76u);  // the size word
    for (size_t i = 0; i < trailing_pad_bytes; ++i) blob.push_back(0u);
    return blob;
}

// Issue #831: a synthetic fixed-function block in the word table the decoder
// reads (docs/D3D12X_TRANSLATION.md), built from its header and named group
// words. No game byte is here.
struct FixedFunctionBlock {
    std::vector<uint8_t> bytes;

    explicit FixedFunctionBlock(uint32_t group_mask) {
        bytes.resize(blackwall::gpu::kCacheFixedFunctionBytes, 0u);
        Put(0x00u, blackwall::gpu::kCacheFixedFunctionTag);
        Put(0x04u, static_cast<uint32_t>(bytes.size()));
        Put(0x08u, blackwall::gpu::kCacheFixedFunctionVersion);
        Put(0x0Cu, group_mask);
    }

    void Put(size_t at, uint32_t word) {
        for (int i = 0; i < 4; ++i) {
            bytes[at + i] = static_cast<uint8_t>((word >> (i * 8)) & 0xFFu);
        }
    }
};

bool HasFinding(const blackwall::gpu::StructuralReport& report, const char* rule) {
    for (const auto& finding : report.findings) {
        if (finding.rule == rule) return true;
    }
    return false;
}

// The stage-metadata rows of the i316 class: a sampler and a CBV sharing one
// register, with the kind row that means the CBV.
std::vector<uint8_t> StageMetadataSharedRegister() {
    std::vector<uint8_t> rows;
    const auto entry = [&rows](std::initializer_list<uint32_t> words) {
        for (uint32_t w : words) push_u32(rows, w);
    };
    entry({2u, 0u, 0u, 0x00030440u});                                        // header
    entry({0x41u, 0x0401u, 0u, 5u, 0u, 0x00020004u, 0xFFFFFFFFu, 0u});       // sampler b5
    entry({0x41u, 0x0302u, 8u, 5u, 0u, 0x00000804u, 0xFFFFFFFFu, 0u});       // cbv b5
    entry({0x42u, 0u, 0x000d0201u, 5u, 1u, 0u, 0xFFFFFFFFu, 0u});            // kind: cbv
    entry({0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});                              // digest
    const uint32_t declared = static_cast<uint32_t>(rows.size()) - 12u;
    for (int i = 0; i < 4; ++i) rows[4 + i] = static_cast<uint8_t>((declared >> (i * 8)) & 0xFFu);
    return rows;
}

// The stage metadata a stage carries when its only binding is a sampler: no
// kind row names it, the way the #301 class measured.
std::vector<uint8_t> StageMetadataSamplerOnly() {
    std::vector<uint8_t> rows;
    const auto entry = [&rows](std::initializer_list<uint32_t> words) {
        for (uint32_t w : words) push_u32(rows, w);
    };
    entry({2u, 0u, 0u, 0x00030440u});
    entry({0x41u, 0x0401u, 0u, 14u, 0u, 0x00020004u, 0xFFFFFFFFu, 0u});
    entry({0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
    const uint32_t declared = static_cast<uint32_t>(rows.size()) - 12u;
    for (int i = 0; i < 4; ++i) rows[4 + i] = static_cast<uint8_t>((declared >> (i * 8)) & 0xFFu);
    return rows;
}

// Part A: the four decodes, without a device.
int TestDecodes() {
    // The bare NULL-export program is the record class' pixel stage: it decodes
    // as a raw RDNA2 program naming the pixel stage. Under the old probe - no
    // colour, no position export - it was refused with "Unrecognized shader
    // container magic", and the record lost its pixel stage.
    {
        const std::vector<uint8_t> pixel = BareProgram(8u);
        blackwall::ShaderModuleInfo info{};
        const blackwall::Status st = blackwall::InspectShaderContainer(pixel, info);
        SX_CHECK(st.ok());
        SX_CHECK_EQ(static_cast<int>(info.kind),
                    static_cast<int>(blackwall::ShaderContainerKind::RawRdna2Program));
        SX_CHECK_EQ(static_cast<int>(info.stage), static_cast<int>(blackwall::ShaderStage::Pixel));
    }
    // A colour export still names a pixel program and a position export a
    // vertex program, the way the #301 class measured.
    {
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(BareProgram(0u), info).ok());
        SX_CHECK_EQ(static_cast<int>(info.stage), static_cast<int>(blackwall::ShaderStage::Pixel));
        SX_CHECK(blackwall::InspectShaderContainer(BareProgram(12u), info).ok());
        SX_CHECK_EQ(static_cast<int>(info.stage), static_cast<int>(blackwall::ShaderStage::Vertex));
    }
    // A program that exports nothing at all is still refused - the decode is
    // not widened to accept anything that decodes as instructions.
    {
        std::vector<uint8_t> silent;
        push_u32(silent, kEndpgm);
        while (silent.size() < 64u) push_u32(silent, 0xDEADBEEFu);
        blackwall::ShaderModuleInfo info{};
        const blackwall::Status st = blackwall::InspectShaderContainer(silent, info);
        SX_CHECK(!st.ok());
        SX_CHECK(st.message.find("Unrecognized shader container magic") != std::string::npos);
    }
    // Issue #832: a vertex-only stage lifts to a module dxil.dll accepts, the
    // module a depth-only cache record is built from.
    {
        blackwall::ShaderTranslationResult lifted{};
        const blackwall::Status st =
            blackwall::TranslateXboxShaderToPc(BareProgram(12u), lifted);
        SX_CHECK(st.ok());
        SX_CHECK(!lifted.pc_bytecode.empty());
        if (st.ok()) {
            const blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(lifted.pc_bytecode);
            if (!vr.available) {
                std::cout << "[test_d3d12_xs_cache_decoder] no dxil.dll, the lifted vertex "
                             "stage is not judged here\n";
            } else {
                if (!vr.passed) {
                    std::fprintf(stderr,
                                 "[test_d3d12_xs_cache_decoder] dxil.dll refused the lifted "
                                 "vertex stage: %s\n",
                                 vr.error.c_str());
                }
                SX_CHECK(vr.passed);
            }
        }
    }

    // The input-signature blob whose walk ends at its own size: the #301
    // shape, unchanged.
    {
        const std::vector<uint8_t> blob = InputSignatureBlob({"POSITION", "COLOR", "TEXCOORD"});
        std::vector<blackwall::rdna2::CacheInputElement> elements;
        SX_CHECK(blackwall::DecodePipelineCacheInputSignature(blob.data(), blob.size(), elements).ok());
        SX_CHECK_EQ(elements.size(), 3u);
        SX_CHECK(elements[0].name == "POSITION");
        SX_CHECK(elements[1].name == "COLOR");
        SX_CHECK(elements[2].name == "TEXCOORD");
    }
    // The blob with one trailing pad byte: its size word names the walk end
    // (blob size minus the pad), not the blob's own size. The old check - the
    // size word plus the fixed tail naming the whole blob - refused this
    // shape, and the record lost its vertex inputs.
    {
        const std::vector<uint8_t> blob = InputSignatureBlob({"POSITION", "COLOR"}, 1u);
        SX_CHECK_EQ(blob.size(), 151u + 1u);
        std::vector<blackwall::rdna2::CacheInputElement> elements;
        SX_CHECK(blackwall::DecodePipelineCacheInputSignature(blob.data(), blob.size(), elements).ok());
        SX_CHECK_EQ(elements.size(), 2u);
        SX_CHECK(elements[0].name == "POSITION");
        SX_CHECK(elements[1].name == "COLOR");
    }
    // A blob whose size word names neither its walk end nor its own size is
    // still refused.
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        blob[0x38] = 0x7Fu;  // a size word nothing walks to
        std::vector<blackwall::rdna2::CacheInputElement> elements;
        const blackwall::Status st =
            blackwall::DecodePipelineCacheInputSignature(blob.data(), blob.size(), elements);
        SX_CHECK(!st.ok());
        SX_CHECK(elements.empty());
    }
    // A count word no blob can answer - more elements than the blob has
    // bytes, and the word that would overflow a stride multiply - is refused
    // by the bound itself, not by the element walk (#301's leftover
    // hardening).
    {
        std::vector<uint8_t> blob = InputSignatureBlob({"POSITION"});
        std::vector<blackwall::rdna2::CacheInputElement> elements;
        const auto put_count = [&blob](uint32_t v) {
            for (int i = 0; i < 4; ++i) blob[0x4C + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
        };
        put_count(0xFFFFFFFFu);  // 8 * count wraps the old bound check
        const blackwall::Status st_wrap =
            blackwall::DecodePipelineCacheInputSignature(blob.data(), blob.size(), elements);
        SX_CHECK(!st_wrap.ok());
        SX_CHECK(elements.empty());
        put_count(static_cast<uint32_t>(blob.size()) + 1u);  // more than bytes
        const blackwall::Status st_over =
            blackwall::DecodePipelineCacheInputSignature(blob.data(), blob.size(), elements);
        SX_CHECK(!st_over.ok());
        SX_CHECK(elements.empty());
    }

    // The stage metadata whose kind row names a CBV that shares its register
    // with a sampler: the row is read as naming the CBV - by class, not by
    // first match - and the decode carries the whole table. Under the old
    // first-match rule the row was read as naming the sampler and refused,
    // which took the stage's metadata, and with it the stage's bindings, away.
    {
        const std::vector<uint8_t> rows = StageMetadataSharedRegister();
        blackwall::ShaderStageMetadata meta{};
        SX_CHECK(blackwall::DecodePipelineCacheStageMetadata(rows.data(), rows.size(), meta).ok());
        SX_CHECK_EQ(meta.used.size(), 2u);
        bool cbv_kinded = false;
        bool sampler_present = false;
        for (const auto& used : meta.used) {
            if (used.root_type == static_cast<uint32_t>(blackwall::rdna2::RootKind::kCbv) &&
                used.resource_type ==
                    static_cast<uint8_t>(blackwall::rdna2::ResourceKind::kCbuffer)) {
                cbv_kinded = true;
            }
            if (used.resource_type ==
                static_cast<uint8_t>(blackwall::rdna2::ResourceKind::kSampler)) {
                sampler_present = true;
            }
        }
        SX_CHECK(cbv_kinded);
        SX_CHECK(sampler_present);
    }
    // A kind row whose register nothing but a sampler holds is still refused.
    {
        std::vector<uint8_t> rows = StageMetadataSamplerOnly();
        // Turn the digest row (at 0x30, after the 16-byte header and the one
        // 32-byte binding row) into a kind row naming the sampler's register.
        rows[0x30] = 0x42u;
        rows[0x3C] = 14u;  // the sampler's register
        const uint32_t declared = static_cast<uint32_t>(rows.size()) - 12u;
        for (int i = 0; i < 4; ++i) rows[4 + i] = static_cast<uint8_t>((declared >> (i * 8)) & 0xFFu);
        blackwall::ShaderStageMetadata meta{};
        const blackwall::Status st =
            blackwall::DecodePipelineCacheStageMetadata(rows.data(), rows.size(), meta);
        SX_CHECK(!st.ok());
        SX_CHECK(meta.used.empty());
    }
    // The lift the record's pixel stage carries: a program whose gather is
    // raised must produce DXIL dxil.dll takes, or the host refuses the module
    // and the record loses its stage after a successful decode. The gather is
    // a sample-class op - the lifted call names the texture AND the sampler
    // handle (i316: the nine-parameter one-handle form this PR first shipped
    // was refused by dxil.dll with the same "is not a DXILOpFunction" error
    // the fourteen-parameter form drew).
    {
        constexpr uint32_t kVop2LshlrevB32 = 0x01A;
        constexpr uint32_t kSmemLoadDwordx4 = 0x002;
        constexpr uint32_t kMubufStoreDword = 0x01C;
        constexpr uint32_t kMimgGather4Lz = 0x047;
        const auto put = [](std::vector<uint8_t>& buf, uint32_t w) {
            for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
        };
        std::vector<uint8_t> code;
        put(code, (kVop2LshlrevB32 << 25) | (8u << 17) | (0u << 9) | (128u + 2u));  // v8 = v0*4
        put(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (16u << 6) | (4u >> 1));  // texture
        put(code, (3u << 25));                                                         // at 3
        put(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (24u << 6) | (4u >> 1));  // sampler
        put(code, (3u << 25));                                                         // at 3
        put(code, (0x3Cu << 26) | (kMimgGather4Lz << 18) | (1u << 3) | (0x1u << 8));
        put(code, (6u << 21) | (4u << 16) | (4u << 8) | 8u);  // v[4:7], v[8:11], s[16:19], s[24:27]
        put(code, (0x38u << 26) | (kMubufStoreDword << 18) | (1u << 12));
        put(code, (3u << 16) | (4u << 8) | 8u | (0x7Fu << 24));  // store v4 via s[12:15]
        put(code, kEndpgm);
        blackwall::rdna2::NativeProgram program{};
        program.stage = blackwall::rdna2::HwStage::Cs;
        program.threads = {64u, 1u, 1u};
        program.wave64 = true;
        program.vgprs = 16;
        program.sgprs = 32;
        program.code = code;
        std::vector<uint8_t> lifted;
        const blackwall::Status lift = blackwall::rdna2::LiftRdna2ToDxil(program, lifted);
        SX_CHECK(lift.ok());
        if (lift.ok()) {
            const blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(lifted);
            if (!vr.available) {
                std::cout << "[test_d3d12_xs_cache_decoder] no dxil.dll, the lifted gather is "
                             "not judged here\n";
            } else {
                if (!vr.passed) {
                    std::fprintf(stderr, "[test_d3d12_xs_cache_decoder] dxil.dll refused the "
                                 "lifted gather: %s\n",
                                 vr.error.c_str());
                }
                SX_CHECK(vr.passed);
            }
        }
    }

    // i318: the three lift-fidelity pins the boot's own modules measured.
    // Each one lifts a program the pre-fix lifter raised into a module
    // dxil.dll refused, so every pin is a regression gate on the real
    // validator, the way the gather pin above is.
    {
        constexpr uint32_t kVop3pFmaMixloF16 = 0x021u;
        constexpr uint32_t kMubufStoreDword = 0x01Cu;
        constexpr uint32_t kMimgLoad = 0x000u;
        const auto put = [](std::vector<uint8_t>& buf, uint32_t w) {
            push_u32(buf, w);
        };
        const auto store_v4_via_scratch = [&put](std::vector<uint8_t>& buf) {
            put(buf, (0x38u << 26) | (kMubufStoreDword << 18) | (1u << 12));
            put(buf, (3u << 16) | (4u << 8) | 8u | (0x7Fu << 24));
        };
        const auto lift_and_pin = [](const std::vector<uint8_t>& program_code,
                                     blackwall::rdna2::HwStage stage,
                                     const char* what) {
            blackwall::rdna2::NativeProgram program{};
            program.stage = stage;
            program.threads = {64u, 1u, 1u};
            program.wave64 = true;
            program.vgprs = 16;
            program.sgprs = 32;
            program.code = program_code;
            std::vector<uint8_t> lifted;
            const blackwall::Status lift = blackwall::rdna2::LiftRdna2ToDxil(program, lifted);
            SX_CHECK(lift.ok());
            if (lift.ok()) {
                const blackwall::dxil::DxilValidationResult vr =
                    blackwall::dxil::ValidateDxbcContainer(lifted);
                if (!vr.available) {
                    std::cout << "[test_d3d12_xs_cache_decoder] no dxil.dll, the lifted "
                                 << what << " is not judged here\n";
                } else {
                    if (!vr.passed) {
                        std::fprintf(stderr,
                                     "[test_d3d12_xs_cache_decoder] dxil.dll refused the "
                                     "lifted %s: %s\n",
                                     what, vr.error.c_str());
                    }
                    SX_CHECK(vr.passed);
                }
            }
        };
        // The f16 half-extraction pin: a packed-f16 multiply-add whose
        // `op_sel` names the half of a source the lifter holds as an f32. The
        // one value a lifted program holds as an f32 is an interpolated input
        // (the measured rec18 shape: a `v_interp_p1_f32` feeding a
        // `v_fma_mixlo_f16`), so this is a pixel program; an ALU float result
        // would not do, the lifter keeps those as i32 bits.  The extraction is
        // the f32's own bits, so the lift bitcasts it to the i32 the 16-bit
        // mask reads; a module that masks the f32 value itself is refused
        // ("Invalid record").
        {
            std::vector<uint8_t> code;
            // v4 = interp(attribute 0, channel 0), a loadInput the lifter
            // holds as an f32.
            put(code, (0x32u << 26) | (4u << 18) | (0u << 10) | (0u << 8) | 0u);
            put(code, (0x33u << 26) | (kVop3pFmaMixloF16 << 16) | 5u |
                          (1u << 11));                                        // opsel src0
            // The sources name VGPRs (a source code below 128 is a scalar
            // register), so v4 is the one the `op_sel` half reads.
            put(code, ((256u + 3u) << 18) | ((256u + 2u) << 9) | (256u + 4u));
            // The result stored through scratch, the store's data register
            // naming v5, the i32 the mix wrote: the store's own data read is
            // outside this pin's claim.
            put(code, (0x38u << 26) | (kMubufStoreDword << 18) | (1u << 12));
            put(code, (3u << 16) | (5u << 8) | 8u | (0x7Fu << 24));
            put(code, kEndpgm);
            lift_and_pin(code, blackwall::rdna2::HwStage::Ps,
                         "f16 half of an f32 source");
        }
        // The array-view pin: a gather on a 2D-array view.  dxil.dll requires
        // the view's ElementType tag to name a float-family component type a
        // sample op reads, so the lift states one for every sampled shape the
        // program's own tables leave unstated ("Invalid resource return
        // type").
        {
            constexpr uint32_t kVop2LshlrevB32 = 0x01Au;
            constexpr uint32_t kSmemLoadDwordx4 = 0x002u;
            constexpr uint32_t kMimgGather4Lz = 0x047u;
            std::vector<uint8_t> code;
            put(code, (kVop2LshlrevB32 << 25) | (8u << 17) | (0u << 9) | (128u + 2u));
            put(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (16u << 6) | (4u >> 1));
            put(code, (3u << 25));
            put(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (24u << 6) | (4u >> 1));
            put(code, (3u << 25));
            put(code, (0x3Cu << 26) | (kMimgGather4Lz << 18) | (5u << 3) | (0x1u << 8));
            put(code, (6u << 21) | (4u << 16) | (4u << 8) | 8u);
            store_v4_via_scratch(code);
            put(code, kEndpgm);
            lift_and_pin(code, blackwall::rdna2::HwStage::Cs, "2D-array gather");
        }
        // The array-load offsets pin: a load through a 2D-array view states
        // offsets only for the dimensions the view offsets (an array's layer
        // is the coordinate, not an offset), so the layer's offset stays
        // undefined ("out of bound offset must be undef").
        {
            constexpr uint32_t kVop2LshlrevB32 = 0x01Au;
            constexpr uint32_t kSmemLoadDwordx4 = 0x002u;
            std::vector<uint8_t> code;
            put(code, (kVop2LshlrevB32 << 25) | (8u << 17) | (0u << 9) | (128u + 2u));
            put(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (16u << 6) | (4u >> 1));
            put(code, (3u << 25));
            put(code, (0x3Cu << 26) | (kMimgLoad << 18) | (5u << 3) | (0xFu << 8));
            put(code, (4u << 16) | (4u << 8) | 8u);
            for (uint32_t v = 4u; v <= 7u; ++v) {
                put(code, (0x38u << 26) | (kMubufStoreDword << 18) | (1u << 12));
                put(code, (3u << 16) | (4u << 8) | v | (0x7Fu << 24));
            }
            put(code, kEndpgm);
            lift_and_pin(code, blackwall::rdna2::HwStage::Cs, "2D-array load offsets");
        }
        // The dword-store pin: a `buffer_store_dword` whose data register the
        // lifter holds as an f32.  The raw store reads the register's bits, so
        // an f32-held value is bitcast to the i32 dxil.dll's raw-store i32
        // parameter expects; masking the f32 itself is the "Invalid record"
        // class.  A pixel program's interpolated input feeds the store, so the
        // held value is f32.
        {
            std::vector<uint8_t> code;
            // v4 = interp(attribute 0, channel 0), held as an f32.
            put(code, (0x32u << 26) | (4u << 18) | (0u << 10) | (0u << 8) | 0u);
            // buffer_store_dword s[12..15], v[4..4] @ v8, data = v4 (f32).
            put(code, (0x38u << 26) | (kMubufStoreDword << 18) | (1u << 12));
            put(code, (3u << 16) | (4u << 8) | 8u | (0x7Fu << 24));
            put(code, kEndpgm);
            lift_and_pin(code, blackwall::rdna2::HwStage::Ps,
                         "buffer dword store of an f32-held dword");
        }
        // The atomic pin: a `buffer_atomic_add` whose value register the
        // lifter holds as an f32.  The atomic call's i32 parameter names the
        // register's bits, so an f32-held value is bitcast instead of masked;
        // masking the f32 is refused ("Invalid record").
        {
            constexpr uint32_t kMubufAtomicAdd = 0x032u;
            std::vector<uint8_t> code;
            // v4 held as an f32 (an interpolated input).
            put(code, (0x32u << 26) | (4u << 18) | (0u << 10) | (0u << 8) | 0u);
            // buffer_atomic_add s[12..15], v[4..4] @ v8, value = v4 (f32).
            put(code, (0x38u << 26) | (kMubufAtomicAdd << 18) | (1u << 12));
            put(code, (3u << 16) | (4u << 8) | 8u | (0x7Fu << 24));
            put(code, kEndpgm);
            lift_and_pin(code, blackwall::rdna2::HwStage::Ps,
                         "buffer atomic add of an f32-held value");
        }
    }

    // i339: the sampled-resource declaration class the boot's refused modules
    // carried.  The record's used table typed the SRV the program samples as
    // a structured buffer (the kind row the class' records carry), and the
    // lifted module declared the sampled view with a buffer kind and no
    // return type, which dxil.dll refuses the whole module for: "sample_*
    // instructions require resource to be declared to return UNORM, SNORM or
    // FLOAT".  The declaration path now carries the shape and the return type
    // the sample itself needs, so the same shape lifts into a module the
    // validator takes.
    {
        constexpr uint32_t kVop2LshlrevB32 = 0x01A;
        constexpr uint32_t kSmemLoadDwordx4 = 0x002;
        constexpr uint32_t kMimgSample = 0x020;
        constexpr uint32_t kMubufStoreDword = 0x01C;
        const auto put = [](std::vector<uint8_t>& buf, uint32_t w) {
            for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((w >> (i * 8)) & 0xFFu));
        };
        std::vector<uint8_t> code;
        put(code, (kVop2LshlrevB32 << 25) | (8u << 17) | (0u << 9) | (128u + 2u));  // v8 = v0*4
        put(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (16u << 6) | (4u >> 1));  // texture
        put(code, (3u << 25));                                                         // at 3
        put(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (24u << 6) | (4u >> 1));  // sampler
        put(code, (3u << 25));                                                         // at 3
        put(code, (0x3Cu << 26) | (kMimgSample << 18) | (1u << 3) | (0x1u << 8));
        put(code, (6u << 21) | (4u << 16) | (4u << 8) | 8u);
        put(code, (0x38u << 26) | (kMubufStoreDword << 18) | (1u << 12));
        put(code, (3u << 16) | (4u << 8) | 8u | (0x7Fu << 24));
        put(code, kEndpgm);
        // The stage metadata the class carries: a sampler binding, two SRV
        // bindings - one the kind row types as a structured buffer - and the
        // kind rows, then the digest.
        std::vector<uint8_t> meta;
        const auto entry = [&meta, &put](std::initializer_list<uint32_t> words) {
            for (uint32_t w : words) put(meta, w);
        };
        entry({2u, 0u, 0u, 0x00030440u});                                   // header
        entry({0x41u, 0x0401u, 0u, 14u, 0u, 0x00020004u, 0xFFFFFFFFu, 0u});  // sampler b14
        entry({0x41u, 0x0300u, 0u, 13u, 0u, 0x00000804u, 0xFFFFFFFFu, 0u});  // srv b13
        entry({0x41u, 0x0300u, 16u, 0u, 0u, 0x00000808u, 0xFFFFFFFFu, 0u});  // srv b0 @0x10
        entry({0x42u, 0u, 0x000c0001u, 13u, 1u, 0u, 0xFFFFFFFFu, 0u});       // kind: structured
        entry({0x42u, 0u, 0x00020001u, 0u, 1u, 0u, 0xFFFFFFFFu, 0u});        // kind: texture2d
        entry({0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});                          // digest
        const uint32_t declared = static_cast<uint32_t>(meta.size()) - 12u;
        for (int i = 0; i < 4; ++i) meta[4 + i] = static_cast<uint8_t>((declared >> (i * 8)) & 0xFFu);

        blackwall::ShaderStageMetadata decoded{};
        SX_CHECK(blackwall::DecodePipelineCacheStageMetadata(meta.data(), meta.size(), decoded).ok());
        blackwall::rdna2::NativeProgram program{};
        program.stage = blackwall::rdna2::HwStage::Cs;
        program.threads = {64u, 1u, 1u};
        program.wave64 = true;
        program.vgprs = 16;
        program.sgprs = 32;
        program.layout = decoded.layout;
        program.used = decoded.used;
        program.layout_declared = true;
        program.code = code;

        // The binding the sample reads carries the sampled shape after the
        // resolution: a texture kind, whatever the used table recorded.
        blackwall::rdna2::ResourceBindings bindings{};
        SX_CHECK(blackwall::rdna2::LiftResourceBindings(program, bindings).ok());
        bool sampled_use_seen = false;
        for (const auto& use : bindings.uses) {
            if (!use.sampled) continue;
            sampled_use_seen = true;
            SX_CHECK(use.cls == blackwall::rdna2::ResourceClass::kSrv);
            SX_CHECK(use.binding < bindings.bindings.size());
            SX_CHECK_EQ(bindings.bindings[use.binding].dxil_kind, 2u);  // Texture2D
        }
        SX_CHECK(sampled_use_seen);

        std::vector<uint8_t> lifted;
        const blackwall::Status lift = blackwall::rdna2::LiftRdna2ToDxil(program, lifted);
        SX_CHECK(lift.ok());
        if (lift.ok()) {
            const blackwall::dxil::DxilValidationResult vr =
                blackwall::dxil::ValidateDxbcContainer(lifted);
            if (!vr.available) {
                std::cout << "[test_d3d12_xs_cache_decoder] no dxil.dll, the lifted sampled "
                             "resource is not judged here\n";
            } else {
                if (!vr.passed) {
                    std::fprintf(stderr, "[test_d3d12_xs_cache_decoder] dxil.dll refused the "
                                 "lifted sampled resource: %s\n",
                                 vr.error.c_str());
                }
                SX_CHECK(vr.passed);
                // i339: a judged refusal and a failed validator call are two
                // different outcomes.  A module dxil.dll judged and refused
                // carries a verdict through the operation result; the call
                // itself answered 0 for it.
                SX_CHECK(!vr.call_failed);
            }
        }

        // The two outcomes a validator run can end in, constructed directly:
        // a container dxil.dll refuses with its own words, and one whose
        // Validate call fails - which the boot measured as dxil.dll answering
        // a bare E_FAIL with no operation result and the shim dropped as if it
        // were a refusal.  A call failure is the tool failing, not the module
        // being bad: the result carries it as its own field.
        if (lift.ok()) {
            std::vector<uint8_t> broken = lifted;
            size_t bc_at = 0;
            for (size_t i = 24; i + 4 <= broken.size(); ++i) {
                if (std::memcmp(broken.data() + i, "BC\xc0\xde", 4) == 0) { bc_at = i; break; }
            }
            if (bc_at != 0) {
                broken[bc_at + 2] ^= 0xFFu;  // the bitcode signature, flipped
                const blackwall::dxil::DxilValidationResult refused =
                    blackwall::dxil::ValidateDxbcContainer(broken);
                if (refused.available) {
                    SX_CHECK(!refused.passed);
                    // A judged refusal: a verdict through the operation
                    // result, and the call itself answered 0 for it.
                    SX_CHECK(!refused.call_failed);
                }
            }
            std::vector<uint8_t> corrupt = lifted;
            if (corrupt.size() > 64) {
                corrupt[corrupt.size() - 8] ^= 0xFFu;  // a byte in the container's tail
                const blackwall::dxil::DxilValidationResult failed =
                    blackwall::dxil::ValidateDxbcContainer(corrupt);
                if (failed.available) {
                    SX_CHECK(!failed.passed);
                    // The tail corruption lands in the class the boot
                    // measured on this dxil.dll: the call fails with a bare
                    // E_FAIL and no operation result.  A dxil.dll that
                    // answers such a container through the operation result
                    // would refuse it with its own words instead - either
                    // way the two outcomes stay apart.
                    if (failed.call_failed) {
                        SX_CHECK(failed.error.find("Validate call failed") == 0);
                    }
                }
            }
        }
    }

    // Issue #831: the fixed-function block decodes into the host's own enum
    // values - depth test, stencil, cull, fill, blend factors, two render
    // targets, sample description and topology - and the empty or malformed
    // block leaves the defaults and is refused with a named reason.
    {
        const uint32_t all_groups = blackwall::gpu::kCacheFixedFunctionGroupMask;
        FixedFunctionBlock block(all_groups);
        const size_t ras = blackwall::gpu::kCacheFixedFunctionRasterizerOffset;
        block.Put(ras + 0x00u, 2u);    // D3D12_FILL_MODE_WIREFRAME
        block.Put(ras + 0x04u, 3u);    // D3D12_CULL_MODE_BACK
        block.Put(ras + 0x08u, 1u);    // front counter clockwise on
        block.Put(ras + 0x0Cu, 2u);    // depth clip off
        block.Put(ras + 0x10u, 1u);    // multisample on
        block.Put(ras + 0x14u, 2u);    // antialiased lines off
        block.Put(ras + 0x18u, 4u);    // forced sample count 4
        block.Put(ras + 0x1Cu, 1u);    // conservative raster on
        const size_t ds = blackwall::gpu::kCacheFixedFunctionDepthStencilOffset;
        block.Put(ds + 0x00u, 1u);     // depth enable on
        block.Put(ds + 0x04u, 1u);     // depth write mask ALL
        block.Put(ds + 0x08u, 2u);     // D3D12_COMPARISON_FUNC_LESS
        block.Put(ds + 0x0Cu, 1u);     // stencil enable on
        block.Put(ds + 0x10u, 0xFFu);  // stencil read mask
        block.Put(ds + 0x14u, 0x0Fu);  // stencil write mask
        block.Put(ds + 0x18u, 1u);     // front fail KEEP
        block.Put(ds + 0x1Cu, 2u);     // front depth fail ZERO
        block.Put(ds + 0x20u, 3u);     // front pass REPLACE
        block.Put(ds + 0x24u, 4u);     // front func GREATER
        block.Put(ds + 0x28u, 5u);     // back fail DECR_SAT
        block.Put(ds + 0x2Cu, 6u);     // back depth fail INVERT
        block.Put(ds + 0x30u, 7u);     // back pass INCR
        block.Put(ds + 0x34u, 2u);     // back func LESS
        const size_t bl = blackwall::gpu::kCacheFixedFunctionBlendOffset;
        block.Put(bl + 0x00u, 1u);     // independent blend on
        block.Put(bl + 0x04u + 0x00u, 1u);   // RT0 blend on
        block.Put(bl + 0x04u + 0x04u, 5u);   // SRC_ALPHA
        block.Put(bl + 0x04u + 0x08u, 6u);   // INV_SRC_ALPHA
        block.Put(bl + 0x04u + 0x0Cu, 1u);   // ADD
        block.Put(bl + 0x04u + 0x10u, 2u);   // ONE
        block.Put(bl + 0x04u + 0x14u, 6u);   // INV_SRC_ALPHA
        block.Put(bl + 0x04u + 0x18u, 1u);   // ADD
        block.Put(bl + 0x04u + 0x1Cu, 0x0Fu);  // write mask ALL
        block.Put(bl + 0x24u + 0x00u, 1u);   // RT1 blend on
        block.Put(bl + 0x24u + 0x04u, 2u);   // ONE
        block.Put(bl + 0x24u + 0x08u, 2u);   // ONE
        block.Put(bl + 0x24u + 0x0Cu, 1u);   // ADD
        block.Put(bl + 0x24u + 0x10u, 2u);   // ONE
        block.Put(bl + 0x24u + 0x14u, 2u);   // ONE
        block.Put(bl + 0x24u + 0x18u, 1u);   // ADD
        block.Put(bl + 0x24u + 0x1Cu, 0x0Fu);  // write mask ALL
        const size_t rt = blackwall::gpu::kCacheFixedFunctionRenderTargetsOffset;
        block.Put(rt + 0x00u, 2u);     // two render targets
        block.Put(rt + 0x04u, 28u);    // R8G8B8A8_UNORM
        block.Put(rt + 0x08u, 10u);    // R16G16B16A16_FLOAT
        block.Put(rt + 0x24u, 45u);    // D24_UNORM_S8_UINT
        block.Put(blackwall::gpu::kCacheFixedFunctionSampleOffset + 0x00u, 4u);
        block.Put(blackwall::gpu::kCacheFixedFunctionTopologyOffset, 3u);

        // The structural validator accepts the block as built.
        SX_CHECK(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                     block.bytes.data(), block.bytes.size())
                     .ok());
        blackwall::CacheFixedFunctionState fx{};
        const blackwall::Status st = blackwall::DecodePipelineCacheFixedFunction(
            block.bytes.data(), block.bytes.size(), fx);
        SX_CHECK(st.ok());
        SX_CHECK_EQ(fx.fill_mode, 2u);
        SX_CHECK_EQ(fx.cull_mode, 3u);
        SX_CHECK_EQ(fx.front_counter_clockwise, 1u);
        SX_CHECK_EQ(fx.depth_clip_enable, 2u);
        SX_CHECK_EQ(fx.forced_sample_count, 4u);
        SX_CHECK_EQ(fx.conservative_raster, 1u);
        SX_CHECK_EQ(fx.depth_enable, 1u);
        SX_CHECK_EQ(fx.depth_write_mask, 1u);
        SX_CHECK_EQ(fx.depth_func, 2u);
        SX_CHECK_EQ(fx.stencil_enable, 1u);
        SX_CHECK_EQ(fx.stencil_read_mask, 0xFFu);
        SX_CHECK_EQ(fx.stencil_write_mask, 0x0Fu);
        SX_CHECK_EQ(fx.front_stencil_pass_op, 3u);
        SX_CHECK_EQ(fx.front_stencil_func, 4u);
        SX_CHECK_EQ(fx.back_stencil_fail_op, 5u);
        SX_CHECK_EQ(fx.back_stencil_depth_fail_op,6u);
        SX_CHECK_EQ(fx.independent_blend_enable, 1u);
        SX_CHECK_EQ(fx.blend_targets[0].blend_enable, 1u);
        SX_CHECK_EQ(fx.blend_targets[0].src_blend, 5u);
        SX_CHECK_EQ(fx.blend_targets[0].dest_blend, 6u);
        SX_CHECK_EQ(fx.blend_targets[0].blend_op, 1u);
        SX_CHECK_EQ(fx.blend_targets[0].src_blend_alpha, 2u);
        SX_CHECK_EQ(fx.blend_targets[0].dest_blend_alpha, 6u);
        SX_CHECK_EQ(fx.blend_targets[0].write_mask, 0x0Fu);
        SX_CHECK_EQ(fx.blend_targets[1].src_blend, 2u);
        SX_CHECK_EQ(fx.num_render_targets, 2u);
        SX_CHECK_EQ(fx.rtv_formats[0], 28u);
        SX_CHECK_EQ(fx.rtv_formats[1], 10u);
        SX_CHECK_EQ(fx.dsv_format, 45u);
        SX_CHECK_EQ(fx.sample_count, 4u);
        SX_CHECK_EQ(fx.primitive_topology_type, 3u);
        SX_CHECK_EQ(fx.decoded_fields, 45u);
        SX_CHECK_EQ(fx.defaulted_fields, 0u);
    }
    // A word the host's enum table refuses keeps the field's default, is
    // counted, and does not fail the block; a stated enable fills its
    // dependent fields with the host-valid fallback and a stated render-target
    // count fills a missing format with the current default form.
    {
        const uint32_t mask = blackwall::gpu::kCacheFixedFunctionGroupRasterizer |
                              blackwall::gpu::kCacheFixedFunctionGroupBlend |
                              blackwall::gpu::kCacheFixedFunctionGroupRenderTargets;
        FixedFunctionBlock block(mask);
        const size_t ras = blackwall::gpu::kCacheFixedFunctionRasterizerOffset;
        block.Put(ras + 0x00u, 2u);     // fill mode WIREFRAME is valid
        block.Put(ras + 0x04u, 0xFFFFu);  // cull mode outside the enum table
        block.Put(blackwall::gpu::kCacheFixedFunctionBlendOffset + 0x04u, 1u);  // RT0 blend on
        block.Put(blackwall::gpu::kCacheFixedFunctionBlendOffset + 0x08u, 12u);  // SRC_BLEND gap
        const size_t rt = blackwall::gpu::kCacheFixedFunctionRenderTargetsOffset;
        block.Put(rt + 0x00u, 2u);
        block.Put(rt + 0x04u, 28u);
        blackwall::CacheFixedFunctionState fx{};
        SX_CHECK(blackwall::DecodePipelineCacheFixedFunction(
                     block.bytes.data(), block.bytes.size(), fx)
                     .ok());
        SX_CHECK_EQ(fx.fill_mode, 2u);
        SX_CHECK_EQ(fx.cull_mode, 0u);
        // RT0 blend enable and RT0 format are the stated valid words; the run
        // of six dependent blend words and the missing second format are the
        // counted fallbacks, and the refused cull word is one more.
        SX_CHECK_EQ(fx.blend_targets[0].blend_enable, 1u);
        SX_CHECK_EQ(fx.blend_targets[0].src_blend, 2u);  // fallback ONE
        SX_CHECK_EQ(fx.blend_targets[0].dest_blend, 2u);
        SX_CHECK_EQ(fx.blend_targets[0].blend_op, 1u);
        SX_CHECK_EQ(fx.rtv_formats[0], 28u);
        SX_CHECK_EQ(fx.rtv_formats[1], 28u);
        SX_CHECK_EQ(fx.decoded_fields, 4u);
        SX_CHECK_EQ(fx.defaulted_fields, 8u);
    }
    // Zeroed and undecodable blocks: the strict header checks refuse them with
    // a named reason and leave the state cleared, and a valid header with
    // zeroed words decodes to zero fields so the caller keeps every default.
    {
        std::vector<uint8_t> zeroed(32u, 0u);
        blackwall::CacheFixedFunctionState fx{};
        const blackwall::Status zero_st =
            blackwall::DecodePipelineCacheFixedFunction(zeroed.data(), zeroed.size(), fx);
        SX_CHECK(!zero_st.ok());
        SX_CHECK(zero_st.message.find("tag") != std::string::npos);
        SX_CHECK_EQ(fx.decoded_fields, 0u);

        std::vector<uint8_t> garbage(32u, 0xAAu);
        SX_CHECK(!blackwall::DecodePipelineCacheFixedFunction(
                      garbage.data(), garbage.size(), fx)
                      .ok());

        FixedFunctionBlock empty_words(blackwall::gpu::kCacheFixedFunctionGroupMask);
        const blackwall::Status empty_st = blackwall::DecodePipelineCacheFixedFunction(
            empty_words.bytes.data(), empty_words.bytes.size(), fx);
        SX_CHECK(empty_st.ok());
        SX_CHECK_EQ(fx.decoded_fields, 0u);
        SX_CHECK_EQ(fx.defaulted_fields, 0u);
        SX_CHECK_EQ(fx.fill_mode, 0u);
        SX_CHECK_EQ(fx.depth_enable, 0u);
        SX_CHECK_EQ(fx.num_render_targets, 0u);

        // A stated depth enable with no function receives the documented
        // host-valid fallback (ALWAYS) and counts as one defaulted field.
        FixedFunctionBlock depth_only(blackwall::gpu::kCacheFixedFunctionGroupDepthStencil);
        depth_only.Put(blackwall::gpu::kCacheFixedFunctionDepthStencilOffset, 1u);
        SX_CHECK(blackwall::DecodePipelineCacheFixedFunction(
                     depth_only.bytes.data(), depth_only.bytes.size(), fx)
                     .ok());
        SX_CHECK_EQ(fx.depth_enable, 1u);
        SX_CHECK_EQ(fx.depth_func, 8u);
        SX_CHECK_EQ(fx.decoded_fields, 1u);
        SX_CHECK_EQ(fx.defaulted_fields, 1u);

        // Header words the reader refuses each name the reason they failed.
        FixedFunctionBlock bad_size(blackwall::gpu::kCacheFixedFunctionGroupMask);
        bad_size.Put(0x04u, 0x100u);
        const blackwall::Status size_st = blackwall::DecodePipelineCacheFixedFunction(
            bad_size.bytes.data(), bad_size.bytes.size(), fx);
        SX_CHECK(!size_st.ok());
        SX_CHECK(size_st.message.find("size") != std::string::npos);

        FixedFunctionBlock bad_version(blackwall::gpu::kCacheFixedFunctionGroupMask);
        bad_version.Put(0x08u, 2u);
        const blackwall::Status version_st = blackwall::DecodePipelineCacheFixedFunction(
            bad_version.bytes.data(), bad_version.bytes.size(), fx);
        SX_CHECK(!version_st.ok());
        SX_CHECK(version_st.message.find("version") != std::string::npos);

        FixedFunctionBlock bad_mask(0x40u);
        const blackwall::Status mask_st = blackwall::DecodePipelineCacheFixedFunction(
            bad_mask.bytes.data(), bad_mask.bytes.size(), fx);
        SX_CHECK(!mask_st.ok());
        SX_CHECK(mask_st.message.find("reserved") != std::string::npos);

        FixedFunctionBlock truncated(blackwall::gpu::kCacheFixedFunctionGroupRasterizer);
        truncated.bytes.resize(0x20u);
        truncated.Put(0x04u, 0x20u);
        const blackwall::Status bounds_st = blackwall::DecodePipelineCacheFixedFunction(
            truncated.bytes.data(), truncated.bytes.size(), fx);
        SX_CHECK(!bounds_st.ok());
        SX_CHECK(bounds_st.message.find("rasterizer") != std::string::npos);
    }
    // The structural validator names each rule the shape breaks.
    {
        FixedFunctionBlock clean(blackwall::gpu::kCacheFixedFunctionGroupMask);
        SX_CHECK(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                     clean.bytes.data(), clean.bytes.size())
                     .ok());
        FixedFunctionBlock bad_tag(blackwall::gpu::kCacheFixedFunctionGroupMask);
        bad_tag.Put(0x00u, 0u);
        SX_CHECK(HasFinding(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                                bad_tag.bytes.data(), bad_tag.bytes.size()),
                            "cache.fx.tag"));
        FixedFunctionBlock bad_size(blackwall::gpu::kCacheFixedFunctionGroupMask);
        bad_size.Put(0x04u, 0x100u);
        SX_CHECK(HasFinding(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                                bad_size.bytes.data(), bad_size.bytes.size()),
                            "cache.fx.size"));
        FixedFunctionBlock bad_version(blackwall::gpu::kCacheFixedFunctionGroupMask);
        bad_version.Put(0x08u, 2u);
        SX_CHECK(HasFinding(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                                bad_version.bytes.data(), bad_version.bytes.size()),
                            "cache.fx.version"));
        FixedFunctionBlock bad_mask(0x40u);
        SX_CHECK(HasFinding(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                                bad_mask.bytes.data(), bad_mask.bytes.size()),
                            "cache.fx.group_mask"));
        FixedFunctionBlock truncated(blackwall::gpu::kCacheFixedFunctionGroupMask);
        truncated.bytes.resize(0x20u);
        truncated.Put(0x04u, 0x20u);
        SX_CHECK(HasFinding(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                                truncated.bytes.data(), truncated.bytes.size()),
                            "cache.fx.group_bounds"));
        SX_CHECK(HasFinding(blackwall::gpu::ValidatePipelineCacheFixedFunctionStructure(
                                clean.bytes.data(), 8u),
                            "cache.fx.shape"));
    }
    // The record's two stage programs - the shapes the pipeline-cache path
    // lifts into the host description - still translate to modules dxil.dll
    // accepts, so the fixed-function decode is not masking a stage regression.
    {
        for (uint32_t target : {12u, 8u}) {
            const std::vector<uint8_t> program = BareProgram(target);
            blackwall::ShaderTranslationResult tr{};
            const blackwall::Status lift = blackwall::TranslateXboxShaderToPc(program, tr);
            SX_CHECK(lift.ok());
            SX_CHECK(!tr.pc_bytecode.empty());
            if (lift.ok() && !tr.pc_bytecode.empty()) {
                const blackwall::dxil::DxilValidationResult vr =
                    blackwall::dxil::ValidateDxbcContainer(tr.pc_bytecode);
                if (!vr.available) {
                    std::cout << "[test_d3d12_xs_cache_decoder] no dxil.dll, the lifted record "
                                 "stage is not judged here\n";
                } else {
                    if (!vr.passed) {
                        std::fprintf(stderr,
                                     "[test_d3d12_xs_cache_decoder] dxil.dll refused the "
                                     "lifted record stage: %s\n",
                                     vr.error.c_str());
                    }
                    SX_CHECK(vr.passed);
                }
            }
        }
    }

    std::cout << "[test_d3d12_xs_cache_decoder] the four decodes answer\n";
    return 0;
}

}  // namespace

#if defined(_WIN32)

#include "blackwall/gpu/d3d12_xs_abi.h"

namespace {

constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestDevCreatePipelineStateCacheDesc = 57;
constexpr int kGuestRelease = 2;

template <typename... Args>
intptr_t CallComObject(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

bool CreateWarpTestDevice(uint64_t* out_handle) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    return D3D12XboxCreateSyntheticDevice(&params, out_handle) == 0 && *out_handle != 0;
}

// The record the boot hands slot 57, built in the layout the shim reads: the
// signature object at 0x00, two lead {pointer, size} blocks, then
// {code, code size, metadata, metadata size} slots, and the record's own size
// word at 0x118.
constexpr size_t kRecordBytes = 0x120;
constexpr size_t kRootSignatureAt = 0x00;
constexpr size_t kLeadA = 0x08;
constexpr size_t kLeadB = 0x18;
constexpr size_t kSlotBase = 0x28;
constexpr size_t kSlotStride = 0x20;
constexpr size_t kSizeWord = 0x118;

void PutPointer(std::vector<uint8_t>& record, size_t at, const void* p) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    std::memcpy(record.data() + at, &v, sizeof(v));
}
void PutQword(std::vector<uint8_t>& record, size_t at, uint64_t v) {
    std::memcpy(record.data() + at, &v, sizeof(v));
}

// A record with the four shapes: an undecodable fixed-function lead block (the
// shim skips and counts it), the input-signature blob in lead B, a vertex
// stage and a pixel stage in the slots, each with the class' stage metadata.
std::vector<uint8_t> BuildRecord(void* root_signature, const std::vector<uint8_t>& lead_a,
                                 const std::vector<uint8_t>& lead_b,
                                 const std::vector<uint8_t>& vs_code,
                                 const std::vector<uint8_t>& vs_meta,
                                 const std::vector<uint8_t>& ps_code,
                                 const std::vector<uint8_t>& ps_meta) {
    std::vector<uint8_t> record(kRecordBytes, 0u);
    PutPointer(record, kRootSignatureAt, root_signature);
    PutPointer(record, kLeadA, lead_a.data());
    PutQword(record, kLeadA + 8, lead_a.size());
    PutPointer(record, kLeadB, lead_b.data());
    PutQword(record, kLeadB + 8, lead_b.size());
    PutPointer(record, kSlotBase, vs_code.data());
    PutQword(record, kSlotBase + 8, vs_code.size());
    PutPointer(record, kSlotBase + 0x10, vs_meta.data());
    PutQword(record, kSlotBase + 0x18, vs_meta.size());
    PutPointer(record, kSlotBase + kSlotStride, ps_code.data());
    PutQword(record, kSlotBase + kSlotStride + 8, ps_code.size());
    PutPointer(record, kSlotBase + kSlotStride + 0x10, ps_meta.data());
    PutQword(record, kSlotBase + kSlotStride + 0x18, ps_meta.size());
    PutQword(record, kSizeWord, kRecordBytes);
    return record;
}

// Part B, live on WARP: the record answers with a state; the record whose
// stage decodes to nothing is refused, never answered with a null state.
int TestRecordsLiveOnWarp() {
    uint64_t device = 0;
    SX_CHECK(CreateWarpTestDevice(&device));
    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
    SX_REQUIRE(guest_device != nullptr);

    // The record's signature object.
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rs_desc.NumStaticSamplers = 1u;
    rs_desc.pStaticSamplers = &sampler;
    ID3DBlob* rs_blob = nullptr;
    SX_CHECK_EQ(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rs_blob,
                                            nullptr),
                S_OK);
    void* root_signature = nullptr;
    SX_CHECK_EQ(CallComObject(guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                              reinterpret_cast<uintptr_t>(rs_blob->GetBufferPointer()),
                              static_cast<uintptr_t>(rs_blob->GetBufferSize()), uintptr_t{0},
                              reinterpret_cast<uintptr_t>(&root_signature)),
                0);
    rs_blob->Release();
    SX_REQUIRE(root_signature != nullptr);

    // The signature the duplicate-semantic record is built under: the same
    // static sampler, plus the input-assembler flag the host requires of a
    // signature a state with a non-empty input layout is built under.
    D3D12_ROOT_SIGNATURE_DESC ia_rs_desc{};
    ia_rs_desc.NumStaticSamplers = 1u;
    ia_rs_desc.pStaticSamplers = &sampler;
    ia_rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* ia_rs_blob = nullptr;
    SX_CHECK_EQ(D3D12SerializeRootSignature(&ia_rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                            &ia_rs_blob, nullptr),
                S_OK);
    void* ia_root_signature = nullptr;
    SX_CHECK_EQ(CallComObject(guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                              reinterpret_cast<uintptr_t>(ia_rs_blob->GetBufferPointer()),
                              static_cast<uintptr_t>(ia_rs_blob->GetBufferSize()), uintptr_t{0},
                              reinterpret_cast<uintptr_t>(&ia_root_signature)),
                0);
    ia_rs_blob->Release();
    SX_REQUIRE(ia_root_signature != nullptr);

    // The record's shapes. Both lead blocks are the record's own structure -
    // the fixed-function blob and a second structure blob the decoders do not
    // name, thirty-two bytes each - and the slots carry the two stages with
    // the class' stage metadata. The state must build on the stages alone,
    // with the structure blocks skipped and counted, the way the boot's
    // records whose input-signature blob is absent still have to answer.
    std::vector<uint8_t> fixed_function(32u, 0xAAu);
    std::vector<uint8_t> second_structure(32u, 0x55u);
    const std::vector<uint8_t> vs_code = BareProgram(12u);
    const std::vector<uint8_t> ps_code = BareProgram(8u);
    const std::vector<uint8_t> vs_meta = StageMetadataSharedRegister();
    const std::vector<uint8_t> ps_meta = StageMetadataSamplerOnly();

    const std::vector<uint8_t> record =
        BuildRecord(root_signature, fixed_function, second_structure, vs_code, vs_meta, ps_code,
                    ps_meta);
    void* pso = nullptr;
    const intptr_t hr = CallComObject(guest_device, kGuestDevCreatePipelineStateCacheDesc,
                                      reinterpret_cast<uintptr_t>(record.data()), uintptr_t{0},
                                      reinterpret_cast<uintptr_t>(&pso));
    if (hr != 0 || pso == nullptr) {
        std::fprintf(stderr,
                     "[test_d3d12_xs_cache_decoder] the record was refused: 0x%08llx - the four "
                     "shapes must answer with a state\n",
                     static_cast<unsigned long long>(static_cast<uint32_t>(hr)));
        return 1;
    }
    CallComObject(pso, kGuestRelease);

    // Issue #831: the 0xAA lead block carries no fixed-function tag, so the
    // state kept the documented defaults and the record counted as defaulted.
    D3D12XBOX_CACHE_DESC_FIXED_FUNCTION before{ };
    SX_CHECK_EQ(BlackwallGetLastCacheDescFixedFunction(&before), 0);
    SX_CHECK_EQ(before.DecodedFields, 0u);
    SX_CHECK_EQ(before.DefaultedFields, 0u);
    SX_CHECK_EQ(before.DepthEnable, 0u);
    SX_CHECK_EQ(before.CullMode, static_cast<uint32_t>(D3D12_CULL_MODE_NONE));
    SX_CHECK_EQ(before.FillMode, static_cast<uint32_t>(D3D12_FILL_MODE_SOLID));
    SX_CHECK_EQ(before.DepthClipEnable, 1u);
    SX_CHECK_EQ(before.BlendEnable[0], 0u);
    SX_CHECK_EQ(before.NumRenderTargets, 1u);
    SX_CHECK_EQ(before.RTVFormats[0], static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM));
    SX_CHECK_EQ(before.SampleCount, 1u);
    SX_CHECK_EQ(before.DecodedRecords, 0u);
    SX_CHECK_EQ(before.DefaultedRecords, 1u);

    // Issue #831: a record whose fixed-function block states depth test on
    // with LESS, cull BACK, solid fill, a blend on render target 0, two
    // render-target formats, a 4x sample description and triangle topology
    // builds a state whose captured description carries every one of them.
    {
        FixedFunctionBlock fx(blackwall::gpu::kCacheFixedFunctionGroupMask);
        const size_t ras = blackwall::gpu::kCacheFixedFunctionRasterizerOffset;
        fx.Put(ras + 0x00u, 3u);  // D3D12_FILL_MODE_SOLID
        fx.Put(ras + 0x04u, 3u);  // D3D12_CULL_MODE_BACK
        const size_t ds = blackwall::gpu::kCacheFixedFunctionDepthStencilOffset;
        fx.Put(ds + 0x00u, 1u);   // depth enable on
        fx.Put(ds + 0x04u, 1u);   // depth write mask ALL
        fx.Put(ds + 0x08u, 2u);   // D3D12_COMPARISON_FUNC_LESS
        const size_t bl = blackwall::gpu::kCacheFixedFunctionBlendOffset;
        fx.Put(bl + 0x04u + 0x00u, 1u);     // RT0 blend on
        fx.Put(bl + 0x04u + 0x04u, 5u);     // SRC_ALPHA
        fx.Put(bl + 0x04u + 0x08u, 6u);     // INV_SRC_ALPHA
        fx.Put(bl + 0x04u + 0x0Cu, 1u);     // ADD
        fx.Put(bl + 0x04u + 0x10u, 2u);     // ONE
        fx.Put(bl + 0x04u + 0x14u, 6u);     // INV_SRC_ALPHA
        fx.Put(bl + 0x04u + 0x18u, 1u);     // ADD
        fx.Put(bl + 0x04u + 0x1Cu, 0x0Fu);  // write mask ALL
        const size_t rt = blackwall::gpu::kCacheFixedFunctionRenderTargetsOffset;
        fx.Put(rt + 0x00u, 2u);   // two render targets
        fx.Put(rt + 0x04u, 28u);  // R8G8B8A8_UNORM
        fx.Put(rt + 0x08u, 10u);  // R16G16B16A16_FLOAT
        fx.Put(blackwall::gpu::kCacheFixedFunctionSampleOffset, 4u);
        fx.Put(blackwall::gpu::kCacheFixedFunctionTopologyOffset, 3u);
        const std::vector<uint8_t> fx_record = BuildRecord(
            root_signature, fx.bytes, second_structure, vs_code, vs_meta, ps_code, ps_meta);
        void* fx_pso = nullptr;
        const intptr_t fx_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(fx_record.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&fx_pso));
        if (fx_hr != 0 || fx_pso == nullptr) {
            std::fprintf(stderr,
                         "[test_d3d12_xs_cache_decoder] the fixed-function record was "
                         "refused: 0x%08llx\n",
                         static_cast<unsigned long long>(static_cast<uint32_t>(fx_hr)));
            return 1;
        }
        CallComObject(fx_pso, kGuestRelease);
        D3D12XBOX_CACHE_DESC_FIXED_FUNCTION got{};
        SX_CHECK_EQ(BlackwallGetLastCacheDescFixedFunction(&got), 0);
        SX_CHECK_EQ(got.DepthEnable, 1u);
        SX_CHECK_EQ(got.DepthFunc, static_cast<uint32_t>(D3D12_COMPARISON_FUNC_LESS));
        SX_CHECK_EQ(got.DepthWriteMask, static_cast<uint32_t>(D3D12_DEPTH_WRITE_MASK_ALL));
        SX_CHECK_EQ(got.CullMode, static_cast<uint32_t>(D3D12_CULL_MODE_BACK));
        SX_CHECK_EQ(got.FillMode, static_cast<uint32_t>(D3D12_FILL_MODE_SOLID));
        SX_CHECK_EQ(got.BlendEnable[0], 1u);
        SX_CHECK_EQ(got.SrcBlend[0], static_cast<uint32_t>(D3D12_BLEND_SRC_ALPHA));
        SX_CHECK_EQ(got.DestBlend[0], static_cast<uint32_t>(D3D12_BLEND_INV_SRC_ALPHA));
        SX_CHECK_EQ(got.BlendOp[0], static_cast<uint32_t>(D3D12_BLEND_OP_ADD));
        SX_CHECK_EQ(got.SrcBlendAlpha[0], static_cast<uint32_t>(D3D12_BLEND_ONE));
        SX_CHECK_EQ(got.DestBlendAlpha[0], static_cast<uint32_t>(D3D12_BLEND_INV_SRC_ALPHA));
        SX_CHECK_EQ(got.BlendOpAlpha[0], static_cast<uint32_t>(D3D12_BLEND_OP_ADD));
        SX_CHECK_EQ(got.RenderTargetWriteMask[0], 0x0Fu);
        SX_CHECK_EQ(got.NumRenderTargets, 2u);
        SX_CHECK_EQ(got.RTVFormats[0], static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM));
        SX_CHECK_EQ(got.RTVFormats[1], static_cast<uint32_t>(DXGI_FORMAT_R16G16B16A16_FLOAT));
        SX_CHECK_EQ(got.SampleCount, 4u);
        SX_CHECK_EQ(got.SampleQuality, 0u);
        SX_CHECK_EQ(got.PrimitiveTopologyType,
                    static_cast<uint32_t>(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE));
        SX_CHECK_EQ(got.DecodedFields, 18u);
        SX_CHECK_EQ(got.DefaultedFields, 0u);
        SX_CHECK_EQ(got.DecodedRecords, before.DecodedRecords + 1u);
        SX_CHECK_EQ(got.DefaultedRecords, before.DefaultedRecords);
    }

    // Issue #831: a record whose fixed-function block has a valid header and
    // zeroed field words still builds with the current defaults and increments
    // the counted fallback; nothing crashes.
    {
        D3D12XBOX_CACHE_DESC_FIXED_FUNCTION prior{};
        SX_CHECK_EQ(BlackwallGetLastCacheDescFixedFunction(&prior), 0);
        FixedFunctionBlock zeroed(blackwall::gpu::kCacheFixedFunctionGroupMask);
        const std::vector<uint8_t> zeroed_record = BuildRecord(
            root_signature, zeroed.bytes, second_structure, vs_code, vs_meta, ps_code, ps_meta);
        void* zero_pso = nullptr;
        const intptr_t zero_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(zeroed_record.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&zero_pso));
        SX_CHECK_EQ(zero_hr, 0);
        SX_CHECK(zero_pso != nullptr);
        if (zero_pso != nullptr) CallComObject(zero_pso, kGuestRelease);
        D3D12XBOX_CACHE_DESC_FIXED_FUNCTION got{};
        SX_CHECK_EQ(BlackwallGetLastCacheDescFixedFunction(&got), 0);
        SX_CHECK_EQ(got.DepthEnable, 0u);
        SX_CHECK_EQ(got.CullMode, static_cast<uint32_t>(D3D12_CULL_MODE_NONE));
        SX_CHECK_EQ(got.FillMode, static_cast<uint32_t>(D3D12_FILL_MODE_SOLID));
        SX_CHECK_EQ(got.DepthClipEnable, 1u);
        SX_CHECK_EQ(got.BlendEnable[0], 0u);
        SX_CHECK_EQ(got.NumRenderTargets, 1u);
        SX_CHECK_EQ(got.RTVFormats[0], static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM));
        SX_CHECK_EQ(got.SampleCount, 1u);
        SX_CHECK_EQ(got.PrimitiveTopologyType,
                    static_cast<uint32_t>(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE));
        SX_CHECK_EQ(got.DecodedFields, 0u);
        SX_CHECK_EQ(got.DecodedRecords, prior.DecodedRecords);
        SX_CHECK_EQ(got.DefaultedRecords, prior.DefaultedRecords + 1u);
    }

    // Issue #831: a block that claims the fixed-function tag but carries a
    // size word that does not name its bytes is refused with its named reason
    // and the record still builds with the defaults.
    {
        D3D12XBOX_CACHE_DESC_FIXED_FUNCTION prior{};
        SX_CHECK_EQ(BlackwallGetLastCacheDescFixedFunction(&prior), 0);
        FixedFunctionBlock bad_size(blackwall::gpu::kCacheFixedFunctionGroupMask);
        bad_size.Put(0x04u, 0x100u);
        const std::vector<uint8_t> bad_record = BuildRecord(
            root_signature, bad_size.bytes, second_structure, vs_code, vs_meta, ps_code, ps_meta);
        void* bad_pso = nullptr;
        const intptr_t bad_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(bad_record.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&bad_pso));
        SX_CHECK_EQ(bad_hr, 0);
        SX_CHECK(bad_pso != nullptr);
        if (bad_pso != nullptr) CallComObject(bad_pso, kGuestRelease);
        D3D12XBOX_CACHE_DESC_FIXED_FUNCTION got{};
        SX_CHECK_EQ(BlackwallGetLastCacheDescFixedFunction(&got), 0);
        SX_CHECK_EQ(got.DepthEnable, 0u);
        SX_CHECK_EQ(got.NumRenderTargets, 1u);
        SX_CHECK_EQ(got.DecodedFields, 0u);
        SX_CHECK_EQ(got.DecodedRecords, prior.DecodedRecords);
        SX_CHECK_EQ(got.DefaultedRecords, prior.DefaultedRecords + 1u);
    }

    // Issue #832: a record with a vertex stage only is the standard depth-only
    // shape. It builds and returns a state, moves the depth-only counter once
    // and leaves the refused-record counter at zero; a record with no vertex
    // stage is still refused with its own answer and counted as refused.
    {
        BlackwallResetPipelineCacheDescStats();
        D3D12XBOX_PIPELINE_CACHE_DESC_STATS before_stats{};
        SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(&before_stats), 0);
        SX_CHECK_EQ(before_stats.Seen, uint64_t{0});
        SX_CHECK_EQ(before_stats.DepthOnly, uint64_t{0});

        const std::vector<uint8_t> vertex_only_record =
            BuildRecord(root_signature, fixed_function, second_structure, vs_code, vs_meta, {},
                        {});
        void* depth_only_pso = nullptr;
        const intptr_t depth_only_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(vertex_only_record.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&depth_only_pso));
        if (depth_only_hr != 0 || depth_only_pso == nullptr) {
            std::fprintf(stderr,
                         "[test_d3d12_xs_cache_decoder] the vertex-only record was refused: "
                         "0x%08llx - a depth-only state must build\n",
                         static_cast<unsigned long long>(
                             static_cast<uint32_t>(depth_only_hr)));
            return 1;
        }
        D3D12XBOX_PIPELINE_CACHE_DESC_STATS after{};
        SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(&after), 0);
        SX_CHECK_EQ(after.Seen, uint64_t{1});
        SX_CHECK_EQ(after.Created, uint64_t{1});
        SX_CHECK_EQ(after.Refused, uint64_t{0});
        SX_CHECK_EQ(after.DepthOnly, uint64_t{1});
        CallComObject(depth_only_pso, kGuestRelease);

        const std::vector<uint8_t> no_vertex_record =
            BuildRecord(root_signature, fixed_function, second_structure, {}, {}, ps_code,
                        ps_meta);
        void* no_vertex_pso = nullptr;
        const intptr_t no_vertex_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(no_vertex_record.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&no_vertex_pso));
        SX_CHECK_EQ(no_vertex_hr, static_cast<intptr_t>(static_cast<int32_t>(0x80070057u)));
        SX_CHECK(no_vertex_pso == nullptr);
        D3D12XBOX_PIPELINE_CACHE_DESC_STATS refused_stats{};
        SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(&refused_stats), 0);
        SX_CHECK_EQ(refused_stats.Seen, uint64_t{2});
        SX_CHECK_EQ(refused_stats.Created, uint64_t{1});
        SX_CHECK_EQ(refused_stats.Refused, uint64_t{1});
        SX_CHECK_EQ(refused_stats.DepthOnly, uint64_t{1});
    }

    // The record whose stage block decodes to nothing - a program that exports
    // no target - is refused with the record's own answer. The stage is
    // skipped and counted; no null state is handed back as a success.
    const std::vector<uint8_t> silent_code = [] {
        std::vector<uint8_t> code;
        push_u32(code, kEndpgm);
        while (code.size() < 64u) push_u32(code, 0xDEADBEEFu);
        return code;
    }();
    const std::vector<uint8_t> silent_record = BuildRecord(
        root_signature, fixed_function, second_structure, silent_code, vs_meta, ps_code, ps_meta);
    void* refused_pso = nullptr;
    const intptr_t refused_hr =
        CallComObject(guest_device, kGuestDevCreatePipelineStateCacheDesc,
                      reinterpret_cast<uintptr_t>(silent_record.data()), uintptr_t{0},
                      reinterpret_cast<uintptr_t>(&refused_pso));
    SX_CHECK(refused_hr != 0);
    SX_CHECK(refused_pso == nullptr);

    // i339: the record whose input-signature blob names one semantic twice -
    // the boot's blobs carry the same attribute through two formats - must
    // still answer with a state.  The host refuses an input layout that names
    // one (semantic, index) pair more than once ("All Semantics in the Input
    // Layout must be unique"), so the record path keeps the first occurrence
    // and drops the repeat; without that the state creation is refused and
    // the record lost whole.  The vertex stage reads the stream the first
    // element names, so the layout the dedupe leaves is one the state takes.
    {
        const auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        // A vertex program that fetches the vertex stream (user data dwords
        // 0..1) and exports the position out of it, the shape the boot's
        // vertex-fetch stages carry: the fetch reads byte offset 0, the first
        // element's byte offset.
        std::vector<uint8_t> fetch_vs;
        push_u32(fetch_vs, (0x17Du << 23) | (8u << 16) | (4u << 8) | 0u);  // s_mov_b64 s8, s0
        push_u32(fetch_vs, (0x3Du << 26) | (0x002u << 18) | (8u << 6) | (8u >> 1));  // s_load_dwordx4 s8, s8
        push_u32(fetch_vs, 125u << 25);                                    //   no soffset
        push_u32(fetch_vs, 0xe03c2000u);  // buffer_load_dwordx3 v[1:3], v0, s12, off=0, idxen
        push_u32(fetch_vs, 0x80020100u);
        push_u32(fetch_vs, (0x3Eu << 26) | (12u << 4) | 0xFu);  // exp pos0, v1..v3, v0
        push_u32(fetch_vs, 0u | (1u << 8) | (2u << 16) | (3u << 24));
        push_u32(fetch_vs, kEndpgm);
        while (fetch_vs.size() < 0x40u) push_u32(fetch_vs, 0u);
        // The vertex-stream metadata row: the descriptor table header and the
        // digest, with no binding entry - the stream is one the record's
        // layout holds none for, the way the console hands the streams over.
        std::vector<uint8_t> fetch_meta;
        const auto entry = [&push_u32, &fetch_meta](std::initializer_list<uint32_t> words) {
            for (uint32_t w : words) push_u32(fetch_meta, w);
        };
        entry({2u, 0u, 0x46u, 0x00008440u});
        entry({0x43u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
        const uint32_t declared_meta = static_cast<uint32_t>(fetch_meta.size()) - 12u;
        for (int i = 0; i < 4; ++i) {
            fetch_meta[4 + i] = static_cast<uint8_t>((declared_meta >> (i * 8)) & 0xFFu);
        }
        // The input-signature blob with one (semantic, index) pair twice: two
        // POSITION entries, the first at byte offset 0 of the stream, the
        // repeat at 12, each a three-float element.
        const auto build_duplicate_blob = []() {
            std::vector<uint8_t> blob;
            blob.resize(80u, 0u);
            const auto put_word = [&blob](size_t at, uint32_t v) {
                for (int i = 0; i < 4; ++i) {
                    blob[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
                }
            };
            put_word(0x4Cu, 2u);  // two elements
            const uint32_t offsets[2] = {0u, 12u};
            for (uint32_t element : {0u, 1u}) {
                for (int i = 0; i < 4; ++i) {
                    blob.push_back(static_cast<uint8_t>((9u >> (i * 8)) & 0xFFu));  // "POSITION\0"
                }
                for (const char* p = "POSITION"; *p != '\0'; ++p) {
                    blob.push_back(static_cast<uint8_t>(*p));
                }
                blob.push_back(0u);
                for (int i = 0; i < 24; ++i) blob.push_back(0u);
                const size_t tail_at = blob.size() - 24u;
                put_word(tail_at + 4u, 6u);               // the tail's format word, three floats
                put_word(tail_at + 10u, offsets[element]);  // the tail's byte offset
            }
            put_word(0x38u, static_cast<uint32_t>(blob.size()) - 76u);  // the size word
            return blob;
        };
        const std::vector<uint8_t> duplicate_signature = build_duplicate_blob();
        std::vector<blackwall::rdna2::CacheInputElement> elements;
        SX_CHECK(blackwall::DecodePipelineCacheInputSignature(duplicate_signature.data(),
                                                              duplicate_signature.size(),
                                                              elements).ok());
        SX_CHECK_EQ(elements.size(), 2u);  // the decode still sees both entries
        SX_CHECK(elements[0].name == "POSITION" && elements[1].name == "POSITION");
        const std::vector<uint8_t> duplicate_record =
            BuildRecord(ia_root_signature, duplicate_signature, fixed_function, fetch_vs,
                        fetch_meta, ps_code, ps_meta);
        void* deduped_pso = nullptr;
        const intptr_t deduped_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(duplicate_record.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&deduped_pso));
        if (deduped_hr != 0 || deduped_pso == nullptr) {
            std::fprintf(stderr,
                         "[test_d3d12_xs_cache_decoder] the duplicate-semantic record was "
                         "refused: 0x%08llx - the input layout must keep one of each (semantic, "
                         "index) pair\n",
                         static_cast<unsigned long long>(static_cast<uint32_t>(deduped_hr)));
            return 1;
        }
        CallComObject(deduped_pso, kGuestRelease);
    }

    // Issue #1235: with the COM cache-record path armed, a repeated record is
    // answered from the held proxy before any block is translated, so the
    // second request does not move the created cache-desc counter. Issue
    // #1238 / #1241: the second request repeats the same stages with different
    // leading structure block bytes and moved copied metadata, which the
    // console cache walker rewrites between requests for one record, and must
    // still be a reuse counted on ComReused.
    {
        _putenv_s("BLACKWALL_PSO_EVICT", "1");
        BlackwallResetPipelineCacheDescStats();
        void* first_pso = nullptr;
        const intptr_t first_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(record.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&first_pso));
        SX_CHECK_EQ(first_hr, 0);
        SX_CHECK(first_pso != nullptr);
        if (first_pso != nullptr) CallComObject(first_pso, kGuestRelease);
        D3D12XBOX_PIPELINE_CACHE_DESC_STATS after_first{};
        SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(&after_first), 0);
        SX_CHECK_EQ(after_first.Seen, uint64_t{1});
        SX_CHECK_EQ(after_first.Created, uint64_t{1});
        SX_CHECK_EQ(after_first.ComCreated, uint64_t{1});
        SX_CHECK_EQ(after_first.ComReused, uint64_t{0});

        // Issue #1238 / #1241: the leading structure blocks and copied metadata
        // differ from the first request, the stage blocks and shape do not, so
        // the record is the same identity and the held proxy answers.
        std::vector<uint8_t> fixed_function2 = fixed_function;
        fixed_function2[3] = 0xABu;
        std::vector<uint8_t> second_structure2 = second_structure;
        second_structure2[5] = 0x54u;
        // Issue #1261: the copied metadata bytes move in the console cache
        // walker while the decoded shape stays the same, so a word the decode
        // ignores (the digest row's payload) changes and the record still
        // reuses. The metadata is decoded before the early key now, so the
        // moved bytes must not alter the decoded shape.
        std::vector<uint8_t> ps_meta_moved = ps_meta;
        if (ps_meta_moved.size() > 0x34u) ps_meta_moved[0x34] ^= 0xFFu;
        const std::vector<uint8_t> record2 =
            BuildRecord(root_signature, fixed_function2, second_structure2, vs_code, vs_meta,
                        ps_code, ps_meta_moved);
        void* second_pso = nullptr;
        const intptr_t second_hr = CallComObject(
            guest_device, kGuestDevCreatePipelineStateCacheDesc,
            reinterpret_cast<uintptr_t>(record2.data()), uintptr_t{0},
            reinterpret_cast<uintptr_t>(&second_pso));
        SX_CHECK_EQ(second_hr, 0);
        SX_CHECK(second_pso != nullptr);
        if (second_pso != nullptr) CallComObject(second_pso, kGuestRelease);
        D3D12XBOX_PIPELINE_CACHE_DESC_STATS after_second{};
        SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(&after_second), 0);
        SX_CHECK_EQ(after_second.Seen, uint64_t{2});
        SX_CHECK_EQ(after_second.Created, uint64_t{1});
        SX_CHECK_EQ(after_second.Refused, uint64_t{0});
        SX_CHECK_EQ(after_second.ComCreated, uint64_t{1});
        SX_CHECK_EQ(after_second.ComReused, uint64_t{1});
        _putenv_s("BLACKWALL_PSO_EVICT", "");
        BlackwallResetPipelineCacheDescStats();
    }

    CallComObject(ia_root_signature, kGuestRelease);
    CallComObject(root_signature, kGuestRelease);
    CallComObject(guest_device, kGuestRelease);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_d3d12_xs_cache_decoder] the four-shape record answers with a state, "
                 "the silent stage's record is refused\n";
    return 0;
}

}  // namespace
#endif  // _WIN32

int main() {
    const int part_a = TestDecodes();
    if (part_a != 0) return part_a;
#if defined(_WIN32)
    const int part_b = TestRecordsLiveOnWarp();
    if (part_b != 0) return part_b;
#else
    blackwall::test::ReportSkippedPart("test_d3d12_xs_cache_decoder", "live-half",
                                       "no D3D12 on this host, the live half is skipped");
    blackwall::test::ReportSkipSummary("test_d3d12_xs_cache_decoder", 1u, 1u);
    std::cout << "[test_d3d12_xs_cache_decoder] device-free records decoded\n";
#endif
    std::cout << "[test_d3d12_xs_cache_decoder] all checks passed\n";
    return 0;
}
