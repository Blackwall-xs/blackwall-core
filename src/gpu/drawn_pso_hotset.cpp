// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/drawn_pso_hotset.h"

#include "blackwall/core/atomic_write.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>
#include <utility>

namespace blackwall::gpu {

std::string DrawnHotsetDirFromValue(const char* value) {
    if (value == nullptr) return std::string();
    return std::string(value);
}

DrawnPsoHotset::DrawnPsoHotset(size_t ring_slots)
    : ring_(ring_slots == 0 ? 1 : ring_slots), ring_manifest_(ring_slots == 0 ? 1 : ring_slots) {
    for (std::atomic<std::uint64_t>& slot : ring_) {
        slot.store(0, std::memory_order_relaxed);
    }
    for (std::atomic<std::uint64_t>& slot : ring_manifest_) {
        slot.store(0, std::memory_order_relaxed);
    }
}

void DrawnPsoHotset::RecordDrawn(std::uint64_t hash) {
    RecordDrawn(hash, 0);
}

void DrawnPsoHotset::RecordDrawn(std::uint64_t hash, std::uint64_t manifest_key) {
    if (hash == 0) return;
    // One fetch_add and two stores: no lock, no allocation, no second atomic
    // the draw path has to order against. The slot index is taken before the
    // stores, so two writers never share a slot, and a reader that catches up
    // later sees the pair because the index it read bounds what it reads after
    // the re-read below. The manifest key lands before the hash, so the
    // release store of the hash publishes both.
    const std::uint64_t index = write_cursor_.fetch_add(1, std::memory_order_relaxed);
    const std::size_t slot = static_cast<std::size_t>(index % ring_.size());
    ring_manifest_[slot].store(manifest_key, std::memory_order_relaxed);
    ring_[slot].store(hash, std::memory_order_release);
}

void DrawnPsoHotset::RecordComputeDispatch(std::uint64_t hash, std::uint64_t manifest_key) {
    // Issue #746: a compute state has no draw; the dispatch that binds it is
    // the use that puts its digest in the same hot set the draws record into,
    // with the manifest pipeline key beside it (issue #852).
    RecordDrawn(hash, manifest_key);
}

std::vector<std::uint64_t> DrawnPsoHotset::DrainIntoHotset() {
    // One flusher at a time is the caller's rule; the set is under the mutex
    // so the file writer and the readers are safe against it.
    std::vector<std::uint64_t> drained;
    std::uint64_t end = write_cursor_.load(std::memory_order_acquire);
    // A writer may store its slot after bumping the cursor, so the range is
    // drained twice when the cursor moved in between: the second pass catches
    // what the first missed, and a ring this size makes the second pass the
    // last one in practice. A slot still unset reads as zero and is skipped,
    // which is why zero is not a hash.
    for (int pass = 0; pass < 2; ++pass) {
        const std::uint64_t start = end > ring_.size() ? end - ring_.size() : 0;
        for (std::uint64_t index = start; index < end; ++index) {
            const std::size_t slot = static_cast<std::size_t>(index % ring_.size());
            const std::uint64_t hash = ring_[slot].load(std::memory_order_acquire);
            if (hash == 0) continue;
            // The hash was stored with release after the manifest key, so an
            // acquire read of a non-zero hash also sees that slot's key.
            const std::uint64_t manifest_key =
                ring_manifest_[slot].load(std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = hot_.find(hash);
            if (it == hot_.end()) {
                hot_.emplace(hash, HotState{false, manifest_key});
                drained.push_back(hash);
            } else if (it->second.manifest_key == 0 && manifest_key != 0) {
                it->second.manifest_key = manifest_key;
            }
        }
        const std::uint64_t latest = write_cursor_.load(std::memory_order_acquire);
        if (latest == end) break;
        end = latest;
    }
    return drained;
}

size_t DrawnPsoHotset::hot_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hot_.size();
}

bool DrawnPsoHotset::IsHot(std::uint64_t hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hot_.find(hash) != hot_.end();
}

bool DrawnPsoHotset::WasDroppedOnce(std::uint64_t hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = hot_.find(hash);
    return it != hot_.end() && it->second.dropped_once;
}

std::uint64_t DrawnPsoHotset::ManifestKey(std::uint64_t hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = hot_.find(hash);
    return it == hot_.end() ? 0 : it->second.manifest_key;
}

void DrawnPsoHotset::MarkDropped(std::uint64_t hash) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = hot_.find(hash);
    if (it == hot_.end()) return;
    it->second.dropped_once = true;
}

namespace {

bool ParseHex16Digits(std::string_view text, std::uint64_t* out) {
    if (text.size() != 16) return false;
    std::uint64_t value = 0;
    for (size_t i = 0; i < 16; ++i) {
        const char c = text[i];
        int digit;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return false;
        }
        value = value * 16 + static_cast<std::uint64_t>(digit);
    }
    if (out != nullptr) *out = value;
    return true;
}

