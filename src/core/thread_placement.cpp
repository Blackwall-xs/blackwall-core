// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "blackwall/core/thread_placement.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#include <unistd.h>
#endif

namespace blackwall {
namespace {

// Rank a core class for the candidate order: with the preference on, a
// performance core always beats an efficiency core, and a host that reports one
// class at all (Unknown) sorts with the performance cores.
int ClassRank(CoreClass core_class) {
    switch (core_class) {
        case CoreClass::Performance: return 0;
        case CoreClass::Unknown: return 1;
        case CoreClass::Efficiency: return 2;
    }
    return 1;
}

struct Candidate {
    LogicalProcessor processor;
    uint32_t core_candidates_left = 0;  // free threads on the same core, filled while planning
};

std::string Format(const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    return std::string(buffer);
}

std::string TrimLower(std::string_view spec) {
    size_t begin = 0;
    size_t end = spec.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(spec[begin])) != 0) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(spec[end - 1])) != 0) --end;
    std::string text(spec.substr(begin, end - begin));
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

// A plain decimal number: digits only, no sign, no overflow past 32 bits.
bool ParseU32(std::string_view token, uint32_t* out) {
    if (token.empty() || token.size() > 10) return false;
    uint64_t value = 0;
    for (const char c : token) {
        if (c < '0' || c > '9') return false;
        value = value * 10u + static_cast<uint64_t>(c - '0');
        if (value > 0xFFFFFFFFull) return false;
    }
    *out = static_cast<uint32_t>(value);
    return true;
}

// The cache complex whose primary threads the planner prefers to keep its
// threads in: the one carrying the heaviest primary-thread weight (a
// performance core counts for two, an efficiency core for one). Ties keep the
// lowest CCD id.
uint32_t BestHomeCcd(const CpuTopology& topology) {
    std::vector<uint32_t> ccd_ids;
    for (const LogicalProcessor& processor : topology.processors()) {
        if (std::find(ccd_ids.begin(), ccd_ids.end(), processor.ccd) == ccd_ids.end()) {
            ccd_ids.push_back(processor.ccd);
        }
    }
    std::sort(ccd_ids.begin(), ccd_ids.end());
    uint32_t home = ccd_ids.empty() ? 0u : ccd_ids.front();
    size_t best = 0;
    for (const uint32_t ccd : ccd_ids) {
        size_t primary = 0;
        for (const LogicalProcessor& processor : topology.processors()) {
            if (processor.ccd != ccd || processor.smt_index != 0) continue;
            primary += processor.core_class == CoreClass::Efficiency ? 1u : 2u;
        }
        if (primary > best) {
            best = primary;
            home = ccd;
        }
    }
    return home;
}

#if defined(_WIN32)

// Issue #1014: the placement service is linked into every module of the
// process, so its configuration, topology override and counters live in one
// named process-scoped mapping keyed by the process id. The spin lock in the
// page is the only lock across modules.
constexpr uint32_t kSharedPlacementMaxProcessors = 512;

struct SharedPlacementProcessor {
    uint32_t index = 0;
    uint32_t group = 0;
    uint32_t core_id = 0;
    uint32_t smt_index = 0;
    uint32_t ccd = 0;
    uint8_t bit = 0;
    uint8_t core_class = 0;
    uint16_t reserved = 0;
};

struct SharedPlacementBlock {
    volatile LONG lock;
    uint32_t initialized;
    uint32_t enabled;
    uint32_t selection_mode;
    uint32_t selection_count;
    uint32_t selection_valid;
    uint32_t selection_processor_count;
    uint32_t selection_processors[kSharedPlacementMaxProcessors];
    uint32_t reserved_cores;
    uint32_t reserved_valid;
    uint32_t remaps;
    uint32_t remap_failures;
    uint32_t config_generation;
    uint32_t topology_generation;
    uint32_t topology_explicit;
    uint32_t topology_count;
    SharedPlacementProcessor topology[kSharedPlacementMaxProcessors];
};

SharedPlacementBlock* SharedPlacementBlockForProcess() {
    static SharedPlacementBlock* block = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallThreadPlacement-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedPlacementBlock), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedPlacementBlock));
            if (view != nullptr) {
                block = static_cast<SharedPlacementBlock*>(view);
            }
        }
    });
    static SharedPlacementBlock local{};
    return block != nullptr ? block : &local;
}

