// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #211 (stage F65): the Intel Arc (0x8086, Xe-HPG and Xe2) quirks.
//
// Three facts about an Arc board decide how a run differs from an AMD or
// NVIDIA host, and each is checked here against the rule rather than against
// a name:
//
//   - the PCI-ID classifier answers Xe-HPG (Alchemist, `0x5690`-`0x56BF`) and
//     Xe2 (Battlemage, `0xE200`-`0xE21F`), an Intel ID outside both windows
//     with "unknown Intel" and no family, and another vendor with
//     `kNotIntel`; the descriptor ceiling applies to the two measured
//     generations and to no other;
//   - a lifted compute program whose caller asked for the LDS wave fences
//     emits one fence after every plain group-shared store, none when the
//     option is off, none for a program that only reads, and the module with
//     the fence still passes the real `dxil.dll` validator;
//   - the capability decisions are pure functions of a hand-built capability
//     set, so the clamp, the fence preference and the two guarded optional
//     shader features are answerable without a device - including the
//     conservative "not supported" a caller gets when the device was never
//     asked;
//   - the lift-cache key puts `lds_wave_fences` in the option digest, so two
//     keys that differ only in it name two different cache entries.

#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_f65_intel_arc] FAILED: " #cond                  \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        if (!((a) == (b))) {                                                    \
            std::cerr << "[test_f65_intel_arc] FAILED: " #a " == " #b           \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using blackwall::D3D12CoreCapabilities;
using blackwall::gpu::ClassifyIntelAdapter;
using blackwall::gpu::IntelAdapterIdentity;
using blackwall::gpu::IntelDescriptorHeapCeiling;
using blackwall::gpu::IntelGpuGeneration;
using blackwall::gpu::IntelGenerationNeedsArcQuirks;
using blackwall::rdna2::DecodeProgram;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::Instruction;
using blackwall::rdna2::LiftKey;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;

// --- RDNA2 encoding -------------------------------------------------------

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
}

void PushEndpgm(std::vector<uint8_t>& code) { PushWord(code, (0x17Fu << 23) | (1u << 16)); }

// DS `ds_<op> vdst, vaddr, data0[, data1], offset` (the encoding the ISA
// states and `test_rdna2_lds_tail` already exercises).
void PushDs(std::vector<uint8_t>& code, uint32_t opcode, uint8_t vdst, uint8_t addr,
            uint8_t data0, uint8_t data1, uint32_t offset) {
    PushWord(code, (0x36u << 26) | (opcode << 18) | (offset & 0xFFu) |
                       (((offset >> 8) & 0xFFu) << 8));
    PushWord(code, (static_cast<uint32_t>(vdst) << 24) |
                       (static_cast<uint32_t>(data1) << 16) |
                       (static_cast<uint32_t>(data0) << 8) | addr);
}

// The spill arena's store: the observable sink every lifted program ends with.
void PushScratchSink(std::vector<uint8_t>& code, uint8_t vreg, uint32_t offset) {
    PushWord(code, (0x37u << 26) | (1u << 14) | (0x01Cu << 18) | (offset & 0xFFFu));
    PushWord(code, (0u << 24) | (4u << 16) | (static_cast<uint32_t>(vreg) << 8) | 0u);
}

NativeProgram MakeCompute(const std::vector<uint8_t>& body) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 32;
    prog.sgprs = 32;
    prog.lds_bytes = 1024u;
    prog.code = body;
    PushEndpgm(prog.code);
    return prog;
}

// The name the decoder gives the first instruction of `code`, so the checks
// name the form they mean rather than an opcode number.
std::string DecodedName(const std::vector<uint8_t>& body) {
    std::vector<uint8_t> terminated = body;
    PushEndpgm(terminated);
    std::vector<Instruction> insts;
    if (!DecodeProgram(terminated.data(), terminated.size(), insts).ok() || insts.empty()) {
        return "<none>";
    }
    return insts[0].name ? insts[0].name : "<unnamed>";
}

