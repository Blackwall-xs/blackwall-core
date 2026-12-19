// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #753: the faulted-pipeline store beside the warm manifest.
//
// Device-free: the store is driven directly with a temporary file and the pool
// with synthetic compile functions. The scripted sequence proves the switch,
// the warm identity digest, the file round trip, the cap and oldest eviction,
// torn, truncated, checksum-failed and over-cap files refused and counted, a
// changed identity dropping the list, a faulted key answered bad at Await with
// no compile on the next run instance, a clean pipeline never added, and the
// loaded, skipped and written counters.

// std::getenv reads the original switch values the test restores; MSVC marks it
// deprecated without this, which this test's warning policy turns into an error.
#define _CRT_SECURE_NO_WARNINGS

#include "sx_check.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#define BLACKWALL_TEST_GETPID _getpid
#else
#include <unistd.h>
#define BLACKWALL_TEST_GETPID getpid
#endif

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/warm_manifest.h"

using namespace blackwall;
using namespace blackwall::gpu;

namespace {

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

void SetEnvironment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

struct SavedEnvironment {
    std::string name;
    bool had = false;
    std::string value;

    explicit SavedEnvironment(const char* env_name) : name(env_name) {
        const char* current = std::getenv(env_name);
        if (current != nullptr) {
            had = true;
            value = current;
        }
    }
    ~SavedEnvironment() { Restore(); }
    SavedEnvironment(const SavedEnvironment&) = delete;
    SavedEnvironment& operator=(const SavedEnvironment&) = delete;

