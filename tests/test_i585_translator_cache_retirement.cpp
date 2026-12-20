// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #585 - translator-identity cache retirement and ownership hygiene.
//
// What is checked here:
//  * the translator identity value: the digest moves with the name, the core
//    lowering version and the identity schema, and two equal identities compare
//    equal;
//  * the lift key and the entry header carry the translator identity digest, so
//    the same program under two identities is two keys and two entries;
//  * translator reload: ReloadTranslator retires the in-memory entries, counts
//    them in Stats().retired_entries and Stats().identity_retirements, sweeps
//    stale disk entries carrying the old identity (counted in
//    Stats().retired_disk_entries) and leaves current and foreign files alone;
//  * a core translator version change moves the key and retires the old entry;
//  * device ownership: a cache binds to an opaque token (never a pointer), the
//    wrong token cannot release it, device teardown retires every entry, counts
//    it, drops the binding and detaches the cache so it serves nothing and
//    accepts no lift until bound again;
//  * the D3D12 backend owns its cache and retires its entries in Shutdown();
//  * concurrent lookups and lifts alongside a teardown leave no crash and
//    consistent counts;
//  * the lifted module is judged by dxil.dll when the validator is available.

#include "sx_check.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#define BLACKWALL_TEST_GETPID _getpid
#else
#include <unistd.h>
#define BLACKWALL_TEST_GETPID getpid
#endif

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/lift_cache.h"
#include "blackwall/gpu/rdna2_lifter.h"

using blackwall::D3D12Backend;
using blackwall::gpu::LiftDeviceBinding;
using blackwall::gpu::MakeTranslatorIdentity;
using blackwall::gpu::NextLiftDeviceToken;
using blackwall::gpu::TranslatorIdentity;
using blackwall::gpu::TranslatorIdentityDigest;
using blackwall::rdna2::CurrentTranslatorIdentity;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::LiftCache;
using blackwall::rdna2::LiftCacheEntryHeader;
using blackwall::rdna2::LiftCacheStats;
using blackwall::rdna2::LiftKey;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::MakeLiftKeyForIdentity;
using blackwall::rdna2::NativeProgram;

namespace {

void PushU32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        bytes.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

// A minimal compute program the lifter accepts: a move of an inline zero and an
// end. The VGPR count and the source scalar make each instance distinct.
NativeProgram SimpleProgram(uint32_t vgprs) {
    NativeProgram program{};
    program.stage = HwStage::Cs;
    program.wave64 = false;
    program.threads = {32u, 1u, 1u};
    program.vgprs = static_cast<uint8_t>(vgprs & 0xFFu);
    program.sgprs = 16;
    PushU32(program.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 128u);
    PushU32(program.code, (0x17Fu << 23) | (1u << 16));
    return program;
}

// A per-process unique scratch directory: two runs of this test on one host
// (two worktrees or a shared CI host) must never delete each other's files.
std::filesystem::path FreshDir(const char* name) {
    static int invocation = 0;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        (std::string(name) + "-" + std::to_string(BLACKWALL_TEST_GETPID()) + "-" +
         std::to_string(invocation++));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);
    return dir;
}

bool ReadHeader(const std::filesystem::path& path, LiftCacheEntryHeader* header) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.read(reinterpret_cast<char*>(header), static_cast<std::streamsize>(sizeof(*header)));
    return in.gcount() == static_cast<std::streamsize>(sizeof(*header));
}

bool ValidateIfAvailable(const std::vector<uint8_t>& module) {
    const blackwall::dxil::DxilValidationResult result =
        blackwall::dxil::ValidateDxbcContainer(module);
    if (!result.available) {
        std::printf("[test_i585_translator_cache_retirement] dxil.dll not available: %s\n",
                    result.error.c_str());
        return true;
    }
    if (!result.passed) {
        std::fprintf(stderr, "[test_i585_translator_cache_retirement] dxil.dll refused: %s\n",
                     result.error.c_str());
        return false;
    }
    return true;
}

