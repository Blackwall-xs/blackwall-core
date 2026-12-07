// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/pipeline_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>

namespace blackwall::gpu {
namespace {

using Clock = std::chrono::steady_clock;

uint64_t MicrosSince(Clock::time_point start) {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

// The shard a book entry belongs to: the low bits of its key, so a key is in
// the same shard on every run and every process.
uint32_t EntryShard(uint64_t key, uint32_t process_count) {
    if (process_count == 0) process_count = 1;
    return static_cast<uint32_t>(key % process_count);
}

// A tiny reader for the writer's own line format. Every field the writer emits
// is `"name":value` or `"name":"text"`, and nothing in a field is escaped, so a
// scanner is enough here and a JSON library is not needed for our own file.
bool JsonField(std::string_view line, std::string_view name, std::string& out) {
    const std::string needle = "\"" + std::string(name) + "\":";
    const size_t at = line.find(needle);
    if (at == std::string_view::npos) return false;
    size_t pos = at + needle.size();
    if (pos >= line.size()) return false;
    if (line[pos] == '"') {
        const size_t end = line.find('"', pos + 1);
        if (end == std::string_view::npos) return false;
        out.assign(line.substr(pos + 1, end - pos - 1));
        return true;
    }
    size_t end = pos;
    while (end < line.size() && line[end] != ',' && line[end] != '}') ++end;
    out.assign(line.substr(pos, end - pos));
    return true;
}

bool JsonUint(std::string_view line, std::string_view name, uint64_t& out) {
    std::string text;
    if (!JsonField(line, name, text)) return false;
    if (text.empty()) return false;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') return false;
    out = static_cast<uint64_t>(value);
    return true;
}

bool JsonHex(std::string_view line, std::string_view name, uint64_t& out) {
    std::string text;
    if (!JsonField(line, name, text)) return false;
    if (text.empty()) return false;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 16);
    if (end == text.c_str() || *end != '\0') return false;
    out = static_cast<uint64_t>(value);
    return true;
}

std::string HexKey(uint64_t key) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(key));
    return std::string(text);
}

}  // namespace

uint32_t PipelineWaitMsFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return kDefaultPipelineWaitMs;
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kDefaultPipelineWaitMs;
        parsed = parsed * 10u + static_cast<uint64_t>(*p - '0');
        if (parsed > 60000ull) return kDefaultPipelineWaitMs;
    }
    return static_cast<uint32_t>(parsed);
}

uint32_t PipelineWorkersFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return kDefaultPipelineWorkers;
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kDefaultPipelineWorkers;
        parsed = parsed * 10u + static_cast<uint64_t>(*p - '0');
        if (parsed > 1000ull) return kMaxPipelineWorkers;
    }
    if (parsed == 0) return 1u;
    return static_cast<uint32_t>(parsed > kMaxPipelineWorkers ? kMaxPipelineWorkers : parsed);
}

std::string PipelineBookFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return {};
    return std::string(value);
}

// ---------------------------------------------------------------------------
// PipelineWorkerPool
// ---------------------------------------------------------------------------

struct PipelineWorkerPool::Impl {
    enum class State { kQueued, kRunning, kDone, kFailed };

    struct Job {
        Compile compile;
        State state = State::kQueued;
        Status status;
    };

    Impl(uint32_t workers, uint32_t wait, uint64_t slow, uint32_t strikes)
        : wait_ms(wait), slow_micros(slow), bad_strikes(strikes == 0 ? 1u : strikes) {
        const uint32_t count = std::min(std::max(workers, 1u), kMaxPipelineWorkers);
        for (uint32_t i = 0; i < count; ++i) {
            threads.emplace_back([this]() { WorkerLoop(); });
        }
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        queue_cv.notify_all();
        for (std::thread& thread : threads) {
            if (thread.joinable()) thread.join();
        }
    }

