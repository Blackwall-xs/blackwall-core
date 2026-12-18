// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #622 - structural validators run ahead of the driver pipeline compile.
//
// What is checked here, all device-free:
//  * the policy reader: `reject` in any case selects reject; unset, empty,
//    `diagnose` or any other spelling keeps diagnose, and a spelling that is
//    neither word reports itself as unparseable;
//  * a clean lifted module passes both structural validators, leaves the
//    counters alone and is byte-identical under unset, diagnose, an unknown
//    spelling and reject;
//  * a lifted module mutated to break a rule of the bitcode validator is
//    logged with that rule id and the container digest under diagnose, leaves
//    the bytes unchanged, and is refused with StatusCode::ShaderError under
//    reject with no module emitted;
//  * a console DXBC container mutated to break the container validator is
//    logged at the translation entry with its rule id and digest under
//    diagnose and translates, and is refused under reject;
//  * the pipeline-cache stage metadata and input-signature decoders run their
//    validators where the record enters the path: a mutation the decoder would
//    accept is logged and counted under diagnose and refused under reject, and
//    a clean record reports no findings;
//  * the policy is read fresh on every translation and decode.

#include "sx_check.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#endif

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/structural_validators.h"

namespace {

using blackwall::ShaderTranslationResult;
using blackwall::StatusCode;
using blackwall::StructuralPolicy;
using blackwall::StructuralValidationCounters;
using blackwall::TranslateXboxShaderToPc;

uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void PutU32(std::vector<uint8_t>& v, size_t at, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        v[at + static_cast<size_t>(i)] = static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
    }
}

size_t FindPartOffset(const std::vector<uint8_t>& container, const char* fourcc) {
    if (container.size() < 32u) return SIZE_MAX;
    const uint32_t count = ReadU32(container.data() + 28);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t table_at = 32u + static_cast<size_t>(i) * 4u;
        if (table_at + 4u > container.size()) break;
        const uint32_t off = ReadU32(container.data() + table_at);
        if (static_cast<size_t>(off) + 8u > container.size()) continue;
        if (std::memcmp(container.data() + off, fourcc, 4) == 0) return off;
    }
    return SIZE_MAX;
}

void SetStructuralEnv(const char* value) {
#if defined(_WIN32)
    _putenv_s(blackwall::kStructuralPolicyEnv, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(blackwall::kStructuralPolicyEnv);
    } else {
        setenv(blackwall::kStructuralPolicyEnv, value, 1);
    }
#endif
}

class StderrCapture {
public:
    explicit StderrCapture(const char* name) {
#if defined(_WIN32)
        path_ = std::string(BLACKWALL_BINARY_DIR) + "/" + name;
        saved_fd_ = _dup(_fileno(stderr));
        if (fopen_s(&file_, path_.c_str(), "w+") != 0) file_ = nullptr;
        if (file_ != nullptr) _dup2(_fileno(file_), _fileno(stderr));
#else
        (void)name;
#endif
    }
    ~StderrCapture() {
#if defined(_WIN32)
        if (saved_fd_ >= 0) {
            std::fflush(stderr);
            _dup2(saved_fd_, _fileno(stderr));
            _close(saved_fd_);
        }
        if (file_ != nullptr) std::fclose(file_);
#endif
    }
    StderrCapture(const StderrCapture&) = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;
    std::string Text() {
#if defined(_WIN32)
        std::fflush(stderr);
        if (file_ == nullptr) return {};
        std::fflush(file_);
        if (std::fseek(file_, 0, SEEK_SET) != 0) return {};
        std::string out;
        char buffer[256];
        size_t got = 0;
        while ((got = std::fread(buffer, 1, sizeof(buffer), file_)) > 0) {
            out.append(buffer, got);
        }
        return out;
#else
        return {};
#endif
    }

private:
#if defined(_WIN32)
    std::string path_;
    std::FILE* file_ = nullptr;
    int saved_fd_ = -1;
#endif
};

// --- synthetic RDNA2 pixel program -> clean lifted DXIL container ----------

constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);

void PushWord(std::vector<uint8_t>& code, uint32_t word) {
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<uint8_t>((word >> (8 * i)) & 0xFFu));
    }
}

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

std::vector<uint8_t> CleanXs2Container() {
    std::vector<uint8_t> code;
    for (uint8_t i = 0; i < 4u; ++i) PushMov(code, i, 242u - (i == 1u ? 114u : 0u));
    PushExport(code, 0u, 0xFu, 0u, 1u, 2u, 3u, true, true);
    PushWord(code, kEndpgm);
    std::vector<uint8_t> container = {'X', 'S', '2', '\0'};
    container.insert(container.end(), code.begin(), code.end());
    return container;
}

