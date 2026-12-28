// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// std::getenv is the switch reader the rest of the tree uses; MSVC marks it
// deprecated without this, which this file's warning policy turns into an error.
#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/gpu/pipeline_pool.h"

#include "blackwall/core/atomic_write.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include "blackwall/core/thread_placement.h"
#include "blackwall/core/thread_priority.h"
#include "blackwall/gpu/pipeline_startup_limits.h"
#include "blackwall/gpu/pso_seh_guard.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/warm_manifest.h"
#include "blackwall/runtime/frame_stall_watchdog.h"

#if defined(_WIN32)
#include <windows.h>
#include <dxgi1_6.h>
#endif

// Issue #1173: the pooled compile fault boundary.
//
// A worker runs a caller-supplied compile callback, and the callback may
// translate a state and call the driver: code that can fault with an access
// violation, which no C++ handler on this toolchain catches, and code that can
// throw. A fault or a throw that escaped the worker would leave every thread
// parked on that key with nothing left to wake it. The body below is the
// callback half of the guard the driver call already uses: plain C linkage,
// one `void*` context, no C++ object in the guarded frame. The guard itself
// contains the access-violation class; a throw is caught here and recorded in
// the context, so no C++ unwinding crosses the guarded frame either way.
namespace blackwall::gpu {

// True once per arm and consumes it. Declared here so the C body below can ask
// before the hook definitions further down in this file.
bool PooledCompileThrowArmedForTest();
bool PooledCompileFaultArmedForTest();

// The context one guarded pooled compile runs with. Plain data: the guard frame
// owns nothing that needs unwinding.
struct PooledCompileCall {
    const PipelineWorkerPool::Compile* compile = nullptr;
    Status status;
    int32_t threw = 0;
};

}  // namespace blackwall::gpu

extern "C" long BW_PSO_SEH_CALL BwPooledCompileBody(void* context) {
    auto* call = static_cast<blackwall::gpu::PooledCompileCall*>(context);
    if (call == nullptr || call->compile == nullptr || !(*call->compile)) {
        if (call != nullptr) {
            call->status = blackwall::Status::Error(blackwall::StatusCode::NotImplemented,
                                                    "no compile was supplied");
        }
        return 0;
    }
    try {
#if defined(_WIN32)
        if (blackwall::gpu::PooledCompileFaultArmedForTest()) {
            // A write through a null pointer: the shape of the driver fault the
            // guard contains, so the boundary is provable with no device.
            *reinterpret_cast<volatile int32_t*>(static_cast<uintptr_t>(0)) = 1;
        }
#endif
        if (blackwall::gpu::PooledCompileThrowArmedForTest()) {
            throw std::runtime_error("pooled pipeline compile test hook");
        }
        call->status = (*call->compile)();
    } catch (...) {
        // A callback that threw is counted and remembered bad by the caller, the
        // same answer a contained fault gets.
        call->threw = 1;
        call->status = blackwall::Status::Error(blackwall::StatusCode::NotImplemented,
                                                "pooled pipeline compile threw");
    }
    return 0;
}

namespace blackwall::gpu {
namespace {

using Clock = std::chrono::steady_clock;

// Issue #642: a family pre-request lift job is queued in its own job-key
// namespace, salted apart from the manifest pipeline key it pre-requests. The
// sibling's own pooled compile later submits under the manifest key itself, so
// a lift job that had taken that key would refuse that submission and leave the
// caller to compile on the title thread. A failure of a lift job is booked
// against its salted key too, never against the manifest key the real compile
// uses.
constexpr uint64_t kFamilyPrefetchJobSalt = 0xCBF29CE484222325ull;

// Issue #616: the per-thread marker set by the pool's own worker threads.
thread_local bool t_pipeline_worker = false;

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

// Issue #753: the faulted-pipeline list text helpers. A key is exactly sixteen
// lower-case hex digits, and the checksum is the warm manifest's own 64-bit
// FNV-1a digest over the body between the header and the checksum line.
constexpr std::string_view kFaultedListHeader = "# Blackwall faulted pipeline list v1";
constexpr std::string_view kFaultedListChecksumPrefix = "checksum ";

bool ParseFaultedHex16(std::string_view text, uint64_t* out) {
    if (text.size() != 16) return false;
    uint64_t value = 0;
    for (char c : text) {
        uint64_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<uint64_t>(c - 'a' + 10);
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    if (out != nullptr) *out = value;
    return true;
}

bool ParseFaultedDecimal(std::string_view text, uint64_t* out) {
    if (text.empty() || text.size() > 20) return false;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    if (out != nullptr) *out = value;
    return true;
}

// The largest file a list of `cap` keys can occupy, so an oversized or over-cap
// file on disk is refused before it is parsed.
size_t MaxFaultedListFileBytes(uint32_t cap) {
    return 160u + static_cast<size_t>(cap) * 17u;
}

// The keys of a valid list text under `expected_identity`, or false when the
// file is torn, truncated, over-cap, mis-checksummed or another identity.
bool ParseFaultedListText(std::string_view text, uint64_t expected_identity, uint32_t cap,
                          std::vector<uint64_t>* out) {
    out->clear();
    if (text.size() < kFaultedListHeader.size() + 2) return false;
    if (text.compare(0, kFaultedListHeader.size(), kFaultedListHeader) != 0) return false;
    if (text[kFaultedListHeader.size()] != '\n') return false;
    if (text.back() != '\n') return false;
    const size_t trailer_end = text.size() - 1;
    const size_t trailer_at = text.rfind('\n', trailer_end - 1);
    if (trailer_at == std::string_view::npos) return false;
    const std::string_view trailer = text.substr(trailer_at + 1, trailer_end - trailer_at - 1);
    if (trailer.size() != kFaultedListChecksumPrefix.size() + 16) return false;
    if (trailer.compare(0, kFaultedListChecksumPrefix.size(), kFaultedListChecksumPrefix) != 0) {
        return false;
    }
    uint64_t recorded = 0;
    if (!ParseFaultedHex16(trailer.substr(kFaultedListChecksumPrefix.size()), &recorded)) {
        return false;
    }
    const size_t body_start = kFaultedListHeader.size() + 1;
    if (trailer_at < body_start) return false;
    const std::string_view body = text.substr(body_start, trailer_at + 1 - body_start);
    if (WarmManifestDigest64(body.data(), body.size()) != recorded) return false;

    std::vector<std::string_view> lines;
    size_t pos = 0;
    while (pos < body.size()) {
        const size_t newline = body.find('\n', pos);
        if (newline == std::string_view::npos) return false;
        lines.push_back(body.substr(pos, newline - pos));
        pos = newline + 1;
    }
    if (lines.size() < 2) return false;
    constexpr std::string_view kIdentityPrefix = "identity ";
    if (lines[0].size() != kIdentityPrefix.size() + 16 ||
        lines[0].compare(0, kIdentityPrefix.size(), kIdentityPrefix) != 0) {
        return false;
    }
    uint64_t identity = 0;
    if (!ParseFaultedHex16(lines[0].substr(kIdentityPrefix.size()), &identity)) return false;
    if (identity != expected_identity) return false;

    constexpr std::string_view kEntriesPrefix = "entries ";
    if (lines[1].size() <= kEntriesPrefix.size() ||
        lines[1].compare(0, kEntriesPrefix.size(), kEntriesPrefix) != 0) {
        return false;
    }
    const std::string_view counts = lines[1].substr(kEntriesPrefix.size());
    const size_t space = counts.find(' ');
    if (space == std::string_view::npos) return false;
    uint64_t count = 0;
    uint64_t key_bytes = 0;
    if (!ParseFaultedDecimal(counts.substr(0, space), &count)) return false;
    if (!ParseFaultedDecimal(counts.substr(space + 1), &key_bytes)) return false;
    if (count > cap) return false;
    if (lines.size() != 2 + static_cast<size_t>(count)) return false;
    uint64_t actual_bytes = 0;
    for (size_t i = 2; i < lines.size(); ++i) {
        uint64_t key = 0;
        if (!ParseFaultedHex16(lines[i], &key)) {
            out->clear();
            return false;
        }
        actual_bytes += lines[i].size() + 1;
        for (uint64_t seen : *out) {
            if (seen == key) {
                out->clear();
                return false;
            }
        }
        out->push_back(key);
    }
    if (actual_bytes != key_bytes) {
        out->clear();
        return false;
    }
    return true;
}

// Issue #1229: the refusal journal text helpers. The file is one versioned
// header, an `entries <count> <bytes>` line, one record line per refusal and
// an FNV-1a checksum over the body between the header and the checksum line.
// A record line is six space-separated fields: the state digest (16 hex), the
// translator identity digest (16 hex), the failure class (decimal), the refusal
// count (decimal), the reason length (decimal) and the bounded reason itself.
constexpr std::string_view kRefusalJournalHeader =
    "# Blackwall pipeline refusal journal v1";
constexpr std::string_view kRefusalJournalChecksumPrefix = "checksum ";

size_t MaxRefusalJournalFileBytes(uint32_t cap) {
    return 160u + static_cast<size_t>(cap) * 192u;
}

bool ParseRefusalJournalText(std::string_view text, uint32_t cap,
                             std::vector<PipelineRefusalRecord>* out) {
    out->clear();
    if (text.size() < kRefusalJournalHeader.size() + 2) return false;
    if (text.compare(0, kRefusalJournalHeader.size(), kRefusalJournalHeader) != 0) return false;
    if (text[kRefusalJournalHeader.size()] != '\n') return false;
    if (text.back() != '\n') return false;
    const size_t trailer_end = text.size() - 1;
    const size_t trailer_at = text.rfind('\n', trailer_end - 1);
    if (trailer_at == std::string_view::npos) return false;
    const std::string_view trailer = text.substr(trailer_at + 1, trailer_end - trailer_at - 1);
    if (trailer.size() != kRefusalJournalChecksumPrefix.size() + 16) return false;
    if (trailer.compare(0, kRefusalJournalChecksumPrefix.size(), kRefusalJournalChecksumPrefix) !=
        0) {
        return false;
    }
    uint64_t recorded = 0;
    if (!ParseFaultedHex16(trailer.substr(kRefusalJournalChecksumPrefix.size()), &recorded)) {
        return false;
    }
    const size_t body_start = kRefusalJournalHeader.size() + 1;
    if (trailer_at < body_start) return false;
    const std::string_view body = text.substr(body_start, trailer_at + 1 - body_start);
    if (WarmManifestDigest64(body.data(), body.size()) != recorded) return false;

    std::vector<std::string_view> lines;
    size_t pos = 0;
    while (pos < body.size()) {
        const size_t newline = body.find('\n', pos);
        if (newline == std::string_view::npos) return false;
        lines.push_back(body.substr(pos, newline - pos));
        pos = newline + 1;
    }
    if (lines.empty()) return false;
    constexpr std::string_view kEntriesPrefix = "entries ";
    if (lines[0].size() <= kEntriesPrefix.size() ||
        lines[0].compare(0, kEntriesPrefix.size(), kEntriesPrefix) != 0) {
        return false;
    }
    const std::string_view counts = lines[0].substr(kEntriesPrefix.size());
    const size_t space = counts.find(' ');
    if (space == std::string_view::npos) return false;
    uint64_t count = 0;
    uint64_t record_bytes = 0;
    if (!ParseFaultedDecimal(counts.substr(0, space), &count)) return false;
    if (!ParseFaultedDecimal(counts.substr(space + 1), &record_bytes)) return false;
    if (count > cap) return false;
    if (lines.size() != 1 + static_cast<size_t>(count)) return false;
    uint64_t actual_bytes = 0;
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::string_view line = lines[i];
        std::string_view fields[6];
        size_t field = 0;
        size_t start = 0;
        for (;;) {
            const size_t cut = line.find(' ', start);
            if (field >= 6) return false;
            fields[field++] = cut == std::string_view::npos ? line.substr(start)
                                                            : line.substr(start, cut - start);
            if (cut == std::string_view::npos) break;
            start = cut + 1;
        }
        if (field != 6) return false;
        PipelineRefusalRecord record;
        if (!ParseFaultedHex16(fields[0], &record.state_digest)) return false;
        if (!ParseFaultedHex16(fields[1], &record.translator_identity)) return false;
        uint64_t raw_class = 0;
        uint64_t raw_count = 0;
        uint64_t raw_reason_len = 0;
        if (!ParseFaultedDecimal(fields[2], &raw_class)) return false;
        if (!ParseFaultedDecimal(fields[3], &raw_count)) return false;
        if (!ParseFaultedDecimal(fields[4], &raw_reason_len)) return false;
        if (raw_class == 0 || raw_class > static_cast<uint64_t>(PipelineRefusalClass::kOther)) {
            return false;
        }
        if (raw_count == 0 || raw_count > 0xffffffffull) return false;
        if (fields[5].size() != raw_reason_len) return false;
        if (!IsSafePipelineRefusalReason(fields[5])) return false;
        record.failure_class = static_cast<PipelineRefusalClass>(raw_class);
        record.count = static_cast<uint32_t>(raw_count);
        record.reason = std::string(fields[5]);
        for (const PipelineRefusalRecord& seen : *out) {
            if (seen.state_digest == record.state_digest &&
                seen.translator_identity == record.translator_identity) {
                out->clear();
                return false;
            }
        }
        out->push_back(std::move(record));
        actual_bytes += line.size() + 1;
    }
    if (actual_bytes != record_bytes) {
        out->clear();
        return false;
    }
    return true;
}

bool WriteRefusalJournalFile(const std::string& path,
                             const std::vector<PipelineRefusalRecord>& records) {
    if (path.empty()) return false;
    std::string record_lines;
    for (const PipelineRefusalRecord& record : records) {
        record_lines += HexKey(record.state_digest);
        record_lines.push_back(' ');
        record_lines += HexKey(record.translator_identity);
        record_lines.push_back(' ');
        record_lines += std::to_string(static_cast<uint32_t>(record.failure_class));
        record_lines.push_back(' ');
        record_lines += std::to_string(record.count);
        record_lines.push_back(' ');
        record_lines += std::to_string(record.reason.size());
        record_lines.push_back(' ');
        record_lines += record.reason;
        record_lines.push_back('\n');
    }
    std::string body;
    body += "entries ";
    body += std::to_string(records.size());
    body.push_back(' ');
    body += std::to_string(record_lines.size());
    body.push_back('\n');
    body += record_lines;
    std::string text;
    text += kRefusalJournalHeader;
    text.push_back('\n');
    text += body;
    text += kRefusalJournalChecksumPrefix;
    text += HexKey(WarmManifestDigest64(body.data(), body.size()));
    text.push_back('\n');
    return WriteFileAtomicWithRetry(path, text.data(), text.size()).ok;
}

}  // namespace

bool OnPipelineWorkerThread() noexcept { return t_pipeline_worker; }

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

bool PipelineWarmupFromValue(const char* value) {
    // Exact spelling only: the switch is off unless the run asked for it with 1.
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool PipelineFamilyPrefetchFromValue(const char* value) {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

// Issue #996: constant-specialized PSO twins are off unless the switch is "1".
bool PipelineConstSpecializationFromValue(const char* value) {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

// ---------------------------------------------------------------------------
// Issue #753: the faulted-pipeline store
// ---------------------------------------------------------------------------

bool PipelineFaultedListArmedFromValue(const char* value) {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

// ---------------------------------------------------------------------------
// Issue #575: compute compile fault containment
// ---------------------------------------------------------------------------

bool ComputeFaultContainmentFromValue(const char* value) {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

PsoRefusalRecord MakePsoRefusalRecord(uint64_t key, const BwPsoCompileFault& fault) {
    PsoRefusalRecord record;
    record.key = key;
    record.state_digest = fault.state_digest;
    record.shader_hash = fault.shader_hash;
    record.fault_address = fault.fault_address;
    record.module_base = fault.module_base;
    record.module_rva = fault.module_rva;
    record.fault_code = fault.code;
    record.compute_shape = fault.compute_shape;
    std::memcpy(record.what, fault.what, sizeof(record.what));
    record.what[sizeof(record.what) - 1] = '\0';
    std::memcpy(record.module, fault.module, sizeof(record.module));
    record.module[sizeof(record.module) - 1] = '\0';
    return record;
}

PsoRefusalTable::PsoRefusalTable(uint32_t cap) : cap_(cap == 0 ? kDefaultPsoRefusalCap : cap) {}

bool PsoRefusalTable::Record(uint64_t key, const PsoRefusalRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const PsoRefusalRecord& existing : entries_) {
        if (existing.key == key) return false;
    }
    if (entries_.size() >= cap_) {
        entries_.erase(entries_.begin());
        ++stats_.evicted;
    }
    PsoRefusalRecord stored = record;
    stored.key = key;
    entries_.push_back(stored);
    ++stats_.recorded;
    return true;
}

bool PsoRefusalTable::Find(uint64_t key, PsoRefusalRecord* out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const PsoRefusalRecord& existing : entries_) {
        if (existing.key != key) continue;
        ++stats_.hits;
        if (out != nullptr) *out = existing;
        return true;
    }
    return false;
}

uint32_t PsoRefusalTable::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint32_t>(entries_.size());
}

PsoRefusalTableStats PsoRefusalTable::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void PsoRefusalTable::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    stats_ = PsoRefusalTableStats{};
}

// Issue #838: a failed compile is a pipeline fault unless the compile's own
// device-lost query says the device is gone. A successful compile never asks
// the query, so the clean path does no device work and keeps its old answer.
PipelineCompileFailure ClassifyPipelineCompileFailure(const Status& status,
                                                      const PipelineDeviceLostQuery& device_lost) {
    if (status.ok()) return PipelineCompileFailure::kNone;
    if (!device_lost) return PipelineCompileFailure::kPipelineFault;
    bool lost = false;
    try {
        lost = device_lost();
    } catch (...) {
        // A query that cannot answer leaves the failure on the pipeline, which
        // is the accounting the pool had before device-lost awareness.
        lost = false;
    }
    return lost ? PipelineCompileFailure::kDeviceLost : PipelineCompileFailure::kPipelineFault;
}

FaultedPipelineStore::FaultedPipelineStore(std::string path, uint64_t identity, uint32_t cap)
    : path_(std::move(path)),
      identity_(identity),
      cap_(cap == 0 ? kMaxFaultedPipelineKeys : cap) {}

bool FaultedPipelineStore::Load() {
    keys_.clear();
    if (path_.empty()) return false;
    std::ifstream in(path_, std::ios::binary);
    if (!in) return false;  // absent: not a refused file
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0 || static_cast<uint64_t>(size) > MaxFaultedListFileBytes(cap_)) {
        ++stats_.skipped;
        return false;
    }
    in.seekg(0, std::ios::beg);
    std::string text(static_cast<size_t>(size), '\0');
    if (size > 0 && !in.read(text.data(), static_cast<std::streamsize>(size))) {
        ++stats_.skipped;
        return false;
    }
    std::vector<uint64_t> keys;
    if (!ParseFaultedListText(text, identity_, cap_, &keys)) {
        ++stats_.skipped;
        return false;
    }
    keys_ = std::move(keys);
    stats_.loaded += static_cast<uint64_t>(keys_.size());
    return true;
}

bool FaultedPipelineStore::Add(uint64_t key) {
    if (path_.empty()) return false;
    if (std::find(keys_.begin(), keys_.end(), key) != keys_.end()) return false;
    if (keys_.size() >= cap_) {
        keys_.erase(keys_.begin());
        ++stats_.evicted;
    }
    keys_.push_back(key);
    return Save();
}

bool FaultedPipelineStore::Save() {
    if (path_.empty()) return false;
    std::string key_lines;
    for (uint64_t key : keys_) {
        key_lines += HexKey(key);
        key_lines.push_back('\n');
    }
    std::string body;
    body += "identity ";
    body += HexKey(identity_);
    body.push_back('\n');
    body += "entries ";
    body += std::to_string(keys_.size());
    body.push_back(' ');
    body += std::to_string(key_lines.size());
    body.push_back('\n');
    body += key_lines;
    std::string text;
    text += kFaultedListHeader;
    text.push_back('\n');
    text += body;
    text += kFaultedListChecksumPrefix;
    text += HexKey(WarmManifestDigest64(body.data(), body.size()));
    text.push_back('\n');
    const AtomicWriteOutcome outcome = WriteFileAtomicWithRetry(path_, text.data(), text.size());
    if (!outcome.ok) {
        ++stats_.write_failures;
        return false;
    }
    ++stats_.written;
    return true;
}

bool FaultedPipelineStore::Contains(uint64_t key) const {
    return std::find(keys_.begin(), keys_.end(), key) != keys_.end();
}

std::vector<uint64_t> FaultedPipelineStore::Keys() const { return keys_; }

// ---------------------------------------------------------------------------
// Issue #1229: the refusal journal
// ---------------------------------------------------------------------------

const char* PipelineRefusalClassName(PipelineRefusalClass refusal_class) noexcept {
    switch (refusal_class) {
        case PipelineRefusalClass::kLiftFailed: return "lift_failed";
        case PipelineRefusalClass::kMissingBlob: return "missing_blob";
        case PipelineRefusalClass::kOther: return "other";
        case PipelineRefusalClass::kNone: break;
    }
    return "none";
}

PipelineRefusalClass PipelineRefusalClassFromCode(StatusCode code) noexcept {
    if (code == StatusCode::Ok) return PipelineRefusalClass::kNone;
    if (code == StatusCode::IoError) return PipelineRefusalClass::kMissingBlob;
    return PipelineRefusalClass::kLiftFailed;
}

bool IsSafePipelineRefusalReason(std::string_view reason) noexcept {
    if (reason.empty() || reason.size() > kMaxPipelineRefusalReasonChars) return false;
    for (char c : reason) {
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        const bool digit = c >= '0' && c <= '9';
        const bool separator = c == '_' || c == '-' || c == '.' || c == ':' || c == '=';
        if (!letter && !digit && !separator) return false;
    }
    return true;
}

std::string SanitizePipelineRefusalReason(std::string_view reason) {
    std::string out;
    out.reserve(kMaxPipelineRefusalReasonChars);
    for (char c : reason) {
        if (out.size() >= kMaxPipelineRefusalReasonChars) break;
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        const bool digit = c >= '0' && c <= '9';
        const bool separator = c == '_' || c == '-' || c == '.' || c == ':' || c == '=';
        out.push_back((letter || digit || separator) ? c : '_');
    }
    if (out.empty()) out = "unspecified";
    return out;
}

std::string PipelineRefusalReasonFromStatus(const Status& status) {
    std::string reason(PipelineRefusalClassName(PipelineRefusalClassFromCode(status.code)));
    reason.push_back(':');
    reason += StatusCodeName(status.code);
    return SanitizePipelineRefusalReason(reason);
}

PipelineRefusalJournal::PipelineRefusalJournal(std::string path, uint64_t translator_identity,
                                               uint32_t cap)
    : path_(std::move(path)),
      translator_identity_(translator_identity),
      cap_(cap == 0 ? kMaxPipelineRefusalRecords : cap) {}

bool PipelineRefusalJournal::Load() {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.clear();
    if (path_.empty()) return false;
    std::ifstream in(path_, std::ios::binary);
    if (!in) return false;  // absent: not a refused file
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0 || static_cast<uint64_t>(size) > MaxRefusalJournalFileBytes(cap_)) {
        ++stats_.skipped;
        return false;
    }
    in.seekg(0, std::ios::beg);
    std::string text(static_cast<size_t>(size), '\0');
    if (size > 0 && !in.read(text.data(), static_cast<std::streamsize>(size))) {
        ++stats_.skipped;
        return false;
    }
    std::vector<PipelineRefusalRecord> parsed;
    if (!ParseRefusalJournalText(text, cap_, &parsed)) {
        ++stats_.skipped;
        return false;
    }
    for (PipelineRefusalRecord& record : parsed) {
        if (record.translator_identity != translator_identity_) {
            ++stats_.stale;
            continue;
        }
        records_.push_back(std::move(record));
    }
    stats_.loaded += static_cast<uint64_t>(records_.size());
    return true;
}

bool PipelineRefusalJournal::Save() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (path_.empty()) return false;
    if (!WriteRefusalJournalFile(path_, records_)) {
        ++stats_.write_failures;
        return false;
    }
    ++stats_.written;
    return true;
}

bool PipelineRefusalJournal::Record(uint64_t state_digest, PipelineRefusalClass failure_class,
                                    std::string_view reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (path_.empty()) return false;
    const std::string safe_reason = SanitizePipelineRefusalReason(reason);
    const PipelineRefusalClass stored_class =
        failure_class == PipelineRefusalClass::kNone ? PipelineRefusalClass::kOther : failure_class;
    for (PipelineRefusalRecord& existing : records_) {
        if (existing.state_digest != state_digest ||
            existing.translator_identity != translator_identity_) {
            continue;
        }
        existing.failure_class = stored_class;
        existing.reason = safe_reason;
        if (existing.count < 0xffffffffu) ++existing.count;
        if (!WriteRefusalJournalFile(path_, records_)) {
            ++stats_.write_failures;
            return false;
        }
        ++stats_.written;
        return true;
    }
    if (records_.size() >= cap_) {
        records_.erase(records_.begin());
        ++stats_.evicted;
    }
    PipelineRefusalRecord record;
    record.translator_identity = translator_identity_;
    record.state_digest = state_digest;
    record.failure_class = stored_class;
    record.reason = safe_reason;
    record.count = 1;
    records_.push_back(std::move(record));
    if (!WriteRefusalJournalFile(path_, records_)) {
        ++stats_.write_failures;
        return false;
    }
    ++stats_.written;
    return true;
}