void LockSharedPlacement(SharedPlacementBlock& block) {
    while (InterlockedCompareExchange(&block.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

void UnlockSharedPlacement(SharedPlacementBlock& block) { InterlockedExchange(&block.lock, 0); }

void EnsureSharedPlacementInitializedLocked(SharedPlacementBlock& block) {
    if (block.initialized != 0) {
        return;
    }
    block.enabled = 0;
    block.selection_mode = static_cast<uint32_t>(CoreSelectionMode::Automatic);
    block.selection_count = 0;
    block.selection_valid = 1;
    block.selection_processor_count = 0;
    block.reserved_cores = 0;
    block.reserved_valid = 1;
    block.remaps = 0;
    block.remap_failures = 0;
    block.config_generation = 1;
    block.topology_generation = 1;
    block.topology_explicit = 0;
    block.topology_count = 0;
    block.initialized = 1;
}

void StoreSharedProcessor(SharedPlacementProcessor& out, const LogicalProcessor& processor) {
    out.index = processor.index;
    out.group = processor.group;
    out.core_id = processor.core_id;
    out.smt_index = processor.smt_index;
    out.ccd = processor.ccd;
    out.bit = processor.bit;
    out.core_class = static_cast<uint8_t>(processor.core_class);
    out.reserved = 0;
}

LogicalProcessor LoadSharedProcessor(const SharedPlacementProcessor& processor) {
    LogicalProcessor out;
    out.index = processor.index;
    out.group = processor.group;
    out.core_id = processor.core_id;
    out.smt_index = processor.smt_index;
    out.ccd = processor.ccd;
    out.bit = processor.bit;
    out.core_class = static_cast<CoreClass>(processor.core_class);
    return out;
}

bool SharedPlacementCopyExplicitTopology(std::vector<LogicalProcessor>* out) {
    SharedPlacementBlock& block = *SharedPlacementBlockForProcess();
    LockSharedPlacement(block);
    EnsureSharedPlacementInitializedLocked(block);
    bool explicit_topology = block.topology_explicit != 0;
    const uint32_t count = block.topology_count < kSharedPlacementMaxProcessors
                               ? block.topology_count
                               : kSharedPlacementMaxProcessors;
    if (explicit_topology && out != nullptr) {
        out->clear();
        out->reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            out->push_back(LoadSharedProcessor(block.topology[i]));
        }
    }
    UnlockSharedPlacement(block);
    return explicit_topology;
}

#endif

}  // namespace

const char* CoreClassName(CoreClass core_class) {
    switch (core_class) {
        case CoreClass::Performance: return "P-core";
        case CoreClass::Efficiency: return "E-core";
        case CoreClass::Unknown: return "core";
    }
    return "core";
}

const char* ThreadRoleName(ThreadRole role) {
    switch (role) {
        case ThreadRole::Render: return "render";
        case ThreadRole::Rhi: return "rhi";
        case ThreadRole::JobWorker: return "worker";
        case ThreadRole::AsyncIo: return "async-io";
        case ThreadRole::Audio: return "audio";
        case ThreadRole::Background: return "background";
        case ThreadRole::Count: break;
    }
    return "unknown";
}

const char* ThreadRoleClassName(ThreadRoleClass role_class) {
    switch (role_class) {
        case ThreadRoleClass::Render: return "render";
        case ThreadRoleClass::Worker: return "worker";
        case ThreadRoleClass::System: return "system";
    }
    return "system";
}

ThreadRoleClass ClassifyThreadRole(ThreadRole role) {
    switch (role) {
        case ThreadRole::Render:
        case ThreadRole::Rhi:
            return ThreadRoleClass::Render;
        case ThreadRole::JobWorker:
            return ThreadRoleClass::Worker;
        case ThreadRole::AsyncIo:
        case ThreadRole::Audio:
        case ThreadRole::Background:
        default:
            return ThreadRoleClass::System;
    }
}

uint64_t GuestCpuTopology::active_mask() const noexcept {
    const uint32_t logical = logical_processor_count();
    if (logical == 0) return 0;
    if (logical >= 64) return ~0ull;
    return (1ull << logical) - 1ull;
}

uint64_t GuestCpuTopology::core_mask(uint32_t core) const noexcept {
    if (core >= physical_cores) return 0;
    const uint32_t first = core * threads_per_core;
    if (first >= 64) return 0;
    const uint32_t width = std::min<uint32_t>(threads_per_core, 64u - first);
    if (width >= 64) return ~0ull;
    return ((1ull << width) - 1ull) << first;
}

std::string GuestCpuTopology::Describe() const {
    return Format("guest topology: %u cores, %u thread(s) per core, %u logical processor(s), %u cache complex(es)",
                  physical_cores, threads_per_core, logical_processor_count(), cache_complexes);
}

GuestTopologySetting ParseGuestCpuTopologySetting(std::string_view spec) {
    GuestTopologySetting setting;
    const std::string text = TrimLower(spec);
    if (text.empty() || text == "auto" || text == "automatic" || text == "console" ||
        text == "default") {
        return setting;
    }
    if (text == "off" || text == "host" || text == "none" || text == "disable" ||
        text == "disabled") {
        setting.enabled = false;
        return setting;
    }
    if (text == "smt-off" || text == "nosmt" || text == "no-smt") {
        setting.topology.threads_per_core = 1;
        return setting;
    }
    // "<cores>c<threads>t": both numbers must be plain decimals, the logical
    // count in 1..64 (one processor group), the threads a whole multiple of the
    // cores.
    const size_t c_at = text.find('c');
    const size_t t_at = text.size() > 0 ? text.find_last_of('t') : std::string::npos;
    if (c_at == std::string::npos || t_at == std::string::npos || t_at + 1 != text.size() ||
        t_at <= c_at + 1) {
        setting.valid = false;
        return setting;
    }
    uint32_t cores = 0;
    uint32_t threads = 0;
    if (!ParseU32(std::string_view(text).substr(0, c_at), &cores) ||
        !ParseU32(std::string_view(text).substr(c_at + 1, t_at - c_at - 1), &threads) || cores == 0 ||
        threads == 0 || threads < cores || threads > 64 || threads % cores != 0) {
        setting.valid = false;
        return setting;
    }
    setting.topology.physical_cores = cores;
    setting.topology.threads_per_core = threads / cores;
    setting.topology.cache_complexes = kConsoleCacheComplexes;
    return setting;
}

uint32_t ParseReservedCoreCount(std::string_view spec, bool* valid) {
    if (valid) *valid = true;
    const std::string text = TrimLower(spec);
    if (text.empty() || text == "auto" || text == "automatic" || text == "default" ||
        text == "off" || text == "none" || text == "disable" || text == "disabled" ||
        text == "0") {
        return 0;
    }
    uint32_t count = 0;
    if (!ParseU32(text, &count)) {
        if (valid) *valid = false;
        return 0;
    }
    return count;
}

ReservedCoreSplit ReserveHostCores(const CpuTopology& topology, uint32_t reserved_cores) {
    ReservedCoreSplit split;
    if (reserved_cores == 0 || topology.empty()) {
        split.guest = topology;
        return split;
    }

    struct HostCore {
        uint32_t group = 0;
        uint32_t core_id = 0;
        CoreClass core_class = CoreClass::Unknown;
        uint32_t ccd = 0;
        uint32_t primary_index = 0;
        bool has_primary = false;
    };
    std::vector<HostCore> cores;
    for (const LogicalProcessor& processor : topology.processors()) {
        HostCore* found = nullptr;
        for (HostCore& core : cores) {
            if (core.group == processor.group && core.core_id == processor.core_id) {
                found = &core;
                break;
            }
        }
        if (found == nullptr) {
            cores.push_back(HostCore{processor.group, processor.core_id, processor.core_class,
                                     processor.ccd, processor.index, false});
            found = &cores.back();
        }
        if (processor.smt_index == 0 || !found->has_primary) {
            found->primary_index = processor.index;
            found->has_primary = true;
        }
    }

    const uint32_t home_ccd = BestHomeCcd(topology);
    const bool heterogeneous = topology.heterogeneous();
    std::stable_sort(cores.begin(), cores.end(), [&](const HostCore& a, const HostCore& b) {
        if (heterogeneous) {
            const int rank_a = ClassRank(a.core_class);
            const int rank_b = ClassRank(b.core_class);
            if (rank_a != rank_b) return rank_a < rank_b;
        }
        const bool home_a = a.ccd == home_ccd;
        const bool home_b = b.ccd == home_ccd;
        if (home_a != home_b) return home_a;
        if (a.ccd != b.ccd) return a.ccd < b.ccd;
        return a.primary_index < b.primary_index;
    });

    const size_t take = std::min<size_t>(cores.size(), reserved_cores);
    std::vector<std::pair<uint32_t, uint32_t>> reserved_keys;
    reserved_keys.reserve(take);
    for (size_t i = 0; i < take; ++i) {
        reserved_keys.emplace_back(cores[i].group, cores[i].core_id);
    }
    const auto is_reserved = [&](const LogicalProcessor& processor) {
        return std::find(reserved_keys.begin(), reserved_keys.end(),
                         std::make_pair(processor.group, processor.core_id)) != reserved_keys.end();
    };
    std::vector<LogicalProcessor> guest_processors;
    std::vector<LogicalProcessor> reserved_processors;
    for (const LogicalProcessor& processor : topology.processors()) {
        if (is_reserved(processor)) {
            reserved_processors.push_back(processor);
        } else {
            guest_processors.push_back(processor);
        }
    }
    split.guest = CpuTopology::FromProcessors(std::move(guest_processors));
    split.reserved = CpuTopology::FromProcessors(std::move(reserved_processors));
    return split;
}

std::string CoreSelection::Describe() const {
    switch (mode) {
        case CoreSelectionMode::None:
            return "core selection: off (the host schedules every thread)";
        case CoreSelectionMode::Count:
            return Format("core selection: the first %u processor(s), P-core primary threads first", count);
        case CoreSelectionMode::Explicit: {
            std::string list;
            for (size_t i = 0; i < processors.size(); ++i) {
                if (i != 0) list += ",";
                list += std::to_string(processors[i]);
            }
            return Format("core selection: %zu listed processor(s) [%s]", processors.size(), list.c_str());
        }
        case CoreSelectionMode::Automatic:
            break;
    }
    return "core selection: automatic (every logical processor the host reports)";
}

CoreSelection ParseCoreSelection(std::string_view spec) {
    CoreSelection selection;
    const std::string text = TrimLower(spec);
    if (text.empty() || text == "auto" || text == "automatic" || text == "default") {
        return selection;
    }
    if (text == "off" || text == "none" || text == "disable" || text == "disabled" || text == "0") {
        selection.mode = CoreSelectionMode::None;
        return selection;
    }
    // A single number is a count; a list (with commas or ranges) is explicit.
    if (text.find(',') == std::string::npos && text.find('-') == std::string::npos) {
        uint32_t count = 0;
        if (!ParseU32(text, &count)) {
            selection.valid = false;
            return selection;
        }
        if (count == 0) {
            selection.mode = CoreSelectionMode::None;
        } else {
            selection.mode = CoreSelectionMode::Count;
            selection.count = count;
        }
        return selection;
    }

    CoreSelection explicit_list;
    explicit_list.mode = CoreSelectionMode::Explicit;
    size_t at = 0;
    while (at <= text.size()) {
        const size_t comma = text.find(',', at);
        const size_t stop = comma == std::string::npos ? text.size() : comma;
        const std::string_view token(text.data() + at, stop - at);
        if (token.empty()) {
            explicit_list.valid = false;
            explicit_list.mode = CoreSelectionMode::Automatic;
            explicit_list.processors.clear();
            return explicit_list;
        }
        const size_t dash = token.find('-');
        if (dash == std::string_view::npos) {
            uint32_t index = 0;
            if (!ParseU32(token, &index) || index >= 64u * 64u) {
                explicit_list.valid = false;
                explicit_list.mode = CoreSelectionMode::Automatic;
                explicit_list.processors.clear();
                return explicit_list;
            }
            explicit_list.processors.push_back(index);
        } else {
            uint32_t first = 0;
            uint32_t last = 0;
            if (!ParseU32(token.substr(0, dash), &first) || !ParseU32(token.substr(dash + 1), &last) ||
                first > last || last - first > 4096u) {
                explicit_list.valid = false;
                explicit_list.mode = CoreSelectionMode::Automatic;
                explicit_list.processors.clear();
                return explicit_list;
            }
            for (uint32_t index = first; index <= last; ++index) {
                explicit_list.processors.push_back(index);
            }
        }
        at = stop + 1;
    }
    std::sort(explicit_list.processors.begin(), explicit_list.processors.end());
    explicit_list.processors.erase(
        std::unique(explicit_list.processors.begin(), explicit_list.processors.end()),
        explicit_list.processors.end());
    if (explicit_list.processors.empty()) explicit_list.mode = CoreSelectionMode::Automatic;
    return explicit_list;
}

CpuTopology ApplyCoreSelection(const CpuTopology& topology, const CoreSelection& selection) {
    if (!selection.valid || selection.mode == CoreSelectionMode::Automatic) return topology;
    if (selection.mode == CoreSelectionMode::None) return CpuTopology{};

    std::vector<LogicalProcessor> chosen;
    if (selection.mode == CoreSelectionMode::Count) {
        if (selection.count == 0) return CpuTopology{};
        std::vector<LogicalProcessor> ordered = topology.processors();
        std::stable_sort(ordered.begin(), ordered.end(), [](const LogicalProcessor& a, const LogicalProcessor& b) {
            const int rank_a = ClassRank(a.core_class);
            const int rank_b = ClassRank(b.core_class);
            if (rank_a != rank_b) return rank_a < rank_b;
            if (a.smt_index != b.smt_index) return a.smt_index < b.smt_index;
            if (a.ccd != b.ccd) return a.ccd < b.ccd;
            return a.index < b.index;
        });
        const size_t take = std::min<size_t>(ordered.size(), selection.count);
        chosen.assign(ordered.begin(), ordered.begin() + static_cast<std::ptrdiff_t>(take));
    } else {
        for (const LogicalProcessor& processor : topology.processors()) {
            if (std::find(selection.processors.begin(), selection.processors.end(), processor.index) !=
                selection.processors.end()) {
                chosen.push_back(processor);
            }
        }
    }
    return CpuTopology::FromProcessors(std::move(chosen));
}

bool ParseEnabledSwitchWord(std::string_view spec) {
    const std::string text = TrimLower(spec);
    return text == "1" || text == "on" || text == "true";
}

bool SoftCpuSetPartitionEnabledFromEnvironment() {
    const char* value = std::getenv(kSoftCpuSetSwitchName.data());
    return value != nullptr && ParseEnabledSwitchWord(value);
}

bool TaskGraphJoinWakeEnabledFromEnvironment() {
    const char* value = std::getenv(kTaskGraphJoinWakeSwitchName.data());
    return value != nullptr && ParseEnabledSwitchWord(value);
}

const char* SoftCpuSetGroupName(SoftCpuSetGroup group) {
    switch (group) {
        case SoftCpuSetGroup::Frame: return "frame";
        case SoftCpuSetGroup::Background: return "background";
        case SoftCpuSetGroup::Count: break;
    }
    return "unknown";
}

SoftCpuSetGroup SoftCpuSetGroupForRole(ThreadRole role) {
    switch (role) {
        case ThreadRole::Render:
        case ThreadRole::Rhi:
            return SoftCpuSetGroup::Frame;
        case ThreadRole::JobWorker:
        case ThreadRole::AsyncIo:
        case ThreadRole::Audio:
        case ThreadRole::Background:
        case ThreadRole::Count:
        default:
            return SoftCpuSetGroup::Background;
    }
}

std::string SoftCpuSetPartition::Summary() const {
    return Format(
        "soft cpuset partition: %zu frame, %zu background, %u excluded, %u CCD(s) in frame",
        frame_processors.size(), background_processors.size(), excluded_processors, ccds_used);
}

SoftCpuSetPartition PlanSoftCpuSetPartition(
    const CpuTopology& topology,
    const PlacementPolicy& policy) {
    SoftCpuSetPartition partition;
    if (topology.empty()) {
        partition.note = "soft cpuset partition: the topology is empty";
        return partition;
    }

    struct PartitionCore {
        uint32_t group = 0;
        uint32_t core_id = 0;
        uint32_t ccd = 0;
        CoreClass core_class = CoreClass::Unknown;
        LogicalProcessor primary;
        std::vector<LogicalProcessor> processors;
        bool has_primary = false;
    };
    std::vector<PartitionCore> cores;
    for (const LogicalProcessor& processor : topology.processors()) {
        PartitionCore* found = nullptr;
        for (PartitionCore& core : cores) {
            if (core.group == processor.group && core.core_id == processor.core_id) {
                found = &core;
                break;
            }
        }
        if (found == nullptr) {
            PartitionCore core;
            core.group = processor.group;
            core.core_id = processor.core_id;
            core.ccd = processor.ccd;
            core.core_class = processor.core_class;
            cores.push_back(core);
            found = &cores.back();
        }
        found->processors.push_back(processor);
        if (!found->has_primary || processor.smt_index < found->primary.smt_index) {
            found->primary = processor;
            found->has_primary = true;
        }
    }
    const uint32_t home_ccd = BestHomeCcd(topology);
    const bool heterogeneous = topology.heterogeneous() && policy.prefer_performance_cores;
    std::stable_sort(cores.begin(), cores.end(), [&](const PartitionCore& a, const PartitionCore& b) {
        if (heterogeneous) {
            const int rank_a = ClassRank(a.core_class);
            const int rank_b = ClassRank(b.core_class);
            if (rank_a != rank_b) return rank_a < rank_b;
        }
        const bool home_a = a.ccd == home_ccd;
        const bool home_b = b.ccd == home_ccd;
        if (home_a != home_b) return home_a;
        if (a.ccd != b.ccd) return a.ccd < b.ccd;
        if (a.primary.index != b.primary.index) return a.primary.index < b.primary.index;
        return a.core_id < b.core_id;
    });
    for (PartitionCore& core : cores) {
        std::stable_sort(core.processors.begin(), core.processors.end(),
                         [](const LogicalProcessor& a, const LogicalProcessor& b) {
                             if (a.smt_index != b.smt_index) return a.smt_index < b.smt_index;
                             return a.index < b.index;
                         });
    }

    const auto in_frame_core_set = [&](const PartitionCore& core) {
        if (heterogeneous) return core.core_class == CoreClass::Performance;
        return core.ccd == home_ccd;
    };

    std::vector<PartitionCore*> frame_cores;
    for (PartitionCore& core : cores) {
        if (in_frame_core_set(core)) frame_cores.push_back(&core);
    }
    if (frame_cores.empty()) {
        for (PartitionCore& core : cores) frame_cores.push_back(&core);
    }

    std::set<std::pair<uint32_t, uint32_t>> frame_core_keys;
    for (const PartitionCore* core : frame_cores) {
        frame_core_keys.insert({core->group, core->core_id});
    }
    std::set<uint32_t> frame_ccds;
    for (const PartitionCore* core : frame_cores) {
        if (!core->has_primary) continue;
        partition.frame_processors.push_back(core->primary);
        frame_ccds.insert(core->primary.ccd);
    }
    for (const PartitionCore& core : cores) {
        if (frame_core_keys.count({core.group, core.core_id}) != 0) continue;
        for (const LogicalProcessor& processor : core.processors) {
            partition.background_processors.push_back(processor);
        }
    }
    if (partition.background_processors.empty()) {
        for (const PartitionCore* core : frame_cores) {
            for (const LogicalProcessor& processor : core->processors) {
                if (processor.smt_index == 0) continue;
                partition.background_processors.push_back(processor);
            }
        }
    }
    bool split_primaries = false;
    if (partition.background_processors.empty() && partition.frame_processors.size() >= 2) {
        const size_t frame_take = (partition.frame_processors.size() + 1u) / 2u;
        partition.background_processors.assign(
            partition.frame_processors.begin() + static_cast<std::ptrdiff_t>(frame_take),
            partition.frame_processors.end());
        partition.frame_processors.resize(frame_take);
        split_primaries = true;
    }
    const size_t assigned =
        partition.frame_processors.size() + partition.background_processors.size();
    partition.excluded_processors =
        assigned < topology.processors().size()
            ? static_cast<uint32_t>(topology.processors().size() - assigned)
            : 0u;
    partition.ccds_used = static_cast<uint32_t>(frame_ccds.size());

    std::string note = partition.Summary();
    if (split_primaries) {
        note += "; single-thread cores were split in half";
    } else if (partition.excluded_processors > 0) {
        note += "; frame-core SMT siblings stay out of the background set";
    }
    if (!partition.complete()) {
        note += "; no disjoint background set exists on this topology";
    }
    partition.note = std::move(note);
    return partition;
}

SoftCpuSetApplyResult ApplySoftCpuSetPartition(
    const SoftCpuSetPartition& partition,
    SoftCpuSetGroup group,
    void* thread_handle,
    SoftCpuSetState* state,
    const SoftCpuSetOps& ops) {
    SoftCpuSetApplyResult result;
    if (state == nullptr) {
        result.note = "soft cpuset: no thread state supplied";
        return result;
    }
    if (ops.query_thread_cpu_sets == nullptr || ops.select_thread_cpu_sets == nullptr ||
        ops.resolve_processor_cpu_set == nullptr) {
        result.note = "soft cpuset: the CPU-set API is unavailable";
        return result;
    }
    if (group != SoftCpuSetGroup::Frame && group != SoftCpuSetGroup::Background) {
        result.note = "soft cpuset: unknown group";
        return result;
    }
    const std::vector<LogicalProcessor>& processors =
        group == SoftCpuSetGroup::Frame ? partition.frame_processors
                                        : partition.background_processors;
    if (processors.empty()) {
        result.note = Format("soft cpuset: the %s set is empty", SoftCpuSetGroupName(group));
        return result;
    }

    if (!state->applied) {
        std::vector<uint32_t> prior;
        if (!ops.query_thread_cpu_sets(ops.context, thread_handle, &prior)) {
            result.note = "soft cpuset: the prior thread selection could not be read";
            return result;
        }
        state->prior_cpu_sets = std::move(prior);
        state->had_prior_explicit_selection = !state->prior_cpu_sets.empty();
        state->saved = true;
        state->restored = false;
    }
    result.had_prior_explicit_selection = state->had_prior_explicit_selection;
    result.prior_count = static_cast<uint32_t>(state->prior_cpu_sets.size());

    std::vector<uint32_t> selected;
    selected.reserve(processors.size());
    for (const LogicalProcessor& processor : processors) {
        uint32_t cpu_set_id = 0;
        if (!ops.resolve_processor_cpu_set(ops.context, processor, &cpu_set_id)) {
            result.note = Format(
                "soft cpuset: no CPU set id for logical processor %u (group %u bit %u)",
                processor.index, processor.group,
                static_cast<unsigned>(processor.bit));
            return result;
        }
        if (std::find(selected.begin(), selected.end(), cpu_set_id) == selected.end()) {
            selected.push_back(cpu_set_id);
        }
    }
    if (selected.empty()) {
        result.note = Format("soft cpuset: the %s set resolved no CPU set id",
                             SoftCpuSetGroupName(group));
        return result;
    }
    if (!ops.select_thread_cpu_sets(ops.context, thread_handle, selected)) {
        result.note = Format("soft cpuset: selecting %zu CPU set(s) failed",
                             selected.size());
        return result;
    }
    state->applied = true;
    state->restored = false;
    result.applied = true;
    result.selected_count = static_cast<uint32_t>(selected.size());
    result.note = Format(
        "soft cpuset: group=%s cpu_sets=%u prior_explicit=%s prior=%u",
        SoftCpuSetGroupName(group), result.selected_count,
        state->had_prior_explicit_selection ? "yes" : "no", result.prior_count);
    return result;
}

bool RestoreSoftCpuSetSelection(
    void* thread_handle,
    SoftCpuSetState* state,
    const SoftCpuSetOps& ops) {
    if (state == nullptr) return false;
    if (state->restored) return true;
    if (!state->saved || ops.select_thread_cpu_sets == nullptr) return false;
    if (!ops.select_thread_cpu_sets(ops.context, thread_handle, state->prior_cpu_sets)) {
        return false;
    }
    state->applied = false;
    state->saved = false;
    state->restored = true;
    return true;
}

CpuTopology CpuTopology::FromCores(const std::vector<CoreDescriptor>& cores) {
    std::vector<LogicalProcessor> processors;
    processors.reserve(cores.size() * 2);

    // The bits the descriptors named themselves, so a packed slot never lands on
    // one of them even when a caller mixes explicit and derived cores.
    std::vector<std::pair<uint32_t, uint64_t>> group_used;  // (group, used bits)
    const auto used_bits = [&](uint32_t group) -> uint64_t& {
        for (auto& entry : group_used) {
            if (entry.first == group) return entry.second;
        }
        group_used.emplace_back(group, 0ull);
        return group_used.back().second;
    };
    for (const CoreDescriptor& core : cores) {
        for (const CoreThreadSlot& slot : core.thread_slots) {
            if (slot.bit < 64) used_bits(slot.group) |= 1ull << slot.bit;
        }
    }

    // The bit a derived logical processor takes inside its group's affinity mask:
    // each group is packed from bit 0 in core order, primary threads first.
    std::vector<std::pair<uint32_t, uint32_t>> group_next_bit;  // (group, next free bit)
    for (const CoreDescriptor& core : cores) {
        if (!core.thread_slots.empty()) {
            for (size_t slot = 0; slot < core.thread_slots.size(); ++slot) {
                const CoreThreadSlot& host_slot = core.thread_slots[slot];
                LogicalProcessor processor;
                processor.index = host_slot.group * 64u + host_slot.bit;
                processor.group = host_slot.group;
                processor.bit = host_slot.bit;
                processor.core_id = core.core_id;
                processor.smt_index = static_cast<uint32_t>(slot);
                processor.core_class = core.core_class;
                processor.ccd = core.ccd;
                processors.push_back(processor);
            }
            continue;
        }
        const uint32_t width = std::max<uint32_t>(1, core.smt_width);
        uint32_t* next_bit = nullptr;
        for (auto& entry : group_next_bit) {
            if (entry.first == core.group) next_bit = &entry.second;
        }
        if (next_bit == nullptr) {
            group_next_bit.emplace_back(core.group, 0u);
            next_bit = &group_next_bit.back().second;
        }
        uint64_t& used = used_bits(core.group);
        for (uint32_t slot = 0; slot < width; ++slot) {
            // A named slot is never handed out twice; the search runs forward
            // from the group's cursor and wraps once for a full group.
            uint32_t bit = *next_bit % 64u;
            for (uint32_t attempt = 0; attempt < 64u; ++attempt) {
                if ((used & (1ull << bit)) == 0) break;
                bit = (bit + 1u) % 64u;
            }
            used |= 1ull << bit;
            *next_bit = (bit + 1u) % 64u;
            LogicalProcessor processor;
            processor.index = core.group * 64u + bit;
            processor.group = core.group;
            processor.bit = static_cast<uint8_t>(bit);
            processor.core_id = core.core_id;
            processor.smt_index = slot;
            processor.core_class = core.core_class;
            processor.ccd = core.ccd;
            processors.push_back(processor);
        }
    }
    CpuTopology topology = FromProcessors(std::move(processors));
    // Preserve the host's own efficiency-class count when the descriptors carry
    // it: a hybrid host can report classes that map onto the same CoreClass or
    // more than two classes, and the title priority classifier needs the host's
    // raw numbering rather than the collapsed P/E pair.
    uint32_t distinct_classes = 0;
    uint8_t seen_classes[16] = {};
    for (const CoreDescriptor& core : cores) {
        bool seen = false;
        for (uint32_t i = 0; i < distinct_classes; ++i) {
            if (seen_classes[i] == core.efficiency_class) {
                seen = true;
                break;
            }
        }
        if (!seen && distinct_classes < 16u) {
            seen_classes[distinct_classes++] = core.efficiency_class;
        }
    }
    if (distinct_classes != 0) {
        topology.distinct_efficiency_classes_ = distinct_classes;
    }
    return topology;
}

CpuTopology CpuTopology::FromProcessors(std::vector<LogicalProcessor> processors) {
    CpuTopology topology;
    topology.processors_ = std::move(processors);

    struct SeenCore {
        uint32_t group = 0;
        uint32_t core_id = 0;
        uint32_t threads = 0;
        CoreClass core_class = CoreClass::Unknown;
    };
    std::vector<SeenCore> cores;
    uint32_t max_ccd = 0;
    for (const LogicalProcessor& processor : topology.processors_) {
        SeenCore* seen = nullptr;
        for (SeenCore& core : cores) {
            if (core.group == processor.group && core.core_id == processor.core_id) {
                seen = &core;
                break;
            }
        }
        if (seen == nullptr) {
            cores.push_back(SeenCore{processor.group, processor.core_id, 0, processor.core_class});
            seen = &cores.back();
        }
        ++seen->threads;
        max_ccd = std::max(max_ccd, processor.ccd);
    }
    topology.physical_cores_ = static_cast<uint32_t>(cores.size());
    for (const SeenCore& core : cores) {
        if (core.core_class == CoreClass::Performance) ++topology.performance_cores_;
        if (core.core_class == CoreClass::Efficiency) ++topology.efficiency_cores_;
        topology.max_smt_width_ = std::max(topology.max_smt_width_, core.threads);
    }
    topology.ccds_ = topology.processors_.empty() ? 0u : max_ccd + 1u;
    topology.heterogeneous_ = topology.performance_cores_ > 0 && topology.efficiency_cores_ > 0;
    topology.distinct_efficiency_classes_ = topology.heterogeneous_ ? 2u : 1u;
    return topology;
}

std::string CpuTopology::Describe() const {
    if (processors_.empty()) return "topology: no logical processors reported";
    const char* classes =
        heterogeneous() ? (performance_core_count() > 0 ? "mixed P/E" : "one class") : "one class";
    return Format(
        "topology: %zu logical processors, %u physical cores (%s %u P + %u E), %u CCD(s), SMT %u",
        processors_.size(), physical_cores_, classes, performance_core_count(),
        efficiency_core_count(), ccd_count(), max_smt_width());
}

std::string PlacementPlan::Summary() const {
    return Format(
        "thread placement: %u placed of %u (%u P-core, %u SMT sibling), %u CCD(s)",
        placed, requested, on_performance_cores, on_smt_siblings, ccds_used);
}

PlacementPlan PlanThreadPlacement(
    const CpuTopology& topology,
    const std::vector<ThreadRequest>& requests,
    const PlacementPolicy& policy) {
    PlacementPlan plan;
    plan.notes.push_back(topology.Describe());

    std::vector<ThreadPlacement> requested_slots;
    for (const ThreadRequest& request : requests) {
        plan.requested += request.count;
        for (uint32_t slot = 0; slot < request.count; ++slot) {
            ThreadPlacement placement;
            placement.role = request.role;
            placement.slot = slot;
            requested_slots.push_back(placement);
        }
    }
    if (plan.requested == 0) {
        plan.notes.push_back("no threads requested");
        return plan;
    }
    if (topology.empty()) {
        plan.notes.push_back("no placement is possible: the topology is empty");
        return plan;
    }

    // Candidate order. The CCD order is decided before it is used: with packing
    // on, the CCD that holds the most primary performance-core threads becomes
    // the home CCD so the widest part of the plan stays in one last-level cache.
    std::vector<uint32_t> ccd_ids;
    for (const LogicalProcessor& processor : topology.processors()) {
        if (std::find(ccd_ids.begin(), ccd_ids.end(), processor.ccd) == ccd_ids.end()) {
            ccd_ids.push_back(processor.ccd);
        }
    }
    std::sort(ccd_ids.begin(), ccd_ids.end());

    uint32_t home_ccd = ccd_ids.front();
    if (policy.pack_onto_one_ccd) {
        home_ccd = BestHomeCcd(topology);
    }

    std::vector<uint32_t> allowed_ccds = ccd_ids;
    if (policy.max_ccds > 0 && allowed_ccds.size() > policy.max_ccds) {
        allowed_ccds.resize(policy.max_ccds);
        plan.notes.push_back(Format(
            "the plan is limited to %u CCD(s) by policy; %zu CCD(s) are left unused",
            policy.max_ccds, ccd_ids.size() - allowed_ccds.size()));
    }

    std::vector<Candidate> candidates;
    for (const LogicalProcessor& processor : topology.processors()) {
        const bool allowed =
            std::find(allowed_ccds.begin(), allowed_ccds.end(), processor.ccd) != allowed_ccds.end();
        if (allowed) candidates.push_back(Candidate{processor, 0});
    }
    if (candidates.empty()) {
        plan.notes.push_back("no placement is possible: the policy excludes every CCD");
        return plan;
    }

    std::stable_sort(candidates.begin(), candidates.end(), [&](const Candidate& a, const Candidate& b) {
        if (policy.prefer_performance_cores && topology.heterogeneous()) {
            const int rank_a = ClassRank(a.processor.core_class);
            const int rank_b = ClassRank(b.processor.core_class);
            if (rank_a != rank_b) return rank_a < rank_b;
        }
        if (policy.pack_onto_one_ccd) {
            const bool home_a = a.processor.ccd == home_ccd;
            const bool home_b = b.processor.ccd == home_ccd;
            if (home_a != home_b) return home_a;
        }
        if (policy.use_smt_siblings && a.processor.smt_index != b.processor.smt_index) {
            return a.processor.smt_index < b.processor.smt_index;
        }
        if (a.processor.ccd != b.processor.ccd) return a.processor.ccd < b.processor.ccd;
        return a.processor.index < b.processor.index;
    });

    std::vector<bool> used(candidates.size(), false);
    uint32_t ccds_spilled_to = 0;
    bool used_efficiency_core = false;
    bool used_primary_only_fallback = false;
    const bool has_reserved = !policy.reserved_processors.empty();
    const auto is_reserved_candidate = [&](const Candidate& candidate) {
        return std::find(policy.reserved_processors.begin(), policy.reserved_processors.end(),
                         candidate.processor.index) != policy.reserved_processors.end();
    };

    // Assign by role priority; the placements vector keeps the request order.
    for (uint32_t priority = 0; priority < static_cast<uint32_t>(ThreadRole::Count); ++priority) {
        const ThreadRole role = static_cast<ThreadRole>(priority);
        const bool primary_only =
            policy.keep_render_threads_on_primary_threads &&
            (role == ThreadRole::Render || role == ThreadRole::Rhi);
        // Render and system threads prefer the reserved host cores; workers
        // prefer the guest-visible processors. When the preferred set has no
        // room the plan falls back to any candidate the policy allows, so a
        // reservation never strands a thread.
        const bool prefer_reserved = has_reserved && ClassifyThreadRole(role) != ThreadRoleClass::Worker;
        const auto pick_candidate = [&](bool require_preferred_set) -> long {
            for (size_t i = 0; i < candidates.size(); ++i) {
                if (used[i]) continue;
                if (!policy.use_smt_siblings && candidates[i].processor.smt_index != 0) continue;
                if (primary_only && candidates[i].processor.smt_index != 0) continue;
                if (require_preferred_set && is_reserved_candidate(candidates[i]) != prefer_reserved) {
                    continue;
                }
                return static_cast<long>(i);
            }
            return -1;
        };
        for (size_t slot = 0; slot < requested_slots.size(); ++slot) {
            if (requested_slots[slot].role != role) continue;

            long chosen = has_reserved ? pick_candidate(true) : -1;
            if (chosen < 0) chosen = pick_candidate(false);
            // A render thread on a sibling is still better than no render
            // thread at all, but the plan says so.
            if (chosen < 0 && primary_only && policy.use_smt_siblings) {
                for (size_t i = 0; i < candidates.size() && chosen < 0; ++i) {
                    if (used[i]) continue;
                    if (candidates[i].processor.ccd != home_ccd) continue;
                    chosen = static_cast<long>(i);
                    used_primary_only_fallback = true;
                }
                for (size_t i = 0; i < candidates.size() && chosen < 0; ++i) {
                    if (used[i]) continue;
                    chosen = static_cast<long>(i);
                    used_primary_only_fallback = true;
                }
            }
            if (chosen < 0) continue;  // left unplaced

            used[static_cast<size_t>(chosen)] = true;
            const LogicalProcessor& processor = candidates[static_cast<size_t>(chosen)].processor;
            ThreadPlacement& placement = requested_slots[slot];
            placement.logical_processor = processor.index;
            placement.group = processor.group;
            placement.core_id = processor.core_id;
            placement.ccd = processor.ccd;
            placement.smt_index = processor.smt_index;
            placement.core_class = processor.core_class;
            placement.smt_sibling = processor.smt_index != 0;
            placement.placed = true;

            if (processor.ccd != home_ccd) ++ccds_spilled_to;
            if (processor.core_class == CoreClass::Efficiency) used_efficiency_core = true;
        }
    }

    std::vector<uint32_t> ccds_in_use;
    for (const ThreadPlacement& placement : requested_slots) {
        if (!placement.placed) continue;
        ++plan.placed;
        if (placement.core_class == CoreClass::Performance) ++plan.on_performance_cores;
        if (placement.smt_sibling) ++plan.on_smt_siblings;
        if (std::find(ccds_in_use.begin(), ccds_in_use.end(), placement.ccd) == ccds_in_use.end()) {
            ccds_in_use.push_back(placement.ccd);
        }
    }
    plan.placements = requested_slots;
    plan.ccds_used = static_cast<uint32_t>(ccds_in_use.size());

    if (policy.pack_onto_one_ccd && plan.placed > 0) {
        if (plan.ccds_used == 1) {
            plan.notes.push_back(Format("every thread fits in CCD %u", home_ccd));
        } else {
            plan.notes.push_back(Format(
                "%u threads spill out of the home CCD %u across %u CCD(s) in use", ccds_spilled_to,
                home_ccd, plan.ccds_used));
        }
    }
    if (used_efficiency_core) {
        plan.notes.push_back("efficiency cores are in use because the performance cores ran out");
    }
    if (used_primary_only_fallback) {
        plan.notes.push_back(
            "the render threads fell back to an SMT sibling: no free primary performance thread was left");
    }
    if (!policy.use_smt_siblings) {
        plan.notes.push_back("SMT siblings are excluded by policy");
    }
    if (has_reserved) {
        plan.notes.push_back(Format(
            "%zu reserved host processor(s) are kept for render and system threads",
            policy.reserved_processors.size()));
    }
    if (!topology.heterogeneous() && policy.prefer_performance_cores) {
        plan.notes.push_back("the host reports one core class, so the preference picks any core");
    }
    if (!plan.complete()) {
        plan.notes.push_back(Format(
            "%u of %u threads could not be placed: the topology ran out after %u thread(s)",
            plan.requested - plan.placed, plan.requested, plan.placed));
    }
    plan.notes.push_back(plan.Summary());
    return plan;
}

AffinityRemap RemapConsoleAffinity(
    const CpuTopology& topology,
    uint64_t console_mask,
    const PlacementPolicy& policy) {
    AffinityRemap remap;
    uint64_t bits = console_mask;
    while (bits != 0) {
        remap.requested += static_cast<uint32_t>(bits & 1ull);
        bits >>= 1;
    }
    if (remap.requested == 0) {
        remap.note = "thread placement: the console affinity mask names no thread";
        return remap;
    }

    // Issue #1014: preserve the guest core identity instead of collapsing the
    // mask to its popcount. Plan one render slot per guest bit up to the highest
    // set bit, then map each set guest bit onto the slot at that same index. A
    // single-bit mask 1<<n therefore lands on host slot n, so distinct guest
    // cores (1<<0, 1<<1, 1<<2) land on distinct host cores instead of all on the
    // first performance core. The plan still keeps render slots on primary
    // performance-core threads while they are free.
    uint32_t highest_bit = 0;
    {
        uint64_t scan = console_mask;
        while ((scan >>= 1) != 0) {
            ++highest_bit;
        }
    }
    const uint32_t slots = highest_bit + 1u;
    const PlacementPlan plan = PlanThreadPlacement(
        topology, {{ThreadRole::Render, slots}}, policy);

    long first_group = -1;
    std::set<uint32_t> ccds;
    for (uint32_t bit = 0; bit < slots; ++bit) {
        if (((console_mask >> bit) & 1ull) == 0) continue;
        if (bit >= plan.placements.size()) continue;
        const ThreadPlacement& placement = plan.placements[bit];
        if (!placement.placed) continue;
        // A SetThreadAffinityMask mask lives in one processor group. Threads the
        // plan put in another group cannot be named by it; a host with more than
        // 64 processors is rare and its mask is applied per group anyway.
        if (first_group < 0) first_group = static_cast<long>(placement.group);
        if (static_cast<uint32_t>(first_group) != placement.group) continue;
        const uint64_t bit_mask = 1ull << (placement.logical_processor & 63u);
        if ((remap.mask & bit_mask) != 0) continue;
        remap.placements.push_back(placement);
        remap.mask |= bit_mask;
        ++remap.remapped;
        if (placement.smt_sibling) {
            ++remap.smt_siblings;
        } else {
            ++remap.primary_threads;
        }
        ccds.insert(placement.ccd);
    }
    remap.group = first_group < 0 ? 0u : static_cast<uint32_t>(first_group);
    remap.ccds_used = static_cast<uint32_t>(ccds.size());

    if (remap.applied()) {
        remap.note = Format(
            "thread placement: console mask 0x%llX -> group %u mask 0x%llX (%u primary, %u sibling, %u CCD(s))",
            static_cast<unsigned long long>(console_mask), remap.group,
            static_cast<unsigned long long>(remap.mask), remap.primary_threads, remap.smt_siblings,
            remap.ccds_used);
        if (remap.remapped < remap.requested) {
            remap.note += Format("; %u console thread(s) were not placed: the topology ran out",
                                 remap.requested - remap.remapped);
        }
    } else {
        remap.note = Format(
            "thread placement: console mask 0x%llX could not be remapped (topology empty or too small)",
            static_cast<unsigned long long>(console_mask));
    }
    return remap;
}

#if defined(_WIN32)

namespace {

template <typename Record>
Record* NextRecord(std::vector<uint8_t>& buffer, DWORD* offset) {
    if (*offset >= buffer.size()) return nullptr;
    auto* record = reinterpret_cast<Record*>(buffer.data() + *offset);
    if (record->Size == 0) return nullptr;
    *offset += record->Size;
    return record;
}

CpuTopology FlatTopology(uint32_t logical_processors) {
    std::vector<CoreDescriptor> cores;
    for (uint32_t i = 0; i < std::max<uint32_t>(1, logical_processors); ++i) {
        CoreDescriptor core;
        core.core_id = i;
        core.core_class = CoreClass::Unknown;
        core.smt_width = 1;
        cores.push_back(core);
    }
    return CpuTopology::FromCores(cores);
}

// The host's own CPU set records, laid out as SYSTEM_CPU_SET_INFORMATION
// describes them. The struct is spelled out rather than taken from the SDK so a
// build against an older SDK still reads the same bytes the kernel writes; the
// size field is what a walk steps by.
struct HostCpuSetRecord {
    DWORD size;
    DWORD type;  // CpuSetInformation is 0
    DWORD id;
    WORD group;
    BYTE logical_processor_index;
    BYTE core_index;
    BYTE last_level_cache_index;
    BYTE numa_node_index;
    BYTE efficiency_class;
    BYTE all_flags;
    DWORD reserved;
};
static_assert(sizeof(HostCpuSetRecord) == 24, "SYSTEM_CPU_SET_INFORMATION layout");

using GetSystemCpuSetInformationFn = BOOL(WINAPI*)(void*, ULONG, PULONG, HANDLE, ULONG);

std::vector<CoreDescriptor> BuildCoresFromCpuSets(const std::vector<uint8_t>& buffer, ULONG written) {
    struct Entry {
        uint32_t group;
        uint8_t bit;
        uint8_t core;
        uint8_t last_level_cache;
        uint8_t efficiency_class;
    };
    std::vector<Entry> entries;
    uint8_t highest_class = 0;
    uint8_t lowest_class = 0xFF;
    ULONG offset = 0;
    while (offset + sizeof(HostCpuSetRecord) <= written && offset + sizeof(HostCpuSetRecord) <= buffer.size()) {
        const auto* record = reinterpret_cast<const HostCpuSetRecord*>(buffer.data() + offset);
        if (record->size < sizeof(HostCpuSetRecord) || offset + record->size > written) break;
        if (record->type == 0 && record->logical_processor_index < 64) {
            entries.push_back(Entry{record->group, record->logical_processor_index, record->core_index,
                                    record->last_level_cache_index, record->efficiency_class});
            highest_class = std::max(highest_class, static_cast<uint8_t>(record->efficiency_class));
            lowest_class = std::min(lowest_class, static_cast<uint8_t>(record->efficiency_class));
        }
        offset += record->size;
    }
    if (entries.empty()) return {};
    // Two or more distinct efficiency classes mean the host mixes core kinds;
    // the highest class is the performance core, everything under it is not.
    const bool mixed = highest_class != lowest_class;

    std::vector<CoreDescriptor> cores;
    for (const Entry& entry : entries) {
        CoreDescriptor* core = nullptr;
        for (CoreDescriptor& candidate : cores) {
            if (candidate.group == entry.group && candidate.core_id == entry.core) {
                core = &candidate;
                break;
            }
        }
        if (core == nullptr) {
            CoreDescriptor descriptor;
            // The host's core index is unique inside a processor group, which is
            // exactly the pair the topology and the planner key a core on.
            descriptor.core_id = entry.core;
            descriptor.group = entry.group;
            descriptor.ccd = entry.last_level_cache;
            descriptor.efficiency_class = entry.efficiency_class;
            descriptor.smt_width = 0;
            descriptor.core_class = !mixed
                                        ? CoreClass::Unknown
                                        : (entry.efficiency_class == highest_class
                                               ? CoreClass::Performance
                                               : CoreClass::Efficiency);
            cores.push_back(descriptor);
            core = &cores.back();
        }
        core->thread_slots.push_back(CoreThreadSlot{entry.group, entry.bit});
        ++core->smt_width;
    }
    return cores;
}

// GetSystemCpuSetInformation answers with one record per logical processor and
// names each one's core, last-level cache and efficiency class in the host's own
// numbering. It is the primary query; the processor-information table below is
// the fallback for a host or SDK where the call is unavailable.
std::vector<CoreDescriptor> QueryCpuSetCores() {
    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 == nullptr) return {};
    const auto query = reinterpret_cast<GetSystemCpuSetInformationFn>(
        GetProcAddress(kernel32, "GetSystemCpuSetInformation"));
    if (query == nullptr) return {};

    ULONG length = 0;
    query(nullptr, 0, &length, nullptr, 0);
    if (length == 0) return {};
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::vector<uint8_t> buffer(static_cast<size_t>(length) + sizeof(HostCpuSetRecord));
        ULONG written = 0;
        if (query(buffer.data(), static_cast<ULONG>(buffer.size()), &written, nullptr, 0)) {
            return BuildCoresFromCpuSets(buffer, written);
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
        // The processor set can grow between the sizing call and the query, so a
        // short buffer is retried with what the failed call reported it needs.
        length = written > length ? written : length * 2u;
    }
    return {};
}

std::vector<uint8_t> QueryRelation(LOGICAL_PROCESSOR_RELATIONSHIP relation) {
    DWORD length = 0;
    if (!GetLogicalProcessorInformationEx(relation, nullptr, &length)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
    }
    if (length == 0) return {};
    std::vector<uint8_t> buffer(length);
    if (!GetLogicalProcessorInformationEx(
            relation,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &length)) {
        return {};
    }
    buffer.resize(length);
    return buffer;
}

}  // namespace