std::vector<uint8_t> LiftCleanModule() {
    ShaderTranslationResult lifted{};
    const blackwall::Status st = TranslateXboxShaderToPc(CleanXs2Container(), lifted);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(lifted.pc_bytecode.size() >= 32u);
    return lifted.pc_bytecode;
}

void Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult judged =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!judged.available) {
        std::fprintf(stderr,
                     "[test_i622] dxil.dll unavailable for %s: %s (validation skipped)\n",
                     what, judged.error.c_str());
        return;
    }
    SX_REQUIRE(judged.passed);
}

// --- pipeline-cache record fixtures ----------------------------------------

void AppendCacheEntry(std::vector<uint8_t>& block, const std::vector<uint32_t>& words) {
    const size_t at = block.size();
    block.resize(at + 32u, 0);
    for (size_t i = 0; i < words.size() && i < 8u; ++i) {
        PutU32(block, at + i * 4u, words[i]);
    }
}

std::vector<uint8_t> CacheMetadataBlock(uint32_t resource_kind,
                                       uint32_t binding_kind = 0x0302u) {
    std::vector<uint8_t> block(16u, 0);
    PutU32(block, 0, 2u);
    AppendCacheEntry(block, {0x41u, binding_kind, 0u, 5u, 0u, 4u, 0u, 0u});
    AppendCacheEntry(block, {0x42u, 0u, resource_kind << 16, 5u, 1u, 0u, 0u, 0u});
    AppendCacheEntry(block, {0x43u, 0u, 0u, 0u});
    PutU32(block, 4, static_cast<uint32_t>(block.size() - 12u));
    return block;
}

std::vector<uint8_t> InputSignatureBlob(const std::vector<const char*>& names) {
    std::vector<uint8_t> blob(80u, 0);
    PutU32(blob, 0x4Cu, static_cast<uint32_t>(names.size()));
    uint32_t format = 1u;
    for (const char* name : names) {
        const uint32_t name_len = static_cast<uint32_t>(std::strlen(name)) + 1u;
        const size_t at = blob.size();
        blob.resize(at + 4u, 0);
        PutU32(blob, at, name_len);
        for (const char* p = name; *p != '\0'; ++p) blob.push_back(static_cast<uint8_t>(*p));
        blob.push_back(0u);
        const size_t tail = blob.size();
        blob.resize(tail + 24u, 0);
        PutU32(blob, tail + 4u, format);
        ++format;
    }
    PutU32(blob, 0x38u, static_cast<uint32_t>(blob.size()) - 76u);
    return blob;
}

std::string DigestText(uint64_t digest) {
    char buf[24] = {};
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(digest));
    return std::string(buf);
}

// --- checks ----------------------------------------------------------------

void ThePolicyReaderParsesTheSwitch() {
    SX_REQUIRE(std::string(blackwall::kStructuralPolicyEnv) == "BLACKWALL_STRUCTURAL_POLICY");
    bool unparseable = true;
    SX_REQUIRE(blackwall::ResolveStructuralPolicy(nullptr, &unparseable) ==
               StructuralPolicy::kDiagnose);
    SX_REQUIRE(!unparseable);
    unparseable = true;
    SX_REQUIRE(blackwall::ResolveStructuralPolicy("", &unparseable) ==
               StructuralPolicy::kDiagnose);
    SX_REQUIRE(!unparseable);
    for (const char* spelling : {"diagnose", "DIAGNOSE", "Diagnose"}) {
        unparseable = true;
        SX_REQUIRE(blackwall::ResolveStructuralPolicy(spelling, &unparseable) ==
                   StructuralPolicy::kDiagnose);
        SX_REQUIRE(!unparseable);
    }
    for (const char* spelling : {"reject", "REJECT", "Reject", "rEjEcT"}) {
        unparseable = true;
        SX_REQUIRE(blackwall::ResolveStructuralPolicy(spelling, &unparseable) ==
                   StructuralPolicy::kReject);
        SX_REQUIRE(!unparseable);
    }
    for (const char* spelling : {"bogus", "1", "0", "off", "on", "rejects"}) {
        unparseable = false;
        SX_REQUIRE(blackwall::ResolveStructuralPolicy(spelling, &unparseable) ==
                   StructuralPolicy::kDiagnose);
        SX_REQUIRE(unparseable);
    }
    SX_REQUIRE(std::string(blackwall::StructuralPolicyName(StructuralPolicy::kDiagnose)) ==
               "diagnose");
    SX_REQUIRE(std::string(blackwall::StructuralPolicyName(StructuralPolicy::kReject)) ==
               "reject");
}