bool PipelineRefusalJournal::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.clear();
    if (path_.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::exists(path_, ec)) return true;
    std::filesystem::remove(path_, ec);
    return !ec;
}

bool PipelineRefusalJournal::Find(uint64_t state_digest, PipelineRefusalRecord* out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const PipelineRefusalRecord& record : records_) {
        if (record.state_digest != state_digest) continue;
        if (record.translator_identity != translator_identity_) continue;
        if (out != nullptr) *out = record;
        return true;
    }
    return false;
}

std::vector<PipelineRefusalRecord> PipelineRefusalJournal::Records() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_;
}

PipelineRefusalJournalStats PipelineRefusalJournal::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

bool ResetPipelineRefusalJournal(const std::string& directory) {
    if (directory.empty()) return false;
    PipelineRefusalJournal journal(WarmCacheRefusalJournalPath(directory), 0ull);
    return journal.Reset();
}

// ---------------------------------------------------------------------------
// i378: the pool width the machine decides
// ---------------------------------------------------------------------------

PipelinePoolSizing SizePipelinePoolForMachine(uint32_t logical_processors,
                                              uint64_t physical_ram_bytes) {
    PipelinePoolSizing sizing;
    sizing.logical_processors = logical_processors;
    sizing.physical_ram_bytes = physical_ram_bytes;
    // Three quarters of the logical processors, clamped to
    // [2, kMaxPipelineWorkers]. A machine with no cores reported still gets a
    // pool that can run a compile beside the caller.
    uint64_t steady = static_cast<uint64_t>(logical_processors) * 3ull / 4ull;
    if (steady < 2ull) steady = 2ull;
    if (steady > kMaxPipelineWorkers) steady = kMaxPipelineWorkers;
    sizing.steady_workers = static_cast<uint32_t>(steady);
    // The RAM cap: each worker holds roughly 400-600 MB of driver working set
    // while a compile runs, so the band is what keeps a background burst from
    // thrashing the pagefile. An unreadable size falls to the smallest band.
    if (physical_ram_bytes < 16ull * 1024ull * 1024ull * 1024ull) {
        sizing.ram_cap_workers = 4;
        sizing.ram_band_gib = 16;
    } else if (physical_ram_bytes < 24ull * 1024ull * 1024ull * 1024ull) {
        sizing.ram_cap_workers = 6;
        sizing.ram_band_gib = 24;
    } else if (physical_ram_bytes < 32ull * 1024ull * 1024ull * 1024ull) {
        sizing.ram_cap_workers = 8;
        sizing.ram_band_gib = 32;
    } else if (physical_ram_bytes < 64ull * 1024ull * 1024ull * 1024ull) {
        sizing.ram_cap_workers = 16;
        sizing.ram_band_gib = 64;
    } else {
        sizing.ram_cap_workers = kMaxPipelineWorkers;
        sizing.ram_band_gib = 0;
    }
    sizing.workers = std::min(sizing.steady_workers, sizing.ram_cap_workers);
    return sizing;
}

PipelinePoolMachine QueryPipelinePoolMachine() {
    PipelinePoolMachine machine;
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0) {
        machine.physical_ram_bytes = status.ullTotalPhys;
    }
#endif
    machine.logical_processors =
        static_cast<uint32_t>(QueryHostTopology().processors().size());
    return machine;
}

uint32_t ResolvePipelineWorkers(const char* override_value, uint32_t logical_processors,
                                uint64_t physical_ram_bytes) {
    if (override_value != nullptr && override_value[0] != '\0') {
        return PipelineWorkersFromValue(override_value);
    }
    return SizePipelinePoolForMachine(logical_processors, physical_ram_bytes).workers;
}

// ---------------------------------------------------------------------------
// Issue #1204: the low-RAM host class
// ---------------------------------------------------------------------------

namespace {

std::string LowerAsciiText(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

}  // namespace

const char* HostMemoryClassName(HostMemoryClass host_class) noexcept {
    switch (host_class) {
        case HostMemoryClass::kLowRam: return "low-ram";
        case HostMemoryClass::kStandard: return "standard";
    }
    return "standard";
}

const char* HostMemoryClassModeName(HostMemoryClassMode mode) noexcept {
    switch (mode) {
        case HostMemoryClassMode::kOn: return "on";
        case HostMemoryClassMode::kOff: return "off";
        case HostMemoryClassMode::kAuto: return "auto";
    }
    return "auto";
}

HostMemoryClassMode HostMemoryClassModeFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return HostMemoryClassMode::kAuto;
    const std::string text = LowerAsciiText(value);
    if (text == "on" || text == "1" || text == "true" || text == "yes") {
        return HostMemoryClassMode::kOn;
    }
    if (text == "off" || text == "0" || text == "false" || text == "no") {
        return HostMemoryClassMode::kOff;
    }
    return HostMemoryClassMode::kAuto;
}

HostMemoryClass ClassifyHostMemoryClass(uint64_t physical_ram_bytes) noexcept {
    if (physical_ram_bytes != 0 && physical_ram_bytes < kHostMemoryLowRamThresholdBytes) {
        return HostMemoryClass::kLowRam;
    }
    return HostMemoryClass::kStandard;
}

HostMemoryClassLimits DeriveHostMemoryClassLimits(HostMemoryClassMode mode,
                                                  uint64_t physical_ram_bytes) noexcept {
    HostMemoryClassLimits limits;
    limits.mode = mode;
    if (mode == HostMemoryClassMode::kOff) {
        // Today's constants on every host.
        limits.host_class = HostMemoryClass::kStandard;
        limits.armed = false;
        return limits;
    }
    if (mode == HostMemoryClassMode::kOn) {
        limits.host_class = HostMemoryClass::kLowRam;
        limits.armed = true;
    } else {
        limits.host_class = ClassifyHostMemoryClass(physical_ram_bytes);
        limits.armed = limits.host_class == HostMemoryClass::kLowRam;
    }
    if (limits.armed) {
        limits.idle_release_seconds = kLowRamHostIdleReleaseSeconds;
        limits.spare_heap_trim_arms = true;
        limits.held_pipeline_state_ceiling_bytes = kLowRamHeldPipelineStateCeilingBytes;
    }
    return limits;
}

HostMemoryClassLimits ResolveHostMemoryClassLimits(const char* switch_value,
                                                   uint64_t physical_ram_bytes) {
    return DeriveHostMemoryClassLimits(HostMemoryClassModeFromValue(switch_value),
                                       physical_ram_bytes);
}

uint64_t QueryHostPhysicalRamBytes() noexcept {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0) return status.ullTotalPhys;
#endif
    return 0;
}

HostMemoryClassLimits ResolveHostMemoryClassForProcess() {
    const std::string name(kHostMemoryClassEnvVar);
    const HostMemoryClassLimits limits =
        ResolveHostMemoryClassLimits(std::getenv(name.c_str()), QueryHostPhysicalRamBytes());
    static std::atomic<bool> logged{false};
    bool expected = false;
    if (logged.compare_exchange_strong(expected, true)) {
        const std::string line = FormatHostMemoryClassLine(limits);
        std::fprintf(stderr, "%s\n", line.c_str());
        std::fflush(stderr);
    }
    return limits;
}

std::string FormatHostMemoryClassLine(const HostMemoryClassLimits& limits) {
    char text[256] = {};
    std::snprintf(text, sizeof(text),
                  "[Blackwall][host-memory] class=%s switch=%s armed=%d "
                  "idle_release_seconds=%u spare_heap_trim=%d "
                  "held_pipeline_state_ceiling_bytes=%llu",
                  HostMemoryClassName(limits.host_class),
                  HostMemoryClassModeName(limits.mode), limits.armed ? 1 : 0,
                  limits.idle_release_seconds, limits.spare_heap_trim_arms ? 1 : 0,
                  static_cast<unsigned long long>(limits.held_pipeline_state_ceiling_bytes));
    return std::string(text);
}

// ---------------------------------------------------------------------------
// Issue #525: the in-flight compile job cap and the warm-up worker plan
// ---------------------------------------------------------------------------

namespace {

// The plain-decimal scan the numeric switches share: digits only, saturating at
// `limit` so a long string cannot overflow, and false for an empty string or any
// non-digit. Saturation keeps consuming the digits that follow, so "12x" stays a
// non-number rather than a large one.
bool ParseSaturatedDecimal(const char* value, uint64_t limit, uint64_t* out) {
    if (value == nullptr || value[0] == '\0') return false;
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
        if (parsed >= limit) continue;
        const uint64_t digit = static_cast<uint64_t>(*p - '0');
        if (digit > limit || parsed > (limit - digit) / 10u) {
            parsed = limit;
            continue;
        }
        parsed = parsed * 10u + digit;
        if (parsed > limit) parsed = limit;
    }
    if (out != nullptr) *out = parsed;
    return true;
}

}  // namespace

uint32_t CompileJobCapFromValue(const char* value) {
    uint64_t parsed = 0;
    if (!ParseSaturatedDecimal(value, 1000ull, &parsed)) return kDefaultCompileJobCap;
    // Zero is not a cap; any value past the single-digit ceiling is capped.
    if (parsed == 0) return kDefaultCompileJobCap;
    if (parsed > kMaxCompileJobCap) return kMaxCompileJobCap;
    if (parsed < kMinCompileJobCap) return kMinCompileJobCap;
    return static_cast<uint32_t>(parsed);
}

PipelineCompileJobGate::PipelineCompileJobGate(uint32_t cap) {
    if (cap < kMinCompileJobCap) cap = kMinCompileJobCap;
    if (cap > kMaxCompileJobCap) cap = kMaxCompileJobCap;
    cap_ = cap;
    // Sized once here, so neither acquire path allocates while holding the
    // mutex and the flag table always covers [0, cap()).
    slot_used_.assign(cap_, false);
    unnamed_slots_.reserve(cap_);
}

uint32_t PipelineCompileJobGate::TakeFreeSlotLocked() {
    // A free flag always exists here. Every holder of a slot, numbered or not,
    // owns exactly one true flag and is counted in `in_flight_`, which is at
    // most the cap at this point, so at most cap - 1 flags are set.
    uint32_t slot = 0;
    while (slot < cap_ && slot_used_[slot]) ++slot;
    if (slot >= cap_) slot = 0;  // unreachable while every holder owns one flag
    slot_used_[slot] = true;
    return slot;
}

void PipelineCompileJobGate::Acquire() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (in_flight_ >= cap_) {
        ++contended_;
        // Issue #617: name the compile-gate wait while the watchdog is armed.
#if defined(_WIN32)
        runtime::FrameStallWaitScope frame_stall_wait(
            runtime::StallWaitKind::CompileGateWait, 0, "compile gate slot");
        (void)frame_stall_wait;
#endif
        slots_cv_.wait(lock, [this]() { return in_flight_ < cap_; });
    }
    ++in_flight_;
    in_flight_fast_.store(in_flight_, std::memory_order_relaxed);
#if defined(_WIN32)
    runtime::FrameStallNoteCompileInFlight(1);
#endif
    ++acquisitions_;
    acquisitions_fast_.store(acquisitions_, std::memory_order_relaxed);
    if (in_flight_ > peak_) peak_ = in_flight_;
    // An unnumbered holder owns an index too, kept here so Release hands back
    // the one its own Acquire took and the numbered flags never drift from
    // `in_flight_`.
    unnamed_slots_.push_back(TakeFreeSlotLocked());
}

void PipelineCompileJobGate::Release() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!unnamed_slots_.empty()) {
        const uint32_t slot = unnamed_slots_.back();
        unnamed_slots_.pop_back();
        if (slot < slot_used_.size() && slot_used_[slot]) {
            slot_used_[slot] = false;
            if (in_flight_ != 0) {
                --in_flight_;
                in_flight_fast_.store(in_flight_, std::memory_order_relaxed);
#if defined(_WIN32)
                runtime::FrameStallNoteCompileInFlight(-1);
#endif
            }
        }
    }
    slots_cv_.notify_one();
}

uint32_t PipelineCompileJobGate::AcquireSlot() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (in_flight_ >= cap_) {
        ++contended_;
        // Issue #617: name the compile-gate wait while the watchdog is armed.
#if defined(_WIN32)
        runtime::FrameStallWaitScope frame_stall_wait(
            runtime::StallWaitKind::CompileGateWait, 0, "compile gate slot");
        (void)frame_stall_wait;
#endif
        slots_cv_.wait(lock, [this]() { return in_flight_ < cap_; });
    }
    ++in_flight_;
    in_flight_fast_.store(in_flight_, std::memory_order_relaxed);
#if defined(_WIN32)
    runtime::FrameStallNoteCompileInFlight(1);
#endif
    ++acquisitions_;
    acquisitions_fast_.store(acquisitions_, std::memory_order_relaxed);
    if (in_flight_ > peak_) peak_ = in_flight_;
    return TakeFreeSlotLocked();
}

void PipelineCompileJobGate::ReleaseSlot(uint32_t slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot < slot_used_.size() && slot_used_[slot]) {
        slot_used_[slot] = false;
        if (in_flight_ != 0) {
            --in_flight_;
            in_flight_fast_.store(in_flight_, std::memory_order_relaxed);
#if defined(_WIN32)
            runtime::FrameStallNoteCompileInFlight(-1);
#endif
        }
    }
    slots_cv_.notify_one();
}

uint32_t PipelineCompileJobGate::in_flight() {
    std::lock_guard<std::mutex> lock(mutex_);
    return in_flight_;
}

uint32_t PipelineCompileJobGate::peak() {
    std::lock_guard<std::mutex> lock(mutex_);
    return peak_;
}

uint64_t PipelineCompileJobGate::acquisitions() {
    std::lock_guard<std::mutex> lock(mutex_);
    return acquisitions_;
}

uint64_t PipelineCompileJobGate::contended() {
    std::lock_guard<std::mutex> lock(mutex_);
    return contended_;
}

WarmupWorkerPlan PlanWarmupWorkers(uint32_t requested_workers, uint32_t logical_processors,
                                   uint64_t physical_ram_bytes, uint32_t job_cap) {
    WarmupWorkerPlan plan;
    plan.requested = requested_workers;
    const PipelinePoolSizing machine = SizePipelinePoolForMachine(logical_processors, physical_ram_bytes);
    plan.machine_workers = machine.workers;
    plan.ram_cap_workers = machine.ram_cap_workers;
    plan.job_cap = job_cap < kMinCompileJobCap
                       ? kMinCompileJobCap
                       : (job_cap > kMaxCompileJobCap ? kMaxCompileJobCap : job_cap);
    uint64_t wanted = requested_workers != 0 ? requested_workers : machine.workers;
    uint64_t limit = std::min<uint64_t>(plan.ram_cap_workers, plan.job_cap);
    if (limit < 1) limit = 1;
    if (wanted < 1) wanted = 1;
    if (wanted > limit) wanted = limit;
    plan.workers = static_cast<uint32_t>(wanted);
    return plan;
}

// ---------------------------------------------------------------------------
// Issue #525: the warm-start preload ceiling
// ---------------------------------------------------------------------------

const char* PreloadStopReasonName(PreloadStopReason reason) noexcept {
    switch (reason) {
        case PreloadStopReason::kCardBudget: return "card-budget";
        case PreloadStopReason::kRamHeadroom: return "ram-headroom";
        case PreloadStopReason::kCommitHeadroom: return "commit-headroom";
        case PreloadStopReason::kMemoryReserve: return "memory-reserve";
        case PreloadStopReason::kNone: break;
    }
    return "none";
}

const char* PipelinePreloadIdentityName(PipelinePreloadIdentity identity) noexcept {
    switch (identity) {
        case PipelinePreloadIdentity::kMatched: return "matched";
        case PipelinePreloadIdentity::kMismatch: return "mismatch";
        case PipelinePreloadIdentity::kUnchecked: break;
    }
    return "unchecked";
}

uint32_t PreloadCardTenthsFromValue(const char* value) {
    uint64_t parsed = 0;
    if (!ParseSaturatedDecimal(value, 1000ull, &parsed)) return kDefaultPreloadCardTenths;
    if (parsed == 0) return kDefaultPreloadCardTenths;
    if (parsed > kMaxPreloadCardTenths) return kMaxPreloadCardTenths;
    return static_cast<uint32_t>(parsed);
}

uint64_t PreloadRamFloorBytesFromValue(const char* value) {
    const uint64_t fallback = kDefaultPreloadRamFloorMb * kPreloadBytesPerMiB;
    uint64_t parsed = 0;
    if (!ParseSaturatedDecimal(value, kMaxPreloadRamFloorMb, &parsed)) return fallback;
    if (parsed == 0) return fallback;
    return parsed * kPreloadBytesPerMiB;
}

PreloadMemoryFacts QueryHostPreloadMemoryFacts() {
    PreloadMemoryFacts facts;
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0) {
        facts.free_physical_ram_bytes = static_cast<uint64_t>(status.ullAvailPhys);
        facts.commit_headroom_bytes = static_cast<uint64_t>(status.ullAvailPageFile);
    }
    // The card memory budget the same DXGI query the runtime uses answers: the
    // high-performance adapter's local budget and this process's current use.
    IDXGIFactory1* factory = nullptr;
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
            IDXGIAdapter3* adapter3 = nullptr;
            if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter3))) && adapter3 != nullptr) {
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                                                            &info))) {
                    facts.card_budget_bytes = static_cast<uint64_t>(info.Budget);
                    facts.card_used_bytes = static_cast<uint64_t>(info.CurrentUsage);
                }
                adapter3->Release();
            }
            adapter->Release();
        }
        factory->Release();
    }
#endif
    return facts;
}

WarmStartPreloadCeiling::WarmStartPreloadCeiling(PreloadCeilingLimits limits,
                                                 PreloadMemoryFacts facts)
    : limits_(limits), facts_(facts) {
    if (limits_.card_tenths == 0 || limits_.card_tenths > kMaxPreloadCardTenths) {
        limits_.card_tenths = kDefaultPreloadCardTenths;
    }
    if (limits_.ram_floor_bytes == 0) {
        limits_.ram_floor_bytes = kDefaultPreloadRamFloorMb * kPreloadBytesPerMiB;
    }
    card_used_base_ = facts_.card_used_bytes;
    if (facts_.card_budget_bytes != 0) {
        const uint64_t tenths = limits_.card_tenths;
        card_limit_ = (facts_.card_budget_bytes / 10ull) * tenths +
                      ((facts_.card_budget_bytes % 10ull) * tenths) / 10ull;
    }
}

bool WarmStartPreloadCeiling::Admit(uint64_t bytes) {
    if (stop_ != PreloadStopReason::kNone) {
        ++deferred_count_;
        deferred_bytes_ += bytes;
        return false;
    }
    PreloadStopReason reason = PreloadStopReason::kNone;
    if (card_limit_ != 0) {
        const uint64_t used = card_used_base_ + admitted_bytes_;
        if (used > card_limit_ || bytes > card_limit_ - used) {
            reason = PreloadStopReason::kCardBudget;
        }
    }
    // The headroom floors are charged with what this run has already admitted
    // and with the state being admitted, the same way the card ceiling is: the
    // facts are the snapshot at the start, and each admitted state takes its
    // bytes out of the free headroom too.
    const auto below_floor = [this, bytes](uint64_t headroom) {
        const uint64_t remaining = headroom > admitted_bytes_ ? headroom - admitted_bytes_ : 0ull;
        return remaining < limits_.ram_floor_bytes ||
               bytes > remaining - limits_.ram_floor_bytes;
    };
    if (reason == PreloadStopReason::kNone && facts_.free_physical_ram_bytes != 0 &&
        below_floor(facts_.free_physical_ram_bytes)) {
        reason = PreloadStopReason::kRamHeadroom;
    }
    if (reason == PreloadStopReason::kNone && facts_.commit_headroom_bytes != 0 &&
        below_floor(facts_.commit_headroom_bytes)) {
        reason = PreloadStopReason::kCommitHeadroom;
    }
    if (reason != PreloadStopReason::kNone) {
        stop_ = reason;
        ++deferred_count_;
        deferred_bytes_ += bytes;
        return false;
    }
    // Issue #1204: the low-RAM host class caps the state the book holds. A
    // state that would pass the ceiling is refused and counted here; the stop
    // is not latched, so a later smaller state may still fit.
    if (limits_.held_state_ceiling_bytes != 0) {
        const uint64_t ceiling = limits_.held_state_ceiling_bytes;
        if (admitted_bytes_ > ceiling || bytes > ceiling - admitted_bytes_) {
            ++held_state_refused_;
            held_state_refused_bytes_ += bytes;
            ++deferred_count_;
            deferred_bytes_ += bytes;
            return false;
        }
    }
    admitted_bytes_ += bytes;
    ++admitted_count_;
    return true;
}

std::string WarmStartPreloadCeiling::Describe() const {
    char text[384] = {};
    const unsigned long long floor_mb =
        static_cast<unsigned long long>(limits_.ram_floor_bytes / kPreloadBytesPerMiB);
    const unsigned long long admitted_mb =
        static_cast<unsigned long long>(admitted_bytes_ / kPreloadBytesPerMiB);
    const unsigned long long deferred_mb =
        static_cast<unsigned long long>(deferred_bytes_ / kPreloadBytesPerMiB);
    if (card_limit_ != 0) {
        std::snprintf(text, sizeof(text),
                      "card-budget=%u tenths of the shader-bytes proxy (limit %llu MiB, "
                      "used %llu MiB), ram-floor=%llu MiB, admitted=%llu states/%llu MiB, "
                      "deferred=%llu states/%llu MiB, stop=%s; deferred states load on demand",
                      limits_.card_tenths,
                      static_cast<unsigned long long>(card_limit_ / kPreloadBytesPerMiB),
                      static_cast<unsigned long long>(card_used_bytes() / kPreloadBytesPerMiB),
                      floor_mb, static_cast<unsigned long long>(admitted_count_), admitted_mb,
                      static_cast<unsigned long long>(deferred_count_), deferred_mb,
                      PreloadStopReasonName(stop_));
    } else {
        std::snprintf(text, sizeof(text),
                      "card-budget=unknown, ram-floor=%llu MiB, admitted=%llu states/%llu MiB, "
                      "deferred=%llu states/%llu MiB, stop=%s; deferred states load on demand",
                      floor_mb, static_cast<unsigned long long>(admitted_count_), admitted_mb,
                      static_cast<unsigned long long>(deferred_count_), deferred_mb,
                      PreloadStopReasonName(stop_));
    }
    return std::string(text);
}

// ---------------------------------------------------------------------------
// Issue #593: the per-frame compile wait budget and the free-memory gate
// ---------------------------------------------------------------------------

namespace {

// A plain decimal in [0, ceiling], or zero when the value is unset, empty, an
// unparsable word or zero itself. A value past the ceiling saturates it. The
// switches default to off, so zero is the off answer for every one of them.
uint64_t ParseGateDecimal(const char* value, uint64_t ceiling) {
    if (value == nullptr || value[0] == '\0') return 0;
    uint64_t parsed = 0;
    if (!ParseSaturatedDecimal(value, ceiling, &parsed)) return 0;
    return parsed;
}

}  // namespace

const char* CompileGateReasonName(CompileGateReason reason) noexcept {
    switch (reason) {
        case CompileGateReason::kWaitBudget: return "wait-budget";
        case CompileGateReason::kMemoryReserve: return "memory-reserve";
        case CompileGateReason::kNone: break;
    }
    return "none";
}

uint32_t PipelineFrameBudgetMsFromValue(const char* value) {
    return static_cast<uint32_t>(ParseGateDecimal(value, kMaxPipelineFrameBudgetMs));
}

uint32_t PipelineMemoryReserveMbFromValue(const char* value) {
    return static_cast<uint32_t>(ParseGateDecimal(value, kMaxPipelineMemoryReserveMb));
}

uint64_t PipelineLargeCompileBytesFromValue(const char* value) {
    const uint64_t parsed = ParseGateDecimal(value, kMaxPipelineLargeCompileKb);
    if (parsed == 0) return kDefaultLargeCompileBytes;
    return parsed * 1024ull;
}

// ---------------------------------------------------------------------------
// Issue #997: cull-chain PSO protection and multi-frame compile grace
// ---------------------------------------------------------------------------

const char* PsoChainRoleName(PsoChainRole role) noexcept {
    switch (role) {
        case PsoChainRole::kDepthPyramid: return "depth-pyramid";
        case PsoChainRole::kOcclusionCull: return "occlusion-cull";
        case PsoChainRole::kNone: break;
    }
    return "none";
}

bool IsCullChainRole(PsoChainRole role) noexcept {
    return role == PsoChainRole::kDepthPyramid || role == PsoChainRole::kOcclusionCull;
}

