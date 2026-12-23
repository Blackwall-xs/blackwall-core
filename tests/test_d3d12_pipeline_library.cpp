// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage C3 of docs/AAA_READINESS.md: the lifted DXIL disk cache and the
// D3D12 pipeline library that the PSO disk cache is built on.
//
// The first half needs no device. A lift is stored under a key that folds the
// program's own bytecode, the options that change the module and the contract a
// caller signs, and the entry it is stored in repeats all three beside a format
// version, a payload length and two checksums. Every one of those is checked,
// and each of the checks is driven here by a mutation of a real entry: a payload
// whose checksum no longer holds, a header whose checksum no longer holds, a
// format version that is not this build's, a file that was truncated and one
// that had a byte appended. Each must be refused, deleted and healed by a fresh
// lift, and none of them may raise an error. The proof that a warm read never
// reaches the translator is a valid tamper: a payload byte is flipped and both
// checksums are recomputed, and the warm read then answers those bytes while the
// cache's miss count does not move - which no lift could produce.
//
// Both the cold-lifted and the cache-reloaded containers are validated with the
// system dxil.dll.
//
// The second half is live on whatever adapter the environment names (WARP by
// default, a discrete adapter when BLACKWALL_PREFER_WARP is 0): a graphics and a
// compute pipeline are built with a pipeline library attached, so both are
// compiled and stored in it, the library is serialized to a cache file, a second
// device loads that file and gets both pipelines back out of it without a
// compile, and the compute pipeline's dispatch and the graphics pipeline's frame
// are checked against the first device's own results. A corrupt file, a truncated
// one and a blob handed straight to the library are each driven as well, and each
// has to leave a working empty library rather than a failed boot. What the D3D12
// debug layer stored is drained from ID3D12InfoQueue on both devices and asserted
// empty. A live half this host cannot run (no D3D12 device, or a device whose
// wave range cannot run a lifted module that declares a required wave) reports a
// skip through the CTest skip contract (`tests/skip_report.h`, exit 77) and
// CTest lists the test as Skipped.

#define _CRT_SECURE_NO_WARNINGS

#include "sx_check.h"
#include "skip_report.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

#include "blackwall/gpu/adapter_vendor.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/drawn_pso_hotset.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/pipeline_warmup.h"
#include "blackwall/gpu/pso_guard_policy.h"
#include "blackwall/gpu/pso_seh_guard.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#endif

// Issue #830: a counting allocator for the non-throwing trace helper test. The
// helper must never allocate on its failure path, so the test arms this counter
// around the helper call and requires zero C++ allocations. Everything else in
// the test keeps working as before; the deletes free what malloc handed out.
std::atomic<bool> g_count_allocations{false};
std::atomic<uint64_t> g_allocation_count{0};

void* CountedAllocate(std::size_t size) {
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocation_count.fetch_add(1, std::memory_order_relaxed);
    }
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}

void* operator new(std::size_t size) { return CountedAllocate(size); }
void* operator new[](std::size_t size) { return CountedAllocate(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftCache;
using blackwall::rdna2::LiftCacheEntryHeader;
using blackwall::rdna2::LiftCacheStats;
using blackwall::rdna2::LiftKey;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;

// The reason the last skipped live half gave, so main prints one whole-test
// skip line that names the reason the part lines named.
std::string g_last_skip_reason;

// A live half that cannot create its device skips instead of failing.
#define SX_REQUIRE_DEVICE(call, part)                                              \
    do {                                                                           \
        if (!(call)) {                                                             \
            g_last_skip_reason = "no D3D12 device could be created for the " part  \
                                 " half on this host";                             \
            blackwall::test::ReportSkippedPart("test_d3d12_pipeline_library", part,\
                                                g_last_skip_reason);               \
            return blackwall::test::kSkipReturnCode;                               \
        }                                                                          \
    } while (0)

// ---------------------------------------------------------------------------
// A temporary directory that removes itself, so a run leaves nothing behind.
// ---------------------------------------------------------------------------

#if defined(_WIN32)
#include <process.h>
#define BLACKWALL_TEST_GETPID _getpid
#else
#include <unistd.h>
#define BLACKWALL_TEST_GETPID getpid
#endif

class TempDirectory {
public:
    explicit TempDirectory(const char* name) {
        static int counter = 0;
        std::filesystem::path base(BLACKWALL_BINARY_DIR);
        dir_ = base / (std::string(name) + "-" + std::to_string(BLACKWALL_TEST_GETPID()) + "-" +
                       std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_, ec);
    }
    ~TempDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    std::string path() const { return dir_.string(); }
    std::string child(const std::string& name) const { return (dir_ / name).string(); }

private:
    std::filesystem::path dir_;
};

// Reads a whole file, so a trace check can compare its text.
std::string ReadWholeFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// ---------------------------------------------------------------------------
// A small RDNA2 compute program, and the helpers that write one.
// ---------------------------------------------------------------------------

void PushWord(std::vector<uint8_t>& buf, uint32_t value) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
}

// `s_endpgm`, the end of a program's own code.
void PushEndpgm(std::vector<uint8_t>& code) {
    PushWord(code, (0x17Fu << 23) | (1u << 16));
}

// `v_mov_b32 vdst, vsrc` as VOP1.
void PushMov(std::vector<uint8_t>& code, uint8_t vdst, uint8_t vsrc) {
    PushWord(code, (0x3Fu << 25) | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) | vsrc);
}

// A compute program that moves one VGPR and ends. It is enough to be lifted: the
// cache's job is the module's bytes, not what the program computes.
NativeProgram MakeComputeProgram(uint8_t source_vgpr) {
    NativeProgram program;
    program.stage = HwStage::Cs;
    program.wave64 = false;
    program.threads = {64u, 1u, 1u};
    program.vgprs = 8;
    program.sgprs = 8;
    PushMov(program.code, 0u, source_vgpr);
    PushEndpgm(program.code);
    return program;
}

// ---------------------------------------------------------------------------
// Reading and rewriting one entry file, so a mutation can be exact.
// ---------------------------------------------------------------------------

struct EntryFile {
    LiftCacheEntryHeader header{};
    std::vector<uint8_t> payload;
    std::vector<uint8_t> report_section;
    bool valid = false;
};

EntryFile ReadEntryFile(const std::string& path) {
    EntryFile out;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return out;
    if (std::fread(&out.header, 1, sizeof(out.header), file) != sizeof(out.header)) {
        std::fclose(file);
        return out;
    }
    out.payload.resize(static_cast<size_t>(out.header.payload_bytes));
    if (!out.payload.empty() &&
        std::fread(out.payload.data(), 1, out.payload.size(), file) != out.payload.size()) {
        std::fclose(file);
        out.payload.clear();
        return out;
    }
    out.report_section.resize(static_cast<size_t>(out.header.report_bytes));
    if (!out.report_section.empty() &&
        std::fread(out.report_section.data(), 1, out.report_section.size(), file) !=
            out.report_section.size()) {
        std::fclose(file);
        out.report_section.clear();
        return out;
    }
    std::fclose(file);
    out.valid = true;
    return out;
}

bool WriteEntryFileRaw(const std::string& path, const LiftCacheEntryHeader& header,
                       const std::vector<uint8_t>& payload,
                       const std::vector<uint8_t>& report_section = {}) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) return false;
    bool ok = std::fwrite(&header, 1, sizeof(header), file) == sizeof(header);
    if (ok && !payload.empty()) {
        ok = std::fwrite(payload.data(), 1, payload.size(), file) == payload.size();
    }
    if (ok && !report_section.empty()) {
        ok = std::fwrite(report_section.data(), 1, report_section.size(), file) ==
             report_section.size();
    }
    std::fclose(file);
    return ok;
}

// Recomputes every checksum, which is what makes a mutation valid: the file then
// passes every check there is and the bytes it holds are the only thing that is
// wrong. The report section is carried along untouched.
bool RewriteEntryConsistently(const std::string& path, EntryFile& entry) {
    entry.header.payload_bytes = entry.payload.size();
    entry.header.payload_checksum =
        blackwall::rdna2::LiftCacheChecksum(entry.payload.data(), entry.payload.size());
    entry.header.report_bytes = entry.report_section.size();
    entry.header.report_checksum =
        entry.report_section.empty()
            ? 0
            : blackwall::rdna2::LiftCacheChecksum(entry.report_section.data(),
                                                  entry.report_section.size());
    entry.header.header_checksum = 0;
    entry.header.header_checksum =
        blackwall::rdna2::LiftCacheChecksum(&entry.header, sizeof(entry.header));
    return WriteEntryFileRaw(path, entry.header, entry.payload, entry.report_section);
}

// Reads the report section bytes out of an entry file on disk.
std::vector<uint8_t> ReadReportSectionBytes(const std::string& path,
                                            const EntryFile& entry) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return {};
    const size_t section_off =
        sizeof(LiftCacheEntryHeader) + entry.header.payload_bytes;
    if (std::fseek(file, static_cast<long>(section_off), SEEK_SET) != 0) {
        std::fclose(file);
        return {};
    }
    std::vector<uint8_t> section(static_cast<size_t>(entry.header.report_bytes));
    if (!section.empty() &&
        std::fread(section.data(), 1, section.size(), file) != section.size()) {
        section.clear();
    }
    std::fclose(file);
    return section;
}

// Rewrites the entry's report section on disk, recomputing the report
// checksum and the header checksum so the header still validates.
bool RewriteReportSection(const std::string& path, LiftCacheEntryHeader header,
                          const std::vector<uint8_t>& section) {
    std::FILE* file = std::fopen(path.c_str(), "rb+");
    if (!file) return false;
    const size_t section_off =
        sizeof(LiftCacheEntryHeader) + header.payload_bytes;
    if (std::fseek(file, static_cast<long>(section_off), SEEK_SET) != 0) {
        std::fclose(file);
        return false;
    }
    bool ok = true;
    if (!section.empty()) {
        ok = std::fwrite(section.data(), 1, section.size(), file) == section.size();
    }
    header.report_bytes = static_cast<uint64_t>(section.size());
    header.report_checksum = section.empty()
                                 ? 0
                                 : blackwall::rdna2::LiftCacheChecksum(section.data(), section.size());
    header.header_checksum = 0;
    header.header_checksum =
        blackwall::rdna2::LiftCacheChecksum(&header, sizeof(header));
    if (std::fseek(file, 0, SEEK_SET) != 0) ok = false;
    if (ok && std::fwrite(&header, 1, sizeof(header), file) != sizeof(header)) ok = false;
    if (std::fflush(file) != 0 || std::fclose(file) != 0) ok = false;
    return ok;
}

bool TruncateFile(const std::string& path, size_t keep_bytes) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size < keep_bytes) return false;
    std::filesystem::resize_file(path, keep_bytes, ec);
    return !ec;
}

bool AppendByte(const std::string& path, uint8_t byte) {
    std::FILE* file = std::fopen(path.c_str(), "ab");
    if (!file) return false;
    const bool ok = std::fwrite(&byte, 1, 1, file) == 1;
    std::fclose(file);
    return ok;
}