bool RequireValidator() {
    const std::string path = blackwall::dxil::FindDxilDllPath();
    if (path.empty()) {
        std::cerr << "[test_f65_intel_arc] no dxil.dll: set BLACKWALL_DXIL\n";
        return false;
    }
    return true;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_f65_intel_arc] validator unavailable for " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_f65_intel_arc] " << what << " rejected: " << vr.error << "\n";
        return false;
    }
    return true;
}

// Lifts `body` with `lds_wave_fences` set to `fences` and hands back the
// report and the container, or fails the test.
bool LiftWithFences(const std::vector<uint8_t>& body, bool fences, LiftReport& out_report,
                    std::vector<uint8_t>& out_dxbc) {
    LiftOptions options{};
    options.optimize = false;
    options.lds_wave_fences = fences;
    const NativeProgram prog = MakeCompute(body);
    out_report = LiftReport{};
    if (!blackwall::rdna2::LiftRdna2ToDxil(prog, out_dxbc, options, &out_report).ok()) {
        return false;
    }
    return out_report.unsupported_opcodes.empty();
}

// A compute body that stores one dword into the group-shared block and reads
// it back - the shadow-compute shape the Arc checkerboard comes from.
std::vector<uint8_t> WriteThenRead() {
    std::vector<uint8_t> body;
    PushDs(body, 0x00Du, 2u, 0u, 4u, 6u, 8u);   // ds_write_b32
    PushDs(body, 0x036u, 2u, 0u, 4u, 6u, 8u);   // ds_read_b32
    PushScratchSink(body, 2u, 8u);
    return body;
}

}  // namespace