CpuTopology QueryHostTopology() {
    const uint32_t reported = std::max<uint32_t>(1, std::thread::hardware_concurrency());

    {
        const std::vector<CoreDescriptor> cpu_set_cores = QueryCpuSetCores();
        if (!cpu_set_cores.empty()) {
            CpuTopology topology = CpuTopology::FromCores(cpu_set_cores);
            if (!topology.empty()) return topology;
        }
    }

    std::vector<uint8_t> core_buffer = QueryRelation(RelationProcessorCore);
    if (core_buffer.empty()) return FlatTopology(reported);

    struct RawCore {
        CoreDescriptor descriptor;
        std::vector<std::pair<uint32_t, uint8_t>> threads;  // (group, bit)
    };
    std::vector<RawCore> cores;
    uint8_t highest_class = 0;
    DWORD offset = 0;
    while (auto* record = NextRecord<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(core_buffer, &offset)) {
        if (record->Relationship != RelationProcessorCore) continue;
        RawCore core;
        core.descriptor.core_id = static_cast<uint32_t>(cores.size());
        core.descriptor.efficiency_class = record->Processor.EfficiencyClass;
        highest_class = std::max<uint8_t>(highest_class, static_cast<uint8_t>(record->Processor.EfficiencyClass));
        for (WORD group = 0; group < record->Processor.GroupCount; ++group) {
            const GROUP_AFFINITY& group_mask = record->Processor.GroupMask[group];
            core.descriptor.group = group_mask.Group;
            for (uint8_t bit = 0; bit < 64; ++bit) {
                if ((static_cast<uint64_t>(group_mask.Mask) >> bit) & 1ull) {
                    core.threads.emplace_back(group_mask.Group, bit);
                }
            }
        }
        if (core.threads.empty()) continue;
        core.descriptor.smt_width = static_cast<uint32_t>(core.threads.size());
        core.descriptor.thread_slots.reserve(core.threads.size());
        for (const auto& thread : core.threads) {
            core.descriptor.thread_slots.push_back(CoreThreadSlot{thread.first, thread.second});
        }
        cores.push_back(std::move(core));
    }
    if (cores.empty()) return FlatTopology(reported);

    // Two or more distinct efficiency classes mean the host mixes core kinds:
    // the highest class is the performance core, everything under it is not.
    uint8_t lowest_class = highest_class;
    for (const RawCore& core : cores) {
        lowest_class = std::min<uint8_t>(lowest_class, core.descriptor.efficiency_class);
    }
    for (RawCore& core : cores) {
        if (highest_class == lowest_class) {
            core.descriptor.core_class = CoreClass::Unknown;
        } else {
            core.descriptor.core_class = core.descriptor.efficiency_class == highest_class
                                             ? CoreClass::Performance
                                             : CoreClass::Efficiency;
        }
    }

    // The level-3 cache a core sits in is the CCD/CCX the host exposes: on a
    // Ryzen part each CCD has its own 32 MB L3, and no Windows API names the
    // CCD directly. Cores with no L3 record share CCD 0.
    std::vector<uint8_t> cache_buffer = QueryRelation(RelationCache);
    if (!cache_buffer.empty()) {
        struct L3Group {
            std::vector<std::pair<uint32_t, uint8_t>> threads;
        };
        std::vector<L3Group> groups;
        DWORD cache_offset = 0;
        while (auto* record =
                   NextRecord<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(cache_buffer, &cache_offset)) {
            if (record->Relationship != RelationCache) continue;
            if (record->Cache.Level != 3) continue;
            L3Group group;
            // A cache record carries one group affinity per processor group and
            // its GroupCount says how many; a record that reports none still
            // belongs to the first group.
            const WORD cache_groups = record->Cache.GroupCount == 0 ? 1 : record->Cache.GroupCount;
            for (WORD i = 0; i < cache_groups; ++i) {
                const GROUP_AFFINITY& cache_group = record->Cache.GroupMasks[i];
                for (uint8_t bit = 0; bit < 64; ++bit) {
                    if ((static_cast<uint64_t>(cache_group.Mask) >> bit) & 1ull) {
                        group.threads.emplace_back(cache_group.Group, bit);
                    }
                }
            }
            if (!group.threads.empty()) groups.push_back(std::move(group));
        }
        for (RawCore& core : cores) {
            const auto& first = core.threads.front();
            for (size_t group = 0; group < groups.size(); ++group) {
                const auto& threads = groups[group].threads;
                if (std::find(threads.begin(), threads.end(), first) != threads.end()) {
                    core.descriptor.ccd = static_cast<uint32_t>(group);
                    break;
                }
            }
        }
    }

    std::vector<CoreDescriptor> descriptors;
    descriptors.reserve(cores.size());
    for (const RawCore& core : cores) descriptors.push_back(core.descriptor);
    CpuTopology topology = CpuTopology::FromCores(descriptors);
    if (topology.empty()) return FlatTopology(reported);
    return topology;
}