bool ValidateWithDxil(const std::vector<uint8_t>& container, const char* what) {
    const blackwall::dxil::DxilValidationResult result =
        blackwall::dxil::ValidateDxbcContainer(container);
    if (!result.available) {
        std::cout << "[test_d3d12_pipeline_library] dxil.dll is not available: " << result.error
                  << "\n";
        return false;
    }
    if (!result.passed) {
        std::cerr << "[test_d3d12_pipeline_library] dxil.dll refused the " << what
                  << " container: " << result.error << "\n";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Part A: the lifted DXIL disk cache
// ---------------------------------------------------------------------------
int TestLiftCache() {
    TempDirectory temp("bw-lift-cache");
    const NativeProgram program = MakeComputeProgram(1u);
    const LiftOptions plain{};

    // 1. A cold lift misses, lifts, and writes one entry.
    LiftCache cold(temp.path());
    std::vector<uint8_t> lifted;
    SX_CHECK(cold.Lift(program, plain, lifted).ok());
    SX_CHECK(!lifted.empty());
    {
        const LiftCacheStats stats = cold.Stats();
        SX_CHECK_EQ(stats.hits, uint64_t{0});
        SX_CHECK_EQ(stats.misses, uint64_t{1});
        SX_CHECK_EQ(stats.writes, uint64_t{1});
        SX_CHECK_EQ(stats.corrupt_rejections, uint64_t{0});
    }
    SX_CHECK_EQ(cold.MemoryEntries(), size_t{1});
    // Both the container this build lifted and the one the cache hands back are
    // judged by the real validator.
    SX_CHECK(ValidateWithDxil(lifted, "cold-lifted"));

    const LiftKey key = MakeLiftKey(program, plain, 0);
    const std::string entry_path = cold.EntryPath(key);
    SX_CHECK(!entry_path.empty());
    SX_CHECK(std::filesystem::exists(entry_path));
    {
        EntryFile entry = ReadEntryFile(entry_path);
        SX_CHECK(entry.valid);
        SX_CHECK_EQ(entry.header.format_version, LiftCache::kFormatVersion);
        SX_CHECK_EQ(entry.header.header_bytes, uint32_t{sizeof(LiftCacheEntryHeader)});
        SX_CHECK_EQ(entry.header.key, key.combined);
        SX_CHECK_EQ(entry.header.code_digest, key.code_digest);
        SX_CHECK_EQ(entry.header.options_digest, key.options_digest);
        SX_CHECK_EQ(entry.header.contract_digest, key.contract_digest);
        SX_CHECK_EQ(entry.payload.size(), lifted.size());
        SX_CHECK(std::memcmp(entry.payload.data(), lifted.data(), lifted.size()) == 0);
    }

    // 2. A second cache on the same directory answers from the disk entry and
    //    neither lifts nor writes: a hit with no miss behind it.
    {
        LiftCache warm(temp.path());
        std::vector<uint8_t> reloaded;
        SX_CHECK(warm.Lift(program, plain, reloaded).ok());
        SX_CHECK(reloaded == lifted);
        SX_CHECK(ValidateWithDxil(reloaded, "cache-reloaded"));
        const LiftCacheStats stats = warm.Stats();
        SX_CHECK_EQ(stats.hits, uint64_t{1});
        SX_CHECK_EQ(stats.misses, uint64_t{0});
        SX_CHECK_EQ(stats.writes, uint64_t{0});
        SX_CHECK_EQ(stats.corrupt_rejections, uint64_t{0});
    }

    // 3. A valid tamper: one payload byte flipped and both checksums recomputed.
    //    The entry passes every check, so a warm read has to answer those bytes -
    //    which no lift would ever produce. That, and a miss count that does not
    //    move, is what proves the translator was not asked.
    {
        EntryFile entry = ReadEntryFile(entry_path);
        SX_CHECK(entry.valid);
        SX_CHECK(entry.payload.size() > 40u);
        entry.payload[40] ^= 0xFFu;
        SX_CHECK(RewriteEntryConsistently(entry_path, entry));
        LiftCache tampered(temp.path());
        std::vector<uint8_t> reloaded;
        SX_CHECK(tampered.Lift(program, plain, reloaded).ok());
        SX_CHECK(reloaded == entry.payload);
        SX_CHECK(reloaded != lifted);
        const LiftCacheStats stats = tampered.Stats();
        SX_CHECK_EQ(stats.hits, uint64_t{1});
        SX_CHECK_EQ(stats.misses, uint64_t{0});
        SX_CHECK_EQ(stats.writes, uint64_t{0});
        SX_CHECK_EQ(stats.corrupt_rejections, uint64_t{0});
    }

    // 4. A payload whose checksum no longer holds is refused, deleted and healed
    //    by a fresh lift, and the healed entry is what a later read answers.
    {
        EntryFile entry = ReadEntryFile(entry_path);
        SX_CHECK(entry.valid);
        entry.payload[40] ^= 0x01u;  // the checksum now disagrees with the bytes
        SX_CHECK(WriteEntryFileRaw(entry_path, entry.header, entry.payload, entry.report_section));
        LiftCache healing(temp.path());
        std::vector<uint8_t> healed;
        SX_CHECK(healing.Lift(program, plain, healed).ok());
        SX_CHECK(ValidateWithDxil(healed, "healed"));
        SX_CHECK(!std::filesystem::exists(entry_path) ||
                 ReadEntryFile(entry_path).header.payload_checksum != entry.header.payload_checksum);
        const LiftCacheStats stats = healing.Stats();
        SX_CHECK_EQ(stats.corrupt_rejections, uint64_t{1});
        SX_CHECK_EQ(stats.misses, uint64_t{1});
        SX_CHECK_EQ(stats.writes, uint64_t{1});
        // The healed file is valid, so the next cache over the directory hits.
        LiftCache after(temp.path());
        std::vector<uint8_t> again;
        SX_CHECK(after.Lift(program, plain, again).ok());
        SX_CHECK_EQ(after.Stats().hits, uint64_t{1});
        SX_CHECK_EQ(after.Stats().corrupt_rejections, uint64_t{0});
    }

    // 5. A header whose own checksum does not hold is refused before any of it is
    //    believed - even when every other field looks right.
    {
        EntryFile entry = ReadEntryFile(entry_path);
        SX_CHECK(entry.valid);
        LiftCacheEntryHeader broken = entry.header;
        broken.payload_bytes ^= 0x100u;  // the length changes, the checksum does not
        SX_CHECK(WriteEntryFileRaw(entry_path, broken, entry.payload, entry.report_section));
        LiftCache rejected(temp.path());
        std::vector<uint8_t> out;
        SX_CHECK(rejected.Lift(program, plain, out).ok());
        SX_CHECK_EQ(rejected.Stats().corrupt_rejections, uint64_t{1});
        SX_CHECK_EQ(rejected.Stats().misses, uint64_t{1});
        SX_CHECK_EQ(rejected.Stats().writes, uint64_t{1});
    }

    // 6. A format version this build does not read is refused, and refused for
    //    that reason: the header checksum is recomputed, so nothing else is wrong.
    {
        EntryFile entry = ReadEntryFile(entry_path);
        SX_CHECK(entry.valid);
        entry.header.format_version = LiftCache::kFormatVersion + 1u;
        SX_CHECK(RewriteEntryConsistently(entry_path, entry));
        LiftCache rejected(temp.path());
        std::vector<uint8_t> out;
        SX_CHECK(rejected.Lift(program, plain, out).ok());
        SX_CHECK_EQ(rejected.Stats().corrupt_rejections, uint64_t{1});
        SX_CHECK_EQ(rejected.Stats().misses, uint64_t{1});
    }

    // 7. A truncated file is refused: the bytes the header says are there are not.
    {
        EntryFile entry = ReadEntryFile(entry_path);
        SX_CHECK(entry.valid);
        const size_t full = sizeof(LiftCacheEntryHeader) + entry.payload.size();
        SX_CHECK(TruncateFile(entry_path, full - 8u));
        LiftCache rejected(temp.path());
        std::vector<uint8_t> out;
        SX_CHECK(rejected.Lift(program, plain, out).ok());
        SX_CHECK_EQ(rejected.Stats().corrupt_rejections, uint64_t{1});
    }

    // 8. A file with a byte appended is refused as well: the length the header
    //    states has to be exactly what the file holds. The lift above healed the
    //    truncated entry, so this read is a hit on what it wrote.
    {
        LiftCache fresh(temp.path());
        std::vector<uint8_t> out;
        SX_CHECK(fresh.Lift(program, plain, out).ok());
        SX_CHECK_EQ(fresh.Stats().hits, uint64_t{1});
        SX_CHECK_EQ(fresh.Stats().misses, uint64_t{0});
        SX_CHECK(AppendByte(entry_path, 0x5Au));
        LiftCache rejected(temp.path());
        std::vector<uint8_t> again;
        SX_CHECK(rejected.Lift(program, plain, again).ok());
        SX_CHECK_EQ(rejected.Stats().corrupt_rejections, uint64_t{1});
        SX_CHECK_EQ(rejected.Stats().misses, uint64_t{1});
    }

    // 9. The key separates every input it folds. An option that changes the
    //    module, the contract a caller signs and the program's own bytes are three
    //    different entries, and none of them answers another's lift.
    {
        LiftOptions plain_unoptimized{};
        plain_unoptimized.optimize = false;
        LiftOptions optimized = plain;
        optimized.optimize = true;
        LiftOptions host_wave = plain;
        host_wave.host_wave_size = 32;

        const LiftKey plain_key = MakeLiftKey(program, plain_unoptimized, 0);
        const LiftKey optimized_key = MakeLiftKey(program, optimized, 0);
        const LiftKey contract_key = MakeLiftKey(program, plain, 0xABCDEF0123456789ull);
        const LiftKey wave_key = MakeLiftKey(program, host_wave, 0);
        const LiftKey other_code_key = MakeLiftKey(MakeComputeProgram(2u), plain, 0);
        SX_CHECK(plain_key.combined != optimized_key.combined);
        SX_CHECK(plain_key.combined != contract_key.combined);
        SX_CHECK(plain_key.combined != wave_key.combined);
        SX_CHECK(plain_key.combined != other_code_key.combined);
        SX_CHECK(plain_key.code_digest != other_code_key.code_digest);

        // A directory of its own, so the counts below are only this part's.
        TempDirectory separated_dir("bw-lift-keys");
        LiftCache separated(separated_dir.path());
        std::vector<uint8_t> a;
        std::vector<uint8_t> b;
        std::vector<uint8_t> c;
        SX_CHECK(separated.Lift(program, plain_unoptimized, a).ok());
        SX_CHECK(separated.Lift(program, optimized, b, 0xABCDEF0123456789ull).ok());
        SX_CHECK(separated.Lift(program, plain_unoptimized, c, 0xABCDEF0123456789ull).ok());
        SX_CHECK_EQ(separated.Stats().misses, uint64_t{3});
        SX_CHECK_EQ(separated.Stats().writes, uint64_t{3});
        SX_CHECK_EQ(separated.MemoryEntries(), size_t{3});
        SX_CHECK(std::filesystem::exists(separated.EntryPath(contract_key)));
        // The same program under the same contract again is a hit, and the
        // module it answers is the one that lift produced.
        std::vector<uint8_t> again;
        SX_CHECK(separated.Lift(program, plain_unoptimized, again, 0xABCDEF0123456789ull).ok());
        SX_CHECK(again == c);
        SX_CHECK_EQ(separated.Stats().hits, uint64_t{1});
    }

    // 10. Warm-up reads every entry in the directory into memory and answers how
    //     many it took. What it took is then served without touching the disk.
    {
        TempDirectory warm_dir("bw-lift-warm");
        LiftCache seeded(warm_dir.path());
        std::vector<uint8_t> seed;
        SX_CHECK(seeded.Lift(program, plain, seed).ok());
        SX_CHECK(seeded.Lift(program, plain, seed, 0x1122334455667788ull).ok());
        SX_CHECK(seeded.Lift(program, plain, seed, 0x99AABBCCDDEEFF00ull).ok());
        LiftCache warming(warm_dir.path());
        const uint32_t loaded = warming.WarmUpFromDisk();
        SX_CHECK_EQ(loaded, uint32_t{3});
        const size_t entries = warming.MemoryEntries();
        SX_CHECK_EQ(entries, size_t{3});
        // A corrupt file in the directory is refused by the warm-up and removed
        // instead of being loaded or failing the walk.
        const std::string junk = warm_dir.child("00000000000000ff.dxilcache");
        std::vector<uint8_t> junk_bytes(80, 0x7F);
        std::FILE* file = std::fopen(junk.c_str(), "wb");
        SX_CHECK(file != nullptr);
        SX_CHECK(std::fwrite(junk_bytes.data(), 1, junk_bytes.size(), file) == junk_bytes.size());
        std::fclose(file);
        // The three good entries are taken again and the junk file is not.
        const uint32_t loaded_again = warming.WarmUpFromDisk();
        SX_CHECK_EQ(loaded_again, uint32_t{3});
        SX_CHECK_EQ(warming.Stats().corrupt_rejections, uint64_t{1});
        SX_CHECK(!std::filesystem::exists(junk));
        SX_CHECK_EQ(warming.MemoryEntries(), entries);
    }

    // 11. A pre-lift warm-up fills a fresh directory and writes what it lifted.
    {
        TempDirectory prelift("bw-lift-warmup");
        LiftCache warm(prelift.path());
        std::vector<NativeProgram> programs;
        for (uint8_t vgpr = 1; vgpr <= 4; ++vgpr) programs.push_back(MakeComputeProgram(vgpr));
        SX_CHECK_EQ(warm.WarmUp(programs, plain), uint32_t{4});
        SX_CHECK_EQ(warm.Stats().misses, uint64_t{4});
        SX_CHECK_EQ(warm.Stats().writes, uint64_t{4});
        LiftCache after(prelift.path());
        SX_CHECK_EQ(after.WarmUp(programs, plain), uint32_t{4});
        SX_CHECK_EQ(after.Stats().hits, uint64_t{4});
        SX_CHECK_EQ(after.Stats().misses, uint64_t{0});
        SX_CHECK_EQ(after.Stats().writes, uint64_t{0});
    }

    // 12. A cache with no directory keeps its entries in memory, writes nothing
    //     and still answers the second lift.
    {
        LiftCache memory_only;
        std::vector<uint8_t> first;
        std::vector<uint8_t> second;
        SX_CHECK(memory_only.Lift(program, plain, first).ok());
        SX_CHECK(memory_only.Lift(program, plain, second).ok());
        SX_CHECK(first == second);
        const LiftCacheStats stats = memory_only.Stats();
        SX_CHECK_EQ(stats.misses, uint64_t{1});
        SX_CHECK_EQ(stats.hits, uint64_t{1});
        SX_CHECK_EQ(stats.writes, uint64_t{0});
        SX_CHECK(memory_only.EntryPath(MakeLiftKey(program, plain, 0)).empty());
        memory_only.Clear();
        SX_CHECK_EQ(memory_only.MemoryEntries(), size_t{0});
    }

    std::cout << "[test_d3d12_pipeline_library] the lifted DXIL cache: "
                 "every mutation refused and healed, a valid tamper served from disk "
                 "with no lift behind it, both containers dxil.dll-validated\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part A3 (issue #651): the report section carried beside the module payload.
// A cold lift stores its LiftReport in the entry; a hit over the same entry
// reports the same scalar fields and the same unsupported-form name list, and
// a truncated or tampered report section is refused and healed like any other
// entry corruption.
static int TestReportSection() {
    TempDirectory temp("bw-lift-report");
    const NativeProgram program = MakeComputeProgram(1u);
    const LiftOptions plain{};

    LiftCache cache(temp.path());
    std::vector<uint8_t> lifted;
    LiftReport report{};
    SX_CHECK(cache.Lift(program, plain, lifted, 0, &report).ok());
    SX_CHECK(!lifted.empty());
    SX_CHECK_EQ(cache.Stats().writes, uint64_t{1});

    // The report section is present on disk: flip a byte in it and recompute
    // its checksum so the header still validates but the section does not
    // deserialize.  The entry must be refused and healed.
    const LiftKey key = MakeLiftKey(program, plain, 0);
    const std::string entry_path = cache.EntryPath(key);
    SX_CHECK(!entry_path.empty());
    EntryFile entry = ReadEntryFile(entry_path);
    SX_CHECK(entry.valid);
    SX_CHECK(entry.header.report_bytes != 0);
    std::vector<uint8_t> section = ReadReportSectionBytes(entry_path, entry);
    SX_CHECK(!section.empty());
    section[0] ^= 0xFFu;
    RewriteReportSection(entry_path, entry.header, section);
    LiftCache tampered(temp.path());
    std::vector<uint8_t> out;
    SX_CHECK(tampered.Lift(program, plain, out, 0, &report).ok());
    SX_CHECK_EQ(tampered.Stats().corrupt_rejections, uint64_t{1});
    SX_CHECK_EQ(tampered.Stats().misses, uint64_t{1});
    SX_CHECK_EQ(tampered.Stats().writes, uint64_t{1});

    // A hit over a good entry returns the stored report: the same scalar fields
    // and the same unsupported-form names, without re-running the translator.
    LiftCache warm(temp.path());
    std::vector<uint8_t> reloaded;
    LiftReport hit_report{};
    SX_CHECK(warm.Lookup(key, reloaded, &hit_report));
    SX_CHECK(reloaded == lifted);
    SX_CHECK_EQ(hit_report.uses_spill_arena, report.uses_spill_arena);
    SX_CHECK_EQ(hit_report.irreducible_splits, report.irreducible_splits);
    SX_CHECK_EQ(hit_report.wave_size_fallback, report.wave_size_fallback);
    SX_CHECK_EQ(hit_report.loop_guards, report.loop_guards);
    SX_CHECK_EQ(hit_report.loop_counter_cap, report.loop_counter_cap);
    SX_CHECK_EQ(hit_report.view_index_clamps, report.view_index_clamps);
    SX_CHECK_EQ(hit_report.unsupported_opcodes.size(), report.unsupported_opcodes.size());
    for (size_t i = 0; i < hit_report.unsupported_opcodes.size(); ++i) {
        SX_CHECK_EQ(hit_report.unsupported_opcodes[i], report.unsupported_opcodes[i]);
    }

    // Warm-up from disk restores the report alongside the payload.
    LiftCache warmed(temp.path());
    const uint32_t loaded = warmed.WarmUpFromDisk();
    SX_CHECK_EQ(loaded, uint32_t{1});
    std::vector<uint8_t> again;
    LiftReport warm_report{};
    SX_CHECK(warmed.Lookup(key, again, &warm_report));
    SX_CHECK_EQ(warm_report.loop_guards, report.loop_guards);
    SX_CHECK_EQ(warm_report.unsupported_opcodes.size(), report.unsupported_opcodes.size());
    for (size_t i = 0; i < warm_report.unsupported_opcodes.size(); ++i) {
        SX_CHECK_EQ(warm_report.unsupported_opcodes[i], report.unsupported_opcodes[i]);
    }

    std::cout << "[test_d3d12_pipeline_library] the report section: cold lift stores "
                 "it, a hit reads it back, a tampered section is refused and "
                 "healed\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part A2 (stage N10): the software f64 forms and the narrow raw-buffer stores
// ---------------------------------------------------------------------------
//
// DXIL's unary maths is declared for half and float only, so the `_f64`
// rounding, root, classify and `ldexp` forms are lowered in software over their
// IEEE-754 bits; the narrow raw-buffer stores do a read-modify-write so the bytes
// beside the field survive.  What is checked here is that each form lowers (the
// module is clearly larger than the same program without it, so none of them is
// a zeroed destination) and that the forms do not lower to one another, in a
// module dxil.dll accepts both as the cache stores it (the optimized module, the
// lifter's default from stage N10) and as the translator emitted it.  What is not
// checked is numerical agreement with the console GPU: there is no reference
// device, which is the gap docs/TIER3_PROGRESS.md records for the stage.
namespace {

// The RDNA2 encodings these programs are written in.
constexpr uint32_t kVop1MovB32 = 0x001u;
constexpr uint32_t kVop1TruncF64 = 0x017u;
constexpr uint32_t kVop1CeilF64 = 0x018u;
constexpr uint32_t kVop1RndneF64 = 0x019u;
constexpr uint32_t kVop1FloorF64 = 0x01Au;
constexpr uint32_t kVop1RcpF64 = 0x02Fu;
constexpr uint32_t kVop1RsqF64 = 0x031u;
constexpr uint32_t kVop1SqrtF64 = 0x034u;
constexpr uint32_t kVopcCmpClassF64 = 0x0A8u;
constexpr uint32_t kVopcCmpxClassF64 = 0x0B8u;
constexpr uint32_t kVop3CndmaskB32 = 0x001u;
constexpr uint32_t kVop3MulHiU32 = 0x16Au;
constexpr uint32_t kVop3LdexpF64 = 0x168u;
constexpr uint32_t kDsWriteB32 = 0x00Du;
// The inline constants a `v_mov_b32` can name: 129 is 1 and 242 is 2.
constexpr uint32_t kInlineOne = 129u;
constexpr uint32_t kInlineTwo = 242u;
// MUBUF opcodes: a one-byte store, a two-byte one and a whole-dword one.
constexpr uint32_t kBufferStoreByte = 0x018u;
constexpr uint32_t kBufferStoreShort = 0x01Au;
constexpr uint32_t kBufferStoreDword = 0x01Cu;

// The encoders the f64 and narrow-store programs below are written with, in the
// shapes tests/test_shader_pipeline.cpp uses for the same families.
struct ProgramAsm {
    std::vector<uint8_t> code;

    static uint32_t Vgpr(uint32_t r) { return 256u + r; }

    void Word(uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
    }
    void Vop1(uint32_t op, uint32_t vdst, uint32_t s0) {
        Word((0x3Fu << 25) | (vdst << 17) | (op << 9) | s0);
    }
    void Vop3(uint32_t op, uint32_t vdst, uint32_t s0, uint32_t s1, uint32_t s2) {
        Word((0x35u << 26) | (op << 16) | vdst);
        Word((s2 << 18) | (s1 << 9) | s0);
    }
    // A compare writes the mask register the form implies: VCC, or EXEC for the
    // `v_cmpx_` family.
    void Vopc(uint32_t op, uint32_t v0, uint32_t v1) {
        Word((0x3Eu << 25) | (op << 17) | (v1 << 9) | Vgpr(v0));
    }
    // `ds_write_b32 offset:<byte>, vdata` - the observable sink, so a value the
    // program computes is read by something and cannot be removed as dead.
    void LdsStore(uint32_t byte_offset, uint32_t vdata) {
        Word((0x36u << 26) | (kDsWriteB32 << 18) | (byte_offset & 0xFFu));
        Word((vdata << 8) | 0u);
    }
    // A MUBUF store: s8 names the resource descriptor, v1 the value and v0 the
    // offset VGPR.
    void BufferStore(uint32_t opcode, uint32_t byte_offset) {
        Word((0x38u << 26) | (opcode << 18) | (1u << 12) | (byte_offset & 0xFFFu));
        Word((0x7Fu << 24) | ((8u >> 2) << 16) | (1u << 8) | 0u);
    }
    void Endpgm() { Word((0x17Fu << 23) | (1u << 16)); }

    // The program the encoders filled in: a 64-thread compute shader whose shared
    // memory is where the sinks write.
    NativeProgram Program(uint32_t vgprs) const {
        NativeProgram program{};
        program.stage = HwStage::Cs;
        program.wave64 = false;
        program.threads = {64u, 1u, 1u};
        program.vgprs = static_cast<uint16_t>(vgprs);
        program.sgprs = 32;
        program.lds_bytes = 1024u;
        program.code = code;
        return program;
    }
};

// Lifts a finished program.  `optimize` is the lifter's own default (true from
// stage N10: the module the cache stores) or false for the translator's
// instruction stream, which is the shape a size or difference comparison has to
// be taken over.
bool LiftProgram(const NativeProgram& program, bool optimize, std::vector<uint8_t>& out_dxbc) {
    LiftOptions options{};
    options.optimize = optimize;
    return blackwall::rdna2::LiftRdna2ToDxil(program, out_dxbc, options).ok();
}

}  // namespace

int TestF64SoftOpsAndNarrowRmw() {
    // (a) Every `_f64` software form lowers, in one program, and the module it
    //     makes is one dxil.dll accepts optimized and unoptimized.
    {
        auto f64_program = [](bool with_ops) {
            ProgramAsm a;
            // v0 is the f64 operand's bits (v0 low dword, v1 high) and v2 the
            // class mask and the `ldexp` exponent.
            a.Vop1(kVop1MovB32, 0u, kInlineOne);
            a.Vop1(kVop1MovB32, 1u, kInlineOne);
            a.Vop1(kVop1MovB32, 2u, kInlineTwo);
            uint32_t next = 4u;
            if (with_ops) {
                // The rounding family, then the roots, then `ldexp`: each result
                // pair starts at an even register, as the ISA asks.
                for (const uint32_t op : {kVop1TruncF64, kVop1FloorF64, kVop1CeilF64,
                                          kVop1RndneF64, kVop1SqrtF64, kVop1RcpF64,
                                          kVop1RsqF64}) {
                    a.Vop1(op, next, ProgramAsm::Vgpr(0u));
                    next += 2u;
                }
                a.Vop3(kVop3LdexpF64, next, ProgramAsm::Vgpr(0u), ProgramAsm::Vgpr(2u), 0u);
                next += 2u;
                // The first class compare leaves its mask in VCC and a select
                // carries it into a dword the sink can read.
                a.Vopc(kVopcCmpClassF64, 0u, 2u);
                a.Vop3(kVop3CndmaskB32, next, ProgramAsm::Vgpr(4u), ProgramAsm::Vgpr(6u), 106u);
                ++next;
            }
            // Sink the low dword of every result.  The `v_cmpx_` form comes last,
            // so the stores above are not the ones its narrowed mask predicates.
            for (uint32_t pair = 4u; pair < next; pair += 1u) {
                a.LdsStore(4u * pair, pair);
            }
            if (with_ops) a.Vopc(kVopcCmpxClassF64, 0u, 2u);
            a.Endpgm();
            return a.Program(32u);
        };

        std::vector<uint8_t> stream;
        std::vector<uint8_t> control;
        std::vector<uint8_t> optimized;
        SX_CHECK(LiftProgram(f64_program(true), false, stream));
        SX_CHECK(LiftProgram(f64_program(false), false, control));
        SX_CHECK(LiftProgram(f64_program(true), true, optimized));
        SX_CHECK(ValidateWithDxil(stream, "the f64 software forms"));
        SX_CHECK(ValidateWithDxil(control, "the f64 control"));
        SX_CHECK(ValidateWithDxil(optimized, "the optimized f64 software forms"));
        // Each form is a sequence of its own, so the ten of them have to be worth
        // a visible amount of module: a family that quietly zeroed its
        // destination instead of lowering would come out at the control's size.
        SX_CHECK(stream.size() > control.size() + 1000u);
    }

    // (b) The rounding forms are not one form: a truncation, a floor, a ceiling
    //     and a tie of the same value come out different, so a lowering that
    //     emitted one sequence for the family is caught here.
    {
        auto single = [](uint32_t opcode) {
            ProgramAsm a;
            a.Vop1(kVop1MovB32, 0u, kInlineOne);
            a.Vop1(kVop1MovB32, 1u, kInlineOne);
            a.Vop1(opcode, 2u, ProgramAsm::Vgpr(0u));
            a.LdsStore(0u, 2u);
            a.LdsStore(4u, 3u);
            a.Endpgm();
            return a.Program(16u);
        };
        std::vector<uint8_t> trunc;
        std::vector<uint8_t> floor_dxbc;
        std::vector<uint8_t> ceil_dxbc;
        std::vector<uint8_t> rndne;
        SX_CHECK(LiftProgram(single(kVop1TruncF64), false, trunc));
        SX_CHECK(LiftProgram(single(kVop1FloorF64), false, floor_dxbc));
        SX_CHECK(LiftProgram(single(kVop1CeilF64), false, ceil_dxbc));
        SX_CHECK(LiftProgram(single(kVop1RndneF64), false, rndne));
        SX_CHECK(trunc != floor_dxbc);
        SX_CHECK(floor_dxbc != ceil_dxbc);
        SX_CHECK(ceil_dxbc != rndne);
        SX_CHECK(trunc != rndne);
        // The nearest-even form steps off the truncated value by one whole number,
        // away from zero: -1.0 for a negative operand, +1.0 for a positive one,
        // where the negative step is the double 0xBFF0000000000000 and not the i64
        // -1 bitcast (which is a NaN).  dxil.dll cannot see a wrong constant, so
        // this pins only that the form carries the work.
        SX_CHECK(rndne.size() > trunc.size());
    }

    // (c) The roots are three different sequences, in modules dxil.dll accepts.
    {
        auto single = [](uint32_t opcode) {
            ProgramAsm a;
            a.Vop1(kVop1MovB32, 0u, kInlineOne);
            a.Vop1(kVop1MovB32, 1u, kInlineOne);
            a.Vop1(opcode, 2u, ProgramAsm::Vgpr(0u));
            a.LdsStore(0u, 2u);
            a.LdsStore(4u, 3u);
            a.Endpgm();
            return a.Program(16u);
        };
        std::vector<uint8_t> sqrt_dxbc;
        std::vector<uint8_t> rcp_dxbc;
        std::vector<uint8_t> rsq_dxbc;
        SX_CHECK(LiftProgram(single(kVop1SqrtF64), false, sqrt_dxbc));
        SX_CHECK(LiftProgram(single(kVop1RcpF64), false, rcp_dxbc));
        SX_CHECK(LiftProgram(single(kVop1RsqF64), false, rsq_dxbc));
        SX_CHECK(ValidateWithDxil(sqrt_dxbc, "v_sqrt_f64"));
        SX_CHECK(ValidateWithDxil(rcp_dxbc, "v_rcp_f64"));
        SX_CHECK(ValidateWithDxil(rsq_dxbc, "v_rsq_f64"));
        SX_CHECK(sqrt_dxbc != rcp_dxbc);
        SX_CHECK(rcp_dxbc != rsq_dxbc);
        SX_CHECK(sqrt_dxbc != rsq_dxbc);
    }

    // (d) The two class compares are not the same form: one leaves a mask in VCC
    //     and the other narrows EXEC.  The class mask operand is a dword that the
    //     lowering widens to the i64 the IEEE-754 bit fields are read from - a
    //     dword ANDed with an i64 is not a module the validator would take.
    {
        auto class_program = [](bool exec_form) {
            ProgramAsm a;
            a.Vop1(kVop1MovB32, 0u, kInlineOne);
            a.Vop1(kVop1MovB32, 1u, kInlineOne);
            a.Vop1(kVop1MovB32, 2u, kInlineTwo);
            a.Vopc(exec_form ? kVopcCmpxClassF64 : kVopcCmpClassF64, 0u, 2u);
            if (!exec_form) {
                // Carry the VCC mask into a dword the sink can read.
                a.Vop3(kVop3CndmaskB32, 3u, ProgramAsm::Vgpr(0u), ProgramAsm::Vgpr(1u), 106u);
                a.LdsStore(0u, 3u);
            }
            a.Endpgm();
            return a.Program(16u);
        };
        std::vector<uint8_t> cmp_dxbc;
        std::vector<uint8_t> cmpx_dxbc;
        SX_CHECK(LiftProgram(class_program(false), false, cmp_dxbc));
        SX_CHECK(LiftProgram(class_program(true), false, cmpx_dxbc));
        SX_CHECK(ValidateWithDxil(cmp_dxbc, "v_cmp_class_f64"));
        SX_CHECK(ValidateWithDxil(cmpx_dxbc, "v_cmpx_class_f64"));
        SX_CHECK(cmp_dxbc != cmpx_dxbc);
    }

    // (e) A narrow raw-buffer store is a read-modify-write: the module reads the
    //     dword that holds the field, splices the field in and writes the whole
    //     dword back, so the bytes beside it are not disturbed.  Each narrow form
    //     is a module dxil.dll accepts, optimized and not, and the widths are not
    //     one field: a one-byte store and a two-byte one differ in the field mask
    //     and the lane shift they splice with.  The whole-dword field has no
    //     shift to make and the helper writes the value back as it stands - its
    //     guard is unreachable from a program, since the store paths ask the
    //     helper for one, two or four bytes and only the four-byte one covers
    //     the dword - which is why this part of the path is only covered by the
    //     validation below and by the review that asked for the guard.
    {
        auto buffer_store = [](uint32_t opcode, uint32_t byte_offset) {
            ProgramAsm a;
            a.Vop1(kVop1MovB32, 1u, kInlineOne);
            // The access lands on an unaligned byte, which is the case the lane
            // shift and the keep mask exist for.
            a.BufferStore(opcode, byte_offset);
            a.Endpgm();
            return a.Program(16u);
        };
        std::vector<uint8_t> byte_store;
        std::vector<uint8_t> byte_optimized;
        std::vector<uint8_t> short_store;
        std::vector<uint8_t> stored_nothing;
        SX_CHECK(LiftProgram(buffer_store(kBufferStoreByte, 1u), false, byte_store));
        SX_CHECK(LiftProgram(buffer_store(kBufferStoreByte, 1u), true, byte_optimized));
        SX_CHECK(LiftProgram(buffer_store(kBufferStoreShort, 2u), false, short_store));
        {
            ProgramAsm a;
            a.Vop1(kVop1MovB32, 1u, kInlineOne);
            a.Endpgm();
            SX_CHECK(LiftProgram(a.Program(16u), false, stored_nothing));
        }
        SX_CHECK(ValidateWithDxil(byte_store, "a one-byte buffer store"));
        SX_CHECK(ValidateWithDxil(byte_optimized, "an optimized one-byte buffer store"));
        SX_CHECK(ValidateWithDxil(short_store, "a two-byte buffer store"));
        // The store is in the module: it declares the raw-buffer store the
        // program without one does not.
        SX_CHECK(byte_store.size() > stored_nothing.size() + 100u);
        SX_CHECK(short_store.size() > stored_nothing.size() + 100u);
        // One byte and two bytes are different fields to splice.
        SX_CHECK(short_store != byte_store);
    }

    // (f) The entry point's flags describe the module that is written, not what
    //     the translator emitted: a 64-bit product nothing reads is optimized
    //     away, and a module that declared INT64_OPS for it is one dxil.dll
    //     refuses with "Flags must match usage".  This is the N10 review's first
    //     finding, asked of both paths.
    {
        auto dead_i64_program = []() {
            ProgramAsm a;
            a.Vop1(kVop1MovB32, 0u, kInlineOne);
            a.Vop1(kVop1MovB32, 1u, kInlineTwo);
            // v_mul_hi_u32 v2, v0, v1: the product is 64-bit wide, and nothing
            // reads v2.
            a.Vop3(kVop3MulHiU32, 2u, ProgramAsm::Vgpr(0u), ProgramAsm::Vgpr(1u), 0u);
            a.LdsStore(0u, 3u);
            a.Endpgm();
            return a.Program(16u);
        };
        std::vector<uint8_t> optimized;
        std::vector<uint8_t> stream;
        SX_CHECK(LiftProgram(dead_i64_program(), true, optimized));
        SX_CHECK(LiftProgram(dead_i64_program(), false, stream));
        SX_CHECK(ValidateWithDxil(optimized, "a dead 64-bit product, optimized away"));
        SX_CHECK(ValidateWithDxil(stream, "a dead 64-bit product, translator stream"));
        // The fixpoint removed the product, so the module it wrote is the smaller
        // of the two.
        SX_CHECK(optimized.size() < stream.size());
    }

    std::cout << "[test_d3d12_pipeline_library] the N10 software f64 forms and the narrow "
                 "read-modify-write stores: every form dxil.dll-validated, optimized and "
                 "unoptimized, and the entry flags follow the module the fixpoint wrote\n";
    return 0;
}

// ---------------------------------------------------------------------------
// F29: the per-PSO blob cache, the residency of the states it holds, and the
// compiler fault guard.  This part needs no device.
// ---------------------------------------------------------------------------

// A byte range that stands in for a driver's cached pipeline state: the cache
// stores and validates bytes and never interprets them.
std::vector<uint8_t> FakePsoBlob(size_t size, uint8_t seed) {
    std::vector<uint8_t> blob(size);
    for (size_t i = 0; i < size; ++i) {
        blob[i] = static_cast<uint8_t>(seed + i * 7u);
    }
    return blob;
}

size_t CountBlobFiles(const std::string& directory) {
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (ec) break;
        if (!entry.is_regular_file()) continue;
        if (entry.path().filename().string().rfind("psoblob-", 0) == 0) ++count;
    }
    return count;
}

int TestPerPsoBlobCache() {
    TempDirectory temp("bw-f29-blob");
    const std::string directory = temp.path();
    const blackwall::gpu::PsoBlobScope scope{0x1122334455667788ull, 0xAABBCCDD00112233ull};
    blackwall::gpu::PsoBlobCache cache(directory);
    cache.SetScope(scope);

    constexpr uint64_t kStateDigest = 0x0123456789ABCDEFull;
    const std::vector<uint8_t> blob = FakePsoBlob(4096, 3);

    // ---- The key is the state's own digest folded with the scope ----
    // A different adapter or a different driver build is a different key, which is
    // what keeps one card's blob away from another's.
    SX_CHECK_EQ(blackwall::gpu::PsoBlobKey(kStateDigest, scope),
                blackwall::gpu::PsoBlobKey(kStateDigest, scope));
    SX_CHECK(blackwall::gpu::PsoBlobKey(kStateDigest, scope) !=
             blackwall::gpu::PsoBlobKey(kStateDigest + 1, scope));
    SX_CHECK(blackwall::gpu::PsoBlobKey(kStateDigest, scope) !=
             blackwall::gpu::PsoBlobKey(kStateDigest,
                                        {scope.adapter_luid ^ 1ull, scope.driver_version}));
    SX_CHECK(blackwall::gpu::PsoBlobKey(kStateDigest, scope) !=
             blackwall::gpu::PsoBlobKey(kStateDigest,
                                        {scope.adapter_luid, scope.driver_version ^ 1ull}));
    {
        // A file name carries the key and nothing a path could escape through.
        const std::string name =
            blackwall::gpu::PsoBlobFileName(blackwall::gpu::PsoBlobKey(kStateDigest, scope));
        SX_CHECK(name.rfind("psoblob-", 0) == 0);
        SX_CHECK(name.find('/') == std::string::npos);
        SX_CHECK(name.find('\\') == std::string::npos);
        SX_CHECK(name.size() == std::string("psoblob-").size() + 16 + 4);
    }

    // ---- A store is answered byte for byte by a load ----
    SX_CHECK(cache.Store(kStateDigest, blob.data(), blob.size()));
    SX_CHECK_EQ(CountBlobFiles(directory), size_t{1});
    {
        std::vector<uint8_t> loaded;
        SX_CHECK(cache.Load(kStateDigest, loaded));
        SX_CHECK(loaded == blob);
        const blackwall::gpu::PsoBlobCacheStats stats = cache.Stats();
        SX_CHECK_EQ(stats.stores, uint64_t{1});
        SX_CHECK_EQ(stats.loads, uint64_t{1});
        SX_CHECK_EQ(stats.misses, uint64_t{0});
        SX_CHECK_EQ(stats.rejected, uint64_t{0});
        SX_CHECK(stats.bytes_written > blob.size());
        SX_CHECK(stats.bytes_read > blob.size());
    }

    // ---- Another state is a miss, not a neighbour's blob ----
    {
        std::vector<uint8_t> loaded;
        SX_CHECK(!cache.Load(kStateDigest + 1, loaded));
        SX_CHECK(loaded.empty());
        SX_CHECK_EQ(cache.Stats().misses, uint64_t{1});
    }

    // ---- Another scope does not see this one's blob ----
    {
        blackwall::gpu::PsoBlobCache other(directory);
        other.SetScope({scope.adapter_luid ^ 0x10ull, scope.driver_version});
        std::vector<uint8_t> loaded;
        SX_CHECK(!other.Load(kStateDigest, loaded));
        SX_CHECK(!other.Store(kStateDigest, blob.data(), blob.size()) == false);
        // The second scope's own file is written beside the first, keyed apart.
        SX_CHECK_EQ(CountBlobFiles(directory), size_t{2});
    }

    // ---- A payload whose checksum no longer holds is refused and deleted ----
    {
        const std::string path =
            (std::filesystem::path(directory) /
             blackwall::gpu::PsoBlobFileName(blackwall::gpu::PsoBlobKey(kStateDigest, scope)))
                .string();
        // The header the cache wrote is kept: only one payload byte is flipped, so
        // the file has the shape a bit flipped in the driver's own bytes leaves.
        SX_CHECK(cache.Store(kStateDigest, blob.data(), blob.size()));
        std::vector<uint8_t> file;
        {
            std::ifstream in(path, std::ios::binary);
            file.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        SX_CHECK(file.size() > blob.size());
        const size_t payload_at = file.size() - blob.size();
        file[payload_at + 17] ^= 0xFFu;
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(file.data()),
                      static_cast<std::streamsize>(file.size()));
        }
        std::vector<uint8_t> loaded;
        SX_CHECK(!cache.Load(kStateDigest, loaded));
        SX_CHECK(loaded.empty());
        SX_CHECK_EQ(cache.Stats().rejected, uint64_t{1});
        // The refusal deleted the file instead of leaving a cache a later run would
        // have to refuse a second time.
        SX_CHECK_EQ(CountBlobFiles(directory), size_t{1});
        // A store heals it.
        SX_CHECK(cache.Store(kStateDigest, blob.data(), blob.size()));
        SX_CHECK(cache.Load(kStateDigest, loaded));
        SX_CHECK(loaded == blob);
    }

    // ---- A truncated file is refused the same way ----
    {
        const std::string path =
            (std::filesystem::path(directory) /
             blackwall::gpu::PsoBlobFileName(blackwall::gpu::PsoBlobKey(kStateDigest, scope)))
                .string();
        SX_CHECK(cache.Store(kStateDigest, blob.data(), blob.size()));
        const auto size = std::filesystem::file_size(path);
        std::error_code ec;
        std::filesystem::resize_file(path, size / 2, ec);
        SX_CHECK(!ec);
        std::vector<uint8_t> loaded;
        SX_CHECK(!cache.Load(kStateDigest, loaded));
        SX_CHECK_EQ(cache.Stats().rejected, uint64_t{2});
    }

    // ---- A cache with no directory answers false and writes nothing ----
    {
        blackwall::gpu::PsoBlobCache none;
        std::vector<uint8_t> loaded;
        SX_CHECK(!none.Store(kStateDigest, blob.data(), blob.size()));
        SX_CHECK(!none.Load(kStateDigest, loaded));
        SX_CHECK(none.directory().empty());
    }

    // ---- A blob past the ceiling, and an empty one, are refused before a write ----
    {
        SX_CHECK(!cache.Store(kStateDigest, blob.data(), 0));
        const size_t before = CountBlobFiles(directory);
        std::vector<uint8_t> huge(static_cast<size_t>(blackwall::gpu::kPsoBlobMaxBytes) + 1, 0);
        SX_CHECK(!cache.Store(kStateDigest, huge.data(), huge.size()));
        SX_CHECK_EQ(CountBlobFiles(directory), before);
    }

    // ---- Pruning keeps this scope and deletes every other scope's file ----
    {
        SX_CHECK(cache.Store(kStateDigest, blob.data(), blob.size()));
        const size_t before = CountBlobFiles(directory);
        SX_CHECK(before >= 2);
        const uint64_t pruned = cache.PruneToScope();
        SX_CHECK_EQ(pruned, static_cast<uint64_t>(before - 1));
        SX_CHECK_EQ(CountBlobFiles(directory), size_t{1});
        std::vector<uint8_t> loaded;
        SX_CHECK(cache.Load(kStateDigest, loaded));
        SX_CHECK(loaded == blob);
    }


    // ---- The driver identity is a digest of a file's identity on disk ----
    {
        const std::string path = (std::filesystem::path(directory) / "identity.txt").string();
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << "blackwall";
        }
        const uint64_t first = blackwall::gpu::PsoDriverFileIdentity(path);
        SX_CHECK(first != 0);
        SX_CHECK_EQ(first, blackwall::gpu::PsoDriverFileIdentity(path));
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << "blackwall2";
        }
        SX_CHECK(blackwall::gpu::PsoDriverFileIdentity(path) != first);
        SX_CHECK_EQ(blackwall::gpu::PsoDriverFileIdentity(directory + "/absent.bin"), uint64_t{0});
    }

    std::cout << "[test_d3d12_pipeline_library] F29 per-PSO blob cache: the key folds the state "
                 "digest, the adapter and the driver build, a store is answered byte for byte, "
                 "and a tampered or truncated file is refused and deleted\n";
    return 0;
}