void ACleanModuleIsCleanAndByteIdentical() {
    SetStructuralEnv(nullptr);
    blackwall::ResetStructuralValidationCounters();
    const std::vector<uint8_t> clean = CleanXs2Container();
    ShaderTranslationResult baseline{};
    SX_REQUIRE(TranslateXboxShaderToPc(clean, baseline).ok());
    SX_REQUIRE(!baseline.pc_bytecode.empty());
    SX_REQUIRE(blackwall::gpu::ValidateDxbcContainerStructure(baseline.pc_bytecode).ok());
    Validates(baseline.pc_bytecode, "clean lifted module");
    const StructuralValidationCounters clean_counters =
        blackwall::GetStructuralValidationCounters();
    SX_REQUIRE(clean_counters.diagnosed == 0u);
    SX_REQUIRE(clean_counters.refused == 0u);

    for (const char* spelling : {static_cast<const char*>(nullptr), "diagnose", "off", "reject"}) {
        SetStructuralEnv(spelling);
        ShaderTranslationResult again{};
        SX_REQUIRE(TranslateXboxShaderToPc(clean, again).ok());
        SX_REQUIRE(again.pc_bytecode == baseline.pc_bytecode);
        const StructuralValidationCounters counters =
            blackwall::GetStructuralValidationCounters();
        SX_REQUIRE(counters.diagnosed == 0u);
        SX_REQUIRE(counters.refused == 0u);
    }
    SetStructuralEnv(nullptr);
}

void AMutatedModuleIsReportedAndRefused() {
    const std::vector<uint8_t> clean = LiftCleanModule();
    std::vector<uint8_t> mutant = clean;
    const size_t off = FindPartOffset(mutant, "DXIL");
    SX_REQUIRE(off != SIZE_MAX);
    const size_t payload = off + 8u;
    SX_REQUIRE(ReadU32(mutant.data() + payload + 20u) >= 4u);
    mutant[payload + 24u] = 'X';  // breaks the bitcode magic, container stays valid
    const std::string digest = DigestText(
        blackwall::HashShaderBytes(mutant.data(), mutant.size()));

    SetStructuralEnv("diagnose");
    blackwall::ResetStructuralValidationCounters();
    ShaderTranslationResult diagnosed{};
    blackwall::Status status{};
    std::string log;
    {
        StderrCapture capture("i622-mutant-diagnose.log");
        status = TranslateXboxShaderToPc(mutant, diagnosed);
        log = capture.Text();
    }
    SX_REQUIRE(status.ok());
    SX_REQUIRE(diagnosed.pc_bytecode == mutant);
    SX_REQUIRE(log.find("rule=dxil.bitcode.magic") != std::string::npos);
    SX_REQUIRE(log.find("digest=" + digest) != std::string::npos);
    SX_REQUIRE(log.find("policy=diagnose") != std::string::npos);
    const StructuralValidationCounters after_diagnose =
        blackwall::GetStructuralValidationCounters();
    SX_REQUIRE(after_diagnose.diagnosed == 1u);
    SX_REQUIRE(after_diagnose.refused == 0u);

    SetStructuralEnv("reject");
    blackwall::ResetStructuralValidationCounters();
    ShaderTranslationResult refused{};
    {
        StderrCapture capture("i622-mutant-reject.log");
        status = TranslateXboxShaderToPc(mutant, refused);
        log = capture.Text();
    }
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::ShaderError);
    SX_REQUIRE(status.message.find("dxil.bitcode.magic") != std::string::npos);
    SX_REQUIRE(status.message.find(digest) != std::string::npos);
    SX_REQUIRE(refused.pc_bytecode.empty());
    SX_REQUIRE(log.find("rule=dxil.bitcode.magic") != std::string::npos);
    SX_REQUIRE(log.find("policy=reject") != std::string::npos);
    const StructuralValidationCounters after_reject =
        blackwall::GetStructuralValidationCounters();
    SX_REQUIRE(after_reject.diagnosed == 0u);
    SX_REQUIRE(after_reject.refused == 1u);

    // The switch is read fresh: the same mutant translates again under diagnose.
    SetStructuralEnv("diagnose");
    blackwall::ResetStructuralValidationCounters();
    ShaderTranslationResult again{};
    SX_REQUIRE(TranslateXboxShaderToPc(mutant, again).ok());
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 1u);
    SetStructuralEnv(nullptr);
}