void TestIdentityValue() {
    const TranslatorIdentity current = CurrentTranslatorIdentity();
    SX_REQUIRE(current.name == std::string(blackwall::gpu::kLiftTranslatorName));
    SX_REQUIRE(current.core_version != 0);
    SX_REQUIRE(current.digest == TranslatorIdentityDigest(current.name, current.core_version));
    SX_REQUIRE(current == CurrentTranslatorIdentity());

    // The digest moves with each field it folds.
    SX_REQUIRE(TranslatorIdentityDigest(current.name, current.core_version + 1u) != current.digest);
    SX_REQUIRE(TranslatorIdentityDigest(current.name + ".other", current.core_version) !=
               current.digest);
    const TranslatorIdentity renamed = MakeTranslatorIdentity("other.translator", 1u);
    const TranslatorIdentity renumbered = MakeTranslatorIdentity("other.translator", 2u);
    SX_REQUIRE(renamed.digest != renumbered.digest);
    SX_REQUIRE(renamed != renumbered);
    SX_REQUIRE(!(renamed == renumbered));
    SX_REQUIRE(MakeTranslatorIdentity("other.translator", 1u) == renamed);

    // Device tokens are opaque positive counters, never zero.
    const uint64_t first = NextLiftDeviceToken();
    const uint64_t second = NextLiftDeviceToken();
    SX_REQUIRE(first != 0);
    SX_REQUIRE(second != 0);
    SX_REQUIRE(first != second);

    // The binding refuses token 0, keeps one token at a time and refuses a
    // release with the wrong token.
    LiftDeviceBinding binding;
    SX_REQUIRE(!binding.bound());
    SX_REQUIRE(!binding.Bind(0));
    SX_REQUIRE(binding.Bind(first));
    SX_REQUIRE(binding.bound());
    SX_REQUIRE(binding.token() == first);
    SX_REQUIRE(binding.Bind(first));
    SX_REQUIRE(!binding.Bind(second));
    SX_REQUIRE(!binding.Release(second));
    SX_REQUIRE(binding.bound());
    SX_REQUIRE(binding.Release(first));
    SX_REQUIRE(!binding.bound());
    SX_REQUIRE(binding.token() == 0);
}

void TestKeyCarriesIdentity() {
    const NativeProgram program = SimpleProgram(16u);
    const LiftOptions options{};
    const TranslatorIdentity identity_a = MakeTranslatorIdentity("blackwall.rdna2.dxil.lifter", 7u);
    const TranslatorIdentity identity_b = MakeTranslatorIdentity("blackwall.rdna2.dxil.lifter", 8u);

    const LiftKey key_a = MakeLiftKeyForIdentity(program, options, 0, identity_a);
    const LiftKey key_b = MakeLiftKeyForIdentity(program, options, 0, identity_b);
    const LiftKey key_same = MakeLiftKeyForIdentity(program, options, 0, identity_a);
    SX_REQUIRE(key_a == key_same);
    SX_REQUIRE(key_a.translator_digest == identity_a.digest);
    SX_REQUIRE(key_b.translator_digest == identity_b.digest);
    SX_REQUIRE(key_a.translator_digest != key_b.translator_digest);
    SX_REQUIRE(key_a.combined != key_b.combined);
    // The default key uses the build's own identity.
    SX_REQUIRE(MakeLiftKey(program, options, 0).translator_digest ==
               CurrentTranslatorIdentity().digest);
}