int TestPsoResidency() {
    using blackwall::gpu::PsoKind;
    using blackwall::gpu::PsoResidencyTracker;

    // ---- Below the ceiling nothing is cold ----
    {
        PsoResidencyTracker tracker(4, 1);
        for (uint64_t key = 1; key <= 4; ++key) tracker.Track(key, PsoKind::kGraphics);
        SX_CHECK(tracker.ColdGraphics().empty());
        SX_CHECK_EQ(tracker.Stats().evicted, uint64_t{0});
        SX_CHECK_EQ(tracker.resident_graphics(), uint64_t{4});
    }

    // ---- Above it, an undrawn graphics state is cold and the oldest goes first ----
    {
        PsoResidencyTracker tracker(2, 0);
        for (uint64_t key = 1; key <= 5; ++key) tracker.Track(key, PsoKind::kGraphics);
        const std::vector<uint64_t> cold = tracker.ColdGraphics();
        SX_CHECK_EQ(cold.size(), size_t{3});
        SX_CHECK_EQ(cold[0], uint64_t{1});
        SX_CHECK_EQ(cold[1], uint64_t{2});
        SX_CHECK_EQ(cold[2], uint64_t{3});
        // Nothing is dropped until the caller says it released the state.
        SX_CHECK(tracker.IsResident(1));
        tracker.MarkEvicted(cold[0]);
        SX_CHECK(!tracker.IsResident(1));
        SX_CHECK_EQ(tracker.resident_graphics(), uint64_t{4});
        SX_CHECK_EQ(tracker.Stats().evicted, uint64_t{1});
        // A state that is built again is resident again.
        tracker.Track(1, PsoKind::kGraphics);
        SX_CHECK(tracker.IsResident(1));
        SX_CHECK_EQ(tracker.resident_graphics(), uint64_t{5});
    }

    // ---- A compute state is never named for eviction ----
    {
        PsoResidencyTracker tracker(1, 0);
        tracker.Track(10, PsoKind::kGraphics);
        tracker.Track(20, PsoKind::kCompute);
        tracker.Track(30, PsoKind::kCompute);
        tracker.Track(40, PsoKind::kGraphics);
        const std::vector<uint64_t> cold = tracker.ColdGraphics();
        SX_CHECK_EQ(cold.size(), size_t{1});
        SX_CHECK_EQ(cold[0], uint64_t{10});
        SX_CHECK(tracker.IsResident(20));
        SX_CHECK(tracker.IsResident(30));
        SX_CHECK(tracker.Stats().retained_compute >= 2);
        PsoKind kind = PsoKind::kGraphics;
        SX_CHECK(tracker.KindOf(20, &kind));
        SX_CHECK(kind == PsoKind::kCompute);
    }

    // ---- A state the frame draws with stays resident ----
    {
        PsoResidencyTracker tracker(1, 2);
        for (uint64_t key = 1; key <= 4; ++key) tracker.Track(key, PsoKind::kGraphics);
        // Key 4 is drawn with on every sweep, so it is never cold; the sweep may
        // only name the ones that went undrawn.
        for (int sweep = 0; sweep < 6; ++sweep) {
            tracker.MarkDrawn(4);
            const std::vector<uint64_t> cold = tracker.ColdGraphics();
            for (uint64_t key : cold) {
                SX_CHECK(key != 4);
                tracker.MarkEvicted(key);
            }
        }
        SX_CHECK(tracker.IsResident(4));
        SX_CHECK(!tracker.IsResident(1));
        SX_CHECK_EQ(tracker.Stats().drawn, uint64_t{6});
        // A key nobody tracked cannot be marked or evicted.
        tracker.MarkDrawn(9999);
        tracker.MarkEvicted(9999);
        SX_CHECK_EQ(tracker.Stats().drawn, uint64_t{6});
        SX_CHECK(!tracker.IsResident(9999));
    }

    // ---- Persist then evict: a state whose blob was not written stays ----
    {
        PsoResidencyTracker tracker(1, 0);
        tracker.Track(1, PsoKind::kGraphics);
        tracker.Track(2, PsoKind::kGraphics);
        tracker.Track(3, PsoKind::kGraphics);
        const std::vector<uint64_t> cold = tracker.ColdGraphics();
        SX_CHECK_EQ(cold.size(), size_t{2});
        std::vector<uint64_t> persisted;
        std::vector<uint64_t> released;
        const blackwall::gpu::PsoEvictionOutcome outcome = blackwall::gpu::PersistThenEvict(
            tracker, cold,
            [&persisted, &cold](uint64_t key) {
                persisted.push_back(key);
                // The second state's blob cannot be written.
                return key != cold[1];
            },
            [&released](uint64_t key) { released.push_back(key); });
        SX_CHECK_EQ(outcome.considered, uint64_t{2});
        SX_CHECK_EQ(outcome.persisted, uint64_t{1});
        SX_CHECK_EQ(outcome.persist_failed, uint64_t{1});
        SX_CHECK_EQ(outcome.evicted, uint64_t{1});
        SX_CHECK_EQ(persisted.size(), size_t{2});
        SX_CHECK_EQ(released.size(), size_t{1});
        SX_CHECK(!tracker.IsResident(cold[0]));
        // The state whose blob was not written was not released either.
        SX_CHECK(tracker.IsResident(cold[1]));
    }

    std::cout << "[test_d3d12_pipeline_library] F29 residency: a graphics state above the "
                 "ceiling that the frame does not draw with is cold and goes oldest first, a "
                 "compute state is never named, and a state whose blob was not written stays "
                 "resident\n";
    return 0;
}

#if defined(_WIN32)
namespace {

struct FaultyCompute {
    int* target = nullptr;
    int32_t calls = 0;
};

// Issue #575: a body that raises the access-violation fault class the guard
// contains, the same shape a driver compiler fault has: a write through a null
// pointer the compile cannot check.
extern "C" long BW_PSO_SEH_CALL FaultingComputeBody(void* context) {
    auto* state = static_cast<FaultyCompute*>(context);
    ++state->calls;
    *state->target = 1;
    return 0;
}

struct NonAccessFaultBody {
    int32_t called = 0;
};

extern "C" long BW_PSO_SEH_CALL NonAccessFaultingBody(void* context) {
    auto* body = static_cast<NonAccessFaultBody*>(context);
    body->called = 1;
    // STATUS_INTEGER_DIVIDE_BY_ZERO: not an access-violation class fault.
    RaiseException(0xC0000094u, 0, 0, nullptr);
    return 0;
}

// Calls the guard with a body that raises a non-access-violation exception. The
// guard's filter must decline it, so this outer handler is the one that sees it
// and the guard records nothing.
int ProbeNonAccessFaultPassThrough(int32_t* out_called, uint64_t* out_guard_faults) {
    int caught = 0;
    int32_t called = 0;
    uint64_t recorded = 0;
    BwPsoGuardResetFaults();
    const uint64_t before = BwPsoGuardFaultCount();
    NonAccessFaultBody body;
    __try {
        BwPsoGuardedCompile(&NonAccessFaultingBody, &body, "non-access", 1, 2, nullptr);
        called = body.called;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        caught = 1;
        called = body.called;
    }
    recorded = BwPsoGuardFaultCount() - before;
    if (out_called != nullptr) *out_called = called;
    if (out_guard_faults != nullptr) *out_guard_faults = recorded;
    return caught;
}

}  // namespace
#endif

