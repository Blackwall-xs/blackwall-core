// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #403 - lifter hardening invariants:
//  * eligible pixel shaders recover the early-depth-stencil entry property;
//  * depth-writing and conditional-discard pixel shaders do not;
//  * consecutive scalar s_buffer_load reads are coalesced into wider loads
//    while preserving 32-bit address wraparound;
//  * a failed translation resets the caller's output and report;
//  * a failed or locked disk cache write leaves the lifted bytecode usable in
//    memory;
//  * every COM interface is released before dxil.dll is unloaded.

#include "sx_check.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

namespace {

using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftCache;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::RootLayoutEntry;
using blackwall::rdna2::UsedResourceEntry;

constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
constexpr uint32_t kNullSoffset = 0x7Fu;

void PushWord(std::vector<uint8_t>& code, uint32_t word) {
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<uint8_t>((word >> (8 * i)) & 0xFFu));
    }
}

void PushEndpgm(std::vector<uint8_t>& code) { PushWord(code, kEndpgm); }

void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint32_t src) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) |
                       (1u << 9) | (src & 0x1FFu));
}

void PushExport(std::vector<uint8_t>& code, uint32_t target, uint32_t en, uint8_t src0,
                uint8_t src1, uint8_t src2, uint8_t src3, bool vm, bool done) {
    PushWord(code, (0x3Eu << 26) | (target << 4) | (vm ? (1u << 12) : 0u) |
                       (done ? (1u << 11) : 0u) | (en & 0xFu));
    PushWord(code, static_cast<uint32_t>(src0) | (static_cast<uint32_t>(src1) << 8) |
                       (static_cast<uint32_t>(src2) << 16) |
                       (static_cast<uint32_t>(src3) << 24));
}

// `s_buffer_load_dword sdst, s[sbase..], offset` with an optional scalar
// offset register. `sbase` is an SGPR register number (even).
void PushSBufLoad(std::vector<uint8_t>& code, uint8_t sdst, uint8_t sbase,
                  uint8_t soffset, int32_t offset) {
    const uint32_t off = static_cast<uint32_t>(offset) & 0x1FFFFFu;
    PushWord(code, (0x3Du << 26) | (0x008u << 18) |
                       (static_cast<uint32_t>(sdst) << 6) |
                       (static_cast<uint32_t>(sbase >> 1) & 0x3Fu));
    PushWord(code, off | (static_cast<uint32_t>(soffset) << 25));
}

// `s_load_dwordx4 s[sdata..sdata+3], s[sbase..], offset` (descriptor fetch).
void PushSmemX4(std::vector<uint8_t>& code, uint8_t sdata, uint8_t sbase, uint32_t offset) {
    PushWord(code, (0x3Du << 26) | (0x002u << 18) |
                       (static_cast<uint32_t>(sdata) << 6) |
                       (static_cast<uint32_t>(sbase >> 1) & 0x3Fu));
    PushWord(code, (offset & 0x1FFFFFu) | (kNullSoffset << 25));
}

void PushMrt0(std::vector<uint8_t>& code) {
    for (uint8_t i = 0; i < 4u; ++i) PushMov(code, i, 242u - (i == 1u ? 114u : 0u));
    PushExport(code, 0u, 0xFu, 0u, 1u, 2u, 3u, true, true);
    PushEndpgm(code);
}

