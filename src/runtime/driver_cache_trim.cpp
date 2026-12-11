// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/driver_cache_trim.h"

#include <cctype>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// PSAPI version 2 keeps QueryWorkingSetEx in kernel32.dll itself, so no
// separate psapi import library is needed.
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace blackwall::runtime {

bool DriverCacheTrimSwitchIsOn(const char* value) {
    if (!value) return false;
    return value[0] == '1' && value[1] == '\0';
}

bool DriverCacheTrimEnabled() {
    static const bool enabled =
        DriverCacheTrimSwitchIsOn(std::getenv("BLACKWALL_TRIM_DRIVER_CACHE"));
    return enabled;
}

bool IsDriverShaderCachePath(const std::string& lowercase_path) {
    // The substrings the known driver shader caches carry in their mapped
    // file names. The match is deliberately narrow: a directory or file the
    // runners of the three GPU vendors and Direct3D itself name for their
    // compiled-shader caches, and nothing else. A host driver this table
    // does not name keeps its memory - the worker would rather leave a
    // cache cold than evict a mapping it cannot name.
    static const char* const kSignatures[] = {
        "d3dscache",        // Direct3D's own shader cache (D3DSCache)
        "dxccache",         // AMD's DirectX 12 cache (DxcCache)
        "dxcache",          // AMD's DirectX 10/11 cache (DxCache), NVIDIA's DXCache
        "dx9cache",         // AMD's D3D9 cache
        "glcache",          // AMD's OpenGL cache
        "nv_cache",         // NVIDIA's DXCache/GLCache directory prefix
        "nvidiaglcache",    // NVIDIA's OpenGL shader cache
        "shadercache",      // Intel's ShaderCache, and the generic name
        "microcodecache",   // Intel's microcode cache
    };
    if (lowercase_path.empty()) return false;
    for (const char* signature : kSignatures) {
        if (lowercase_path.find(signature) != std::string::npos) return true;
    }
    return false;
}

TrimPlan PlanDriverCacheTrim(const TrimViewInfo& view, size_t budget_bytes) {
    TrimPlan plan;
    constexpr size_t kPageSize = 4096;
    if (view.region_bytes < kMinTrimViewBytes) {
        plan.refused_bytes = 0;
        return plan;
    }
    const size_t page_count = view.region_bytes / kPageSize;
    const size_t locked_pages = std::min(view.page_locked.size(), page_count);
    const size_t guard_end = std::min(kTrimGuardPageCount, page_count);
    size_t run_start = guard_end;  // the first page of the cold run being built
    bool in_run = false;
    auto close_run = [&](size_t run_end) {
        if (!in_run) return;
        const size_t run_pages = run_end - run_start;
        const size_t run_bytes = run_pages * kPageSize;
        if (run_bytes >= kMinTrimRunBytes && plan.planned_bytes + run_bytes <= budget_bytes) {
            plan.ranges.push_back(TrimPlan::Range{run_start * kPageSize, run_bytes});
            plan.planned_bytes += run_bytes;
        } else {
            plan.refused_bytes += run_bytes;
        }
        in_run = false;
    };
    for (size_t page = guard_end; page < page_count; ++page) {
        const bool locked = page < locked_pages && view.page_locked[page] != 0;
        if (locked) {
            close_run(page);
            plan.refused_bytes += kPageSize;
            run_start = page + 1;
            continue;
        }
        if (!in_run) {
            in_run = true;
            run_start = page;
        }
    }
    close_run(page_count);
    return plan;
}

DriverCacheTrimStats RunDriverCacheTrimPass(
    const std::vector<TrimViewInfo>& views,
    const std::function<bool(const TrimViewInfo&, const TrimPlan&)>& apply) {
    DriverCacheTrimStats stats;
    if (!apply) return stats;
    for (const TrimViewInfo& view : views) {
        if (!IsDriverShaderCachePath(view.mapped_path)) continue;
        ++stats.views_considered;
        const TrimPlan plan = PlanDriverCacheTrim(view, kDefaultTrimPassBudgetBytes);
        if (plan.ranges.empty()) continue;
        if (apply(view, plan)) {
            ++stats.views_trimmed;
            stats.bytes_trimmed += plan.planned_bytes;
        } else {
            ++stats.trim_failures;
        }
    }
    return stats;
}

#if defined(_WIN32)

namespace {

constexpr uint32_t kTrimPageSize = 4096;

// Lowers a wide path into the UTF-8 form the classifier reads. A path that
// does not narrow is not a cache file this worker can name, and an empty
// string classifies as nothing.
std::string NarrowLowerPath(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                                         static_cast<int>(wide.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
                        out.data(), bytes, nullptr, nullptr);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// The driver shader cache views of this process's address space: file
// mappings whose backing file classifies as a shader cache, each with the
// locked-page table the plan reads. A region whose pages cannot be queried
// is skipped whole: a mapping the worker cannot check for locked pages is a
// mapping the worker does not touch.
std::vector<TrimViewInfo> CollectDriverCacheViews() {
    std::vector<TrimViewInfo> views;
    uintptr_t address = 0;
    for (;;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == 0) break;
        if (mbi.State == MEM_MAPPED && mbi.Type == MEM_MAPPED && mbi.RegionSize >= kMinTrimViewBytes) {
            wchar_t path[MAX_PATH + 1] = {};
            if (GetMappedFileNameW(GetCurrentProcess(), mbi.BaseAddress, path, MAX_PATH) > 0) {
                const std::string lowered = NarrowLowerPath(path);
                if (IsDriverShaderCachePath(lowered)) {
                    TrimViewInfo view;
                    view.base_address = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    view.region_bytes = mbi.RegionSize;
                    view.mapped_path = lowered;
                    const size_t page_count = view.region_bytes / kTrimPageSize;
                    view.page_locked.assign(page_count, 0);
                    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> pages(page_count);
                    for (size_t i = 0; i < page_count; ++i) {
                        pages[i].VirtualAddress =
                            reinterpret_cast<PVOID>(view.base_address + i * kTrimPageSize);
                    }
                    // The query answers all or nothing. A region whose
                    // pages cannot be queried is a mapping the worker
                    // cannot check for locked pages, so it is skipped
                    // whole rather than planned blind.
                    SIZE_T returned = 0;
                    if (QueryWorkingSetEx(GetCurrentProcess(), pages.data(),
                                          static_cast<DWORD>(pages.size() * sizeof(pages[0])))) {
                        returned = pages.size();
                    }
                    if (returned == 0) continue;
                    for (SIZE_T i = 0; i < returned; ++i) {
                        view.page_locked[i] =
                            pages[i].VirtualAttributes.Locked != 0 ? 1 : 0;
                    }
                    views.push_back(std::move(view));
                }
            }
        }
        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= address) break;
        address = next;
        if (address >= 0x7FFFFFFEFFFFull) break;  // the user-mode ceiling
    }
    return views;
}

// Evicts one planned view's ranges with MEM_RESET. A range the host refuses
// is counted and the walk goes on: a partial trim is still memory returned.
bool ApplyDriverCacheTrim(const TrimViewInfo& view, const TrimPlan& plan) {
    bool ok = true;
    for (const TrimPlan::Range& range : plan.ranges) {
        void* where = reinterpret_cast<void*>(view.base_address + range.offset);
        if (VirtualAlloc(where, range.bytes, MEM_RESET, PAGE_NOACCESS) == nullptr) {
            ok = false;
        }
    }
    return ok;
}

HANDLE g_trim_thread = nullptr;
HANDLE g_trim_stop = nullptr;

DWORD WINAPI DriverCacheTrimWorker(void* /*param*/) {
    // The worker runs at the idle priority the stage names: a trim pass
    // yields every slice of CPU to the title, and the periodic wait bounds
    // how often it runs at all.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    for (;;) {
        const DWORD waited = WaitForSingleObject(g_trim_stop, kDriverCacheTrimPeriodMs);
        if (waited != WAIT_TIMEOUT) return 0;  // the stop event was signalled
        const std::vector<TrimViewInfo> views = CollectDriverCacheViews();
        const DriverCacheTrimStats stats = RunDriverCacheTrimPass(
            views, [](const TrimViewInfo& view, const TrimPlan& plan) {
                return ApplyDriverCacheTrim(view, plan);
            });
        if (stats.views_considered != 0 || stats.trim_failures != 0) {
            // One line per pass that touched anything, so a run's log names
            // the memory the worker gave back without scrolling at idle.
            char line[160];
            std::snprintf(line, sizeof(line),
                          "[Blackwall][cache-trim] views=%u trimmed=%u bytes=%zu failures=%u\n",
                          stats.views_considered, stats.views_trimmed, stats.bytes_trimmed,
                          stats.trim_failures);
            OutputDebugStringA(line);
        }
    }
}

}  // namespace

bool StartDriverCacheTrimmer() {
    if (g_trim_thread) return true;
    if (!DriverCacheTrimEnabled()) return false;
    g_trim_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_trim_stop) return false;
    g_trim_thread = CreateThread(nullptr, 0, &DriverCacheTrimWorker, nullptr, 0, nullptr);
    if (!g_trim_thread) {
        CloseHandle(g_trim_stop);
        g_trim_stop = nullptr;
        return false;
    }
    return true;
}

void StopDriverCacheTrimmer() {
    if (g_trim_stop) SetEvent(g_trim_stop);
    if (g_trim_thread) {
        WaitForSingleObject(g_trim_thread, kDriverCacheTrimPeriodMs + 5000);
        CloseHandle(g_trim_thread);
        g_trim_thread = nullptr;
    }
    if (g_trim_stop) {
        CloseHandle(g_trim_stop);
        g_trim_stop = nullptr;
    }
}

bool DriverCacheTrimmerRunning() { return g_trim_thread != nullptr; }

#endif  // defined(_WIN32)

}  // namespace blackwall::runtime
