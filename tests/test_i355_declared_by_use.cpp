// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// i355 - declared-by-use resource kinds for a descriptor register the console
// compiled with more than one resource kind.
//
// The console's used-resource table records a register's view description: the
// kind the title created the view with.  DXIL validates each access against the
// kind the module declares, so a register whose view description names a
// texture while every instruction that touches it is a `buffer_load_dword`
// declares a texture and dxil.dll refuses the whole module ("buffer load/store
// only works on Raw/Typed/StructuredBuffer").  The declaration has to follow how
// the shader uses the resource, not what the view description happened to say.
//
// What is checked here, all of it against the real dxil.dll:
//  * a register whose view description names a texture and whose only uses are a
//    buffer load and a buffer store is declared as a buffer and the module
//    validates (the shape the old behaviour refused);
//  * a strided view keeps its stride: the record is declared structured;
//  * a register an image op reads keeps a texture declaration even when the view
//    description says raw buffer (the i339 rule, still in force);
//  * two registers, one read as a buffer and one sampled, declare both and
//    validate, so the rule is per register and not per module;
//  * one register read BOTH ways - the mixed-use class of the issue - is refused
//    by the lift with the register, its space and both op families named.  No
//    single declaration serves a sample and a raw buffer load, and two records
//    at one register are refused as overlapping (both measured, see the comment
//    on that case), so a module dxil.dll is certain to refuse is not emitted.

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define I355_CHECK(cond)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "[test_i355_declared_by_use] FAILED: " #cond        \
                      << " at line " << __LINE__ << "\n";                    \
            return 1;                                                        \
        }                                                                    \
    } while (0)

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::ResourceBinding;
using blackwall::rdna2::ResourceBindings;
using blackwall::rdna2::ResourceClass;
using blackwall::rdna2::RootLayoutEntry;
using blackwall::rdna2::UsedResourceEntry;

// GFX10 encodings, the same ones `test_rdna2_waterfall` and
// `test_shader_pipeline` write their programs in.
constexpr uint32_t kSmemLoadDwordx4 = 0x002u;
constexpr uint32_t kMubufLoadDword = 0x00Cu;
constexpr uint32_t kMubufStoreDword = 0x01Cu;
constexpr uint32_t kMimgSample = 0x020u;
constexpr uint32_t kNullSoffset = 0x7Fu;
constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
// The user-data dwords the root layout is described by: s[6:7] is the table's
// base address, everything below is a descriptor fetched out of it.
constexpr uint32_t kTableBase = 6u;

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
    }
}

// `s_load_dwordx4 s[sdata..sdata+3], s[6:7], byte_offset`: one descriptor read
// out of the program's descriptor table.  A descriptor is four dwords, so the
// n-th descriptor of the table is fetched at `16 * n` bytes.
void PushDescriptorFetch(std::vector<uint8_t>& code, uint32_t sdata, uint32_t byte_offset) {
    PushWord(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | ((sdata & 0x7Fu) << 6) |
                       ((kTableBase >> 1) & 0x3Fu));
    PushWord(code, (byte_offset & 0x1FFFFFu) | (kNullSoffset << 25));
}

// `buffer_load_dword|buffer_store_dword vdata, vaddr, s[srsrc..], 0 offen`.
void PushMubuf(std::vector<uint8_t>& code, uint32_t op, uint32_t vdata, uint32_t vaddr,
               uint32_t srsrc) {
    PushWord(code, (0x38u << 26) | (op << 18) | (1u << 12));
    PushWord(code, (srsrc << 16) | (vdata << 8) | vaddr | (kNullSoffset << 24));
}

// `image_sample v[vdata..], v[vaddr..], s[srsrc..], s[ssampler..]`, both
// descriptor fields in four-dword units.
void PushSample(std::vector<uint8_t>& code, uint32_t vdata, uint32_t vaddr, uint32_t srsrc,
                uint32_t ssampler) {
    PushWord(code, (0x3Cu << 26) | (kMimgSample << 18) | (1u << 3) | (0xFu << 8));
    PushWord(code, (ssampler << 21) | (srsrc << 16) | (vdata << 8) | vaddr);
}