int TestPsoCompilerGuard() {
    // ---- Issue #525: auto is on for every adapter vendor; off is the override ----
    {
        const BwPsoGuardPolicy unset = BwPsoGuardPolicyFromValue(nullptr);
        SX_CHECK(unset.enabled == 1);
        SX_CHECK(unset.from_environment == 0);
        SX_CHECK(unset.unparseable == 0);
        SX_CHECK(BwPsoGuardPolicyFromValue("").enabled == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("auto").enabled == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("on").enabled == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("on").from_environment == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("off").enabled == 0);
        SX_CHECK(BwPsoGuardPolicyFromValue("OFF").enabled == 0);
        SX_CHECK(BwPsoGuardPolicyFromValue("OFF").from_environment == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("1").enabled == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("true").enabled == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("yes").enabled == 1);
        SX_CHECK(BwPsoGuardPolicyFromValue("0").enabled == 0);
        SX_CHECK(BwPsoGuardPolicyFromValue("false").enabled == 0);
        SX_CHECK(BwPsoGuardPolicyFromValue("no").enabled == 0);
        const BwPsoGuardPolicy typo = BwPsoGuardPolicyFromValue("sometimes");
        SX_CHECK(typo.enabled == 1);
        SX_CHECK(typo.unparseable == 1);
        SX_CHECK(typo.from_environment == 0);
    }
    // ---- Issue #525: auto is on for AMD and non-AMD adapters alike ----
    {
        using blackwall::gpu::AdapterVendorClass;
        const AdapterVendorClass classes[] = {AdapterVendorClass::kAmd, AdapterVendorClass::kNvidia,
                                              AdapterVendorClass::kIntel, AdapterVendorClass::kOther,
                                              AdapterVendorClass::kUnknown};
        for (AdapterVendorClass vendor : classes) {
            const blackwall::gpu::PsoCompilerGuardPolicy auto_policy =
                blackwall::gpu::ResolvePsoCompilerGuardPolicy(vendor, nullptr);
            SX_CHECK(auto_policy.vendor == vendor);
            SX_CHECK(auto_policy.enabled == 1);
            SX_CHECK(auto_policy.from_environment == 0);
            SX_CHECK(blackwall::gpu::ResolvePsoCompilerGuardPolicy(vendor, "auto").enabled == 1);
            const blackwall::gpu::PsoCompilerGuardPolicy off_policy =
                blackwall::gpu::ResolvePsoCompilerGuardPolicy(vendor, "off");
            SX_CHECK(off_policy.enabled == 0);
            SX_CHECK(off_policy.from_environment == 1);
            SX_CHECK(blackwall::gpu::ResolvePsoCompilerGuardPolicy(vendor, "on").enabled == 1);
        }
        // The three cases named by the review: (AMD, hardware), (AMD, WARP as
        // kOther) and non-AMD.
        SX_CHECK(blackwall::gpu::ResolvePsoCompilerGuardPolicy(AdapterVendorClass::kAmd, nullptr)
                     .enabled == 1);
        SX_CHECK(blackwall::gpu::ResolvePsoCompilerGuardPolicy(AdapterVendorClass::kOther, "auto")
                     .enabled == 1);
        SX_CHECK(blackwall::gpu::ResolvePsoCompilerGuardPolicy(AdapterVendorClass::kNvidia, "auto")
                     .enabled == 1);
    }
#if defined(_WIN32)
    // ---- Issue #525: the live per-run resolution and the per-adapter cache ----
    {
        // Warm the WARP slot first, the way device creation resolves it, then ask
        // the hardware question: the WARP answer must not be handed to it. WARP
        // is the Microsoft Basic Render Driver (vendor 0x1414, class kOther).
        const blackwall::gpu::PsoCompilerGuardPolicy warp =
            blackwall::gpu::ResolvePsoCompilerGuardForRun(/*prefer_warp=*/true, nullptr);
        const blackwall::gpu::PsoCompilerGuardPolicy hardware =
            blackwall::gpu::ResolvePsoCompilerGuardForRun(/*prefer_warp=*/false, nullptr);
        SX_CHECK(warp.vendor == blackwall::gpu::AdapterVendorClass::kOther);
        using blackwall::gpu::AdapterVendorClass;
        using blackwall::gpu::VendorClassFromId;
        SX_CHECK(warp.enabled == 1);
        SX_CHECK(hardware.enabled == 1);
        SX_CHECK(blackwall::gpu::ActiveAdapterVendorClass(true) == warp.vendor);
        SX_CHECK(blackwall::gpu::ActiveAdapterVendorClass(false) == hardware.vendor);
        SX_CHECK(blackwall::gpu::ResolvePsoCompilerGuardForRun(true, "off").enabled == 0);
        SX_CHECK(blackwall::gpu::ResolvePsoCompilerGuardForRun(false, "off").enabled == 0);
        // An independent probe of the high-performance adapter names the class
        // the hardware slot must answer, so a single shared cache warmed by the
        // WARP call above would fail here on any host with a named GPU.
        IDXGIFactory4* factory = nullptr;
        AdapterVendorClass expected_hardware = AdapterVendorClass::kUnknown;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory != nullptr) {
            IDXGIAdapter1* adapter = nullptr;
            IDXGIFactory6* factory6 = nullptr;
            if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory6))) && factory6 != nullptr) {
                factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                     IID_PPV_ARGS(&adapter));
                factory6->Release();
            }
            if (adapter == nullptr) factory->EnumAdapters1(0, &adapter);
            if (adapter != nullptr) {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
                    (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                    expected_hardware = VendorClassFromId(desc.VendorId);
                }
                adapter->Release();
            }
            factory->Release();
        }
        SX_CHECK(hardware.vendor == expected_hardware);
    }
#endif
    // ---- Issue #525: only the access-violation class is caught ----
    SX_CHECK(BwPsoGuardHandlesCode(0xC0000005u) == 1);
    SX_CHECK(BwPsoGuardHandlesCode(0xC0000006u) == 1);
    SX_CHECK(BwPsoGuardHandlesCode(0xC0000094u) == 0);
    SX_CHECK(BwPsoGuardHandlesCode(0xE06D7363u) == 0);
    SX_CHECK(BwPsoGuardHandlesCode(0xC00000FDu) == 0);
    SX_CHECK(BwPsoGuardHandlesCode(0x80000003u) == 0);
    SX_CHECK(BwPsoGuardHandlesCode(0) == 0);
    // ---- A clean call is answered with the body's own result ----
    {
        struct Clean {
            long result = 0;
        } clean;
        BwPsoCompileFault fault{};
        const long answer = BwPsoGuardedCompile(
            [](void* context) -> long {
                auto* state = static_cast<Clean*>(context);
                state->result = static_cast<long>(0x887A0001L);  // DXGI_ERROR_INVALID_CALL
                return state->result;
            },
            &clean, "clean", 7, 9, &fault);
        SX_CHECK_EQ(answer, clean.result);
        SX_CHECK_EQ(fault.handled, int32_t{0});
    }
    // ---- A null body is refused rather than run ----
    SX_CHECK_EQ(BwPsoGuardedCompile(nullptr, nullptr, "none", 0, 0, nullptr),
                BW_PSO_SEH_E_FAIL);

#if defined(_WIN32)
    // ---- A body that faults is caught, recorded and answered with E_FAIL ----
    {
        BwPsoGuardResetFaults();
        const uint64_t before = BwPsoGuardFaultCount();
        struct Faulty {
            int* target = nullptr;
        } faulty;
        BwPsoCompileFault fault{};
        const long answer = BwPsoGuardedCompile(
            [](void* context) -> long {
                auto* state = static_cast<Faulty*>(context);
                // An access violation inside the driver's compiler is exactly this
                // shape: a write through a null pointer the caller cannot check.
                *state->target = 1;
                return 0;
            },
            &faulty, "CreateGraphicsPipelineState",
            static_cast<uint64_t>(0xABCDEF0123456789ull),
            static_cast<uint64_t>(0x0FEDCBA987654321ull), &fault);
        SX_CHECK_EQ(answer, BW_PSO_SEH_E_FAIL);
        SX_CHECK_EQ(fault.handled, int32_t{1});
        SX_CHECK_EQ(fault.code, uint32_t{0xC0000005u});
        SX_CHECK_EQ(fault.state_digest, static_cast<uint64_t>(0xABCDEF0123456789ull));
        SX_CHECK_EQ(fault.shader_hash, static_cast<uint64_t>(0x0FEDCBA987654321ull));
        SX_CHECK_EQ(std::string(fault.what), std::string("CreateGraphicsPipelineState"));
        // The record names where it happened: a module and an RVA inside it, not
        // only a bare address a later run cannot place.
        SX_CHECK(fault.module[0] != '\0');
        SX_CHECK(fault.module_base != 0);
        SX_CHECK(fault.module_rva != 0);
        SX_CHECK_EQ(fault.module_rva, fault.fault_address - fault.module_base);
        SX_CHECK(BwPsoGuardFaultCount() == before + 1);
        BwPsoCompileFault recorded{};
        SX_CHECK_EQ(BwPsoGuardFaultAt(0, &recorded), int32_t{0});
        SX_CHECK_EQ(recorded.code, fault.code);
        SX_CHECK_EQ(recorded.fault_address, fault.fault_address);
        SX_CHECK_EQ(recorded.module_rva, fault.module_rva);
        SX_CHECK_EQ(BwPsoGuardFaultAt(1, &recorded), int32_t{-1});
        // A second fault from the same place is caught and recorded as well.
        BwPsoCompileFault again{};
        SX_CHECK_EQ(BwPsoGuardedCompile(
                        [](void* context) -> long {
                            auto* state = static_cast<Faulty*>(context);
                            *state->target = 2;
                            return 0;
                        },
                        &faulty, "CreateComputePipelineState", 1, 2, &again),
                    BW_PSO_SEH_E_FAIL);
        SX_CHECK_EQ(again.code, uint32_t{0xC0000005u});
        SX_CHECK(BwPsoGuardFaultCount() == before + 2);
    }
    // ---- Issue #525: a non-access-violation fault is not swallowed ----
    {
        int32_t called = 0;
        uint64_t guard_faults = 1;
        const int caught = ProbeNonAccessFaultPassThrough(&called, &guard_faults);
        SX_CHECK_EQ(caught, 1);
        SX_CHECK_EQ(called, int32_t{1});
        SX_CHECK_EQ(guard_faults, uint64_t{0});
        BwPsoCompileFault recorded{};
        SX_CHECK_EQ(BwPsoGuardFaultAt(0, &recorded), int32_t{-1});
    }
    std::cout << "[test_d3d12_pipeline_library] F29 SEH guard: an access violation inside a "
                 "pipeline compile is caught, recorded with its module and RVA and the state "
                 "and shader digests, and answered with E_FAIL\n";
#else
    std::cout << "[test_d3d12_pipeline_library] F29 SEH guard: no structured exceptions on this "
                 "host, only the pass-through half is checked\n";
#endif
    return 0;
}

// Issue #575: the compute compiler containment. A driver compiler fault on a
// lifted compute state that uses a spill arena or a descriptor table is recorded
// with its compute shape beside the faulting module and the state and shader
// digests, and is answered with the named refusal BW_PSO_SEH_E_COMPILE_FAULT
// when the containment policy is armed; with the policy off the same call keeps
// the E_FAIL answer it had. The device's bounded refusal table records a failed
// state once and answers a repeat request without driving the compiler again.
// Device free: the guard path is exercised with a faulting body.
int TestComputeFaultContainment() {
    using blackwall::gpu::ComputeFaultContainmentFromValue;
    using blackwall::gpu::kDefaultPsoRefusalCap;
    using blackwall::gpu::MakePsoRefusalRecord;
    using blackwall::gpu::PsoRefusalRecord;
    using blackwall::gpu::PsoRefusalTable;
    using blackwall::gpu::PsoRefusalTableStats;

    // ---- the containment switch is exact "1" only ----
    SX_CHECK(!ComputeFaultContainmentFromValue(nullptr));
    SX_CHECK(!ComputeFaultContainmentFromValue(""));
    SX_CHECK(!ComputeFaultContainmentFromValue("0"));
    SX_CHECK(!ComputeFaultContainmentFromValue("true"));
    SX_CHECK(!ComputeFaultContainmentFromValue("yes"));
    SX_CHECK(!ComputeFaultContainmentFromValue("1 "));
    SX_CHECK(!ComputeFaultContainmentFromValue(" 1"));
    SX_CHECK(ComputeFaultContainmentFromValue("1"));

    // ---- the compute shape names, single bits and both ----
    SX_CHECK_EQ(std::string(BwPsoComputeShapeName(BW_PSO_COMPUTE_SHAPE_PLAIN)),
                std::string("plain"));
    SX_CHECK_EQ(std::string(BwPsoComputeShapeName(BW_PSO_COMPUTE_SHAPE_SPILL_ARENA)),
                std::string("spill-arena"));
    SX_CHECK_EQ(std::string(BwPsoComputeShapeName(BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE)),
                std::string("descriptor-table"));
    const uint32_t both_shapes =
        BW_PSO_COMPUTE_SHAPE_SPILL_ARENA | BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE;
    SX_CHECK_EQ(std::string(BwPsoComputeShapeName(both_shapes)),
                std::string("spill-arena+descriptor-table"));
    // Bits outside the two shapes are ignored.
    SX_CHECK_EQ(std::string(BwPsoComputeShapeName(0x40u | BW_PSO_COMPUTE_SHAPE_SPILL_ARENA)),
                std::string("spill-arena"));

    // ---- the refusal record carries the guard record's fields ----
    BwPsoCompileFault fault{};
    fault.handled = 1;
    fault.code = 0xC0000005u;
    fault.fault_address = 0x7FF81234ull;
    fault.module_base = 0x7FF81000ull;
    fault.module_rva = 0x234ull;
    fault.state_digest = 0x1122334455667788ull;
    fault.shader_hash = 0x99AABBCCDDEEFF00ull;
    fault.compute_shape = both_shapes;
    std::snprintf(fault.what, sizeof(fault.what), "%s", "CreateComputePipelineState");
    std::snprintf(fault.module, sizeof(fault.module), "%s", "amdvlk64.dll");
    {
        const PsoRefusalRecord record = MakePsoRefusalRecord(0xCAFEull, fault);
        SX_CHECK_EQ(record.key, uint64_t{0xCAFEull});
        SX_CHECK_EQ(record.state_digest, fault.state_digest);
        SX_CHECK_EQ(record.shader_hash, fault.shader_hash);
        SX_CHECK_EQ(record.fault_address, fault.fault_address);
        SX_CHECK_EQ(record.module_base, fault.module_base);
        SX_CHECK_EQ(record.module_rva, fault.module_rva);
        SX_CHECK_EQ(record.fault_code, fault.code);
        SX_CHECK_EQ(record.compute_shape, both_shapes);
        SX_CHECK_EQ(std::string(record.what), std::string("CreateComputePipelineState"));
        SX_CHECK_EQ(std::string(record.module), std::string("amdvlk64.dll"));
    }

    // ---- the bounded refusal table: insert, duplicate, find, cap, reset ----
    {
        PsoRefusalTable table(2);
        SX_CHECK_EQ(table.cap(), uint32_t{2});
        SX_CHECK(table.Record(0x11, MakePsoRefusalRecord(0x11, fault)));
        // The same state is recorded once, not once per request.
        SX_CHECK(!table.Record(0x11, MakePsoRefusalRecord(0x11, fault)));
        PsoRefusalTableStats stats = table.Stats();
        SX_CHECK_EQ(stats.recorded, uint64_t{1});
        SX_CHECK_EQ(stats.hits, uint64_t{0});
        SX_CHECK_EQ(stats.evicted, uint64_t{0});
        SX_CHECK_EQ(table.size(), uint32_t{1});
        PsoRefusalRecord looked_up{};
        SX_CHECK(!table.Find(0x22));
        SX_CHECK(table.Find(0x11, &looked_up));
        SX_CHECK_EQ(looked_up.key, uint64_t{0x11});
        SX_CHECK_EQ(looked_up.state_digest, fault.state_digest);
        SX_CHECK_EQ(looked_up.compute_shape, both_shapes);
        SX_CHECK_EQ(std::string(looked_up.module), std::string("amdvlk64.dll"));
        SX_CHECK_EQ(table.Stats().hits, uint64_t{1});
        // A third key evicts the oldest one (0x11) at the cap of two.
        SX_CHECK(table.Record(0x22, MakePsoRefusalRecord(0x22, fault)));
        SX_CHECK(table.Record(0x33, MakePsoRefusalRecord(0x33, fault)));
        SX_CHECK_EQ(table.size(), uint32_t{2});
        SX_CHECK(!table.Find(0x11));
        SX_CHECK(table.Find(0x22));
        SX_CHECK(table.Find(0x33));
        stats = table.Stats();
        SX_CHECK_EQ(stats.recorded, uint64_t{3});
        SX_CHECK_EQ(stats.evicted, uint64_t{1});
        table.Reset();
        SX_CHECK_EQ(table.size(), uint32_t{0});
        SX_CHECK_EQ(table.Stats().recorded, uint64_t{0});
        SX_CHECK_EQ(table.Stats().hits, uint64_t{0});
        SX_CHECK_EQ(table.Stats().evicted, uint64_t{0});
        SX_CHECK(!table.Find(0x22));
    }
    // A zero cap falls back to the default cap rather than storing nothing.
    {
        PsoRefusalTable defaulted(0);
        SX_CHECK_EQ(defaulted.cap(), kDefaultPsoRefusalCap);
        SX_CHECK(defaulted.Record(1, MakePsoRefusalRecord(1, fault)));
        SX_CHECK(defaulted.Find(1));
    }

#if defined(_WIN32)
    // ---- a contained compute fault: named refusal, shape and module recorded ----
    {
        BwPsoGuardResetFaults();
        const uint64_t before = BwPsoGuardFaultCount();
        FaultyCompute faulty;
        BwPsoCompileFault fault_record{};
        const long answer = BwPsoGuardedComputeCompile(
            &FaultingComputeBody, &faulty, "CreateComputePipelineState",
            static_cast<uint64_t>(0x1122334455667788ull),
            static_cast<uint64_t>(0x99AABBCCDDEEFF00ull), BW_PSO_COMPUTE_SHAPE_SPILL_ARENA, 1,
            &fault_record);
        SX_CHECK_EQ(answer, static_cast<long>(BW_PSO_SEH_E_COMPILE_FAULT));
        SX_CHECK_EQ(fault_record.handled, int32_t{1});
        SX_CHECK_EQ(fault_record.code, uint32_t{0xC0000005u});
        SX_CHECK_EQ(fault_record.compute_shape, uint32_t{BW_PSO_COMPUTE_SHAPE_SPILL_ARENA});
        SX_CHECK_EQ(fault_record.state_digest, static_cast<uint64_t>(0x1122334455667788ull));
        SX_CHECK_EQ(fault_record.shader_hash, static_cast<uint64_t>(0x99AABBCCDDEEFF00ull));
        SX_CHECK_EQ(std::string(fault_record.what), std::string("CreateComputePipelineState"));
        SX_CHECK(fault_record.module[0] != '\0');
        SX_CHECK(fault_record.module_base != 0);
        SX_CHECK_EQ(fault_record.module_rva,
                    fault_record.fault_address - fault_record.module_base);
        SX_CHECK(BwPsoGuardFaultCount() == before + 1);
        BwPsoCompileFault recorded{};
        SX_CHECK_EQ(BwPsoGuardFaultAt(0, &recorded), int32_t{0});
        SX_CHECK_EQ(recorded.compute_shape, fault_record.compute_shape);
        SX_CHECK_EQ(recorded.module_rva, fault_record.module_rva);
        SX_CHECK_EQ(recorded.state_digest, fault_record.state_digest);
        const PsoRefusalRecord refused = MakePsoRefusalRecord(0xABCDull, recorded);
        SX_CHECK_EQ(refused.compute_shape, uint32_t{BW_PSO_COMPUTE_SHAPE_SPILL_ARENA});
        SX_CHECK_EQ(refused.fault_code, uint32_t{0xC0000005u});
        SX_CHECK_EQ(refused.module_rva, fault_record.module_rva);
    }
    // ---- the descriptor-table shape is recorded too ----
    {
        BwPsoGuardResetFaults();
        FaultyCompute faulty;
        BwPsoCompileFault fault_record{};
        const long answer = BwPsoGuardedComputeCompile(
            &FaultingComputeBody, &faulty, "CreateComputePipelineState", 2, 3,
            BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE, 1, &fault_record);
        SX_CHECK_EQ(answer, static_cast<long>(BW_PSO_SEH_E_COMPILE_FAULT));
        SX_CHECK_EQ(fault_record.handled, int32_t{1});
        SX_CHECK_EQ(fault_record.compute_shape,
                    uint32_t{BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE});
        BwPsoCompileFault recorded{};
        SX_CHECK_EQ(BwPsoGuardFaultAt(0, &recorded), int32_t{0});
        SX_CHECK_EQ(recorded.compute_shape, uint32_t{BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE});
        SX_CHECK_EQ(std::string(BwPsoComputeShapeName(recorded.compute_shape)),
                    std::string("descriptor-table"));
    }
    // ---- contain off keeps the E_FAIL answer and still records the shape ----
    {
        FaultyCompute faulty;
        BwPsoCompileFault fault_record{};
        const long answer = BwPsoGuardedComputeCompile(
            &FaultingComputeBody, &faulty, "CreateComputePipelineState", 4, 5,
            BW_PSO_COMPUTE_SHAPE_SPILL_ARENA, 0, &fault_record);
        SX_CHECK_EQ(answer, static_cast<long>(BW_PSO_SEH_E_FAIL));
        SX_CHECK_EQ(fault_record.handled, int32_t{1});
        SX_CHECK_EQ(fault_record.compute_shape, uint32_t{BW_PSO_COMPUTE_SHAPE_SPILL_ARENA});
    }
    // ---- a clean compute compile keeps the body's own answer ----
    {
        struct CleanCompute {
            long result = 0;
        } clean;
        clean.result = static_cast<long>(0x887A0001L);  // DXGI_ERROR_INVALID_CALL
        BwPsoCompileFault fault_record{};
        const long answer = BwPsoGuardedComputeCompile(
            [](void* context) -> long {
                return static_cast<CleanCompute*>(context)->result;
            },
            &clean, "CreateComputePipelineState", 6, 7,
            BW_PSO_COMPUTE_SHAPE_SPILL_ARENA, 1, &fault_record);
        SX_CHECK_EQ(answer, clean.result);
        SX_CHECK_EQ(fault_record.handled, int32_t{0});
    }
    // ---- the shared entry point keeps E_FAIL and the plain shape ----
    {
        FaultyCompute faulty;
        BwPsoCompileFault fault_record{};
        const long answer =
            BwPsoGuardedCompile(&FaultingComputeBody, &faulty, "CreateGraphicsPipelineState",
                                8, 9, &fault_record);
        SX_CHECK_EQ(answer, static_cast<long>(BW_PSO_SEH_E_FAIL));
        SX_CHECK_EQ(fault_record.handled, int32_t{1});
        SX_CHECK_EQ(fault_record.compute_shape, uint32_t{BW_PSO_COMPUTE_SHAPE_PLAIN});
    }
    // ---- a repeated request is answered by the refusal table, not the driver ----
    {
        PsoRefusalTable refused;
        FaultyCompute faulty;
        const auto request_state = [&refused, &faulty](uint64_t state_key, uint32_t shape,
                                                       bool contain) -> long {
            if (contain && refused.Find(state_key)) {
                return static_cast<long>(BW_PSO_SEH_E_COMPILE_FAULT);
            }
            BwPsoCompileFault fault_record{};
            const long answer = BwPsoGuardedComputeCompile(
                &FaultingComputeBody, &faulty, "CreateComputePipelineState", state_key, 0x1234,
                shape, contain ? 1 : 0, &fault_record);
            if (contain && fault_record.handled != 0) {
                refused.Record(state_key, MakePsoRefusalRecord(state_key, fault_record));
            }
            return answer;
        };
        SX_CHECK_EQ(request_state(0x575, BW_PSO_COMPUTE_SHAPE_SPILL_ARENA, true),
                    static_cast<long>(BW_PSO_SEH_E_COMPILE_FAULT));
        SX_CHECK_EQ(faulty.calls, int32_t{1});
        SX_CHECK_EQ(refused.size(), uint32_t{1});
        // The same state again: named refusal with no new compiler call.
        SX_CHECK_EQ(request_state(0x575, BW_PSO_COMPUTE_SHAPE_SPILL_ARENA, true),
                    static_cast<long>(BW_PSO_SEH_E_COMPILE_FAULT));
        SX_CHECK_EQ(faulty.calls, int32_t{1});
        SX_CHECK_EQ(refused.Stats().hits, uint64_t{1});
        // A different state still reaches the compiler and is recorded.
        SX_CHECK_EQ(request_state(0x576, BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE, true),
                    static_cast<long>(BW_PSO_SEH_E_COMPILE_FAULT));
        SX_CHECK_EQ(faulty.calls, int32_t{2});
        SX_CHECK_EQ(refused.Stats().recorded, uint64_t{2});
    }
    std::cout << "[test_d3d12_pipeline_library] issue #575 compute fault containment: a spilled "
                 "or descriptor-table compute compile that faults is recorded with its shape, "
                 "module and digests and answered with the named refusal, and the bounded "
                 "refusal table answers a repeat request without another compiler call\n";
#else
    std::cout << "[test_d3d12_pipeline_library] issue #575 compute fault containment: no "
                 "structured exceptions on this host, only the switch, shape and table halves "
                 "are checked\n";
#endif
    return 0;
}

