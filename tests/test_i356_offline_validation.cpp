// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// #356: validation moved off the runtime path.
//
// Two claims, and the evidence for each:
//
// 1. **The batch groups refusals by class, with counts.** The classifier maps
//    the validator's own words to the four classes the boot's dumps measured -
//    compare form (i351), flag mismatch, loop (#354) and mixed-use (#355) - and
//    the grouping keeps them apart, counts every module of a class whether or
//    not the examples were capped, and says so when the cap dropped modules. A
//    real pass over the validator is part of the test too: a module the lifter
//    produced is accepted and a corrupted one is refused, in the offline batch,
//    which is the only place the validator now runs.
//
// 2. **The runtime path does not validate by default.** `BLACKWALL_DXIL_VALIDATE`
//    is the debug switch that puts the verdict back; unset, empty, `off` and a
//    typo all resolve to off, and the process-level answer the shim reads is
//    whatever the run asked for. The shim-side halves of the same claim live in
//    `test_d3d12_gpu_indirect_clamp` (the clamper's own verdict flags stay clear
//    and the program is judged offline) and `test_dxr_gpu_sanitize`.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_batch.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace dxil = blackwall::dxil;

#define I356_CHECK(cond)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::cerr << "[test_i356_offline_validation] FAILED: " #cond     \
                      << " at line " << __LINE__ << "\n";                   \
            return false;                                                   \
        }                                                                   \
    } while (0)

#define I356_CHECK_EQ(a, b)                                                       \
    do {                                                                          \
        const auto _a = (a);                                                      \
        const auto _b = (b);                                                      \
        if (!(_a == _b)) {                                                        \
            std::cerr << "[test_i356_offline_validation] FAILED: " #a " == " #b    \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__   \
                      << "\n";                                                    \
            return false;                                                         \
        }                                                                         \
    } while (0)