bool PsoCullChainProtectFromValue(const char* value) {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

bool PsoDropAllowed(PsoChainRole role, bool protection_armed) noexcept {
    // With protection off every state keeps the drop policy it had; with it armed
    // a cull-chain state may never be dropped or skipped.
    if (!protection_armed) return true;
    return !IsCullChainRole(role);
}

uint32_t PipelineCompileGraceFramesFromValue(const char* value) {
    return static_cast<uint32_t>(ParseGateDecimal(value, kMaxPipelineCompileGraceFrames));
}

uint32_t PipelineCompileGraceMsFromValue(const char* value) {
    return static_cast<uint32_t>(ParseGateDecimal(value, kMaxPipelineCompileGraceMs));
}

const char* CompileGraceOutcomeName(CompileGraceOutcome outcome) noexcept {
    switch (outcome) {
        case CompileGraceOutcome::kProtected: return "protected";
        case CompileGraceOutcome::kHeld: return "held";
        case CompileGraceOutcome::kPromoted: return "promoted";
        case CompileGraceOutcome::kExpired: return "expired";
        case CompileGraceOutcome::kOff: break;
    }
    return "off";
}

PipelineCompileGrace::PipelineCompileGrace(CompileGraceLimits limits,
                                           bool cull_chain_protection_armed,
                                           uint64_t max_holds)
    : limits_(limits),
      cull_chain_protection_armed_(cull_chain_protection_armed),
      max_holds_(max_holds == 0 ? kDefaultCompileGraceHolds : max_holds) {
    // A limit past its switch ceiling is capped, so a caller that hands the raw
    // values over gets the published bound.
    if (limits_.max_frames > kMaxPipelineCompileGraceFrames) {
        limits_.max_frames = kMaxPipelineCompileGraceFrames;
    }
    if (limits_.grace_ms > kMaxPipelineCompileGraceMs) {
        limits_.grace_ms = kMaxPipelineCompileGraceMs;
    }
}

bool PipelineCompileGrace::WindowExpired(const HeldDraw& hold, uint64_t frame,
                                         uint64_t now_ms) const noexcept {
    if (limits_.max_frames != 0 && frame >= hold.frame &&
        frame - hold.frame >= limits_.max_frames) {
        return true;
    }
    if (limits_.grace_ms != 0 && now_ms >= hold.since_ms &&
        now_ms - hold.since_ms >= limits_.grace_ms) {
        return true;
    }
    return false;
}

void PipelineCompileGrace::EraseLocked(uint64_t key) {
    if (holds_.erase(key) == 0) return;
    for (auto it = order_.begin(); it != order_.end(); ++it) {
        if (*it == key) {
            order_.erase(it);
            break;
        }
    }
    if (stats_.active > 0) --stats_.active;
}

std::vector<uint64_t> PipelineCompileGrace::BeginFrame(uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++frame_;
    std::vector<uint64_t> expired;
    // Walk the hold order so expiry is reported in the order the draws were
    // held, and every hold whose frame or millisecond bound has run out goes.
    for (auto it = order_.begin(); it != order_.end();) {
        const auto hold = holds_.find(*it);
        if (hold == holds_.end()) {
            it = order_.erase(it);
            continue;
        }
        if (!WindowExpired(hold->second, frame_, now_ms)) {
            ++it;
            continue;
        }
        expired.push_back(*it);
        holds_.erase(hold);
        it = order_.erase(it);
        if (stats_.active > 0) --stats_.active;
        ++stats_.expired;
    }
    return expired;
}

CompileGraceOutcome PipelineCompileGrace::Hold(uint64_t key, PsoChainRole role,
                                               uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A cull-chain draw under armed protection is never dropped, with or without
    // the grace window: it is counted as a protected hold and answered at once.
    if (!PsoDropAllowed(role, cull_chain_protection_armed_)) {
        ++stats_.protected_holds;
        return CompileGraceOutcome::kProtected;
    }
    if (!armed()) return CompileGraceOutcome::kOff;
    const auto held = holds_.find(key);
    if (held != holds_.end()) {
        if (WindowExpired(held->second, frame_, now_ms)) {
            EraseLocked(key);
            ++stats_.expired;
            return CompileGraceOutcome::kExpired;
        }
        return CompileGraceOutcome::kHeld;
    }
    // A new draw past the hold cap drops the oldest hold first, counted expired,
    // so the grace never grows without bound.
    while (holds_.size() >= max_holds_ && !order_.empty()) {
        const uint64_t oldest = order_.front();
        EraseLocked(oldest);
        ++stats_.evicted;
        ++stats_.expired;
    }
    HeldDraw hold;
    hold.frame = frame_;
    hold.since_ms = now_ms;
    holds_.emplace(key, hold);
    order_.push_back(key);
    ++stats_.held;
    ++stats_.active;
    return CompileGraceOutcome::kHeld;
}

CompileGraceOutcome PipelineCompileGrace::Promote(uint64_t key, PsoChainRole role) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto held = holds_.find(key);
    if (held == holds_.end()) {
        if (!PsoDropAllowed(role, cull_chain_protection_armed_)) {
            return CompileGraceOutcome::kProtected;
        }
        return CompileGraceOutcome::kOff;
    }
    // The compile finished: a hold whose frame window already ran out expires
    // rather than promoting, so the window is the bound it states. The
    // millisecond bound is read by BeginFrame and Poll, which carry the clock.
    if (limits_.max_frames != 0 && frame_ >= held->second.frame &&
        frame_ - held->second.frame >= limits_.max_frames) {
        EraseLocked(key);
        ++stats_.expired;
        return CompileGraceOutcome::kExpired;
    }
    EraseLocked(key);
    ++stats_.promoted;
    return CompileGraceOutcome::kPromoted;
}

CompileGraceOutcome PipelineCompileGrace::Poll(uint64_t key, uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto held = holds_.find(key);
    if (held == holds_.end()) return CompileGraceOutcome::kOff;
    if (WindowExpired(held->second, frame_, now_ms)) {
        EraseLocked(key);
        ++stats_.expired;
        return CompileGraceOutcome::kExpired;
    }
    return CompileGraceOutcome::kHeld;
}

bool PipelineCompileGrace::IsHeld(uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return holds_.count(key) != 0;
}

std::vector<uint64_t> PipelineCompileGrace::HeldKeys() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::vector<uint64_t>(order_.begin(), order_.end());
}

uint64_t PipelineCompileGrace::frame() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_;
}

CompileGraceStats PipelineCompileGrace::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void PipelineCompileGrace::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    holds_.clear();
    order_.clear();
    frame_ = 0;
    stats_ = {};
}

CompileGateReason EvaluateCompileMemoryGate(uint64_t compile_bytes,
                                            uint64_t free_memory_bytes,
                                            uint64_t large_compile_bytes,
                                            uint64_t memory_reserve_bytes) noexcept {
    if (memory_reserve_bytes == 0) return CompileGateReason::kNone;
    if (large_compile_bytes == 0) large_compile_bytes = kDefaultLargeCompileBytes;
    if (compile_bytes < large_compile_bytes) return CompileGateReason::kNone;
    // An unknown free figure never refuses, and free memory exactly at the
    // reserve passes: the gate refuses only below it.
    if (free_memory_bytes == 0 || free_memory_bytes >= memory_reserve_bytes) {
        return CompileGateReason::kNone;
    }
    return CompileGateReason::kMemoryReserve;
}

uint64_t QueryHostPipelineFreeMemoryBytes() {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0) {
        return static_cast<uint64_t>(status.ullAvailPhys);
    }
#endif
    return 0;
}

PipelineFrameGate::PipelineFrameGate(PipelineFrameGateLimits limits,
                                     PipelineFreeMemoryQuery free_memory) {
    budget_us_ = static_cast<uint64_t>(limits.frame_budget_ms) * 1000ull;
    memory_reserve_bytes_ = limits.memory_reserve_bytes;
    large_compile_bytes_ = limits.large_compile_bytes == 0 ? kDefaultLargeCompileBytes
                                                          : limits.large_compile_bytes;
    free_memory_ = free_memory ? std::move(free_memory) : PipelineFreeMemoryQuery();
}

void PipelineFrameGate::BeginFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    waited_this_frame_us_ = 0;
    deferred_keys_.clear();
    ++stats_.frames;
}

CompileGateReason PipelineFrameGate::AdmitCompile(uint64_t compile_bytes) {
    uint64_t free_bytes = 0;
    if (free_memory_) {
        try {
            free_bytes = free_memory_();
        } catch (...) {
            free_bytes = 0;
        }
    }
    return AdmitCompileWithFreeMemory(compile_bytes, free_bytes);
}

CompileGateReason PipelineFrameGate::AdmitCompileWithFreeMemory(uint64_t compile_bytes,
                                                                uint64_t free_memory_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.gate_checks;
    const CompileGateReason reason = EvaluateCompileMemoryGate(
        compile_bytes, free_memory_bytes, large_compile_bytes_, memory_reserve_bytes_);
    if (reason == CompileGateReason::kNone) {
        ++stats_.gate_passes;
    } else {
        ++stats_.gate_refusals;
    }
    return reason;
}

uint64_t PipelineFrameGate::RemainingWaitBudgetMicros() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (budget_us_ == 0) return std::numeric_limits<uint64_t>::max();
    return waited_this_frame_us_ >= budget_us_ ? 0ull : budget_us_ - waited_this_frame_us_;
}

uint64_t PipelineFrameGate::waited_this_frame_us() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return waited_this_frame_us_;
}

void PipelineFrameGate::NoteWait(uint64_t waited_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    waited_this_frame_us_ += waited_us;
    ++stats_.waits;
    stats_.wait_micros += waited_us;
}

void PipelineFrameGate::NoteDeferral(uint64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);
    deferred_keys_.push_back(key);
    ++stats_.deferrals;
}

std::vector<uint64_t> PipelineFrameGate::DeferredKeys() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return deferred_keys_;
}

PipelineFrameGateStats PipelineFrameGate::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// Issue #932: the deferred builds of a pooled compile
// ---------------------------------------------------------------------------

PipelineDeferredBuilds::PipelineDeferredBuilds(uint32_t cap)
    : cap_(cap == 0 ? kDefaultDeferredBuildsCap : cap) {}

std::shared_ptr<void> PipelineDeferredBuilds::Find(uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = holders_.find(key);
    return it == holders_.end() ? std::shared_ptr<void>() : it->second;
}

void PipelineDeferredBuilds::Keep(uint64_t key, std::shared_ptr<void> holder) {
    if (!holder) return;
    // A dropped holder is released after the lock is let go, so a holder's
    // destructor never runs under the store's mutex.
    std::shared_ptr<void> dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto existing = holders_.find(key);
        if (existing != holders_.end()) {
            // Replacing a holder keeps the key's place in the eviction order.
            dropped = std::move(existing->second);
            existing->second = std::move(holder);
            ++kept_;
            return;
        }
        while (holders_.size() >= cap_ && !order_.empty()) {
            const uint64_t oldest = order_.front();
            order_.pop_front();
            const auto it = holders_.find(oldest);
            if (it == holders_.end()) continue;
            dropped = std::move(it->second);
            holders_.erase(it);
            ++evicted_;
        }
        holders_.emplace(key, std::move(holder));
        order_.push_back(key);
        ++kept_;
    }
}

std::shared_ptr<void> PipelineDeferredBuilds::Take(uint64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = holders_.find(key);
    if (it == holders_.end()) return std::shared_ptr<void>();
    std::shared_ptr<void> holder = std::move(it->second);
    holders_.erase(it);
    order_.erase(std::remove(order_.begin(), order_.end(), key), order_.end());
    ++taken_;
    return holder;
}

void PipelineDeferredBuilds::Forget(uint64_t key) {
    std::shared_ptr<void> dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = holders_.find(key);
        if (it == holders_.end()) return;
        dropped = std::move(it->second);
        holders_.erase(it);
        order_.erase(std::remove(order_.begin(), order_.end(), key), order_.end());
    }
}

uint32_t PipelineDeferredBuilds::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint32_t>(holders_.size());
}

uint64_t PipelineDeferredBuilds::kept() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return kept_;
}

uint64_t PipelineDeferredBuilds::taken() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return taken_;
}

uint64_t PipelineDeferredBuilds::evicted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return evicted_;
}

// ---------------------------------------------------------------------------
// Issue #1173: the pooled compile fault boundary hooks
// ---------------------------------------------------------------------------

namespace {

std::atomic<int32_t> g_pooled_compile_throw_arm{0};
std::atomic<int32_t> g_pooled_compile_fault_arm{0};

}  // namespace

bool PooledCompileThrowArmedForTest() {
    return g_pooled_compile_throw_arm.exchange(0, std::memory_order_relaxed) != 0;
}

bool PooledCompileFaultArmedForTest() {
    return g_pooled_compile_fault_arm.exchange(0, std::memory_order_relaxed) != 0;
}

void ArmPooledCompileThrowForTest() {
    g_pooled_compile_throw_arm.store(1, std::memory_order_relaxed);
}

void ArmPooledCompileFaultForTest() {
    g_pooled_compile_fault_arm.store(1, std::memory_order_relaxed);
}

namespace {

// Issue #1173: whether a pooled compile callback runs under the structured
// exception guard. The switch is the one the driver call already reads, so
// `off` leaves the boundary the bare call it was before this issue and the
// guard on (the default) contains a fault in a translate or compile callback
// the way it contains one inside the driver. A throw is caught either way.
bool PoolCompileGuardEnabled() {
    static const bool enabled = []() {
        const std::string name(kPsoCompilerGuardEnvVar);
        return BwPsoGuardPolicyFromValue(std::getenv(name.c_str())).enabled != 0;
    }();
    return enabled;
}

}  // namespace

// ---------------------------------------------------------------------------
// PipelineWorkerPool
// ---------------------------------------------------------------------------

struct PipelineWorkerPool::Impl {
    enum class State { kQueued, kRunning, kDone, kFailed };

    struct Job {
        Compile compile;
        PipelineDeviceLostQuery device_lost;
        State state = State::kQueued;
        Status status;
    };