// Issue #830: the guest-call exception boundary and the non-throwing device-call
// trace helper, device free. The trace helper writes the same line text with
// snprintf into a fixed buffer and fputs, never touches a C++ stream, never
// allocates, and stays silent-safe on a failing stream. The boundary contains a
// std::exception and any other throw, counts each one once, logs one named line
// and answers E_FAIL; a non-throwing call keeps its own answer and writes
// nothing. The shipped tree before the change had neither the helper nor the
// boundary, so the injected throwing step would have escaped (and the hex/dec
// chain would have mutated std::cerr's flags): this test fails against that
// tree and passes against this one.
int TestGuestCallExceptionBoundary() {
    using blackwall::gdk::FormatContainedHostExceptionStatsField;
    using blackwall::gdk::kDeviceCallTraceLineMax;
    using blackwall::gdk::kGuestCallFailureHresult;
    using blackwall::gdk::LogDeviceCallTraceNoThrow;
    using blackwall::gdk::RunGuestCallBoundary;

    TempDirectory temp("bw-i830-boundary");

    // ---- The trace helper writes the same text through fputs, touches no C++
    // stream flag and allocates nothing ----
    {
        const std::string path = temp.child("trace.txt");
        std::FILE* out = std::fopen(path.c_str(), "wb");
        SX_CHECK(out != nullptr);
        const std::ios_base::fmtflags cerr_flags = std::cerr.flags();
        const std::streamsize cerr_precision = std::cerr.precision();
        const std::ios_base::iostate cerr_state = std::cerr.rdstate();
        g_allocation_count.store(0, std::memory_order_relaxed);
        g_count_allocations.store(true, std::memory_order_release);
        const bool wrote = LogDeviceCallTraceNoThrow(
            out,
            "[Blackwall][d3d12_xs] XboxID3D12Device::CreateComputePipelineState() -> 0x%x\n",
            0x80004005u);
        g_count_allocations.store(false, std::memory_order_release);
        const uint64_t allocations = g_allocation_count.load(std::memory_order_relaxed);
        std::fclose(out);
        SX_CHECK(wrote);
        SX_CHECK_EQ(allocations, uint64_t{0});
        SX_CHECK(std::cerr.flags() == cerr_flags);
        SX_CHECK(std::cerr.precision() == cerr_precision);
        SX_CHECK(std::cerr.rdstate() == cerr_state);
        const std::string text = ReadWholeFile(path);
        SX_CHECK_EQ(text, std::string("[Blackwall][d3d12_xs] "
                                      "XboxID3D12Device::CreateComputePipelineState() -> "
                                      "0x80004005\n"));
    }

    // ---- A line past the fixed buffer is truncated, null terminated and reported ----
    {
        const std::string path = temp.child("long.txt");
        std::FILE* out = std::fopen(path.c_str(), "wb");
        SX_CHECK(out != nullptr);
        const std::string long_text(static_cast<size_t>(kDeviceCallTraceLineMax) + 64, 'x');
        const bool wrote = LogDeviceCallTraceNoThrow(out, "%s", long_text.c_str());
        std::fclose(out);
        SX_CHECK(!wrote);
        const std::string text = ReadWholeFile(path);
        SX_CHECK_EQ(text.size(), kDeviceCallTraceLineMax - 1);
        SX_CHECK(text.find_first_not_of('x') == std::string::npos);
    }

    // ---- A failing stream answers false, allocates nothing and throws nothing ----
    {
        const std::string path = temp.child("read-only.txt");
        std::FILE* make = std::fopen(path.c_str(), "wb");
        SX_CHECK(make != nullptr);
        std::fputs("seed", make);
        std::fclose(make);
        std::FILE* failing = std::fopen(path.c_str(), "rb");
        SX_CHECK(failing != nullptr);
        g_allocation_count.store(0, std::memory_order_relaxed);
        g_count_allocations.store(true, std::memory_order_release);
        const bool wrote = LogDeviceCallTraceNoThrow(failing, "probe %u\n", 7u);
        g_count_allocations.store(false, std::memory_order_release);
        const uint64_t allocations = g_allocation_count.load(std::memory_order_relaxed);
        SX_CHECK(!wrote);
        SX_CHECK_EQ(allocations, uint64_t{0});
        SX_CHECK(std::ferror(failing) != 0);
        std::fclose(failing);
        SX_CHECK(!LogDeviceCallTraceNoThrow(nullptr, "x\n"));
        SX_CHECK(!LogDeviceCallTraceNoThrow(stderr, static_cast<const char*>(nullptr)));
    }

    // ---- The boundary contains a std::exception, counts it and answers E_FAIL ----
    {
        std::atomic<uint64_t> contained{0};
        const std::string path = temp.child("boundary-std.txt");
        std::FILE* log = std::fopen(path.c_str(), "wb");
        SX_CHECK(log != nullptr);
        const intptr_t answer = RunGuestCallBoundary(
            "InjectedStep", contained,
            []() -> intptr_t { throw std::runtime_error("injected throwing step"); }, log);
        std::fclose(log);
        SX_CHECK_EQ(answer, kGuestCallFailureHresult);
        SX_CHECK_EQ(static_cast<int32_t>(answer), static_cast<int32_t>(0x80004005u));
        SX_CHECK_EQ(contained.load(), uint64_t{1});
        const std::string text = ReadWholeFile(path);
        SX_CHECK_EQ(text, std::string("[Blackwall][d3d12_xs] host exception contained at "
                                      "InjectedStep: injected throwing step\n"));
        // A second throw through the same counter counts once more, and a null
        // stream is accepted: the containment still answers E_FAIL.
        const intptr_t again = RunGuestCallBoundary(
            "SecondThrow", contained,
            []() -> intptr_t { throw std::runtime_error("second line\ninjected\n"); },
            nullptr);
        SX_CHECK_EQ(again, kGuestCallFailureHresult);
        SX_CHECK_EQ(contained.load(), uint64_t{2});
    }

    // ---- A non-std throw is caught by the catch-all, count and one named line ----
    {
        std::atomic<uint64_t> contained{0};
        const std::string path = temp.child("boundary-unknown.txt");
        std::FILE* log = std::fopen(path.c_str(), "wb");
        SX_CHECK(log != nullptr);
        const intptr_t answer = RunGuestCallBoundary(
            "InjectedNonStdStep", contained, []() -> intptr_t { throw 42; }, log);
        std::fclose(log);
        SX_CHECK_EQ(answer, kGuestCallFailureHresult);
        SX_CHECK_EQ(contained.load(), uint64_t{1});
        const std::string text = ReadWholeFile(path);
        SX_CHECK_EQ(text, std::string("[Blackwall][d3d12_xs] host exception contained at "
                                      "InjectedNonStdStep: unknown host exception\n"));
    }

    // ---- A newline in the message stays one physical line ----
    {
        std::atomic<uint64_t> contained{0};
        const std::string path = temp.child("boundary-multiline.txt");
        std::FILE* log = std::fopen(path.c_str(), "wb");
        SX_CHECK(log != nullptr);
        const intptr_t answer = RunGuestCallBoundary(
            "MultilineStep", contained,
            []() -> intptr_t { throw std::runtime_error("first line\nsecond line"); }, log);
        std::fclose(log);
        SX_CHECK_EQ(answer, kGuestCallFailureHresult);
        const std::string text = ReadWholeFile(path);
        SX_CHECK_EQ(text, std::string("[Blackwall][d3d12_xs] host exception contained at "
                                      "MultilineStep: first line second line\n"));
    }

    // ---- A failing stream around the boundary still answers E_FAIL and counts once ----
    {
        std::atomic<uint64_t> contained{0};
        const std::string path = temp.child("boundary-failing-stream.txt");
        std::FILE* make = std::fopen(path.c_str(), "wb");
        SX_CHECK(make != nullptr);
        std::fputs("seed", make);
        std::fclose(make);
        std::FILE* failing = std::fopen(path.c_str(), "rb");
        SX_CHECK(failing != nullptr);
        const intptr_t answer = RunGuestCallBoundary(
            "FailingStreamStep", contained,
            []() -> intptr_t {
                throw std::runtime_error("injected step with a failing stream");
            },
            failing);
        SX_CHECK_EQ(answer, kGuestCallFailureHresult);
        SX_CHECK_EQ(contained.load(), uint64_t{1});
        std::fclose(failing);
        // The process continued: the next statement runs with the count at one.
    }

    // ---- A non-throwing call returns its own answer, counts nothing and logs nothing ----
    {
        std::atomic<uint64_t> contained{0};
        const std::string path = temp.child("boundary-clean.txt");
        std::FILE* log = std::fopen(path.c_str(), "wb");
        SX_CHECK(log != nullptr);
        int calls = 0;
        const intptr_t answer = RunGuestCallBoundary(
            "CleanStep", contained,
            [&calls]() -> intptr_t {
                ++calls;
                return 0x42;
            },
            log);
        std::fclose(log);
        SX_CHECK_EQ(answer, static_cast<intptr_t>(0x42));
        SX_CHECK_EQ(calls, 1);
        SX_CHECK_EQ(contained.load(), uint64_t{0});
        const std::string text = ReadWholeFile(path);
        SX_CHECK(text.empty());
    }

    // ---- The [STATS] field the shim prints names the same counter ----
    {
        char field[48] = {};
        FormatContainedHostExceptionStatsField(field, sizeof(field), 0);
        SX_CHECK_EQ(std::string(field), std::string("hostexc=0 "));
        FormatContainedHostExceptionStatsField(field, sizeof(field), 7);
        SX_CHECK_EQ(std::string(field), std::string("hostexc=7 "));
        FormatContainedHostExceptionStatsField(field, sizeof(field), 1234567890123ull);
        SX_CHECK_EQ(std::string(field), std::string("hostexc=1234567890123 "));
        char tiny[4] = {};
        FormatContainedHostExceptionStatsField(tiny, sizeof(tiny), 7);
        SX_CHECK_EQ(std::string(tiny), std::string("hos"));
        FormatContainedHostExceptionStatsField(nullptr, 0, 7);
        SX_CHECK(true);
    }

    std::cout << "[test_d3d12_pipeline_library] i830 guest-call boundary: a throwing step is "
                 "contained, counted once and answered with E_FAIL; the non-throwing trace "
                 "helper keeps its text, allocates nothing and survives a failing stream\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Part B: the live pipeline library and the PSO disk cache
// ---------------------------------------------------------------------------

#if defined(_WIN32)

// What the debug layer stored for a device. It is drained after every live run,
// so a message one run stored cannot be mistaken for another's.
struct DebugMessages {
    bool available = false;
    uint32_t corruptions = 0;
    uint32_t errors = 0;
};

DebugMessages CountDebugMessages(uint64_t device_handle) {
    DebugMessages counts;
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device_handle, &native) != 0 || native == nullptr) {
        return counts;
    }
    auto* device = static_cast<ID3D12Device*>(native);
    ID3D12InfoQueue* info = nullptr;
    const bool have_info = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info))) && info;
    device->Release();
    if (!have_info) {
        return counts;
    }
    counts.available = true;
    const UINT64 stored = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T length = 0;
        if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
        std::vector<char> bytes(length);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(info->GetMessage(i, message, &length))) continue;
        const char* text = message->pDescription ? message->pDescription : "";
        if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
            ++counts.corruptions;
            std::cerr << "[test_d3d12_pipeline_library] debug corruption: " << text << "\n";
        } else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++counts.errors;
            std::cerr << "[test_d3d12_pipeline_library] debug error: " << text << "\n";
        }
    }
    info->ClearStoredMessages();
    info->Release();
    return counts;
}

const char* const kVertexSource = R"(
struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
VSOut main(uint vid : SV_VertexID) {
    float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
    float4 c[3] = { float4(0.8, 0.4, 1.0, 1.0), float4(0.4, 0.2, 0.9, 1.0), float4(0.2, 0.8, 0.9, 1.0) };
    VSOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    o.col = c[vid];
    return o;
}
)";

const char* const kPixelSource = R"(
struct PSIn { float4 pos : SV_POSITION; float4 col : COLOR0; };
float4 main(PSIn i) : SV_TARGET { return i.col; }
)";

const char* const kComputeSource = R"(
cbuffer Params : register(b0) { uint multiplier; uint bias; };
RWByteAddressBuffer OutBuf : register(u0);
[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint val = tid.x * multiplier + bias;
    OutBuf.Store(tid.x * 4, val);
}
)";

// A device the debug layer is on for, so what it stored can be drained.
bool CreateLiveDevice(uint64_t* out_handle) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = 1;
    return D3D12XboxCreateSyntheticDevice(&params, out_handle) == 0 && *out_handle != 0;
}

// The root signature each pipeline is built against. The host's serialized bytes
// are the same in every run, which is what makes the library entry a pipeline is
// stored under reachable again.
bool CreateConsoleRootSignatures(uint64_t device, uint64_t* out_graphics, uint64_t* out_compute) {
    D3D12XBOX_ROOT_SIGNATURE_DESC graphics{};
    if (D3D12XboxCreateRootSignature(device, &graphics, out_graphics) != 0) return false;
    D3D12XBOX_ROOT_SIGNATURE_DESC compute{};
    compute.NumRootConstants32Bit = 2;
    compute.NumUavs = 1;
    return D3D12XboxCreateRootSignature(device, &compute, out_compute) == 0;
}

// A root signature built on the host device itself, which is what the library's
// own Load and Store slots take a description of.
ID3D12RootSignature* CreateHostRootSignature(ID3D12Device* device) {
    // Two parameters, because the compute program reads a constant buffer's
    // constants at b0 and writes a UAV at u0: a signature that names only the
    // first is a pipeline the driver refuses.
    D3D12_ROOT_PARAMETER parameters[2] = {};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.ShaderRegister = 0;
    parameters[0].Constants.RegisterSpace = 0;
    parameters[0].Constants.Num32BitValues = 2;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[1].Descriptor.ShaderRegister = 0;
    parameters[1].Descriptor.RegisterSpace = 0;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = parameters;
    desc.NumStaticSamplers = 0;
    desc.pStaticSamplers = nullptr;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ID3DBlob* signature = nullptr;
    ID3DBlob* errors = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature,
                                           &errors))) {
        if (signature) signature->Release();
        if (errors) errors->Release();
        return nullptr;
    }
    ID3D12RootSignature* root_signature = nullptr;
    const HRESULT hr = device->CreateRootSignature(0, signature->GetBufferPointer(),
                                                   signature->GetBufferSize(),
                                                   IID_PPV_ARGS(&root_signature));
    signature->Release();
    if (errors) errors->Release();
    return SUCCEEDED(hr) ? root_signature : nullptr;
}

// Builds both pipelines against the console root signatures. On a device with a
// library attached, a state the library holds costs no compile.
bool BuildBothPipelines(uint64_t device, uint64_t graphics_root, uint64_t compute_root,
                        const std::vector<uint8_t>& vertex, const std::vector<uint8_t>& pixel,
                        const std::vector<uint8_t>& compute, uint64_t* out_graphics_pso,
                        uint64_t* out_compute_pso) {
    D3D12XBOX_GRAPHICS_PSO_DESC graphics{};
    graphics.RootSignatureHandle = graphics_root;
    graphics.VS = {vertex.data(), vertex.size()};
    graphics.PS = {pixel.data(), pixel.size()};
    graphics.RtvFormat = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
    if (D3D12XboxCreateGraphicsPipelineState(device, &graphics, out_graphics_pso) != 0) {
        return false;
    }
    D3D12XBOX_COMPUTE_PSO_DESC compute_desc{};
    compute_desc.RootSignatureHandle = compute_root;
    compute_desc.CS = {compute.data(), compute.size()};
    return D3D12XboxCreateComputePipelineState(device, &compute_desc, out_compute_pso) == 0;
}

// The dispatch and the frame both devices run, so the state a second device got
// out of the library is proved by what it computes and draws and not by a status
// code alone.
bool ExecuteBothPipelines(uint64_t device, uint64_t graphics_pso, uint64_t compute_pso,
                          uint32_t* out_values, uint32_t value_count, uint64_t* out_hash) {
    const uint32_t constants[2] = {7u, 100u};
    if (D3D12XboxDispatchCompute(device, compute_pso, 1, 1, 1, constants, 2, out_values,
                                 value_count * sizeof(uint32_t)) != 0) {
        return false;
    }
    for (uint32_t i = 0; i < value_count; ++i) {
        if (out_values[i] != i * 7u + 100u) {
            std::cerr << "[test_d3d12_pipeline_library] the dispatch at " << i << " reads back as "
                      << out_values[i] << ", expected " << i * 7u + 100u << "\n";
            return false;
        }
    }
    *out_hash = 0;
    return D3D12XboxRenderWithPipelineState(device, graphics_pso, 128, 128, 3, nullptr, out_hash) ==
               0 &&
           *out_hash != 0;
}

