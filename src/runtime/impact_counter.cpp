// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/impact_counter.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "blackwall/runtime/crash_report.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall {

namespace {

std::string HexValue(uint64_t value) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%llx", static_cast<unsigned long long>(value));
    return std::string(buffer);
}

// Highest call count first; ties broken by the most recent hit.
bool FrequencyBefore(const ImpactEntry& a, const ImpactEntry& b) {
    if (a.calls != b.calls) return a.calls > b.calls;
    if (a.last_sequence != b.last_sequence) return a.last_sequence > b.last_sequence;
    if (a.name != b.name) return a.name < b.name;
    return static_cast<int>(a.kind) < static_cast<int>(b.kind);
}

// Most recent hit first; ties broken by call count.
bool RecencyBefore(const ImpactEntry& a, const ImpactEntry& b) {
    if (a.last_sequence != b.last_sequence) return a.last_sequence > b.last_sequence;
    if (a.calls != b.calls) return a.calls > b.calls;
    if (a.name != b.name) return a.name < b.name;
    return static_cast<int>(a.kind) < static_cast<int>(b.kind);
}

// What the crash path gets instead of a summary when the faulting thread holds
// the table lock. One line, so the report stays bounded.
constexpr char kSummaryUnavailable[] =
    "[Blackwall][impact] summary unavailable: the counter's lock was held by the faulting "
    "thread\n";

}  // namespace

const char* ImpactKindLabel(ImpactKind kind) noexcept {
    switch (kind) {
        case ImpactKind::StubExport: return "stub";
        case ImpactKind::ComSlotNotImpl: return "com-slot-e_notimpl";
        case ImpactKind::ComSlotInvalidArg: return "com-slot-e_invalidarg";
    }
    return "unknown";
}

std::string ImpactCounter::IndexKey(ImpactKind kind, const std::string& name) {
    std::string key;
    key.reserve(name.size() + 2);
    key.push_back(static_cast<char>('0' + static_cast<int>(kind)));
    key.push_back('\x1f');
    key += name;
    return key;
}

void ImpactCounter::Record(ImpactKind kind, const std::string& name, uintptr_t caller_rva,
                           bool caller_in_guest, const uint64_t* args, size_t arg_count) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t sequence = next_sequence_++;
    ++total_calls_;

    Slot* slot = nullptr;
    const auto found = index_.find(IndexKey(kind, name));
    if (found != index_.end()) {
        slot = entries_[found->second].get();
    } else if (entries_.size() < kMaxEntries) {
        auto created = std::make_unique<Slot>();
        created->kind = kind;
        created->name = name;
        slot = created.get();
        index_.emplace(IndexKey(kind, name), entries_.size());
        entries_.push_back(std::move(created));
    } else {
        ++dropped_calls_;
    }

    if (slot) {
        slot->calls.fetch_add(1, std::memory_order_relaxed);
        if (slot->first_sequence.load(std::memory_order_relaxed) == 0) {
            slot->first_sequence.store(sequence, std::memory_order_relaxed);
        }
        slot->last_sequence.store(sequence, std::memory_order_relaxed);
        slot->last_caller_rva.store(static_cast<uint64_t>(caller_rva), std::memory_order_relaxed);
        slot->last_caller_in_guest.store(caller_in_guest ? 1u : 0u, std::memory_order_relaxed);
        for (size_t i = 0; i < 4; ++i) {
            const uint64_t value = (args && i < arg_count) ? args[i] : 0;
            slot->last_args[i].store(value, std::memory_order_relaxed);
        }
    }

    ImpactCallRecord record;
    record.sequence = sequence;
    record.kind = kind;
    record.name = name;
    record.caller_rva = static_cast<uint64_t>(caller_rva);
    record.caller_in_guest = caller_in_guest;
    for (size_t i = 0; i < 4; ++i) {
        record.args[i] = (args && i < arg_count) ? args[i] : 0;
    }
    if (recent_.size() < kRecentCapacity) {
        recent_.push_back(std::move(record));
        recent_head_ = recent_.size() % kRecentCapacity;
    } else {
        recent_[recent_head_] = std::move(record);
        recent_head_ = (recent_head_ + 1) % kRecentCapacity;
    }
}

std::vector<ImpactEntry> ImpactCounter::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return SnapshotLocked();
}

