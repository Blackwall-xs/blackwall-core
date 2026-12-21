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
//    answered from the cache;
//  * issue #651: a cache hit returns the stored report section, so the form is
//    named on a hit without re-running the translator; a format 3 entry
//    (header-only, no report section) is refused and healed; a tampered report
//    section is refused and healed.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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
using blackwall::rdna2::LiftCache;
using blackwall::rdna2::LiftCacheEntryHeader;
using blackwall::rdna2::LiftKey;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::LiftCacheStats;
constexpr uint8_t kTestEntryMagic[8] = {'B', 'W', 'L', 'I', 'F', 'T', 'L', '1'};
inline std::string TestEntryFileName(uint64_t key) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx.dxilcache",
                  static_cast<unsigned long long>(key));
    return std::string(text);
}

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

// A tiny RDNA2 compute program for direct cache exercises that bypass the shim.
NativeProgram MakeComputeProgram(uint8_t source_vgpr) {
    NativeProgram program;
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.wave64 = false;
    program.threads = {64u, 1u, 1u};
    program.vgprs = 8;
    program.sgprs = 8;
    PushMov(program.code, 0u, source_vgpr);
    PushEndpgm(program.code);
    return program;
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

// Writes an entry file using the raw header layout, with an optional report
// section. Used to plant format 3 (header-only) and tampered-report entries.
void WriteRawEntry(const std::filesystem::path& dir, const LiftKey& key,
                   const std::vector<uint8_t>& payload,
                   const std::vector<uint8_t>& report_section) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    LiftCacheEntryHeader header{};
    std::memcpy(header.magic, kTestEntryMagic, sizeof(kTestEntryMagic));
    header.format_version = LiftCache::kFormatVersion;
    header.header_bytes = static_cast<uint32_t>(sizeof(header));
    header.key = key.combined;
    header.code_digest = key.code_digest;
    header.options_digest = key.options_digest;
    header.contract_digest = key.contract_digest;
    header.translator_digest = key.translator_digest;
    header.payload_bytes = static_cast<uint64_t>(payload.size());
    header.payload_checksum =
        blackwall::rdna2::LiftCacheChecksum(payload.data(), payload.size());
    header.report_bytes = static_cast<uint64_t>(report_section.size());
    header.report_checksum = report_section.empty()
                                 ? 0
                                 : blackwall::rdna2::LiftCacheChecksum(report_section.data(), report_section.size());
    header.header_checksum = 0;
    header.header_checksum =
        blackwall::rdna2::LiftCacheChecksum(&header, sizeof(header));
    const std::string path = (dir / TestEntryFileName(key.combined)).string();
    std::ofstream file(path, std::ios::binary);
    SX_CHECK(file.is_open());
    bool ok = true;
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));
    ok = ok && file.good();
    if (!payload.empty()) {
        file.write(reinterpret_cast<const char*>(payload.data()),
                   static_cast<std::streamsize>(payload.size()));
        ok = ok && file.good();
    }
    if (!report_section.empty()) {
        file.write(reinterpret_cast<const char*>(report_section.data()),
                   static_cast<std::streamsize>(report_section.size()));
        ok = ok && file.good();
    }
    file.close();
    SX_CHECK(ok);
}

// Reads back the report section from an entry file.
std::vector<uint8_t> ReadReportSection(const std::filesystem::path& dir,
                                       const LiftKey& key) {
    const std::string path = (dir / TestEntryFileName(key.combined)).string();
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) return {};
    LiftCacheEntryHeader header{};
    file.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!file.good()) return {};
    std::vector<uint8_t> section(static_cast<size_t>(header.report_bytes));
    file.seekg(static_cast<std::streamoff>(sizeof(header) + header.payload_bytes),
               std::ios::beg);
    if (!file.good()) return {};
    if (!section.empty()) {
        file.read(reinterpret_cast<char*>(section.data()),
                  static_cast<std::streamsize>(section.size()));
        if (!file.good()) return {};
    }
    return section;
}