    Impl(uint32_t workers, uint32_t wait, uint64_t slow, uint32_t strikes,
         const std::string& faulted_directory, uint64_t faulted_identity)
        : wait_ms(wait), slow_micros(slow), bad_strikes(strikes == 0 ? 1u : strikes) {
        // Issue #753: the faulted-pipeline list is read at pool construction,
        // before any worker can run, and its keys join the bad set, so the
        // first wait for a key another run found faulted answers bad with no
        // compile. The 256-key default cap is the store's own.
        if (!faulted_directory.empty()) {
            const uint64_t identity =
                faulted_identity == 0 ? WarmCacheIdentity() : faulted_identity;
            faulted = FaultedPipelineStore(WarmCacheFaultedListPath(faulted_directory), identity);
            if (faulted.Load()) {
                for (uint64_t key : faulted.Keys()) bad.insert(key);
            }
        }
        const uint32_t count = std::min(std::max(workers, 1u), kMaxPipelineWorkers);
        // F52: the pool's workers are the runner's own long-lived threads, so the
        // placement switch has a production consumer here. With placement off
        // the service answers unplaced entries and ApplyThreadPlacement asks the
        // OS for nothing, so the pool is the pool it was.
        const PlacementPlan plan =
            ThreadPlacementService::Instance().Plan({ThreadRequest{ThreadRole::JobWorker, count}});
        const PriorityMode demand = PriorityDemandFromEnvironment();
        for (uint32_t i = 0; i < count; ++i) {
            const ThreadPlacement placement =
                i < plan.placements.size() ? plan.placements[i] : ThreadPlacement{};
            threads.emplace_back([this, placement, demand]() {
                // Issue #616: the marker a bounded compile reads to name its
                // submitter as a pool worker.
                t_pipeline_worker = true;
                // Issue #1001: with soft CPU-set partitioning armed, a shader
                // compile worker takes the background set through
                // SetThreadSelectedCpuSets and never a hard affinity mask. With
                // the switch off the existing placement path is unchanged.
                blackwall::SoftCpuSetState cpu_set_state;
                const bool soft_cpuset =
                    blackwall::SoftCpuSetPartitionEnabledFromEnvironment();
                bool soft_cpuset_applied = false;
                if (soft_cpuset) {
                    const blackwall::CpuTopology topology =
                        blackwall::ThreadPlacementService::Instance().Topology();
                    const blackwall::SoftCpuSetPartition partition =
                        blackwall::PlanSoftCpuSetPartition(topology);
                    if (partition.complete()) {
                        soft_cpuset_applied = blackwall::ApplyHostSoftCpuSetPartition(
                            partition, blackwall::SoftCpuSetGroup::Background, nullptr,
                            &cpu_set_state).applied;
                    }
                }
                if (!soft_cpuset_applied) {
                    // A null handle places the calling thread, which is this
                    // worker for its whole life.
                    ApplyThreadPlacement(placement);
                }
                if (demand == PriorityMode::Demand) {
                    // Demand mode demotes the worker below the render thread so a
                    // CPU-bound rig never runs a pipeline compile ahead of it.
                    ApplyThreadPriority(PriorityMode::Demand, ThreadRole::JobWorker);
                }
                WorkerLoop();
                if (soft_cpuset_applied) {
                    (void)blackwall::RestoreHostSoftCpuSetSelection(&cpu_set_state);
                }
            });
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

    // Issue #997: callback with `mutex` held: whether `key` is a cull-chain state
    // under armed protection, which the drop and skip policies never drop.
    bool ProtectedLocked(uint64_t key) const {
        if (!cull_chain_protection_armed) return false;
        const auto it = cull_chain_roles.find(key);
        return it != cull_chain_roles.end() && IsCullChainRole(it->second);
    }

    void NoteFailureLocked(uint64_t key) {
        uint32_t& count = strikes[key];
        ++count;
        if (count >= bad_strikes && bad.insert(key).second) {
            bad_marks.fetch_add(1, std::memory_order_relaxed);
            // Issue #753: a key that becomes bad is a faulted pipeline for this
            // warm identity, so it is appended to the store and the list is
            // replaced atomically. A clean compile never reaches this path.
            if (faulted.armed()) faulted.Add(key);
        }
    }

    // Issue #1173: a compile that faulted or threw is remembered bad on the
    // first one, whatever the strike count, so a key whose callback cannot run
    // is refused on the next submission instead of parking a gate again.
    void ForceBadLocked(uint64_t key) {
        if (bad.insert(key).second) {
            bad_marks.fetch_add(1, std::memory_order_relaxed);
            if (faulted.armed()) faulted.Add(key);
        }
    }

    void FinishLocked(uint64_t key, Job& job, const Status& status, uint64_t elapsed_us,
                      PipelineCompileFailure failure, bool compile_faulted = false) {
        job.state = status.ok() ? State::kDone : State::kFailed;
        job.status = status;
        job.compile = nullptr;
        job.device_lost = nullptr;
        build_micros.fetch_add(elapsed_us, std::memory_order_relaxed);
        if (status.ok()) {
            compiled.fetch_add(1, std::memory_order_relaxed);
        } else {
            failed.fetch_add(1, std::memory_order_relaxed);
            if (failure == PipelineCompileFailure::kDeviceLost) {
                // Issue #838: a lost device is not the pipeline's fault. Record
                // no strike, keep the key out of the bad set and write nothing
                // to the faulted store; mark it excluded for this run only, so
                // the next run under the same warm identity retries it once.
                device_lost_failures.fetch_add(1, std::memory_order_relaxed);
                if (device_lost_excluded_keys.insert(key).second) {
                    device_lost_excluded.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                pipeline_faults.fetch_add(1, std::memory_order_relaxed);
                // Issue #1173: the faulting or throwing compile already forced
                // the key bad; the plain failure path keeps its strike policy.
                if (!compile_faulted) NoteFailureLocked(key);
            }
        }
        if (failure != PipelineCompileFailure::kDeviceLost && elapsed_us >= slow_micros) {
            if (slow.insert(key).second) slow_marks.fetch_add(1, std::memory_order_relaxed);
        }
        done_cv.notify_all();
    }

    void DoCompile(uint64_t key, Compile compile, PipelineDeviceLostQuery device_lost) {
        const Clock::time_point start = Clock::now();
        Status status;
        bool compile_faulted = false;
        if (!compile) {
            status = Status::Error(StatusCode::NotImplemented, "no compile was supplied");
        } else {
            // Issue #1173: the callback runs with the guard's plain-C context
            // shape, so a fault in the callback is contained and a throw from
            // it is caught in the body instead of stranding the waiters.
            PooledCompileCall call;
            call.compile = &compile;
            BwPsoCompileFault fault{};
            if (PoolCompileGuardEnabled()) {
                BwPsoGuardedCompile(&::BwPooledCompileBody, &call, "pooled pipeline compile", key,
                                    0, &fault);
            } else {
                ::BwPooledCompileBody(&call);
            }
            status = call.status;
            compile_faulted = fault.handled != 0 || call.threw != 0;
            if (fault.handled != 0) {
                status = Status::Error(StatusCode::DeviceError,
                                       "pooled pipeline compile faulted");
            }
        }
        const uint64_t elapsed = MicrosSince(start);
        // The query runs outside the lock: it asks the device object, not the
        // pool, and a device query that blocks must not hold the pool's mutex.
        // A compile that faulted or threw is charged to the pipeline, never to
        // a lost device, and the query is not asked for it.
        const PipelineCompileFailure failure =
            compile_faulted ? PipelineCompileFailure::kPipelineFault
                            : ClassifyPipelineCompileFailure(status, device_lost);
        std::lock_guard<std::mutex> lock(mutex);
        if (compile_faulted) {
            // Issue #1173: count the throw or fault once and mark the key bad
            // at once, whether or not the job record still exists.
            compile_throws.fetch_add(1, std::memory_order_relaxed);
            ForceBadLocked(key);
        }
        auto it = jobs.find(key);
        if (it == jobs.end()) return;
        FinishLocked(key, it->second, status, elapsed, failure, compile_faulted);
    }

    void WorkerLoop() {
        for (;;) {
            uint64_t key = 0;
            Compile compile;
            PipelineDeviceLostQuery device_lost;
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
                if (bad.count(key) != 0 && !ProtectedLocked(key)) {
                    skipped_bad.fetch_add(1, std::memory_order_relaxed);
                    it->second.state = State::kFailed;
                    it->second.status = Status::Error(StatusCode::UnsupportedFormat,
                                                      "pipeline is remembered as bad");
                    it->second.compile = nullptr;
                    --active;
                    done_cv.notify_all();
                    continue;
                }
                // i378: the caller may have compiled the key itself
                // (`CompileNow`) while the job was still queued here, which
                // cleared its compile. The job is recorded already; running a
                // null compile here would record a failure that never
                // happened and strike a state that built.
                if (it->second.compile == nullptr) {
                    --active;
                    done_cv.notify_all();
                    continue;
                }
                it->second.state = State::kRunning;
                compile = std::move(it->second.compile);
                // Issue #1016: the job's compile is claimed here, under the
                // mutex. Clearing it is what tells `CompileNow` this worker owns
                // the key, so the state is compiled once and `FinishLocked` runs
                // once for it.
                it->second.compile = nullptr;
                device_lost = std::move(it->second.device_lost);
            }
            DoCompile(key, std::move(compile), std::move(device_lost));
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
    // Issue #838: keys excluded for this run because their compile failed by
    // device loss. Never loaded from or written to the faulted store.
    std::set<uint64_t> device_lost_excluded_keys;
    // Issue #997: the cull-chain roles tagged on pipeline keys and the class B
    // protection switch. A tagged key is never dropped or skipped while armed.
    std::unordered_map<uint64_t, PsoChainRole> cull_chain_roles;
    bool cull_chain_protection_armed = false;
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
    std::atomic<uint64_t> pipeline_faults{0};
    std::atomic<uint64_t> device_lost_failures{0};
    std::atomic<uint64_t> device_lost_excluded{0};
    std::atomic<uint64_t> device_lost_skips{0};
    // Issue #839: bumped under `mutex` each time a wait's device-removed poll
    // answers true, so every waiter parked at that moment wakes with the
    // device-removed status. An await that starts later captures the epoch it
    // starts under and is not answered by an earlier removal.
    uint64_t removal_epoch = 0;
    std::atomic<uint64_t> removal_wakes{0};
    std::atomic<uint64_t> poll_iterations{0};
    // Issue #593: total parked wait time in microseconds and the awaits the
    // frame wait budget deferred.
    std::atomic<uint64_t> wait_micros{0};
    std::atomic<uint64_t> deferred{0};
    FaultedPipelineStore faulted;
    // Issue #642: the shader-family pre-request. The index is its own lock;
    // the armed flag and the families already pre-requested sit under `mutex`.
    PipelineFamilyIndex families;
    std::set<uint64_t> family_prefetched;
    bool family_prefetch_armed = false;
    std::atomic<uint64_t> family_hits{0};
    std::atomic<uint64_t> family_queued{0};
    std::atomic<uint64_t> family_queue_refused{0};
    std::atomic<uint64_t> family_cap_spilled{0};
    // Issue #1173: the pooled compiles that faulted or threw.
    std::atomic<uint64_t> compile_throws{0};
};

PipelineWorkerPool::PipelineWorkerPool(uint32_t workers, uint32_t wait_ms, uint64_t slow_micros,
                                       uint32_t bad_strikes, const std::string& faulted_directory,
                                       uint64_t faulted_identity, bool faulted_store_enabled)
    : wait_ms_(wait_ms) {
    // Issue #753: the store is armed by the switch and sits beside the warm
    // manifest, in the book directory. The explicit directory a warm-up passes
    // wins over BLACKWALL_PIPELINE_BOOK; with the switch off nothing is read
    // and nothing is written. Issue #576: a pool built with the store disabled
    // (the preload pool) reads and writes nothing even when the switch is on.
    std::string directory;
    const std::string armed_name(kPipelineFaultedListEnvVar);
    if (faulted_store_enabled &&
        PipelineFaultedListArmedFromValue(std::getenv(armed_name.c_str()))) {
        directory = faulted_directory;
        if (directory.empty()) {
            const std::string book_name(kPipelineBookEnvVar);
            directory = PipelineBookFromValue(std::getenv(book_name.c_str()));
        }
    }
    impl_ = std::make_unique<Impl>(workers, wait_ms, slow_micros, bad_strikes, directory,
                                   faulted_identity);
}

PipelineWorkerPool::~PipelineWorkerPool() = default;

bool PipelineWorkerPool::Submit(uint64_t key, Compile compile,
                                PipelineDeviceLostQuery device_lost) {
    // Issue #1173: a submission with no compile is refused here, not queued.
    // A queued job with a null callback would be skipped as already claimed by
    // a caller compile and would never finish, parking every waiter on the key.
    if (!compile) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->bad.count(key) != 0 && !impl_->ProtectedLocked(key)) {
        impl_->skipped_bad.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (impl_->device_lost_excluded_keys.count(key) != 0) {
        impl_->device_lost_skips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (impl_->jobs.count(key) != 0) return false;
    Impl::Job job;
    job.compile = std::move(compile);
    job.device_lost = std::move(device_lost);
    impl_->jobs.emplace(key, std::move(job));
    impl_->queue.push_back(key);
    impl_->submitted.fetch_add(1, std::memory_order_relaxed);
    impl_->queue_cv.notify_one();
    return true;
}

bool PipelineWorkerPool::RecordFamily(const PipelineFamilyKey& key) {
    bool spilled = false;
    const bool added = impl_->families.Record(key, &spilled);
    if (spilled) impl_->family_cap_spilled.fetch_add(1, std::memory_order_relaxed);
    return added;
}

uint64_t PipelineWorkerPool::RecordFamilyBook(const std::vector<PipelineBookEntry>& book) {
    uint64_t added = 0;
    for (const PipelineBookEntry& entry : book) {
        if (!entry.kind.empty() && entry.kind != "graphics") continue;
        if (RecordFamily(PipelineFamilyKey{entry.key, entry.vs_digest})) ++added;
    }
    return added;
}

void PipelineWorkerPool::SetFamilyPrefetchArmed(bool armed) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->family_prefetch_armed = armed;
}

bool PipelineWorkerPool::FamilyPrefetchArmed() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->family_prefetch_armed;
}

bool PipelineWorkerPool::SubmitWithFamily(uint64_t key, Compile compile,
                                          const FamilyCompileFactory& sibling_compile,
                                          PipelineDeviceLostQuery device_lost, uint64_t family_key) {
    // Off is Submit exactly: no family lookup, no counter, no sibling.
    if (!FamilyPrefetchArmed()) {
        return Submit(key, std::move(compile), std::move(device_lost));
    }
    std::vector<uint64_t> siblings;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->bad.count(key) != 0) {
            impl_->skipped_bad.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (impl_->device_lost_excluded_keys.count(key) != 0) {
            impl_->device_lost_skips.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (impl_->jobs.count(key) != 0) return false;
        Impl::Job job;
        job.compile = std::move(compile);
        job.device_lost = std::move(device_lost);
        impl_->jobs.emplace(key, std::move(job));
        impl_->queue.push_back(key);
        impl_->submitted.fetch_add(1, std::memory_order_relaxed);
        impl_->queue_cv.notify_one();
        // The first accepted submission of a shader family pre-requests the
        // siblings recorded for it. The family is marked looked at either way,
        // so a later submission does not queue the same siblings again.
        // The family record is named by `family_key` when the caller keeps a
        // pool key separate from the manifest pipeline key (the COM proxy
        // path does); zero falls back to the pool key.
        const uint64_t lookup_key = family_key == 0 ? key : family_key;
        const uint64_t shader = impl_->families.ShaderOf(lookup_key);
        if (shader != 0 && impl_->family_prefetched.insert(shader).second) {
            const std::vector<uint64_t> recorded = impl_->families.Siblings(shader, lookup_key);
            for (uint64_t sibling : recorded) {
                if (impl_->bad.count(sibling) != 0 ||
                    impl_->device_lost_excluded_keys.count(sibling) != 0 ||
                    impl_->jobs.count(sibling) != 0) {
                    impl_->family_queue_refused.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                siblings.push_back(sibling);
            }
            if (!siblings.empty()) {
                impl_->family_hits.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (siblings.empty()) return true;
    // Build each sibling compile outside the pool lock: the factory may take
    // its own lock or touch its own state, and no pool work waits on it.
    std::vector<std::pair<uint64_t, Compile>> ready;
    ready.reserve(siblings.size());
    for (uint64_t sibling : siblings) {
        Compile built;
        // Issue #1173: a factory that throws refuses that sibling and leaves
        // every other one queued; the throwing key is never left half-built.
        try {
            built = sibling_compile ? sibling_compile(sibling) : Compile{};
        } catch (...) {
            built = Compile{};
        }
        if (!built) {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->family_queue_refused.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        ready.emplace_back(sibling, std::move(built));
    }
    if (ready.empty()) return true;
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto& pending : ready) {
            const uint64_t sibling = pending.first;
            const uint64_t job_key = sibling ^ kFamilyPrefetchJobSalt;
            if (impl_->bad.count(sibling) != 0 ||
                impl_->device_lost_excluded_keys.count(sibling) != 0 ||
                impl_->jobs.count(sibling) != 0 || impl_->jobs.count(job_key) != 0) {
                impl_->family_queue_refused.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            Impl::Job sibling_job;
            sibling_job.compile = std::move(pending.second);
            impl_->jobs.emplace(job_key, std::move(sibling_job));
            impl_->queue.push_back(job_key);
            impl_->submitted.fetch_add(1, std::memory_order_relaxed);
            impl_->family_queued.fetch_add(1, std::memory_order_relaxed);
            queued = true;
        }
    }
    if (queued) impl_->queue_cv.notify_all();
    return true;
}

PipelineAwaitResult PipelineWorkerPool::Await(uint64_t key,
                                              PipelineDeviceRemovedPredicate device_removed,
                                              uint32_t poll_ms) {
    return AwaitGated(key, std::move(device_removed), poll_ms, nullptr);
}

PipelineAwaitResult PipelineWorkerPool::AwaitInFrame(uint64_t key, PipelineFrameGate& gate,
                                                     PipelineDeviceRemovedPredicate device_removed,
                                                     uint32_t poll_ms) {
    return AwaitGated(key, std::move(device_removed), poll_ms, &gate);
}

PipelineAwaitResult PipelineWorkerPool::AwaitGated(uint64_t key,
                                                   PipelineDeviceRemovedPredicate device_removed,
                                                   uint32_t poll_ms, PipelineFrameGate* gate) {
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
    // Issue #593: a frame whose wait budget is already spent defers a state
    // that is still compiling without parking at all, and leaves the key's one
    // wait unspent so a later frame may wait for it. The deferral is recorded
    // in the gate in the order it happened.
    const bool budget_armed = gate != nullptr && gate->wait_budget_armed();
    if (budget_armed && gate->RemainingWaitBudgetMicros() == 0) {
        impl_->deferred.fetch_add(1, std::memory_order_relaxed);
        gate->NoteDeferral(key);
        result.outcome = PipelineWait::kDeferred;
        return result;
    }
    impl_->waited.insert(key);
    impl_->waits.fetch_add(1, std::memory_order_relaxed);
    const Clock::time_point start = Clock::now();
    const auto pool_deadline = start + std::chrono::milliseconds(impl_->wait_ms);
    auto deadline = pool_deadline;
    // True when the frame's remaining wait budget, not the pool's own wait
    // bound, is what ends this wait: the expiry is then a deferral, not a
    // timeout, and the key keeps its one wait for the next frame.
    bool budget_limited = false;
    if (budget_armed) {
        const uint64_t remaining_us = gate->RemainingWaitBudgetMicros();
        const auto budget_deadline = start + std::chrono::microseconds(remaining_us);
        if (budget_deadline < deadline) {
            deadline = budget_deadline;
            budget_limited = true;
        }
    }
    // Issue #839: the removal epoch this wait starts under. A poll that answers
    // true bumps it and wakes every waiter parked at that moment; an await that
    // starts later captures the bumped epoch and waits on its own predicate.
    const uint64_t entry_epoch = impl_->removal_epoch;
    const auto settled = [&job]() {
        return job.state == Impl::State::kDone || job.state == Impl::State::kFailed;
    };
    const auto interrupted = [this, &settled, entry_epoch]() {
        return settled() || impl_->removal_epoch != entry_epoch;
    };
    {
        // Issue #617: name the pooled compile wait while the watchdog is armed.
#if defined(_WIN32)
        runtime::FrameStallWaitScope frame_stall_wait(
            runtime::StallWaitKind::CompilePoolWait, key, "pooled compile");
        (void)frame_stall_wait;
#endif
        if (device_removed == nullptr) {
            // No device-removed predicate: the one bounded wait the pool has
            // always done. It still wakes early when another waiter's poll
            // answers the device gone, because every parked waiter is woken.
            impl_->done_cv.wait_until(lock, deadline, interrupted);
        } else {
            const uint32_t interval =
                poll_ms == 0 ? kDefaultPipelineDevicePollMs : poll_ms;
            for (;;) {
                if (interrupted()) break;
                const Clock::time_point now = Clock::now();
                if (now >= deadline) break;
                // Wake for the compile's completion, for a removal another waiter
                // latched, or at the next poll, whichever comes first. The poll
                // is bounded by the same deadline as the wait itself.
                const Clock::time_point next =
                    std::min(deadline, now + std::chrono::milliseconds(interval));
                impl_->done_cv.wait_until(lock, next, interrupted);
                if (interrupted()) break;
                if (Clock::now() >= deadline) break;
                // The predicate asks the device, not the pool: it runs with the
                // lock released so a device query that blocks holds no waiter.
                lock.unlock();
                bool gone = false;
                try {
                    gone = device_removed();
                } catch (...) {
                    gone = false;
                }
                lock.lock();
                impl_->poll_iterations.fetch_add(1, std::memory_order_relaxed);
                if (gone) {
                    ++impl_->removal_epoch;
                    impl_->done_cv.notify_all();
                    break;
                }
            }
        }
    }
    result.waited_us = MicrosSince(start);
    impl_->wait_micros.fetch_add(result.waited_us, std::memory_order_relaxed);
    if (budget_armed) gate->NoteWait(result.waited_us);
    if (job.state == Impl::State::kDone) {
        result.outcome = PipelineWait::kReady;
    } else if (job.state == Impl::State::kFailed) {
        result.outcome = PipelineWait::kBad;
    } else if (impl_->removal_epoch != entry_epoch) {
        // The device was removed while this call waited: answer at once and
        // count the wake, and leave the timeout counter alone.
        result.outcome = PipelineWait::kDeviceLost;
        impl_->removal_wakes.fetch_add(1, std::memory_order_relaxed);
    } else if (budget_limited) {
        // Issue #593: the frame's wait budget ran out while the compile was
        // still running. The state is deferred to a later frame, the key keeps
        // its one wait for it, and the pool's own timeout counter stays put.
        impl_->waited.erase(key);
        impl_->deferred.fetch_add(1, std::memory_order_relaxed);
        if (gate != nullptr) gate->NoteDeferral(key);
        result.outcome = PipelineWait::kDeferred;
    } else {
        result.outcome = PipelineWait::kTimedOut;
        impl_->timeouts.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

bool PipelineWorkerPool::SubmitInFrame(uint64_t key, uint64_t compile_bytes, Compile compile,
                                       PipelineFrameGate& gate, PipelineDeviceLostQuery device_lost) {
    // Issue #593: the free-memory gate is asked before anything is queued, so a
    // refused large compile starts no work and is counted as a refusal. With the
    // reserve switch off the gate is never asked and the submission is Submit.
    if (gate.memory_gate_armed()) {
        const CompileGateReason reason = gate.AdmitCompile(compile_bytes);
        if (reason != CompileGateReason::kNone) return false;
    }
    return Submit(key, std::move(compile), std::move(device_lost));
}

Status PipelineWorkerPool::CompileNow(uint64_t key, const Compile& compile,
                                      PipelineDeviceLostQuery device_lost) {
    PipelineDeviceLostQuery query = std::move(device_lost);
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        if (impl_->bad.count(key) != 0 && !impl_->ProtectedLocked(key)) {
            return Status::Error(StatusCode::UnsupportedFormat, "pipeline is remembered as bad");
        }
        auto existing = impl_->jobs.find(key);
        if (impl_->device_lost_excluded_keys.count(key) != 0 && !impl_->ProtectedLocked(key)) {
            // Issue #838: the key is excluded for this run by device loss only;
            // answer the failed compile's own status without running again.
            impl_->device_lost_skips.fetch_add(1, std::memory_order_relaxed);
            if (existing != impl_->jobs.end()) return existing->second.status;
            return Status::Error(StatusCode::DeviceError, "pipeline excluded by device loss");
        }
        if (existing != impl_->jobs.end() && existing->second.state == Impl::State::kDone) {
            // Issue #1016: the state is already built. Compiling it again would
            // run the driver a second time for a key that has its answer and
            // record the build twice, so the recorded status is the answer.
            return existing->second.status;
        }
        if (existing != impl_->jobs.end() && existing->second.state == Impl::State::kRunning &&
            existing->second.compile == nullptr) {
            // Issue #1016: another compile of this key claimed the job and is
            // running it - a pool worker, or an earlier `CompileNow` on another
            // thread. Nothing is compiled here: this call waits for the one
            // recorded result instead of compiling the state a second time and
            // calling `FinishLocked` over the first result.
            impl_->done_cv.wait(lock, [this, key]() {
                const auto settled = impl_->jobs.find(key);
                if (settled == impl_->jobs.end()) return true;
                return settled->second.state == Impl::State::kDone ||
                       settled->second.state == Impl::State::kFailed;
            });
            auto it = impl_->jobs.find(key);
            if (it == impl_->jobs.end()) {
                return Status::Error(StatusCode::NotImplemented,
                                     "pipeline compile was not recorded");
            }
            return it->second.status;
        }
        if (existing == impl_->jobs.end()) {
            Impl::Job job;
            job.device_lost = query;
            job.state = Impl::State::kRunning;
            impl_->jobs.emplace(key, std::move(job));
        } else {
            if (!query && existing->second.device_lost) {
                // A caller that times out a submitted compile and builds the key
                // itself keeps the query the submission carried.
                query = existing->second.device_lost;
            }
            // Issue #1016: the job is claimed for this thread under the mutex.
            // Clearing `compile` is what tells `WorkerLoop` the queued job was
            // built here, so a worker that pops the key later skips it instead
            // of compiling the state a second time.
            existing->second.compile = nullptr;
            existing->second.state = Impl::State::kRunning;
        }
    }
    impl_->DoCompile(key, compile, std::move(query));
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

void PipelineWorkerPool::SetCullChainProtectionArmed(bool armed) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cull_chain_protection_armed = armed;
}

bool PipelineWorkerPool::cull_chain_protection_armed() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->cull_chain_protection_armed;
}

bool PipelineWorkerPool::TagCullChainRole(uint64_t key, PsoChainRole role) {
    if (key == 0 || !IsCullChainRole(role)) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cull_chain_roles[key] = role;
    return true;
}

PsoChainRole PipelineWorkerPool::CullChainRoleOf(uint64_t key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->cull_chain_roles.find(key);
    return it == impl_->cull_chain_roles.end() ? PsoChainRole::kNone : it->second;
}

bool PipelineWorkerPool::IsCullChainProtected(uint64_t key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->ProtectedLocked(key);
}

bool PipelineWorkerPool::IsDeviceLostExcluded(uint64_t key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->device_lost_excluded_keys.count(key) != 0;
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
    stats.pipeline_faults = impl_->pipeline_faults.load(std::memory_order_relaxed);
    stats.device_lost_failures = impl_->device_lost_failures.load(std::memory_order_relaxed);
    stats.device_lost_excluded = impl_->device_lost_excluded.load(std::memory_order_relaxed);
    stats.device_lost_skips = impl_->device_lost_skips.load(std::memory_order_relaxed);
    stats.removal_wakes = impl_->removal_wakes.load(std::memory_order_relaxed);
    stats.poll_iterations = impl_->poll_iterations.load(std::memory_order_relaxed);
    stats.wait_micros = impl_->wait_micros.load(std::memory_order_relaxed);
    stats.deferred = impl_->deferred.load(std::memory_order_relaxed);
    stats.family_hits = impl_->family_hits.load(std::memory_order_relaxed);
    stats.family_queued = impl_->family_queued.load(std::memory_order_relaxed);
    stats.family_queue_refused = impl_->family_queue_refused.load(std::memory_order_relaxed);
    stats.family_cap_spilled = impl_->family_cap_spilled.load(std::memory_order_relaxed);
    stats.pipeline_compile_throws = impl_->compile_throws.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const PipelineFaultedListStats faulted = impl_->faulted.Stats();
        stats.faulted_loaded = faulted.loaded;
        stats.faulted_skipped = faulted.skipped;
        stats.faulted_written = faulted.written;
    }
    return stats;
}

PipelineFaultedListStats PipelineWorkerPool::FaultedListStats() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->faulted.Stats();
}

std::vector<uint64_t> PipelineWorkerPool::BadKeys() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return std::vector<uint64_t>(impl_->bad.begin(), impl_->bad.end());
}

std::vector<uint64_t> PipelineWorkerPool::SlowKeys() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return std::vector<uint64_t>(impl_->slow.begin(), impl_->slow.end());
}

std::vector<uint64_t> PipelineWorkerPool::DeviceLostExcludedKeys() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return std::vector<uint64_t>(impl_->device_lost_excluded_keys.begin(),
                                 impl_->device_lost_excluded_keys.end());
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
    // Issue #753: the journal adds its records to what the pool already
    // remembers, so a faulted list loaded at construction is not dropped when
    // the shim or the warm-up loads the journal afterwards.
    for (uint64_t key : bad) impl_->bad.insert(key);
    impl_->slow = std::move(slow);
    return true;
}

// ---------------------------------------------------------------------------
// The pipeline book and its warm-up
// ---------------------------------------------------------------------------

uint32_t PipelineBookCurrentLiftAbiVersion() noexcept {
    return static_cast<uint32_t>(rdna2::CurrentTranslatorIdentity().core_version);
}

uint64_t PipelineBookAdapterDescriptionHash(std::string_view description) noexcept {
    uint64_t hash = 1469598103934665603ull;
    for (const char c : description) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string PipelineBookShaderBlobName(uint64_t digest) {
    return std::string(kPipelineShaderPrefix) + HexKey(digest) + ".bin";
}

std::string PipelineBookRootSignatureBlobName(uint64_t digest) {
    return std::string(kPipelineRootSignaturePrefix) + HexKey(digest) + ".bin";
}

uint64_t PipelineBookStateShapeDigest(const uint32_t* words, size_t count) noexcept {
    uint64_t hash = 1469598103934665603ull;
    if (words == nullptr) return hash;
    for (size_t index = 0; index < count; ++index) {
        const uint32_t word = words[index];
        for (int shift = 0; shift < 32; shift += 8) {
            hash ^= static_cast<uint8_t>((word >> shift) & 0xffu);
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

std::string PipelineBookEncodeStateWords(const std::vector<uint32_t>& words) {
    std::string text;
    text.reserve(words.size() * 8u);
    char digits[16] = {};
    for (const uint32_t word : words) {
        std::snprintf(digits, sizeof(digits), "%08x", static_cast<unsigned int>(word));
        text += digits;
    }
    return text;
}

bool PipelineBookDecodeStateWords(std::string_view text, std::vector<uint32_t>* out) {
    if (out == nullptr || text.size() % 8u != 0u) return false;
    std::vector<uint32_t> words;
    words.reserve(text.size() / 8u);
    for (size_t at = 0; at < text.size(); at += 8u) {
        uint32_t word = 0;
        for (size_t index = 0; index < 8u; ++index) {
            const char c = text[at + index];
            uint32_t digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
            word = (word << 4) | digit;
        }
        words.push_back(word);
    }
    *out = std::move(words);
    return true;
}

std::string PipelineBookHeaderLine(const PipelineBookHeader& header) {
    return "{\"v\":1,\"kind\":\"header\""
           ",\"adapter_desc\":\"" + HexKey(header.identity.adapter_description_hash) + "\""
           ",\"vendor\":" + std::to_string(header.identity.vendor_id) +
           ",\"device\":" + std::to_string(header.identity.device_id) +
           ",\"driver\":\"" + HexKey(header.identity.driver_version) + "\""
           ",\"lift_abi\":" + std::to_string(header.identity.lift_abi_version) + "}";
}

bool AppendPipelineBookHeader(const std::string& path, const PipelineBookHeader& header) {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) return false;
    out << PipelineBookHeaderLine(header) << "\n";
    return out.good();
}

bool ReadPipelineBookHeader(const std::string& path, PipelineBookHeader* out_header) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    bool found = false;
    PipelineBookHeader last;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] != '{') continue;
        std::string kind;
        if (!JsonField(line, "kind", kind) || kind != "header") continue;
        uint64_t desc = 0;
        uint64_t vendor = 0;
        uint64_t device = 0;
        uint64_t driver = 0;
        uint64_t abi = 0;
        if (!JsonHex(line, "adapter_desc", desc)) continue;
        if (!JsonUint(line, "vendor", vendor)) continue;
        if (!JsonUint(line, "device", device)) continue;
        if (!JsonHex(line, "driver", driver)) continue;
        if (!JsonUint(line, "lift_abi", abi)) continue;
        PipelineBookHeader header;
        header.identity.adapter_description_hash = desc;
        header.identity.vendor_id = static_cast<uint32_t>(vendor);
        header.identity.device_id = static_cast<uint32_t>(device);
        header.identity.driver_version = driver;
        header.identity.lift_abi_version = static_cast<uint32_t>(abi);
        last = header;
        found = true;
    }
    if (!found) return false;
    if (out_header != nullptr) *out_header = last;
    return true;
}

bool EnsurePipelineBookHeader(const std::string& path, const PipelineBookHeader& header) {
    PipelineBookHeader existing;
    if (ReadPipelineBookHeader(path, &existing) && existing == header) return true;
    return AppendPipelineBookHeader(path, header);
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
        << ",\"ps_blob\":\"" << entry.ps_blob << "\"";
    // Issue #746: the compute shader slot is additive and written only when
    // the record carries one, so a graphics line is byte for byte the line an
    // older reader already reads.
    if (entry.cs_digest != 0 || !entry.cs_blob.empty()) {
        out << ",\"cs\":\"" << HexKey(entry.cs_digest) << "\""
            << ",\"cs_blob\":\"" << entry.cs_blob << "\"";
    }
    // Issue #1107: the state-shape and certificate members are additive and
    // written only when the record carries them, so an older line and an older
    // reader are unchanged.
    if (!entry.rs_blob.empty()) {
        out << ",\"rs_blob\":\"" << entry.rs_blob << "\"";
    }
    if (entry.topology != 0) out << ",\"topology\":" << entry.topology;
    if (entry.blend_state_hash != 0) {
        out << ",\"blend\":\"" << HexKey(entry.blend_state_hash) << "\"";
    }
    if (entry.rasterizer_state_hash != 0) {
        out << ",\"rasterizer\":\"" << HexKey(entry.rasterizer_state_hash) << "\"";
    }
    if (entry.depth_stencil_state_hash != 0) {
        out << ",\"depth_stencil\":\"" << HexKey(entry.depth_stencil_state_hash) << "\"";
    }
    if (entry.input_layout_hash != 0) {
        out << ",\"input_layout\":\"" << HexKey(entry.input_layout_hash) << "\"";
    }
    if (entry.sample_mask != 0) out << ",\"sample_mask\":" << entry.sample_mask;
    if (entry.dsv_format != 0) out << ",\"dsv\":" << entry.dsv_format;
    // Issue #1197: the flattened state-shape blocks are additive and written
    // only when the record carries them, so an older line stays byte for byte
    // the line earlier readers already read.
    if (!entry.blend_words.empty()) {
        out << ",\"blend_words\":\"" << PipelineBookEncodeStateWords(entry.blend_words) << "\"";
    }
    if (!entry.rasterizer_words.empty()) {
        out << ",\"rasterizer_words\":\""
            << PipelineBookEncodeStateWords(entry.rasterizer_words) << "\"";
    }
    if (!entry.depth_stencil_words.empty()) {
        out << ",\"depth_stencil_words\":\""
            << PipelineBookEncodeStateWords(entry.depth_stencil_words) << "\"";
    }
    if (!entry.input_layout_words.empty()) {
        out << ",\"input_layout_words\":\""
            << PipelineBookEncodeStateWords(entry.input_layout_words) << "\"";
    }
    if (entry.lift_options_digest != 0) {
        out << ",\"cert_lift\":\"" << HexKey(entry.lift_options_digest) << "\"";
    }
    if (entry.shader_ir_digest != 0) {
        out << ",\"cert_ir\":\"" << HexKey(entry.shader_ir_digest) << "\"";
    }
    out << "}\n";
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
        JsonHex(line, "cs", entry.cs_digest);
        JsonField(line, "cs_blob", entry.cs_blob);
        JsonField(line, "rs_blob", entry.rs_blob);
        uint64_t topology = 0;
        if (JsonUint(line, "topology", topology)) entry.topology = static_cast<uint32_t>(topology);
        JsonHex(line, "blend", entry.blend_state_hash);
        JsonHex(line, "rasterizer", entry.rasterizer_state_hash);
        JsonHex(line, "depth_stencil", entry.depth_stencil_state_hash);
        JsonHex(line, "input_layout", entry.input_layout_hash);
        uint64_t sample_mask = 0;
        if (JsonUint(line, "sample_mask", sample_mask)) {
            entry.sample_mask = static_cast<uint32_t>(sample_mask);
        }
        uint64_t dsv = 0;
        if (JsonUint(line, "dsv", dsv)) entry.dsv_format = static_cast<uint32_t>(dsv);
        const auto read_words = [&line](const char* name, std::vector<uint32_t>* words) {
            std::string text;
            if (!JsonField(line, name, text)) return;
            PipelineBookDecodeStateWords(text, words);
        };
        read_words("blend_words", &entry.blend_words);
        read_words("rasterizer_words", &entry.rasterizer_words);
        read_words("depth_stencil_words", &entry.depth_stencil_words);
        read_words("input_layout_words", &entry.input_layout_words);
        JsonHex(line, "cert_lift", entry.lift_options_digest);
        JsonHex(line, "cert_ir", entry.shader_ir_digest);
        if (entry.kind.empty()) entry.kind = "graphics";
        entries.push_back(std::move(entry));
    }
    return entries;
}