int main() {
    SX_CHECK(RequireValidator());

    // 1. The classifier: the two Arc windows, the Intel IDs outside them, and
    //    the vendors that are not Intel. The windows' ends answer with the
    //    generation they belong to, and an unknown Intel ID is never guessed
    //    into one.
    {
        const auto of = [](uint32_t vendor, uint32_t device) {
            return ClassifyIntelAdapter(vendor, device);
        };
        const auto family = [](const IntelAdapterIdentity& identity) {
            return std::string(identity.family);
        };
        // Xe-HPG: A770, the window's low end, and its high end.
        SX_CHECK(of(0x8086u, 0x56A0u).generation == IntelGpuGeneration::kXeHpg);
        SX_CHECK_EQ(family(of(0x8086u, 0x56A0u)), std::string("Xe-HPG"));
        SX_CHECK(of(0x8086u, 0x5690u).generation == IntelGpuGeneration::kXeHpg);
        SX_CHECK(of(0x8086u, 0x56BFu).generation == IntelGpuGeneration::kXeHpg);
        // Xe2: B580 and the window's ends.
        SX_CHECK(of(0x8086u, 0xE20Bu).generation == IntelGpuGeneration::kXe2);
        SX_CHECK_EQ(family(of(0x8086u, 0xE20Bu)), std::string("Xe2"));
        SX_CHECK(of(0x8086u, 0xE200u).generation == IntelGpuGeneration::kXe2);
        SX_CHECK(of(0x8086u, 0xE21Fu).generation == IntelGpuGeneration::kXe2);
        // An Intel ID no window names (Xe-LP's DG1) is unknown with no family:
        // the quirks were measured against the discrete dies, and an iGPU is
        // not held to them on no measurement.
        SX_CHECK(of(0x8086u, 0x4905u).generation == IntelGpuGeneration::kUnknown);
        SX_CHECK(family(of(0x8086u, 0x4905u)).empty());
        // One past each window is still unknown, not the next generation.
        SX_CHECK(of(0x8086u, 0x56C0u).generation == IntelGpuGeneration::kUnknown);
        SX_CHECK(of(0x8086u, 0xE220u).generation == IntelGpuGeneration::kUnknown);
        // Other vendors are not Intel at all, the console's AMD card included.
        SX_CHECK(of(0x1002u, 0x56A0u).generation == IntelGpuGeneration::kNotIntel);
        SX_CHECK(of(0x10DEu, 0x2684u).generation == IntelGpuGeneration::kNotIntel);
        SX_CHECK(of(0x0000u, 0x0000u).generation == IntelGpuGeneration::kNotIntel);

        SX_CHECK_EQ(std::string(blackwall::gpu::IntelGpuGenerationName(
                        IntelGpuGeneration::kXeHpg)),
                    std::string("Xe-HPG"));
        SX_CHECK_EQ(std::string(blackwall::gpu::IntelGpuGenerationName(
                        IntelGpuGeneration::kXe2)),
                    std::string("Xe2"));
        SX_CHECK_EQ(std::string(blackwall::gpu::IntelGpuGenerationName(
                        IntelGpuGeneration::kUnknown)),
                    std::string("unknown Intel"));
        SX_CHECK_EQ(std::string(blackwall::gpu::IntelGpuGenerationName(
                        IntelGpuGeneration::kNotIntel)),
                    std::string("not Intel"));

        // The quirks hold for the two measured generations and for no other:
        // an unknown Intel ID is not silently held to them either.
        SX_CHECK(IntelGenerationNeedsArcQuirks(IntelGpuGeneration::kXeHpg));
        SX_CHECK(IntelGenerationNeedsArcQuirks(IntelGpuGeneration::kXe2));
        SX_CHECK(!IntelGenerationNeedsArcQuirks(IntelGpuGeneration::kUnknown));
        SX_CHECK(!IntelGenerationNeedsArcQuirks(IntelGpuGeneration::kNotIntel));

        // The ceiling: 1,000,000 slots on the two Arc generations, nowhere
        // else - a clamp of an unmeasured board would be the guess the
        // classifier refuses.
        SX_CHECK(IntelDescriptorHeapCeiling(IntelGpuGeneration::kXeHpg) == 1000000u);
        SX_CHECK(IntelDescriptorHeapCeiling(IntelGpuGeneration::kXe2) == 1000000u);
        SX_CHECK(IntelDescriptorHeapCeiling(IntelGpuGeneration::kUnknown) == 0u);
        SX_CHECK(IntelDescriptorHeapCeiling(IntelGpuGeneration::kNotIntel) == 0u);

        // The decoded forms this test lifts are the ones the fence follows.
        SX_CHECK(DecodedName(WriteThenRead()) == std::string("ds_write_b32"));
    }

    // 2. The capability decisions, on a hand-built capability set: the clamp
    //    and the fence follow the adapter the set names, and the two optional
    //    shader features read only an answer the device actually gave.
    {
        D3D12CoreCapabilities caps{};
        // Never probed: no ceiling, no fence, and the conservative answer for
        // both optional features even though the fields say "supported" -
        // an unasked device is not a supporting one.
        caps.intel_identity = ClassifyIntelAdapter(0x8086u, 0x56A0u);
        caps.barycentrics_supported = true;
        caps.int64_shader_ops_supported = true;
        SX_CHECK(blackwall::D3D12DescriptorHeapCeiling(caps) == 1000000u);
        SX_CHECK(blackwall::D3D12NeedsLdsWaveFences(caps));
        SX_CHECK(!blackwall::D3D12BarycentricsSupported(caps));
        SX_CHECK(!blackwall::D3D12Int64ShaderOpsSupported(caps));
        // Probed and refused: still the conservative answer.
        caps.barycentrics_probed = true;
        caps.barycentrics_supported = false;
        caps.int64_shader_ops_probed = true;
        caps.int64_shader_ops_supported = false;
        SX_CHECK(!blackwall::D3D12BarycentricsSupported(caps));
        SX_CHECK(!blackwall::D3D12Int64ShaderOpsSupported(caps));
        // Probed and granted.
        caps.barycentrics_supported = true;
        caps.int64_shader_ops_supported = true;
        SX_CHECK(blackwall::D3D12BarycentricsSupported(caps));
        SX_CHECK(blackwall::D3D12Int64ShaderOpsSupported(caps));
        // The same identity read as AMD's or NVIDIA's clamps and fences
        // nothing.
        caps.intel_identity = ClassifyIntelAdapter(0x1002u, 0x73BFu);
        SX_CHECK(blackwall::D3D12DescriptorHeapCeiling(caps) == 0u);
        SX_CHECK(!blackwall::D3D12NeedsLdsWaveFences(caps));
        caps.intel_identity = ClassifyIntelAdapter(0x10DEu, 0x2684u);
        SX_CHECK(blackwall::D3D12DescriptorHeapCeiling(caps) == 0u);
        SX_CHECK(!blackwall::D3D12NeedsLdsWaveFences(caps));
    }

    // 3. The LDS wave fences in the lifted DXIL, checked against the report
    //    count, against the module itself and against `dxil.dll`.
    {
        // Off: no fence, the module lifts as stage F41 left it.
        LiftReport off{};
        std::vector<uint8_t> off_dxbc;
        SX_CHECK(LiftWithFences(WriteThenRead(), false, off, off_dxbc));
        SX_CHECK(off.lds_fences_emitted == 0u);
        SX_CHECK(Validates(off_dxbc, "write-then-read, fences off"));

        // On: exactly one fence after the one plain store, and the module is
        // not the one the option off produced.
        LiftReport on{};
        std::vector<uint8_t> on_dxbc;
        SX_CHECK(LiftWithFences(WriteThenRead(), true, on, on_dxbc));
        SX_CHECK(on.lds_fences_emitted == 1u);
        SX_CHECK(on_dxbc.size() != off_dxbc.size());
        SX_CHECK(Validates(on_dxbc, "write-then-read, fences on"));

        // Two plain stores, two fences: the count follows the stores, not the
        // program.
        std::vector<uint8_t> two_writes;
        PushDs(two_writes, 0x00Du, 2u, 0u, 4u, 6u, 8u);
        PushDs(two_writes, 0x00Du, 2u, 0u, 5u, 6u, 12u);
        PushDs(two_writes, 0x036u, 2u, 0u, 4u, 6u, 8u);
        PushScratchSink(two_writes, 2u, 8u);
        LiftReport two{};
        std::vector<uint8_t> two_dxbc;
        SX_CHECK(LiftWithFences(two_writes, true, two, two_dxbc));
        SX_CHECK(two.lds_fences_emitted == 2u);
        SX_CHECK(Validates(two_dxbc, "two stores, fences on"));

        // A read with no plain store fences nothing: the fence follows the
        // store, because it is the writer the visibility question is about.
        std::vector<uint8_t> read_only;
        PushDs(read_only, 0x036u, 2u, 0u, 4u, 6u, 8u);
        PushScratchSink(read_only, 2u, 8u);
        LiftReport reader{};
        std::vector<uint8_t> reader_dxbc;
        SX_CHECK(LiftWithFences(read_only, true, reader, reader_dxbc));
        SX_CHECK(reader.lds_fences_emitted == 0u);
        SX_CHECK(Validates(reader_dxbc, "read-only, fences on"));

        // The two-offset form is one store instruction and one fence.
        std::vector<uint8_t> write2;
        PushDs(write2, 0x00Eu, 2u, 0u, 4u, 6u, 8u);
        PushDs(write2, 0x036u, 2u, 0u, 4u, 6u, 8u);
        PushScratchSink(write2, 2u, 8u);
        LiftReport pair{};
        std::vector<uint8_t> pair_dxbc;
        SX_CHECK(LiftWithFences(write2, true, pair, pair_dxbc));
        SX_CHECK(pair.lds_fences_emitted == 1u);
        SX_CHECK(Validates(pair_dxbc, "ds_write2, fences on"));
    }

    // 4. The lift-cache key: `lds_wave_fences` is in the option digest, so two
    //    keys that differ only in it are different entries and a module cached
    //    with the option off is never served to a caller that asked for the
    //    fences on.
    {
        LiftOptions off{};
        off.optimize = false;
        off.lds_wave_fences = false;
        LiftOptions on = off;
        on.lds_wave_fences = true;
        const LiftKey off_key = MakeLiftKey(MakeCompute(WriteThenRead()), off, 0);
        const LiftKey on_key = MakeLiftKey(MakeCompute(WriteThenRead()), on, 0);
        SX_CHECK(off_key.options_digest != on_key.options_digest);
        SX_CHECK(off_key.combined != on_key.combined);
    }

    std::cout << "[test_f65_intel_arc] all checks passed\n";
    return 0;
}