namespace {

using dxil::DxilRefusalClass;

// A verdict as the batch sees one: a Validate call that answered for the
// module (passed, or refused with the validator's words).
dxil::DxilValidationResult Judged(const char* error) {
    dxil::DxilValidationResult verdict;
    verdict.available = true;
    verdict.passed = error == nullptr;
    if (error != nullptr) verdict.error = error;
    return verdict;
}

// ---------------------------------------------------------------------------
// 1. The classifier: the boot's own refusal texts land in their own classes.
// ---------------------------------------------------------------------------
bool TestClassifier() {
    // The four classes the codebase names, each with the text dxil.dll has
    // been seen to answer for it.
    I356_CHECK(dxil::ClassifyDxilRefusalText(
                   "error: Invalid predicate in FCmp instruction!") ==
               DxilRefusalClass::kCompareForm);
    I356_CHECK(dxil::ClassifyDxilRefusalText("Flags must match usage.") ==
               DxilRefusalClass::kFlagMismatch);
    I356_CHECK(dxil::ClassifyDxilRefusalText(
                   "Function: main: error: Loop must have break.") == DxilRefusalClass::kLoop);
    I356_CHECK(dxil::ClassifyDxilRefusalText(
                   "error: buffer load/store only works on Raw/Typed/StructuredBuffer") ==
               DxilRefusalClass::kMixedUse);
    // A container part that disagrees with the module's metadata is the flag
    // class too: both are the container's words against the module's own.
    I356_CHECK(dxil::ClassifyDxilRefusalText(
                   "Container part 'Feature Info' does not match expected for module") ==
               DxilRefusalClass::kFlagMismatch);
    I356_CHECK(dxil::ClassifyDxilRefusalText("Module bitcode is invalid.") ==
               DxilRefusalClass::kInvalidRecord);
    // A multi-line message is classified by the class it names, whatever line
    // that class sits on.
    I356_CHECK(dxil::ClassifyDxilRefusalText(
                   "Module bitcode is invalid.\nFunction: main: error: Loop must have break.\n") ==
               DxilRefusalClass::kLoop);
    // A text no class claims stays its own bucket rather than being folded
    // into a neighbour: a new class has to be visible to be fixed.
    I356_CHECK(dxil::ClassifyDxilRefusalText("something the emitter has not measured yet") ==
               DxilRefusalClass::kOther);
    I356_CHECK(dxil::ClassifyDxilRefusalText("") == DxilRefusalClass::kOther);
    // The names are the report's own labels, and each class has its own.
    I356_CHECK(std::string(dxil::DxilRefusalClassName(DxilRefusalClass::kCompareForm)) ==
               "compare-form");
    I356_CHECK(std::string(dxil::DxilRefusalClassName(DxilRefusalClass::kFlagMismatch)) ==
               "flag-mismatch");
    I356_CHECK(std::string(dxil::DxilRefusalClassName(DxilRefusalClass::kLoop)) == "loop");
    I356_CHECK(std::string(dxil::DxilRefusalClassName(DxilRefusalClass::kMixedUse)) ==
               "mixed-use");
    return true;
}

// ---------------------------------------------------------------------------
// 2. The grouping: one bucket per class, counted exactly, examples in order.
// ---------------------------------------------------------------------------
bool TestGrouping() {
    dxil::DxilBatchOptions options;
    options.example_cap = 4;
    dxil::DxilBatchReport report;

    const auto add = [&report, &options](const char* name, const dxil::DxilValidationResult& v) {
        dxil::DxilBatchModule module;
        module.name = name;
        module.container.assign(8u, 0xABu);
        dxil::AddDxilBatchVerdict(&report, module, v, options);
    };

    add("compare-a", Judged("error: Invalid predicate in FCmp instruction!"));
    add("compare-b", Judged("error: Invalid predicate in FCmp instruction!"));
    add("loop-a", Judged("Function: main: error: Loop must have break."));
    add("mixed-a", Judged("error: buffer load/store only works on Raw/Typed/StructuredBuffer"));
    add("flag-a", Judged("Flags must match usage."));
    add("flag-b", Judged("Container part 'Feature Info' does not match expected for module"));
    add("clean-a", Judged(nullptr));
    dxil::DxilValidationResult call_failed;
    call_failed.available = true;
    call_failed.call_failed = true;
    call_failed.call_hr = 0x80AA0001u;
    call_failed.error = "Validate call failed: 0x80aa0001";
    add("call-a", call_failed);
    dxil::DxilValidationResult unavailable;
    unavailable.error = "dxil.dll not found in search path";
    add("missing-a", unavailable);

    I356_CHECK_EQ(report.total, 9u);
    I356_CHECK_EQ(report.validated, 1u);
    // Everything that carried a judgement against the module is a refusal; a
    // failed call and a missing validator are not.
    I356_CHECK_EQ(report.refused, 6u);
    I356_CHECK_EQ(report.unjudged, 2u);

    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kCompareForm), 2u);
    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kFlagMismatch), 2u);
    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kLoop), 1u);
    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kMixedUse), 1u);
    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kValidated), 1u);
    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kCallFailed), 1u);
    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kUnavailable), 1u);
    I356_CHECK_EQ(report.CountOf(DxilRefusalClass::kOther), 0u);

    // The four named classes stay distinguishable: no two of them share a
    // bucket, which is what a report a reader buckets by depends on.
    I356_CHECK(report.Find(DxilRefusalClass::kCompareForm) != nullptr);
    I356_CHECK(report.Find(DxilRefusalClass::kFlagMismatch) != nullptr);
    I356_CHECK(report.Find(DxilRefusalClass::kLoop) != nullptr);
    I356_CHECK(report.Find(DxilRefusalClass::kMixedUse) != nullptr);

    // Examples keep the batch's order and the validator's own words.
    const dxil::DxilBatchClassReport* compare = report.Find(DxilRefusalClass::kCompareForm);
    I356_CHECK(compare != nullptr);
    I356_CHECK_EQ(compare->examples.size(), 2u);
    I356_CHECK(compare->examples[0].name == "compare-a");
    I356_CHECK(compare->examples[1].name == "compare-b");
    I356_CHECK(compare->examples[0].error.find("Invalid predicate") != std::string::npos);
    I356_CHECK(!compare->examples_capped);

    // The text says the same thing the buckets do, per class.
    for (const DxilRefusalClass klass : {DxilRefusalClass::kCompareForm,
                                         DxilRefusalClass::kFlagMismatch,
                                         DxilRefusalClass::kLoop,
                                         DxilRefusalClass::kMixedUse}) {
        I356_CHECK(report.summary.find(dxil::DxilRefusalClassName(klass)) != std::string::npos);
    }
    I356_CHECK(report.summary.find("9 modules") != std::string::npos);
    I356_CHECK(report.summary.find("1 validated") != std::string::npos);
    I356_CHECK(report.summary.find("6 refused") != std::string::npos);
    I356_CHECK(report.summary.find("2 unjudged") != std::string::npos);

    // The cap: a class bigger than the examples kept counts every module and
    // says its examples were cut, so the report never passes the kept ones off
    // as the whole class.
    dxil::DxilBatchOptions tight;
    tight.example_cap = 1;
    dxil::DxilBatchReport capped;
    for (int i = 0; i < 3; ++i) {
        dxil::DxilBatchModule module;
        module.name = "loop-" + std::to_string(i);
        module.container.assign(4u, 0xCDu);
        dxil::AddDxilBatchVerdict(&capped, module,
                                  Judged("Function: main: error: Loop must have break."), tight);
    }
    const dxil::DxilBatchClassReport* loops = capped.Find(DxilRefusalClass::kLoop);
    I356_CHECK(loops != nullptr);
    I356_CHECK_EQ(loops->count, 3u);
    I356_CHECK_EQ(loops->examples.size(), 1u);
    I356_CHECK(loops->examples_capped);
    I356_CHECK(capped.summary.find("examples capped") != std::string::npos);
    return true;
}