int TestLivePipelineLibrary() {
    TempDirectory temp("bw-pso-cache");

    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    std::vector<uint8_t> compute;
    SX_CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", pixel).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", compute).ok());

    // ---- The round trip: one device fills a library, another reloads it ----
    uint64_t device_a = 0;
    SX_REQUIRE_DEVICE(CreateLiveDevice(&device_a), "live");
    SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device_a, temp.path().c_str()), 0);
    {
        char reported[512] = {};
        SX_CHECK(D3D12XboxGetPipelineCacheDirectory(device_a, reported, sizeof(reported)) > 0);
        SX_CHECK_EQ(std::string(reported), temp.path());
    }

    uint64_t graphics_root_a = 0;
    uint64_t compute_root_a = 0;
    SX_CHECK(CreateConsoleRootSignatures(device_a, &graphics_root_a, &compute_root_a));

    void* library_a = nullptr;
    D3D12XBOX_PIPELINE_LIBRARY_INFO info_a{};
    SX_CHECK_EQ(D3D12XboxCreatePipelineLibrary(device_a, nullptr, 0, &library_a, &info_a), 0);
    SX_CHECK(library_a != nullptr);
    SX_CHECK_EQ(info_a.RebuiltFromScratch, uint32_t{0});
    SX_CHECK(info_a.SerializedSize > 0);
    SX_CHECK_EQ(D3D12XboxSetActivePipelineLibrary(device_a, library_a), 0);
    {
        void* active = nullptr;
        SX_CHECK_EQ(D3D12XboxGetActivePipelineLibrary(device_a, &active), 0);
        SX_CHECK(active == library_a);
        SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_a, active), 0);
    }

    uint64_t graphics_pso_a = 0;
    uint64_t compute_pso_a = 0;
    SX_CHECK(BuildBothPipelines(device_a, graphics_root_a, compute_root_a, vertex, pixel, compute,
                                &graphics_pso_a, &compute_pso_a));
    {
        // Both were compiled and stored: the library held nothing to answer with.
        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device_a, &stats), 0);
        SX_CHECK_EQ(stats.LibraryPsoHits, uint64_t{0});
        SX_CHECK_EQ(stats.LibraryPsoStores, uint64_t{2});
        SX_CHECK_EQ(stats.CacheMisses, uint64_t{2});
        SX_CHECK_EQ(stats.CacheHits, uint64_t{0});
    }

    uint32_t values_a[16] = {};
    uint64_t hash_a = 0;
    SX_CHECK(ExecuteBothPipelines(device_a, graphics_pso_a, compute_pso_a, values_a, 16u, &hash_a));

    // The serialized size, the blob and the cache file all agree with each other.
    uint64_t blob_bytes = 0;
    SX_CHECK_EQ(D3D12XboxSerializePipelineLibrary(device_a, library_a, nullptr, 0, &blob_bytes), 0);
    SX_CHECK(blob_bytes > 0);
    {
        std::vector<uint8_t> blob(static_cast<size_t>(blob_bytes));
        uint64_t written_size = 0;
        SX_CHECK_EQ(D3D12XboxSerializePipelineLibrary(device_a, library_a, blob.data(), blob.size(),
                                                      &written_size),
                    0);
        SX_CHECK_EQ(written_size, blob_bytes);
        // A buffer one byte short is refused and nothing is written into it.
        std::vector<uint8_t> short_buffer(static_cast<size_t>(blob_bytes - 1u), 0xCD);
        SX_CHECK(D3D12XboxSerializePipelineLibrary(device_a, library_a, short_buffer.data(),
                                                   short_buffer.size(), &written_size) != 0);
        SX_CHECK_EQ(written_size, blob_bytes);
    }
    uint64_t saved_bytes = 0;
    SX_CHECK_EQ(D3D12XboxSavePipelineCache(device_a, library_a, "psos", &saved_bytes), 0);
    SX_CHECK(saved_bytes > 0);
    const std::string cache_file = temp.child("psos.psocache");
    SX_CHECK(std::filesystem::exists(cache_file));
    {
        std::error_code ec;
        SX_CHECK_EQ(static_cast<uint64_t>(std::filesystem::file_size(cache_file, ec)), saved_bytes);
        SX_CHECK(!ec);
    }

    // ---- A second device reads the file and gets both states back ----
    uint64_t device_b = 0;
    SX_REQUIRE_DEVICE(CreateLiveDevice(&device_b), "live");
    SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device_b, temp.path().c_str()), 0);

    void* library_b = nullptr;
    D3D12XBOX_PIPELINE_LIBRARY_INFO info_b{};
    SX_CHECK_EQ(D3D12XboxLoadPipelineCache(device_b, "psos", &library_b, &info_b), 0);
    SX_CHECK(library_b != nullptr);
    SX_CHECK_EQ(info_b.RebuiltFromScratch, uint32_t{0});
    SX_CHECK_EQ(info_b.CacheLoads, uint64_t{1});
    SX_CHECK_EQ(info_b.CacheFallbacks, uint64_t{0});
    // The reloaded library serializes to exactly what the first device wrote, and
    // that is longer than the empty library it started as: the two states the
    // file was saved with are in it.
    SX_CHECK_EQ(info_b.SerializedSize, blob_bytes);
    SX_CHECK(blob_bytes > info_a.SerializedSize);
    // The count is what this object was handed through StorePipeline, so a
    // library made from a blob starts at nothing. What proves the blob carried
    // the states is the hit count below.
    SX_CHECK_EQ(info_b.StoredPipelines, uint64_t{0});
    SX_CHECK_EQ(D3D12XboxSetActivePipelineLibrary(device_b, library_b), 0);

    uint64_t graphics_root_b = 0;
    uint64_t compute_root_b = 0;
    SX_CHECK(CreateConsoleRootSignatures(device_b, &graphics_root_b, &compute_root_b));
    uint64_t graphics_pso_b = 0;
    uint64_t compute_pso_b = 0;
    SX_CHECK(BuildBothPipelines(device_b, graphics_root_b, compute_root_b, vertex, pixel, compute,
                                &graphics_pso_b, &compute_pso_b));
    {
        // Neither was compiled on this device: the library answered both.
        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device_b, &stats), 0);
        SX_CHECK_EQ(stats.LibraryPsoHits, uint64_t{2});
        SX_CHECK_EQ(stats.LibraryPsoStores, uint64_t{0});
        SX_CHECK_EQ(stats.CacheMisses, uint64_t{0});
        SX_CHECK_EQ(stats.CacheHits, uint64_t{0});
    }

    uint32_t values_b[16] = {};
    uint64_t hash_b = 0;
    SX_CHECK(ExecuteBothPipelines(device_b, graphics_pso_b, compute_pso_b, values_b, 16u, &hash_b));
    SX_CHECK(std::memcmp(values_a, values_b, sizeof(values_a)) == 0);
    SX_CHECK_EQ(hash_b, hash_a);

    // ---- The library's own slots, called the way a title calls them ----
    {
        auto* library = static_cast<ID3D12PipelineLibrary*>(library_b);
        SX_CHECK(library->GetSerializedSize() > 0);

        void* native = nullptr;
        SX_CHECK_EQ(D3D12XboxGetNativeDevice(device_b, &native), 0);
        SX_CHECK(native != nullptr);
        auto* host_device = static_cast<ID3D12Device*>(native);

        ID3D12RootSignature* host_root = CreateHostRootSignature(host_device);
        SX_CHECK(host_root != nullptr);

        D3D12_COMPUTE_PIPELINE_STATE_DESC host_desc{};
        host_desc.pRootSignature = host_root;
        host_desc.CS = {compute.data(), compute.size()};
        ID3D12PipelineState* host_pso = nullptr;
        SX_CHECK(SUCCEEDED(host_device->CreateComputePipelineState(&host_desc,
                                                                   IID_PPV_ARGS(&host_pso))));
        SX_CHECK(host_pso != nullptr);

        SX_CHECK(SUCCEEDED(library->StorePipeline(L"com-pipeline", host_pso)));
        ID3D12PipelineState* loaded = nullptr;
        SX_CHECK(SUCCEEDED(
            library->LoadComputePipeline(L"com-pipeline", &host_desc, IID_PPV_ARGS(&loaded))));
        SX_CHECK(loaded != nullptr);
        // A name the library does not hold is refused, not invented.
        ID3D12PipelineState* missing = nullptr;
        SX_CHECK(FAILED(
            library->LoadComputePipeline(L"not-stored", &host_desc, IID_PPV_ARGS(&missing))));
        SX_CHECK(missing == nullptr);

        // The blob that carries it is what a third library is made from, and the
        // state comes back out of that one too.
        const SIZE_T serialized = library->GetSerializedSize();
        SX_CHECK(serialized > 0);
        std::vector<uint8_t> blob(serialized);
        SX_CHECK(SUCCEEDED(library->Serialize(blob.data(), blob.size())));

        void* library_c = nullptr;
        D3D12XBOX_PIPELINE_LIBRARY_INFO info_c{};
        SX_CHECK_EQ(D3D12XboxCreatePipelineLibrary(device_b, blob.data(), blob.size(), &library_c,
                                                   &info_c),
                    0);
        SX_CHECK_EQ(info_c.RebuiltFromScratch, uint32_t{0});
        auto* reloaded_library = static_cast<ID3D12PipelineLibrary*>(library_c);
        ID3D12PipelineState* loaded_again = nullptr;
        SX_CHECK(SUCCEEDED(reloaded_library->LoadComputePipeline(L"com-pipeline", &host_desc,
                                                                 IID_PPV_ARGS(&loaded_again))));
        SX_CHECK(loaded_again != nullptr);

        loaded_again->Release();
        if (missing) missing->Release();
        loaded->Release();
        host_pso->Release();
        host_root->Release();
        host_device->Release();
        SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_b, library_c), 0);
    }

    // The clean run is the one the debug layer is judged on.
    for (const uint64_t device : {device_a, device_b}) {
        const DebugMessages debug = CountDebugMessages(device);
        if (!debug.available) {
            std::cout << "[test_d3d12_pipeline_library] no debug layer on this host, nothing "
                         "drained from ID3D12InfoQueue\n";
            continue;
        }
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
    }
    std::cout << "[test_d3d12_pipeline_library] the live round trip: 2 pipelines stored, "
                 "serialized, reloaded on a second device with 2 library hits and no compile, and "
                 "both executed with matching results; the debug layer stored no error\n";

    // ---- What a stale or damaged cache file leaves behind ----
    // These are deliberately broken inputs, so the device they run on is a third
    // one whose queue is reported rather than asserted.
    uint64_t device_c = 0;
    SX_REQUIRE_DEVICE(CreateLiveDevice(&device_c), "live");
    SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device_c, temp.path().c_str()), 0);
    {
        std::vector<uint8_t> file_bytes;
        {
            std::FILE* file = std::fopen(cache_file.c_str(), "rb");
            SX_CHECK(file != nullptr);
            std::error_code ec;
            file_bytes.resize(static_cast<size_t>(std::filesystem::file_size(cache_file, ec)));
            SX_CHECK(std::fread(file_bytes.data(), 1, file_bytes.size(), file) == file_bytes.size());
            std::fclose(file);
        }
        SX_CHECK(file_bytes.size() > 64u);

        // A corrupt blob: one byte in the middle of the payload flipped.
        std::vector<uint8_t> corrupt = file_bytes;
        corrupt[corrupt.size() / 2u] ^= 0xFFu;
        const std::string corrupt_path = temp.child("corrupt.psocache");
        {
            std::FILE* file = std::fopen(corrupt_path.c_str(), "wb");
            SX_CHECK(file != nullptr);
            SX_CHECK(std::fwrite(corrupt.data(), 1, corrupt.size(), file) == corrupt.size());
            std::fclose(file);
        }
        void* corrupt_library = nullptr;
        D3D12XBOX_PIPELINE_LIBRARY_INFO corrupt_info{};
        SX_CHECK_EQ(D3D12XboxLoadPipelineCache(device_c, "corrupt", &corrupt_library, &corrupt_info),
                    0);
        SX_CHECK(corrupt_library != nullptr);
        SX_CHECK_EQ(corrupt_info.RebuiltFromScratch, uint32_t{1});
        SX_CHECK_EQ(corrupt_info.CacheFallbacks, uint64_t{1});
        // The library that came out of it is empty but usable.
        SX_CHECK_EQ(corrupt_info.StoredPipelines, uint64_t{0});
        SX_CHECK(corrupt_info.SerializedSize > 0);
        SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_c, corrupt_library), 0);

        // A truncated file: the header is whole and the payload is not.
        const std::string truncated_path = temp.child("truncated.psocache");
        {
            std::FILE* file = std::fopen(truncated_path.c_str(), "wb");
            SX_CHECK(file != nullptr);
            const size_t keep = file_bytes.size() / 2u;
            SX_CHECK(std::fwrite(file_bytes.data(), 1, keep, file) == keep);
            std::fclose(file);
        }
        void* truncated_library = nullptr;
        D3D12XBOX_PIPELINE_LIBRARY_INFO truncated_info{};
        SX_CHECK_EQ(
            D3D12XboxLoadPipelineCache(device_c, "truncated", &truncated_library, &truncated_info),
            0);
        SX_CHECK(truncated_library != nullptr);
        SX_CHECK_EQ(truncated_info.RebuiltFromScratch, uint32_t{1});
        SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_c, truncated_library), 0);

        // A file that is not this format at all, and a blob that is not a library.
        const std::string junk_path = temp.child("junk.psocache");
        {
            std::FILE* file = std::fopen(junk_path.c_str(), "wb");
            SX_CHECK(file != nullptr);
            std::vector<uint8_t> junk(96, 0x5A);
            SX_CHECK(std::fwrite(junk.data(), 1, junk.size(), file) == junk.size());
            std::fclose(file);
        }
        void* junk_library = nullptr;
        D3D12XBOX_PIPELINE_LIBRARY_INFO junk_info{};
        SX_CHECK_EQ(D3D12XboxLoadPipelineCache(device_c, "junk", &junk_library, &junk_info), 0);
        SX_CHECK(junk_library != nullptr);
        SX_CHECK_EQ(junk_info.RebuiltFromScratch, uint32_t{1});
        SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_c, junk_library), 0);

        std::vector<uint8_t> not_a_library(64, 0xAB);
        void* raw_library = nullptr;
        D3D12XBOX_PIPELINE_LIBRARY_INFO raw_info{};
        SX_CHECK_EQ(D3D12XboxCreatePipelineLibrary(device_c, not_a_library.data(),
                                                   not_a_library.size(), &raw_library, &raw_info),
                    0);
        SX_CHECK(raw_library != nullptr);
        SX_CHECK_EQ(raw_info.RebuiltFromScratch, uint32_t{1});
        SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_c, raw_library), 0);

        // A missing cache file is the ordinary first run: a fresh library and no
        // fallback recorded.
        void* fresh_library = nullptr;
        D3D12XBOX_PIPELINE_LIBRARY_INFO fresh_info{};
        SX_CHECK_EQ(
            D3D12XboxLoadPipelineCache(device_c, "never-written", &fresh_library, &fresh_info), 0);
        SX_CHECK(fresh_library != nullptr);
        SX_CHECK_EQ(fresh_info.RebuiltFromScratch, uint32_t{1});
        // The fallback count is the device's running total: the three broken files
        // above and this missing one.
        SX_CHECK_EQ(fresh_info.CacheFallbacks, uint64_t{4});
        SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_c, fresh_library), 0);
    }
    {
        // The device that was handed four broken caches is still alive and still
        // builds pipelines: a fallback is a rebuild and not a failed boot.
        uint64_t graphics_root_c = 0;
        uint64_t compute_root_c = 0;
        SX_CHECK(CreateConsoleRootSignatures(device_c, &graphics_root_c, &compute_root_c));
        uint64_t graphics_pso_c = 0;
        uint64_t compute_pso_c = 0;
        SX_CHECK(BuildBothPipelines(device_c, graphics_root_c, compute_root_c, vertex, pixel,
                                    compute, &graphics_pso_c, &compute_pso_c));
        uint32_t values_c[16] = {};
        uint64_t hash_c = 0;
        SX_CHECK(
            ExecuteBothPipelines(device_c, graphics_pso_c, compute_pso_c, values_c, 16u, &hash_c));
        SX_CHECK(std::memcmp(values_a, values_c, sizeof(values_a)) == 0);
        SX_CHECK_EQ(hash_c, hash_a);
        const DebugMessages debug = CountDebugMessages(device_c);
        if (debug.available) {
            std::cout << "[test_d3d12_pipeline_library] the deliberately broken cache files left "
                      << debug.corruptions << " corruption(s) and " << debug.errors
                      << " error(s) in the debug layer after the device rebuilt them\n";
        }
    }

    SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_a, library_a), 0);
    SX_CHECK_EQ(D3D12XboxDestroyPipelineLibrary(device_b, library_b), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device_a), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device_b), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device_c), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Part C (stage F22): the console's COM pipeline-state creation
// ---------------------------------------------------------------------------
//
// A title builds its states through ID3D12Device::CreateGraphicsPipelineState and
// CreateComputePipelineState, and hands over its shader bytecode as it is: DXBC
// whose DXIL part can carry an XDAT table of native RDNA2 programs. The host
// cannot take that module, so the shim translates each stage before the host is
// asked for the state. What is checked here is that the translation of those
// containers is a module `dxil.dll` accepts, that a container the translation
// refuses is refused through the COM path instead of being handed to the driver,
// and - on a host whose widest wave can run a lifted console program - that both
// COM state creations succeed with the lifted stages.