    void NoteFailureLocked(uint64_t key) {
        uint32_t& count = strikes[key];
        ++count;
        if (count >= bad_strikes && bad.insert(key).second) {
            bad_marks.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void FinishLocked(uint64_t key, Job& job, const Status& status, uint64_t elapsed_us) {
        job.state = status.ok() ? State::kDone : State::kFailed;
        job.status = status;
        job.compile = nullptr;
        build_micros.fetch_add(elapsed_us, std::memory_order_relaxed);
        if (status.ok()) {
            compiled.fetch_add(1, std::memory_order_relaxed);
        } else {
            failed.fetch_add(1, std::memory_order_relaxed);
            NoteFailureLocked(key);
        }
        if (elapsed_us >= slow_micros) {
            if (slow.insert(key).second) slow_marks.fetch_add(1, std::memory_order_relaxed);
        }
        done_cv.notify_all();
    }

    void DoCompile(uint64_t key, Compile compile) {
        const Clock::time_point start = Clock::now();
        Status status;
        try {
            status = compile ? compile() : Status::Error(StatusCode::NotImplemented,
                                                         "no compile was supplied");
        } catch (...) {
            status = Status::Error(StatusCode::NotImplemented, "pipeline compile threw");
        }
        const uint64_t elapsed = MicrosSince(start);
        std::lock_guard<std::mutex> lock(mutex);
        auto it = jobs.find(key);
        if (it == jobs.end()) return;
        FinishLocked(key, it->second, status, elapsed);
    }

    void WorkerLoop() {
        for (;;) {
            uint64_t key = 0;
            Compile compile;
            {
                std::unique_lock<std::mutex> lock(mutex);
                queue_cv.wait(lock, [this]() { return stopping || !queue.empty(); });
                if (queue.empty()) {
                    if (stopping) return;
                    continue;
                }
                key = queue.front();
                queue.pop_front();
                ++active;
                auto it = jobs.find(key);
                if (it == jobs.end()) {
                    --active;
                    continue;
                }
                if (bad.count(key) != 0) {
                    skipped_bad.fetch_add(1, std::memory_order_relaxed);
                    it->second.state = State::kFailed;
                    it->second.status = Status::Error(StatusCode::UnsupportedFormat,
                                                      "pipeline is remembered as bad");
                    it->second.compile = nullptr;
                    --active;
                    done_cv.notify_all();
                    continue;
                }
                it->second.state = State::kRunning;
                compile = it->second.compile;
            }
            DoCompile(key, std::move(compile));
            {
                std::lock_guard<std::mutex> lock(mutex);
                --active;
                done_cv.notify_all();
            }
        }
    }

    mutable std::mutex mutex;
    std::condition_variable queue_cv;
    std::condition_variable done_cv;
    std::deque<uint64_t> queue;
    std::unordered_map<uint64_t, Job> jobs;
    std::unordered_map<uint64_t, uint32_t> strikes;
    std::set<uint64_t> bad;
    std::set<uint64_t> slow;
    std::set<uint64_t> waited;
    std::vector<std::thread> threads;
    uint64_t active = 0;
    bool stopping = false;
    uint32_t wait_ms = kDefaultPipelineWaitMs;
    uint64_t slow_micros = kDefaultSlowPipelineMicros;
    uint32_t bad_strikes = kDefaultBadPipelineStrikes;

    std::atomic<uint64_t> submitted{0};
    std::atomic<uint64_t> compiled{0};
    std::atomic<uint64_t> failed{0};
    std::atomic<uint64_t> skipped_bad{0};
    std::atomic<uint64_t> awaits{0};
    std::atomic<uint64_t> waits{0};
    std::atomic<uint64_t> timeouts{0};
    std::atomic<uint64_t> build_micros{0};
    std::atomic<uint64_t> slow_marks{0};
    std::atomic<uint64_t> bad_marks{0};
};

PipelineWorkerPool::PipelineWorkerPool(uint32_t workers, uint32_t wait_ms, uint64_t slow_micros,
                                       uint32_t bad_strikes)
    : impl_(std::make_unique<Impl>(workers, wait_ms, slow_micros, bad_strikes)), wait_ms_(wait_ms) {}

PipelineWorkerPool::~PipelineWorkerPool() = default;

bool PipelineWorkerPool::Submit(uint64_t key, Compile compile) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->bad.count(key) != 0) {
        impl_->skipped_bad.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (impl_->jobs.count(key) != 0) return false;
    Impl::Job job;
    job.compile = std::move(compile);
    impl_->jobs.emplace(key, std::move(job));
    impl_->queue.push_back(key);
    impl_->submitted.fetch_add(1, std::memory_order_relaxed);
    impl_->queue_cv.notify_one();
    return true;
}

PipelineAwaitResult PipelineWorkerPool::Await(uint64_t key) {
    PipelineAwaitResult result;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->awaits.fetch_add(1, std::memory_order_relaxed);
    if (impl_->bad.count(key) != 0) {
        result.outcome = PipelineWait::kBad;
        return result;
    }
    auto it = impl_->jobs.find(key);
    if (it == impl_->jobs.end()) {
        result.outcome = PipelineWait::kSkipped;
        return result;
    }
    Impl::Job& job = it->second;
    if (job.state == Impl::State::kDone) {
        result.outcome = PipelineWait::kReady;
        return result;
    }
    if (job.state == Impl::State::kFailed) {
        result.outcome = PipelineWait::kBad;
        return result;
    }
    // The wait is granted once per key. A key that already used it does not
    // hold the title's thread a second time.
    if (impl_->waited.count(key) != 0) {
        result.outcome = PipelineWait::kTimedOut;
        result.waited_before = true;
        return result;
    }
    impl_->waited.insert(key);
    impl_->waits.fetch_add(1, std::memory_order_relaxed);
    const Clock::time_point start = Clock::now();
    const auto deadline = start + std::chrono::milliseconds(impl_->wait_ms);
    const bool finished = impl_->done_cv.wait_until(lock, deadline, [&job]() {
        return job.state == Impl::State::kDone || job.state == Impl::State::kFailed;
    });
    result.waited_us = MicrosSince(start);
    if (job.state == Impl::State::kDone) {
        result.outcome = PipelineWait::kReady;
    } else if (job.state == Impl::State::kFailed) {
        result.outcome = PipelineWait::kBad;
    } else {
        result.outcome = PipelineWait::kTimedOut;
        impl_->timeouts.fetch_add(1, std::memory_order_relaxed);
    }
    (void)finished;
    return result;
}

Status PipelineWorkerPool::CompileNow(uint64_t key, const Compile& compile) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->bad.count(key) != 0) {
            return Status::Error(StatusCode::UnsupportedFormat, "pipeline is remembered as bad");
        }
        if (impl_->jobs.count(key) == 0) {
            Impl::Job job;
            impl_->jobs.emplace(key, std::move(job));
        }
    }
    impl_->DoCompile(key, compile);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->jobs.find(key);
    if (it == impl_->jobs.end()) {
        return Status::Error(StatusCode::NotImplemented, "pipeline compile was not recorded");
    }
    return it->second.status;
}

