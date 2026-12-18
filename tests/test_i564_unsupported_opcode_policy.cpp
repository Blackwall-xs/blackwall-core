// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #564 - unlowered RDNA2 forms surfaced at runtime and the
// BLACKWALL_UNSUPPORTED_OPCODE_POLICY switch.
//
// What is checked here, all device-free:
//  * the policy reader: `reject` in any case selects the reject policy; unset,
//    empty, `diagnose` or any other spelling keeps diagnose, and a spelling
//    that is neither word reports itself as unparseable;
//  * diagnose (the default): a synthetic XS2 container that uses one unlowered
//    form translates, the shim-level ShaderTranslationResult names the form,
//    the module validates with dxil.dll where it is present, and the process
//    diagnosed counter moves by one;
//  * reject: the same container is refused with StatusCode::UnsupportedFormat,
//    the error message and the result name the form, no module is emitted and
//    the refused counter moves by one;
//  * a program that lowered whole names nothing and leaves the counters alone;
//  * a program using two unlowered forms names them sorted and deduplicated;
//  * the policy is read fresh on every translation and is folded into the lift
//    key, so a container cached under diagnose is refused under reject and not
//    answered from the cache.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/shader_ir.h"

namespace {

using blackwall::ShaderTranslationResult;
using blackwall::ShaderUnsupportedOpcodeCounters;
using blackwall::StatusCode;
using blackwall::TranslateXboxShaderToPc;
using blackwall::UnsupportedOpcodePolicy;

constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
// The two SMEM cache-probe forms the synthetic containers use as unlowered
// examples.  Both are named in the opcode table, neither names a register, and
// the lifter has no branch for either, so the report names them.  They replace
// the multi-element image forms, which issue #630 lifts now, as the honest
// example in this test and in test_i403_lifter_hardening,
// test_rdna2_alu_parity and test_rdna2_f41_final.
constexpr uint32_t kSatcProbe = 0x026u;         // s_atc_probe
constexpr uint32_t kSatcProbeBuffer = 0x027u;   // s_atc_probe_buffer

void PushWord(std::vector<uint8_t>& code, uint32_t word) {
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<uint8_t>((word >> (8 * i)) & 0xFFu));
    }
}

void PushEndpgm(std::vector<uint8_t>& code) { PushWord(code, kEndpgm); }

void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint32_t src) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) |
                       (src & 0x1FFu));
}

void PushExport(std::vector<uint8_t>& code, uint32_t target, uint32_t en, uint8_t src0,
                uint8_t src1, uint8_t src2, uint8_t src3, bool vm, bool done) {
    PushWord(code, (0x3Eu << 26) | (target << 4) | (vm ? (1u << 12) : 0u) |
                       (done ? (1u << 11) : 0u) | (en & 0xFu));
    PushWord(code, static_cast<uint32_t>(src0) | (static_cast<uint32_t>(src1) << 8) |
                       (static_cast<uint32_t>(src2) << 16) |
                       (static_cast<uint32_t>(src3) << 24));
}

// SMEM `s_atc_probe`/`s_atc_probe_buffer` instruction, the encoding the ISA
// coverage test uses for the pair: encoding 0x3D in bits 31:26, the opcode in
// bits 25:18, the cache mask literal in bits 12:6 and the resource base in 5:0
// of the first word; no register is read or written, so the second word is 0.
void PushSmemProbe(std::vector<uint8_t>& code, uint32_t opcode) {
    PushWord(code, (0x3Du << 26) | ((opcode & 0xFFu) << 18) | (30u << 6) | 4u);
    PushWord(code, 0u);
}

// A pixel program that lowers whole: four moves, an MRT0 export and s_endpgm.
void PushMrt0(std::vector<uint8_t>& code) {
    for (uint8_t i = 0; i < 4u; ++i) PushMov(code, i, 242u - (i == 1u ? 114u : 0u));
    PushExport(code, 0u, 0xFu, 0u, 1u, 2u, 3u, true, true);
    PushEndpgm(code);
}