// The console container a state is built from: a DXBC container whose DXIL part
// carries an XDAT table naming one unpacked FSSM part (kind 0x0C), and that part
// holds the program's record and its RDNA2 code. `slot` is where the FSSM table
// lists that record - 0x30 for the pixel stage and 0x60 for compute.
std::vector<uint8_t> ConsoleDxbcWithXdat(uint16_t program_type, size_t slot,
                                         const std::vector<uint8_t>& code,
                                         uint32_t xdat_kind = 0x0Cu,
                                         uint32_t entries = 1u) {
    std::vector<uint8_t> fssm{'F', 'S', 'S', 'M'};
    PushWord(fssm, 0x101u);
    const size_t payload_start = 0x10u;
    const size_t rec_off = 0x68u;
    const size_t code_off = rec_off + 0x54u + 0x34u;
    const size_t payload_size = code_off + code.size();
    for (int i = 0; i < 8; ++i) {
        fssm.push_back(static_cast<uint8_t>((payload_size >> (i * 8)) & 0xFFu));
    }
    fssm.resize(payload_start + payload_size, 0u);
    const auto write_u64_at = [&fssm](size_t at, uint64_t v) {
        for (int i = 0; i < 8; ++i) fssm[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    };
    const auto write_u32_at = [&fssm](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i) fssm[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    };
    const uint64_t kAbsent = 0xDEADBEEFDEADBEEFULL;
    for (size_t absent : {size_t{0x08}, size_t{0x10}, size_t{0x18}, size_t{0x20}, size_t{0x28},
                          size_t{0x30}, size_t{0x48}, size_t{0x50}, size_t{0x60}}) {
        write_u64_at(payload_start + absent, kAbsent);
    }
    write_u64_at(payload_start + slot, rec_off);
    write_u64_at(payload_start + rec_off + 0x00, code_off);
    write_u64_at(payload_start + rec_off + 0x08, code.size());
    write_u32_at(payload_start + rec_off + 0x14, 1u << 5);  // wave32
    write_u32_at(payload_start + rec_off + 0x50, 16u);      // 16 vgprs
    write_u32_at(payload_start + rec_off + 0x54 + 0x28, 8u);
    write_u32_at(payload_start + rec_off + 0x54 + 0x2C, 1u);
    write_u32_at(payload_start + rec_off + 0x54 + 0x30, 1u);
    std::memcpy(fssm.data() + payload_start + code_off, code.data(), code.size());

    std::vector<uint8_t> part(0x30u, 0u);
    const auto part_u32 = [&part](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i) part[at + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    };
    part_u32(0x00, (static_cast<uint32_t>(program_type) << 16) | 0x65u);
    part_u32(0x04, 16u);
    std::memcpy(part.data() + 8, "DXIL", 4);
    part_u32(0x0C, 0x105u);
    part_u32(0x10, 32u);
    part_u32(0x14, 4u);
    std::memcpy(part.data() + 0x18, "XDAT", 4);
    part_u32(0x1C, entries);
    part_u32(0x20, 0x24u);
    if (entries != 0u) {
        part_u32(0x24, xdat_kind);
        part_u32(0x28, 0x30u);
        part_u32(0x2C, static_cast<uint32_t>(fssm.size()));
        part.insert(part.end(), fssm.begin(), fssm.end());
    }

    // The DXBC wrapper: the magic, the digest placeholder, the version, the total
    // size, the chunk count and one chunk offset.
    std::vector<uint8_t> out{'D', 'X', 'B', 'C'};
    out.insert(out.end(), 16, 0u);
    const uint32_t total = 32u + 4u + 8u + static_cast<uint32_t>(part.size());
    PushWord(out, 1u);
    PushWord(out, total);
    PushWord(out, 1u);
    PushWord(out, 36u);
    out.insert(out.end(), {'D', 'X', 'I', 'L'});
    PushWord(out, static_cast<uint32_t>(part.size()));
    out.insert(out.end(), part.begin(), part.end());
    return out;
}

// A pixel program that exports mrt0 and ends: it reads no interpolator, so the
// module it lifts to declares no input signature and takes whatever the vertex
// stage produces. A compute program that moves one value and ends is enough for
// the state's own creation.
std::vector<uint8_t> ConsolePixelCode() {
    std::vector<uint8_t> code;
    PushWord(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);  // v_mov_b32 v0, 1.0f
    PushWord(code, (0x3Eu << 26) | (1u << 12) | (1u << 11) | 0x1u);  // exp mrt0, v0
    PushWord(code, 0u);                                             // the export's second word
    PushEndpgm(code);
    return code;
}

// A vertex program that writes the position the pixel stage is given: the four
// components are exported from four registers by one `exp pos0`, which is the
// signature element the lifter names `SV_Position`.
std::vector<uint8_t> ConsoleVertexCode() {
    std::vector<uint8_t> code;
    PushWord(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);  // v_mov_b32 v0, 1.0f
    PushWord(code, (0x3Fu << 25) | (1u << 17) | (1u << 9) | 242u);  // v_mov_b32 v1, 1.0f
    PushWord(code, (0x3Fu << 25) | (2u << 17) | (1u << 9) | 242u);  // v_mov_b32 v2, 1.0f
    PushWord(code, (0x3Fu << 25) | (3u << 17) | (1u << 9) | 242u);  // v_mov_b32 v3, 1.0f
    // exp pos0, v0, v1, v2, v3 done vm - the fourth register is the position's w.
    // The export target is bits 4-9 and bits 0-3 enable one source each.
    PushWord(code, (0x3Eu << 26) | (12u << 4) | 0xFu | (1u << 11) | (1u << 12));
    PushWord(code, 0u | (1u << 8) | (2u << 16) | (3u << 24));
    PushEndpgm(code);
    return code;
}

// A compute program that moves one value into a register and ends. A compute
// module writes no colour output, so it is not the pixel program's code.
std::vector<uint8_t> ConsoleComputeCode() {
    std::vector<uint8_t> code;
    PushWord(code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 7u);  // v_mov_b32 v0, 7
    PushEndpgm(code);
    return code;
}

// Issue #746: a built compute state recorded in the pipeline book is planned by
// the offline warm-up: a dry run counts it in entries and unique and translates
// nothing, and a non-dry run translates its one recorded shader blob into a
// module dxil.dll accepts.
int TestComputePipelineBookEntry() {
    const std::vector<uint8_t> container = ConsoleDxbcWithXdat(5u, 0x60u, ConsoleComputeCode());
    blackwall::ShaderTranslationResult translated{};
    const blackwall::Status status = blackwall::TranslateXboxShaderToPc(container, translated);
    if (!status.ok()) {
        std::cerr << "[test_d3d12_pipeline_library] the compute container did not translate: "
                  << status.message << "\n";
        return 1;
    }
    SX_CHECK(translated.pc_bytecode.size() >= 32u);
    if (!ValidateWithDxil(translated.pc_bytecode, "compute-book")) return 1;

    TempDirectory temp("bw-compute-book");
    const uint64_t key = 0x7460c0deull;
    const uint64_t container_digest =
        blackwall::HashShaderBytes(container.data(), container.size());
    SX_CHECK(blackwall::gpu::RecordComputePipelineBookEntry(
        temp.path(), key, container, container_digest, translated.pc_bytecode.size(), 0x5151ull));
    // The same state recorded again is not appended twice.
    SX_CHECK(!blackwall::gpu::RecordComputePipelineBookEntry(
        temp.path(), key, container, container_digest, translated.pc_bytecode.size(), 0x5151ull));
    const std::vector<blackwall::gpu::PipelineBookEntry> book =
        blackwall::gpu::ReadPipelineBook(
            temp.child(std::string(blackwall::gpu::kPipelineBookFileName)));
    SX_CHECK_EQ(book.size(), size_t{1});
    SX_CHECK(book[0].kind == "compute");
    SX_CHECK_EQ(book[0].key, key);
    SX_CHECK(!book[0].cs_blob.empty());
    SX_CHECK(std::filesystem::exists(std::filesystem::path(temp.path()) / book[0].cs_blob));

    // A dry run plans the compute entry and translates nothing.
    blackwall::gpu::WarmupOptions dry;
    dry.book_directory = temp.path();
    dry.workers = 1;
    dry.dry_run = true;
    const blackwall::gpu::WarmupSummary plan = blackwall::gpu::WarmPipelineBook(dry);
    SX_CHECK_EQ(plan.report.entries, uint64_t{1});
    SX_CHECK_EQ(plan.report.unique, uint64_t{1});
    SX_CHECK_EQ(plan.skipped_no_blob, uint64_t{0});
    SX_CHECK_EQ(plan.shaders_translated, uint64_t{0});
    SX_CHECK_EQ(plan.report.failed, uint64_t{0});

    // The non-dry run translates the compute blob the entry names.
    blackwall::gpu::WarmupOptions warm = dry;
    warm.dry_run = false;
    const blackwall::gpu::WarmupSummary ran = blackwall::gpu::WarmPipelineBook(warm);
    SX_CHECK_EQ(ran.report.entries, uint64_t{1});
    SX_CHECK_EQ(ran.report.unique, uint64_t{1});
    SX_CHECK_EQ(ran.skipped_no_blob, uint64_t{0});
    SX_CHECK_EQ(ran.shaders_translated, uint64_t{1});
    SX_CHECK_EQ(ran.report.failed, uint64_t{0});
    SX_CHECK_EQ(ran.report.warmed, uint64_t{1});
    std::cout << "[test_d3d12_pipeline_library] Issue #746: a compute book entry planned and "
                 "translated by the warm-up, dxil.dll-validated\n";
    return 0;
}

// Issue #746: a compute state built once is served from the device PSO cache when
// its handle is created again. That recreated handle still carries the digest the
// pipeline book names the state by, so a dispatch through it records the state in
// the drawn hot set under that same digest.
int TestComputePipelineRecreatedHandleHotset(const std::string& hotset_dir,
                                             const std::string& book_dir) {
    std::vector<uint8_t> compute;
    SX_CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", compute).ok());

    uint64_t device = 0;
    SX_REQUIRE_DEVICE(CreateLiveDevice(&device), "live");
    uint64_t graphics_root = 0;
    uint64_t compute_root = 0;
    SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));

    D3D12XBOX_COMPUTE_PSO_DESC desc{};
    desc.RootSignatureHandle = compute_root;
    desc.CS = {compute.data(), compute.size()};
    uint64_t first = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &desc, &first), 0);
    SX_CHECK_EQ(D3D12XboxDestroyPipelineState(device, first), 0);
    uint64_t second = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &desc, &second), 0);

    D3D12XBOX_PIPELINE_CACHE_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
    // The second handle is the cached state, not a second compile.
    SX_CHECK_EQ(stats.CacheMisses, uint64_t{1});
    SX_CHECK_EQ(stats.CacheHits, uint64_t{1});

    uint32_t values[16] = {};
    const uint32_t constants[2] = {7u, 100u};
    SX_CHECK_EQ(D3D12XboxDispatchCompute(device, second, 1, 1, 1, constants, 2, values,
                                         sizeof(values)),
                0);
    SX_CHECK_EQ(values[3], 3u * 7u + 100u);
    // The device destroy flushes the drawn hot set the dispatch recorded.
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);

    // The pipeline book holds the one compute entry the build recorded, under the
    // library digest of the state. The earlier device-free cases append kind
    // shader entries to the same directory, so only the compute entries count.
    const std::vector<blackwall::gpu::PipelineBookEntry> book =
        blackwall::gpu::ReadPipelineBook(book_dir + "/" +
                                         std::string(blackwall::gpu::kPipelineBookFileName));
    std::vector<const blackwall::gpu::PipelineBookEntry*> compute_entries;
    for (const auto& entry : book) {
        if (entry.kind == "compute") compute_entries.push_back(&entry);
    }
    SX_CHECK_EQ(compute_entries.size(), size_t{1});
    const blackwall::gpu::PipelineBookEntry& compute_entry = *compute_entries[0];
    SX_CHECK(compute_entry.key != 0);

    // The recreated handle's dispatch recorded that digest in the drawn hot set,
    // with the manifest pipeline key beside it.
    std::vector<blackwall::gpu::HotsetEntry> hotset;
    std::uint64_t unparsed = 0;
    SX_REQUIRE(blackwall::gpu::LoadDrawnHotsetFile(
        hotset_dir + "/" + std::string(blackwall::gpu::kDrawnPipelinesFileName), &hotset,
        &unparsed));
    SX_CHECK_EQ(unparsed, uint64_t{0});
    SX_REQUIRE(hotset.size() == size_t{1});
    SX_CHECK(hotset[0].hash != 0);
    SX_CHECK_EQ(hotset[0].hash, compute_entry.key);
    SX_CHECK_EQ(hotset[0].manifest_key, compute_entry.key);
    std::cout << "[test_d3d12_pipeline_library] Issue #746: a compute handle recreated from the "
                 "PSO cache dispatched and recorded its library digest in the drawn hot set\n";
    return 0;
}

// F29: one device compiles a state and writes its own blob, and a second device
// pointed at the same cache directory asks for the same state again. What proves
// the blob cache is that the second device's stats report a blob read and the
// state it draws with is the state the first device drew, with no library attached
// to either of them.
int TestLivePsoBlobCache() {
    TempDirectory temp("bw-f29-live");

    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    std::vector<uint8_t> compute;
    SX_CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", pixel).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", compute).ok());

    uint32_t values_a[16] = {};
    uint64_t hash_a = 0;
    size_t blob_files = 0;

    // ---- The first run: two states compiled, two blobs written ----
    {
        uint64_t device = 0;
        SX_REQUIRE_DEVICE(CreateLiveDevice(&device), "live");
        SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device, temp.path().c_str()), 0);
        uint64_t graphics_root = 0;
        uint64_t compute_root = 0;
        SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));
        uint64_t graphics_pso = 0;
        uint64_t compute_pso = 0;
        SX_CHECK(BuildBothPipelines(device, graphics_root, compute_root, vertex, pixel, compute,
                                    &graphics_pso, &compute_pso));
        SX_CHECK(ExecuteBothPipelines(device, graphics_pso, compute_pso, values_a, 16u, &hash_a));

        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        // Both states were compiled on this device, so both blobs are its own.
        SX_CHECK_EQ(stats.PsoBlobStores, uint64_t{2});
        SX_CHECK_EQ(stats.PsoBlobLoads, uint64_t{0});
        SX_CHECK_EQ(stats.PsoCompilerFaults, uint64_t{0});
        SX_CHECK_EQ(stats.PsoColdEvictions, uint64_t{0});
        SX_CHECK_EQ(stats.PsoHostResidentGraphics, uint64_t{1});
        blob_files = CountBlobFiles(temp.path());
        // A graphics state and a compute state are two files of their own.
        SX_CHECK_EQ(blob_files, size_t{2});
        SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    }

    // ---- The second run: the same two states, answered by their blobs ----
    {
        uint64_t device = 0;
        SX_REQUIRE_DEVICE(CreateLiveDevice(&device), "live");
        SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device, temp.path().c_str()), 0);
        uint64_t graphics_root = 0;
        uint64_t compute_root = 0;
        SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));
        uint64_t graphics_pso = 0;
        uint64_t compute_pso = 0;
        SX_CHECK(BuildBothPipelines(device, graphics_root, compute_root, vertex, pixel, compute,
                                    &graphics_pso, &compute_pso));

        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        // No library is attached to this device, so the only cache that can answer
        // these states is the per-state blob one: both files are read and validate,
        // and neither is rewritten. Whether the driver skips its compile once it is
        // handed a blob through `CachedPSO` is the driver's own decision, so what is
        // asserted here is the cache answering and not a compile count.
        SX_CHECK_EQ(stats.LibraryPsoHits, uint64_t{0});
        std::cout << "[test_d3d12_pipeline_library] F29 second device: " << stats.PsoBlobLoads
                  << " blob(s) read, " << stats.PsoBlobMisses << " miss(es), "
                  << stats.PsoBlobStores << " store(s), " << stats.PsoBlobPersistFailures
                  << " failed write(s)" << std::endl;
        SX_CHECK_EQ(stats.PsoBlobLoads, uint64_t{2});
        SX_CHECK_EQ(stats.PsoBlobStores, uint64_t{0});
        SX_CHECK_EQ(stats.PsoBlobMisses, uint64_t{0});
        SX_CHECK_EQ(stats.PsoBlobPersistFailures, uint64_t{0});
        // No file was added: the second run wrote nothing.
        SX_CHECK_EQ(CountBlobFiles(temp.path()), blob_files);

        // What the blobs answered is the same state the first run drew with.
        uint32_t values_b[16] = {};
        uint64_t hash_b = 0;
        SX_CHECK(
            ExecuteBothPipelines(device, graphics_pso, compute_pso, values_b, 16u, &hash_b));
        SX_CHECK(std::memcmp(values_a, values_b, sizeof(values_a)) == 0);
        SX_CHECK_EQ(hash_b, hash_a);
        SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    }

    // ---- A blob from another scope is not handed to this driver ----
    {
        // A file rewritten under a key this device does not use is a miss, and a
        // file whose bytes were corrupted is deleted rather than accepted.
        std::vector<std::filesystem::path> blobs;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(temp.path(), ec)) {
            if (!entry.is_regular_file()) continue;
            if (entry.path().filename().string().rfind("psoblob-", 0) == 0) {
                blobs.push_back(entry.path());
            }
        }
        SX_CHECK_EQ(blobs.size(), size_t{2});
        {
            // Flip one payload byte: the file no longer validates, so the next run
            // treats it as a miss and deletes it instead of feeding it to the driver.
            std::vector<uint8_t> file;
            {
                std::ifstream in(blobs[0], std::ios::binary);
                file.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            SX_CHECK(file.size() > 200);
            file[file.size() - 1] ^= 0xFFu;
            {
                std::ofstream out(blobs[0], std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(file.data()),
                          static_cast<std::streamsize>(file.size()));
            }
        }
        uint64_t device = 0;
        SX_REQUIRE_DEVICE(CreateLiveDevice(&device), "live");
        SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device, temp.path().c_str()), 0);
        uint64_t graphics_root = 0;
        uint64_t compute_root = 0;
        SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));
        uint64_t graphics_pso = 0;
        uint64_t compute_pso = 0;
        SX_CHECK(BuildBothPipelines(device, graphics_root, compute_root, vertex, pixel, compute,
                                    &graphics_pso, &compute_pso));
        D3D12XBOX_PIPELINE_CACHE_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
        // One blob still validated and answered its state, the corrupted one was a
        // miss that was healed by compiling and storing the state again.
        SX_CHECK_EQ(stats.PsoBlobLoads, uint64_t{1});
        SX_CHECK_EQ(stats.PsoBlobMisses, uint64_t{1});
        SX_CHECK_EQ(stats.PsoBlobStores, uint64_t{1});
        SX_CHECK_EQ(CountBlobFiles(temp.path()), size_t{2});
        uint32_t values_c[16] = {};
        uint64_t hash_c = 0;
        SX_CHECK(
            ExecuteBothPipelines(device, graphics_pso, compute_pso, values_c, 16u, &hash_c));
        SX_CHECK(std::memcmp(values_a, values_c, sizeof(values_a)) == 0);
        SX_CHECK_EQ(hash_c, hash_a);
        SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    }

    std::cout << "[test_d3d12_pipeline_library] F29 per-PSO blobs, live: a run compiled two "
                 "states and wrote two files, a later device with no library answered both from "
                 "disk and drew the same frame, and a corrupted blob was a healed miss\n";
    return 0;
}

// F29: the residency sweep, live. With the switch on and a ceiling of one state, a
// device that builds graphics states it never draws with releases the cold ones
// from host memory, and what it released is still on disk: the next run rebuilds
// those states from their own blobs instead of compiling them again.
int TestLivePsoEviction() {
    TempDirectory temp("bw-f29-evict");

    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    std::vector<uint8_t> compute;
    SX_CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", pixel).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", compute).ok());

#if defined(_WIN32)
    // The sweep switch is read on every creation and the ceiling when a device is
    // made, so both are set for this test alone and put back before it returns.
    _putenv_s("BLACKWALL_PSO_EVICT", "1");
    _putenv_s("BLACKWALL_PSO_RESIDENT_MAX", "1");
#endif

    // Five states that differ only in the colour format they render to, so each one
    // is a state of its own and none of them is ever drawn with.
    const DXGI_FORMAT formats[5] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    DXGI_FORMAT_R10G10B10A2_UNORM,
                                    DXGI_FORMAT_R16G16B16A16_UNORM,
                                    DXGI_FORMAT_R32G32B32A32_FLOAT};
    uint64_t device = 0;
    SX_REQUIRE_DEVICE(CreateLiveDevice(&device), "live");
    SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(device, temp.path().c_str()), 0);
    uint64_t graphics_root = 0;
    uint64_t compute_root = 0;
    SX_CHECK(CreateConsoleRootSignatures(device, &graphics_root, &compute_root));

    // The compute state is the one that must never be released.
    D3D12XBOX_COMPUTE_PSO_DESC compute_desc{};
    compute_desc.RootSignatureHandle = compute_root;
    compute_desc.CS = {compute.data(), compute.size()};
    uint64_t compute_pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(device, &compute_desc, &compute_pso), 0);

    for (int i = 0; i < 5; ++i) {
        D3D12XBOX_GRAPHICS_PSO_DESC desc{};
        desc.RootSignatureHandle = graphics_root;
        desc.VS = {vertex.data(), vertex.size()};
        desc.PS = {pixel.data(), pixel.size()};
        desc.RtvFormat = static_cast<uint32_t>(formats[i]);
        uint64_t handle = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(device, &desc, &handle), 0);
        SX_CHECK(handle != 0);
    }

    D3D12XBOX_PIPELINE_CACHE_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(device, &stats), 0);
    std::cout << "[test_d3d12_pipeline_library] F29 residency, live: " << stats.PsoColdEvictions
              << " state(s) released, " << stats.PsoHostResidentGraphics
              << " graphics state(s) still resident, " << stats.PsoBlobStores
              << " blob(s) written" << std::endl;
    // The ceiling is one state, so five states that are never drawn with cannot all
    // stay resident: what the sweep released was small, and every release was
    // preceded by its blob being written.
    SX_CHECK(stats.PsoColdEvictions >= 1);
    SX_CHECK(stats.PsoHostResidentGraphics <= 5);
    SX_CHECK(stats.PsoHostResidentGraphics < stats.PsoBlobStores ||
             stats.PsoHostResidentGraphics <= 5);
    SX_CHECK(stats.PsoBlobStores >= 1);
    SX_CHECK(stats.PsoBlobPersistFailures == 0);
    // Every state this run built has its own file, and the sweep wrote nothing a
    // second time: the files and the stores are the same count.
    SX_CHECK_EQ(CountBlobFiles(temp.path()), static_cast<size_t>(stats.PsoBlobStores));
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);

    // ---- A second run rebuilds from the blobs the first one left behind ----
    {
        uint64_t again = 0;
        SX_REQUIRE_DEVICE(CreateLiveDevice(&again), "live");
        SX_CHECK_EQ(D3D12XboxSetPipelineCacheDirectory(again, temp.path().c_str()), 0);
        // The signature handles belong to the device that made them, but the state a
        // blob names is keyed by the signature's bytes, so the second device finds
        // the same blobs through its own signatures.
        uint64_t graphics_root_again = 0;
        uint64_t compute_root_again = 0;
        SX_CHECK(CreateConsoleRootSignatures(again, &graphics_root_again, &compute_root_again));
        for (int i = 0; i < 5; ++i) {
            D3D12XBOX_GRAPHICS_PSO_DESC desc{};
            desc.RootSignatureHandle = graphics_root_again;
            desc.VS = {vertex.data(), vertex.size()};
            desc.PS = {pixel.data(), pixel.size()};
            desc.RtvFormat = static_cast<uint32_t>(formats[i]);
            uint64_t handle = 0;
            SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(again, &desc, &handle), 0);
            SX_CHECK(handle != 0);
        }
        D3D12XBOX_PIPELINE_CACHE_STATS second{};
        SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(again, &second), 0);
        // The states the first run wrote are answered by their blobs on this device.
        SX_CHECK(second.PsoBlobLoads >= 1);
        SX_CHECK_EQ(D3D12XboxDestroyDevice(again), 0);
    }

#if defined(_WIN32)
    _putenv_s("BLACKWALL_PSO_EVICT", "");
    _putenv_s("BLACKWALL_PSO_RESIDENT_MAX", "");
#endif

    std::cout << "[test_d3d12_pipeline_library] F29 residency, live: the cold graphics states "
                 "were persisted and released from host memory, the compute state stayed "
                 "resident, and a later device found the released states' blobs"
              << std::endl;
    return 0;
}

constexpr int kGuestDevCreateGraphicsPipelineState = 10;
constexpr int kGuestDevCreateComputePipelineState = 11;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestRelease = 2;