// ---------------------------------------------------------------------------
// Issue #642: the shader-family index
// ---------------------------------------------------------------------------

PipelineFamilyIndex::PipelineFamilyIndex(uint32_t max_siblings)
    : max_siblings_(max_siblings == 0 ? kMaxShaderFamilySiblings : max_siblings) {}

bool PipelineFamilyIndex::Record(const PipelineFamilyKey& key, bool* spilled) {
    if (spilled != nullptr) *spilled = false;
    if (key.pipeline_key == 0 || key.shader_identity == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (shader_of_.count(key.pipeline_key) != 0) return false;
    std::vector<uint64_t>& family = families_[key.shader_identity];
    if (family.size() >= max_siblings_) {
        ++cap_spilled_;
        if (spilled != nullptr) *spilled = true;
        return false;
    }
    family.push_back(key.pipeline_key);
    shader_of_.emplace(key.pipeline_key, key.shader_identity);
    return true;
}

uint64_t PipelineFamilyIndex::RecordBook(const std::vector<PipelineBookEntry>& book) {
    uint64_t added = 0;
    for (const PipelineBookEntry& entry : book) {
        // Only a graphics state carries a vertex shader to share. A lift
        // record or a compute record has no family in this slice.
        if (!entry.kind.empty() && entry.kind != "graphics") continue;
        if (Record(PipelineFamilyKey{entry.key, entry.vs_digest})) ++added;
    }
    return added;
}

std::vector<uint64_t> PipelineFamilyIndex::Siblings(uint64_t shader_identity,
                                                    uint64_t exclude_key) const {
    std::vector<uint64_t> siblings;
    if (shader_identity == 0) return siblings;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = families_.find(shader_identity);
    if (it == families_.end()) return siblings;
    siblings.reserve(it->second.size());
    for (uint64_t key : it->second) {
        if (key == exclude_key) continue;
        if (siblings.size() >= max_siblings_) break;
        siblings.push_back(key);
    }
    return siblings;
}

uint64_t PipelineFamilyIndex::ShaderOf(uint64_t pipeline_key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = shader_of_.find(pipeline_key);
    return it == shader_of_.end() ? 0 : it->second;
}

size_t PipelineFamilyIndex::FamilySize(uint64_t shader_identity) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = families_.find(shader_identity);
    return it == families_.end() ? 0 : it->second.size();
}

size_t PipelineFamilyIndex::family_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return families_.size();
}

size_t PipelineFamilyIndex::pipeline_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return shader_of_.size();
}

uint64_t PipelineFamilyIndex::cap_spilled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cap_spilled_;
}

void PipelineFamilyIndex::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    families_.clear();
    shader_of_.clear();
    cap_spilled_ = 0;
}

// ---------------------------------------------------------------------------
// Issue #996: constant-specialized PSO twins with runtime assumption guards
// ---------------------------------------------------------------------------

bool PsoConstantAssumptionLess(const PsoConstantAssumption& lhs,
                               const PsoConstantAssumption& rhs) noexcept {
    if (lhs.source != rhs.source) {
        return static_cast<uint8_t>(lhs.source) < static_cast<uint8_t>(rhs.source);
    }
    if (lhs.slot != rhs.slot) return lhs.slot < rhs.slot;
    return lhs.offset < rhs.offset;
}

namespace {

bool SamePsoConstantWord(const PsoConstantAssumption& lhs,
                         const PsoConstantAssumption& rhs) noexcept {
    return lhs.source == rhs.source && lhs.slot == rhs.slot && lhs.offset == rhs.offset;
}

uint64_t MixConstantBytes(uint64_t hash, const void* data, size_t size) noexcept {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

uint64_t PsoConstantAssumptionFingerprint(const PsoConstantAssumption& assumption) noexcept {
    uint64_t hash = 0xcbf29ce484222325ull;
    const uint8_t source = static_cast<uint8_t>(assumption.source);
    hash = MixConstantBytes(hash, &source, sizeof(source));
    hash = MixConstantBytes(hash, &assumption.slot, sizeof(assumption.slot));
    hash = MixConstantBytes(hash, &assumption.offset, sizeof(assumption.offset));
    return hash;
}

}  // namespace

bool NormalizePsoConstantAssumptions(std::vector<PsoConstantAssumption>* assumptions) {
    if (assumptions == nullptr) return false;
    std::vector<PsoConstantAssumption>& list = *assumptions;
    std::sort(list.begin(), list.end(), PsoConstantAssumptionLess);
    std::vector<PsoConstantAssumption> deduped;
    deduped.reserve(list.size());
    for (const PsoConstantAssumption& entry : list) {
        if (!deduped.empty() && SamePsoConstantWord(deduped.back(), entry)) {
            if (deduped.back().value != entry.value) return false;
            continue;
        }
        deduped.push_back(entry);
    }
    list.swap(deduped);
    return true;
}

uint64_t PsoConstantAssumptionDigest(const std::vector<PsoConstantAssumption>& assumptions) {
    // The digest is order independent: it folds one independent fingerprint per
    // word, so callers need not normalize first and repeated words still count
    // once. The empty set has digest zero.
    uint64_t digest = 0;
    std::vector<uint64_t> fingerprints;
    fingerprints.reserve(assumptions.size());
    for (const PsoConstantAssumption& entry : assumptions) {
        uint64_t fingerprint = PsoConstantAssumptionFingerprint(entry);
        fingerprint = MixConstantBytes(fingerprint, &entry.value, sizeof(entry.value));
        fingerprints.push_back(fingerprint);
    }
    std::sort(fingerprints.begin(), fingerprints.end());
    fingerprints.erase(std::unique(fingerprints.begin(), fingerprints.end()), fingerprints.end());
    for (uint64_t fingerprint : fingerprints) {
        digest += fingerprint;
        digest ^= digest >> 29;
        digest *= 0x9e3779b97f4a7c15ull;
    }
    return digest == 0 ? (fingerprints.empty() ? 0 : 1) : digest;
}

uint64_t PsoConstantTwinKey(uint64_t generic_key,
                            const std::vector<PsoConstantAssumption>& assumptions) {
    uint64_t hash = 0xcbf29ce484222325ull;
    const uint64_t digest = PsoConstantAssumptionDigest(assumptions);
    hash = MixConstantBytes(hash, &generic_key, sizeof(generic_key));
    hash = MixConstantBytes(hash, &digest, sizeof(digest));
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdull;
    hash ^= hash >> 33;
    return hash == 0 ? 1 : hash;
}

void PsoConstantSnapshot::Clear() {
    values_.clear();
}

void PsoConstantSnapshot::Set(PsoConstantSource source, uint32_t slot, uint32_t offset,
                              uint32_t value) {
    PsoConstantAssumption key;
    key.source = source;
    key.slot = slot;
    key.offset = offset;
    auto it = std::lower_bound(values_.begin(), values_.end(), key, PsoConstantAssumptionLess);
    if (it != values_.end() && SamePsoConstantWord(*it, key)) {
        it->value = value;
        return;
    }
    key.value = value;
    values_.insert(it, key);
}

void PsoConstantSnapshot::SetRange(PsoConstantSource source, uint32_t slot, uint32_t offset,
                                   const uint32_t* values, size_t count) {
    if (values == nullptr) return;
    for (size_t i = 0; i < count; ++i) {
        Set(source, slot, offset + static_cast<uint32_t>(i), values[i]);
    }
}

bool PsoConstantSnapshot::Read(PsoConstantSource source, uint32_t slot, uint32_t offset,
                               uint32_t* out) const {
    PsoConstantAssumption key;
    key.source = source;
    key.slot = slot;
    key.offset = offset;
    auto it = std::lower_bound(values_.begin(), values_.end(), key, PsoConstantAssumptionLess);
    if (it == values_.end() || !SamePsoConstantWord(*it, key)) return false;
    if (out != nullptr) *out = it->value;
    return true;
}

bool PsoConstantSnapshot::Matches(const std::vector<PsoConstantAssumption>& assumptions,
                                  PsoConstantAssumption* first_mismatch) const {
    for (const PsoConstantAssumption& expected : assumptions) {
        uint32_t actual = 0;
        if (Read(expected.source, expected.slot, expected.offset, &actual) &&
            actual == expected.value) {
            continue;
        }
        if (first_mismatch != nullptr) *first_mismatch = expected;
        return false;
    }
    return true;
}

std::vector<PsoConstantAssumption> PsoConstantSnapshot::Assumptions(size_t max_count) const {
    std::vector<PsoConstantAssumption> out = values_;
    if (max_count != 0 && out.size() > max_count) out.resize(max_count);
    return out;
}

const char* ConstantTwinSelectionName(ConstantTwinSelection selection) noexcept {
    switch (selection) {
        case ConstantTwinSelection::kDisabled:
            return "disabled";
        case ConstantTwinSelection::kNoTwin:
            return "no-twin";
        case ConstantTwinSelection::kTwinHit:
            return "twin-hit";
        case ConstantTwinSelection::kTwinFallback:
            return "twin-fallback";
    }
    return "disabled";
}

PsoConstantTwinSet::PsoConstantTwinSet(uint64_t generic_key, uint32_t max_twins,
                                       uint32_t max_assumptions)
    : generic_key_(generic_key),
      max_twins_(max_twins == 0 ? kDefaultMaxConstantTwinsPerPso : max_twins),
      max_assumptions_(max_assumptions == 0 ? kMaxConstantTwinAssumptions : max_assumptions) {}

bool PsoConstantTwinSet::Register(std::vector<PsoConstantAssumption> assumptions,
                                  uintptr_t twin_pso, uint64_t* out_twin_key) {
    if (twin_pso == 0) return false;
    if (!NormalizePsoConstantAssumptions(&assumptions) || assumptions.empty()) return false;
    if (assumptions.size() > max_assumptions_) return false;
    const uint64_t key = PsoConstantTwinKey(generic_key_, assumptions);
    std::lock_guard<std::mutex> lock(mutex_);
    for (TwinEntry& entry : entries_) {
        if (entry.key == key) {
            entry.pso = twin_pso;
            entry.assumptions = std::move(assumptions);
            if (out_twin_key != nullptr) *out_twin_key = key;
            return true;
        }
    }
    if (entries_.size() >= max_twins_) {
        stats_.capacity_refused += 1;
        return false;
    }
    TwinEntry entry;
    entry.key = key;
    entry.pso = twin_pso;
    entry.assumptions = std::move(assumptions);
    entries_.push_back(std::move(entry));
    stats_.twins += 1;
    if (out_twin_key != nullptr) *out_twin_key = key;
    return true;
}

bool PsoConstantTwinSet::EnsureTwin(const PsoConstantSnapshot& current,
                                    const TwinCompiler& compile, uint64_t* out_twin_key) {
    std::vector<PsoConstantAssumption> assumptions = current.Assumptions(max_assumptions_);
    if (assumptions.empty()) return false;
    // Drop words from the end until the record is valid under the cap. The
    // snapshot is already sorted, so truncation keeps a stable prefix.
    if (!NormalizePsoConstantAssumptions(&assumptions) || assumptions.empty()) return false;
    const uint64_t key = PsoConstantTwinKey(generic_key_, assumptions);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const TwinEntry& entry : entries_) {
            if (entry.key == key) {
                if (out_twin_key != nullptr) *out_twin_key = key;
                return true;
            }
        }
        if (entries_.size() >= max_twins_) {
            stats_.capacity_refused += 1;
            return false;
        }
        stats_.compiles += 1;
    }
    uintptr_t twin_pso = 0;
    bool built = false;
    if (compile) {
        built = compile(key, assumptions, &twin_pso);
    }
    if (!built || twin_pso == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.compile_failures += 1;
        return false;
    }
    // Another caller may have compiled the same key while this one ran. Keep
    // the first registered handle and do not double-count the twin.
    std::lock_guard<std::mutex> lock(mutex_);
    for (const TwinEntry& entry : entries_) {
        if (entry.key == key) {
            if (out_twin_key != nullptr) *out_twin_key = key;
            return true;
        }
    }
    if (entries_.size() >= max_twins_) {
        stats_.capacity_refused += 1;
        return false;
    }
    TwinEntry entry;
    entry.key = key;
    entry.pso = twin_pso;
    entry.assumptions = std::move(assumptions);
    entries_.push_back(std::move(entry));
    stats_.twins += 1;
    if (out_twin_key != nullptr) *out_twin_key = key;
    return true;
}

ConstantTwinDecision PsoConstantTwinSet::Select(uintptr_t generic_pso,
                                                const PsoConstantSnapshot& current,
                                                bool armed) const {
    ConstantTwinDecision decision;
    decision.pso = generic_pso;
    if (!armed) {
        decision.outcome = ConstantTwinSelection::kDisabled;
        return decision;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.empty()) {
        decision.outcome = ConstantTwinSelection::kNoTwin;
        stats_.no_twin += 1;
        return decision;
    }
    // One twin per generic state is the default. If several are kept, the
    // first whose assumptions all hold is bound; a mismatch is only counted as
    // a fallback when no registered twin matches the current snapshot.
    bool saw_candidate = false;
    for (const TwinEntry& entry : entries_) {
        PsoConstantAssumption mismatch;
        if (current.Matches(entry.assumptions, &mismatch)) {
            decision.outcome = ConstantTwinSelection::kTwinHit;
            decision.pso = entry.pso;
            decision.twin_key = entry.key;
            stats_.hits += 1;
            return decision;
        }
        if (!saw_candidate) {
            saw_candidate = true;
            decision.twin_key = entry.key;
            decision.has_mismatch = true;
            decision.mismatch = mismatch;
        }
    }
    decision.outcome = ConstantTwinSelection::kTwinFallback;
    stats_.fallbacks += 1;
    return decision;
}

bool PsoConstantTwinSet::FindTwin(uint64_t twin_key, uintptr_t* out_pso,
                                  std::vector<PsoConstantAssumption>* out_assumptions) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const TwinEntry& entry : entries_) {
        if (entry.key != twin_key) continue;
        if (out_pso != nullptr) *out_pso = entry.pso;
        if (out_assumptions != nullptr) *out_assumptions = entry.assumptions;
        return true;
    }
    return false;
}

size_t PsoConstantTwinSet::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

ConstantTwinStats PsoConstantTwinSet::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void PsoConstantTwinSet::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    stats_ = {};
}