// A bare XS2 container: the four magic bytes and the program's instruction
// stream, the shape `InspectShaderContainer` reads as a Scarlett blob whose
// whole remainder is one native program.
std::vector<uint8_t> Xs2Container(const std::vector<uint8_t>& code) {
    std::vector<uint8_t> container = {'X', 'S', '2', '\0'};
    container.insert(container.end(), code.begin(), code.end());
    return container;
}

std::vector<uint8_t> OneUnloweredContainer() {
    std::vector<uint8_t> code;
    PushSmemProbe(code, kSatcProbe);
    PushEndpgm(code);
    return Xs2Container(code);
}

std::vector<uint8_t> TwoUnloweredContainer() {
    std::vector<uint8_t> code;
    // The later-sorting form first and one of them twice, so a result that is
    // not sorted or not deduplicated fails.
    PushSmemProbe(code, kSatcProbeBuffer);
    PushSmemProbe(code, kSatcProbe);
    PushSmemProbe(code, kSatcProbe);
    PushEndpgm(code);
    return Xs2Container(code);
}

std::vector<uint8_t> CleanContainer() {
    std::vector<uint8_t> code;
    PushMrt0(code);
    return Xs2Container(code);
}

void SetPolicyEnv(const char* value) {
#if defined(_WIN32)
    _putenv_s(blackwall::kUnsupportedOpcodePolicyEnv, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(blackwall::kUnsupportedOpcodePolicyEnv);
    } else {
        setenv(blackwall::kUnsupportedOpcodePolicyEnv, value, 1);
    }
#endif
}

// dxil.dll judges the emitted module where it is present; on a host without it
// the validation half is skipped and reported, as the other shader tests do.
void Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult judged =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!judged.available) {
        std::fprintf(stderr,
                     "[test_i564_unsupported_opcode_policy] dxil.dll unavailable for %s: %s "
                     "(validation skipped)\n",
                     what, judged.error.c_str());
        return;
    }
    if (!judged.passed) {
        std::fprintf(stderr,
                     "[test_i564_unsupported_opcode_policy] %s refused by dxil.dll: %s\n",
                     what, judged.error.c_str());
    }
    SX_REQUIRE(judged.passed);
}

void ThePolicyReaderParsesTheSwitch() {
    SX_REQUIRE(std::string(blackwall::kUnsupportedOpcodePolicyEnv) ==
               "BLACKWALL_UNSUPPORTED_OPCODE_POLICY");
    bool unparseable = true;
    SX_REQUIRE(blackwall::ResolveUnsupportedOpcodePolicy(nullptr, &unparseable) ==
               UnsupportedOpcodePolicy::kDiagnose);
    SX_REQUIRE(!unparseable);
    unparseable = true;
    SX_REQUIRE(blackwall::ResolveUnsupportedOpcodePolicy("", &unparseable) ==
               UnsupportedOpcodePolicy::kDiagnose);
    SX_REQUIRE(!unparseable);
    for (const char* spelling : {"diagnose", "DIAGNOSE", "Diagnose"}) {
        unparseable = true;
        SX_REQUIRE(blackwall::ResolveUnsupportedOpcodePolicy(spelling, &unparseable) ==
                   UnsupportedOpcodePolicy::kDiagnose);
        SX_REQUIRE(!unparseable);
    }
    for (const char* spelling : {"reject", "REJECT", "Reject", "rEjEcT"}) {
        unparseable = true;
        SX_REQUIRE(blackwall::ResolveUnsupportedOpcodePolicy(spelling, &unparseable) ==
                   UnsupportedOpcodePolicy::kReject);
        SX_REQUIRE(!unparseable);
    }
    for (const char* spelling : {"bogus", "1", "0", "off", "on", "rejects"}) {
        unparseable = false;
        SX_REQUIRE(blackwall::ResolveUnsupportedOpcodePolicy(spelling, &unparseable) ==
                   UnsupportedOpcodePolicy::kDiagnose);
        SX_REQUIRE(unparseable);
    }
    // A caller that passes no report gets the same answer.
    SX_REQUIRE(blackwall::ResolveUnsupportedOpcodePolicy("reject") ==
               UnsupportedOpcodePolicy::kReject);
    SX_REQUIRE(std::string(blackwall::UnsupportedOpcodePolicyName(
                   UnsupportedOpcodePolicy::kDiagnose)) == "diagnose");
    SX_REQUIRE(std::string(blackwall::UnsupportedOpcodePolicyName(
                   UnsupportedOpcodePolicy::kReject)) == "reject");
}