    void Restore() {
        if (had) {
            SetEnvironment(name.c_str(), value.c_str());
        } else {
            SetEnvironment(name.c_str(), nullptr);
        }
    }
};

std::string ReadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void WriteText(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(static_cast<bool>(out));
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    SX_REQUIRE(static_cast<bool>(out));
}

void TheSwitchAndTheWarmIdentity() {
    SX_REQUIRE(!PipelineFaultedListArmedFromValue(nullptr));
    SX_REQUIRE(!PipelineFaultedListArmedFromValue(""));
    SX_REQUIRE(!PipelineFaultedListArmedFromValue("0"));
    SX_REQUIRE(!PipelineFaultedListArmedFromValue("true"));
    SX_REQUIRE(!PipelineFaultedListArmedFromValue(" 1"));
    SX_REQUIRE(!PipelineFaultedListArmedFromValue("01"));
    SX_REQUIRE(PipelineFaultedListArmedFromValue("1"));

    TempDirectory temp("bw-pipeline-faulted-path");
    SX_REQUIRE(std::filesystem::path(WarmCacheFaultedListPath(temp.path())) ==
               std::filesystem::path(temp.path()) /
                   std::string(kPipelineFaultedListFileName));
    SX_REQUIRE(WarmCacheFaultedListPath("").empty());

    // The identity is stable over the same switches, moves when a
    // cache-affecting switch changes, and stays put for a runtime-only one.
    SavedEnvironment host_wave("BLACKWALL_HOST_WAVE");
    SavedEnvironment workers("BLACKWALL_PIPELINE_WORKERS");
    SetEnvironment("BLACKWALL_HOST_WAVE", nullptr);
    SetEnvironment("BLACKWALL_PIPELINE_WORKERS", nullptr);
    const uint64_t base = WarmCacheIdentity();
    SX_REQUIRE(WarmCacheIdentity() == base);
    SetEnvironment("BLACKWALL_PIPELINE_WORKERS", "3");
    SX_REQUIRE(WarmCacheIdentity() == base);
    SetEnvironment("BLACKWALL_HOST_WAVE", "32");
    SX_REQUIRE(WarmCacheIdentity() != base);
    SetEnvironment("BLACKWALL_HOST_WAVE", nullptr);
    SetEnvironment("BLACKWALL_PIPELINE_WORKERS", nullptr);
    SX_REQUIRE(WarmCacheIdentity() == base);
}

void TheStoreRoundTripsAndCaps() {
    TempDirectory temp("bw-pipeline-faulted-store");
    const std::string path = WarmCacheFaultedListPath(temp.path());
    constexpr uint64_t kIdentity = 0x123456789abcdef0ull;
    constexpr uint64_t kOldest = 0x10ull;
    constexpr uint64_t kSecond = 0x20ull;
    constexpr uint64_t kFourth = 0x40ull;
    constexpr uint64_t kNewest = 0x50ull;

    FaultedPipelineStore store(path, kIdentity, 4);
    SX_REQUIRE(store.armed());
    SX_REQUIRE(store.path() == path);
    SX_REQUIRE(store.identity() == kIdentity);
    SX_REQUIRE(store.cap() == 4u);
    SX_REQUIRE(store.Add(kOldest));
    PipelineFaultedListStats stats = store.Stats();
    SX_REQUIRE(stats.loaded == 0u);
    SX_REQUIRE(stats.skipped == 0u);
    SX_REQUIRE(stats.written == 1u);
    // A second add of the same key changes nothing and writes nothing.
    SX_REQUIRE(!store.Add(kOldest));
    SX_REQUIRE(store.Stats().written == 1u);
    SX_REQUIRE(store.Add(kSecond));
    SX_REQUIRE(store.Stats().written == 2u);
    SX_REQUIRE(store.Contains(kOldest));
    SX_REQUIRE(store.Contains(kSecond));
    SX_REQUIRE(store.Keys().size() == 2u);

    FaultedPipelineStore reread(path, kIdentity, 4);
    SX_REQUIRE(reread.Load());
    stats = reread.Stats();
    SX_REQUIRE(stats.loaded == 2u);
    SX_REQUIRE(stats.skipped == 0u);
    SX_REQUIRE(stats.written == 0u);
    SX_REQUIRE(reread.Contains(kOldest));
    SX_REQUIRE(reread.Contains(kSecond));
    SX_REQUIRE(reread.Keys().size() == 2u);
    SX_REQUIRE(!reread.Contains(0x99ull));

    // Fill to the cap, then one more key evicts the oldest and the file never
    // holds more than the cap.
    SX_REQUIRE(store.Add(0x30ull));
    SX_REQUIRE(store.Add(kFourth));
    SX_REQUIRE(store.Keys().size() == 4u);
    SX_REQUIRE(store.Stats().evicted == 0u);
    SX_REQUIRE(store.Add(kNewest));
    SX_REQUIRE(store.Keys().size() == 4u);
    SX_REQUIRE(store.Stats().evicted == 1u);
    SX_REQUIRE(!store.Contains(kOldest));
    SX_REQUIRE(store.Contains(kNewest));

    FaultedPipelineStore capped(path, kIdentity, 4);
    SX_REQUIRE(capped.Load());
    SX_REQUIRE(capped.Stats().loaded == 4u);
    SX_REQUIRE(capped.Keys().size() == 4u);
    SX_REQUIRE(!capped.Contains(kOldest));
    SX_REQUIRE(capped.Contains(kNewest));
    const std::string text = ReadText(path);
    size_t newlines = 0;
    for (char c : text) {
        if (c == '\n') ++newlines;
    }
    // Header, identity, entries, at most four keys, checksum.
    SX_REQUIRE(newlines <= 4u + 4u);
}

void RefusedFilesAreCountedAndTrustedNothing() {
    TempDirectory temp("bw-pipeline-faulted-refused");
    const std::string path = WarmCacheFaultedListPath(temp.path());
    constexpr uint64_t kIdentity = 0x2222ull;
    FaultedPipelineStore seed(path, kIdentity, 4);
    SX_REQUIRE(seed.Add(0xaaull));
    SX_REQUIRE(seed.Add(0xbbull));
    const std::string valid = ReadText(path);
    SX_REQUIRE(!valid.empty());

    // Truncated: the tail is cut off.
    WriteText(path, valid.substr(0, valid.size() / 2));
    {
        FaultedPipelineStore refused(path, kIdentity, 4);
        SX_REQUIRE(!refused.Load());
        SX_REQUIRE(refused.Stats().skipped == 1u);
        SX_REQUIRE(refused.Stats().loaded == 0u);
        SX_REQUIRE(refused.Keys().empty());
    }

    // A single checksum digit flipped.
    std::string bad_checksum = valid;
    const size_t checksum_at = bad_checksum.rfind("checksum ");
    SX_REQUIRE(checksum_at != std::string::npos);
    bad_checksum[checksum_at + 9] =
        bad_checksum[checksum_at + 9] == '0' ? '1' : '0';
    WriteText(path, bad_checksum);
    {
        FaultedPipelineStore refused(path, kIdentity, 4);
        SX_REQUIRE(!refused.Load());
        SX_REQUIRE(refused.Stats().skipped == 1u);
        SX_REQUIRE(refused.Keys().empty());
    }

    // A corrupted header.
    std::string bad_header = valid;
    bad_header[0] = 'X';
    WriteText(path, bad_header);
    {
        FaultedPipelineStore refused(path, kIdentity, 4);
        SX_REQUIRE(!refused.Load());
        SX_REQUIRE(refused.Stats().skipped == 1u);
        SX_REQUIRE(refused.Keys().empty());
    }

    // A valid file with five keys read by a store capped at four entries.
    FaultedPipelineStore big(path, kIdentity, 8);
    SX_REQUIRE(big.Add(0x1ull));
    SX_REQUIRE(big.Add(0x2ull));
    SX_REQUIRE(big.Add(0x3ull));
    SX_REQUIRE(big.Add(0x4ull));
    SX_REQUIRE(big.Add(0x5ull));
    {
        FaultedPipelineStore refused(path, kIdentity, 4);
        SX_REQUIRE(!refused.Load());
        SX_REQUIRE(refused.Stats().skipped == 1u);
        SX_REQUIRE(refused.Stats().loaded == 0u);
        SX_REQUIRE(refused.Keys().empty());
    }

    // A file larger than the cap could ever produce.
    WriteText(path, valid + std::string(4096, 'x'));
    {
        FaultedPipelineStore refused(path, kIdentity, 4);
        SX_REQUIRE(!refused.Load());
        SX_REQUIRE(refused.Stats().skipped == 1u);
        SX_REQUIRE(refused.Keys().empty());
    }

    // An absent file is neither loaded nor counted as skipped.
    std::error_code ec;
    std::filesystem::remove(path, ec);
    SX_REQUIRE(!std::filesystem::exists(path));
    {
        FaultedPipelineStore absent(path, kIdentity, 4);
        SX_REQUIRE(!absent.Load());
        SX_REQUIRE(absent.Stats().loaded == 0u);
        SX_REQUIRE(absent.Stats().skipped == 0u);
        SX_REQUIRE(absent.Keys().empty());
    }
}

void ChangedIdentityDropsTheList() {
    TempDirectory temp("bw-pipeline-faulted-identity");
    const std::string path = WarmCacheFaultedListPath(temp.path());
    constexpr uint64_t kOldIdentity = 0x1111ull;
    constexpr uint64_t kNewIdentity = 0x2222ull;
    FaultedPipelineStore old_store(path, kOldIdentity, 4);
    SX_REQUIRE(old_store.Add(0xaaull));
    SX_REQUIRE(old_store.Add(0xbbull));

    FaultedPipelineStore changed(path, kNewIdentity, 4);
    SX_REQUIRE(!changed.Load());
    SX_REQUIRE(changed.Stats().skipped == 1u);
    SX_REQUIRE(changed.Stats().loaded == 0u);
    SX_REQUIRE(changed.Keys().empty());
    SX_REQUIRE(!changed.Contains(0xaaull));

    // The next write stamps the new identity and replaces the stale list.
    SX_REQUIRE(changed.Add(0xccull));
    FaultedPipelineStore fresh(path, kNewIdentity, 4);
    SX_REQUIRE(fresh.Load());
    SX_REQUIRE(fresh.Stats().loaded == 1u);
    SX_REQUIRE(fresh.Contains(0xccull));
    SX_REQUIRE(!fresh.Contains(0xaaull));
    SX_REQUIRE(!fresh.Contains(0xbbull));
}

void ThePoolRemembersFaultedKeysAcrossRuns() {
    SavedEnvironment switch_env("BLACKWALL_PIPELINE_FAULTED_LIST");
    SavedEnvironment book_env("BLACKWALL_PIPELINE_BOOK");
    SavedEnvironment host_wave("BLACKWALL_HOST_WAVE");
    SetEnvironment("BLACKWALL_HOST_WAVE", nullptr);
    SetEnvironment("BLACKWALL_PIPELINE_FAULTED_LIST", "1");

    TempDirectory temp("bw-pipeline-faulted-pool");
    SetEnvironment("BLACKWALL_PIPELINE_BOOK", temp.path().c_str());
    const std::string path = WarmCacheFaultedListPath(temp.path());
    constexpr uint64_t kFaulted = 0xf00dull;
    constexpr uint64_t kClean = 0xcafeull;
    constexpr uint64_t kSecondFault = 0xbeefull;
    const uint64_t base_identity = WarmCacheIdentity();

    // First run: a contained compile fault is remembered and written; a clean
    // pipeline is not added.
    {
        std::atomic<int> calls{0};
        PipelineWorkerPool first(1, 100);
        PipelineFaultedListStats stats = first.FaultedListStats();
        SX_REQUIRE(stats.loaded == 0u);
        SX_REQUIRE(stats.skipped == 0u);
        SX_REQUIRE(stats.written == 0u);
        SX_REQUIRE(first.Submit(kFaulted, [&calls]() {
            calls.fetch_add(1, std::memory_order_relaxed);
            return Status::Error(StatusCode::DeviceError, "synthetic contained compile fault");
        }));
        SX_REQUIRE(first.Await(kFaulted).outcome == PipelineWait::kBad);
        first.Drain();
        SX_REQUIRE(calls.load() == 1);
        SX_REQUIRE(first.IsBad(kFaulted));
        stats = first.FaultedListStats();
        SX_REQUIRE(stats.loaded == 0u);
        SX_REQUIRE(stats.skipped == 0u);
        SX_REQUIRE(stats.written == 1u);
        const PipelinePoolStats pool_stats = first.Stats();
        SX_REQUIRE(pool_stats.faulted_loaded == 0u);
        SX_REQUIRE(pool_stats.faulted_skipped == 0u);
        SX_REQUIRE(pool_stats.faulted_written == 1u);
        SX_REQUIRE(std::filesystem::exists(path));

        SX_REQUIRE(first.Submit(kClean, [&calls]() {
            calls.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        }));
        SX_REQUIRE(first.Await(kClean).outcome == PipelineWait::kReady);
        first.Drain();
        SX_REQUIRE(!first.IsBad(kClean));
        SX_REQUIRE(first.FaultedListStats().written == 1u);

        FaultedPipelineStore check(path, base_identity);
        SX_REQUIRE(check.Load());
        SX_REQUIRE(check.Contains(kFaulted));
        SX_REQUIRE(!check.Contains(kClean));
    }

    // Second run instance: the loaded key is bad at construction and at wait
    // with zero compile calls; the clean pipeline still compiles and adds
    // nothing.
    {
        std::atomic<int> calls{0};
        PipelineWorkerPool second(1, 100);
        PipelineFaultedListStats stats = second.FaultedListStats();
        SX_REQUIRE(stats.loaded == 1u);
        SX_REQUIRE(stats.skipped == 0u);
        SX_REQUIRE(stats.written == 0u);
        SX_REQUIRE(second.Stats().faulted_loaded == 1u);
        SX_REQUIRE(second.IsBad(kFaulted));
        SX_REQUIRE(!second.IsBad(kClean));
        SX_REQUIRE(second.Await(kFaulted).outcome == PipelineWait::kBad);
        SX_REQUIRE(calls.load() == 0);
        SX_REQUIRE(!second.Submit(kFaulted, [&calls]() {
            calls.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        }));
        SX_REQUIRE(calls.load() == 0);
        const Status refused = second.CompileNow(kFaulted, [&calls]() {
            calls.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        });
        SX_REQUIRE(!refused.ok());
        SX_REQUIRE(refused.code == StatusCode::UnsupportedFormat);
        SX_REQUIRE(calls.load() == 0);

        SX_REQUIRE(second.Submit(kClean, [&calls]() {
            calls.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        }));
        SX_REQUIRE(second.Await(kClean).outcome == PipelineWait::kReady);
        second.Drain();
        SX_REQUIRE(calls.load() == 1);
        SX_REQUIRE(second.FaultedListStats().written == 0u);
        SX_REQUIRE(second.FaultedListStats().loaded == 1u);
    }

    // A changed warm identity drops the list: the old key is no longer bad and
    // the refusal is counted. A new fault writes the list under the new stamp.
    SetEnvironment("BLACKWALL_HOST_WAVE", "32");
    SX_REQUIRE(WarmCacheIdentity() != base_identity);
    {
        PipelineWorkerPool third(1, 100);
        PipelineFaultedListStats stats = third.FaultedListStats();
        SX_REQUIRE(stats.loaded == 0u);
        SX_REQUIRE(stats.skipped == 1u);
        SX_REQUIRE(stats.written == 0u);
        SX_REQUIRE(!third.IsBad(kFaulted));
        SX_REQUIRE(third.Await(kFaulted).outcome == PipelineWait::kSkipped);
        third.MarkBad(kSecondFault);
        stats = third.FaultedListStats();
        SX_REQUIRE(stats.written == 1u);
        SX_REQUIRE(stats.skipped == 1u);
    }
    {
        PipelineWorkerPool fourth(1, 100);
        SX_REQUIRE(fourth.FaultedListStats().loaded == 1u);
        SX_REQUIRE(fourth.IsBad(kSecondFault));
        SX_REQUIRE(!fourth.IsBad(kFaulted));
    }

    // The switch off leaves every path unchanged: no read, no write.
    SetEnvironment("BLACKWALL_PIPELINE_FAULTED_LIST", nullptr);
    TempDirectory off_temp("bw-pipeline-faulted-off");
    SetEnvironment("BLACKWALL_PIPELINE_BOOK", off_temp.path().c_str());
    {
        PipelineWorkerPool off_pool(1, 100);
        const PipelineFaultedListStats stats = off_pool.FaultedListStats();
        SX_REQUIRE(stats.loaded == 0u);
        SX_REQUIRE(stats.skipped == 0u);
        SX_REQUIRE(stats.written == 0u);
        off_pool.MarkBad(0x1234ull);
        SX_REQUIRE(off_pool.IsBad(0x1234ull));
        SX_REQUIRE(off_pool.FaultedListStats().written == 0u);
        SX_REQUIRE(!std::filesystem::exists(WarmCacheFaultedListPath(off_temp.path())));
    }
}

// Issue #838: a device-lost failure writes nothing to the faulted store and
// records no strike, so the next run instance retries the key once; a genuine
// fault on that retry excludes it as today and writes the list.
void DeviceLostFailureIsRetriedOnceOnTheNextRun() {
    SavedEnvironment switch_env("BLACKWALL_PIPELINE_FAULTED_LIST");
    SavedEnvironment book_env("BLACKWALL_PIPELINE_BOOK");
    SavedEnvironment host_wave("BLACKWALL_HOST_WAVE");
    SetEnvironment("BLACKWALL_HOST_WAVE", nullptr);
    SetEnvironment("BLACKWALL_PIPELINE_FAULTED_LIST", "1");

    TempDirectory temp("bw-pipeline-device-lost");
    SetEnvironment("BLACKWALL_PIPELINE_BOOK", temp.path().c_str());
    const std::string path = WarmCacheFaultedListPath(temp.path());
    const uint64_t base_identity = WarmCacheIdentity();
    constexpr uint64_t kLost = 0xd10dull;
    constexpr uint64_t kFaultedOnRetry = 0xd10eull;
    constexpr uint64_t kFaulted = 0xd10full;

    // First run: two keys fail while the device is gone and one key faults
    // genuinely. Only the genuine fault is remembered and written.
    {
        std::atomic<int> calls{0};
        std::atomic<bool> device_lost{true};
        const PipelineDeviceLostQuery lost = [&device_lost]() { return device_lost.load(); };
        PipelineWorkerPool first(2, 100);
        SX_REQUIRE(first.Submit(
            kLost,
            [&calls]() {
                calls.fetch_add(1);
                return Status::Error(StatusCode::DeviceError, "synthetic device lost");
            },
            lost));
        SX_REQUIRE(first.Submit(
            kFaultedOnRetry,
            [&calls]() {
                calls.fetch_add(1);
                return Status::Error(StatusCode::DeviceError, "synthetic device lost");
            },
            lost));
        first.Drain();
        SX_REQUIRE(calls.load() == 2);
        SX_REQUIRE(!first.IsBad(kLost));
        SX_REQUIRE(!first.IsBad(kFaultedOnRetry));
        SX_REQUIRE(first.IsDeviceLostExcluded(kLost));
        SX_REQUIRE(first.IsDeviceLostExcluded(kFaultedOnRetry));
        SX_REQUIRE(first.FaultedListStats().written == 0u);
        SX_REQUIRE(!std::filesystem::exists(path));
        PipelinePoolStats stats = first.Stats();
        SX_REQUIRE(stats.device_lost_failures == 2u);
        SX_REQUIRE(stats.device_lost_excluded == 2u);
        SX_REQUIRE(stats.pipeline_faults == 0u);
        SX_REQUIRE(stats.bad_marks == 0u);
        SX_REQUIRE(stats.faulted_written == 0u);

        // A genuine pipeline fault in the same run is written as today.
        SX_REQUIRE(first.Submit(
            kFaulted,
            [&calls]() {
                calls.fetch_add(1);
                return Status::Error(StatusCode::ShaderError, "synthetic pipeline fault");
            },
            []() { return false; }));
        SX_REQUIRE(first.Await(kFaulted).outcome == PipelineWait::kBad);
        first.Drain();
        SX_REQUIRE(first.IsBad(kFaulted));
        SX_REQUIRE(first.FaultedListStats().written == 1u);
        FaultedPipelineStore check(path, base_identity);
        SX_REQUIRE(check.Load());
        SX_REQUIRE(check.Contains(kFaulted));
        SX_REQUIRE(!check.Contains(kLost));
        SX_REQUIRE(!check.Contains(kFaultedOnRetry));
    }

    // Second run under the same warm identity: the keys excluded only by
    // device loss were not written, so each is attempted once; the genuine
    // fault stays excluded with no compile.
    {
        std::atomic<int> lost_calls{0};
        std::atomic<int> retry_calls{0};
        std::atomic<int> faulted_calls{0};
        PipelineWorkerPool second(2, 100);
        SX_REQUIRE(second.FaultedListStats().loaded == 1u);
        SX_REQUIRE(second.IsBad(kFaulted));
        SX_REQUIRE(!second.IsBad(kLost));
        SX_REQUIRE(!second.IsBad(kFaultedOnRetry));
        SX_REQUIRE(!second.IsDeviceLostExcluded(kLost));
        SX_REQUIRE(!second.Submit(kFaulted, [&faulted_calls]() {
            faulted_calls.fetch_add(1);
            return Status::Ok();
        }));
        SX_REQUIRE(faulted_calls.load() == 0);

        // kLost gets its one-more-chance retry and builds clean.
        SX_REQUIRE(second.Submit(
            kLost,
            [&lost_calls]() {
                lost_calls.fetch_add(1);
                return Status::Ok();
            },
            []() { return false; }));
        SX_REQUIRE(second.Await(kLost).outcome == PipelineWait::kReady);
        SX_REQUIRE(lost_calls.load() == 1);
        SX_REQUIRE(!second.IsBad(kLost));
        SX_REQUIRE(second.IsDone(kLost));

        // kFaultedOnRetry gets its one retry and that retry is a genuine fault,
        // so it is excluded as today and written to the store.
        SX_REQUIRE(second.Submit(
            kFaultedOnRetry,
            [&retry_calls]() {
                retry_calls.fetch_add(1);
                return Status::Error(StatusCode::DeviceError, "synthetic genuine fault");
            },
            []() { return false; }));
        SX_REQUIRE(second.Await(kFaultedOnRetry).outcome == PipelineWait::kBad);
        second.Drain();
        SX_REQUIRE(retry_calls.load() == 1);
        SX_REQUIRE(second.IsBad(kFaultedOnRetry));
        SX_REQUIRE(!second.IsDeviceLostExcluded(kFaultedOnRetry));
        SX_REQUIRE(second.FaultedListStats().written == 1u);
        FaultedPipelineStore check(path, base_identity);
        SX_REQUIRE(check.Load());
        SX_REQUIRE(check.Contains(kFaulted));
        SX_REQUIRE(check.Contains(kFaultedOnRetry));
        SX_REQUIRE(!check.Contains(kLost));
    }

    // Third run: both faulted keys stay excluded, the recovered one still runs.
    {
        std::atomic<int> calls{0};
        PipelineWorkerPool third(2, 100);
        SX_REQUIRE(third.FaultedListStats().loaded == 2u);
        SX_REQUIRE(third.IsBad(kFaulted));
        SX_REQUIRE(third.IsBad(kFaultedOnRetry));
        SX_REQUIRE(!third.IsBad(kLost));
        SX_REQUIRE(third.Submit(kLost, [&calls]() {
            calls.fetch_add(1);
            return Status::Ok();
        }));
        SX_REQUIRE(third.Await(kLost).outcome == PipelineWait::kReady);
        third.Drain();
        SX_REQUIRE(calls.load() == 1);
    }
}

}  // namespace

int main() {
    TheSwitchAndTheWarmIdentity();
    TheStoreRoundTripsAndCaps();
    RefusedFilesAreCountedAndTrustedNothing();
    ChangedIdentityDropsTheList();
    ThePoolRemembersFaultedKeysAcrossRuns();
    DeviceLostFailureIsRetriedOnceOnTheNextRun();
    std::cout << "[test_i753_pipeline_faulted_list] all checks passed\n";
    return 0;
}