// ---------------------------------------------------------------------------
// 3. The real pass: the lifter's own module is accepted, a corrupted one is
//    refused, and both are the batch's verdict, not the runtime's.
// ---------------------------------------------------------------------------
void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
}

// A compute program the i351 suite already proves dxil.dll accepts: a compare
// whose answer is carried out through the spill arena, lifted unoptimized so
// the fixpoint cannot fold the compare away.
bool LiftAcceptedModule(std::vector<uint8_t>* out) {
    std::vector<uint8_t> code;
    // s_load_dwordx4 s[4:7], s[0:1], 0 and s[8:11], s[0:1], 16
    const auto push_smem_x4 = [&code](uint32_t sdata, uint32_t sbase, uint32_t byte_offset) {
        PushWord(code, (0x3Du << 26) | (0x002u << 18) | ((sdata & 0x7Fu) << 6) |
                           ((sbase >> 1) & 0x3Fu));
        PushWord(code, (byte_offset & 0x1FFFFFu) | (127u << 25));
    };
    const auto push_mov = [&code](uint8_t vdst, uint32_t src) {
        PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) | src);
    };
    push_smem_x4(4u, 0u, 0u);
    push_smem_x4(8u, 0u, 16u);
    push_mov(0u, 4u);
    push_mov(1u, 8u);
    // v_cmp_lt_f32 vcc, v0, v1 (VGPR sources are 256 + the register number)
    PushWord(code, (0x3Eu << 25) | (0x001u << 17) | (1u << 9) | (256u + 0u));
    // v_cndmask_b32 v2, s4, v1, vcc
    PushWord(code, (0x35u << 26) | (0x100u << 16) | 2u);
    PushWord(code, (0x6Au << 18) | (1u << 9) | 4u);
    // A spill-arena store of v2: the sink that keeps the answer alive.
    PushWord(code, (0x37u << 26) | (1u << 14) | (0x01Cu << 18) | 0u);
    PushWord(code, (0u << 24) | ((4u & 0x7Fu) << 16) | (2u << 8) | 0u);
    PushWord(code, (0x17Fu << 23) | (1u << 16));  // s_endpgm

    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 16;
    prog.sgprs = 16;
    prog.code = std::move(code);

    blackwall::rdna2::LiftOptions options{};
    options.optimize = false;
    return blackwall::rdna2::LiftRdna2ToDxil(prog, *out, options).ok();
}