void TestIdentityChangeRetiresEntries() {
    const std::filesystem::path dir = FreshDir("blackwall_i585_identity");
    const NativeProgram program = SimpleProgram(16u);
    const LiftOptions options{};
    const TranslatorIdentity identity_a = MakeTranslatorIdentity("blackwall.rdna2.dxil.lifter", 7u);
    const TranslatorIdentity identity_b = MakeTranslatorIdentity("blackwall.rdna2.dxil.lifter", 8u);

    LiftCache cache(dir.string(), identity_a);
    std::vector<uint8_t> module_a;
    SX_REQUIRE(cache.Lift(program, options, module_a).ok());
    SX_REQUIRE(!module_a.empty());
    SX_REQUIRE(cache.MemoryEntries() == 1u);
    SX_REQUIRE(cache.Stats().writes == 1u);
    SX_REQUIRE(cache.Identity() == identity_a);

    const LiftKey key_a = MakeLiftKeyForIdentity(program, options, 0, identity_a);
    const std::string path_a = cache.EntryPath(key_a);
    SX_REQUIRE(!path_a.empty());
    SX_REQUIRE(std::filesystem::exists(path_a));
    {
        LiftCacheEntryHeader header{};
        SX_REQUIRE(ReadHeader(path_a, &header));
        SX_REQUIRE(header.translator_digest == identity_a.digest);
        SX_REQUIRE(header.key == key_a.combined);
    }

    // A foreign file beside the entries is never swept.
    const std::filesystem::path foreign = dir / "notes.txt";
    {
        std::ofstream out(foreign, std::ios::binary | std::ios::trunc);
        SX_REQUIRE(static_cast<bool>(out));
        out << "not a cache entry\n";
        out.flush();
        SX_REQUIRE(static_cast<bool>(out));
    }

    // Same identity reload retires nothing.
    SX_REQUIRE(cache.ReloadTranslator(identity_a) == 0u);
    SX_REQUIRE(cache.MemoryEntries() == 1u);
    SX_REQUIRE(cache.Stats().identity_retirements == 0u);

    // A changed identity retires the in-memory entry and sweeps the old disk
    // entry, both counted.
    const uint64_t retired = cache.ReloadTranslator(identity_b);
    SX_REQUIRE(retired == 2u);
    SX_REQUIRE(cache.MemoryEntries() == 0u);
    SX_REQUIRE(cache.Identity() == identity_b);
    {
        const LiftCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.retired_entries == 2u);
        SX_REQUIRE(stats.retired_disk_entries == 1u);
        SX_REQUIRE(stats.identity_retirements == 1u);
    }
    SX_REQUIRE(!std::filesystem::exists(path_a));
    SX_REQUIRE(std::filesystem::exists(foreign));

    // A key of the old identity is a miss, never served.
    std::vector<uint8_t> out;
    SX_REQUIRE(!cache.Lookup(key_a, out));

    // The next lift under the new identity writes its own entry.
    std::vector<uint8_t> module_b;
    SX_REQUIRE(cache.Lift(program, options, module_b).ok());
    SX_REQUIRE(cache.Stats().misses == 2u);
    SX_REQUIRE(cache.Stats().writes == 2u);
    const LiftKey key_b = MakeLiftKeyForIdentity(program, options, 0, identity_b);
    const std::string path_b = cache.EntryPath(key_b);
    SX_REQUIRE(path_a != path_b);
    SX_REQUIRE(std::filesystem::exists(path_b));
    {
        LiftCacheEntryHeader header{};
        SX_REQUIRE(ReadHeader(path_b, &header));
        SX_REQUIRE(header.translator_digest == identity_b.digest);
    }
    SX_REQUIRE(ValidateIfAvailable(module_a));
    SX_REQUIRE(ValidateIfAvailable(module_b));

    // A warm-up over the directory keeps the current identity entry and
    // retires a valid entry written under another identity.
    std::filesystem::path stale_path;
    {
        LiftCache stale_writer(dir.string(), identity_a);
        std::vector<uint8_t> stale_module;
        SX_REQUIRE(stale_writer.Lift(SimpleProgram(48u), options, stale_module).ok());
        stale_path = stale_writer.EntryPath(
            MakeLiftKeyForIdentity(SimpleProgram(48u), options, 0, identity_a));
        SX_REQUIRE(std::filesystem::exists(stale_path));
        SX_REQUIRE(stale_path != path_b);
    }
    {
        LiftCache warming(dir.string(), identity_b);
        const uint32_t loaded = warming.WarmUpFromDisk();
        SX_REQUIRE(loaded == 1u);
        SX_REQUIRE(warming.Stats().retired_entries == 1u);
        SX_REQUIRE(warming.Stats().retired_disk_entries == 1u);
        SX_REQUIRE(!std::filesystem::exists(stale_path));
        SX_REQUIRE(std::filesystem::exists(path_b));
        SX_REQUIRE(std::filesystem::exists(foreign));
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void TestDeviceOwnershipAndTeardown() {
    const NativeProgram program = SimpleProgram(24u);
    const LiftOptions options{};

    {
        // A memory-only cache, so a teardown provably leaves nothing behind.
        LiftCache cache;
        SX_REQUIRE(!cache.HasBoundDevice());
        SX_REQUIRE(cache.BoundDeviceToken() == 0u);
        const uint64_t token = NextLiftDeviceToken();
        SX_REQUIRE(cache.BindDevice(token));
        SX_REQUIRE(cache.HasBoundDevice());
        SX_REQUIRE(cache.BoundDeviceToken() == token);
        SX_REQUIRE(cache.BindDevice(token));  // same token is a no-op
        SX_REQUIRE(!cache.BindDevice(token + 1000u));

        std::vector<uint8_t> first;
        SX_REQUIRE(cache.Lift(program, options, first).ok());
        SX_REQUIRE(cache.MemoryEntries() == 1u);

        // Device teardown retires every in-memory entry, counts it, drops the
        // binding and detaches the cache.
        cache.RetireForDeviceTeardown();
        SX_REQUIRE(cache.IsDetached());
        SX_REQUIRE(!cache.HasBoundDevice());
        SX_REQUIRE(cache.BoundDeviceToken() == 0u);
        SX_REQUIRE(cache.MemoryEntries() == 0u);
        SX_REQUIRE(cache.Stats().device_teardowns == 1u);
        SX_REQUIRE(cache.Stats().retired_entries == 1u);

        // A second teardown is a no-op.
        cache.RetireForDeviceTeardown();
        SX_REQUIRE(cache.Stats().device_teardowns == 1u);
        SX_REQUIRE(cache.Stats().retired_entries == 1u);

        // A detached cache serves nothing and accepts no lift.
        std::vector<uint8_t> out;
        SX_REQUIRE(!cache.Lookup(MakeLiftKey(program, options, 0), out));
        const blackwall::Status st = cache.Lift(program, options, out);
        SX_REQUIRE(!st.ok());
        SX_REQUIRE(out.empty());

        // Binding a new device token reattaches the cache; its entries are
        // gone, so the next lift is a fresh miss and writes again.
        const uint64_t next_token = NextLiftDeviceToken();
        SX_REQUIRE(next_token != token);
        SX_REQUIRE(cache.BindDevice(next_token));
        SX_REQUIRE(!cache.IsDetached());
        SX_REQUIRE(cache.Lift(program, options, out).ok());
        SX_REQUIRE(cache.MemoryEntries() == 1u);
        SX_REQUIRE(cache.Stats().misses == 2u);
    }

    // The D3D12 backend owns its cache and retires it in Shutdown().
    {
        D3D12Backend backend;
        SX_REQUIRE(backend.LiftCacheIfCreated() == nullptr);
        LiftCache& cache = backend.LiftCache();
        SX_REQUIRE(backend.LiftCacheIfCreated() == &cache);
        SX_REQUIRE(cache.HasBoundDevice());
        SX_REQUIRE(cache.BoundDeviceToken() != 0u);
        std::vector<uint8_t> module;
        SX_REQUIRE(cache.Lift(program, options, module).ok());
        SX_REQUIRE(cache.MemoryEntries() == 1u);
        backend.Shutdown();
        SX_REQUIRE(backend.LiftCacheIfCreated() == nullptr);
        SX_REQUIRE(backend.RetiredLiftEntriesOnTeardown() == 1u);
    }
}

void TestConcurrentLookupAndTeardown() {
    const LiftOptions options{};
    const NativeProgram anchor = SimpleProgram(16u);

    // Concurrent lookups: one entry warmed and read by several threads at once
    // must answer every lookup as a hit with no lift behind it.
    {
        const std::filesystem::path lookup_dir = FreshDir("blackwall_i585_lookup");
        LiftCache cache(lookup_dir.string());
        SX_REQUIRE(cache.BindDevice(NextLiftDeviceToken()));
        std::vector<uint8_t> warm;
        SX_REQUIRE(cache.Lift(anchor, options, warm).ok());
        const LiftKey key = MakeLiftKey(anchor, options, 0);
        std::atomic<int> failures{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&cache, &key, &failures]() {
                for (int i = 0; i < 200; ++i) {
                    std::vector<uint8_t> out;
                    if (!cache.Lookup(key, out) || out.empty()) ++failures;
                }
            });
        }
        for (std::thread& thread : readers) thread.join();
        SX_REQUIRE(failures.load() == 0);
        SX_REQUIRE(cache.Stats().hits == 800u);
        SX_REQUIRE(cache.MemoryEntries() == 1u);
        cache.RetireForDeviceTeardown();
        SX_REQUIRE(cache.Stats().retired_entries == 1u);
        std::error_code ec;
        std::filesystem::remove_all(lookup_dir, ec);
    }

    // Concurrent lifts and a teardown in the middle: no crash, and every entry
    // that was stored before the teardown is retired and counted.
    {
        const std::filesystem::path teardown_dir = FreshDir("blackwall_i585_teardown");
        LiftCache cache(teardown_dir.string());
        SX_REQUIRE(cache.BindDevice(NextLiftDeviceToken()));
        std::vector<uint8_t> warm;
        SX_REQUIRE(cache.Lift(anchor, options, warm).ok());
        SX_REQUIRE(cache.MemoryEntries() == 1u);
        std::atomic<int> failures{0};
        std::vector<std::thread> lifters;
        for (int t = 0; t < 4; ++t) {
            lifters.emplace_back([&cache, &options, &failures, t]() {
                for (uint32_t i = 0; i < 24u; ++i) {
                    const NativeProgram program = SimpleProgram(16u + static_cast<uint32_t>(t * 24) + i);
                    std::vector<uint8_t> module;
                    const blackwall::Status st = cache.Lift(program, options, module);
                    if (st.ok()) {
                        if (module.empty()) ++failures;
                    } else {
                        // A detached cache refuses every lift after teardown.
                        if (!cache.IsDetached()) ++failures;
                    }
                }
            });
        }
        cache.RetireForDeviceTeardown();
        for (std::thread& thread : lifters) thread.join();
        SX_REQUIRE(failures.load() == 0);
        SX_REQUIRE(cache.IsDetached());
        SX_REQUIRE(cache.MemoryEntries() == 0u);
        SX_REQUIRE(cache.Stats().device_teardowns == 1u);
        // The warmed entry plus any entry stored before the teardown was
        // retired and counted, and no entry survived it.
        SX_REQUIRE(cache.Stats().retired_entries >= 1u);
        std::vector<uint8_t> out;
        SX_REQUIRE(!cache.Lookup(MakeLiftKey(anchor, options, 0), out));
        std::error_code ec;
        std::filesystem::remove_all(teardown_dir, ec);
    }
}

