// F81 - idle driver-cache working-set trimmer. Device-free: the path
// classifier, the trim plan and the pass runner are driven with synthetic
// view tables, so every guardrail is checked without a mapping to evict.
#include "sx_check.h"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/runtime/driver_cache_trim.h"

using blackwall::runtime::DriverCacheTrimStats;
using blackwall::runtime::DriverCacheTrimSwitchIsOn;
using blackwall::runtime::IsDriverShaderCachePath;
using blackwall::runtime::kDefaultTrimPassBudgetBytes;
using blackwall::runtime::kMinTrimRunBytes;
using blackwall::runtime::kMinTrimViewBytes;
using blackwall::runtime::kTrimGuardPageCount;
using blackwall::runtime::PlanDriverCacheTrim;
using blackwall::runtime::RunDriverCacheTrimPass;
using blackwall::runtime::TrimPlan;
using blackwall::runtime::TrimViewInfo;

namespace {

constexpr size_t kPageSize = 4096;

TrimViewInfo MappedView(const std::string& path, size_t bytes) {
    TrimViewInfo view;
    view.base_address = 0x1000;
    view.region_bytes = bytes;
    view.mapped_path = path;
    view.page_locked.assign(bytes / kPageSize, 0);
    return view;
}

}  // namespace

int main() {
    // The switch: "1" arms it, everything else leaves it off.
    SX_REQUIRE(DriverCacheTrimSwitchIsOn("1"));
    SX_REQUIRE(!DriverCacheTrimSwitchIsOn(nullptr));
    SX_REQUIRE(!DriverCacheTrimSwitchIsOn(""));
    SX_REQUIRE(!DriverCacheTrimSwitchIsOn("0"));
    SX_REQUIRE(!DriverCacheTrimSwitchIsOn("on"));
    SX_REQUIRE(!DriverCacheTrimSwitchIsOn("1 "));

    // The paths the known driver shader caches answer under, and the paths
    // the classifier must leave alone. The user-profile prefix a real cache
    // sits under is left off: a tracked file carries no personal-path shape
    // (gate G1), and the classifier matches the cache names, not the
    // prefix.
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/amd/dxccache/8192-amdxc64.bin"));
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/amd/dx9cache/shader.bin"));
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/amd/glcache/vertexcache.bin"));
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/nvidia corporation/nv_cache/1234567.dxc"));
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/nvidia/glcache/nvidiaglcache.bin"));
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/d3dscache/abc123/index.bin"));
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/intel/shadercache/igdsc.bin"));
    SX_REQUIRE(IsDriverShaderCachePath(
        "c:/programdata/intel/microcodecache/cache.bin"));
    SX_REQUIRE(!IsDriverShaderCachePath(""));
    SX_REQUIRE(!IsDriverShaderCachePath(
        "e:/games/some title/data/textures.pak"));
    SX_REQUIRE(!IsDriverShaderCachePath(
        "c:/windows/system32/amdxx64.dll"));
    SX_REQUIRE(!IsDriverShaderCachePath(
        "c:/program files/some game/shaders/game.bin"));

    // A view smaller than the floor is never planned.
    {
        const TrimViewInfo view = MappedView("c:/x/dxcache/cache.bin", kMinTrimViewBytes - kPageSize);
        const TrimPlan plan = PlanDriverCacheTrim(view, kDefaultTrimPassBudgetBytes);
        SX_REQUIRE(plan.ranges.empty());
        SX_REQUIRE(plan.planned_bytes == 0);
    }

    // The guard pages at the start of a view are never planned, and the rest
    // of a clean view is one cold run.
    {
        const size_t bytes = 8 * 1024 * 1024;
        const TrimViewInfo view = MappedView("c:/x/dxcache/cache.bin", bytes);
        const TrimPlan plan = PlanDriverCacheTrim(view, kDefaultTrimPassBudgetBytes);
        SX_REQUIRE(plan.ranges.size() == 1);
        SX_REQUIRE(plan.ranges[0].offset == kTrimGuardPageCount * kPageSize);
        SX_REQUIRE(plan.ranges[0].bytes ==
                   bytes - kTrimGuardPageCount * kPageSize);
        SX_REQUIRE(plan.planned_bytes == plan.ranges[0].bytes);
        SX_REQUIRE(plan.refused_bytes == 0);
    }

    // A locked page is never planned and splits the run it sits in.
    {
        const size_t bytes = 8 * 1024 * 1024;
        TrimViewInfo view = MappedView("c:/x/nv_cache/cache.bin", bytes);
        const size_t middle = (bytes / kPageSize) / 2;
        view.page_locked[middle] = 1;
        const TrimPlan plan = PlanDriverCacheTrim(view, kDefaultTrimPassBudgetBytes);
        SX_REQUIRE(plan.ranges.size() == 2);
        // Both runs end where the locked page begins and start after it.
        SX_REQUIRE(plan.ranges[0].offset == kTrimGuardPageCount * kPageSize);
        SX_REQUIRE(plan.ranges[0].bytes == (middle - kTrimGuardPageCount) * kPageSize);
        SX_REQUIRE(plan.ranges[1].offset == (middle + 1) * kPageSize);
        SX_REQUIRE(plan.ranges[1].bytes ==
                   (bytes / kPageSize - middle - 1) * kPageSize);
        SX_REQUIRE(plan.refused_bytes == kPageSize);
    }

    // A cold run shorter than the floor is refused whole, so a scattered
    // single-page eviction never happens.
    {
        const size_t bytes = 8 * 1024 * 1024;
        TrimViewInfo view = MappedView("c:/x/dxcache/cache.bin", bytes);
        // Lock every page but one run of half the floor, in the middle of
        // the view.
        const size_t pages = bytes / kPageSize;
        const size_t run_start = pages / 2;
        const size_t run_pages = kMinTrimRunBytes / kPageSize / 2;  // 128 pages
        for (size_t page = 0; page < pages; ++page) {
            view.page_locked[page] = 1;
        }
        for (size_t page = run_start; page < run_start + run_pages; ++page) {
            view.page_locked[page] = 0;
        }
        const TrimPlan plan = PlanDriverCacheTrim(view, kDefaultTrimPassBudgetBytes);
        SX_REQUIRE(plan.ranges.empty());
        SX_REQUIRE(plan.planned_bytes == 0);
        // Everything the scan covered was refused: the locked pages one
        // by one, and the too-short cold run whole. The guard pages sit
        // before the scan starts, so they are neither planned nor refused
        // work.
        SX_REQUIRE(plan.refused_bytes ==
                   view.region_bytes - kTrimGuardPageCount * kPageSize);
    }

    // The budget is respected: a budget above the runs plans them in
    // address order until it is spent.
    {
        const size_t bytes = 16 * 1024 * 1024;
        TrimViewInfo view = MappedView("c:/x/dxcache/cache.bin", bytes);
        // Lock a page every 257 pages, so the cold runs between the locks
        // are exactly the run floor (256 pages, 1 MiB) each.
        const size_t pages = bytes / kPageSize;
        for (size_t page = kTrimGuardPageCount; page < pages; page += 257) {
            view.page_locked[page] = 1;
        }
        const TrimPlan full = PlanDriverCacheTrim(view, kDefaultTrimPassBudgetBytes);
        SX_REQUIRE(full.ranges.size() == 15);  // 15 full runs between the 16 locks
        size_t total = 0;
        for (const auto& range : full.ranges) {
            SX_REQUIRE(range.bytes == 256 * kPageSize);
            total += range.bytes;
        }
        SX_REQUIRE(total == full.planned_bytes);

        const TrimPlan capped = PlanDriverCacheTrim(view, 2 * 256 * kPageSize);
        SX_REQUIRE(capped.ranges.size() == 2);
        SX_REQUIRE(capped.planned_bytes == 2 * 256 * kPageSize);
        // The refused work is the 13 runs the budget did not reach, the 16
        // locked pages one by one, and the 224-page tail after the last
        // lock, which is below the run floor.
        SX_REQUIRE(capped.refused_bytes ==
                   13 * 256 * kPageSize + 16 * kPageSize + 224 * kPageSize);
    }

    // A region not a whole number of pages plans only whole pages.
    {
        const size_t bytes = 8 * 1024 * 1024 + 2048;
        const TrimViewInfo view = MappedView("c:/x/shadercache/cache.bin", bytes);
        const TrimPlan plan = PlanDriverCacheTrim(view, kDefaultTrimPassBudgetBytes);
        SX_REQUIRE(plan.ranges.size() == 1);
        SX_REQUIRE(plan.ranges[0].bytes + kTrimGuardPageCount * kPageSize ==
                   bytes - 2048);
    }

    // The pass runs the planner over the views that classify and applies
    // what it plans; a failed application is counted and the pass goes on.
    {
        std::vector<TrimViewInfo> views;
        views.push_back(MappedView("e:/games/title/textures.pak", 64 * 1024 * 1024));
        views.push_back(MappedView("c:/x/dxcache/cache.bin", 8 * 1024 * 1024));
        views.push_back(MappedView("c:/x/dxcache/tiny.bin", kPageSize));
        views.push_back(MappedView("c:/x/nv_cache/cache.bin", 12 * 1024 * 1024));

        size_t applied_bytes = 0;
        uint32_t applied_views = 0;
        const DriverCacheTrimStats stats = RunDriverCacheTrimPass(
            views,
            [&](const TrimViewInfo& view, const TrimPlan& plan) {
                SX_REQUIRE(IsDriverShaderCachePath(view.mapped_path));
                SX_REQUIRE(!plan.ranges.empty());
                ++applied_views;
                applied_bytes += plan.planned_bytes;
                return true;
            });
        SX_REQUIRE(stats.views_considered == 3);
        SX_REQUIRE(stats.views_trimmed == 2);
        SX_REQUIRE(stats.trim_failures == 0);
        SX_REQUIRE(applied_views == 2);
        SX_REQUIRE(applied_bytes == stats.bytes_trimmed);
        // The tiny mapping classified but planned nothing, so it was
        // considered and never applied.
        SX_REQUIRE(stats.views_considered - stats.views_trimmed == 1);

        const DriverCacheTrimStats refused = RunDriverCacheTrimPass(
            views, [](const TrimViewInfo&, const TrimPlan&) { return false; });
        SX_REQUIRE(refused.views_considered == 3);
        SX_REQUIRE(refused.views_trimmed == 0);
        SX_REQUIRE(refused.trim_failures == 2);
        SX_REQUIRE(refused.bytes_trimmed == 0);
    }

    // A pass with nothing to do answers zero and calls nothing.
    {
        std::vector<TrimViewInfo> views;
        views.push_back(MappedView("c:/windows/system32/driver.dll", 64 * 1024 * 1024));
        bool called = false;
        const DriverCacheTrimStats stats = RunDriverCacheTrimPass(
            views, [&](const TrimViewInfo&, const TrimPlan&) {
                called = true;
                return true;
            });
        SX_REQUIRE(!called);
        SX_REQUIRE(stats.views_considered == 0);
        SX_REQUIRE(stats.views_trimmed == 0);
    }

    // A missing apply callback answers zero rather than crashing.
    {
        std::vector<TrimViewInfo> views;
        views.push_back(MappedView("c:/x/dxcache/cache.bin", 8 * 1024 * 1024));
        const DriverCacheTrimStats stats =
            RunDriverCacheTrimPass(views, nullptr);
        SX_REQUIRE(stats.views_considered == 0);
    }

    std::cout << "test_f81_driver_cache_trim: all checks passed\n";
    return 0;
}