bool ApplyAffinityMask(uint32_t group, uint64_t mask, void* thread_handle) {
    if (mask == 0) return false;
    const HANDLE handle = thread_handle != nullptr ? static_cast<HANDLE>(thread_handle) : GetCurrentThread();
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return false;
    GROUP_AFFINITY affinity{};
    affinity.Group = static_cast<WORD>(group);
    affinity.Mask = mask;
    return SetThreadGroupAffinity(handle, &affinity, nullptr) != FALSE;
}

bool ApplyThreadPlacement(const ThreadPlacement& placement, void* thread_handle) {
    if (!placement.placed) return false;
    return ApplyAffinityMask(
        placement.group, 1ull << (placement.logical_processor & 63u), thread_handle);
}

namespace {

using GetThreadSelectedCpuSetsFn = BOOL(WINAPI*)(HANDLE, PULONG, ULONG, PULONG);
using SetThreadSelectedCpuSetsFn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);

HMODULE Kernel32Module() { return GetModuleHandleW(L"kernel32.dll"); }

HANDLE CpuSetThreadHandle(void* thread_handle) {
    HANDLE handle = thread_handle != nullptr ? static_cast<HANDLE>(thread_handle)
                                             : GetCurrentThread();
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return nullptr;
    return handle;
}

bool HostQueryThreadCpuSets(void* /*context*/, void* thread_handle,
                            std::vector<uint32_t>* out_sets) {
    if (out_sets == nullptr) return false;
    out_sets->clear();
    const HMODULE kernel32 = Kernel32Module();
    if (kernel32 == nullptr) return false;
    const auto get = reinterpret_cast<GetThreadSelectedCpuSetsFn>(
        GetProcAddress(kernel32, "GetThreadSelectedCpuSets"));
    if (get == nullptr) return false;
    const HANDLE handle = CpuSetThreadHandle(thread_handle);
    if (handle == nullptr) return false;

    ULONG required = 0;
    BOOL ok = get(handle, nullptr, 0, &required);
    if (!ok && GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    if (required == 0) return true;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::vector<ULONG> buffer(required);
        ULONG written = 0;
        ok = get(handle, buffer.data(), static_cast<ULONG>(buffer.size()), &written);
        if (ok) {
            if (written > buffer.size()) return false;
            out_sets->reserve(written);
            for (ULONG i = 0; i < written; ++i) {
                out_sets->push_back(static_cast<uint32_t>(buffer[i]));
            }
            return true;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
        const ULONG next = written > required ? written : required * 2u;
        if (next <= required) return false;
        required = next;
    }
    return false;
}

bool HostSelectThreadCpuSets(void* /*context*/, void* thread_handle,
                             const std::vector<uint32_t>& cpu_sets) {
    const HMODULE kernel32 = Kernel32Module();
    if (kernel32 == nullptr) return false;
    const auto set = reinterpret_cast<SetThreadSelectedCpuSetsFn>(
        GetProcAddress(kernel32, "SetThreadSelectedCpuSets"));
    if (set == nullptr) return false;
    const HANDLE handle = CpuSetThreadHandle(thread_handle);
    if (handle == nullptr) return false;
    std::vector<ULONG> ids;
    ids.reserve(cpu_sets.size());
    for (uint32_t id : cpu_sets) ids.push_back(static_cast<ULONG>(id));
    return set(handle, ids.empty() ? nullptr : ids.data(),
               static_cast<ULONG>(ids.size())) != FALSE;
}

struct HostCpuSetIdEntry {
    uint32_t group = 0;
    uint8_t bit = 0;
    uint32_t id = 0;
};

std::vector<HostCpuSetIdEntry> QueryCpuSetIdEntries() {
    const HMODULE kernel32 = Kernel32Module();
    if (kernel32 == nullptr) return {};
    const auto query = reinterpret_cast<GetSystemCpuSetInformationFn>(
        GetProcAddress(kernel32, "GetSystemCpuSetInformation"));
    if (query == nullptr) return {};
    ULONG length = 0;
    query(nullptr, 0, &length, nullptr, 0);
    if (length == 0) return {};
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::vector<uint8_t> buffer(static_cast<size_t>(length) + sizeof(HostCpuSetRecord));
        ULONG written = 0;
        if (query(buffer.data(), static_cast<ULONG>(buffer.size()), &written, nullptr, 0)) {
            std::vector<HostCpuSetIdEntry> entries;
            ULONG offset = 0;
            while (offset + sizeof(HostCpuSetRecord) <= written &&
                   offset + sizeof(HostCpuSetRecord) <= buffer.size()) {
                const auto* record =
                    reinterpret_cast<const HostCpuSetRecord*>(buffer.data() + offset);
                if (record->size < sizeof(HostCpuSetRecord) || offset + record->size > written) {
                    break;
                }
                if (record->type == 0 && record->logical_processor_index < 64) {
                    entries.push_back(HostCpuSetIdEntry{
                        record->group, record->logical_processor_index, record->id});
                }
                offset += record->size;
            }
            return entries;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
        length = written > length ? written : length * 2u;
    }
    return {};
}

bool HostResolveProcessorCpuSet(void* /*context*/, const LogicalProcessor& processor,
                                uint32_t* out_cpu_set) {
    if (out_cpu_set == nullptr) return false;
    static std::once_flag once;
    static std::vector<HostCpuSetIdEntry> entries;
    std::call_once(once, [] { entries = QueryCpuSetIdEntries(); });
    for (const HostCpuSetIdEntry& entry : entries) {
        if (entry.group == processor.group && entry.bit == processor.bit) {
            *out_cpu_set = entry.id;
            return true;
        }
    }
    return false;
}

}  // namespace