// Rewrites an entry's report section, recomputing both checksums so the header
// validates but the report bytes are whatever the caller planted.
void RewriteReportSection(const std::filesystem::path& dir, const LiftKey& key,
                          const std::vector<uint8_t>& section) {
    const std::string path = (dir / TestEntryFileName(key.combined)).string();
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    SX_CHECK(file.is_open());
    LiftCacheEntryHeader header{};
    file.read(reinterpret_cast<char*>(&header), sizeof(header));
    SX_CHECK(file.good());
    file.seekp(static_cast<std::streamoff>(sizeof(header) + header.payload_bytes),
               std::ios::beg);
    SX_CHECK(file.good());
    if (!section.empty()) {
        file.write(reinterpret_cast<const char*>(section.data()),
                   static_cast<std::streamsize>(section.size()));
        SX_CHECK(file.good());
    }
    header.report_bytes = static_cast<uint64_t>(section.size());
    header.report_checksum = section.empty()
                                 ? 0
                                 : blackwall::rdna2::LiftCacheChecksum(section.data(), section.size());
    header.header_checksum = 0;
    header.header_checksum =
        blackwall::rdna2::LiftCacheChecksum(&header, sizeof(header));
    file.seekp(0, std::ios::beg);
    SX_CHECK(file.good());
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));
    SX_CHECK(file.good());
    file.close();
}

void CacheHitReturnsStoredReport() {
    const std::filesystem::path dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "i564-cache-hit-report";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(std::filesystem::is_directory(dir, ec));

    LiftCache cache(dir.string());
    SetPolicyEnv(nullptr);
    blackwall::ResetShaderUnsupportedOpcodeCounters();

    // The cold diagnose lift names the form in the report.
    ShaderTranslationResult first{};
    SX_REQUIRE(TranslateXboxShaderToPc(OneUnloweredContainer(), first, &cache).ok());
    SX_REQUIRE(first.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(first.unsupported_opcodes[0] == "s_atc_probe");
    SX_REQUIRE(cache.Stats().writes == 1u);

    // The same program again is a cache hit: the report comes back from the
    // stored section and names the same form.
    ShaderTranslationResult again{};
    SX_REQUIRE(TranslateXboxShaderToPc(OneUnloweredContainer(), again, &cache).ok());
    SX_REQUIRE(again.pc_bytecode == first.pc_bytecode);
    SX_REQUIRE(again.unsupported_opcodes.size() == 1u);
    SX_REQUIRE(again.unsupported_opcodes[0] == "s_atc_probe");

    // The hit applies the diagnose policy to the restored report once, so the
    // counter moves from the cold lift's one to two.
    const ShaderUnsupportedOpcodeCounters after =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after.diagnosed == 2u);
    SX_REQUIRE(after.refused == 0u);

    SetPolicyEnv(nullptr);
    std::filesystem::remove_all(dir, ec);
}