RootLayoutEntry TableRoot(uint32_t slot) {
    RootLayoutEntry e{};
    e.root_type = 0u;  // RootKind::kDescriptorTable
    e.table_offset = 0u;
    e.user_sgprs = 2u;
    e.base_register = kTableBase;
    e.first_user_data_dword = kTableBase;
    e.root_slot = static_cast<uint8_t>(slot);
    e.register_space = 0u;
    return e;
}

// The used-resource row of the descriptor at `lower` of the table: the view
// description the console recorded, which this test deliberately sets to the
// kind the title created the view with rather than the kind the ops need.
UsedResourceEntry Used(uint8_t kind, uint32_t lower, uint32_t stride) {
    UsedResourceEntry e{};
    e.resource_type = kind;
    e.root_type = 0u;  // RootKind::kDescriptorTable
    e.table_offset = lower * 4u;
    e.lower_bound = lower;
    e.stride = stride;
    e.descriptor_dwords = 4u;
    e.first_user_data_dword = kTableBase;
    e.root_slot = 0u;
    e.value_type = 9u;  // ComponentType::kF32
    e.components = 4u;
    e.register_space = 0u;
    return e;
}

NativeProgram Program(std::vector<uint8_t> code) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 16u;
    prog.sgprs = 32u;
    prog.layout_declared = true;
    prog.layout.push_back(TableRoot(0u));
    PushWord(code, kEndpgm);
    prog.code = std::move(code);
    return prog;
}

// `t0` read and written as a buffer: the two buffer-family op sites, fetched
// from the table's first descriptor.
NativeProgram BufferProgram() {
    std::vector<uint8_t> code;
    PushDescriptorFetch(code, 8u, 0u);              // s[8:11] = descriptor 0 (t0)
    PushMubuf(code, kMubufLoadDword, 0u, 0u, 2u);   // v0 = buffer dword 0
    PushMubuf(code, kMubufStoreDword, 0u, 4u, 2u);  // buffer dword 4 = v0
    return Program(std::move(code));
}

// `t0` sampled, with its sampler at `t1` out of the table's second descriptor.
NativeProgram SampleProgram() {
    std::vector<uint8_t> code;
    PushDescriptorFetch(code, 8u, 0u);   // descriptor 0 (t0): the texture
    PushDescriptorFetch(code, 16u, 16u);  // descriptor 1 (t1): the sampler
    PushSample(code, 0u, 4u, 2u, 4u);     // v[0:3] = sample(v[4:5], s[8:11], s[16:19])
    return Program(std::move(code));
}

// The mixed shape of the issue: one descriptor register read by a buffer load
// and sampled, with the sampler on a register of its own.
NativeProgram MixedProgram() {
    std::vector<uint8_t> code;
    PushDescriptorFetch(code, 8u, 0u);    // descriptor 0 (t0): both op families
    PushDescriptorFetch(code, 16u, 16u);  // descriptor 1 (t1): the sampler
    PushMubuf(code, kMubufLoadDword, 0u, 0u, 2u);
    PushSample(code, 4u, 8u, 2u, 4u);
    return Program(std::move(code));
}

// The same two uses on two registers: `t0` read as a buffer and `t1` sampled.
NativeProgram BufferAndSampleProgram() {
    std::vector<uint8_t> code;
    PushDescriptorFetch(code, 8u, 0u);    // descriptor 0 (t0): the buffer
    PushDescriptorFetch(code, 16u, 16u);  // descriptor 1 (t1): the texture
    PushDescriptorFetch(code, 24u, 32u);  // descriptor 2 (t2): the sampler
    PushMubuf(code, kMubufLoadDword, 0u, 0u, 2u);
    PushMubuf(code, kMubufStoreDword, 0u, 4u, 2u);
    PushSample(code, 4u, 8u, 4u, 6u);
    return Program(std::move(code));
}