std::vector<ImpactEntry> ImpactCounter::SnapshotLocked() const {
    std::vector<ImpactEntry> out;
    out.reserve(entries_.size());
    for (const auto& slot : entries_) {
        ImpactEntry entry;
        entry.kind = slot->kind;
        entry.name = slot->name;
        entry.calls = slot->calls.load(std::memory_order_relaxed);
        entry.last_caller_rva = slot->last_caller_rva.load(std::memory_order_relaxed);
        entry.last_caller_in_guest = slot->last_caller_in_guest.load(std::memory_order_relaxed) != 0;
        for (size_t i = 0; i < 4; ++i) {
            entry.last_args[i] = slot->last_args[i].load(std::memory_order_relaxed);
        }
        entry.first_sequence = slot->first_sequence.load(std::memory_order_relaxed);
        entry.last_sequence = slot->last_sequence.load(std::memory_order_relaxed);
        out.push_back(std::move(entry));
    }
    return out;
}

std::vector<ImpactEntry> ImpactCounter::RankedByFrequency() const {
    std::vector<ImpactEntry> ranked = Snapshot();
    std::sort(ranked.begin(), ranked.end(), FrequencyBefore);
    return ranked;
}

std::vector<ImpactEntry> ImpactCounter::RankedByRecency() const {
    std::vector<ImpactEntry> ranked = Snapshot();
    std::sort(ranked.begin(), ranked.end(), RecencyBefore);
    return ranked;
}

std::vector<ImpactCallRecord> ImpactCounter::RecentCalls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t count = recent_.size();
    std::vector<ImpactCallRecord> out;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        size_t index = 0;
        if (count < kRecentCapacity) {
            index = count - 1 - i;
        } else {
            index = (recent_head_ + kRecentCapacity - 1 - i) % kRecentCapacity;
        }
        out.push_back(recent_[index]);
    }
    return out;
}

std::string ImpactCounter::FormatSummary(size_t max_rows) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return FormatSummaryLocked(max_rows);
}

std::string ImpactCounter::FormatSummaryNonBlocking(size_t max_rows) const {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        return std::string(kSummaryUnavailable);
    }
    return FormatSummaryLocked(max_rows);
}

// Issue #774: the fixed-buffer summary the crash report writes. The entries
// are copied into plain storage, ordered by index arrays and formatted with
// snprintf, so nothing on this path touches the heap.
struct FixedImpactEntry {
    ImpactKind kind;
    char name[96];
    uint64_t calls;
    uint64_t last_caller_rva;
    bool last_caller_in_guest;
    uint64_t last_args[4];
    uint64_t first_sequence;
    uint64_t last_sequence;
};

bool FixedFrequencyBefore(const FixedImpactEntry& a, const FixedImpactEntry& b) {
    if (a.calls != b.calls) return a.calls > b.calls;
    if (a.last_sequence != b.last_sequence) return a.last_sequence > b.last_sequence;
    const int by_name = std::strcmp(a.name, b.name);
    if (by_name != 0) return by_name < 0;
    return static_cast<int>(a.kind) < static_cast<int>(b.kind);
}

bool FixedRecencyBefore(const FixedImpactEntry& a, const FixedImpactEntry& b) {
    if (a.last_sequence != b.last_sequence) return a.last_sequence > b.last_sequence;
    if (a.calls != b.calls) return a.calls > b.calls;
    const int by_name = std::strcmp(a.name, b.name);
    if (by_name != 0) return by_name < 0;
    return static_cast<int>(a.kind) < static_cast<int>(b.kind);
}

struct FixedSummaryWriter {
    char* out;
    size_t capacity;
    size_t used = 0;

    void Format(const char* format, ...) {
        if (out == nullptr || used >= capacity) return;
        va_list args;
        va_start(args, format);
        const int written = std::vsnprintf(out + used, capacity - used, format, args);
        va_end(args);
        if (written < 0) return;
        const size_t count = static_cast<size_t>(written);
        used = used + count < capacity ? used + count : capacity - 1;
    }
};