SoftCpuSetOps HostSoftCpuSetOps() {
    SoftCpuSetOps ops;
    ops.context = nullptr;
    ops.query_thread_cpu_sets = &HostQueryThreadCpuSets;
    ops.select_thread_cpu_sets = &HostSelectThreadCpuSets;
    ops.resolve_processor_cpu_set = &HostResolveProcessorCpuSet;
    return ops;
}

#else

CpuTopology QueryHostTopology() {
    // No portable affinity API and no portable core-class query: the topology is
    // a flat list of the logical processors the runtime reports.
    const uint32_t reported = std::max<uint32_t>(1, std::thread::hardware_concurrency());
    std::vector<CoreDescriptor> cores;
    for (uint32_t i = 0; i < reported; ++i) {
        CoreDescriptor core;
        core.core_id = i;
        core.core_class = CoreClass::Unknown;
        core.smt_width = 1;
        cores.push_back(core);
    }
    return CpuTopology::FromCores(cores);
}

bool ApplyAffinityMask(uint32_t group, uint64_t mask, void* thread_handle) {
    (void)group;
    (void)mask;
    (void)thread_handle;
    return false;
}

bool ApplyThreadPlacement(const ThreadPlacement& placement, void* thread_handle) {
    (void)placement;
    (void)thread_handle;
    return false;
}

