// F9 - the async pipeline pool: a wait is bounded and granted once per state, a
// state that cannot compile is remembered and skipped, and the pipeline book is
// cut into shards an offline warm-up can run in several processes. Every compile
// here is synthetic, so the pool is proven without a device.
#include "sx_check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#define BLACKWALL_TEST_GETPID _getpid
#else
#include <unistd.h>
#define BLACKWALL_TEST_GETPID getpid
#endif

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/pipeline_warmup.h"

using namespace blackwall;
using namespace blackwall::gpu;

namespace {

using Clock = std::chrono::steady_clock;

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

void SleepMicros(uint64_t micros) {
    std::this_thread::sleep_for(std::chrono::microseconds(micros));
}

// The environment spellings, and the defaults that stay in place without one.
void TheValuesAreParsedOrDefaulted() {
    // Not a constant comparison on purpose: the check has to stay a check under
    // the warnings policy, and two literals do not.
    uint32_t default_wait = kDefaultPipelineWaitMs;
    SX_REQUIRE(default_wait == 0u);
    SX_REQUIRE(PipelineWaitMsFromValue(nullptr) == 0u);
    SX_REQUIRE(PipelineWaitMsFromValue("") == 0u);
    SX_REQUIRE(PipelineWaitMsFromValue("4") == 4u);
    SX_REQUIRE(PipelineWaitMsFromValue("60001") == 0u);
    SX_REQUIRE(PipelineWaitMsFromValue("abc") == 0u);
    SX_REQUIRE(PipelineWorkersFromValue(nullptr) == kDefaultPipelineWorkers);
    SX_REQUIRE(PipelineWorkersFromValue("0") == 1u);
    SX_REQUIRE(PipelineWorkersFromValue("3") == 3u);
    SX_REQUIRE(PipelineWorkersFromValue("999") == kMaxPipelineWorkers);
    SX_REQUIRE(PipelineBookFromValue(nullptr).empty());
    SX_REQUIRE(PipelineBookFromValue("cache") == "cache");
    SX_REQUIRE(PipelineBookShaderBlobName(0x1a2bull) == "shader-0000000000001a2b.bin");
}

// A compile that runs on a worker is answered by `Await` without the caller
// having compiled it.
void AQuickCompileIsReadyAfterTheWait() {
    PipelineWorkerPool pool(1, 100, kDefaultSlowPipelineMicros);
    std::atomic<int> ran{0};
    std::atomic<std::thread::id> thread_id{};
    const uint64_t key = 0x1234ull;
    SX_REQUIRE(pool.Submit(key, [&ran, &thread_id]() {
        thread_id.store(std::this_thread::get_id());
        ran.fetch_add(1);
        return Status::Ok();
    }));
    const PipelineAwaitResult result = pool.Await(key);
    SX_REQUIRE(result.outcome == PipelineWait::kReady);
    SX_REQUIRE(!result.waited_before);
    SX_REQUIRE(ran.load() == 1);
    SX_REQUIRE(thread_id.load() != std::this_thread::get_id());
    SX_REQUIRE(pool.Stats().compiled == 1u);

    // A key already compiled is not submitted again.
    SX_REQUIRE(!pool.Submit(key, []() { return Status::Ok(); }));
    SX_REQUIRE(ran.load() == 1);
    pool.Drain();
}

// The wait is bounded and granted once: a compile that outlives it answers the
// first wait with a timeout and every later one without waiting at all.
void TheWaitIsBoundedAndGrantedOnce() {
    PipelineWorkerPool pool(1, 5, kDefaultSlowPipelineMicros);
    const uint64_t key = 0x5678ull;
    SX_REQUIRE(pool.Submit(key, []() {
        SleepMicros(60000);
        return Status::Ok();
    }));
    const Clock::time_point start = Clock::now();
    const PipelineAwaitResult first = pool.Await(key);
    const uint64_t first_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
    SX_REQUIRE(first.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(!first.waited_before);
    // The bound is the policy, not the compile: five milliseconds, not sixty.
    SX_REQUIRE(first_us < 55000u);

    const Clock::time_point second_start = Clock::now();
    const PipelineAwaitResult second = pool.Await(key);
    const uint64_t second_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - second_start).count());
    SX_REQUIRE(second.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(second.waited_before);
    SX_REQUIRE(second_us < 2000u);
    SX_REQUIRE(pool.Stats().timeouts == 1u);
    SX_REQUIRE(pool.Stats().waits == 1u);
    pool.Drain();
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
}

// A state whose compile fails is remembered as bad, never waited for again and
// never submitted again.
void ABadStateIsSkipped() {
    PipelineWorkerPool pool(1, 100, kDefaultSlowPipelineMicros);
    const uint64_t key = 0x9abcull;
    std::atomic<int> calls{0};
    SX_REQUIRE(pool.Submit(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Error(StatusCode::ShaderError, "synthetic compile failure");
    }));
    pool.Drain();
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kBad);
    SX_REQUIRE(pool.IsBad(key));
    SX_REQUIRE(pool.Stats().failed == 1u);
    SX_REQUIRE(pool.Stats().bad_marks == 1u);

    // A second submission is refused before it starts, and the calling thread is
    // not asked to compile it either.
    SX_REQUIRE(!pool.Submit(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    }));
    const Status now = pool.CompileNow(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    });
    SX_REQUIRE(!now.ok());
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Stats().skipped_bad >= 1u);

    const std::vector<uint64_t> bad = pool.BadKeys();
    SX_REQUIRE(bad.size() == 1u);
    SX_REQUIRE(bad[0] == key);
}