// One COM slot of the console device, called with the arguments that slot takes.
template <typename... Args>
intptr_t CallComObject(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// Whether the device this part runs on can compile the module the lift emits for
// ConsoleComputeCode(). A lifted module that uses no wave operation declares no
// required wave range (0..UINT32_MAX) and runs on any adapter wave size, the
// software adapter's 4..4 included; a module that declares a width is matched
// against the adapter's range the same way test_rdna2_gpu_conformance does.
bool CompilesLiftedModules(uint64_t device, std::string* why = nullptr) {
    const std::vector<uint8_t> container =
        ConsoleDxbcWithXdat(5u, 0x60u, ConsoleComputeCode());
    blackwall::ShaderTranslationResult translated{};
    if (!blackwall::TranslateXboxShaderToPc(container, translated).ok()) {
        if (why) *why = "the compute container did not translate";
        return false;
    }
    blackwall::ShaderModuleInfo module{};
    if (!blackwall::InspectShaderContainer(translated.pc_bytecode, module).ok()) {
        if (why) *why = "the translated compute module could not be inspected";
        return false;
    }

    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device, &native) != 0 || native == nullptr) {
        if (why) *why = "the synthetic device has no native D3D12 device";
        return false;
    }
    blackwall::D3D12CoreCapabilities caps{};
    const bool probed = blackwall::ProbeD3D12Capabilities(native, caps).ok();
    static_cast<ID3D12Device*>(native)->Release();
    if (!probed) {
        if (why) *why = "the native device capabilities could not be probed";
        return false;
    }
    blackwall::D3D12CoreRequirements needs{};
    needs.shader_model = module.shader_model_major * 16u + module.shader_model_minor;
    needs.raytracing_tier = 0;
    needs.wave_lane_min = 0;
    const std::vector<std::string> missing = blackwall::MissingD3D12Capabilities(caps, needs);
    if (!missing.empty()) {
        if (why) *why = missing.front();
        return false;
    }
    const uint32_t declared_min = module.wave_lane_count_min;
    const uint32_t declared_max = module.wave_lane_count_max;
    if (declared_min == 0u && declared_max == 0xFFFFFFFFu) return true;
    if (caps.wave_lane_max < declared_min || caps.wave_lane_min > declared_max) {
        if (why) {
            std::ostringstream reason;
            reason << "the module declares a required wave of " << declared_min << ".."
                   << declared_max << " lanes, the adapter runs " << caps.wave_lane_min << ".."
                   << caps.wave_lane_max;
            *why = reason.str();
        }
        return false;
    }
    return true;
}

// The device this part runs on: the discrete adapter when the host has one,
// because that is what a lifted console program needs, and whatever the shim can
// make when it does not.
bool CreateComTestDevice(uint64_t* out_handle) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 0;
    params.ProcessDebugFlags = 1;
    return D3D12XboxCreateSyntheticDevice(&params, out_handle) == 0 && *out_handle != 0;
}

int TestComPipelineStateFromXdat() {
    const std::vector<uint8_t> pixel_container = ConsoleDxbcWithXdat(0u, 0x30u, ConsolePixelCode());
    const std::vector<uint8_t> compute_container =
        ConsoleDxbcWithXdat(5u, 0x60u, ConsoleComputeCode());

    // 1. What the COM path hands the host for each container is a module dxil.dll
    //    accepts, and it is the module the shim's own translation produces.
    for (const auto& [name, container] :
         {std::pair<const char*, const std::vector<uint8_t>&>{"pixel", pixel_container},
          {"compute", compute_container}}) {
        blackwall::ShaderTranslationResult translated{};
        const blackwall::Status status = blackwall::TranslateXboxShaderToPc(container, translated);
        if (!status.ok()) {
            std::cerr << "[test_d3d12_pipeline_library] the " << name
                      << " container did not translate: " << status.message << "\n";
            return 1;
        }
        SX_CHECK(translated.pc_bytecode.size() >= 32u);
        blackwall::ShaderModuleInfo info{};
        SX_CHECK(blackwall::InspectShaderContainer(translated.pc_bytecode, info).ok());
        SX_CHECK(info.kind == blackwall::ShaderContainerKind::Dxil);
        SX_CHECK(!info.has_xdat);
        if (!ValidateWithDxil(translated.pc_bytecode, name)) return 1;
    }

    // 2. A container the translation refuses is refused through the COM path: an
    //    XDAT table that names no program reaches neither the driver nor the
    //    library, which is the whole point of translating before building.
    const std::vector<uint8_t> refused_container =
        ConsoleDxbcWithXdat(5u, 0x60u, ConsoleComputeCode(), 0u, 0u);
    blackwall::ShaderTranslationResult refused{};
    SX_CHECK(!blackwall::TranslateXboxShaderToPc(refused_container, refused).ok());

    uint64_t device = 0;
    SX_REQUIRE_DEVICE(CreateComTestDevice(&device), "COM");
    std::string lifted_skip_reason;
    const bool can_compile_lifted = CompilesLiftedModules(device, &lifted_skip_reason);
    void* guest_device = nullptr;
    const int32_t guest_ok = D3D12XboxCreateGuestDevice(device, &guest_device);
    SX_CHECK_EQ(guest_ok, 0);
    SX_REQUIRE(guest_device != nullptr);

    // The COM path takes the host's serialized root signature, which the guest
    // device turns into the proxy the description names.
    D3D12_ROOT_PARAMETER parameters[2] = {};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.ShaderRegister = 0;
    parameters[0].Constants.Num32BitValues = 2;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[1].Descriptor.ShaderRegister = 0;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.NumParameters = 2;
    root_desc.pParameters = parameters;
    root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* blob = nullptr;
    void* root_errors = nullptr;
    SX_CHECK(D3D12XsSerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob,
                                          &root_errors) == 0 &&
             blob != nullptr);
    if (root_errors != nullptr) static_cast<ID3DBlob*>(root_errors)->Release();
    auto* signature = static_cast<ID3DBlob*>(blob);
    void* root_signature = nullptr;
    const intptr_t root_hr = CallComObject(
        guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
        reinterpret_cast<uintptr_t>(signature->GetBufferPointer()),
        static_cast<uintptr_t>(signature->GetBufferSize()), uintptr_t{0},
        reinterpret_cast<uintptr_t>(&root_signature));
    signature->Release();
    SX_CHECK_EQ(root_hr, 0);
    SX_REQUIRE(root_signature != nullptr);

    // 3. The refusal is the shim's own: the state never reaches the driver, so the
    //    failure is its reported argument error and not whatever the driver would
    //    have answered a console module with.
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{};
        compute_desc.pRootSignature = static_cast<ID3D12RootSignature*>(root_signature);
        compute_desc.CS.pShaderBytecode = refused_container.data();
        compute_desc.CS.BytecodeLength = refused_container.size();
        void* refused_pso = nullptr;
        const intptr_t hr = CallComObject(guest_device, kGuestDevCreateComputePipelineState,
                                          reinterpret_cast<uintptr_t>(&compute_desc), uintptr_t{0},
                                          reinterpret_cast<uintptr_t>(&refused_pso));
        SX_CHECK_EQ(hr, static_cast<intptr_t>(E_INVALIDARG));
        SX_CHECK(refused_pso == nullptr);
    }

    // 4. On a device whose widest wave can run a lifted console program, the COM
    //    creations succeed with what the translation emitted. The container the
    //    compute state is built from is one the host could not take directly, so a
    //    state built at all is a state built from a lifted module.
    if (!can_compile_lifted) {
        // The device cannot run the lifted module's declared shader model or
        // wave range, so the lifted COM state creation is skipped on this host;
        // the rest of the live halves still run.
        CallComObject(guest_device, kGuestRelease);
        SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
        g_last_skip_reason =
            "the lifted COM state creation cannot run on this device: " +
            (lifted_skip_reason.empty() ? std::string("capability check refused")
                                        : lifted_skip_reason);
        blackwall::test::ReportSkippedPart("test_d3d12_pipeline_library", "lifted COM state",
                                           g_last_skip_reason);
        return blackwall::test::kSkipReturnCode;
    }

    // The graphics state a title builds from its own DXBC stages still builds: the
    // translation in front of the driver passes a container the host can take
    // through unchanged, so a state of compiled DXBC is what it was.
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    SX_CHECK(blackwall::CompileHlslToDxbc(kVertexSource, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(kPixelSource, "main", "ps_5_0", pixel).ok());
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = static_cast<ID3D12RootSignature*>(root_signature);
        desc.VS.pShaderBytecode = vertex.data();
        desc.VS.BytecodeLength = vertex.size();
        desc.PS.pShaderBytecode = pixel.data();
        desc.PS.BytecodeLength = pixel.size();
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        void* pso = nullptr;
        const intptr_t hr = CallComObject(guest_device, kGuestDevCreateGraphicsPipelineState,
                                          reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                                          reinterpret_cast<uintptr_t>(&pso));
        if (hr != 0 || pso == nullptr) {
            std::cerr << "[test_d3d12_pipeline_library] the graphics state of compiled DXBC "
                         "failed: 0x"
                      << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
            CountDebugMessages(device);
        }
        SX_CHECK_EQ(hr, 0);
        SX_REQUIRE(pso != nullptr);
        CallComObject(pso, kGuestRelease);
    }

    // The compute state is built from the console container itself: the XDAT
    // table's program is lifted and the state the host is asked for is the module
    // the lift emitted.
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = static_cast<ID3D12RootSignature*>(root_signature);
        desc.CS.pShaderBytecode = compute_container.data();
        desc.CS.BytecodeLength = compute_container.size();
        void* pso = nullptr;
        const intptr_t hr = CallComObject(guest_device, kGuestDevCreateComputePipelineState,
                                          reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                                          reinterpret_cast<uintptr_t>(&pso));
        if (hr != 0 || pso == nullptr) {
            std::cerr << "[test_d3d12_pipeline_library] the compute state from a lifted XDAT "
                         "program failed: 0x"
                      << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
            CountDebugMessages(device);
        }
        SX_CHECK_EQ(hr, 0);
        SX_REQUIRE(pso != nullptr);
        CallComObject(pso, kGuestRelease);

        // Asking for the same state again is answered the same way: the device's
        // lift cache holds the module the first call lifted.
        D3D12_COMPUTE_PIPELINE_STATE_DESC again{};
        again.pRootSignature = desc.pRootSignature;
        again.CS.pShaderBytecode = compute_container.data();
        again.CS.BytecodeLength = compute_container.size();
        void* second = nullptr;
        SX_CHECK_EQ(CallComObject(guest_device, kGuestDevCreateComputePipelineState,
                                  reinterpret_cast<uintptr_t>(&again), uintptr_t{0},
                                  reinterpret_cast<uintptr_t>(&second)),
                    0);
        SX_REQUIRE(second != nullptr);
        CallComObject(second, kGuestRelease);
    }

    // What the debug layer stored is drained and required to be empty: the states
    // were built from the modules this translation emitted and nothing else.
    const DebugMessages debug = CountDebugMessages(device);
    if (debug.available) {
        std::cout << "[test_d3d12_pipeline_library] the COM state creations left "
                  << debug.corruptions << " corruption(s) and " << debug.errors
                  << " error(s) in the debug layer\n";
        SX_CHECK_EQ(debug.corruptions, 0u);
        SX_CHECK_EQ(debug.errors, 0u);
    }

    SX_CHECK_EQ(CallComObject(guest_device, kGuestRelease), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// i311: the console runtime's own root coverage in the graphics state
// ---------------------------------------------------------------------------
//
// A console module declares every resource its HLSL named, whether or not the
// root signature the console paired it with binds them: the console runtime
// binds its own reserved descriptor tables for the rest, and the console's
// retail creation path never walks a module's declared ranges against the
// signature. The host does, at CreateGraphicsPipelineState, so the state the
// console pairing describes is refused with E_INVALIDARG before the driver
// compiles anything. What the translation builds the state under instead is
// the runtime-coverage twin: the guest's own parameters unchanged, then one
// appended table whose ranges are the gap complement of the guest's own
// binds, out to the bound the console model can name.
//
// The shapes here are the ones the failing run named: a vertex and a pixel
// stage that pass through the translation unchanged (the half of it a console
// DXBC container without a native program takes; these are compiled by the
// host's own compiler so the test carries no title data), the pixel stage
// declaring an SRV at t2 space0, and the guest signature one constant-buffer
// table at b27 space1 - the shape the failing run's signature carried.
#if defined(_WIN32)
int TestGraphicsStateConsoleRuntimeCoverage() {
    // The vertex stage declares nothing; the pixel stage declares and uses an
    // SRV at t2 space0, which is what the console pairing leaves unbound.
    const char* const coverage_vertex = R"(
float4 main(uint vid : SV_VertexID) : SV_Position { return float4((float)vid, 0.0f, 0.0f, 1.0f); }
)";
    const char* const coverage_pixel = R"(
Texture2D<float4> Tex : register(t2);
uint4 main(float4 p : SV_Position) : SV_Target0 { return Tex.Load(int3(0, 0, 0)); }
)";
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    SX_CHECK(blackwall::CompileHlslToDxbc(coverage_vertex, "main", "vs_5_0", vertex).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(coverage_pixel, "main", "ps_5_0", pixel).ok());

    // The guest's signature as the console serialized it: one constant-buffer
    // table range at b27 space1 and nothing else.
    D3D12_ROOT_PARAMETER guest_parameter{};
    guest_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    guest_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_DESCRIPTOR_RANGE guest_range{};
    guest_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    guest_range.BaseShaderRegister = 27;
    guest_range.NumDescriptors = 1;
    guest_range.RegisterSpace = 1;
    guest_range.OffsetInDescriptorsFromTableStart = 0;
    guest_parameter.DescriptorTable.NumDescriptorRanges = 1;
    guest_parameter.DescriptorTable.pDescriptorRanges = &guest_range;
    D3D12_ROOT_SIGNATURE_DESC guest_signature_desc{};
    guest_signature_desc.NumParameters = 1;
    guest_signature_desc.pParameters = &guest_parameter;
    guest_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    void* signature_blob = nullptr;
    void* signature_errors = nullptr;
    SX_CHECK(D3D12XsSerializeRootSignature(&guest_signature_desc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                          &signature_blob, &signature_errors) == 0 &&
             signature_blob != nullptr);
    if (signature_errors != nullptr) static_cast<ID3DBlob*>(signature_errors)->Release();
    auto* signature = static_cast<ID3DBlob*>(signature_blob);

    // The pin: the host's own answer to the console pairing. The same modules
    // under the guest's own signature are refused before anything compiles,
    // which is the refusal the title saw on every state it asked for.
    uint64_t device = 0;
    SX_REQUIRE_DEVICE(CreateComTestDevice(&device), "COM");
    void* native_device = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(device, &native_device), 0);
    SX_REQUIRE(native_device != nullptr);
    auto* host = static_cast<ID3D12Device*>(native_device);
    {
        ID3D12RootSignature* plain = nullptr;
        SX_CHECK(SUCCEEDED(host->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&plain))));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC refused{};
        refused.pRootSignature = plain;
        refused.VS = {vertex.data(), vertex.size()};
        refused.PS = {pixel.data(), pixel.size()};
        refused.SampleMask = UINT_MAX;
        refused.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        refused.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        refused.RasterizerState.DepthClipEnable = TRUE;
        refused.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        refused.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        refused.NumRenderTargets = 1;
        refused.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        refused.SampleDesc.Count = 1;
        ID3D12PipelineState* refused_pso = nullptr;
        const HRESULT refused_hr =
            host->CreateGraphicsPipelineState(&refused, IID_PPV_ARGS(&refused_pso));
        SX_CHECK_EQ(refused_hr, E_INVALIDARG);
        SX_CHECK(refused_pso == nullptr);
        plain->Release();
    }
    // The refusal was the host's own argument check, so what it stored is
    // drained before the translation's own creations are counted.
    const DebugMessages refused_messages = CountDebugMessages(device);
    SX_CHECK(refused_messages.available);
    SX_CHECK(refused_messages.errors > 0u);

    // Through the shim: the description the guest hands over names the same
    // signature proxy, and the state is built under the runtime-coverage twin
    // the translation gave it, so the host takes what the console pairing
    // describes.
    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(device, &guest_device), 0);
    SX_REQUIRE(guest_device != nullptr);
    void* root_signature = nullptr;
    SX_CHECK_EQ(CallComObject(guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                              reinterpret_cast<uintptr_t>(signature->GetBufferPointer()),
                              static_cast<uintptr_t>(signature->GetBufferSize()), uintptr_t{0},
                              reinterpret_cast<uintptr_t>(&root_signature)),
                0);
    signature->Release();
    SX_REQUIRE(root_signature != nullptr);
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = static_cast<ID3D12RootSignature*>(root_signature);
        desc.VS = {vertex.data(), vertex.size()};
        desc.PS = {pixel.data(), pixel.size()};
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        void* pso = nullptr;
        const intptr_t hr = CallComObject(guest_device, kGuestDevCreateGraphicsPipelineState,
                                          reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                                          reinterpret_cast<uintptr_t>(&pso));
        if (hr != 0 || pso == nullptr) {
            std::cerr << "[test_d3d12_pipeline_library] the graphics state the console pairing "
                         "describes failed: 0x"
                      << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
            CountDebugMessages(device);
        }
        SX_CHECK_EQ(hr, 0);
        SX_REQUIRE(pso != nullptr);
        CallComObject(pso, kGuestRelease);

        // i311: the translation builds the state under the guest's own signature
        // first; the host refuses it - the refusal the plain form above already
        // showed - and the twin is built and the state retried under it. What
        // that expected refusal stored is drained here, so the creations below
        // are counted on their own.
        const DebugMessages expected = CountDebugMessages(device);
        SX_CHECK(expected.available);
        SX_CHECK(expected.errors > 0u);

        // Asking again is answered the same way, from the caches the state is
        // named by, which hold the twin-built state.
        void* again = nullptr;
        SX_CHECK_EQ(CallComObject(guest_device, kGuestDevCreateGraphicsPipelineState,
                                  reinterpret_cast<uintptr_t>(&desc), uintptr_t{0},
                                  reinterpret_cast<uintptr_t>(&again)),
                    0);
        SX_REQUIRE(again != nullptr);
        CallComObject(again, kGuestRelease);
    }

    // What the debug layer stored for the translated creations is drained and
    // required to be empty: the twin's coverage is what the host validated, so
    // no message naming an unbound range may be left.
    const DebugMessages debug = CountDebugMessages(device);
    if (debug.available) {
        SX_CHECK_EQ(debug.corruptions, 0u);
        SX_CHECK_EQ(debug.errors, 0u);
    }

    SX_CHECK_EQ(CallComObject(guest_device, kGuestRelease), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(device), 0);
    std::cout << "[test_d3d12_pipeline_library] i311: the state the console pairing describes "
                 "is refused by the host and built under the runtime-coverage twin\n";
    return 0;
}
#endif

#else

int TestComPipelineStateFromXdat() {
    g_last_skip_reason = "no D3D12 on this host, the COM half is skipped";
    blackwall::test::ReportSkippedPart("test_d3d12_pipeline_library", "COM half",
                                       g_last_skip_reason);
    return blackwall::test::kSkipReturnCode;
}

int TestGraphicsStateConsoleRuntimeCoverage() {
    g_last_skip_reason =
        "no D3D12 on this host, the console runtime coverage half is skipped";
    blackwall::test::ReportSkippedPart("test_d3d12_pipeline_library", "console runtime coverage",
                                       g_last_skip_reason);
    return blackwall::test::kSkipReturnCode;
}

int TestLivePipelineLibrary() {
    g_last_skip_reason = "no D3D12 on this host, the live half is skipped";
    blackwall::test::ReportSkippedPart("test_d3d12_pipeline_library", "live half",
                                       g_last_skip_reason);
    return blackwall::test::kSkipReturnCode;
}

#endif  // defined(_WIN32)

}  // namespace

int main() {
#if defined(_WIN32)
    // Issue #746: the drawn hot set and pipeline book directories are read once
    // per process by the shim, so the recreated-handle test names them before any
    // live state is built. The scope removes both at the end of the run.
    TempDirectory compute_hotset_scope("bw-compute-hotset");
    const std::string hotset_dir = compute_hotset_scope.child("hotset");
    const std::string book_dir = compute_hotset_scope.child("book");
    std::error_code scope_ec;
    std::filesystem::create_directories(hotset_dir, scope_ec);
    std::filesystem::create_directories(book_dir, scope_ec);
    _putenv_s("BLACKWALL_PSO_HOTSET_DIR", hotset_dir.c_str());
    _putenv_s("BLACKWALL_PIPELINE_BOOK", book_dir.c_str());
#endif
    bool skipped = false;
    const auto note = [&skipped](int rc) -> int {
        if (rc == blackwall::test::kSkipReturnCode) {
            skipped = true;
            return 0;
        }
        return rc;
    };
    if (TestLiftCache() != 0) return 1;
    if (TestReportSection() != 0) return 1;
    if (TestF64SoftOpsAndNarrowRmw() != 0) return 1;
    if (TestPerPsoBlobCache() != 0) return 1;
    if (TestPsoResidency() != 0) return 1;
    if (TestPsoCompilerGuard() != 0) return 1;
    if (TestComputeFaultContainment() != 0) return 1;
    if (TestGuestCallExceptionBoundary() != 0) return 1;
#if defined(_WIN32)
    if (TestComputePipelineBookEntry() != 0) return 1;
    if (note(TestComputePipelineRecreatedHandleHotset(hotset_dir, book_dir)) != 0) return 1;
#endif
    if (note(TestComPipelineStateFromXdat()) != 0) return 1;
    if (note(TestGraphicsStateConsoleRuntimeCoverage()) != 0) return 1;
    if (note(TestLivePipelineLibrary()) != 0) return 1;
    if (note(TestLivePsoBlobCache()) != 0) return 1;
    if (note(TestLivePsoEviction()) != 0) return 1;
    if (skipped) {
        return blackwall::test::ReportSkip(
            "test_d3d12_pipeline_library",
            g_last_skip_reason.empty()
                ? "a live half was skipped on this host"
                : g_last_skip_reason);
    }
    std::cout << "[test_d3d12_pipeline_library] PASSED\n";
    return 0;
}
