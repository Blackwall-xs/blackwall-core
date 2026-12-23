// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #425: a bounded memory and coherence hotspot profiler.
//
// Bring-up runs lose time in three places the existing counters do not rank:
// a region that keeps faulting dirty pages, the bytes copied through the
// shadow buffers every frame, and the lock and syscall waits the memory and
// coherence paths pay. This module is the one place those numbers meet.
//
// It is generic by construction: it carries opaque region tokens and
// durations, never a title, a package or a guest offset. Every table is fixed
// size, so memory is bounded, and every record is one short lock plus a linear
// walk of that table, so CPU is bounded per call whatever the run does.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace blackwall {

// The number of dirty-page regions the profiler keeps, highest first.
inline constexpr uint32_t kMaxDirtyRegions = 16;

enum class MemoryStallKind : uint32_t {
    LockWait = 0,     // a mutex acquisition in xmem or coherence
    VirtualQuery = 1, // a VirtualQuery permission-region probe
    Map = 2,          // a mapping syscall (MapViewOfFile3, MapViewOfFile, VirtualAlloc)
    Protect = 3,      // a VirtualProtect re-arm in the dirty-page watch
    WriteWatch = 4,   // a GetWriteWatch read of a watched region
    Count = 5,
};

const char* MemoryStallKindName(MemoryStallKind kind) noexcept;

// A monotonic nanosecond timestamp, the clock every stall sample uses.
uint64_t MemoryHotspotNowNs() noexcept;

struct MemoryStallSample {
    uint64_t count = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;

    uint64_t AverageNs() const noexcept { return count == 0 ? 0 : total_ns / count; }
};

// One dirty-page region in the bounded table.
struct DirtyRegionHotspot {
    // Opaque region token: a physical region id, a watch token or a shadow's
    // base address. The profiler never interprets it.
    uint64_t region = 0;
    uint64_t dirty_pages = 0;
    uint64_t dirty_bytes = 0;
    uint64_t takes = 0;
    // Dirty pages per second since the profiler was reset.
    double pages_per_second = 0.0;
};

// The bytes copied through the shadow buffers, total and per frame.
struct MemoryCopyVolume {
    uint64_t upload_bytes_total = 0;
    uint64_t readback_bytes_total = 0;
    // Recorded since the last RollFrame.
    uint64_t upload_bytes_frame = 0;
    uint64_t readback_bytes_frame = 0;
    // The last closed frame, and the highest one ever closed.
    uint64_t upload_bytes_last_frame = 0;
    uint64_t readback_bytes_last_frame = 0;
    uint64_t upload_bytes_peak_frame = 0;
    uint64_t readback_bytes_peak_frame = 0;
    // Frames closed and the total divided by them.
    uint64_t frames = 0;
    uint64_t upload_bytes_per_frame = 0;
    uint64_t readback_bytes_per_frame = 0;
};

struct MemoryHotspotSnapshot {
    uint64_t elapsed_ms = 0;
    uint64_t dirty_pages_total = 0;
    uint64_t dirty_takes_total = 0;
    uint64_t dirty_regions_tracked = 0;
    // Region records the bounded table could not hold or replaced.
    uint64_t dirty_regions_dropped = 0;
    DirtyRegionHotspot top_dirty[kMaxDirtyRegions]{};
    uint32_t top_dirty_count = 0;
    MemoryCopyVolume copy{};
    MemoryStallSample stalls[static_cast<size_t>(MemoryStallKind::Count)]{};
};

// The process's profiler. Issue #1065: blackwall_core is linked into several
// modules of one process, so the profiler is bridged through a PID-scoped
// named mapping that holds a pointer to the one process-wide instance.
class MemoryHotspotProfiler {
public:
    MemoryHotspotProfiler();

    static MemoryHotspotProfiler& Instance();

    // Clears every counter and stamps the clock at `now_ns` (0 reads the
    // steady clock). A test passes a fixed clock so a rate is deterministic.
    void Reset(uint64_t now_ns = 0);