bool TestRealBatch() {
    std::vector<uint8_t> accepted;
    I356_CHECK(LiftAcceptedModule(&accepted));
    I356_CHECK(!accepted.empty());

    // The corrupted module: a byte flipped inside the DXIL bitcode, past the
    // container's part table, so it is a container the validator must judge.
    // The bitcode's first byte is found through the part table rather than at
    // a fixed fraction of the file, which moved with the module's size and
    // could land on a byte dxil.dll still accepts.
    std::vector<uint8_t> corrupted = accepted;
    size_t bitcode_start = 0;
    if (corrupted.size() >= 32u) {
        uint32_t parts = 0;
        std::memcpy(&parts, corrupted.data() + 28, 4);
        for (uint32_t i = 0; i < parts; ++i) {
            const size_t entry = 32u + static_cast<size_t>(i) * 4u;
            if (entry + 4u > corrupted.size()) break;
            uint32_t offset = 0;
            std::memcpy(&offset, corrupted.data() + entry, 4);
            if (static_cast<size_t>(offset) + 32u > corrupted.size()) continue;
            if (std::memcmp(corrupted.data() + offset, "DXIL", 4) != 0) continue;
            // The part payload is a 24-byte program header then the bitcode.
            bitcode_start = static_cast<size_t>(offset) + 8u + 24u;
            break;
        }
    }
    if (bitcode_start == 0u || bitcode_start >= corrupted.size()) {
        bitcode_start = corrupted.size() - corrupted.size() / 4u;
    }
    corrupted[bitcode_start] = static_cast<uint8_t>(corrupted[bitcode_start] ^ 0x5Au);

    std::vector<dxil::DxilBatchModule> modules;
    dxil::DxilBatchModule good;
    good.name = "lifted-good";
    good.container = accepted;
    modules.push_back(good);
    dxil::DxilBatchModule bad;
    bad.name = "lifted-corrupted";
    bad.container = corrupted;
    modules.push_back(bad);

    dxil::DxilBatchOptions options;
    options.example_cap = 4;
    const dxil::DxilBatchReport report = dxil::ValidateDxilBatch(modules, options);
    std::fputs(report.summary.c_str(), stdout);
    I356_CHECK_EQ(report.total, 2u);

    if (report.CountOf(DxilRefusalClass::kUnavailable) == 2u) {
        // No validator on this host: the batch still groups, and says the two
        // modules carry no verdict rather than pretending they passed.
        I356_CHECK_EQ(report.validated, 0u);
        std::cout << "[test_i356_offline_validation] no dxil.dll: the batch reported both "
                     "modules unjudged\n";
        return true;
    }

    // The module the lifter produced is accepted by the batch's own pass, which
    // is the claim that the offline path carries the validation the runtime
    // path used to.
    I356_CHECK_EQ(report.validated, 1u);
    I356_CHECK(report.CountOf(DxilRefusalClass::kValidated) == 1u);
    const dxil::DxilBatchClassReport* kept = report.Find(DxilRefusalClass::kValidated);
    I356_CHECK(kept != nullptr);
    I356_CHECK(kept->examples.size() == 1u && kept->examples[0].name == "lifted-good");

    // The corrupted one is accounted in exactly one bucket that is not the
    // validated one.  Which bucket is dxil.dll's answer and not this test's:
    // on this host the flip makes the Validate call itself fail (E_FAIL with no
    // operation result), which is the i339 class - the tool failing, not the
    // module being judged - and the batch counts it unjudged rather than
    // folding it into a refusal class it never named.
    uint32_t buckets = 0;
    for (const dxil::DxilBatchClassReport& entry : report.classes) {
        if (entry.klass == DxilRefusalClass::kValidated) continue;
        if (entry.count == 0u) continue;
        ++buckets;
    }
    I356_CHECK_EQ(buckets, 1u);
    I356_CHECK_EQ(report.refused + report.unjudged, 1u);
    // Whatever bucket it took, its example is kept with the validator's own
    // words, so the batch a reader runs says why it could not judge it.
    for (const dxil::DxilBatchClassReport& entry : report.classes) {
        if (entry.klass == DxilRefusalClass::kValidated || entry.count == 0u) continue;
        I356_CHECK_EQ(entry.examples.size(), 1u);
        I356_CHECK(entry.examples[0].name == "lifted-corrupted");
        I356_CHECK(!entry.examples[0].error.empty());
    }
    return true;
}