size_t ImpactCounter::FormatSummaryNonBlockingFixed(size_t max_rows, char* out,
                                                   size_t capacity) const {
    if (out == nullptr || capacity == 0) return 0;
    out[0] = '\0';
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        const size_t length = sizeof(kSummaryUnavailable) - 1 < capacity - 1
                                  ? sizeof(kSummaryUnavailable) - 1
                                  : capacity - 1;
        std::memcpy(out, kSummaryUnavailable, length);
        out[length] = '\0';
        return length;
    }
    const size_t count = entries_.size();
    if (count == 0) return 0;
    static FixedImpactEntry entries[ImpactCounter::kMaxEntries];
    static size_t frequency_order[ImpactCounter::kMaxEntries];
    static size_t recency_order[ImpactCounter::kMaxEntries];
    uint64_t site_calls = 0;
    for (size_t i = 0; i < count; ++i) {
        const Slot& slot = *entries_[i];
        FixedImpactEntry& entry = entries[i];
        entry.kind = slot.kind;
        const size_t room = sizeof(entry.name) - 1;
        const size_t length = slot.name.size() < room ? slot.name.size() : room;
        std::memcpy(entry.name, slot.name.data(), length);
        entry.name[length] = '\0';
        entry.calls = slot.calls.load(std::memory_order_relaxed);
        entry.last_caller_rva = slot.last_caller_rva.load(std::memory_order_relaxed);
        entry.last_caller_in_guest =
            slot.last_caller_in_guest.load(std::memory_order_relaxed) != 0;
        for (size_t a = 0; a < 4; ++a) {
            entry.last_args[a] = slot.last_args[a].load(std::memory_order_relaxed);
        }
        entry.first_sequence = slot.first_sequence.load(std::memory_order_relaxed);
        entry.last_sequence = slot.last_sequence.load(std::memory_order_relaxed);
        site_calls += entry.calls;
        frequency_order[i] = i;
        recency_order[i] = i;
    }
    std::sort(frequency_order, frequency_order + count, [](size_t a, size_t b) {
        return FixedFrequencyBefore(entries[a], entries[b]);
    });
    std::sort(recency_order, recency_order + count, [](size_t a, size_t b) {
        return FixedRecencyBefore(entries[a], entries[b]);
    });
    FixedSummaryWriter writer{out, capacity};
    writer.Format(
        "[Blackwall][impact] %llu call(s) across %zu site(s), %llu dropped (total %llu)\n",
        static_cast<unsigned long long>(site_calls), count,
        static_cast<unsigned long long>(dropped_calls_),
        static_cast<unsigned long long>(total_calls_));
    writer.Format("[Blackwall][impact] ranked by frequency:\n");
    const size_t frequency_rows = max_rows < count ? max_rows : count;
    for (size_t i = 0; i < frequency_rows; ++i) {
        const FixedImpactEntry& entry = entries[frequency_order[i]];
        writer.Format(
            "[Blackwall][impact]   #%zu count=%llu kind=%s last_caller_rva=0x%llx %s "
            "last_args=0x%llx 0x%llx 0x%llx 0x%llx last_seq=%llu name=%s\n",
            i + 1, static_cast<unsigned long long>(entry.calls), ImpactKindLabel(entry.kind),
            static_cast<unsigned long long>(entry.last_caller_rva),
            entry.last_caller_in_guest ? "(guest)" : "(host)",
            static_cast<unsigned long long>(entry.last_args[0]),
            static_cast<unsigned long long>(entry.last_args[1]),
            static_cast<unsigned long long>(entry.last_args[2]),
            static_cast<unsigned long long>(entry.last_args[3]),
            static_cast<unsigned long long>(entry.last_sequence), entry.name);
    }
    writer.Format("[Blackwall][impact] ranked by recency:\n");
    const size_t recency_rows = max_rows < count ? max_rows : count;
    for (size_t i = 0; i < recency_rows; ++i) {
        const FixedImpactEntry& entry = entries[recency_order[i]];
        writer.Format(
            "[Blackwall][impact]   #%zu seq=%llu count=%llu kind=%s last_caller_rva=0x%llx %s "
            "last_args=0x%llx 0x%llx 0x%llx 0x%llx name=%s\n",
            i + 1, static_cast<unsigned long long>(entry.last_sequence),
            static_cast<unsigned long long>(entry.calls), ImpactKindLabel(entry.kind),
            static_cast<unsigned long long>(entry.last_caller_rva),
            entry.last_caller_in_guest ? "(guest)" : "(host)",
            static_cast<unsigned long long>(entry.last_args[0]),
            static_cast<unsigned long long>(entry.last_args[1]),
            static_cast<unsigned long long>(entry.last_args[2]),
            static_cast<unsigned long long>(entry.last_args[3]), entry.name);
    }
    return writer.used;
}

size_t FormatGlobalImpactSummaryNonBlockingFixed(char* out, size_t capacity, size_t max_rows) {
    return GlobalImpactCounter().FormatSummaryNonBlockingFixed(max_rows, out, capacity);
}

