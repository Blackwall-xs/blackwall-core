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
// i378: the default wait arms the pool, and `0` is the documented off switch.
void TheValuesAreParsedOrDefaulted() {
    // Not a constant comparison on purpose: the check has to stay a check under
    // the warnings policy, and two literals do not.
    uint32_t default_wait = kDefaultPipelineWaitMs;
    SX_REQUIRE(default_wait == 5000u);
    SX_REQUIRE(PipelineWaitMsFromValue(nullptr) == default_wait);
    SX_REQUIRE(PipelineWaitMsFromValue("") == default_wait);
    SX_REQUIRE(PipelineWaitMsFromValue("4") == 4u);
    // Zero is the off switch: the fully synchronous behaviour of every run
    // before the pool was armed by default.
    SX_REQUIRE(PipelineWaitMsFromValue("0") == 0u);
    SX_REQUIRE(PipelineWaitMsFromValue("60001") == default_wait);
    SX_REQUIRE(PipelineWaitMsFromValue("abc") == default_wait);
    SX_REQUIRE(PipelineWorkersFromValue(nullptr) == kDefaultPipelineWorkers);
    SX_REQUIRE(PipelineWorkersFromValue("") == kDefaultPipelineWorkers);
    SX_REQUIRE(PipelineWorkersFromValue("0") == 1u);
    SX_REQUIRE(PipelineWorkersFromValue("3") == 3u);
    SX_REQUIRE(PipelineWorkersFromValue("999") == kMaxPipelineWorkers);
    SX_REQUIRE(PipelineBookFromValue(nullptr).empty());
    SX_REQUIRE(PipelineBookFromValue("cache") == "cache");
    SX_REQUIRE(PipelineBookShaderBlobName(0x1a2bull) == "shader-0000000000001a2b.bin");
}

// i378: the pool width the machine's resources decide, band by band.
void TheSizingFollowsTheMachine() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;

    // A machine with nothing readable falls to the smallest safe pool.
    PipelinePoolSizing none = SizePipelinePoolForMachine(0, 0);
    SX_REQUIRE(none.steady_workers == 2u);
    SX_REQUIRE(none.ram_cap_workers == 4u);
    SX_REQUIRE(none.ram_band_gib == 16u);
    SX_REQUIRE(none.workers == 2u);

    // One core: the clamp lifts the steady width to two.
    PipelinePoolSizing one = SizePipelinePoolForMachine(1, 8 * gib);
    SX_REQUIRE(one.steady_workers == 2u);
    SX_REQUIRE(one.workers == 2u);

    // Below 16 GiB the band caps at four.
    PipelinePoolSizing small = SizePipelinePoolForMachine(16, 15 * gib);
    SX_REQUIRE(small.steady_workers == 12u);
    SX_REQUIRE(small.ram_cap_workers == 4u);
    SX_REQUIRE(small.ram_band_gib == 16u);
    SX_REQUIRE(small.workers == 4u);

    // Exactly 16 GiB is the next band (below 24).
    PipelinePoolSizing sixteen = SizePipelinePoolForMachine(8, 16 * gib);
    SX_REQUIRE(sixteen.ram_cap_workers == 6u);
    SX_REQUIRE(sixteen.ram_band_gib == 24u);
    SX_REQUIRE(sixteen.workers == 6u);

    // Below 24 GiB the wider core count is capped at six.
    PipelinePoolSizing mid = SizePipelinePoolForMachine(32, 23 * gib);
    SX_REQUIRE(mid.steady_workers == 24u);
    SX_REQUIRE(mid.ram_cap_workers == 6u);
    SX_REQUIRE(mid.ram_band_gib == 24u);
    SX_REQUIRE(mid.workers == 6u);

    // Below 32 GiB the cap is eight: the shape of the machine this runs on.
    PipelinePoolSizing host = SizePipelinePoolForMachine(16, 32 * gib - 1);
    SX_REQUIRE(host.steady_workers == 12u);
    SX_REQUIRE(host.ram_cap_workers == 8u);
    SX_REQUIRE(host.ram_band_gib == 32u);
    SX_REQUIRE(host.workers == 8u);

    // Below 64 GiB the cap is sixteen.
    PipelinePoolSizing big = SizePipelinePoolForMachine(64, 63 * gib);
    SX_REQUIRE(big.steady_workers == 24u);
    SX_REQUIRE(big.ram_cap_workers == 16u);
    SX_REQUIRE(big.ram_band_gib == 64u);
    SX_REQUIRE(big.workers == 16u);

    // 64 GiB and above: the RAM caps nothing, the band is the top one, and the
    // clamp is what holds the count at twenty-four.
    PipelinePoolSizing wide = SizePipelinePoolForMachine(64, 64 * gib);
    SX_REQUIRE(wide.steady_workers == 24u);
    SX_REQUIRE(wide.ram_cap_workers == kMaxPipelineWorkers);
    SX_REQUIRE(wide.ram_band_gib == 0u);
    SX_REQUIRE(wide.workers == kMaxPipelineWorkers);

    // Three quarters, not rounded up: five cores give three.
    PipelinePoolSizing odd = SizePipelinePoolForMachine(5, 64 * gib);
    SX_REQUIRE(odd.steady_workers == 3u);
    SX_REQUIRE(odd.workers == 3u);
}