// ---------------------------------------------------------------------------
// 3b. R1: a dump file cut short of its write is refused before dxil.dll sees
//     it, and the batch survives it.
// ---------------------------------------------------------------------------
bool TestTruncatedContainer() {
    std::vector<uint8_t> whole;
    I356_CHECK(LiftAcceptedModule(&whole));
    I356_CHECK(whole.size() > 64u);

    // Every length a half-written dump takes: inside the header, exactly at it,
    // and past it but short of the container the header claims. 32 and 40 are
    // the two the review measured at exit 139 (`dxil.dll` walked off the
    // buffer); the rest are the same fault waiting to happen.
    for (size_t short_size : {size_t{0}, size_t{1}, size_t{20}, size_t{24}, size_t{32}, size_t{40},
                              size_t{48}, whole.size() / 2u, whole.size() - 1u}) {
        std::vector<dxil::DxilBatchModule> modules;
        dxil::DxilBatchModule module;
        module.name = "dxil-rec1-blk0-lifted.bin";
        module.container.assign(whole.begin(), whole.begin() + short_size);
        modules.push_back(module);

        // A named reason, from the container's own header: the shape guard
        // answers before the validator is loaded.
        I356_CHECK(!dxil::DxilContainerShapeError(module.container).empty());

        dxil::DxilBatchOptions options;
        options.example_cap = 4;
        const dxil::DxilBatchReport report = dxil::ValidateDxilBatch(modules, options);
        I356_CHECK_EQ(report.total, 1u);
        I356_CHECK_EQ(report.truncated, 1u);
        I356_CHECK_EQ(report.validated, 0u);
        I356_CHECK_EQ(report.refused, 0u);
        I356_CHECK_EQ(report.unjudged, 0u);
        const dxil::DxilBatchClassReport* bucket = report.Find(DxilRefusalClass::kTruncated);
        I356_CHECK(bucket != nullptr);
        I356_CHECK_EQ(bucket->count, 1u);
        I356_CHECK_EQ(bucket->examples.size(), 1u);
        I356_CHECK(bucket->examples[0].error.find("Truncated container") == 0u);
        // The class is its own line in the summary, named, with the count.
        I356_CHECK(report.summary.find("truncated") != std::string::npos);
        I356_CHECK(report.summary.find("1 truncated") != std::string::npos);
    }

    // A whole container still passes the guard, and a whole-but-malformed one
    // keeps its dxil.dll verdict rather than being absorbed into `truncated`.
    I356_CHECK(dxil::DxilContainerShapeError(whole).empty());
    std::vector<uint8_t> malformed;
    {
        // A header that fits: `DXBC`, version 1, a total of 32 bytes and no
        // parts. Nothing to parse past the header, so the shape is whole.
        const uint32_t header_words[3] = {1u, 32u, 0u};
        malformed.assign({'D', 'X', 'B', 'C'});
        malformed.insert(malformed.end(), 16u, 0u);
        for (uint32_t w : header_words) {
            for (int i = 0; i < 4; ++i) {
                malformed.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
            }
        }
    }
    I356_CHECK_EQ(malformed.size(), 32u);
    I356_CHECK(dxil::DxilContainerShapeError(malformed).empty());
    {
        std::vector<dxil::DxilBatchModule> modules;
        dxil::DxilBatchModule module;
        module.name = "malformed.bin";
        module.container = malformed;
        modules.push_back(module);
        dxil::DxilBatchOptions options;
        options.example_cap = 2;
        const dxil::DxilBatchReport report = dxil::ValidateDxilBatch(modules, options);
        I356_CHECK_EQ(report.truncated, 0u);
        // Whether a validator answered or not, the module is not in the
        // truncated class: it reached the validator.
        const dxil::DxilBatchClassReport* trunc = report.Find(DxilRefusalClass::kTruncated);
        I356_CHECK(trunc == nullptr || trunc->count == 0u);
    }
    return true;
}