#if defined(__linux__)

pid_t LinuxThreadIdFromHandle(void* thread_handle) {
    if (thread_handle == nullptr) return 0;
    return static_cast<pid_t>(reinterpret_cast<intptr_t>(thread_handle));
}

bool HostQueryThreadCpuSets(void* /*context*/, void* thread_handle,
                            std::vector<uint32_t>* out_sets) {
    if (out_sets == nullptr) return false;
    out_sets->clear();
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(LinuxThreadIdFromHandle(thread_handle), sizeof(mask), &mask) != 0) {
        return false;
    }
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &mask)) {
            out_sets->push_back(static_cast<uint32_t>(cpu));
        }
    }
    return true;
}

bool HostSelectThreadCpuSets(void* /*context*/, void* thread_handle,
                             const std::vector<uint32_t>& cpu_sets) {
    if (cpu_sets.empty()) return false;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (uint32_t cpu : cpu_sets) {
        if (cpu >= static_cast<uint32_t>(CPU_SETSIZE)) return false;
        CPU_SET(static_cast<int>(cpu), &mask);
    }
    return sched_setaffinity(LinuxThreadIdFromHandle(thread_handle), sizeof(mask), &mask) == 0;
}

bool HostResolveProcessorCpuSet(void* /*context*/, const LogicalProcessor& processor,
                                uint32_t* out_cpu_set) {
    if (out_cpu_set == nullptr) return false;
    if (processor.index >= static_cast<uint32_t>(CPU_SETSIZE)) return false;
    *out_cpu_set = processor.index;
    return true;
}