// Issue #565: lifts of the same key share one translation. Eight threads ask a
// memory-only cache for the same program at once; one lift runs and the other
// seven answer from the entry it stored, whichever way the threads interleave
// (a caller that arrives during the lift waits for it, one that arrives after
// hits the memory entry). Before the single flight each concurrent caller
// lifted the program itself and counted its own miss.
void TestConcurrentSameKeyLiftsShareOneLift() {
    const NativeProgram program = SimpleProgram(28u);
    const LiftOptions options{};
    LiftCache cache;
    SX_REQUIRE(cache.BindDevice(NextLiftDeviceToken()));
    constexpr int kCallers = 8;
    std::atomic<int> ready{0};
    std::atomic<int> failures{0};
    std::vector<std::vector<uint8_t>> modules(kCallers);
    std::vector<std::thread> callers;
    for (int t = 0; t < kCallers; ++t) {
        callers.emplace_back([&cache, &program, &options, &ready, &failures, &modules, t]() {
            ++ready;
            while (ready.load() < kCallers) std::this_thread::yield();
            const blackwall::Status st = cache.Lift(program, options, modules[t]);
            if (!st.ok() || modules[t].empty()) ++failures;
        });
    }
    for (std::thread& caller : callers) caller.join();
    SX_REQUIRE(failures.load() == 0);
    for (int t = 1; t < kCallers; ++t) {
        SX_REQUIRE(modules[t] == modules[0]);
    }
    SX_REQUIRE(cache.Stats().misses == 1u);
    SX_REQUIRE(cache.Stats().hits == static_cast<uint64_t>(kCallers - 1));
    SX_REQUIRE(cache.MemoryEntries() == 1u);
}

}  // namespace

int main() {
    TestIdentityValue();
    TestKeyCarriesIdentity();
    TestIdentityChangeRetiresEntries();
    TestDeviceOwnershipAndTeardown();
    TestConcurrentLookupAndTeardown();
    TestConcurrentSameKeyLiftsShareOneLift();
    std::printf("[test_i585_translator_cache_retirement] translator identity, retirement and ownership: ok\n");
    return 0;
}