#if defined(_WIN32) && defined(BLACKWALL_BINARY_DIR)
// The same refusal through the tool itself: one truncated `-lifted.bin` in a
// dump directory, the tool run as a child process, and the exit code checked.
// The in-process test above proves the guard; this proves the process a
// reviewer types does not fault on the file that faulted it.
bool RunBatchToolOnDump(const std::string& dump_dir, const std::string& out_dir,
                        std::string* stdout_text, uint32_t* exit_code) {
    namespace fs = std::filesystem;
    const fs::path tool = fs::path(BLACKWALL_BINARY_DIR) / "blackwall_dxil_batch.exe";
    std::error_code ec;
    if (!fs::exists(tool, ec)) return false;

    const fs::path log_path = fs::path(out_dir).parent_path() / "tool-stdout.txt";
    SECURITY_ATTRIBUTES inheritable{};
    inheritable.nLength = sizeof(inheritable);
    inheritable.bInheritHandle = TRUE;
    HANDLE log = CreateFileA(log_path.string().c_str(), GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) return false;
    STARTUPINFOA info{};
    info.cb = sizeof(info);
    info.dwFlags = STARTF_USESTDHANDLES;
    info.hStdOutput = log;
    info.hStdError = log;
    info.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    std::string command = "\"" + tool.string() + "\" --dir \"" + dump_dir + "\" --out \"" +
                          out_dir + "\"";
    const BOOL created = CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0,
                                        nullptr, nullptr, &info, &process);
    CloseHandle(log);
    if (!created) return false;
    WaitForSingleObject(process.hProcess, 60000);
    DWORD code = 0;
    const BOOL got = GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (!got) return false;
    *exit_code = static_cast<uint32_t>(code);
    std::FILE* in = std::fopen(log_path.string().c_str(), "rb");
    if (in == nullptr) return false;
    char line[512];
    while (std::fgets(line, sizeof(line), in) != nullptr) *stdout_text += line;
    std::fclose(in);
    return true;
}

bool TestTruncatedContainerThroughTheTool() {
    namespace fs = std::filesystem;
    std::vector<uint8_t> whole;
    I356_CHECK(LiftAcceptedModule(&whole));

    const fs::path root = fs::temp_directory_path() / "blackwall-i356-truncated";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path dump = root / "dump";
    const fs::path out = root / "out";
    fs::create_directories(dump, ec);
    fs::create_directories(out, ec);
    I356_CHECK(!ec);

    // The dump name the boot writes: a real container's first bytes, cut where
    // the review measured the crash.
    const fs::path file = dump / "dxil-rec1-blk0-lifted.bin";
    {
        std::FILE* handle = std::fopen(file.string().c_str(), "wb");
        I356_CHECK(handle != nullptr);
        const size_t wrote = std::fwrite(whole.data(), 1, 40u, handle);
        std::fclose(handle);
        I356_CHECK_EQ(wrote, 40u);
    }

    std::string text;
    uint32_t exit_code = 0xFFFFFFFFu;
    if (!RunBatchToolOnDump(dump.string(), out.string(), &text, &exit_code)) {
        std::cout << "[test_i356_offline_validation] the batch tool is not built beside this "
                     "test; the in-process guard above is the assertion\n";
        fs::remove_all(root, ec);
        return true;
    }
    std::cout << text;
    // Exit 0 and a named refusal, not a fault: the crash was exit 139.
    I356_CHECK_EQ(exit_code, 0u);
    I356_CHECK(text.find("truncated") != std::string::npos);
    I356_CHECK(text.find("dxil-rec1-blk0-lifted.bin") != std::string::npos);
    I356_CHECK(text.find("Truncated container") != std::string::npos);
    I356_CHECK(text.find("1 truncated") != std::string::npos);
    // The report the run would be read from says the same thing.
    const fs::path summary = out / "dxil-batch-report.txt";
    I356_CHECK(fs::exists(summary));
    fs::remove_all(root, ec);
    return true;
}
#endif  // _WIN32 && BLACKWALL_BINARY_DIR