// Issue #746: record one compute pipeline state in the book.
bool RecordComputePipelineBookEntry(const std::string& book_directory, uint64_t digest,
                                    const std::vector<uint8_t>& console_shader,
                                    uint64_t shader_digest, uint64_t shader_bytes,
                                    uint64_t root_signature_digest,
                                    const std::vector<uint8_t>& root_signature,
                                    const PipelineBookHostIdentity* host_identity,
                                    uint64_t lift_options_digest,
                                    uint64_t shader_ir_digest) {
    if (book_directory.empty() || digest == 0 || console_shader.empty() || shader_digest == 0) {
        return false;
    }
    // One entry per distinct compute state and book directory in this process.
    // The device lock the shim records under and this lock keep two creations
    // of the same state from appending it twice.
    static std::mutex record_mutex;
    static std::set<std::string> recorded;
    std::lock_guard<std::mutex> lock(record_mutex);
    const std::string record_key = book_directory + "\n" + HexKey(digest);
    if (recorded.find(record_key) != recorded.end()) return false;
    std::error_code ec;
    std::filesystem::create_directories(book_directory, ec);
    if (!std::filesystem::is_directory(book_directory, ec)) return false;
    PipelineBookEntry entry;
    entry.key = digest;
    entry.kind = "compute";
    entry.cs_digest = shader_digest;
    entry.root_signature_digest = root_signature_digest;
    entry.shader_bytes = shader_bytes;
    entry.sample_count = 1;
    entry.lift_options_digest = lift_options_digest;
    entry.shader_ir_digest = shader_ir_digest;
    entry.cs_blob = PipelineBookShaderBlobName(entry.cs_digest);
    const auto write_blob = [&book_directory, &ec](const std::string& name,
                                                   const std::vector<uint8_t>& bytes) {
        const std::filesystem::path path = std::filesystem::path(book_directory) / name;
        if (std::filesystem::exists(path, ec)) return true;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        return out.good();
    };
    if (!write_blob(entry.cs_blob, console_shader)) return false;
    // Issue #1107: the serialized root signature is recorded beside the book so
    // a preload can build a host compute PSO before the title creates its own
    // signature.
    if (!root_signature.empty()) {
        entry.rs_blob = PipelineBookRootSignatureBlobName(root_signature_digest);
        if (!write_blob(entry.rs_blob, root_signature)) return false;
    }
    const std::string book_path =
        (std::filesystem::path(book_directory) / std::string(kPipelineBookFileName)).string();
    if (host_identity != nullptr) {
        EnsurePipelineBookHeader(book_path, PipelineBookHeader{*host_identity});
    }
    if (!AppendPipelineBook(book_path, entry)) {
        return false;
    }
    recorded.insert(record_key);
    return true;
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
                               const std::function<Status(const PipelineBookEntry&)>& compile,
                               WarmStartPreloadCeiling* ceiling,
                               PipelineFrameGate* frame_gate,
                               PipelineRefusalJournal* refusals) {
    WarmupReport report;
    report.entries = shard.size();
    const Clock::time_point start = Clock::now();
    std::atomic<uint64_t> warmed{0};
    std::set<uint64_t> seen;
    for (const PipelineBookEntry& entry : shard) {
        if (!seen.insert(entry.key).second) continue;
        ++report.unique;
        // Issue #997: a cull-chain state under armed protection is never skipped
        // or dropped by the warm-up policies; every other state keeps the
        // policy it had.
        const bool cull_chain_protected = pool.IsCullChainProtected(entry.key);
        // Issue #1229: a state the refusal journal already names for this
        // translator identity is skipped instead of retried. A record written
        // under another translator identity is stale and was dropped on load,
        // so the state is retried as before.
        if (!cull_chain_protected && refusals != nullptr && refusals->Find(entry.key)) {
            ++report.refused_previously;
            continue;
        }
        // A bad state is skipped before the compile is ever called, which is
        // what keeps a state that cannot build from stalling every warm-up.
        if (!cull_chain_protected && pool.IsBad(entry.key)) {
            ++report.skipped_bad;
            continue;
        }
        if (pool.IsDone(entry.key)) {
            // Built in this process already; no second compile is started.
            warmed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        // Issue #932: the compile gate's free-memory admission, asked before
        // the ceiling charges the state, so a state the gate refuses leaves the
        // ceiling's room for the states that follow. With the reserve switch off
        // the gate is never asked and this is the warm-up it was.
        if (!cull_chain_protected && frame_gate != nullptr && frame_gate->memory_gate_armed() &&
            frame_gate->AdmitCompile(entry.shader_bytes) != CompileGateReason::kNone) {
            ++report.refused_by_memory_gate;
            continue;
        }
        // Issue #525: the preload ceiling. The first state the ceiling refuses
        // stops the preload; the rest stays for on-demand loading. Issue #997: a
        // protected cull-chain state is admitted past the ceiling too.
        if (!cull_chain_protected && ceiling != nullptr && !ceiling->Admit(entry.shader_bytes)) {
            ++report.deferred_by_ceiling;
            report.deferred_bytes += entry.shader_bytes;
            continue;
        }
        if (!compile) {
            // A dry run plans the shard and compiles nothing.
            warmed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const bool started =
            pool.Submit(entry.key, [&compile, &warmed, entry, refusals]() -> Status {
                const Status status = compile(entry);
                if (status.ok()) {
                    warmed.fetch_add(1, std::memory_order_relaxed);
                } else if (refusals != nullptr) {
                    // Issue #1229: remember the state as refused for this
                    // translator identity, with a bounded reason carrying only
                    // the failure class name and the status code name.
                    refusals->Record(entry.key, PipelineRefusalClassFromCode(status.code),
                                     PipelineRefusalReasonFromStatus(status));
                }
                return status;
            });
        if (!started && pool.IsBad(entry.key) && !cull_chain_protected) ++report.skipped_bad;
    }
    pool.Drain();
    report.warmed = warmed.load(std::memory_order_relaxed);
    const uint64_t not_warmed = report.skipped_bad + report.deferred_by_ceiling +
                                report.refused_by_memory_gate + report.refused_previously;
    report.failed = report.unique > report.warmed + not_warmed
                        ? report.unique - report.warmed - not_warmed
                        : 0;
    if (ceiling != nullptr) report.preload_stop = ceiling->stop_reason();
    if (report.preload_stop == PreloadStopReason::kNone && report.refused_by_memory_gate != 0) {
        report.preload_stop = PreloadStopReason::kMemoryReserve;
    }
    for (const PipelineBookEntry& entry : shard) {
        if (pool.IsSlow(entry.key)) ++report.slow;
    }
    report.elapsed_us = MicrosSince(start);
    return report;
}

// ---------------------------------------------------------------------------
// Issue #576: the in-run preload of recorded pipeline states
// ---------------------------------------------------------------------------

PipelinePreloadPlan PlanPipelinePreload(const std::vector<PipelineBookEntry>& book,
                                        const PipelineWorkerPool& known_bad,
                                        WarmStartPreloadCeiling* ceiling,
                                        const std::function<bool()>& cancelled,
                                        PipelineFrameGate* frame_gate,
                                        PipelinePreloadIdentity identity,
                                        const PipelineRefusalJournal* refusals) {
    PipelinePreloadPlan plan;
    plan.stats.entries = book.size();
    std::set<uint64_t> seen;
    bool stopped_by_ceiling = false;
    bool stopped_by_cancel = false;
    bool refused_by_memory = false;
    for (const PipelineBookEntry& entry : book) {
        // The same key twice in the book is one state; the second record is not
        // a second state and costs nothing.
        if (!seen.insert(entry.key).second) continue;
        ++plan.stats.unique;
        // Issue #1107: the book header is checked before admitting any entry.
        // A header that names another adapter, driver or lifting ABI refuses
        // every state before the ceiling, the gate or the bad set is asked.
        if (identity == PipelinePreloadIdentity::kMismatch) {
            ++plan.stats.identity_refused;
            ++plan.stats.refused;
            continue;
        }
        // Issue #997: a cull-chain state under armed protection is never skipped
        // or dropped by the preload policies.
        const bool cull_chain_protected = known_bad.IsCullChainProtected(entry.key);
        // Issue #1229: a state the refusal journal already names for this
        // translator identity is skipped before the ceiling or the gate is
        // asked, and counted as refused-previously instead of retried. A
        // record of another translator identity is stale and ignored, and a
        // record for another state digest never matches this state.
        if (!cull_chain_protected && refusals != nullptr && refusals->Find(entry.key)) {
            ++plan.stats.refused_previously;
            ++plan.stats.refused;
            continue;
        }
        if (stopped_by_ceiling) {
            // The ceiling latched its first refusal: every state left is left
            // for on-demand loading, as the offline warm-up leaves it.
            ++plan.stats.deferred;
            continue;
        }
        if (stopped_by_cancel) {
            ++plan.stats.cancelled;
            continue;
        }
        if (cancelled && cancelled()) {
            stopped_by_cancel = true;
            ++plan.stats.cancelled;
            continue;
        }
        // A state the frame pool already remembers as bad is refused before the
        // compile is ever reached, which is what keeps a state that cannot
        // build from stalling every boot. The pool is read and never written.
        if (!cull_chain_protected && known_bad.IsBad(entry.key)) {
            ++plan.stats.refused;
            continue;
        }
        // A lift record with no recorded shader blob is nothing this preload
        // can translate; it loads on demand like any other unrecorded state.
        if (entry.vs_blob.empty() && entry.ps_blob.empty() && entry.cs_blob.empty()) {
            ++plan.stats.refused;
            continue;
        }
        // Issue #932: the compile gate's free-memory admission, asked before
        // the ceiling charges the state, so a state the gate refuses (a compile
        // at or above the large-compile class while free memory is below the
        // reserve) is refused under the named stop reason and loads on demand
        // without spending the preload ceiling's room. With the reserve switch
        // off the gate is never asked and the plan is the one it was.
        if (!cull_chain_protected && frame_gate != nullptr && frame_gate->memory_gate_armed() &&
            frame_gate->AdmitCompile(entry.shader_bytes) != CompileGateReason::kNone) {
            ++plan.stats.refused;
            ++plan.stats.refused_by_memory_gate;
            refused_by_memory = true;
            continue;
        }
        if (!cull_chain_protected && ceiling != nullptr && !ceiling->Admit(entry.shader_bytes)) {
            // A latched stop (card budget, RAM or commit headroom) refuses every
            // later state, so the plan stops asking. A refusal of the low-RAM
            // host class held-state ceiling does not latch, so only this state
            // is deferred and a later smaller state may still be admitted.
            if (ceiling->stop_reason() != PreloadStopReason::kNone) {
                stopped_by_ceiling = true;
            }
            ++plan.stats.deferred;
            continue;
        }
        plan.stats.admitted_bytes += entry.shader_bytes;
        ++plan.stats.admitted;
        plan.admitted.push_back(entry);
    }
    if (ceiling != nullptr) plan.stats.stop = ceiling->stop_reason();
    if (plan.stats.stop == PreloadStopReason::kNone && refused_by_memory) {
        plan.stats.stop = PreloadStopReason::kMemoryReserve;
    }
    return plan;
}

namespace {

// What the workers and the run share, free of the pool the run owns, so a
// submitted job never keeps the run alive.
struct PreloadCounters {
    std::atomic<uint64_t> completed{0};
    std::atomic<uint64_t> failed{0};
    std::atomic<uint64_t> host_pso_built{0};
    std::atomic<uint64_t> host_pso_refused{0};
    std::atomic<uint64_t> host_pso_partial_refused{0};
    std::atomic<bool> cancel_requested{false};
};

}  // namespace

struct PipelinePreloadRun::Impl {
    PipelinePreloadStats base;
    std::shared_ptr<PreloadCounters> counters;
    // Issue #576: the preload's own pool. It is built with the faulted store
    // disabled, so nothing the preload does reaches the frame's key space or
    // the persistent faulted list.
    std::unique_ptr<PipelineWorkerPool> pool;
};

std::shared_ptr<PipelinePreloadRun> PipelinePreloadRun::Start(
    const std::vector<PipelineBookEntry>& book,
    const PipelineWorkerPool& known_bad,
    const std::function<Status(const PipelineBookEntry&)>& compile,
    WarmStartPreloadCeiling* ceiling,
    const std::function<bool()>& cancelled,
    uint32_t workers,
    PipelineFrameGate* frame_gate,
    PipelinePreloadIdentity identity,
    const std::function<Status(const PipelineBookEntry&)>& build_host_pso,
    std::shared_ptr<PipelineRefusalJournal> refusals) {
    auto impl = std::make_shared<Impl>();
    impl->counters = std::make_shared<PreloadCounters>();
    const std::shared_ptr<PreloadCounters> counters = impl->counters;
    const auto stop_requested = [counters, &cancelled]() {
        return counters->cancel_requested.load(std::memory_order_relaxed) ||
               (cancelled && cancelled());
    };
    PipelinePreloadPlan plan = PlanPipelinePreload(book, known_bad, ceiling, stop_requested,
                                                   frame_gate, identity, refusals.get());
    impl->base = plan.stats;
    impl->pool = std::make_unique<PipelineWorkerPool>(
        workers, kDefaultPipelineWaitMs, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes,
        std::string(), 0ull, /*faulted_store_enabled=*/false);
    for (const PipelineBookEntry& entry : plan.admitted) {
        const uint64_t key = entry.key;
        // Issue #1107: a host PSO is attempted only when the header matched
        // this host, the entry carries its full description and the caller
        // supplied a build sink. Issue #1149: the same path covers a graphics
        // entry whose state shape, shader blobs and certificate are recorded.
        // The sink's Ok is what says the recorded certificate matched too.
        const bool host_build_armed = identity == PipelinePreloadIdentity::kMatched &&
                                      static_cast<bool>(build_host_pso);
        const bool host_description_full = entry.HasComputeHostPsoDescription() ||
                                           entry.HasGraphicsHostPsoDescription();
        // Issue #1197: an armed host build whose entry carries only a partial
        // description stays lift-only but is counted, instead of passing
        // without a trace.
        if (host_build_armed && !host_description_full) {
            counters->host_pso_partial_refused.fetch_add(1, std::memory_order_relaxed);
        }
        const bool build_host = host_build_armed && host_description_full;
        const bool submitted = impl->pool->Submit(
            key, [counters, compile, build_host_pso, build_host, entry, refusals]() -> Status {
                const Status status =
                    compile ? compile(entry)
                            : Status::Error(StatusCode::NotImplemented,
                                            "no preload compile sink was supplied");
                if (!status.ok() && refusals != nullptr) {
                    // Issue #1229: remember the state the translator refused,
                    // keyed on its translator identity and state digest, with a
                    // bounded reason that carries only names and codes.
                    refusals->Record(entry.key, PipelineRefusalClassFromCode(status.code),
                                     PipelineRefusalReasonFromStatus(status));
                }
                if (status.ok()) {
                    if (build_host) {
                        const Status built = build_host_pso(entry);
                        if (built.ok()) {
                            counters->host_pso_built.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            counters->host_pso_refused.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    counters->completed.fetch_add(1, std::memory_order_relaxed);
                } else {
                    counters->failed.fetch_add(1, std::memory_order_relaxed);
                }
                return status;
            });
        if (submitted) {
            ++impl->base.submitted;
        } else {
            // The preload pool refused the key (a duplicate submission in this
            // run): the plan does not hand out a second compile for it.
            ++impl->base.refused;
        }
    }
    auto run = std::make_shared<PipelinePreloadRun>();
    run->impl_ = std::move(impl);
    return run;
}

void PipelinePreloadRun::Cancel() {
    if (impl_ && impl_->counters) {
        impl_->counters->cancel_requested.store(true, std::memory_order_relaxed);
    }
}

bool PipelinePreloadRun::cancelled() const {
    return impl_ && impl_->counters &&
           impl_->counters->cancel_requested.load(std::memory_order_relaxed);
}

PipelinePreloadStats PipelinePreloadRun::Stats() const {
    if (!impl_) return {};
    PipelinePreloadStats stats = impl_->base;
    stats.preloaded += impl_->counters->completed.load(std::memory_order_relaxed);
    stats.refused += impl_->counters->failed.load(std::memory_order_relaxed);
    stats.host_pso_built += impl_->counters->host_pso_built.load(std::memory_order_relaxed);
    stats.host_pso_refused += impl_->counters->host_pso_refused.load(std::memory_order_relaxed);
    stats.host_pso_partial_refused +=
        impl_->counters->host_pso_partial_refused.load(std::memory_order_relaxed);
    return stats;
}

void PipelinePreloadRun::Wait() {
    if (impl_ && impl_->pool) impl_->pool->Drain();
}

// ---------------------------------------------------------------------------
// F29: the per-PSO driver blob cache
// ---------------------------------------------------------------------------
namespace {

// The eight software bytes of a state's blob file, so a file of another format is
// refused by its first eight bytes alone.
constexpr uint8_t kPsoBlobMagic[8] = {'B', 'W', 'P', 'S', 'O', 'B', 'L', '1'};
// The blob file's own format version. A file carrying another one is refused
// rather than parsed.
constexpr uint32_t kPsoBlobFormatVersion = 1;
// The file's header, in the order it sits on disk: this, then exactly
// `blob_bytes` of the driver's own cached pipeline state.
struct PsoBlobFileHeader {
    uint8_t magic[8];
    uint32_t format_version;
    uint32_t header_bytes;
    uint64_t key;
    uint64_t state_digest;
    uint64_t adapter_luid;
    uint64_t driver_version;
    uint64_t blob_bytes;
    uint64_t blob_checksum;
    uint64_t header_checksum;
};
static_assert(sizeof(PsoBlobFileHeader) == 72, "the per-state blob header is a fixed 72 bytes");

uint64_t FoldDigest(uint64_t hash, uint64_t value) {
    hash ^= value;
    hash *= 1099511628211ull;
    return hash;
}

// FNV-1a over a byte range, which is the checksum both pipeline caches use.
uint64_t DigestOfBytes(const void* data, size_t size) {
    uint64_t hash = 1469598103934665603ull;
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (bytes == nullptr) return hash;
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

// The header's own checksum, with its checksum field taken as zero so a flipped
// bit anywhere in the header is caught.
uint64_t HeaderChecksum(const PsoBlobFileHeader& header) {
    PsoBlobFileHeader copy = header;
    copy.header_checksum = 0;
    return DigestOfBytes(&copy, sizeof(copy));
}

// A per-process counter, so two saves of the same file from two threads cannot
// pick the same temporary name.
std::atomic<uint64_t> g_pso_blob_temp_counter{0};

bool ReplaceFileAtomically(const std::string& temp_path, const std::string& final_path) {
    return blackwall::ReplaceFileWithRetry(temp_path, final_path).ok;
}

std::string HexDigits(uint64_t value) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return std::string(text);
}

bool HasBlobName(const std::string& name, uint64_t* out_key) {
    const std::string prefix(kPsoBlobPrefix);
    constexpr std::string_view suffix{".bin"};
    if (name.size() != prefix.size() + 16 + suffix.size()) return false;
    if (name.compare(0, prefix.size(), prefix) != 0) return false;
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
    const std::string digits = name.substr(prefix.size(), 16);
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(digits.c_str(), &end, 16);
    if (end == digits.c_str() || *end != '\0') return false;
    if (out_key != nullptr) *out_key = static_cast<uint64_t>(parsed);
    return true;
}

// Issue #577: writes one blob file - header and payload to a temporary beside
// the target, then the atomic replace - from the calling thread. Both the inline
// store and the asynchronous writer end here, so the two paths write the same
// bytes. The directory and scope are passed in, because the writer holds no lock
// while it writes and a queued store carries the directory it was made for.
bool WritePsoBlobBytes(const std::string& directory, const PsoBlobScope& scope,
                       uint64_t state_digest, const void* blob, size_t size) {
    if (blob == nullptr || size == 0 || size > kPsoBlobMaxBytes) return false;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (!std::filesystem::is_directory(directory, ec)) return false;
    const uint64_t key = PsoBlobKey(state_digest, scope);
    PsoBlobFileHeader header{};
    std::memcpy(header.magic, kPsoBlobMagic, sizeof(kPsoBlobMagic));
    header.format_version = kPsoBlobFormatVersion;
    header.header_bytes = static_cast<uint32_t>(sizeof(PsoBlobFileHeader));
    header.key = key;
    header.state_digest = state_digest;
    header.adapter_luid = scope.adapter_luid;
    header.driver_version = scope.driver_version;
    header.blob_bytes = size;
    header.blob_checksum = DigestOfBytes(blob, size);
    header.header_checksum = HeaderChecksum(header);
    const std::string final_path =
        (std::filesystem::path(directory) / PsoBlobFileName(key)).string();
    const std::string temp_path =
        final_path + ".tmp" + std::to_string(g_pso_blob_temp_counter.fetch_add(1));
    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    out.write(static_cast<const char*>(blob), static_cast<std::streamsize>(size));
    out.flush();
    const bool ok = static_cast<bool>(out);
    out.close();
    if (!ok || !ReplaceFileAtomically(temp_path, final_path)) {
        std::error_code remove_ec;
        std::filesystem::remove(temp_path, remove_ec);
        return false;
    }
    return true;
}

// Reads one whole file, bounded by `limit` bytes so a corrupt recorded size
// cannot make the read-ahead buffer grow past its budget.
bool ReadWholeFileBounded(const std::filesystem::path& path, uint64_t limit,
                          std::vector<uint8_t>& out) {
    out.clear();
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > limit) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.resize(static_cast<size_t>(size));
    if (size > 0) {
        in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
        if (!in) {
            out.clear();
            return false;
        }
    }
    return true;
}

// Issue #577: checks one read-ahead blob file on every fact the prefetch can
// check without a driver: the manifest's recorded size and content digest, and
// the blob's own header version, header checksum, key, state digest and scope.
// Only a file that passes every check yields its payload.
bool ValidatePrefetchedBlob(const std::filesystem::path& path, const PsoBlobScope& scope,
                            const WarmPsoBlobRecord& record, uint64_t max_bytes,
                            std::vector<uint8_t>& payload) {
    std::vector<uint8_t> content;
    if (!ReadWholeFileBounded(path, max_bytes, content)) return false;
    if (static_cast<uint64_t>(content.size()) != record.size) return false;
    if (DigestOfBytes(content.data(), content.size()) != record.digest) return false;
    if (content.size() <= sizeof(PsoBlobFileHeader)) return false;
    PsoBlobFileHeader header{};
    std::memcpy(&header, content.data(), sizeof(header));
    const uint64_t payload_bytes = static_cast<uint64_t>(content.size()) - sizeof(PsoBlobFileHeader);
    const bool ok =
        std::memcmp(header.magic, kPsoBlobMagic, sizeof(kPsoBlobMagic)) == 0 &&
        header.format_version == kPsoBlobFormatVersion &&
        header.header_bytes == sizeof(PsoBlobFileHeader) &&
        header.header_checksum == HeaderChecksum(header) && header.key == record.key &&
        header.adapter_luid == scope.adapter_luid &&
        header.driver_version == scope.driver_version && header.blob_bytes == payload_bytes &&
        header.blob_bytes != 0 && header.blob_bytes <= kPsoBlobMaxBytes &&
        DigestOfBytes(content.data() + sizeof(PsoBlobFileHeader), static_cast<size_t>(payload_bytes)) ==
            header.blob_checksum;
    if (!ok) return false;
    payload.assign(content.begin() + static_cast<std::ptrdiff_t>(sizeof(PsoBlobFileHeader)),
                   content.end());
    return true;
}

}  // namespace

bool PsoBlobSwitchFromValue(const char* value) {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

uint64_t PsoBlobKey(uint64_t state_digest, const PsoBlobScope& scope) {
    uint64_t hash = 0xCBF29CE484222325ull;
    hash = FoldDigest(hash, state_digest);
    hash = FoldDigest(hash, scope.adapter_luid);
    hash = FoldDigest(hash, scope.driver_version);
    return hash;
}

std::string PsoBlobFileName(uint64_t key) {
    return std::string(kPsoBlobPrefix) + HexDigits(key) + ".bin";
}

uint64_t PsoDriverFileIdentity(const std::string& path) {
    if (path.empty()) return 0;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return 0;
    const auto stamp = std::filesystem::last_write_time(path, ec);
    const uint64_t stamp_ticks =
        ec ? 0ull : static_cast<uint64_t>(stamp.time_since_epoch().count());
    uint64_t hash = 0x9E3779B97F4A7C15ull;
    hash = FoldDigest(hash, static_cast<uint64_t>(size));
    hash = FoldDigest(hash, stamp_ticks);
    return hash == 0 ? 1ull : hash;
}

// Issue #1196: the eviction switch resolved for one boot. The parser is
// device-free so the shim and a synthetic test read the same rule.
bool PsoEvictionSwitchFromValue(const char* value, bool interactive_boot) {
    if (value == nullptr || value[0] == 0) return interactive_boot;
    const std::string text = LowerAsciiText(value);
    if (text == "0" || text == "off" || text == "false" || text == "no") return false;
    return true;
}

uint32_t PsoResidentCeilingFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') {
        return kDefaultPsoResidentGraphics;
    }
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kDefaultPsoResidentGraphics;
        parsed = parsed * 10u + static_cast<uint64_t>(*p - '0');
        if (parsed > 1000000ull) return 1000000u;
    }
    if (parsed == 0) return 1u;
    return static_cast<uint32_t>(parsed);
}

uint64_t PsoCreatedCeilingFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return 0;
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return 0;
        parsed = parsed * 10u + static_cast<uint64_t>(*p - '0');
        if (parsed > 10000000ull) return 10000000ull;
    }
    return parsed;
}

namespace {

// Issue #1224: parses one plain decimal term of the COM sweep target, capped
// at kMaxComSweepTargetValue. False for empty, padded or non-decimal text.
bool ParseComSweepTargetTerm(const char* begin, const char* end, uint64_t* out) {
    if (begin == end) return false;
    uint64_t parsed = 0;
    for (const char* p = begin; p != end; ++p) {
        if (*p < '0' || *p > '9') return false;
        parsed = parsed * 10u + static_cast<uint64_t>(*p - '0');
        if (parsed > kMaxComSweepTargetValue) return false;
    }
    if (parsed == 0) return false;
    *out = parsed;
    return true;
}

}  // namespace

ComSweepTargetSpec ComSweepTargetFromValue(const char* value) {
    ComSweepTargetSpec spec;
    if (value == nullptr || value[0] == '\0') return spec;
    const char* slash = nullptr;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p == '/') {
            if (slash != nullptr) return spec;
            slash = p;
        }
    }
    if (slash == nullptr) {
        uint64_t count = 0;
        const char* end = value;
        while (*end != '\0') ++end;
        if (!ParseComSweepTargetTerm(value, end, &count)) return spec;
        spec.kind = ComSweepTargetSpec::Kind::kCount;
        spec.count = count;
        return spec;
    }
    uint64_t numerator = 0;
    uint64_t denominator = 0;
    if (!ParseComSweepTargetTerm(value, slash, &numerator)) return spec;
    const char* after = slash + 1;
    const char* end = after;
    while (*end != '\0') ++end;
    if (!ParseComSweepTargetTerm(after, end, &denominator)) return spec;
    if (numerator > denominator) return spec;
    spec.kind = ComSweepTargetSpec::Kind::kFraction;
    spec.numerator = numerator;
    spec.denominator = denominator;
    return spec;
}

uint64_t ComSweepTargetResident(const ComSweepTargetSpec& spec,
                                uint64_t resident_graphics) noexcept {
    if (!spec.armed()) return resident_graphics;
    if (spec.kind == ComSweepTargetSpec::Kind::kCount) return spec.count;
    if (spec.denominator == 0) return resident_graphics;
    // Ceiling of resident * numerator / denominator without overflowing the
    // product for a large resident count.
    const uint64_t whole = resident_graphics / spec.denominator;
    const uint64_t rem = resident_graphics % spec.denominator;
    const uint64_t result = whole * spec.numerator +
                            (rem * spec.numerator + spec.denominator - 1) /
                                spec.denominator;
    if (result == 0 && resident_graphics != 0) return 1;
    return result;
}

// Issue #1225: the cache-desc record call ceiling parses the same plain
// positive decimal, capped at the same ceiling, so a value outside it keeps the
// ceiling off or saturates exactly like the created-state ceiling.
uint64_t PsoRecordCallCeilingFromValue(const char* value) {
    return PsoCreatedCeilingFromValue(value);
}

PsoBlobCache::PsoBlobCache(std::string directory) : directory_(std::move(directory)) {}

PsoBlobCache::~PsoBlobCache() {
    // Issue #577: wait out the bounded flush, drop and count whatever is still
    // queued, then stop the writer thread. A cache whose writer never started is
    // destroyed without waiting.
    std::thread worker;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (writer_.joinable()) {
            drained_cv_.wait_for(lock, std::chrono::milliseconds(kPsoBlobFlushBoundMs),
                                 [this] { return stats_.pending == 0; });
            if (!queue_.empty()) {
                uint64_t discarded_bytes = 0;
                for (const QueuedStore& job : queue_) discarded_bytes += job.bytes;
                stats_.dropped += static_cast<uint64_t>(queue_.size());
                stats_.pending =
                    stats_.pending >= queue_.size() ? stats_.pending - queue_.size() : 0;
                stats_.pending_bytes = stats_.pending_bytes >= discarded_bytes
                                           ? stats_.pending_bytes - discarded_bytes
                                           : 0;
                queue_.clear();
            }
            writer_stop_ = true;
            writer_cv_.notify_all();
            worker = std::move(writer_);
        }
    }
    if (worker.joinable()) worker.join();
}

void PsoBlobCache::SetDirectory(std::string directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Queued stores belong to the directory being left. They are dropped here and
    // a write already running under the old generation is ignored when it
    // finishes, so the fresh counters start clean.
    ++generation_;
    queue_.clear();
    prefetched_.clear();
    pending_writes_.clear();
    directory_ = std::move(directory);
    scope_ = PsoBlobScope{};
    stats_ = PsoBlobCacheStats{};
}

void PsoBlobCache::SetScope(const PsoBlobScope& scope) {
    std::lock_guard<std::mutex> lock(mutex_);
    scope_ = scope;
}

std::string PsoBlobCache::PathOf(uint64_t key) const {
    if (directory_.empty()) return {};
    return (std::filesystem::path(directory_) / PsoBlobFileName(key)).string();
}

void PsoBlobCache::EnableAsyncWriter(uint64_t pending_cap_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    async_enabled_ = true;
    pending_cap_bytes_ =
        pending_cap_bytes == 0 ? kDefaultPsoBlobPendingBytes : pending_cap_bytes;
}

bool PsoBlobCache::async_writer_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return async_enabled_;
}

PsoBlobFlushResult PsoBlobCache::FlushPending(int bound_ms) {
    if (bound_ms < 0) bound_ms = 0;
    std::unique_lock<std::mutex> lock(mutex_);
    if (writer_.joinable()) {
        drained_cv_.wait_for(lock, std::chrono::milliseconds(bound_ms),
                             [this] { return stats_.pending == 0; });
    }
    PsoBlobFlushResult result;
    result.pending = stats_.pending;
    result.pending_bytes = stats_.pending_bytes;
    result.dropped = stats_.dropped;
    result.complete = stats_.pending == 0;
    return result;
}

void PsoBlobCache::EnablePrefetch(uint64_t max_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    prefetch_enabled_ = true;
    prefetch_max_bytes_ = max_bytes == 0 ? kDefaultPsoBlobPrefetchBytes : max_bytes;
}

bool PsoBlobCache::prefetch_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return prefetch_enabled_;
}

void PsoBlobCache::WriterLoop() {
    for (;;) {
        QueuedStore job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            writer_cv_.wait(lock, [this] { return !queue_.empty() || writer_stop_; });
            if (queue_.empty()) {
                if (writer_stop_) break;
                continue;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
        }
        const bool ok = WritePsoBlobBytes(job.directory, job.scope, job.state_digest,
                                          job.blob.data(), job.blob.size());
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (job.generation == generation_) {
                // Issue #1016: the queued bytes leave the pending-write table
                // once the writer is done with them, whether the file was
                // written or the write failed and was counted. A later store of
                // the same key still queued behind this one keeps its entry.
                const auto pending = pending_writes_.find(PsoBlobKey(job.state_digest, job.scope));
                if (pending != pending_writes_.end() &&
                    pending->second.sequence == job.sequence) {
                    pending_writes_.erase(pending);
                }
                if (stats_.pending > 0) --stats_.pending;
                stats_.pending_bytes =
                    stats_.pending_bytes >= job.bytes ? stats_.pending_bytes - job.bytes : 0;
                if (ok) {
                    ++stats_.stores;
                    stats_.bytes_written += job.bytes;
                } else {
                    ++stats_.store_failures;
                }
            }
            drained_cv_.notify_all();
        }
    }
}

bool PsoBlobCache::Store(uint64_t state_digest, const void* blob, size_t size) {
    if (blob == nullptr || size == 0 || size > kPsoBlobMaxBytes) return false;
    const uint64_t cost = sizeof(PsoBlobFileHeader) + static_cast<uint64_t>(size);
    std::string inline_directory;
    PsoBlobScope inline_scope;
    uint64_t inline_generation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (directory_.empty()) return false;
        if (!async_enabled_) {
            // Issue #1016: the inline write runs with the cache's lock released,
            // so a blocking temporary write and its ReplaceFileWithRetry stalls
            // no other Load or Store on this cache. What the write needs from the
            // directory is captured here.
            inline_directory = directory_;
            inline_scope = scope_;
            inline_generation = generation_;
        } else {
            // Issue #577: the bounded queue. A store the pending-bytes cap cannot
            // hold is dropped and counted, and the caller gets false, so no run
            // ever waits on the writer's disk I/O to make room.
            if (cost > pending_cap_bytes_ || stats_.pending_bytes + cost > pending_cap_bytes_) {
                ++stats_.dropped;
                return false;
            }
            QueuedStore job;
            job.generation = generation_;
            job.sequence = ++next_store_sequence_;
            job.directory = directory_;
            job.scope = scope_;
            job.state_digest = state_digest;
            job.bytes = cost;
            job.blob.assign(static_cast<const uint8_t*>(blob),
                            static_cast<const uint8_t*>(blob) + size);
            const uint64_t key = PsoBlobKey(state_digest, scope_);
            // A buffered read-ahead copy of this key is stale once a new store is queued.
            prefetched_.erase(key);
            // Issue #1016: the queued bytes are kept here until the writer has
            // flushed them, so a Load that arrives before the file exists answers
            // from memory with the bytes the writer will write instead of missing
            // on disk.
            pending_writes_[key] = PendingWrite{job.sequence, job.blob};
            ++stats_.pending;
            stats_.pending_bytes += cost;
            queue_.push_back(std::move(job));
            if (!writer_.joinable()) {
                writer_ = std::thread(&PsoBlobCache::WriterLoop, this);
            }
            writer_cv_.notify_one();
            return true;
        }
    }
    const bool ok =
        WritePsoBlobBytes(inline_directory, inline_scope, state_digest, blob, size);
    std::lock_guard<std::mutex> lock(mutex_);
    if (inline_generation != generation_) return ok;
    if (!ok) {
        ++stats_.store_failures;
        return false;
    }
    ++stats_.stores;
    stats_.bytes_written += cost;
    return true;
}