SoftCpuSetOps HostSoftCpuSetOps() {
    SoftCpuSetOps ops;
    ops.context = nullptr;
    ops.query_thread_cpu_sets = &HostQueryThreadCpuSets;
    ops.select_thread_cpu_sets = &HostSelectThreadCpuSets;
    ops.resolve_processor_cpu_set = &HostResolveProcessorCpuSet;
    return ops;
}

#else

SoftCpuSetOps HostSoftCpuSetOps() {
    return SoftCpuSetOps{};
}

#endif

#endif

SoftCpuSetApplyResult ApplyHostSoftCpuSetPartition(
    const SoftCpuSetPartition& partition,
    SoftCpuSetGroup group,
    void* thread_handle,
    SoftCpuSetState* state) {
    return ApplySoftCpuSetPartition(partition, group, thread_handle, state,
                                    HostSoftCpuSetOps());
}

bool RestoreHostSoftCpuSetSelection(SoftCpuSetState* state, void* thread_handle) {
    return RestoreSoftCpuSetSelection(thread_handle, state, HostSoftCpuSetOps());
}

bool ApplySoftCpuSetRoleForCurrentThread(ThreadRole role, const CpuTopology& topology) {
    const SoftCpuSetPartition partition = PlanSoftCpuSetPartition(topology);
    if (!partition.complete()) return false;
    SoftCpuSetState state;
    return ApplyHostSoftCpuSetPartition(partition, SoftCpuSetGroupForRole(role), nullptr, &state)
        .applied;
}

// The process-wide state. Everything below only reads the pieces above, so the
// HLE affinity path and the runner's own thread placement share one answer.
ThreadPlacementService& ThreadPlacementService::Instance() {
    static ThreadPlacementService service;
    return service;
}

void ThreadPlacementService::SyncSharedStateLocked() const {
#if defined(_WIN32)
    SharedPlacementBlock& block = *SharedPlacementBlockForProcess();
    LockSharedPlacement(block);
    EnsureSharedPlacementInitializedLocked(block);
    const uint32_t config_generation = block.config_generation;
    const uint32_t topology_generation = block.topology_generation;
    const bool config_changed =
        !shared_state_synced_ || config_generation != synced_config_generation_;
    const bool topology_changed =
        !shared_state_synced_ || topology_generation != synced_topology_generation_;
    if (config_changed) {
        enabled_ = block.enabled != 0;
        selection_.mode = static_cast<CoreSelectionMode>(block.selection_mode);
        selection_.count = block.selection_count;
        selection_.valid = block.selection_valid != 0;
        const uint32_t count = std::min(block.selection_processor_count,
                                        kSharedPlacementMaxProcessors);
        selection_.processors.assign(block.selection_processors,
                                     block.selection_processors + count);
        reserved_cores_ = block.reserved_cores;
        reserved_valid_ = block.reserved_valid != 0;
        synced_config_generation_ = config_generation;
        topology_loaded_ = false;
    }
    remaps_ = block.remaps;
    remap_failures_ = block.remap_failures;
    if (topology_changed) {
        synced_topology_generation_ = topology_generation;
        topology_loaded_ = false;
    }
    shared_state_synced_ = true;
    UnlockSharedPlacement(block);
#endif
}

void ThreadPlacementService::Configure(bool enabled, std::string_view core_selection,
                                       std::string_view reserved_cores) {
    const CoreSelection selection = ParseCoreSelection(core_selection);
    bool reserved_valid = true;
    const uint32_t reserved = ParseReservedCoreCount(reserved_cores, &reserved_valid);
    std::lock_guard<std::mutex> lock(mu_);
    selection_ = selection;
    reserved_cores_ = reserved;
    reserved_valid_ = reserved_valid;
    // A selection of "off" overrides the switch: the operator asked the runner
    // to keep the host's own scheduling. An unreadable setting leaves the switch
    // as the caller asked and the selection at Automatic.
    enabled_ = enabled && selection.mode != CoreSelectionMode::None;
#if defined(_WIN32)
    SharedPlacementBlock& block = *SharedPlacementBlockForProcess();
    LockSharedPlacement(block);
    EnsureSharedPlacementInitializedLocked(block);
    block.enabled = enabled_ ? 1u : 0u;
    block.selection_mode = static_cast<uint32_t>(selection_.mode);
    block.selection_count = selection_.count;
    block.selection_valid = selection_.valid ? 1u : 0u;
    const uint32_t processor_count = static_cast<uint32_t>(
        std::min<size_t>(selection_.processors.size(), kSharedPlacementMaxProcessors));
    block.selection_processor_count = processor_count;
    for (uint32_t i = 0; i < processor_count; ++i) {
        block.selection_processors[i] = selection_.processors[i];
    }
    block.reserved_cores = reserved_cores_;
    block.reserved_valid = reserved_valid_ ? 1u : 0u;
    ++block.config_generation;
    if (block.config_generation == 0) {
        block.config_generation = 1;
    }
    synced_config_generation_ = block.config_generation;
    synced_topology_generation_ = block.topology_generation;
    shared_state_synced_ = true;
    UnlockSharedPlacement(block);
#endif
    // The restriction changes with the selection, so the cached topology is
    // stale even though the host's cores have not changed.
    topology_loaded_ = false;
}

bool ThreadPlacementService::enabled() const {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
    return enabled_;
}

CoreSelection ThreadPlacementService::selection() const {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
    return selection_;
}

void ThreadPlacementService::RefreshSplitLocked() const {
    const ReservedCoreSplit split = ReserveHostCores(topology_, reserved_cores_);
    guest_topology_ = split.guest;
    reserved_topology_ = split.reserved;
    topology_loaded_ = true;
}

CpuTopology ThreadPlacementService::LoadTopologyLocked() const {
    SyncSharedStateLocked();
    if (!topology_loaded_) {
#if defined(_WIN32)
        std::vector<LogicalProcessor> explicit_processors;
        const bool explicit_topology = SharedPlacementCopyExplicitTopology(&explicit_processors);
        if (explicit_topology) {
            topology_ = CpuTopology::FromProcessors(std::move(explicit_processors));
        } else {
            topology_ = ApplyCoreSelection(QueryHostTopology(), selection_);
        }
#else
        topology_ = ApplyCoreSelection(QueryHostTopology(), selection_);
#endif
        RefreshSplitLocked();
    }
    return topology_;
}

CpuTopology ThreadPlacementService::Topology() const {
    std::lock_guard<std::mutex> lock(mu_);
    return LoadTopologyLocked();
}

CpuTopology ThreadPlacementService::GuestTopology() const {
    std::lock_guard<std::mutex> lock(mu_);
    LoadTopologyLocked();
    return guest_topology_;
}

PlacementPlan ThreadPlacementService::Plan(const std::vector<ThreadRequest>& requests) const {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
    if (!enabled_) {
        PlacementPlan plan;
        for (const ThreadRequest& request : requests) {
            plan.requested += request.count;
            for (uint32_t slot = 0; slot < request.count; ++slot) {
                ThreadPlacement placement;
                placement.role = request.role;
                placement.slot = slot;
                placement.placed = false;
                plan.placements.push_back(placement);
            }
        }
        plan.notes.push_back("thread placement: off; the host schedules every thread");
        return plan;
    }
    LoadTopologyLocked();
    PlacementPolicy policy;
    for (const LogicalProcessor& processor : reserved_topology_.processors()) {
        policy.reserved_processors.push_back(processor.index);
    }
    return PlanThreadPlacement(topology_, requests, policy);
}