NativeProgram PixelProgram(std::vector<uint8_t> code) {
    NativeProgram program{};
    program.stage = HwStage::Ps;
    program.threads = {1u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = std::move(code);
    return program;
}

NativeProgram EligiblePixel() {
    std::vector<uint8_t> code;
    PushMrt0(code);
    return PixelProgram(std::move(code));
}

NativeProgram DepthPixel() {
    std::vector<uint8_t> code;
    PushMov(code, 0u, 242u);
    PushExport(code, 8u, 0x1u, 0u, 0u, 0u, 0u, true, false);  // MRTZ / SV_Depth
    PushMrt0(code);
    return PixelProgram(std::move(code));
}

NativeProgram DiscardPixel() {
    std::vector<uint8_t> code;
    PushMov(code, 0u, 242u);
    // Null export with the valid-mask bit (vm) and a source: conditional discard.
    PushExport(code, 9u, 0x8u, 0u, 0u, 0u, 0u, true, false);
    PushMrt0(code);
    return PixelProgram(std::move(code));
}

// Four consecutive scalar s_buffer_load reads of one CBV at 0,4,8,12.
NativeProgram CoalesceCbvPixel(int32_t first_offset) {
    std::vector<uint8_t> code;
    for (int i = 0; i < 4; ++i) {
        PushSBufLoad(code, static_cast<uint8_t>(8 + i), 4u, static_cast<uint8_t>(kNullSoffset),
                     first_offset + 4 * i);
    }
    for (uint8_t i = 0; i < 4u; ++i) PushMov(code, i, static_cast<uint32_t>(8u + i));
    PushExport(code, 0u, 0xFu, 0u, 1u, 2u, 3u, true, true);
    PushEndpgm(code);
    return PixelProgram(std::move(code));
}

// Four consecutive scalar reads with one run-time scalar offset register.
NativeProgram CoalesceDynamicPixel() {
    std::vector<uint8_t> code;
    for (int i = 0; i < 4; ++i) {
        PushSBufLoad(code, static_cast<uint8_t>(8 + i), 4u, 2u, 4 * i);
    }
    for (uint8_t i = 0; i < 4u; ++i) PushMov(code, i, static_cast<uint32_t>(8u + i));
    PushExport(code, 0u, 0xFu, 0u, 1u, 2u, 3u, true, true);
    PushEndpgm(code);
    return PixelProgram(std::move(code));
}

RootLayoutEntry TableRoot(uint32_t slot) {
    RootLayoutEntry e{};
    e.root_type = 0u;
    e.table_offset = 0u;
    e.user_sgprs = 2u;
    e.base_register = 6u;
    e.first_user_data_dword = 6u;
    e.root_slot = static_cast<uint8_t>(slot);
    e.register_space = 0u;
    return e;
}

UsedResourceEntry RawSrv(uint32_t lower) {
    UsedResourceEntry e{};
    e.resource_type = 11u;  // kRawBuffer
    e.root_type = 0u;
    e.table_offset = lower * 4u;
    e.lower_bound = lower;
    e.stride = 0u;
    e.descriptor_dwords = 4u;
    e.first_user_data_dword = 6u;
    e.root_slot = 0u;
    e.value_type = 9u;
    e.components = 4u;
    e.register_space = 0u;
    return e;
}

// Metadata-declared raw SRV t0 at descriptor table 0, base s[6:7], descriptor
// fetched into s[8:11], four scalar reads into s16..s19.
NativeProgram CoalesceRawSrvPixel() {
    std::vector<uint8_t> code;
    PushSmemX4(code, 8u, 6u, 0u);
    for (int i = 0; i < 4; ++i) {
        PushSBufLoad(code, static_cast<uint8_t>(16 + i), 8u,
                     static_cast<uint8_t>(kNullSoffset), 4 * i);
    }
    for (uint8_t i = 0; i < 4u; ++i) PushMov(code, i, static_cast<uint32_t>(16u + i));
    PushExport(code, 0u, 0xFu, 0u, 1u, 2u, 3u, true, true);
    PushEndpgm(code);
    NativeProgram program = PixelProgram(std::move(code));
    program.layout_declared = true;
    program.layout.push_back(TableRoot(0u));
    program.used.push_back(RawSrv(0u));
    return program;
}

NativeProgram StrictlyRefusedProgram() {
    std::vector<uint8_t> code;
    // SMEM s_atc_probe: a named cache-probe form with no lowering, so the
    // report names it and the strict policy refuses the program.  It names no
    // register, so nothing it writes needs a value.  The six scalar forms issue
    // #571 lifted and the multi-element image forms issue #630 lifted are no
    // longer gaps.
    PushWord(code, (0x3Du << 26) | (0x026u << 18) | (30u << 6) | 4u);
    PushWord(code, 0u);
    PushEndpgm(code);
    NativeProgram program{};
    program.stage = HwStage::Cs;
    program.threads = {64u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = std::move(code);
    return program;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_i403] validator unavailable for " << what << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_i403] " << what << " rejected: " << vr.error << "\n";
    }
    return vr.passed;
}