bool PsoBlobCache::Load(uint64_t state_digest, std::vector<uint8_t>& out) {
    out.clear();
    std::string path;
    PsoBlobScope scope;
    uint64_t key = 0;
    uint64_t read_generation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (directory_.empty()) return false;
        key = PsoBlobKey(state_digest, scope_);
        // Issue #1016: a store still queued for the asynchronous writer is
        // answered from the pending-write table, with the bytes the writer will
        // write, rather than from a file that does not exist yet.
        const auto pending = pending_writes_.find(key);
        if (pending != pending_writes_.end()) {
            ++stats_.loads;
            stats_.bytes_read += sizeof(PsoBlobFileHeader) + pending->second.bytes.size();
            out = pending->second.bytes;
            return true;
        }
        if (prefetch_enabled_) {
            const auto buffered = prefetched_.find(key);
            if (buffered != prefetched_.end()) {
                ++stats_.prefetch_hits;
                ++stats_.loads;
                stats_.bytes_read += sizeof(PsoBlobFileHeader) + buffered->second.size();
                out = buffered->second;
                return true;
            }
            ++stats_.prefetch_misses;
        }
        path = PathOf(key);
        scope = scope_;
        read_generation = generation_;
    }
    // Issue #1016: the file is read and validated with the cache's lock
    // released, so one caller's blocking read stalls only itself and not every
    // other Load or Store on the cache.
    std::error_code exists_ec;
    if (!std::filesystem::exists(path, exists_ec)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (read_generation == generation_) ++stats_.misses;
        return false;
    }
    PsoBlobFileHeader header{};
    std::vector<uint8_t> bytes;
    bool ok = false;
    {
        // The stream is closed before anything below deletes the file, because a
        // handle still open on it would make the delete fail silently on Windows.
        std::ifstream in(path, std::ios::binary);
        ok = static_cast<bool>(in);
        if (ok) {
            in.read(reinterpret_cast<char*>(&header), sizeof(header));
            ok = in.gcount() == static_cast<std::streamsize>(sizeof(header));
        }
        ok = ok && std::memcmp(header.magic, kPsoBlobMagic, sizeof(kPsoBlobMagic)) == 0;
        ok = ok && header.format_version == kPsoBlobFormatVersion;
        ok = ok && header.header_bytes == sizeof(PsoBlobFileHeader);
        ok = ok && header.header_checksum == HeaderChecksum(header);
        ok = ok && header.key == key;
        ok = ok && header.state_digest == state_digest;
        ok = ok && header.adapter_luid == scope.adapter_luid;
        ok = ok && header.driver_version == scope.driver_version;
        ok = ok && header.blob_bytes != 0 && header.blob_bytes <= kPsoBlobMaxBytes;
        if (ok) {
            bytes.resize(static_cast<size_t>(header.blob_bytes));
            in.read(reinterpret_cast<char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
            ok = in.gcount() == static_cast<std::streamsize>(bytes.size());
            ok = ok && DigestOfBytes(bytes.data(), bytes.size()) == header.blob_checksum;
        }
    }
    if (!ok) {
        // A file that does not validate is deleted rather than handed to a driver
        // that would refuse it, so the next run starts from a clean directory.
        std::error_code remove_ec;
        std::filesystem::remove(path, remove_ec);
        std::lock_guard<std::mutex> lock(mutex_);
        if (read_generation == generation_) ++stats_.rejected;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (read_generation == generation_) {
            ++stats_.loads;
            stats_.bytes_read += sizeof(header) + bytes.size();
        }
    }
    out = std::move(bytes);
    return true;
}

uint64_t PsoBlobCache::PrefetchFromWarmManifest() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!prefetch_enabled_ || directory_.empty()) return 0;
    prefetched_.clear();
    const WarmPsoBlobPrefetchPlan plan =
        PlanWarmPsoBlobPrefetch(directory_, prefetch_max_bytes_, 0);
    uint64_t read_ahead = 0;
    const std::filesystem::path dir(directory_);
    for (const WarmPsoBlobRecord& record : plan.entries) {
        std::vector<uint8_t> payload;
        if (!ValidatePrefetchedBlob(dir / record.name, scope_, record, prefetch_max_bytes_,
                                    payload)) {
            // A corrupt, truncated or other-version entry is refused, counted and
            // left out of the buffer. The file itself is left for Load's own
            // refusal path, so the read-ahead never deletes a cache file.
            ++stats_.prefetch_refused;
            continue;
        }
        stats_.prefetched_bytes += static_cast<uint64_t>(payload.size());
        prefetched_.emplace(record.key, std::move(payload));
        ++read_ahead;
    }
    return read_ahead;
}

uint64_t PsoBlobCache::PruneToScope() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (directory_.empty()) return 0;
    std::error_code ec;
    if (!std::filesystem::is_directory(directory_, ec)) return 0;
    uint64_t removed = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, ec)) {
        if (ec) break;
        if (!entry.is_regular_file()) continue;
        uint64_t key = 0;
        if (!HasBlobName(entry.path().filename().string(), &key)) continue;
        bool keep = false;
        {
            // The stream is closed before the delete below, because a handle still
            // open on the file makes the delete fail silently on Windows.
            std::ifstream in(entry.path(), std::ios::binary);
            if (in) {
                PsoBlobFileHeader header{};
                in.read(reinterpret_cast<char*>(&header), sizeof(header));
                const bool read = in.gcount() == static_cast<std::streamsize>(sizeof(header));
                keep = read &&
                       std::memcmp(header.magic, kPsoBlobMagic, sizeof(kPsoBlobMagic)) == 0 &&
                       header.format_version == kPsoBlobFormatVersion &&
                       header.header_bytes == sizeof(PsoBlobFileHeader) &&
                       header.header_checksum == HeaderChecksum(header) && header.key == key &&
                       header.adapter_luid == scope_.adapter_luid &&
                       header.driver_version == scope_.driver_version;
            }
        }
        if (keep) continue;
        std::error_code remove_ec;
        if (std::filesystem::remove(entry.path(), remove_ec)) ++removed;
    }
    stats_.pruned += removed;
    return removed;
}

PsoBlobCacheStats PsoBlobCache::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// Issue #1078: sharded PSO packfiles and translation certificates
// ---------------------------------------------------------------------------
namespace {

constexpr uint8_t kPsoPackfileMagic[8] = {'B', 'W', 'P', 'S', 'O', 'P', 'K', '1'};
constexpr uint8_t kPsoPackfileEntryMagic[8] = {'B', 'W', 'P', 'K', 'E', 'N', 'T', '1'};
constexpr uint32_t kPsoPackfileFormatVersion = 1;

struct PsoPackfileFileHeader {
    uint8_t magic[8];
    uint32_t format_version;
    uint32_t header_bytes;
    uint32_t shard_index;
    uint32_t shard_count;
    uint64_t header_checksum;
};
static_assert(sizeof(PsoPackfileFileHeader) == 32, "packfile shard header is 32 bytes");

struct PsoPackfileEntryHeader {
    uint8_t magic[8];
    uint32_t format_version;
    uint32_t header_bytes;
    uint64_t key;
    uint64_t state_digest;
    uint64_t adapter_luid;
    uint64_t driver_version;
    uint64_t lift_options_digest;
    uint64_t shader_ir_digest;
    uint64_t blob_bytes;
    uint64_t blob_checksum;
    uint64_t header_checksum;
};
static_assert(sizeof(PsoPackfileEntryHeader) == 88, "packfile entry header is 88 bytes");

uint64_t PackfileFileHeaderChecksum(PsoPackfileFileHeader header) {
    header.header_checksum = 0;
    return DigestOfBytes(&header, sizeof(header));
}

uint64_t PackfileEntryHeaderChecksum(PsoPackfileEntryHeader header) {
    header.header_checksum = 0;
    return DigestOfBytes(&header, sizeof(header));
}

PsoPackfileFileHeader MakePackfileFileHeader(uint32_t shard_index, uint32_t shard_count) {
    PsoPackfileFileHeader header{};
    std::memcpy(header.magic, kPsoPackfileMagic, sizeof(kPsoPackfileMagic));
    header.format_version = kPsoPackfileFormatVersion;
    header.header_bytes = static_cast<uint32_t>(sizeof(PsoPackfileFileHeader));
    header.shard_index = shard_index;
    header.shard_count = shard_count;
    header.header_checksum = PackfileFileHeaderChecksum(header);
    return header;
}

bool PsoPackfileFileHeaderValid(const PsoPackfileFileHeader& header, uint32_t shard_index,
                                uint32_t shard_count) {
    return std::memcmp(header.magic, kPsoPackfileMagic, sizeof(kPsoPackfileMagic)) == 0 &&
           header.format_version == kPsoPackfileFormatVersion &&
           header.header_bytes == sizeof(PsoPackfileFileHeader) &&
           header.shard_index == shard_index && header.shard_count == shard_count &&
           header.header_checksum == PackfileFileHeaderChecksum(header);
}

}  // namespace

bool PsoPackfileShardedFromValue(const char* value) {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

struct ShardedPsoPackfile::Impl {
    struct Entry {
        uint64_t key = 0;
        uint64_t state_digest = 0;
        PsoBlobScope scope{};
        PsoTranslationCertificate certificate{};
        uint32_t shard = 0;
        uint64_t payload_offset = 0;
        uint64_t payload_bytes = 0;
        uint64_t payload_checksum = 0;
        uint64_t sequence = 0;
        bool live = true;
    };

    struct Shard {
        std::fstream file;
        bool open = false;
        bool exists = false;
        bool valid = true;
        bool corrupt_tail = false;
        uint64_t valid_end = 0;
    };

    mutable std::mutex mutex;
    std::string directory;
    PsoBlobScope scope{};
    uint32_t shard_count = kPsoPackfileShardCount;
    std::vector<Shard> shards;
    std::vector<Entry> entries;
    std::unordered_map<uint64_t, size_t> by_key;
    uint64_t next_sequence = 0;
    PsoPackfileStats stats{};

    std::string PathOf(uint32_t shard_index) const {
        return (std::filesystem::path(directory) /
                ShardedPsoPackfile::ShardFileName(shard_index))
            .string();
    }

    bool OpenReadWriteAt(Shard& shard, uint32_t shard_index) {
        if (shard.file.is_open()) shard.file.close();
        shard.file.clear();
        shard.file.open(PathOf(shard_index), std::ios::in | std::ios::out | std::ios::binary);
        shard.open = shard.file.is_open();
        return shard.open;
    }

    bool CreateFresh(uint32_t shard_index) {
        Shard& shard = shards[shard_index];
        if (shard.file.is_open()) shard.file.close();
        shard.open = false;
        const std::string path = PathOf(shard_index);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        const PsoPackfileFileHeader header = MakePackfileFileHeader(shard_index, shard_count);
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        out.flush();
        const bool ok = static_cast<bool>(out);
        out.close();
        if (!ok) return false;
        shard.exists = true;
        shard.valid = true;
        shard.corrupt_tail = false;
        shard.valid_end = sizeof(PsoPackfileFileHeader);
        return OpenReadWriteAt(shard, shard_index);
    }

    bool PrepareAppend(uint32_t shard_index) {
        Shard& shard = shards[shard_index];
        if (!shard.exists || !shard.valid) return CreateFresh(shard_index);
        if (shard.corrupt_tail) {
            if (shard.file.is_open()) shard.file.close();
            shard.open = false;
            std::error_code ec;
            std::filesystem::resize_file(PathOf(shard_index),
                                         static_cast<std::uintmax_t>(shard.valid_end), ec);
            if (ec) return false;
            shard.corrupt_tail = false;
            if (!OpenReadWriteAt(shard, shard_index)) return false;
        } else if (!shard.open) {
            if (!OpenReadWriteAt(shard, shard_index)) return false;
        }
        return true;
    }

    void ScanShard(uint32_t shard_index) {
        Shard& shard = shards[shard_index];
        const std::string path = PathOf(shard_index);
        std::error_code ec;
        shard.exists = std::filesystem::is_regular_file(path, ec);
        shard.open = false;
        shard.valid = true;
        shard.corrupt_tail = false;
        shard.valid_end = 0;
        if (!shard.exists) return;
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            shard.valid = false;
            shard.corrupt_tail = true;
            ++stats.corrupt_entries;
            return;
        }
        PsoPackfileFileHeader file_header{};
        in.read(reinterpret_cast<char*>(&file_header), sizeof(file_header));
        if (in.gcount() != static_cast<std::streamsize>(sizeof(file_header)) ||
            !PsoPackfileFileHeaderValid(file_header, shard_index, shard_count)) {
            shard.valid = false;
            shard.corrupt_tail = true;
            shard.valid_end = 0;
            ++stats.corrupt_entries;
            return;
        }
        uint64_t offset = sizeof(PsoPackfileFileHeader);
        shard.valid_end = offset;
        for (;;) {
            in.clear();
            in.seekg(static_cast<std::streamoff>(offset));
            PsoPackfileEntryHeader entry_header{};
            in.read(reinterpret_cast<char*>(&entry_header), sizeof(entry_header));
            if (in.gcount() == 0) break;
            const bool header_ok =
                in.gcount() == static_cast<std::streamsize>(sizeof(entry_header)) &&
                std::memcmp(entry_header.magic, kPsoPackfileEntryMagic,
                            sizeof(kPsoPackfileEntryMagic)) == 0 &&
                entry_header.format_version == kPsoPackfileFormatVersion &&
                entry_header.header_bytes == sizeof(PsoPackfileEntryHeader) &&
                entry_header.header_checksum == PackfileEntryHeaderChecksum(entry_header) &&
                entry_header.blob_bytes != 0 &&
                entry_header.blob_bytes <= kPsoPackfileMaxEntryBytes;
            PsoBlobScope entry_scope{};
            entry_scope.adapter_luid = entry_header.adapter_luid;
            entry_scope.driver_version = entry_header.driver_version;
            if (!header_ok || PsoBlobKey(entry_header.state_digest, entry_scope) !=
                                  entry_header.key) {
                shard.corrupt_tail = true;
                ++stats.corrupt_entries;
                break;
            }
            std::vector<uint8_t> payload(static_cast<size_t>(entry_header.blob_bytes));
            in.read(reinterpret_cast<char*>(payload.data()),
                    static_cast<std::streamsize>(payload.size()));
            if (in.gcount() != static_cast<std::streamsize>(payload.size()) ||
                DigestOfBytes(payload.data(), payload.size()) != entry_header.blob_checksum) {
                shard.corrupt_tail = true;
                ++stats.corrupt_entries;
                break;
            }
            Entry entry;
            entry.key = entry_header.key;
            entry.state_digest = entry_header.state_digest;
            entry.scope = entry_scope;
            entry.certificate.lift_options_digest = entry_header.lift_options_digest;
            entry.certificate.shader_ir_digest = entry_header.shader_ir_digest;
            entry.shard = shard_index;
            entry.payload_offset = offset + sizeof(PsoPackfileEntryHeader);
            entry.payload_bytes = entry_header.blob_bytes;
            entry.payload_checksum = entry_header.blob_checksum;
            entry.sequence = next_sequence++;
            entry.live = true;
            const auto previous = by_key.find(entry.key);
            if (previous != by_key.end()) entries[previous->second].live = false;
            by_key[entry.key] = entries.size();
            entries.push_back(entry);
            ++stats.entries_indexed;
            offset += sizeof(PsoPackfileEntryHeader) + entry_header.blob_bytes;
            shard.valid_end = offset;
        }
        in.close();
        const auto file_size = std::filesystem::file_size(path, ec);
        if (!ec && shard.valid_end < file_size) shard.corrupt_tail = true;
        OpenReadWriteAt(shard, shard_index);
    }

    void SetDirectoryLocked(std::string next_directory, uint32_t next_shard_count) {
        for (Shard& shard : shards) {
            if (shard.file.is_open()) shard.file.close();
        }
        shards.clear();
        entries.clear();
        by_key.clear();
        next_sequence = 0;
        stats = PsoPackfileStats{};
        directory = std::move(next_directory);
        shard_count = next_shard_count == 0 ? kPsoPackfileShardCount : next_shard_count;
        if (directory.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (!std::filesystem::is_directory(directory, ec)) {
            directory.clear();
            return;
        }
        shards.resize(shard_count);
        stats.shards = shard_count;
        for (uint32_t i = 0; i < shard_count; ++i) ScanShard(i);
    }

    bool AppendLocked(uint64_t state_digest, const PsoTranslationCertificate& certificate,
                      const void* blob, size_t size) {
        if (directory.empty()) return false;
        if (blob == nullptr || size == 0 || size > kPsoPackfileMaxEntryBytes) {
            ++stats.append_failures;
            return false;
        }
        const uint64_t key = PsoBlobKey(state_digest, scope);
        const uint32_t shard_index = static_cast<uint32_t>(key % shard_count);
        if (!PrepareAppend(shard_index)) {
            ++stats.append_failures;
            return false;
        }
        Shard& shard = shards[shard_index];
        PsoPackfileEntryHeader entry_header{};
        std::memcpy(entry_header.magic, kPsoPackfileEntryMagic,
                    sizeof(kPsoPackfileEntryMagic));
        entry_header.format_version = kPsoPackfileFormatVersion;
        entry_header.header_bytes = static_cast<uint32_t>(sizeof(PsoPackfileEntryHeader));
        entry_header.key = key;
        entry_header.state_digest = state_digest;
        entry_header.adapter_luid = scope.adapter_luid;
        entry_header.driver_version = scope.driver_version;
        entry_header.lift_options_digest = certificate.lift_options_digest;
        entry_header.shader_ir_digest = certificate.shader_ir_digest;
        entry_header.blob_bytes = size;
        entry_header.blob_checksum = DigestOfBytes(blob, size);
        entry_header.header_checksum = PackfileEntryHeaderChecksum(entry_header);
        const uint64_t offset = shard.valid_end;
        shard.file.clear();
        shard.file.seekp(static_cast<std::streamoff>(offset));
        shard.file.write(reinterpret_cast<const char*>(&entry_header),
                         sizeof(entry_header));
        shard.file.write(static_cast<const char*>(blob), static_cast<std::streamsize>(size));
        shard.file.flush();
        if (!shard.file.good()) {
            shard.file.close();
            shard.open = false;
            std::error_code ec;
            std::filesystem::resize_file(PathOf(shard_index),
                                         static_cast<std::uintmax_t>(offset), ec);
            OpenReadWriteAt(shard, shard_index);
            ++stats.append_failures;
            return false;
        }
        shard.valid_end = offset + sizeof(PsoPackfileEntryHeader) + size;
        Entry entry;
        entry.key = key;
        entry.state_digest = state_digest;
        entry.scope = scope;
        entry.certificate = certificate;
        entry.shard = shard_index;
        entry.payload_offset = offset + sizeof(PsoPackfileEntryHeader);
        entry.payload_bytes = size;
        entry.payload_checksum = entry_header.blob_checksum;
        entry.sequence = next_sequence++;
        entry.live = true;
        const auto previous = by_key.find(key);
        if (previous != by_key.end()) entries[previous->second].live = false;
        by_key[key] = entries.size();
        entries.push_back(entry);
        ++stats.appends;
        stats.bytes_appended += sizeof(PsoPackfileEntryHeader) + size;
        return true;
    }

    bool LookupLocked(uint64_t state_digest, const PsoTranslationCertificate& certificate,
                      std::vector<uint8_t>& out) {
        out.clear();
        if (directory.empty()) return false;
        ++stats.lookups;
        const uint64_t key = PsoBlobKey(state_digest, scope);
        const auto found = by_key.find(key);
        if (found == by_key.end() || !entries[found->second].live) {
            ++stats.misses;
            return false;
        }
        Entry& entry = entries[found->second];
        if (!entry.certificate.Matches(certificate)) {
            ++stats.certificate_mismatches;
            ++stats.stale_rejected;
            ++stats.misses;
            entry.live = false;
            by_key.erase(found);
            return false;
        }
        if (!(entry.scope == scope)) {
            ++stats.stale_rejected;
            ++stats.misses;
            entry.live = false;
            by_key.erase(found);
            return false;
        }
        Shard& shard = shards[entry.shard];
        if (!shard.open && !OpenReadWriteAt(shard, entry.shard)) {
            ++stats.misses;
            return false;
        }
        std::vector<uint8_t> payload(static_cast<size_t>(entry.payload_bytes));
        shard.file.clear();
        shard.file.seekg(static_cast<std::streamoff>(entry.payload_offset));
        shard.file.read(reinterpret_cast<char*>(payload.data()),
                        static_cast<std::streamsize>(payload.size()));
        if (shard.file.gcount() != static_cast<std::streamsize>(payload.size()) ||
            DigestOfBytes(payload.data(), payload.size()) != entry.payload_checksum) {
            ++stats.stale_rejected;
            ++stats.corrupt_entries;
            ++stats.misses;
            entry.live = false;
            by_key.erase(found);
            return false;
        }
        ++stats.hits;
        out = std::move(payload);
        return true;
    }

    uint64_t CompactLocked() {
        if (directory.empty()) return 0;
        uint64_t removed_total = 0;
        uint64_t reclaimed_total = 0;
        for (uint32_t shard_index = 0; shard_index < shard_count; ++shard_index) {
            Shard& shard = shards[shard_index];
            if (!shard.exists) continue;
            uint64_t dead_count = 0;
            for (const Entry& entry : entries) {
                if (entry.shard == shard_index && !entry.live) ++dead_count;
            }
            if (shard.valid && !shard.corrupt_tail && dead_count == 0) continue;
            std::error_code ec;
            const auto old_size = std::filesystem::file_size(PathOf(shard_index), ec);
            const uint64_t old_size_value = ec ? 0ull : static_cast<uint64_t>(old_size);
            std::vector<size_t> live_indices;
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].shard == shard_index && entries[i].live) live_indices.push_back(i);
            }
            std::sort(live_indices.begin(), live_indices.end(), [this](size_t lhs, size_t rhs) {
                return entries[lhs].sequence < entries[rhs].sequence;
            });
            if (shard.file.is_open()) shard.file.close();
            shard.open = false;
            const std::string path = PathOf(shard_index);
            const std::string temp_path =
                path + ".compact" + std::to_string(g_pso_blob_temp_counter.fetch_add(1));
            std::ifstream old_in(path, std::ios::binary);
            std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
            if (!out) {
                if (!shard.valid) CreateFresh(shard_index);
                else OpenReadWriteAt(shard, shard_index);
                continue;
            }
            uint64_t cursor = sizeof(PsoPackfileFileHeader);
            const PsoPackfileFileHeader file_header =
                MakePackfileFileHeader(shard_index, shard_count);
            out.write(reinterpret_cast<const char*>(&file_header), sizeof(file_header));
            std::vector<std::pair<size_t, uint64_t>> offsets;
            uint64_t removed_here = 0;
            for (size_t index : live_indices) {
                Entry& entry = entries[index];
                std::vector<uint8_t> payload(static_cast<size_t>(entry.payload_bytes));
                bool ok = old_in && static_cast<bool>(old_in);
                if (ok) {
                    old_in.clear();
                    old_in.seekg(static_cast<std::streamoff>(entry.payload_offset));
                    old_in.read(reinterpret_cast<char*>(payload.data()),
                                static_cast<std::streamsize>(payload.size()));
                    ok = old_in.gcount() == static_cast<std::streamsize>(payload.size()) &&
                         DigestOfBytes(payload.data(), payload.size()) == entry.payload_checksum;
                }
                if (!ok) {
                    entry.live = false;
                    ++removed_here;
                    continue;
                }
                PsoPackfileEntryHeader entry_header{};
                std::memcpy(entry_header.magic, kPsoPackfileEntryMagic,
                            sizeof(kPsoPackfileEntryMagic));
                entry_header.format_version = kPsoPackfileFormatVersion;
                entry_header.header_bytes =
                    static_cast<uint32_t>(sizeof(PsoPackfileEntryHeader));
                entry_header.key = entry.key;
                entry_header.state_digest = entry.state_digest;
                entry_header.adapter_luid = entry.scope.adapter_luid;
                entry_header.driver_version = entry.scope.driver_version;
                entry_header.lift_options_digest = entry.certificate.lift_options_digest;
                entry_header.shader_ir_digest = entry.certificate.shader_ir_digest;
                entry_header.blob_bytes = entry.payload_bytes;
                entry_header.blob_checksum = entry.payload_checksum;
                entry_header.header_checksum = PackfileEntryHeaderChecksum(entry_header);
                out.write(reinterpret_cast<const char*>(&entry_header), sizeof(entry_header));
                out.write(reinterpret_cast<const char*>(payload.data()),
                          static_cast<std::streamsize>(payload.size()));
                offsets.emplace_back(index, cursor + sizeof(PsoPackfileEntryHeader));
                cursor += sizeof(PsoPackfileEntryHeader) + payload.size();
            }
            if (old_in.is_open()) old_in.close();
            out.flush();
            const bool write_ok = static_cast<bool>(out);
            out.close();
            if (!write_ok || !ReplaceFileAtomically(temp_path, path)) {
                std::error_code remove_ec;
                std::filesystem::remove(temp_path, remove_ec);
                OpenReadWriteAt(shard, shard_index);
                continue;
            }
            for (const auto& update : offsets) entries[update.first].payload_offset = update.second;
            shard.exists = true;
            shard.valid = true;
            shard.corrupt_tail = false;
            shard.valid_end = cursor;
            const auto new_size = std::filesystem::file_size(path, ec);
            const uint64_t new_size_value = ec ? cursor : static_cast<uint64_t>(new_size);
            if (old_size_value > new_size_value) reclaimed_total += old_size_value - new_size_value;
            removed_total += dead_count + removed_here;
            if (shard.valid_end != cursor) shard.valid_end = cursor;
            ++stats.compaction_runs;
            OpenReadWriteAt(shard, shard_index);
        }
        by_key.clear();
        for (size_t i = 0; i < entries.size(); ++i) {
            Entry& entry = entries[i];
            if (!entry.live) continue;
            const auto found = by_key.find(entry.key);
            if (found == by_key.end()) {
                by_key[entry.key] = i;
                continue;
            }
            Entry& previous = entries[found->second];
            if (previous.sequence < entry.sequence) {
                previous.live = false;
                by_key[entry.key] = i;
            } else {
                entry.live = false;
            }
        }
        stats.compacted_entries += removed_total;
        stats.reclaimed_bytes += reclaimed_total;
        return removed_total;
    }
};

