// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F57 (issue #204) - the hot drawn-PSO record and the set it flushes into.
//
// A title that streams builds tens of thousands of pipeline states and draws
// with a few hundred of them. Which states a run actually draws with is a fact
// the draw path produces for free, on the hottest path there is, so recording
// it may not cost the path a lock: the record here is a ring of atomic slots,
// one fetch_add and one store per draw, no mutex, no allocation.
//
// A flusher drains the ring - every so many frames, and once more when the run
// leaves - into the hot set, the set of pipeline states the run drew or
// dispatched with: the graphics states a frame draws with and, since issue
// #746, the compute states a dispatch binds. The hot set is written to
// `drawn-pipelines.txt` in the directory the run names, and a later run reads
// it back, so the states a title used last time are known before this one has
// done anything: a warm-up can keep them resident and a caller can spare them
// from a release.
//
// The release half lives with the residency tracker: after a flush, a graphics
// state the hot set does not name is released as soon as its per-PSO driver
// blob has been written to disk, not after several cold sweeps. A state that
// was released and drawn again is marked `dropped_once`, in memory and in the
// file, so a one-shot draw that repeats is never dropped again by the routine
// release - only the commit-headroom guard may take it, and only after the
// states that never drew.

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace blackwall::gpu {

// The directory switch, in the spelling the book and the blob cache use: the
// value is the directory itself, not a flag. A run that names no directory
// records nothing and writes no file.
inline constexpr std::string_view kDrawnHotsetDirEnvVar = "BLACKWALL_PSO_HOTSET_DIR";

// The file the hot set is kept in, inside the directory the run named.
inline constexpr std::string_view kDrawnPipelinesFileName = "drawn-pipelines.txt";

// The ring's slots when a run does not say. Large enough that a flusher that
// reads once a frame never loses a draw at any sane draw rate, small enough
// that the record stays in cache.
inline constexpr size_t kDefaultDrawnHotsetRingSlots = 4096;

// The directory a published switch names, or an empty string.
std::string DrawnHotsetDirFromValue(const char* value);

// One line of the file: a hash, whether the state behind it was released
// after its blob was written, and the manifest pipeline key when the line
// carries one (issue #852).
//
// The file format is `<16 hex hash>[ dropped][ manifest <16 hex>]`: the hash is
// the draw-time state digest, the `dropped` mark is the one F57 always wrote,
// and the `manifest` column is the pipeline key the warm manifest lists the
// same state under. The column is additive: a single-hash line written before
// it parses unchanged and answers with `manifest_key == 0`, and a zero key is
// not a state and is refused like a zero hash.
struct HotsetEntry {
    std::uint64_t hash = 0;
    bool dropped_once = false;
    std::uint64_t manifest_key = 0;
};

// The record and the set behind it.
//
// `RecordDrawn` is the hot path and is safe from any number of threads at
// once. Everything else is the flusher's side: one drain at a time, and the
// set under its own lock, which only the flusher takes.
class DrawnPsoHotset {
public:
    explicit DrawnPsoHotset(size_t ring_slots = kDefaultDrawnHotsetRingSlots);

    // The hot path. Records one drawn graphics state. A hash of zero is not a
    // state and is ignored, because zero is what an empty slot reads and a
    // flusher must not mistake it for a draw.
    void RecordDrawn(std::uint64_t hash);

    // The hot path with the manifest pipeline key beside the draw-time digest
    // (issue #852). Both are stored in the ring's own slot pair, still one
    // fetch_add and two stores, no lock and no allocation. A zero manifest key
    // is the same as recording the hash alone. The first non-zero manifest key
    // recorded for a hash is the one the set keeps.
    void RecordDrawn(std::uint64_t hash, std::uint64_t manifest_key);

    // Issue #746: records one compute state a dispatch bound, with the
    // manifest pipeline key beside its digest (issue #852). It shares the same
    // ring and hot set the draws use, so warm-cache and hot-set coverage count
    // the compute states a run really dispatched with as well.
    void RecordComputeDispatch(std::uint64_t hash, std::uint64_t manifest_key);
    // Drains the ring into the hot set and answers the hashes that joined it
    // in this drain, oldest first, duplicates collapsed. One flusher at a
    // time. A ring the flusher did not reach for a whole lap keeps its newest
    // slots and loses the oldest, which is what a flusher that cannot keep up
    // asks for: the hot set is the states that draw, and a state that drew
    // many times since is in the newest slots anyway.
    std::vector<std::uint64_t> DrainIntoHotset();

    // The hot set. `hot_count` counts its hashes; `IsHot` answers whether a
    // hash drew with this run or was read back from the file; `WasDroppedOnce`
    // answers whether the state behind the hash was released after its blob
    // was written.
    size_t hot_count() const;
    bool IsHot(std::uint64_t hash) const;
    bool WasDroppedOnce(std::uint64_t hash) const;
    // The manifest pipeline key recorded for a drawn hash, or zero when the
    // state was recorded without one or is not in the set.
    std::uint64_t ManifestKey(std::uint64_t hash) const;
    // Marks a released state in the hot set, so the file and the next run see
    // it. A hash that never drew is not marked: only a drawn state can be
    // dropped once.
    void MarkDropped(std::uint64_t hash);

    // Writes the hot set to `path` as `drawn-pipelines.txt`'s format: one hash
    // per line, sixteen hex digits, an optional `dropped` mark and an optional
    // `manifest <16 hex>` column behind it. False when nothing could be
    // written; a run with no directory is not an error and writes nothing.
    bool Save(const std::string& path) const;

    // Replaces the hot set with what `path` holds. A line that does not parse
    // is skipped and counted, not believed: the file is a record, not a
    // contract. False when the file could not be opened; an absent file is not
    // an error and leaves the set alone, which is what a first run reads.
    bool Load(const std::string& path);

    // Lines skipped by the last `Load`, so a run can say what it refused.
    std::uint64_t unparsed_lines() const;

private:
    // One state of the hot set: the F57 dropped mark and the manifest pipeline
    // key recorded beside the draw-time digest.
    struct HotState {
        bool dropped_once = false;
        std::uint64_t manifest_key = 0;
    };

    // The hot path's ring. Slot zero is the empty mark, so a slot the writer
    // has not reached yet is never read as a draw. The manifest key sits in a
    // parallel ring and is stored before the hash, so a reader that sees the
    // hash also sees its key.
    std::atomic<std::uint64_t> write_cursor_{0};
    std::vector<std::atomic<std::uint64_t>> ring_;
    std::vector<std::atomic<std::uint64_t>> ring_manifest_;

    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, HotState> hot_;  // hash -> state
    std::uint64_t unparsed_lines_ = 0;
};

// The file's line for one entry, with the mark when it carries one and the
// manifest column when the entry names a manifest pipeline key.
std::string HotsetLine(const HotsetEntry& entry);

// One line of the file parsed back. False for a line that is not a hash, with
// or without the mark or the manifest column; a comment or a blank line is
// simply not a line.
bool HotsetLineFromText(const std::string& line, HotsetEntry& out);

// Issue #654: reads a `drawn-pipelines.txt` file into its entries, one per
// unique hash, in file order. Comments and blank lines are skipped; a line
// that does not parse is skipped and counted in `*unparsed_lines` when
// non-null, never believed. False when the file could not be opened.
bool LoadDrawnHotsetFile(const std::string& path, std::vector<HotsetEntry>* entries,
                         std::uint64_t* unparsed_lines = nullptr);

}  // namespace blackwall::gpu