std::string Hex16(std::uint64_t value) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return std::string(text);
}

}  // namespace

std::string HotsetLine(const HotsetEntry& entry) {
    std::string line = Hex16(entry.hash);
    if (entry.dropped_once) line += " dropped";
    if (entry.manifest_key != 0) {
        line += " manifest ";
        line += Hex16(entry.manifest_key);
    }
    return line;
}

bool HotsetLineFromText(const std::string& line, HotsetEntry& out) {
    out = HotsetEntry{};
    // Fields are single-space separated: the 16-hex hash, then an optional
    // `dropped` and an optional `manifest <16 hex>` in either order.
    size_t pos = 0;
    const auto next_field = [&line, &pos](std::string_view* field) {
        if (pos > line.size()) return false;
        const size_t space = line.find(' ', pos);
        if (space == std::string::npos) {
            *field = std::string_view(line).substr(pos);
            pos = line.size() + 1;
        } else {
            *field = std::string_view(line).substr(pos, space - pos);
            pos = space + 1;
        }
        return !field->empty();
    };
    std::string_view field;
    if (!next_field(&field)) return false;
    if (!ParseHex16Digits(field, &out.hash)) return false;
    // A hash of zero is not a state; the record refuses to store one and the
    // file is not allowed to carry one either.
    if (out.hash == 0) return false;
    bool have_dropped = false;
    bool have_manifest = false;
    while (pos <= line.size()) {
        if (!next_field(&field)) return false;
        if (field == "dropped") {
            if (have_dropped) return false;
            have_dropped = true;
            out.dropped_once = true;
        } else if (field == "manifest") {
            if (have_manifest || !next_field(&field)) return false;
            if (!ParseHex16Digits(field, &out.manifest_key) || out.manifest_key == 0) {
                return false;
            }
            have_manifest = true;
        } else {
            return false;
        }
    }
    return true;
}

bool DrawnPsoHotset::Save(const std::string& path) const {
    if (path.empty()) return false;
    std::unordered_map<std::uint64_t, HotState> hot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hot = hot_;
    }
    std::string text =
        "# drawn-pipelines.txt - the pipeline states a run drew or dispatched with"
        " (F57, issue #204; compute states since issue #746).\n"
        "# One hash per line, sixteen hex digits; a state the run released"
        " after writing its driver blob to disk carries the 'dropped' mark.\n"
        "# A state whose warm-manifest pipeline key is known carries"
        " 'manifest <16 hex digits>' behind it (issue #852).\n";
    // Sorted, so the file a run writes is the file the same set writes again:
    // a diff of two runs' files is a diff of sets, not of hash maps.
    std::vector<std::uint64_t> hashes;
    hashes.reserve(hot.size());
    for (const auto& kv : hot) hashes.push_back(kv.first);
    std::sort(hashes.begin(), hashes.end());
    for (std::uint64_t hash : hashes) {
        HotsetEntry entry;
        entry.hash = hash;
        entry.dropped_once = hot[hash].dropped_once;
        entry.manifest_key = hot[hash].manifest_key;
        text += HotsetLine(entry);
        text += "\n";
    }
    return blackwall::WriteFileAtomicWithRetry(path, text.data(), text.size()).ok;
}

bool LoadDrawnHotsetFile(const std::string& path, std::vector<HotsetEntry>* entries,
                         std::uint64_t* unparsed_lines) {
    std::vector<HotsetEntry> loaded;
    std::unordered_map<std::uint64_t, bool> seen;
    std::uint64_t unparsed = 0;
    if (path.empty()) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        HotsetEntry entry;
        if (!HotsetLineFromText(line, entry)) {
            ++unparsed;
            continue;
        }
        // One line per unique hash: the first line for a hash is kept, as
        // before, and carries its manifest key when the line has one.
        if (seen.emplace(entry.hash, true).second) {
            loaded.push_back(entry);
        }
    }
    if (entries != nullptr) *entries = std::move(loaded);
    if (unparsed_lines != nullptr) *unparsed_lines = unparsed;
    return true;
}

bool DrawnPsoHotset::Load(const std::string& path) {
    std::vector<HotsetEntry> loaded;
    std::uint64_t unparsed = 0;
    if (!LoadDrawnHotsetFile(path, &loaded, &unparsed)) return false;
    std::unordered_map<std::uint64_t, HotState> hot;
    for (const HotsetEntry& entry : loaded) {
        hot.emplace(entry.hash, HotState{entry.dropped_once, entry.manifest_key});
    }
    std::lock_guard<std::mutex> lock(mutex_);
    hot_ = std::move(hot);
    unparsed_lines_ = unparsed;
    return true;
}

std::uint64_t DrawnPsoHotset::unparsed_lines() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return unparsed_lines_;
}

}  // namespace blackwall::gpu
