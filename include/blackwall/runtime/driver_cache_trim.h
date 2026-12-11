// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// F81: idle driver-cache working-set trimmer.
//
// A GPU vendor driver keeps its compiled-shader cache in files it maps into
// the process, and the pages of those mappings sit in the working set for as
// long as the mapping does - hundreds of megabytes to multiple gigabytes on
// a host that has run a few titles. The cache is cold most of the time: a
// shader compiled once is read again only when the title rebuilds its
// pipeline state. This stage adds an opt-in background worker
// (`BLACKWALL_TRIM_DRIVER_CACHE=1`) that periodically evicts those cold
// pages from the working set, so the memory returns to the operating system
// and comes back by soft fault the next time the driver touches it.
//
// The eviction mechanism is `VirtualAlloc(MEM_RESET)` on the mapped range:
// the documented call that marks pages of this process's address space as no
// longer important, which removes them from the working set without freeing
// or zeroing them. File-backed pages go to the standby list and fault back
// in from their file if the driver asks for them again. `MEM_RESET_UNDO` is
// deliberately not used: restoring pages eagerly would give the memory back
// and then take it again.
//
// The planning is pure and device-free: a view table in, a plan of byte
// ranges out, and every guardrail the worker enforces is checked in the
// plan. The worker itself runs at `THREAD_PRIORITY_IDLE`, so a trim pass
// yields every slice of CPU to the title and never costs a frame.

namespace blackwall::runtime {

/// How often the worker runs a pass.
constexpr uint32_t kDriverCacheTrimPeriodMs = 60000;

/// The smallest mapped view a pass will plan: below this the mapping is
/// small enough that trimming it is not worth the enumeration.
constexpr size_t kMinTrimViewBytes = 4u * 1024u * 1024u;

/// The smallest run of cold pages a pass will plan: a scattered single-page
/// eviction is a page fault the driver pays for nothing.
constexpr size_t kMinTrimRunBytes = 1024u * 1024u;

/// The pages at the start of a view a pass never plans: a driver keeps its
/// cache header and index there, and a re-read of those is the most likely
/// fault back.
constexpr size_t kTrimGuardPageCount = 16;

/// The default ceiling one pass may evict, so a pathological mapping table
/// cannot trim the whole working set in one go.
constexpr size_t kDefaultTrimPassBudgetBytes = 256u * 1024u * 1024u;

/// The environment switch: "1" turns the worker on, everything else
/// (including leaving the variable unset) leaves it off.
bool DriverCacheTrimSwitchIsOn(const char* value);

/// The switch as the process environment holds it, read once per process.
bool DriverCacheTrimEnabled();

/// True when the mapped file a view is backed by names a GPU driver's
/// shader cache. The match is on the lowercase path text: the cache file
/// names the AMD, NVIDIA and Intel drivers and Direct3D itself use are
/// matched by their own directory and file names, and nothing outside that
/// set is planned, so an unknown driver's cache is left alone rather than
/// guessed at.
bool IsDriverShaderCachePath(const std::string& lowercase_path);

/// One file-mapped region of this process's address space the collector
/// found. `page_locked` carries one byte per 4 KiB page of the region, 1
/// when `QueryWorkingSetEx` reports the page locked (a page the worker must
/// never evict), 0 otherwise.
struct TrimViewInfo {
    uint64_t base_address = 0;
    size_t region_bytes = 0;
    /// The backing file's path, lowercased, as the collector narrowed it.
    std::string mapped_path;
    std::vector<uint8_t> page_locked;
};

/// The byte ranges of one view a pass will evict, and what it refused.
struct TrimPlan {
    struct Range {
        uint64_t offset = 0;
        size_t bytes = 0;
    };

    std::vector<Range> ranges;
    /// The bytes the plan evicts.
    size_t planned_bytes = 0;
    /// The bytes the planner declined: the locked pages one by one, and
    /// the cold runs it refused whole for being too short or past the
    /// budget. The guard pages sit before the scan starts, so they are
    /// neither planned nor refused work.
    size_t refused_bytes = 0;
};

/// Plans the eviction of one view's cold pages.
///
/// The rules, in the order they apply: a view smaller than
/// `kMinTrimViewBytes` is never planned; the first `kTrimGuardPageCount`
/// pages are never planned; a locked page is never planned and splits the
/// run it sits in; a cold run shorter than `kMinTrimRunBytes` is refused
/// whole; and the runs are taken in address order until the budget is
/// spent. The plan never runs past the end of the region, and a partial
/// trailing page is planned only in whole pages.
TrimPlan PlanDriverCacheTrim(const TrimViewInfo& view, size_t budget_bytes);

/// What one pass did.
struct DriverCacheTrimStats {
    uint32_t views_considered = 0;
    uint32_t views_trimmed = 0;
    /// Views whose plan the host refused to apply, and applies that failed.
    uint32_t trim_failures = 0;
    size_t bytes_trimmed = 0;
};

/// Runs one pass over a view table. The `apply` call performs the eviction
/// of one planned view (the worker's `VirtualAlloc(MEM_RESET)` walk, the
/// test's own recording) and returns false when the host refused it; a
/// failed view counts the whole plan as refused work, and the pass goes on
/// to the next view.
DriverCacheTrimStats RunDriverCacheTrimPass(
    const std::vector<TrimViewInfo>& views,
    const std::function<bool(const TrimViewInfo&, const TrimPlan&)>& apply);

/// Starts the background worker when the environment asks for it. Returns
/// true when the worker thread is running afterwards. Calling it again
/// while it runs returns true without starting a second thread.
bool StartDriverCacheTrimmer();

/// Stops the background worker and joins its thread. Safe to call when it
/// never started.
void StopDriverCacheTrimmer();

/// True between a successful StartDriverCacheTrimmer and
/// StopDriverCacheTrimmer.
bool DriverCacheTrimmerRunning();

}  // namespace blackwall::runtime