bool PipelineWorkerPool::IsBad(uint64_t key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->bad.count(key) != 0;
}

bool PipelineWorkerPool::IsDone(uint64_t key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->jobs.find(key);
    return it != impl_->jobs.end() && it->second.state == Impl::State::kDone;
}

bool PipelineWorkerPool::IsSlow(uint64_t key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->slow.count(key) != 0;
}

void PipelineWorkerPool::MarkBad(uint64_t key) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->NoteFailureLocked(key);
}

void PipelineWorkerPool::Drain() {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->done_cv.wait(lock, [this]() { return impl_->queue.empty() && impl_->active == 0; });
}

PipelinePoolStats PipelineWorkerPool::Stats() const {
    PipelinePoolStats stats;
    stats.submitted = impl_->submitted.load(std::memory_order_relaxed);
    stats.compiled = impl_->compiled.load(std::memory_order_relaxed);
    stats.failed = impl_->failed.load(std::memory_order_relaxed);
    stats.skipped_bad = impl_->skipped_bad.load(std::memory_order_relaxed);
    stats.awaits = impl_->awaits.load(std::memory_order_relaxed);
    stats.waits = impl_->waits.load(std::memory_order_relaxed);
    stats.timeouts = impl_->timeouts.load(std::memory_order_relaxed);
    stats.build_micros = impl_->build_micros.load(std::memory_order_relaxed);
    stats.slow_marks = impl_->slow_marks.load(std::memory_order_relaxed);
    stats.bad_marks = impl_->bad_marks.load(std::memory_order_relaxed);
    return stats;
}

std::vector<uint64_t> PipelineWorkerPool::BadKeys() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return std::vector<uint64_t>(impl_->bad.begin(), impl_->bad.end());
}

std::vector<uint64_t> PipelineWorkerPool::SlowKeys() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return std::vector<uint64_t>(impl_->slow.begin(), impl_->slow.end());
}

bool PipelineWorkerPool::SaveJournal(const std::string& path) const {
    std::vector<uint64_t> bad_keys;
    std::vector<uint64_t> slow_keys;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        bad_keys.assign(impl_->bad.begin(), impl_->bad.end());
        slow_keys.assign(impl_->slow.begin(), impl_->slow.end());
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "# Blackwall pipeline journal, format 1\n";
    for (uint64_t key : bad_keys) out << "bad " << HexKey(key) << "\n";
    for (uint64_t key : slow_keys) out << "slow " << HexKey(key) << "\n";
    return out.good();
}

bool PipelineWorkerPool::LoadJournal(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::set<uint64_t> bad;
    std::set<uint64_t> slow;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        const std::string kind = line.substr(0, space);
        const std::string hex = line.substr(space + 1);
        char* end = nullptr;
        const unsigned long long value = std::strtoull(hex.c_str(), &end, 16);
        if (end == hex.c_str() || *end != '\0') continue;
        if (kind == "bad") {
            bad.insert(static_cast<uint64_t>(value));
        } else if (kind == "slow") {
            slow.insert(static_cast<uint64_t>(value));
        }
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->bad = std::move(bad);
    impl_->slow = std::move(slow);
    return true;
}