void Report(const char* what, const std::string& error) {
    std::cerr << "[test_i355_declared_by_use] " << what << " refused: " << error << "\n";
}

bool Validates(const std::vector<uint8_t>& dxbc, std::string* error) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        if (error != nullptr) *error = "validator unavailable";
        return false;
    }
    if (!vr.passed) {
        if (error != nullptr) *error = vr.error;
        return false;
    }
    return true;
}

}  // namespace

int main() {
    if (blackwall::dxil::FindDxilDllPath().empty()) {
        std::cerr << "[test_i355_declared_by_use] no dxil.dll: set BLACKWALL_DXIL\n";
        return 1;
    }
    LiftOptions options{};
    options.optimize = false;

    // 1. The view description names a texture (kind 2, Texture2D) and every op
    // site reads and writes the register as a buffer.  The declaration follows
    // the uses: the plan carries the buffer kind the accesses need, and the
    // module validates.
    {
        NativeProgram prog = BufferProgram();
        prog.used.push_back(Used(2u, 0u, 0u));  // Texture2D t0, read as a buffer
        ResourceBindings plan;
        I355_CHECK(blackwall::rdna2::LiftResourceBindings(prog, plan).ok());
        I355_CHECK(plan.bindings.size() == 1u);
        I355_CHECK(plan.bindings[0].dxil_kind == 11u);  // ResourceKind::kRawBuffer

        std::vector<uint8_t> dxbc;
        I355_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok());
        std::string error;
        if (!Validates(dxbc, &error)) {
            Report("a buffer read on a register the view description called a texture", error);
            return 1;
        }
    }

    // 2. A strided view keeps the stride the view description states: the
    // record is declared structured, which is what a raw load over a strided
    // view needs.
    {
        NativeProgram prog = BufferProgram();
        prog.used.push_back(Used(2u, 0u, 16u));  // a strided view, read as a buffer
        ResourceBindings plan;
        I355_CHECK(blackwall::rdna2::LiftResourceBindings(prog, plan).ok());
        I355_CHECK(plan.bindings.size() == 1u);
        I355_CHECK(plan.bindings[0].dxil_kind == 12u);  // ResourceKind::kStructuredBuffer
        I355_CHECK(plan.bindings[0].stride == 16u);
        std::vector<uint8_t> dxbc;
        I355_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok());
        std::string error;
        if (!Validates(dxbc, &error)) {
            Report("a strided view read as a buffer", error);
            return 1;
        }
    }

    // 3. A register an image op reads keeps a texture declaration even when the
    // view description says raw buffer: a sample cannot be expressed on a
    // buffer at all, so the use decides in the same direction (the rule i339
    // put in place, still held here).
    {
        NativeProgram prog = SampleProgram();
        prog.used.push_back(Used(11u, 0u, 0u));  // the SRV the sample reads
        prog.used.push_back(Used(14u, 1u, 0u));  // its sampler
        ResourceBindings plan;
        I355_CHECK(blackwall::rdna2::LiftResourceBindings(prog, plan).ok());
        const ResourceBinding* srv = plan.FindRootRange(0u, ResourceClass::kSrv);
        I355_CHECK(srv != nullptr);
        I355_CHECK(srv->dxil_kind == 2u);  // ResourceKind::kTexture2D
        std::vector<uint8_t> dxbc;
        I355_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok());
        std::string error;
        if (!Validates(dxbc, &error)) {
            Report("a sample on a view the description called a raw buffer", error);
            return 1;
        }
    }

    // 4. The rule is per register: one register read as a buffer and another
    // sampled in the same program declare both and validate.
    {
        NativeProgram prog = BufferAndSampleProgram();
        prog.used.push_back(Used(2u, 0u, 0u));   // t0, read as a buffer
        prog.used.push_back(Used(2u, 1u, 0u));   // t1, sampled
        prog.used.push_back(Used(14u, 2u, 0u));  // t2, the sampler
        ResourceBindings plan;
        const blackwall::Status plan_st = blackwall::rdna2::LiftResourceBindings(prog, plan);
        if (!plan_st.ok()) {
            std::cerr << "[test_i355_declared_by_use] the two-register plan was refused: "
                      << plan_st.message << "\n";
        }
        I355_CHECK(plan_st.ok());
        I355_CHECK(plan.bindings.size() == 3u);
        const ResourceBinding* srv = plan.FindRootRange(0u, ResourceClass::kSrv);
        I355_CHECK(srv != nullptr);
        I355_CHECK(plan.bindings[0].dxil_kind == 11u);  // the buffer read
        I355_CHECK(plan.bindings[0].lower_bound == 0u);
        I355_CHECK(plan.bindings[1].dxil_kind == 2u);   // the sampled texture
        I355_CHECK(plan.bindings[1].lower_bound == 1u);
        std::vector<uint8_t> dxbc;
        I355_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok());
        std::string error;
        if (!Validates(dxbc, &error)) {
            Report("a buffer register and a sampled register in one module", error);
            return 1;
        }
    }

    // 5. One register read both ways is the mixed-use class: no single
    // declaration serves a sample and a raw buffer load, and two records at one
    // register are refused as overlapping.  Both facts were measured with the
    // Windows SDK's dxc on this host: `Texture2D<float4> t0` beside
    // `Buffer<float4> b0` both at register t0 answers "resource b0 at register
    // 0 overlaps with resource t0 at register 0, space 0", and a module
    // declaring only one of them is refused at the other family's op.  The lift
    // therefore refuses the program and names the register, its space and both
    // op families, so the record is refused at the op site with a reason
    // instead of being dropped with the validator's message alone.
    {
        NativeProgram prog = MixedProgram();
        prog.used.push_back(Used(2u, 0u, 0u));   // t0, the texture the sample needs
        prog.used.push_back(Used(11u, 0u, 0u));  // t0, the buffer the load needs
        prog.used.push_back(Used(14u, 1u, 0u));  // t1, the sampler
        std::vector<uint8_t> dxbc;
        const blackwall::Status st = blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options);
        I355_CHECK(!st.ok());
        I355_CHECK(dxbc.empty());
        const std::string& text = st.message;
        // The refusal names both families and the register, so a record that
        // dies on it says which register and which two uses disagreed.
        I355_CHECK(text.find("t0") != std::string::npos);
        I355_CHECK(text.find("space 0") != std::string::npos);
        I355_CHECK(text.find("buffer_load") != std::string::npos);
        I355_CHECK(text.find("image_sample") != std::string::npos);
        std::cout << "[test_i355_declared_by_use] mixed use refused: " << text << "\n";
    }

    // 6. The declaration follows the use even where nothing reads the register:
    // a sampled register beside an unread raw-buffer declaration of the same
    // class both reach the module, and dxil.dll accepts the pair because the
    // two records name different registers.
    {
        NativeProgram prog = SampleProgram();
        prog.used.push_back(Used(2u, 0u, 0u));   // t0, sampled
        prog.used.push_back(Used(14u, 1u, 0u));  // t1, its sampler
        prog.used.push_back(Used(11u, 2u, 0u));  // t2, a raw buffer view nothing reads
        std::vector<uint8_t> dxbc;
        I355_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, options).ok());
        std::string error;
        if (!Validates(dxbc, &error)) {
            Report("a sampled register beside an unread raw-buffer declaration", error);
            return 1;
        }
    }

    std::cout << "[test_i355_declared_by_use] declarations follow the uses; a mixed-use "
                 "register is refused by name\n";
    return 0;
}