// i378: an explicit override wins over the machine; an unreadable one falls to
// the default width.
void TheOverrideWins() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    // No override: the machine decides (16 cores, under-32 band -> 8).
    SX_REQUIRE(ResolvePipelineWorkers(nullptr, 16, 32 * gib - 1) == 8u);
    SX_REQUIRE(ResolvePipelineWorkers("", 16, 32 * gib - 1) == 8u);
    // An explicit count wins, with the same clamps the parse helper applies.
    SX_REQUIRE(ResolvePipelineWorkers("3", 16, 32 * gib - 1) == 3u);
    SX_REQUIRE(ResolvePipelineWorkers("0", 16, 32 * gib - 1) == 1u);
    SX_REQUIRE(ResolvePipelineWorkers("999", 16, 32 * gib - 1) == kMaxPipelineWorkers);
    // Unreadable text falls to the default width, not to the machine.
    SX_REQUIRE(ResolvePipelineWorkers("abc", 16, 32 * gib - 1) == kDefaultPipelineWorkers);
    // No override on a wide machine reaches the clamp.
    SX_REQUIRE(ResolvePipelineWorkers(nullptr, 64, 128 * gib) == kMaxPipelineWorkers);
}

// i378: two compiles are in flight at once. Each blocks until it sees the
// other inside the pool, so a pool that serialises its compiles fails here:
// with one worker the first compile spins to its deadline without ever seeing
// a second entrant.
void TwoCompilesRunInParallel() {
    PipelineWorkerPool pool(2, 10000);
    std::atomic<int> entered{0};
    std::atomic<bool> both_seen{false};
    const auto blocking = [&entered, &both_seen]() -> Status {
        entered.fetch_add(1);
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (Clock::now() < deadline && entered.load() < 2) {
            std::this_thread::yield();
        }
        if (entered.load() >= 2) both_seen.store(true);
        return Status::Ok();
    };
    SX_REQUIRE(pool.Submit(0xa1ull, blocking));
    SX_REQUIRE(pool.Submit(0xa2ull, blocking));
    const PipelineAwaitResult first = pool.Await(0xa1ull);
    const PipelineAwaitResult second = pool.Await(0xa2ull);
    SX_REQUIRE(first.outcome == PipelineWait::kReady);
    SX_REQUIRE(second.outcome == PipelineWait::kReady);
    SX_REQUIRE(both_seen.load());
    SX_REQUIRE(entered.load() == 2);
    SX_REQUIRE(pool.Stats().compiled == 2u);
}

// i378: a compile that itself creates a state must not deadlock. The outer
// compile submits the inner one and waits for it; the pool's mutex is not held
// across a compile, so the other worker builds the inner one and both finish.
void ACompileMayCreateAnotherState() {
    PipelineWorkerPool pool(2, 10000);
    const uint64_t outer = 0xb1ull;
    const uint64_t inner = 0xb2ull;
    std::atomic<bool> inner_ready{false};
    std::atomic<bool> inner_submitted{false};
    SX_REQUIRE(pool.Submit(outer, [&]() -> Status {
        inner_submitted.store(pool.Submit(inner, []() { return Status::Ok(); }));
        const PipelineAwaitResult waited = pool.Await(inner);
        inner_ready.store(waited.outcome == PipelineWait::kReady);
        return Status::Ok();
    }));
    const PipelineAwaitResult result = pool.Await(outer);
    SX_REQUIRE(result.outcome == PipelineWait::kReady);
    SX_REQUIRE(inner_submitted.load());
    SX_REQUIRE(inner_ready.load());
    SX_REQUIRE(pool.Stats().compiled == 2u);
}

// i378: the disabled path - a wait of zero - never holds the caller for the
// pool: the wait answers at once and the compile is the caller's own, which is
// what the shim's unarmed path does. Whether the worker also finished its own
// copy of the compile by the end is a race this test does not pin: the caller
// may reach its own compile first and the worker's job is then already
// recorded, so only the caller's compile and the absence of any wait are
// asserted.
void TheDisabledWaitLeavesTheCallerItsOwnCompile() {
    PipelineWorkerPool pool(2, 0);
    const uint64_t key = 0xc3ull;
    std::atomic<bool> on_caller{false};
    SX_REQUIRE(pool.Submit(key, []() {
        SleepMicros(20000);
        return Status::Ok();
    }));
    const Clock::time_point start = Clock::now();
    const PipelineAwaitResult waited = pool.Await(key);
    SX_REQUIRE(waited.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(waited.waited_us < 2000u);
    // The caller builds the state itself rather than waiting again.
    const Status built = pool.CompileNow(key, [&on_caller]() {
        on_caller.store(true);
        return Status::Ok();
    });
    SX_REQUIRE(built.ok());
    SX_REQUIRE(on_caller.load());
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
    SX_REQUIRE(pool.Stats().timeouts == 1u);
    SX_REQUIRE(pool.Stats().compiled >= 1u);
    const uint64_t elapsed_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
    SX_REQUIRE(elapsed_us < 2000000u);  // no five-second wait anywhere
    pool.Drain();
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
    TheSizingFollowsTheMachine();
    TheOverrideWins();
    AQuickCompileIsReadyAfterTheWait();
    TheWaitIsBoundedAndGrantedOnce();
    TwoCompilesRunInParallel();
    ACompileMayCreateAnotherState();
    TheDisabledWaitLeavesTheCallerItsOwnCompile();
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