// ---------------------------------------------------------------------------
// The pipeline book and its warm-up
// ---------------------------------------------------------------------------

std::string PipelineBookShaderBlobName(uint64_t digest) {
    return std::string(kPipelineShaderPrefix) + HexKey(digest) + ".bin";
}

bool AppendPipelineBook(const std::string& path, const PipelineBookEntry& entry) {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) return false;
    out << "{\"v\":1"
        << ",\"key\":\"" << HexKey(entry.key) << "\""
        << ",\"kind\":\"" << entry.kind << "\""
        << ",\"vs\":\"" << HexKey(entry.vs_digest) << "\""
        << ",\"ps\":\"" << HexKey(entry.ps_digest) << "\""
        << ",\"rs\":\"" << HexKey(entry.root_signature_digest) << "\""
        << ",\"bytes\":" << entry.shader_bytes
        << ",\"rtv\":" << entry.rtv_format
        << ",\"samples\":" << entry.sample_count
        << ",\"vs_blob\":\"" << entry.vs_blob << "\""
        << ",\"ps_blob\":\"" << entry.ps_blob << "\""
        << "}\n";
    return out.good();
}

std::vector<PipelineBookEntry> ReadPipelineBook(const std::string& path) {
    std::vector<PipelineBookEntry> entries;
    std::ifstream in(path, std::ios::binary);
    if (!in) return entries;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] != '{') continue;
        PipelineBookEntry entry;
        if (!JsonHex(line, "key", entry.key)) continue;
        JsonField(line, "kind", entry.kind);
        JsonHex(line, "vs", entry.vs_digest);
        JsonHex(line, "ps", entry.ps_digest);
        JsonHex(line, "rs", entry.root_signature_digest);
        JsonUint(line, "bytes", entry.shader_bytes);
        uint64_t rtv = 0;
        if (JsonUint(line, "rtv", rtv)) entry.rtv_format = static_cast<uint32_t>(rtv);
        uint64_t samples = 0;
        if (JsonUint(line, "samples", samples)) entry.sample_count = static_cast<uint32_t>(samples);
        JsonField(line, "vs_blob", entry.vs_blob);
        JsonField(line, "ps_blob", entry.ps_blob);
        if (entry.kind.empty()) entry.kind = "graphics";
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<PipelineBookEntry> WarmupShard(const std::vector<PipelineBookEntry>& entries,
                                           uint32_t index, uint32_t process_count) {
    const uint32_t count = process_count == 0 ? 1u : process_count;
    const uint32_t shard_index = index % count;
    std::vector<PipelineBookEntry> shard;
    for (const PipelineBookEntry& entry : entries) {
        if (EntryShard(entry.key, count) == shard_index) {
            shard.push_back(entry);
        }
    }
    return shard;
}

WarmupReport WarmPipelineShard(const std::vector<PipelineBookEntry>& shard,
                               PipelineWorkerPool& pool,
                               const std::function<Status(const PipelineBookEntry&)>& compile) {
    WarmupReport report;
    report.entries = shard.size();
    const Clock::time_point start = Clock::now();
    std::atomic<uint64_t> warmed{0};
    std::set<uint64_t> seen;
    for (const PipelineBookEntry& entry : shard) {
        if (!seen.insert(entry.key).second) continue;
        ++report.unique;
        // A bad state is skipped before the compile is ever called, which is
        // what keeps a state that cannot build from stalling every warm-up.
        if (pool.IsBad(entry.key)) {
            ++report.skipped_bad;
            continue;
        }
        if (pool.IsDone(entry.key)) {
            // Built in this process already; no second compile is started.
            warmed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (!compile) {
            // A dry run plans the shard and compiles nothing.
            warmed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const bool started = pool.Submit(entry.key, [&compile, &warmed, entry]() -> Status {
            const Status status = compile(entry);
            if (status.ok()) warmed.fetch_add(1, std::memory_order_relaxed);
            return status;
        });
        if (!started && pool.IsBad(entry.key)) ++report.skipped_bad;
    }
    pool.Drain();
    report.warmed = warmed.load(std::memory_order_relaxed);
    report.failed = report.unique - report.warmed - report.skipped_bad;
    for (const PipelineBookEntry& entry : shard) {
        if (pool.IsSlow(entry.key)) ++report.slow;
    }
    report.elapsed_us = MicrosSince(start);
    return report;
}

}  // namespace blackwall::gpu