AffinityRemap ThreadPlacementService::Remap(uint64_t console_mask) const {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
    if (!enabled_) {
        AffinityRemap remap;
        remap.note = "thread placement: off; the console affinity mask passes through";
        return remap;
    }
    LoadTopologyLocked();
    // The guest mask is planned against the guest-visible processors only, so
    // a reserved host core can never appear in a mask a title receives.
    return RemapConsoleAffinity(guest_topology_, console_mask);
}

void ThreadPlacementService::RecordRemap(bool applied) const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
#if defined(_WIN32)
    SharedPlacementBlock& block = *SharedPlacementBlockForProcess();
    LockSharedPlacement(block);
    EnsureSharedPlacementInitializedLocked(block);
    if (applied) {
        ++block.remaps;
    } else {
        ++block.remap_failures;
    }
    remaps_ = block.remaps;
    remap_failures_ = block.remap_failures;
    UnlockSharedPlacement(block);
#else
    if (applied) {
        ++remaps_;
    } else {
        ++remap_failures_;
    }
#endif
}

uint32_t ThreadPlacementService::remaps() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
    return remaps_;
}

uint32_t ThreadPlacementService::remap_failures() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
    return remap_failures_;
}

std::string ThreadPlacementService::Summary() const {
    std::lock_guard<std::mutex> lock(mu_);
    SyncSharedStateLocked();
    if (!enabled_) {
        return Format("thread placement: off (%s)", selection_.Describe().c_str());
    }
    std::string summary = "thread placement: on; " + selection_.Describe();
    if (!selection_.valid) summary += " (the setting could not be read; using the automatic selection)";
    // Configure() invalidates the cached topology, so load it before reading
    // the reserved split or the count prints as zero on the first call.
    LoadTopologyLocked();
    if (reserved_cores_ > 0) {
        summary += Format("; %u host core(s) reserved for render and system threads",
                          reserved_topology_.physical_core_count());
    }
    if (!reserved_valid_) summary += " (the reserved-core setting could not be read; none reserved)";
    summary += "; " + LoadTopologyLocked().Describe();
    summary += Format("; %u remap(s), %u failure(s)", remaps_, remap_failures_);
    return summary;
}

void ThreadPlacementService::SetTopologyForTest(CpuTopology topology) const {
    std::lock_guard<std::mutex> lock(mu_);
    topology_ = std::move(topology);
    RefreshSplitLocked();
#if defined(_WIN32)
    SharedPlacementBlock& block = *SharedPlacementBlockForProcess();
    LockSharedPlacement(block);
    EnsureSharedPlacementInitializedLocked(block);
    block.topology_explicit = 1;
    const uint32_t count = static_cast<uint32_t>(
        std::min<size_t>(topology_.processors().size(), kSharedPlacementMaxProcessors));
    block.topology_count = count;
    for (uint32_t i = 0; i < count; ++i) {
        StoreSharedProcessor(block.topology[i], topology_.processors()[i]);
    }
    ++block.topology_generation;
    if (block.topology_generation == 0) {
        block.topology_generation = 1;
    }
    synced_config_generation_ = block.config_generation;
    synced_topology_generation_ = block.topology_generation;
    shared_state_synced_ = true;
    UnlockSharedPlacement(block);
#endif
}

size_t TaskGraphJoinWake::FindIndexLocked(uint64_t token) const {
    for (size_t i = 0; i < waiters_.size(); ++i) {
        if (waiters_[i].token == token) return i;
    }
    return static_cast<size_t>(-1);
}

TaskGraphJoinWake::~TaskGraphJoinWake() { Shutdown(); }

uint64_t TaskGraphJoinWake::RegisterWorker() {
    std::lock_guard<std::mutex> lock(mutex_);
    Waiter waiter;
    waiter.token = next_token_++;
    waiter.active = true;
    waiters_.push_back(waiter);
    return waiter.token;
}

void TaskGraphJoinWake::UnregisterWorker(uint64_t token) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t index = FindIndexLocked(token);
        if (index == static_cast<size_t>(-1)) return;
        Waiter& waiter = waiters_[index];
        if (waiter.sleeping) {
            waiter.sleeping = false;
            if (sleeping_ > 0) --sleeping_;
            notify = true;
        }
        waiter.active = false;
        ++waiter.wake_seq;
        waiter.wake_by_nudge = false;
    }
    if (notify) cv_.notify_all();
}

bool TaskGraphJoinWake::WaitForWork(uint64_t token, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    const size_t index = FindIndexLocked(token);
    if (index == static_cast<size_t>(-1)) return false;
    if (!waiters_[index].active || stopping_) return false;
    ++worker_waits_;
    if (work_credit_ > 0) {
        --work_credit_;
        return true;
    }
    waiters_[index].sleeping = true;
    ++sleeping_;
    const uint64_t seq = waiters_[index].wake_seq;
    const bool woke = cv_.wait_for(lock, timeout, [&]() {
        const size_t current = FindIndexLocked(token);
        if (current == static_cast<size_t>(-1)) return true;
        const Waiter& waiter = waiters_[current];
        return !waiter.active || waiter.wake_seq != seq || stopping_;
    });
    const size_t current = FindIndexLocked(token);
    if (current == static_cast<size_t>(-1)) {
        if (sleeping_ > 0) --sleeping_;
        return false;
    }
    Waiter& waiter = waiters_[current];
    if (waiter.sleeping) {
        waiter.sleeping = false;
        if (sleeping_ > 0) --sleeping_;
    }
    if (!waiter.active || stopping_) return false;
    if (woke && waiter.wake_seq != seq) {
        const bool by_nudge = waiter.wake_by_nudge;
        waiter.wake_by_nudge = false;
        if (by_nudge) {
            ++workers_woken_;
            return true;
        }
        if (work_credit_ > 0) --work_credit_;
        return true;
    }
    ++timeouts_;
    return false;
}

void TaskGraphJoinWake::SignalWork(uint32_t count) {
    if (count == 0) return;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++work_signals_;
        work_credit_ += count;
        uint32_t woken = 0;
        for (Waiter& waiter : waiters_) {
            if (woken >= count) break;
            if (!waiter.active || !waiter.sleeping) continue;
            ++waiter.wake_seq;
            waiter.wake_by_nudge = false;
            ++woken;
            notify = true;
        }
    }
    if (notify) cv_.notify_all();
}

bool TaskGraphJoinWake::NoteJoinWaitLocked(uint32_t unfinished_tasks) {
    if (unfinished_tasks == 0) return false;
    ++join_waits_;
    uint32_t woken = 0;
    for (Waiter& waiter : waiters_) {
        if (!waiter.active || !waiter.sleeping) continue;
        ++waiter.wake_seq;
        waiter.wake_by_nudge = true;
        ++woken;
    }
    if (woken == 0) return false;
    ++nudges_;
    return true;
}

bool TaskGraphJoinWake::NoteJoinWait(uint32_t unfinished_tasks) {
    bool notify = false;
    bool nudged = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nudged = NoteJoinWaitLocked(unfinished_tasks);
        notify = nudged;
    }
    if (notify) cv_.notify_all();
    return nudged;
}

bool TaskGraphJoinWake::NoteJoinWait() {
    return NoteJoinWait(unfinished_.load(std::memory_order_acquire));
}

void TaskGraphJoinWake::SetUnfinishedTasks(uint32_t count) noexcept {
    unfinished_.store(count, std::memory_order_release);
}

void TaskGraphJoinWake::AddUnfinishedTasks(uint32_t count) noexcept {
    unfinished_.fetch_add(count, std::memory_order_acq_rel);
}

void TaskGraphJoinWake::CompleteTask() noexcept {
    uint32_t current = unfinished_.load(std::memory_order_acquire);
    while (current != 0 &&
           !unfinished_.compare_exchange_weak(current, current - 1,
                                              std::memory_order_acq_rel)) {
    }
}

uint32_t TaskGraphJoinWake::unfinished_tasks() const noexcept {
    return unfinished_.load(std::memory_order_acquire);
}

uint32_t TaskGraphJoinWake::sleeping_workers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sleeping_;
}

TaskGraphJoinWakeStats TaskGraphJoinWake::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    TaskGraphJoinWakeStats stats;
    stats.join_waits = join_waits_;
    stats.nudges = nudges_;
    stats.workers_woken = workers_woken_;
    stats.work_signals = work_signals_;
    stats.worker_waits = worker_waits_;
    stats.timeouts = timeouts_;
    stats.sleeping_workers = sleeping_;
    stats.unfinished_tasks = unfinished_.load(std::memory_order_acquire);
    return stats;
}

std::string TaskGraphJoinWake::Summary() const {
    const TaskGraphJoinWakeStats stats = Stats();
    return Format(
        "task-graph join-wake: waits=%llu nudges=%llu woken=%llu signals=%llu sleeping=%u unfinished=%u",
        static_cast<unsigned long long>(stats.join_waits),
        static_cast<unsigned long long>(stats.nudges),
        static_cast<unsigned long long>(stats.workers_woken),
        static_cast<unsigned long long>(stats.work_signals), stats.sleeping_workers,
        stats.unfinished_tasks);
}

void TaskGraphJoinWake::Shutdown() {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        for (Waiter& waiter : waiters_) {
            if (!waiter.sleeping) continue;
            waiter.sleeping = false;
            ++waiter.wake_seq;
            waiter.wake_by_nudge = false;
            notify = true;
        }
        sleeping_ = 0;
    }
    if (notify) cv_.notify_all();
}

bool ReadThreadPlacementSharedViewForTest(ThreadPlacementSharedView* out) {
    if (out == nullptr) {
        return false;
    }
    *out = ThreadPlacementSharedView{};
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallThreadPlacement-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedPlacementBlock), name.c_str());
    if (mapping == nullptr) {
        return false;
    }
    void* viewed = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedPlacementBlock));
    if (viewed == nullptr) {
        CloseHandle(mapping);
        return false;
    }
    SharedPlacementBlock& block = *static_cast<SharedPlacementBlock*>(viewed);
    LockSharedPlacement(block);
    out->initialized = block.initialized != 0;
    out->enabled = block.enabled != 0;
    out->selection_mode = block.selection_mode;
    out->selection_count = block.selection_count;
    out->reserved_cores = block.reserved_cores;
    out->remaps = block.remaps;
    out->remap_failures = block.remap_failures;
    UnlockSharedPlacement(block);
    UnmapViewOfFile(viewed);
    CloseHandle(mapping);
    return out->initialized;
#else
    return false;
#endif
}

}  // namespace blackwall