void DiagnoseNamesTheFormInTheShimResult() {
    SetPolicyEnv(nullptr);
    blackwall::ResetShaderUnsupportedOpcodeCounters();

    ShaderTranslationResult result{};
    const blackwall::Status status = TranslateXboxShaderToPc(OneUnloweredContainer(), result);
    SX_REQUIRE(status.ok());
    SX_REQUIRE(result.pc_bytecode.size() >= 32u);
    SX_REQUIRE(result.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(result.unsupported_opcodes[0] == "s_atc_probe");

    blackwall::ShaderModuleInfo info{};
    SX_REQUIRE(blackwall::InspectShaderContainer(result.pc_bytecode, info).ok());
    SX_REQUIRE(info.kind == blackwall::ShaderContainerKind::Dxil);
    Validates(result.pc_bytecode, "one unlowered form under diagnose");

    const ShaderUnsupportedOpcodeCounters after =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after.diagnosed == 1u);
    SX_REQUIRE(after.refused == 0u);

    // The switch is read fresh: an explicit `diagnose` spelling behaves the
    // same as an unset one on the next translation.
    SetPolicyEnv("diagnose");
    ShaderTranslationResult again{};
    SX_REQUIRE(TranslateXboxShaderToPc(OneUnloweredContainer(), again).ok());
    SX_REQUIRE(again.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(again.unsupported_opcodes[0] == "s_atc_probe");
    const ShaderUnsupportedOpcodeCounters after_two =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after_two.diagnosed == 2u);
    SX_REQUIRE(after_two.refused == 0u);
    SetPolicyEnv(nullptr);
}

void RejectRefusesWithTheNamedForms() {
    SetPolicyEnv("reject");
    blackwall::ResetShaderUnsupportedOpcodeCounters();

    ShaderTranslationResult refused{};
    const blackwall::Status status = TranslateXboxShaderToPc(OneUnloweredContainer(), refused);
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::UnsupportedFormat);
    SX_REQUIRE(status.message.find("s_atc_probe") != std::string::npos);
    SX_REQUIRE(refused.pc_bytecode.empty());
    SX_REQUIRE(refused.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(refused.unsupported_opcodes[0] == "s_atc_probe");
    const ShaderUnsupportedOpcodeCounters after =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after.refused == 1u);
    SX_REQUIRE(after.diagnosed == 0u);

    // A program that lowered whole still translates under reject and names
    // nothing.
    ShaderTranslationResult clean{};
    SX_REQUIRE(TranslateXboxShaderToPc(CleanContainer(), clean).ok());
    SX_REQUIRE(clean.pc_bytecode.size() >= 32u);
    SX_REQUIRE(clean.unsupported_opcodes.empty());
    Validates(clean.pc_bytecode, "clean program under reject");
    const ShaderUnsupportedOpcodeCounters after_clean =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after_clean.refused == 1u);
    SX_REQUIRE(after_clean.diagnosed == 0u);

    // Switching the policy back in-process makes the same container translate
    // again, so the policy is not latched for the life of the process.
    SetPolicyEnv("diagnose");
    ShaderTranslationResult diagnosed{};
    SX_REQUIRE(TranslateXboxShaderToPc(OneUnloweredContainer(), diagnosed).ok());
    SX_REQUIRE(diagnosed.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(diagnosed.unsupported_opcodes[0] == "s_atc_probe");
    const ShaderUnsupportedOpcodeCounters after_back =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after_back.refused == 1u);
    SX_REQUIRE(after_back.diagnosed == 1u);
    SetPolicyEnv(nullptr);
}