void AMutatedConsoleContainerIsReportedAtEntry() {
    const std::vector<uint8_t> clean = LiftCleanModule();
    const uint32_t count = ReadU32(clean.data() + 28);
    std::vector<std::pair<std::string, std::vector<uint8_t>>> parts;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = ReadU32(clean.data() + 32u + i * 4u);
        SX_REQUIRE(static_cast<size_t>(off) + 8u <= clean.size());
        std::string fourcc(reinterpret_cast<const char*>(clean.data() + off), 4u);
        const uint32_t size = ReadU32(clean.data() + off + 4u);
        SX_REQUIRE(static_cast<size_t>(off) + 8u + size <= clean.size());
        parts.emplace_back(fourcc, std::vector<uint8_t>(clean.begin() + off + 8u,
                                                       clean.begin() + off + 8u + size));
    }
    parts.emplace_back("XBOX", std::vector<uint8_t>{1u, 2u, 3u, 4u});
    std::vector<uint8_t> console = blackwall::dxil::BuildDxbcContainer(parts);

    SetStructuralEnv("diagnose");
    blackwall::ResetStructuralValidationCounters();
    ShaderTranslationResult clean_result{};
    std::string log;
    blackwall::Status status{};
    {
        StderrCapture capture("i622-xbox-clean.log");
        status = TranslateXboxShaderToPc(console, clean_result);
        log = capture.Text();
    }
    SX_REQUIRE(status.ok());
    SX_REQUIRE(clean_result.stripped_xbox_chunks == 1u);
    SX_REQUIRE(log.empty());
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 0u);

    std::vector<uint8_t> mutant = console;
    PutU32(mutant, 24, ReadU32(mutant.data() + 24) - 1u);
    const std::string digest = DigestText(
        blackwall::HashShaderBytes(mutant.data(), mutant.size()));

    blackwall::ResetStructuralValidationCounters();
    ShaderTranslationResult diagnosed{};
    {
        StderrCapture capture("i622-xbox-diagnose.log");
        status = TranslateXboxShaderToPc(mutant, diagnosed);
        log = capture.Text();
    }
    SX_REQUIRE(status.ok());
    SX_REQUIRE(diagnosed.stripped_xbox_chunks == 1u);
    SX_REQUIRE(log.find("rule=dxbc.header.total") != std::string::npos);
    SX_REQUIRE(log.find("digest=" + digest) != std::string::npos);
    SX_REQUIRE(log.find("policy=diagnose") != std::string::npos);
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 1u);

    SetStructuralEnv("reject");
    blackwall::ResetStructuralValidationCounters();
    ShaderTranslationResult refused{};
    {
        StderrCapture capture("i622-xbox-reject.log");
        status = TranslateXboxShaderToPc(mutant, refused);
        log = capture.Text();
    }
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::ShaderError);
    SX_REQUIRE(status.message.find("dxbc.header.total") != std::string::npos);
    SX_REQUIRE(refused.pc_bytecode.empty());
    SX_REQUIRE(log.find("policy=reject") != std::string::npos);
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().refused == 1u);
    SetStructuralEnv(nullptr);
}