    // Adds one take of `pages` dirty pages of `region`. When the table is full
    // a new region replaces the weakest entry only if it is larger on its own,
    // so a heavy region is not displaced by a flood of small ones.
    void RecordDirtyPages(uint64_t region, uint64_t pages, uint64_t bytes = 0);

    // ShadowBuffers copy volume: dirty bytes handed out for upload, and bytes
    // read back into the CPU's copy.
    void RecordUploadBytes(uint64_t bytes);
    void RecordReadbackBytes(uint64_t bytes);

    // One stall sample of `elapsed_ns` for `kind`.
    void RecordStall(MemoryStallKind kind, uint64_t elapsed_ns);

    // Closes the current frame: its copy volume becomes the last frame's, the
    // peak updates, the current frame counters reset and the frame count grows.
    void RollFrame();

    // `now_ns` of 0 reads the steady clock.
    MemoryHotspotSnapshot Snapshot(uint64_t now_ns = 0) const;
    // The slots currently occupied, never more than kMaxDirtyRegions.
    size_t TrackedRegionCount() const;

private:
    mutable std::mutex mutex_;
    uint64_t start_ns_ = 0;
    DirtyRegionHotspot regions_[kMaxDirtyRegions]{};
    uint32_t region_count_ = 0;
    uint64_t dirty_pages_total_ = 0;
    uint64_t dirty_takes_total_ = 0;
    uint64_t dirty_regions_dropped_ = 0;
    MemoryCopyVolume copy_{};
    MemoryStallSample stalls_[static_cast<size_t>(MemoryStallKind::Count)]{};
};

inline MemoryHotspotProfiler& MemoryHotspots() {
    return MemoryHotspotProfiler::Instance();
}

// Records the time between construction and destruction as one stall sample of
// `kind` in the process's profiler.
class MemoryStallTimer {
public:
    explicit MemoryStallTimer(MemoryStallKind kind) noexcept
        : kind_(kind), start_ns_(MemoryHotspotNowNs()) {}
    ~MemoryStallTimer() noexcept {
        MemoryHotspotProfiler::Instance().RecordStall(kind_, MemoryHotspotNowNs() - start_ns_);
    }
    MemoryStallTimer(const MemoryStallTimer&) = delete;
    MemoryStallTimer& operator=(const MemoryStallTimer&) = delete;

private:
    MemoryStallKind kind_;
    uint64_t start_ns_;
};

// A mutex acquisition that records the wait before the lock was granted as one
// LockWait sample. The hold time is not recorded: the question a hotspot
// summary answers is which lock the caller waited on, not how long it kept it.
class TimedMutexLock {
public:
    TimedMutexLock(std::mutex& mutex, MemoryStallKind kind) : mutex_(mutex) {
        const uint64_t start_ns = MemoryHotspotNowNs();
        mutex_.lock();
        MemoryHotspotProfiler::Instance().RecordStall(kind, MemoryHotspotNowNs() - start_ns);
    }
    ~TimedMutexLock() { mutex_.unlock(); }
    TimedMutexLock(const TimedMutexLock&) = delete;
    TimedMutexLock& operator=(const TimedMutexLock&) = delete;

private:
    std::mutex& mutex_;
};

// The summary as one line for the `--stats` output (no trailing newline).
std::string FormatMemoryHotspotsSummary(const MemoryHotspotSnapshot& snapshot);

// The summary as one JSON document (no trailing newline), the shape the
// `--diag-mcp` memory_hotspots tool answers.
std::string MemoryHotspotsJson(const MemoryHotspotSnapshot& snapshot);

// Issue #1065: the process-scoped shared profiler pointer as a fresh
// attachment to the PID mapping reads it. Test seam only.
const MemoryHotspotProfiler* ReadMemoryHotspotProfilerSharedPointerForTest();

}  // namespace blackwall