std::string ImpactCounter::FormatSummaryLocked(size_t max_rows) const {
    std::vector<ImpactEntry> by_frequency = SnapshotLocked();
    if (by_frequency.empty()) return std::string();
    std::vector<ImpactEntry> by_recency = by_frequency;
    std::sort(by_frequency.begin(), by_frequency.end(), FrequencyBefore);
    std::sort(by_recency.begin(), by_recency.end(), RecencyBefore);

    // The per-site counts exclude dropped calls; the parenthesized total is
    // every recorded call, dropped ones included.
    uint64_t site_calls = 0;
    for (const ImpactEntry& entry : by_frequency) site_calls += entry.calls;

    std::ostringstream out;
    out << "[Blackwall][impact] " << site_calls << " call(s) across " << by_frequency.size()
        << " site(s), " << dropped_calls_ << " dropped (total " << total_calls_ << ")\n";
    out << "[Blackwall][impact] ranked by frequency:\n";
    const size_t frequency_rows = std::min(max_rows, by_frequency.size());
    for (size_t i = 0; i < frequency_rows; ++i) {
        const ImpactEntry& entry = by_frequency[i];
        out << "[Blackwall][impact]   #" << (i + 1) << " count=" << entry.calls
            << " kind=" << ImpactKindLabel(entry.kind)
            << " last_caller_rva=" << HexValue(entry.last_caller_rva)
            << (entry.last_caller_in_guest ? " (guest)" : " (host)")
            << " last_args=" << HexValue(entry.last_args[0]) << ' ' << HexValue(entry.last_args[1])
            << ' ' << HexValue(entry.last_args[2]) << ' ' << HexValue(entry.last_args[3])
            << " last_seq=" << entry.last_sequence << " name=" << entry.name << "\n";
    }
    out << "[Blackwall][impact] ranked by recency:\n";
    const size_t recency_rows = std::min(max_rows, by_recency.size());
    for (size_t i = 0; i < recency_rows; ++i) {
        const ImpactEntry& entry = by_recency[i];
        out << "[Blackwall][impact]   #" << (i + 1) << " seq=" << entry.last_sequence
            << " count=" << entry.calls << " kind=" << ImpactKindLabel(entry.kind)
            << " last_caller_rva=" << HexValue(entry.last_caller_rva)
            << (entry.last_caller_in_guest ? " (guest)" : " (host)")
            << " last_args=" << HexValue(entry.last_args[0]) << ' ' << HexValue(entry.last_args[1])
            << ' ' << HexValue(entry.last_args[2]) << ' ' << HexValue(entry.last_args[3])
            << " name=" << entry.name << "\n";
    }
    return out.str();
}

void ImpactCounter::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    index_.clear();
    recent_.clear();
    recent_head_ = 0;
    next_sequence_ = 1;
    total_calls_ = 0;
    dropped_calls_ = 0;
}

uint64_t ImpactCounter::TotalCalls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_calls_;
}

size_t ImpactCounter::EntryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

uint64_t ImpactCounter::DroppedCalls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dropped_calls_;
}

bool ImpactStatsEnabled() {
    static const bool enabled = []() {
        const char* value = std::getenv("BLACKWALL_IMPACT_STATS");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

uintptr_t CallerRvaFromAddress(uintptr_t address, bool* out_in_guest) {
    if (out_in_guest) *out_in_guest = false;
    if (address == 0) return 0;
    if (address >= kGuestBase && address < kGuestLimit) {
        if (out_in_guest) *out_in_guest = true;
        return address - kGuestBase;
    }
#if defined(_WIN32)
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (base != 0 && address >= base && address < base + kMainModuleSpan) {
        return address - base;
    }
#endif
    return address;
}

ImpactCounter& GlobalImpactCounter() {
    static ImpactCounter counter;
    return counter;
}

namespace {

void ImpactExitHook() {
    EmitGlobalImpactSummary();
}

}  // namespace

void RecordImpact(ImpactKind kind, const std::string& name, uintptr_t caller_address,
                  const uint64_t* args, size_t arg_count) {
    if (!ImpactStatsEnabled()) return;
    // Touch the singleton before registering the exit hook: the hook must run
    // before the counter's own destructor, and atexit is last-in-first-out.
    ImpactCounter& counter = GlobalImpactCounter();
    static const bool exit_hook_registered = []() {
        std::atexit(&ImpactExitHook);
        return true;
    }();
    (void)exit_hook_registered;
    bool in_guest = false;
    const uintptr_t caller_rva = CallerRvaFromAddress(caller_address, &in_guest);
    counter.Record(kind, name, caller_rva, in_guest, args, arg_count);
}

std::string FormatGlobalImpactSummary(size_t max_rows) {
    return GlobalImpactCounter().FormatSummary(max_rows);
}

std::string FormatGlobalImpactSummaryNonBlocking(size_t max_rows) {
    return GlobalImpactCounter().FormatSummaryNonBlocking(max_rows);
}

void EmitGlobalImpactSummary() {
    const std::string summary = FormatGlobalImpactSummary();
    if (summary.empty()) return;
    std::fwrite(summary.data(), 1, summary.size(), stderr);
    std::fflush(stderr);
}

}  // namespace blackwall