void PipelineCacheRecordsAreValidatedAtEntry() {
    // Stage metadata: a valid block decodes clean, a kind word the decoder
    // tolerates but the validator rejects is only diagnosed under diagnose and
    // refused under reject.
    const std::vector<uint8_t> valid_meta = CacheMetadataBlock(13u);
    blackwall::ResetStructuralValidationCounters();
    blackwall::ShaderStageMetadata meta{};
    SX_REQUIRE(blackwall::DecodePipelineCacheStageMetadata(valid_meta.data(), valid_meta.size(),
                                                          meta)
                   .ok());
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 0u);

    const std::vector<uint8_t> mutant_meta = CacheMetadataBlock(999u, 0x0300u);
    const std::string meta_digest = DigestText(
        blackwall::HashShaderBytes(mutant_meta.data(), mutant_meta.size()));
    SetStructuralEnv("diagnose");
    blackwall::ResetStructuralValidationCounters();
    blackwall::ShaderStageMetadata decoded{};
    blackwall::Status status{};
    std::string log;
    {
        StderrCapture capture("i622-meta-diagnose.log");
        status = blackwall::DecodePipelineCacheStageMetadata(mutant_meta.data(),
                                                            mutant_meta.size(), decoded);
        log = capture.Text();
    }
    SX_REQUIRE(status.ok());
    SX_REQUIRE(!decoded.used.empty());
    SX_REQUIRE(log.find("rule=cache.meta.kind_type") != std::string::npos);
    SX_REQUIRE(log.find("digest=" + meta_digest) != std::string::npos);
    SX_REQUIRE(log.find("policy=diagnose") != std::string::npos);
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 1u);

    SetStructuralEnv("reject");
    blackwall::ResetStructuralValidationCounters();
    blackwall::ShaderStageMetadata refused{};
    {
        StderrCapture capture("i622-meta-reject.log");
        status = blackwall::DecodePipelineCacheStageMetadata(mutant_meta.data(),
                                                            mutant_meta.size(), refused);
        log = capture.Text();
    }
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::ShaderError);
    SX_REQUIRE(status.message.find("cache.meta.kind_type") != std::string::npos);
    SX_REQUIRE(refused.used.empty());
    SX_REQUIRE(log.find("policy=reject") != std::string::npos);
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().refused == 1u);

    // Input signature: format word zero is accepted by the decoder but fails
    // the validator, so the two policies separate there too.
    const std::vector<uint8_t> valid_blob = InputSignatureBlob({"POSITION", "COLOR"});
    blackwall::ResetStructuralValidationCounters();
    std::vector<blackwall::rdna2::CacheInputElement> elements;
    SX_REQUIRE(blackwall::DecodePipelineCacheInputSignature(valid_blob.data(), valid_blob.size(),
                                                            elements)
                   .ok());
    SX_REQUIRE(elements.size() == 2u);
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 0u);

    std::vector<uint8_t> mutant_blob = valid_blob;
    const size_t tail = 0x50u + 4u + 9u;
    PutU32(mutant_blob, tail + 4u, 0u);
    const std::string blob_digest = DigestText(
        blackwall::HashShaderBytes(mutant_blob.data(), mutant_blob.size()));

    SetStructuralEnv("diagnose");
    blackwall::ResetStructuralValidationCounters();
    elements.clear();
    {
        StderrCapture capture("i622-input-diagnose.log");
        status = blackwall::DecodePipelineCacheInputSignature(mutant_blob.data(),
                                                             mutant_blob.size(), elements);
        log = capture.Text();
    }
    SX_REQUIRE(status.ok());
    SX_REQUIRE(elements.size() == 2u);
    SX_REQUIRE(log.find("rule=cache.input.format") != std::string::npos);
    SX_REQUIRE(log.find("digest=" + blob_digest) != std::string::npos);
    SX_REQUIRE(log.find("policy=diagnose") != std::string::npos);
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 1u);

    SetStructuralEnv("reject");
    blackwall::ResetStructuralValidationCounters();
    elements.clear();
    {
        StderrCapture capture("i622-input-reject.log");
        status = blackwall::DecodePipelineCacheInputSignature(mutant_blob.data(),
                                                             mutant_blob.size(), elements);
        log = capture.Text();
    }
    SX_REQUIRE(!status.ok());
    SX_REQUIRE(status.code == StatusCode::ShaderError);
    SX_REQUIRE(status.message.find("cache.input.format") != std::string::npos);
    SX_REQUIRE(elements.empty());
    SX_REQUIRE(log.find("policy=reject") != std::string::npos);
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().refused == 1u);

    // The switch is read fresh on the decoder path as well.
    SetStructuralEnv("diagnose");
    blackwall::ResetStructuralValidationCounters();
    elements.clear();
    SX_REQUIRE(blackwall::DecodePipelineCacheInputSignature(mutant_blob.data(), mutant_blob.size(),
                                                            elements)
                   .ok());
    SX_REQUIRE(blackwall::GetStructuralValidationCounters().diagnosed == 1u);
    SetStructuralEnv(nullptr);
}

}  // namespace

int main() {
    ThePolicyReaderParsesTheSwitch();
    ACleanModuleIsCleanAndByteIdentical();
    AMutatedModuleIsReportedAndRefused();
    AMutatedConsoleContainerIsReportedAtEntry();
    PipelineCacheRecordsAreValidatedAtEntry();
    std::cout << "[test_i622_structural_validators_policy] all checks passed\n";
    return 0;
}