// A compile that takes longer than the threshold is remembered as slow, so a run
// can name the states responsible for its hitches.
void ASlowStateIsRemembered() {
    PipelineWorkerPool pool(1, 100, 1000);
    const uint64_t key = 0xcdefull;
    SX_REQUIRE(pool.Submit(key, []() {
        SleepMicros(15000);
        return Status::Ok();
    }));
    pool.Drain();
    SX_REQUIRE(pool.IsSlow(key));
    SX_REQUIRE(pool.Stats().slow_marks == 1u);
    SX_REQUIRE(pool.SlowKeys().size() == 1u);
}

// The journal carries bad and slow states into the next process.
void TheJournalSurvivesTheProcess() {
    TempDirectory temp("bw-pipeline-journal");
    const std::string journal = temp.child(std::string(kPipelineJournalFileName));
    {
        PipelineWorkerPool pool(1, 100);
        pool.MarkBad(0xaaull);
        pool.MarkBad(0xbbull);
        SX_REQUIRE(pool.Submit(0xccull, []() {
            SleepMicros(5000);
            return Status::Ok();
        }));
        pool.Drain();
        SX_REQUIRE(pool.IsSlow(0xccull));
        SX_REQUIRE(pool.SaveJournal(journal));
    }
    {
        PipelineWorkerPool next_run(1, 100);
        SX_REQUIRE(!next_run.IsBad(0xaaull));
        SX_REQUIRE(next_run.LoadJournal(journal));
        SX_REQUIRE(next_run.IsBad(0xaaull));
        SX_REQUIRE(next_run.IsBad(0xbbull));
        SX_REQUIRE(next_run.IsSlow(0xccull));
        SX_REQUIRE(!next_run.IsBad(0xccull));
    }
}

// The book round-trips, and a shard split covers every key exactly once across
// the processes.
void TheBookIsRecordedAndSharded() {
    TempDirectory temp("bw-pipeline-book");
    const std::string path = temp.child(std::string(kPipelineBookFileName));
    std::vector<uint64_t> keys;
    for (uint32_t i = 1; i <= 16; ++i) keys.push_back(0x1000ull * i);
    for (uint64_t key : keys) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.vs_digest = key ^ 0x5a5aull;
        entry.ps_digest = key ^ 0xa5a5ull;
        entry.root_signature_digest = key + 7u;
        entry.shader_bytes = 4096u + key;
        entry.rtv_format = 28u;
        entry.sample_count = 1u;
        entry.vs_blob = PipelineBookShaderBlobName(entry.vs_digest);
        entry.ps_blob = PipelineBookShaderBlobName(entry.ps_digest);
        SX_REQUIRE(AppendPipelineBook(path, entry));
    }
    const std::vector<PipelineBookEntry> book = ReadPipelineBook(path);
    SX_REQUIRE(book.size() == keys.size());
    SX_REQUIRE(book[0].key == keys[0]);
    SX_REQUIRE(book[0].kind == "graphics");
    SX_REQUIRE(book[0].shader_bytes == 4096u + keys[0]);
    SX_REQUIRE(book[0].rtv_format == 28u);
    SX_REQUIRE(book[0].vs_blob == PipelineBookShaderBlobName(book[0].vs_digest));

    // Three processes, each with its own shard, cover the book once.
    std::vector<uint64_t> covered;
    for (uint32_t process = 0; process < 3; ++process) {
        for (const PipelineBookEntry& entry : WarmupShard(book, process, 3)) {
            covered.push_back(entry.key);
        }
    }
    SX_REQUIRE(covered.size() == book.size());
    std::sort(covered.begin(), covered.end());
    for (size_t i = 0; i < keys.size(); ++i) SX_REQUIRE(covered[i] == keys[i]);
}