void CleanAndMultipleForms() {
    SetPolicyEnv(nullptr);
    blackwall::ResetShaderUnsupportedOpcodeCounters();

    ShaderTranslationResult clean{};
    SX_REQUIRE(TranslateXboxShaderToPc(CleanContainer(), clean).ok());
    SX_REQUIRE(clean.pc_bytecode.size() >= 32u);
    SX_REQUIRE(clean.unsupported_opcodes.empty());
    Validates(clean.pc_bytecode, "clean program under diagnose");
    // The clean translation named nothing, so it was not counted.
    ShaderUnsupportedOpcodeCounters counters = blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(counters.diagnosed == 0u);
    SX_REQUIRE(counters.refused == 0u);
    blackwall::ResetShaderUnsupportedOpcodeCounters();
    counters = blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(counters.diagnosed == 0u);
    SX_REQUIRE(counters.refused == 0u);

    // One translation that used two forms counts once, not once per form.
    ShaderTranslationResult many{};
    SX_REQUIRE(TranslateXboxShaderToPc(TwoUnloweredContainer(), many).ok());
    SX_REQUIRE(many.unsupported_opcodes.size() == 2u);
    SX_REQUIRE(many.unsupported_opcodes[0] == "s_atc_probe");
    SX_REQUIRE(many.unsupported_opcodes[1] == "s_atc_probe_buffer");
    Validates(many.pc_bytecode, "two unlowered forms under diagnose");
    counters = blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(counters.diagnosed == 1u);
    SX_REQUIRE(counters.refused == 0u);
}

void ThePolicyIsPartOfTheLiftKey() {
    const std::filesystem::path dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "i564-lift-cache";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(std::filesystem::is_directory(dir, ec));

    blackwall::rdna2::LiftCache cache(dir.string());
    SetPolicyEnv(nullptr);
    blackwall::ResetShaderUnsupportedOpcodeCounters();

    // The cold diagnose lift writes the module and names the form.
    ShaderTranslationResult first{};
    SX_REQUIRE(TranslateXboxShaderToPc(OneUnloweredContainer(), first, &cache).ok());
    SX_REQUIRE(first.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(first.unsupported_opcodes[0] == "s_atc_probe");
    SX_REQUIRE(cache.Stats().writes == 1u);

    // Under reject the same container is refused, not answered from the entry
    // the diagnose lift cached: the policy is folded into the lift key.
    SetPolicyEnv("reject");
    ShaderTranslationResult refused{};
    const blackwall::Status status =
        TranslateXboxShaderToPc(OneUnloweredContainer(), refused, &cache);
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::UnsupportedFormat);
    SX_REQUIRE(status.message.find("s_atc_probe") != std::string::npos);
    SX_REQUIRE(refused.pc_bytecode.empty());
    SX_REQUIRE(refused.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(refused.unsupported_opcodes[0] == "s_atc_probe");

    // A second diagnose translation of the same program is answered from the
    // in-memory cache: the module is the same one and the lift did not run
    // again. The entry carries module bytes only, so a cache hit reports no
    // forms and is not counted a second time; the cold lift above is the one
    // that named them.
    SetPolicyEnv(nullptr);
    const ShaderUnsupportedOpcodeCounters before_hit =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    ShaderTranslationResult hit{};
    SX_REQUIRE(TranslateXboxShaderToPc(OneUnloweredContainer(), hit, &cache).ok());
    SX_REQUIRE(hit.pc_bytecode == first.pc_bytecode);
    SX_REQUIRE(hit.unsupported_opcodes.empty());
    const ShaderUnsupportedOpcodeCounters after_hit =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after_hit.diagnosed == before_hit.diagnosed);

    SetPolicyEnv(nullptr);
    std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main() {
    ThePolicyReaderParsesTheSwitch();
    DiagnoseNamesTheFormInTheShimResult();
    RejectRefusesWithTheNamedForms();
    CleanAndMultipleForms();
    ThePolicyIsPartOfTheLiftKey();
    std::printf("[test_i564_unsupported_opcode_policy] reader, diagnose, reject and lift-key "
                "checks passed\n");
    return 0;
}