bool LiftedAndValidates(const NativeProgram& program, const LiftOptions& options,
                        LiftReport* report, const char* what) {
    std::vector<uint8_t> dxbc;
    const blackwall::Status st =
        blackwall::rdna2::LiftRdna2ToDxil(program, dxbc, options, report);
    if (!st.ok()) {
        std::cerr << "[test_i403] " << what << " did not lift: " << st.message << "\n";
        return false;
    }
    if (dxbc.empty()) {
        std::cerr << "[test_i403] " << what << " lifted an empty module\n";
        return false;
    }
    return Validates(dxbc, what);
}

std::string TempDirectory(const char* tag) {
    const std::filesystem::path base = std::filesystem::temp_directory_path();
    return (base / (std::string("blackwall_") + tag)).string();
}

#ifdef _WIN32
struct LockedFile {
    HANDLE handle = INVALID_HANDLE_VALUE;

    explicit LockedFile(const std::filesystem::path& path) {
        handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~LockedFile() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
    bool ok() const { return handle != INVALID_HANDLE_VALUE; }
};
#endif

}  // namespace

int main() {
    const std::string dxil_path = blackwall::dxil::FindDxilDllPath();
    if (dxil_path.empty()) {
        std::cerr << "[test_i403] no dxil.dll: set BLACKWALL_DXIL\n";
        return 1;
    }

    // 1. Early depth recovery.
    {
        LiftOptions options{};
        options.optimize = false;
        LiftReport report{};
        SX_REQUIRE(LiftedAndValidates(EligiblePixel(), options, &report,
                                      "eligible pixel with early depth"));
        SX_REQUIRE(report.early_depth_stencil);

        LiftReport depth_report{};
        SX_REQUIRE(LiftedAndValidates(DepthPixel(), options, &depth_report,
                                      "pixel writing depth"));
        SX_REQUIRE(!depth_report.early_depth_stencil);

        LiftReport discard_report{};
        SX_REQUIRE(LiftedAndValidates(DiscardPixel(), options, &discard_report,
                                      "pixel with conditional discard"));
        SX_REQUIRE(!discard_report.early_depth_stencil);

        LiftReport compute_report{};
        SX_REQUIRE(LiftedAndValidates(StrictlyRefusedProgram(), options, &compute_report,
                                      "compute with unsupported instruction"));
        SX_REQUIRE(!compute_report.early_depth_stencil);
        SX_REQUIRE(!compute_report.unsupported_opcodes.empty());
    }

    // 2. s_buffer_load coalescing, static and wrap-crossing.
    {
        LiftOptions options{};
        options.optimize = false;
        LiftReport contiguous{};
        SX_REQUIRE(LiftedAndValidates(CoalesceCbvPixel(0), options, &contiguous,
                                      "four contiguous scalar buffer loads"));
        SX_REQUIRE(contiguous.coalesced_buffer_loads == 4u);
        SX_REQUIRE(contiguous.coalesced_buffer_load_ops == 1u);

        LiftReport wrapped{};
        SX_REQUIRE(LiftedAndValidates(CoalesceCbvPixel(-4), options, &wrapped,
                                      "wrapped scalar buffer loads"));
        SX_REQUIRE(wrapped.coalesced_buffer_loads == 4u);
        SX_REQUIRE(wrapped.coalesced_buffer_load_ops == 2u);

        LiftReport dynamic{};
        SX_REQUIRE(LiftedAndValidates(CoalesceDynamicPixel(), options, &dynamic,
                                      "dynamic scalar buffer loads"));
        SX_REQUIRE(dynamic.coalesced_buffer_loads == 4u);
        SX_REQUIRE(dynamic.coalesced_buffer_load_ops == 2u);

        LiftReport raw{};
        SX_REQUIRE(LiftedAndValidates(CoalesceRawSrvPixel(), options, &raw,
                                      "raw SRV scalar buffer loads"));
        SX_REQUIRE(raw.coalesced_buffer_loads == 4u);
        SX_REQUIRE(raw.coalesced_buffer_load_ops == 1u);

        // A single read stays on the original path and is not counted.
        LiftReport single{};
        std::vector<uint8_t> single_code;
        PushSBufLoad(single_code, 8u, 4u, static_cast<uint8_t>(kNullSoffset), 0);
        PushMov(single_code, 0u, 8u);
        PushExport(single_code, 0u, 0x1u, 0u, 0u, 0u, 0u, true, true);
        PushEndpgm(single_code);
        SX_REQUIRE(LiftedAndValidates(PixelProgram(std::move(single_code)), options, &single,
                                      "single scalar buffer load"));
        SX_REQUIRE(single.coalesced_buffer_loads == 0u);
        SX_REQUIRE(single.coalesced_buffer_load_ops == 0u);
    }

    // 3. Failed translation clears the previous module and report.
    {
        LiftOptions options{};
        options.optimize = false;
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(EligiblePixel(), dxbc, options, &report)
                       .ok());
        SX_REQUIRE(!dxbc.empty());
        SX_REQUIRE(report.early_depth_stencil);

        LiftOptions strict{};
        strict.unsupported_opcode = LiftOptions::UnsupportedOpcode::kReject;
        const blackwall::Status st =
            blackwall::rdna2::LiftRdna2ToDxil(StrictlyRefusedProgram(), dxbc, strict, &report);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(dxbc.empty());
        SX_REQUIRE(!report.early_depth_stencil);
        SX_REQUIRE(report.coalesced_buffer_loads == 0u);
        SX_REQUIRE(report.coalesced_buffer_load_ops == 0u);
        SX_REQUIRE(report.unsupported_opcodes.empty());

        // The same caller state lifts and validates the next shader.
        SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(EligiblePixel(), dxbc, options, &report)
                       .ok());
        SX_REQUIRE(!dxbc.empty());
        SX_REQUIRE(report.early_depth_stencil);
        SX_REQUIRE(Validates(dxbc, "shader after a failed lift"));
    }

    // 4. Disk cache failure keeps the in-memory module.
    {
        const std::string dir = TempDirectory("i403_cache");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);

        LiftCache cache(dir);
        const NativeProgram program = EligiblePixel();
        const LiftOptions options{};
        std::vector<uint8_t> first;
        LiftReport first_report{};
        SX_REQUIRE(cache.Lift(program, options, first, 0u, &first_report).ok());
        SX_REQUIRE(!first.empty());
        SX_REQUIRE(first_report.early_depth_stencil);
        SX_REQUIRE(cache.Stats().writes == 1u);

        // A memory hit answers without the translator.
        std::vector<uint8_t> hit;
        SX_REQUIRE(cache.Lift(program, options, hit, 0u, nullptr).ok());
        SX_REQUIRE(hit == first);
        SX_REQUIRE(cache.Stats().hits == 1u);
        SX_REQUIRE(cache.Stats().misses == 1u);

        // One cache that can only keep entries in memory (directory is a file)
        // and one whose entry file is locked still return and retain the module.
        const std::string blocked_dir = TempDirectory("i403_blocked");
        std::filesystem::remove_all(blocked_dir, ec);
        SX_REQUIRE(std::filesystem::create_directories(blocked_dir, ec));
        const std::filesystem::path blocker = std::filesystem::path(blocked_dir) / "as_file";
        {
            std::ofstream out(blocker, std::ios::binary);
            SX_REQUIRE(out.good());
            out << "not a directory";
            SX_REQUIRE(out.good());
        }
        LiftCache memory_only(blocker.string());
        std::vector<uint8_t> from_blocked;
        LiftReport blocked_report{};
        SX_REQUIRE(memory_only.Lift(program, options, from_blocked, 0u, &blocked_report).ok());
        SX_REQUIRE(from_blocked == first);
        SX_REQUIRE(blocked_report.early_depth_stencil);
        SX_REQUIRE(memory_only.MemoryEntries() == 1u);
        SX_REQUIRE(memory_only.Stats().writes == 0u);
        std::vector<uint8_t> blocked_hit;
        SX_REQUIRE(memory_only.Lift(program, options, blocked_hit, 0u, nullptr).ok());
        SX_REQUIRE(blocked_hit == first);
        SX_REQUIRE(memory_only.Stats().hits == 1u);

        const std::string locked_dir = TempDirectory("i403_locked");
        std::filesystem::remove_all(locked_dir, ec);
        SX_REQUIRE(std::filesystem::create_directories(locked_dir, ec));
        LiftCache locked_cache(locked_dir);
        const blackwall::rdna2::LiftKey key =
            blackwall::rdna2::MakeLiftKey(program, options, 0u);
        const std::filesystem::path entry_path = locked_cache.EntryPath(key);