ShardedPsoPackfile::ShardedPsoPackfile() = default;

ShardedPsoPackfile::ShardedPsoPackfile(std::string directory, uint32_t shard_count)
    : impl_(std::make_unique<Impl>()) {
    SetDirectory(std::move(directory), shard_count);
}

ShardedPsoPackfile::~ShardedPsoPackfile() = default;

void ShardedPsoPackfile::SetDirectory(std::string directory, uint32_t shard_count) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->SetDirectoryLocked(std::move(directory), shard_count);
}

const std::string& ShardedPsoPackfile::directory() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->directory : kEmpty;
}

uint32_t ShardedPsoPackfile::shard_count() const noexcept {
    return impl_ ? impl_->shard_count : 0u;
}

std::string ShardedPsoPackfile::ShardFileName(uint32_t shard_index) {
    return std::string(kPsoPackfilePrefix) + HexDigits(static_cast<uint64_t>(shard_index)) + ".bin";
}

void ShardedPsoPackfile::SetScope(const PsoBlobScope& scope) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->scope = scope;
}

const PsoBlobScope& ShardedPsoPackfile::scope() const noexcept {
    static const PsoBlobScope kEmpty;
    return impl_ ? impl_->scope : kEmpty;
}

bool ShardedPsoPackfile::Append(uint64_t state_digest,
                                const PsoTranslationCertificate& certificate, const void* blob,
                                size_t size) {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->AppendLocked(state_digest, certificate, blob, size);
}

bool ShardedPsoPackfile::Lookup(uint64_t state_digest,
                                const PsoTranslationCertificate& certificate,
                                std::vector<uint8_t>& out) {
    out.clear();
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->LookupLocked(state_digest, certificate, out);
}

uint64_t ShardedPsoPackfile::Compact() {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->CompactLocked();
}

size_t ShardedPsoPackfile::EntryCount() const {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    size_t count = 0;
    for (const Impl::Entry& entry : impl_->entries) {
        if (entry.live) ++count;
    }
    return count;
}

std::vector<uint64_t> ShardedPsoPackfile::Keys() const {
    std::vector<uint64_t> keys;
    if (!impl_) return keys;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    keys.reserve(impl_->by_key.size());
    for (const Impl::Entry& entry : impl_->entries) {
        if (entry.live) keys.push_back(entry.key);
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

PsoPackfileStats ShardedPsoPackfile::Stats() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stats;
}

// ---------------------------------------------------------------------------
// F29: pipeline state residency
// ---------------------------------------------------------------------------

PsoResidencyTracker::PsoResidencyTracker(uint64_t max_resident_graphics,
                                        uint32_t cold_after_sweeps,
                                        uint32_t max_idle_graphics)
    : max_resident_graphics_(max_resident_graphics == 0 ? kDefaultPsoResidentGraphics
                                                       : max_resident_graphics),
      cold_after_sweeps_(cold_after_sweeps),
      max_idle_graphics_(max_idle_graphics) {}

bool PsoResidencyTracker::ProtectedLocked(uint64_t key) const {
    if (!cull_chain_protection_armed_) return false;
    const auto it = entries_.find(key);
    if (it != entries_.end()) return IsCullChainRole(it->second.chain_role);
    const auto pending = pending_roles_.find(key);
    return pending != pending_roles_.end() && IsCullChainRole(pending->second);
}

void PsoResidencyTracker::SetCullChainProtectionArmed(bool armed) {
    std::lock_guard<std::mutex> lock(mutex_);
    cull_chain_protection_armed_ = armed;
}

bool PsoResidencyTracker::cull_chain_protection_armed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cull_chain_protection_armed_;
}

bool PsoResidencyTracker::SetChainRole(uint64_t key, PsoChainRole role) {
    if (key == 0 || !IsCullChainRole(role)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it != entries_.end()) {
        it->second.chain_role = role;
    } else {
        pending_roles_[key] = role;
    }
    return true;
}

PsoChainRole PsoResidencyTracker::ChainRoleOf(uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it != entries_.end()) return it->second.chain_role;
    const auto pending = pending_roles_.find(key);
    return pending == pending_roles_.end() ? PsoChainRole::kNone : pending->second;
}

bool PsoResidencyTracker::IsCullChainProtected(uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ProtectedLocked(key);
}

void PsoResidencyTracker::Track(uint64_t key, PsoKind kind, PsoChainRole role) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!IsCullChainRole(role)) {
        const auto pending = pending_roles_.find(key);
        if (pending != pending_roles_.end()) role = pending->second;
    }
    auto it = entries_.find(key);
    if (it != entries_.end()) {
        if (it->second.resident) return;
        // A state that was evicted and is being made again is resident again.
        it->second.resident = true;
        it->second.kind = kind;
        it->second.last_drawn_sweep = sweep_;
        if (IsCullChainRole(role)) it->second.chain_role = role;
        // F57: a state just made has drawn with nothing yet, even if the draw
        // that made it is on its way - the draw marks the window when it lands.
        it->second.drawn_since_flush = false;
        if (kind == PsoKind::kCompute) {
            ++resident_compute_;
        } else {
            ++resident_graphics_;
        }
        return;
    }
    Entry entry;
    entry.kind = kind;
    entry.last_drawn_sweep = sweep_;
    entry.chain_role = role;
    entries_.emplace(key, entry);
    pending_roles_.erase(key);
    ++stats_.tracked;
    if (kind == PsoKind::kCompute) {
        ++resident_compute_;
    } else {
        ++resident_graphics_;
    }
}

void PsoResidencyTracker::MarkDrawn(uint64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) return;
    it->second.last_drawn_sweep = sweep_;
    it->second.drawn_since_flush = true;
    ++it->second.use_count;
    ++stats_.drawn;
}

bool PsoResidencyTracker::IsResident(uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    return it != entries_.end() && it->second.resident;
}

bool PsoResidencyTracker::KindOf(uint64_t key, PsoKind* out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end() || !it->second.resident) return false;
    if (out != nullptr) *out = it->second.kind;
    return true;
}

std::vector<uint64_t> PsoResidencyTracker::ColdGraphicsLocked(uint64_t target_resident,
                                                             uint64_t max_evictions) {
    ++sweep_;
    ++stats_.sweeps;
    std::vector<uint64_t> cold;
    for (const auto& kv : entries_) {
        if (!kv.second.resident) continue;
        if (kv.second.kind == PsoKind::kCompute) {
            ++stats_.retained_compute;
            continue;
        }
        // Issue #997: a cull-chain state under armed protection is never named.
        if (cull_chain_protection_armed_ && IsCullChainRole(kv.second.chain_role)) {
            ++stats_.retained_cull_chain;
            continue;
        }
        if (sweep_ - kv.second.last_drawn_sweep <= cold_after_sweeps_) {
            ++stats_.retained_hot;
            continue;
        }
        cold.push_back(kv.first);
    }
    // The oldest use goes first, so a sweep that cannot reach the target still
    // names the states whose loss costs the least.
    uint64_t needed = resident_graphics_ > target_resident
                          ? resident_graphics_ - target_resident
                          : 0;
    if (needed > max_evictions) needed = max_evictions;
    std::sort(cold.begin(), cold.end(), [this](uint64_t a, uint64_t b) {
        const auto& left = entries_.at(a);
        const auto& right = entries_.at(b);
        if (left.last_drawn_sweep != right.last_drawn_sweep) {
            return left.last_drawn_sweep < right.last_drawn_sweep;
        }
        if (left.use_count != right.use_count) return left.use_count < right.use_count;
        return a < b;
    });
    if (cold.size() > needed) cold.resize(static_cast<size_t>(needed));
    stats_.candidates += cold.size();
    return cold;
}

std::vector<uint64_t> PsoResidencyTracker::ColdGraphics() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ColdGraphicsLocked(max_resident_graphics_, ~0ull);
}

std::vector<uint64_t> PsoResidencyTracker::ColdGraphicsToward(uint64_t target_resident,
                                                             uint64_t max_evictions) {
    std::lock_guard<std::mutex> lock(mutex_);
    return ColdGraphicsLocked(target_resident, max_evictions);
}

void PsoResidencyTracker::MarkEvicted(uint64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end() || !it->second.resident) return;
    // Issue #997: a cull-chain state under armed protection is not released, so
    // a caller that names one anyway cannot drop it.
    if (cull_chain_protection_armed_ && IsCullChainRole(it->second.chain_role)) {
        ++stats_.retained_cull_chain;
        return;
    }
    it->second.resident = false;
    // F57: the release is remembered past the release, so a state that is made
    // again carries its mark with it.
    if (dropped_once_.insert(key).second) ++stats_.dropped_once;
    if (it->second.kind == PsoKind::kCompute) {
        if (resident_compute_ > 0) --resident_compute_;
    } else if (resident_graphics_ > 0) {
        --resident_graphics_;
    }
    ++stats_.evicted;
}

namespace {

// The oldest draw goes first, then the fewest uses, then the lower key: the
// same order a sweep names its candidates in, because the loss of a state no
// window drew with costs the least.
template <typename Entries>
void OldestDrawFirst(const Entries& entries, std::vector<uint64_t>& keys) {
    std::sort(keys.begin(), keys.end(), [&entries](uint64_t a, uint64_t b) {
        const auto& left = entries.at(a);
        const auto& right = entries.at(b);
        if (left.last_drawn_sweep != right.last_drawn_sweep) {
            return left.last_drawn_sweep < right.last_drawn_sweep;
        }
        if (left.use_count != right.use_count) return left.use_count < right.use_count;
        return a < b;
    });
}

}  // namespace

std::vector<uint64_t> PsoResidencyTracker::TakeUndrawnGraphics() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint64_t> undrawn;
    for (const auto& kv : entries_) {
        if (!kv.second.resident) continue;
        if (kv.second.kind == PsoKind::kCompute) continue;
        // Issue #997: a cull-chain state under armed protection is never named.
        if (cull_chain_protection_armed_ && IsCullChainRole(kv.second.chain_role)) {
            ++stats_.retained_cull_chain;
            continue;
        }
        if (kv.second.drawn_since_flush) continue;
        if (dropped_once_.count(kv.first) != 0) continue;
        undrawn.push_back(kv.first);
    }
    OldestDrawFirst(entries_, undrawn);
    // The window closes here: every mark is cleared, so the next flush reads
    // the draws of its own window only.
    for (auto& kv : entries_) kv.second.drawn_since_flush = false;
    return undrawn;
}

std::vector<uint64_t> PsoResidencyTracker::GraphicsToShed(size_t max_keys) {
    if (max_keys == 0) return {};
    // Three buckets, in the order the shed takes them: the states the last
    // window did not draw with, the dropped-once ones the routine release
    // spares, and finally the drawn ones - the last resort, taken only when
    // nothing colder is left. The snapshot is copied under the lock and the
    // ordering decision is made outside it.
    struct Candidate {
        uint64_t key = 0;
        uint64_t last_drawn_sweep = 0;
        uint64_t use_count = 0;
        int bucket = 2;
    };
    std::vector<Candidate> candidates;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        candidates.reserve(entries_.size());
        for (const auto& kv : entries_) {
            if (!kv.second.resident) continue;
            if (kv.second.kind == PsoKind::kCompute) continue;
            // Issue #997: a cull-chain state under armed protection is never shed.
            if (cull_chain_protection_armed_ && IsCullChainRole(kv.second.chain_role)) {
                ++stats_.retained_cull_chain;
                continue;
            }
            Candidate c;
            c.key = kv.first;
            c.last_drawn_sweep = kv.second.last_drawn_sweep;
            c.use_count = kv.second.use_count;
            if (!kv.second.drawn_since_flush) {
                c.bucket = dropped_once_.count(kv.first) != 0 ? 1 : 0;
            } else {
                c.bucket = 2;
            }
            candidates.push_back(c);
        }
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& left, const Candidate& right) {
                  if (left.bucket != right.bucket) return left.bucket < right.bucket;
                  if (left.last_drawn_sweep != right.last_drawn_sweep) {
                      return left.last_drawn_sweep < right.last_drawn_sweep;
                  }
                  if (left.use_count != right.use_count) {
                      return left.use_count < right.use_count;
                  }
                  return left.key < right.key;
              });
    std::vector<uint64_t> shed;
    shed.reserve(std::min(max_keys, candidates.size()));
    for (const Candidate& candidate : candidates) {
        if (shed.size() == max_keys) break;
        shed.push_back(candidate.key);
    }
    return shed;
}

bool PsoResidencyTracker::WasDroppedOnce(uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dropped_once_.count(key) != 0;
}

uint64_t PsoResidencyTracker::resident_graphics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return resident_graphics_;
}

uint64_t PsoResidencyTracker::idle_graphics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t idle = 0;
    for (const auto& kv : entries_) {
        if (!kv.second.resident || kv.second.kind == PsoKind::kCompute) continue;
        if (!kv.second.drawn_since_flush) ++idle;
    }
    return idle;
}

bool PsoResidencyTracker::IdleOverCap() const {
    if (max_idle_graphics_ == 0) return false;
    return idle_graphics() > max_idle_graphics_;
}

PsoResidencyStats PsoResidencyTracker::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    PsoResidencyStats stats = stats_;
    stats.resident_graphics = resident_graphics_;
    stats.resident_compute = resident_compute_;
    return stats;
}

PsoEvictionOutcome PersistThenEvict(PsoResidencyTracker& tracker,
                                    const std::vector<uint64_t>& cold,
                                    const std::function<bool(uint64_t)>& persist,
                                    const std::function<void(uint64_t)>& evict) {
    PsoEvictionOutcome outcome;
    outcome.considered = cold.size();
    for (uint64_t key : cold) {
        if (persist && !persist(key)) {
            // Nothing was written, so nothing is dropped: a state without a blob
            // could only be rebuilt by compiling it again.
            ++outcome.persist_failed;
            continue;
        }
        ++outcome.persisted;
        if (evict) evict(key);
        tracker.MarkEvicted(key);
        ++outcome.evicted;
    }
    return outcome;
}

namespace {

uint64_t ComKeyFold(uint64_t h, uint64_t value) {
    h ^= value;
    h *= 1099511628211ull;
    return h;
}

}  // namespace

// Issue #1221: the pre-translation key the COM cache-record path looks up before
// shader stage translation and proxy allocation. It folds the raw console-stage
// digests and the description's output fields, the same shape the translated
// state digest uses, so a repeated raw description answers the held state and a
// state under another signature or another target layout is a new record.
uint64_t ComGraphicsCacheRecordKey(const ComGraphicsCacheKeyInputs& inputs) {
    uint64_t digest = 1469598103934665603ull;
    for (uint64_t stage : inputs.stage_digests) {
        digest = ComKeyFold(digest, stage);
    }
    digest = ComKeyFold(digest, inputs.render_target_count);
    const uint32_t count =
        inputs.render_target_count < 8u ? inputs.render_target_count : 8u;
    for (uint32_t i = 0; i < count; ++i) {
        digest = ComKeyFold(digest, inputs.rtv_formats[i]);
    }
    digest = ComKeyFold(digest, inputs.dsv_format);
    digest = ComKeyFold(digest, inputs.sample_count);
    digest = ComKeyFold(digest, inputs.root_signature_digest);
    return digest;
}

// Issue #1235: the pre-translation key the pipeline-cache description record
// path looks up before any block is translated. Issue #1241: it folds the root
// signature digest, the stage-slot block count and each stage-slot block's raw
// code digest and size in slot order, then the fixed-function shape (render
// target count and formats, depth-stencil format, sample count), matching the
// stable fields the #1221 key uses. The two leading structure blocks and the
// copied metadata are not folded: the console cache walker rewrites them
// between repeated requests for the same record, so they made every early
// admission miss.
uint64_t ComCacheDescRecordKey(const ComCacheDescKeyInputs& inputs) {
    uint64_t digest = 1469598103934665603ull;
    digest = ComKeyFold(digest, inputs.root_signature_digest);
    digest = ComKeyFold(digest, inputs.block_count);
    const uint32_t count = inputs.block_count < kComCacheDescMaxBlocks
                               ? inputs.block_count
                               : kComCacheDescMaxBlocks;
    for (uint32_t i = 0; i < count; ++i) {
        digest = ComKeyFold(digest, inputs.code_digests[i]);
        digest = ComKeyFold(digest, inputs.code_sizes[i]);
        digest = ComKeyFold(digest, inputs.stage_metadata_digests[i]);
    }
    // Issue #1261: fold the decoded state inputs, not only the raw stage code
    // and the render-target shape, so distinct blend, rasterizer, depth-stencil,
    // topology, input-layout or metadata states never collide on one key.
    digest = ComKeyFold(digest, inputs.fixed_function_digest);
    digest = ComKeyFold(digest, inputs.input_signature_digest);
    digest = ComKeyFold(digest, inputs.render_target_count);
    const uint32_t targets =
        inputs.render_target_count < 8u ? inputs.render_target_count : 8u;
    for (uint32_t i = 0; i < targets; ++i) {
        digest = ComKeyFold(digest, inputs.rtv_formats[i]);
    }
    digest = ComKeyFold(digest, inputs.dsv_format);
    digest = ComKeyFold(digest, inputs.sample_count);
    return digest;
}

// Issue #1198: the digest of a handle-path graphics state's complete
// fixed-function shape. Every field that changes what the host PSO does is
// folded in a fixed order, so two shapes name the same digest only when they
// would build the same state. The target formats past `render_target_count`
// are not folded, so an unused slot cannot split one state into two keys.
uint64_t HandleGraphicsFixedFunctionDigest(const HandleGraphicsFixedFunctionKey& key) {
    uint64_t digest = 1469598103934665603ull;
    digest = ComKeyFold(digest, key.primitive_topology_type);
    digest = ComKeyFold(digest, key.sample_mask);
    digest = ComKeyFold(digest, key.render_target_count);
    const uint32_t targets = key.render_target_count < 8u ? key.render_target_count : 8u;
    for (uint32_t i = 0; i < targets; ++i) {
        digest = ComKeyFold(digest, key.rtv_formats[i]);
    }
    digest = ComKeyFold(digest, key.dsv_format);
    digest = ComKeyFold(digest, key.sample_count);
    digest = ComKeyFold(digest, key.blend_state_hash);
    digest = ComKeyFold(digest, key.rasterizer_state_hash);
    digest = ComKeyFold(digest, key.depth_stencil_state_hash);
    return digest;
}

// Issue #1198: the handle-path graphics state key. It mixes the two translated
// shader hashes, the colour format, the sample count, the root signature digest
// and the fixed-function digest. Both the handle path and the COM path fold the
// same fields in the same order, so a state built from the same description
// answers the same key on either surface.
uint64_t HandleGraphicsPsoKey(uint64_t vs_translated_hash, uint64_t ps_translated_hash,
                              uint32_t rtv_format, uint32_t sample_count,
                              uint64_t root_signature_digest,
                              uint64_t fixed_function_digest) {
    uint64_t key = ComKeyFold(1469598103934665603ull, vs_translated_hash);
    key = ComKeyFold(key, ps_translated_hash);
    key = ComKeyFold(key, rtv_format);
    key = ComKeyFold(key, sample_count);
    key = ComKeyFold(key, root_signature_digest);
    key = ComKeyFold(key, fixed_function_digest);
    return key;
}

// Issue #1235: a record answered from the held COM cache-record proxy created
// no state, so it is a reuse and never a created cache-desc state; only a
// record the creation path built counts as created, and only a refused or
// failed record counts as refused.
CacheDescRecordCounts ClassifyCacheDescRecordAnswer(bool succeeded, bool com_reuse_hit,
                                                    bool depth_only_shape) {
    CacheDescRecordCounts counts;
    if (!succeeded) {
        counts.refused = true;
        return counts;
    }
    if (com_reuse_hit) {
        counts.reused = true;
        return counts;
    }
    counts.created = true;
    counts.depth_only = depth_only_shape;
    return counts;
}

ComPsoCacheRecord::ComPsoCacheRecord(uint64_t resident_ceiling, uint64_t created_ceiling,
                                     uint32_t cold_after_sweeps,
                                     ComSweepTargetSpec sweep_target)
    : residency_(resident_ceiling, cold_after_sweeps),
      created_ceiling_(created_ceiling),
      sweep_target_(sweep_target) {}

void ComPsoCacheRecord::SetCreatedCeiling(uint64_t ceiling) {
    std::lock_guard<std::mutex> lock(mutex_);
    created_ceiling_ = ceiling;
}

uint64_t ComPsoCacheRecord::created_ceiling() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return created_ceiling_;
}

void ComPsoCacheRecord::SetSweepTarget(ComSweepTargetSpec target) {
    std::lock_guard<std::mutex> lock(mutex_);
    sweep_target_ = target;
}

ComSweepTargetSpec ComPsoCacheRecord::sweep_target() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sweep_target_;
}

void ComPsoCacheRecord::SetRecordCeiling(uint64_t ceiling) {
    std::lock_guard<std::mutex> lock(mutex_);
    record_ceiling_ = ceiling;
}

uint64_t ComPsoCacheRecord::record_ceiling() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return record_ceiling_;
}

uint64_t ComPsoCacheRecord::record_calls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return record_calls_;
}

ComPsoCacheRecord::Decision ComPsoCacheRecord::Admit(uint64_t key, PsoKind kind,
                                                     PsoChainRole role, bool record_call,
                                                     bool* refused_by_record_ceiling) {
    if (refused_by_record_ceiling != nullptr) *refused_by_record_ceiling = false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (held_.find(key) != held_.end() && residency_.IsResident(key)) {
        ++reused_;
        // Issue #1225: a reuse hit is a record call and is still answered at
        // the record call ceiling.
        if (record_call) ++record_calls_;
        return Decision::kReuse;
    }
    // A held mark whose residency entry is gone is stale; drop it so the key
    // is created again instead of being reported as held forever.
    held_.erase(key);
    // Issue #1225: the record call ceiling is checked before the created-state
    // ceiling, so a new record past it is refused and counted there. Reuse
    // hits above returned before this check and are unaffected.
    if (record_call && record_ceiling_ != 0 && record_calls_ >= record_ceiling_) {
        ++record_ceiling_refused_;
        if (refused_by_record_ceiling != nullptr) *refused_by_record_ceiling = true;
        return Decision::kRefused;
    }
    if (created_ceiling_ != 0 && created_ >= created_ceiling_) {
        ++ceiling_refused_;
        return Decision::kRefused;
    }
    residency_.Track(key, kind, role);
    held_.insert(key);
    ++created_;
    if (record_call) ++record_calls_;
    return Decision::kCreate;
}

void ComPsoCacheRecord::Rollback(uint64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (held_.erase(key) == 0) return;
    residency_.MarkEvicted(key);
    if (created_ > 0) --created_;
}

bool ComPsoCacheRecord::Holds(uint64_t key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return held_.find(key) != held_.end() && residency_.IsResident(key);
}

bool ComPsoCacheRecord::IsResident(uint64_t key) const {
    return residency_.IsResident(key);
}

void ComPsoCacheRecord::MarkDrawn(uint64_t key) {
    residency_.MarkDrawn(key);
}

uint64_t ComPsoCacheRecord::created() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return created_;
}

bool ComPsoCacheRecord::CeilingReached() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return created_ceiling_ != 0 && created_ >= created_ceiling_;
}

bool ComPsoCacheRecord::ShouldSweep() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (created_ == 0) return false;
    if (created_ % 64u == 0u) return true;
    const uint64_t resident = residency_.resident_graphics();
    if (sweep_target_.armed()) {
        return resident > ComSweepTargetResident(sweep_target_, resident);
    }
    return resident > residency_.ceiling_graphics();
}

PsoEvictionOutcome ComPsoCacheRecord::Sweep(const std::function<bool(uint64_t)>& persist,
                                            const std::function<void(uint64_t)>& evict) {
    std::vector<uint64_t> cold;
    uint64_t resident_before = 0;
    uint64_t target = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resident_before = residency_.resident_graphics();
        target = sweep_target_.armed()
                     ? ComSweepTargetResident(sweep_target_, resident_before)
                     : residency_.ceiling_graphics();
        cold = residency_.ColdGraphicsToward(target, kComSweepMaxEvictions);
    }
    const PsoEvictionOutcome outcome = PersistThenEvict(residency_, cold, persist, evict);
    std::lock_guard<std::mutex> lock(mutex_);
    for (uint64_t key : cold) {
        if (!residency_.IsResident(key)) held_.erase(key);
    }
    swept_ += outcome.evicted;
    persist_failed_ += outcome.persist_failed;
    last_sweep_resident_before_ = resident_before;
    last_sweep_resident_after_ = residency_.resident_graphics();
    last_sweep_evicted_ = outcome.evicted;
    last_sweep_refused_ = outcome.persist_failed;
    last_sweep_target_ = target;
    return outcome;
}

ComCacheRecordStats ComPsoCacheRecord::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ComCacheRecordStats stats;
    stats.created = created_;
    stats.reused = reused_;
    stats.ceiling_refused = ceiling_refused_;
    stats.swept = swept_;
    stats.persist_failed = persist_failed_;
    stats.resident = held_.size();
    stats.sweep_resident_before = last_sweep_resident_before_;
    stats.sweep_resident_after = last_sweep_resident_after_;
    stats.sweep_evicted = last_sweep_evicted_;
    stats.sweep_refused = last_sweep_refused_;
    stats.sweep_target = last_sweep_target_;
    stats.record_calls = record_calls_;
    stats.record_ceiling_refused = record_ceiling_refused_;
    return stats;
}

}  // namespace blackwall::gpu