// A dry run plans the shard, a real run reports what warmed, and a state the
// first run recorded as bad is skipped by the second.
void TheWarmupSkipsWhatIsBad() {
    PipelineWorkerPool pool(2, 100);
    std::vector<PipelineBookEntry> shard;
    for (uint32_t i = 0; i < 8; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x7000ull + i;
        entry.kind = "graphics";
        shard.push_back(entry);
    }

    // Dry run: every entry is reported as warmed, and nothing is compiled.
    std::atomic<int> compiled{0};
    const WarmupReport plan = WarmPipelineShard(shard, pool, nullptr);
    SX_REQUIRE(plan.unique == 8u);
    SX_REQUIRE(plan.warmed == 8u);
    SX_REQUIRE(plan.failed == 0u);

    // A real run where one state fails.
    const WarmupReport first = WarmPipelineShard(shard, pool,
                                                 [&compiled](const PipelineBookEntry& entry) {
                                                     compiled.fetch_add(1);
                                                     if (entry.key == 0x7003ull) {
                                                         return Status::Error(StatusCode::ShaderError,
                                                                              "synthetic warm-up failure");
                                                     }
                                                     return Status::Ok();
                                                 });
    SX_REQUIRE(first.unique == 8u);
    SX_REQUIRE(first.warmed == 7u);
    SX_REQUIRE(first.failed == 1u);
    SX_REQUIRE(compiled.load() == 8);
    SX_REQUIRE(pool.IsBad(0x7003ull));

    // The second run does not call the compile for the bad state at all.
    compiled.store(0);
    const WarmupReport second = WarmPipelineShard(shard, pool,
                                                  [&compiled](const PipelineBookEntry&) {
                                                      compiled.fetch_add(1);
                                                      return Status::Ok();
                                                  });
    SX_REQUIRE(second.unique == 8u);
    SX_REQUIRE(second.warmed == 7u);
    SX_REQUIRE(second.skipped_bad == 1u);
    // The seven were built in this process already, so nothing is compiled again.
    SX_REQUIRE(compiled.load() == 0);
}

// A compile that runs on the calling thread still counts as the state's build,
// and a later wait is answered rather than repeating it.
void CompileNowIsTheCallersThread() {
    PipelineWorkerPool pool(1, 100);
    const uint64_t key = 0x4242ull;
    std::atomic<int> calls{0};
    const Status status = pool.CompileNow(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    });
    SX_REQUIRE(status.ok());
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
    SX_REQUIRE(pool.Stats().compiled == 1u);
}

// The warm-up reads a book from disk, shards it and runs it through the pool,
// and a directory with no book is an empty plan rather than an error.
void TheBookWarmupRunsFromDisk() {
    TempDirectory temp("bw-pipeline-warmup");
    const std::string book_path = temp.child(std::string(kPipelineBookFileName));
    for (uint32_t i = 0; i < 4; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x9000ull + i;
        entry.kind = "graphics";
        entry.shader_bytes = 64u;
        SX_REQUIRE(AppendPipelineBook(book_path, entry));
    }

    WarmupOptions options;
    options.book_directory = temp.path();
    options.workers = 2;
    const WarmupSummary summary = WarmPipelineBook(options);
    SX_REQUIRE(summary.report.entries == 4u);
    SX_REQUIRE(summary.report.unique == 4u);
    SX_REQUIRE(summary.report.warmed == 4u);
    SX_REQUIRE(summary.report.failed == 0u);
    // No blob was recorded, so nothing was translated and nothing failed.
    SX_REQUIRE(summary.skipped_no_blob == 4u);
    SX_REQUIRE(summary.shaders_translated == 0u);
    SX_REQUIRE(std::filesystem::exists(
        temp.child(std::string(kPipelineJournalFileName))));

    // A dry run plans the same shard and translates nothing.
    options.dry_run = true;
    const WarmupSummary plan = WarmPipelineBook(options);
    SX_REQUIRE(plan.report.unique == 4u);
    SX_REQUIRE(plan.report.warmed == 4u);

    // A shard of the book holds only the keys that hash to it.
    uint64_t sharded = 0;
    for (uint32_t shard = 0; shard < 3; ++shard) {
        options.shard_index = shard;
        options.shard_count = 3;
        sharded += WarmPipelineBook(options).report.entries;
    }
    SX_REQUIRE(sharded == 4u);

    // A directory with no book is an empty plan, not an error.
    TempDirectory empty("bw-pipeline-warmup-empty");
    options.book_directory = empty.path();
    options.shard_index = 0;
    options.shard_count = 1;
    const WarmupSummary none = WarmPipelineBook(options);
    SX_REQUIRE(none.report.entries == 0u);
    SX_REQUIRE(none.report.failed == 0u);
}

// The pool stays alive with no work and no compile submitted.
void AnIdlePoolIsQuiet() {
    PipelineWorkerPool pool(3, 0);
    SX_REQUIRE(pool.Await(0x11ull).outcome == PipelineWait::kSkipped);
    pool.Drain();
    const PipelinePoolStats stats = pool.Stats();
    SX_REQUIRE(stats.submitted == 0u);
    SX_REQUIRE(stats.compiled == 0u);
}

}  // namespace

int main() {
    TheValuesAreParsedOrDefaulted();
    AQuickCompileIsReadyAfterTheWait();
    TheWaitIsBoundedAndGrantedOnce();
    ABadStateIsSkipped();
    ASlowStateIsRemembered();
    TheJournalSurvivesTheProcess();
    TheBookIsRecordedAndSharded();
    TheWarmupSkipsWhatIsBad();
    CompileNowIsTheCallersThread();
    AnIdlePoolIsQuiet();
    TheBookWarmupRunsFromDisk();
    std::cout << "[test_d3d12_pipeline_worker_pool] all checks passed\n";
    return 0;
}