#ifdef _WIN32
        {
            LockedFile lock(entry_path);
            SX_REQUIRE(lock.ok());
            std::vector<uint8_t> from_locked;
            LiftReport locked_report{};
            SX_REQUIRE(locked_cache.Lift(program, options, from_locked, 0u, &locked_report).ok());
            SX_REQUIRE(from_locked == first);
            SX_REQUIRE(locked_report.early_depth_stencil);
            SX_REQUIRE(locked_cache.Stats().writes == 0u);
            std::vector<uint8_t> locked_hit;
            SX_REQUIRE(locked_cache.Lift(program, options, locked_hit, 0u, nullptr).ok());
            SX_REQUIRE(locked_hit == first);
            SX_REQUIRE(locked_cache.Stats().hits == 1u);
        }
#else
        (void)entry_path;
#endif
        std::filesystem::remove_all(dir, ec);
        std::filesystem::remove_all(blocked_dir, ec);
        std::filesystem::remove_all(locked_dir, ec);
    }

    // 5. Validator reuse and teardown: repeated validations reuse the one
    //    cached dxil.dll module and validator with and without a rejection, a
    //    module is rejected cleanly with its error text read out, and the
    //    explicit unload hook drops the module again.
    {
        LiftOptions options{};
        options.optimize = false;
        std::vector<uint8_t> dxbc;
        SX_REQUIRE(blackwall::rdna2::LiftRdna2ToDxil(EligiblePixel(), dxbc, options).ok());
        for (int i = 0; i < 20; ++i) {
            SX_REQUIRE(Validates(dxbc, "validator teardown cycle"));
        }
        std::vector<uint8_t> corrupt = dxbc;
        corrupt.assign(corrupt.begin(), corrupt.begin() + 16);
        const blackwall::dxil::DxilValidationResult rejected =
            blackwall::dxil::ValidateDxbcContainer(corrupt);
        SX_REQUIRE(!rejected.passed);
        SX_REQUIRE(rejected.available);
        SX_REQUIRE(!rejected.error.empty());
#ifdef _WIN32
        // Issue #1016: the loaded dxil.dll is kept across calls instead of
        // being loaded and unloaded per shader, and the unload hook releases it
        // once nothing else in the process holds it.
        SX_REQUIRE(GetModuleHandleA("dxil.dll") != nullptr);
        blackwall::dxil::UnloadDxilValidator();
        SX_REQUIRE(GetModuleHandleA("dxil.dll") == nullptr);
#endif
    }

    std::cout << "[test_i403] all lifter hardening checks passed\n";
    return 0;
}