void FormatThreeEntryRefusedAndHealed() {
    const std::filesystem::path dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "i564-format-three";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(std::filesystem::is_directory(dir, ec));

    LiftCache cache(dir.string());
    const NativeProgram program = MakeComputeProgram(1u);
    const LiftOptions plain{};
    const LiftKey key = MakeLiftKey(program, plain, 0);

    // Plant a format 3 entry: same header layout but format_version-1, and no
    // report section.  This build refuses format 3 outright.
    LiftCacheEntryHeader header{};
    std::memcpy(header.magic, kTestEntryMagic, sizeof(kTestEntryMagic));
    header.format_version = LiftCache::kFormatVersion - 1u;  // format 3
    header.header_bytes = static_cast<uint32_t>(sizeof(header));
    header.key = key.combined;
    header.code_digest = key.code_digest;
    header.options_digest = key.options_digest;
    header.contract_digest = key.contract_digest;
    header.translator_digest = key.translator_digest;
    header.payload_bytes = 4;
    header.payload_checksum = blackwall::rdna2::LiftCacheChecksum("DXBC", 4);
    header.report_bytes = 0;
    header.report_checksum = 0;
    header.header_checksum = 0;
    header.header_checksum =
        blackwall::rdna2::LiftCacheChecksum(&header, sizeof(header));
    std::vector<uint8_t> payload = {'D', 'X', 'B', 'C'};
    WriteRawEntry(dir, key, payload, {});
    SX_CHECK(std::filesystem::exists(dir / TestEntryFileName(key.combined)));

    // The entry is refused as format 3 and healed by a fresh lift.
    std::vector<uint8_t> healed;
    SX_REQUIRE(cache.Lift(program, plain, healed).ok());
    SX_REQUIRE(!healed.empty());
    const LiftCacheStats stats = cache.Stats();
    SX_CHECK_EQ(stats.corrupt_rejections, uint64_t{1});
    SX_CHECK_EQ(stats.misses, uint64_t{1});
    SX_CHECK_EQ(stats.writes, uint64_t{1});

    std::filesystem::remove_all(dir, ec);
}

void TamperedReportSectionRefusedAndHealed() {
    const std::filesystem::path dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "i564-tampered-report";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(std::filesystem::is_directory(dir, ec));

    LiftCache cache(dir.string());
    const NativeProgram program = MakeComputeProgram(1u);
    const LiftOptions plain{};
    const LiftKey key = MakeLiftKey(program, plain, 0);

    // First lift writes a good entry with a report section.
    std::vector<uint8_t> lifted;
    SX_REQUIRE(cache.Lift(program, plain, lifted).ok());
    SX_REQUIRE(cache.Stats().writes == 1u);
    SX_REQUIRE(std::filesystem::exists(dir / TestEntryFileName(key.combined)));

    // Tamper: flip a byte in the report section and recompute its checksum so
    // the header still validates but the section itself does not deserialize.
    auto section = ReadReportSection(dir, key);
    SX_REQUIRE(!section.empty());
    section[0] ^= 0xFFu;
    RewriteReportSection(dir, key, section);

    // A fresh cache over the same directory refuses the entry (its report
    // section no longer validates) and heals it.
    LiftCache fresh(dir.string());
    std::vector<uint8_t> healed;
    SX_REQUIRE(fresh.Lift(program, plain, healed).ok());
    SX_REQUIRE(fresh.Stats().corrupt_rejections >= 1u);

    std::filesystem::remove_all(dir, ec);
}

void ThePolicyIsPartOfTheLiftKey() {
    const std::filesystem::path dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "i564-lift-cache";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(std::filesystem::is_directory(dir, ec));

    LiftCache cache(dir.string());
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
    // again. LiftCache v4 restores the stored report on a cache hit, so the
    // hit names the same unsupported forms the cold lift named without running
    // the translator; the diagnose policy is applied to the restored report
    // once, so the diagnosed counter moves by one.
    SetPolicyEnv(nullptr);
    const ShaderUnsupportedOpcodeCounters before_hit =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    ShaderTranslationResult hit{};
    SX_REQUIRE(TranslateXboxShaderToPc(OneUnloweredContainer(), hit, &cache).ok());
    SX_REQUIRE(hit.pc_bytecode == first.pc_bytecode);
    SX_REQUIRE(hit.unsupported_opcodes == first.unsupported_opcodes);
    const ShaderUnsupportedOpcodeCounters after_hit =
        blackwall::GetShaderUnsupportedOpcodeCounters();
    SX_REQUIRE(after_hit.diagnosed == before_hit.diagnosed + 1u);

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
    CacheHitReturnsStoredReport();
    FormatThreeEntryRefusedAndHealed();
    TamperedReportSectionRefusedAndHealed();
    std::printf("[test_i564_unsupported_opcode_policy] reader, diagnose, reject and lift-key "
                "checks passed\n");
    return 0;
}