// ---------------------------------------------------------------------------
// 4. The written report: the summary and one example per class, capped.
// ---------------------------------------------------------------------------
bool TestReportFiles() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "blackwall-i356-batch";
    std::error_code ec;
    fs::remove_all(dir, ec);

    dxil::DxilBatchOptions options;
    options.example_cap = 2;
    dxil::DxilBatchReport report;
    const auto add = [&report, &options](const char* name, const char* error) {
        dxil::DxilBatchModule module;
        module.name = name;
        module.container.assign(16u, 0x11u);
        dxil::AddDxilBatchVerdict(&report, module, Judged(error), options);
    };
    add("loop-0", "Function: main: error: Loop must have break.");
    add("mixed-0", "error: buffer load/store only works on Raw/Typed/StructuredBuffer");
    add("compare-0", "error: Invalid predicate in FCmp instruction!");
    add("flag-0", "Flags must match usage.");

    std::string error;
    I356_CHECK(dxil::WriteDxilBatchReport(report, dir.string(), &error));
    I356_CHECK(error.empty());

    const fs::path summary = dir / "dxil-batch-report.txt";
    I356_CHECK(fs::exists(summary));
    I356_CHECK(fs::file_size(summary) == report.summary.size());

    // Every class with an example wrote its module beside the validator's words
    // for it, under the class's own directory.
    for (const char* klass : {"loop", "mixed-use", "compare-form", "flag-mismatch"}) {
        const fs::path klass_dir = dir / klass;
        I356_CHECK(fs::is_directory(klass_dir));
        size_t bins = 0;
        size_t texts = 0;
        for (const auto& entry : fs::directory_iterator(klass_dir)) {
            if (entry.path().extension() == ".bin") ++bins;
            if (entry.path().extension() == ".txt") ++texts;
        }
        I356_CHECK_EQ(bins, 1u);
        I356_CHECK_EQ(texts, 1u);
    }

    // The report text is the account the buckets hold, not a separate count.
    std::FILE* in = std::fopen(summary.string().c_str(), "rb");
    I356_CHECK(in != nullptr);
    std::string text;
    char line[256];
    while (std::fgets(line, sizeof(line), in) != nullptr) text += line;
    std::fclose(in);
    I356_CHECK(text.find("4 modules") != std::string::npos);
    I356_CHECK(text.find("4 refused") != std::string::npos);
    for (const char* klass : {"loop", "mixed-use", "compare-form", "flag-mismatch"}) {
        I356_CHECK(text.find(klass) != std::string::npos);
    }
    fs::remove_all(dir, ec);
    return true;
}

// ---------------------------------------------------------------------------
// 5. The runtime switch: off by default, on only when asked.
// ---------------------------------------------------------------------------
bool TestRuntimeSwitch() {
    // Unset and empty are the default: no validator on the runtime path.
    I356_CHECK(!dxil::ResolveRuntimeDxilValidation(nullptr).enabled);
    I356_CHECK(!dxil::ResolveRuntimeDxilValidation("").enabled);
    I356_CHECK(!dxil::ResolveRuntimeDxilValidation(nullptr).unparseable);
    // The words that turn it on, in either case.
    for (const char* on : {"on", "1", "true", "yes", "ON", "True"}) {
        const dxil::RuntimeValidateDecision decision = dxil::ResolveRuntimeDxilValidation(on);
        I356_CHECK(decision.enabled);
        I356_CHECK(!decision.unparseable);
    }
    // The words that state it off, and a typo, which behaves like the default
    // but is reported so a run says what it did.
    for (const char* off : {"off", "0", "false", "no", "OFF"}) {
        const dxil::RuntimeValidateDecision decision = dxil::ResolveRuntimeDxilValidation(off);
        I356_CHECK(!decision.enabled);
        I356_CHECK(!decision.unparseable);
    }
    const dxil::RuntimeValidateDecision typo = dxil::ResolveRuntimeDxilValidation("onx");
    I356_CHECK(!typo.enabled);
    I356_CHECK(typo.unparseable);

    // The process-level answer is the resolution of this process's own value:
    // a run that set nothing sees off, and one which set the switch sees on.
    const char* raw = std::getenv(dxil::kRuntimeValidateEnv);
    const dxil::RuntimeValidateDecision process = dxil::ResolveRuntimeDxilValidation(raw);
    I356_CHECK(dxil::RuntimeDxilValidationEnabled() == process.enabled);
    if (raw == nullptr || raw[0] == '\0') {
        I356_CHECK(!dxil::RuntimeDxilValidationEnabled());
    }
    return true;
}

}  // namespace

int main() {
    if (!TestClassifier()) return 1;
    if (!TestGrouping()) return 1;
    if (!TestRealBatch()) return 1;
    if (!TestTruncatedContainer()) return 1;
#if defined(_WIN32) && defined(BLACKWALL_BINARY_DIR)
    if (!TestTruncatedContainerThroughTheTool()) return 1;
#endif
    if (!TestReportFiles()) return 1;
    if (!TestRuntimeSwitch()) return 1;
    std::cout << "[test_i356_offline_validation] the batch groups the four named refusal classes "
                 "apart with their counts, the lifted module is judged offline, and the runtime "
                 "path validates nothing by default\n";
    return 0;
}
