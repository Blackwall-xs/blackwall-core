// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/core/thread_priority.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>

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

bool LargestFirst(const TranslationUnit& a, const TranslationUnit& b) {
    // Equal sizes keep submission order: a stable sort gives a deterministic
    // queue independent of the order units were submitted in.
    return a.bytes > b.bytes;
}

bool ApplyThreadPriority(PriorityMode mode, ThreadRole role) noexcept {
#if defined(_WIN32)
    if (mode != PriorityMode::Demand) return false;

    // Audio keeps NORMAL: its mixer timer is what this whole change protects,
    // and the timer-resolution guard already keeps its period at 1 ms.
    // Render and RHI stay at NORMAL: they own the frame the workers serve.
    // Everything else yields to them.
    int priority;
    switch (role) {
        case ThreadRole::Render:
        case ThreadRole::Rhi:
        case ThreadRole::Audio:
            priority = THREAD_PRIORITY_NORMAL;
            break;
        case ThreadRole::JobWorker:
        case ThreadRole::AsyncIo:
        case ThreadRole::Background:
        default:
            priority = THREAD_PRIORITY_BELOW_NORMAL;
            break;
    }

    const BOOL ok = SetThreadPriority(GetCurrentThread(), priority) != FALSE;
    if (ok != FALSE && priority > kThreadPriorityNormal) {
        // A thread this function raised above normal is never lowered by the
        // title priority ceiling: the runner put it there on purpose.
        MarkCurrentThreadRaisedByRunner();
    }
    return ok != FALSE;
#else
    (void)mode;
    (void)role;
    return false;
#endif
}

uint32_t DemandWorkerCount(uint32_t p_core_count, uint32_t max_workers) {
    if (max_workers == 0) return 1u;
    const uint32_t workers = p_core_count == 0 ? 1u : p_core_count;
    return std::min(workers, max_workers);
}

uint32_t DemandWorkerCount(uint32_t max_workers) {
    // One worker per performance core the host reports. When placement is off
    // the service reports no topology, so this answers one worker: a pool of
    // one is still a pool, and a title that turns demand on without placement
    // still gets the priority demotion.
    return DemandWorkerCount(0, max_workers);
}

std::string PrioritySummary(PriorityMode mode, WorkerScaling scaling,
                            uint32_t worker_count, uint32_t p_core_count) {
    const char* mode_name = mode == PriorityMode::Demand ? "demand" : "default";
    const char* scaling_name = scaling == WorkerScaling::PerformanceCore ? "P-core" : "logical";
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
                  "thread priority: %s, %u worker(s) on %s scaling, %u P core(s)",
                  mode_name, worker_count, scaling_name, p_core_count);
    return std::string(buffer);
}

PriorityMode PriorityDemandFromEnvironment() {
#if defined(_WIN32)
    const char* value = std::getenv("BLACKWALL_THREAD_PRIORITY");
    if (value != nullptr && std::strcmp(value, "demand") == 0) {
        return PriorityMode::Demand;
    }
#endif
    return PriorityMode::Default;
}

// ---------------------------------------------------------------------------
// Issue #1205: the title thread priority ceiling
// ---------------------------------------------------------------------------

namespace {

std::string LowerAsciiPriorityText(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

constexpr size_t kThreadPriorityRegistryCapacity = 256;
std::atomic<uint32_t> g_runner_raised_threads[kThreadPriorityRegistryCapacity] = {};
std::atomic<uint32_t> g_recording_threads[kThreadPriorityRegistryCapacity] = {};
std::atomic<uint64_t> g_title_priority_considered{0};
std::atomic<uint64_t> g_title_priority_clamped{0};
std::atomic<uint64_t> g_title_priority_unchanged{0};
std::atomic<uint64_t> g_title_priority_exempt_runner{0};
std::atomic<uint64_t> g_title_priority_exempt_recording{0};
std::atomic<uint64_t> g_title_priority_failed{0};

void NoteThreadInRegistry(std::atomic<uint32_t>* registry, uint32_t thread_id) noexcept {
    if (thread_id == 0) return;
    for (size_t i = 0; i < kThreadPriorityRegistryCapacity; ++i) {
        uint32_t current = registry[i].load(std::memory_order_relaxed);
        if (current == thread_id) return;
        if (current == 0) {
            uint32_t expected = 0;
            if (registry[i].compare_exchange_strong(expected, thread_id,
                                                     std::memory_order_relaxed)) {
                return;
            }
            if (expected == thread_id) return;
        }
    }
}

bool ThreadInRegistry(const std::atomic<uint32_t>* registry, uint32_t thread_id) noexcept {
    if (thread_id == 0) return false;
    for (size_t i = 0; i < kThreadPriorityRegistryCapacity; ++i) {
        if (registry[i].load(std::memory_order_relaxed) == thread_id) return true;
    }
    return false;
}

bool CurrentThreadDescriptionMarksRecording() noexcept {
#if defined(_WIN32)
    using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 == nullptr) return false;
    const auto get_description = reinterpret_cast<GetThreadDescriptionFn>(
        GetProcAddress(kernel32, "GetThreadDescription"));
    if (get_description == nullptr) return false;
    PWSTR description = nullptr;
    if (FAILED(get_description(GetCurrentThread(), &description)) || description == nullptr) {
        return false;
    }
    bool recording = false;
    // The description is a bounded host string; scan it for the record marker
    // without allocating in the loader-lock attach path.
    size_t consecutive = 0;
    const wchar_t* marker = L"record";
    for (const wchar_t* p = description; *p != L'\0'; ++p) {
        const wchar_t lowered = static_cast<wchar_t>(towlower(*p));
        if (lowered == marker[consecutive]) {
            ++consecutive;
            if (consecutive == 6) {
                recording = true;
                break;
            }
        } else {
            consecutive = lowered == marker[0] ? 1u : 0u;
        }
    }
    LocalFree(description);
    return recording;
#else
    return false;
#endif
}

}  // namespace

const char* HostPriorityClassName(HostPriorityClass host_class) noexcept {
    switch (host_class) {
        case HostPriorityClass::Small: return "small";
        case HostPriorityClass::Hybrid: return "hybrid";
        case HostPriorityClass::LargeUniform: return "large-uniform";
    }
    return "large-uniform";
}

HostPriorityClass ClassifyHostPriorityClass(uint32_t logical_processors,
                                            uint32_t distinct_efficiency_classes) noexcept {
    if (distinct_efficiency_classes >= kHybridHostMinEfficiencyClasses) {
        return HostPriorityClass::Hybrid;
    }
    if (logical_processors != 0 && logical_processors <= kSmallHostMaxLogicalProcessors) {
        return HostPriorityClass::Small;
    }
    return HostPriorityClass::LargeUniform;
}

int PriorityCeilingForHostClass(HostPriorityClass host_class) noexcept {
    return HostClassClampsTitlePriority(host_class) ? kThreadPriorityNormal
                                                    : kThreadPriorityTimeCritical;
}

bool HostClassClampsTitlePriority(HostPriorityClass host_class) noexcept {
    return host_class == HostPriorityClass::Small || host_class == HostPriorityClass::Hybrid;
}

HostPriorityProfile ClassifyHostPriorityProfile(uint32_t logical_processors,
                                                uint32_t distinct_efficiency_classes) noexcept {
    HostPriorityProfile profile;
    profile.logical_processors = logical_processors;
    profile.distinct_efficiency_classes = distinct_efficiency_classes;
    profile.host_class = ClassifyHostPriorityClass(logical_processors, distinct_efficiency_classes);
    return profile;
}

HostPriorityProfile QueryHostPriorityProfile() {
    static const HostPriorityProfile profile = [] {
        const CpuTopology topology = QueryHostTopology();
        return ClassifyHostPriorityProfile(
            static_cast<uint32_t>(topology.processors().size()),
            topology.distinct_efficiency_classes());
    }();
    return profile;
}

const char* ThreadPriorityCeilingModeName(ThreadPriorityCeilingMode mode) noexcept {
    switch (mode) {
        case ThreadPriorityCeilingMode::On: return "on";
        case ThreadPriorityCeilingMode::Off: return "off";
        case ThreadPriorityCeilingMode::Auto: return "auto";
    }
    return "auto";
}

ThreadPriorityCeilingMode ThreadPriorityCeilingModeFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return ThreadPriorityCeilingMode::Auto;
    const std::string text = LowerAsciiPriorityText(value);
    if (text == "on" || text == "1" || text == "true" || text == "yes") {
        return ThreadPriorityCeilingMode::On;
    }
    if (text == "off" || text == "0" || text == "false" || text == "no") {
        return ThreadPriorityCeilingMode::Off;
    }
    return ThreadPriorityCeilingMode::Auto;
}

ThreadPriorityCeilingMode ThreadPriorityCeilingModeFromEnvironment() {
    const std::string name(kThreadPriorityCeilingEnvVar);
    return ThreadPriorityCeilingModeFromValue(std::getenv(name.c_str()));
}

PriorityCeiling DerivePriorityCeiling(ThreadPriorityCeilingMode mode,
                                      const HostPriorityProfile& host) noexcept {
    PriorityCeiling ceiling;
    ceiling.mode = mode;
    ceiling.host_class = host.host_class;
    if (mode == ThreadPriorityCeilingMode::Off) {
        ceiling.clamps = false;
        ceiling.ceiling = kThreadPriorityTimeCritical;
        return ceiling;
    }
    if (mode == ThreadPriorityCeilingMode::On) {
        ceiling.clamps = true;
        ceiling.ceiling = kThreadPriorityNormal;
        return ceiling;
    }
    ceiling.clamps = HostClassClampsTitlePriority(host.host_class);
    ceiling.ceiling = ceiling.clamps ? kThreadPriorityNormal : kThreadPriorityTimeCritical;
    return ceiling;
}

int ClampPriorityToCeiling(int priority, int ceiling) noexcept {
    return priority > ceiling ? ceiling : priority;
}

TitleThreadPriorityClampDecision DecideTitleThreadPriorityClamp(
    int current_priority, const PriorityCeiling& ceiling, bool runner_raised,
    bool recording_thread) noexcept {
    TitleThreadPriorityClampDecision decision;
    decision.before = current_priority;
    decision.after = current_priority;
    if (runner_raised) {
        decision.exempt_runner_raised = true;
        return decision;
    }
    if (recording_thread) {
        decision.exempt_recording = true;
        return decision;
    }
    if (!ceiling.clamps || current_priority <= ceiling.ceiling) {
        return decision;
    }
    decision.clamp = true;
    decision.after = ClampPriorityToCeiling(current_priority, ceiling.ceiling);
    return decision;
}

std::string FormatTitleThreadPriorityClampLine(
    uint32_t thread_id, const PriorityCeiling& ceiling,
    const TitleThreadPriorityClampDecision& decision) {
    char line[192] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][title-priority] clamp thread=%u class=%s mode=%s "
                  "from=%d to=%d ceiling=%d",
                  thread_id, HostPriorityClassName(ceiling.host_class),
                  ThreadPriorityCeilingModeName(ceiling.mode), decision.before,
                  decision.after, ceiling.ceiling);
    return std::string(line);
}

TitleThreadPriorityClampStats TitleThreadPriorityClampStatsSnapshot() noexcept {
    TitleThreadPriorityClampStats stats;
    stats.considered = g_title_priority_considered.load(std::memory_order_relaxed);
    stats.clamped = g_title_priority_clamped.load(std::memory_order_relaxed);
    stats.unchanged = g_title_priority_unchanged.load(std::memory_order_relaxed);
    stats.exempt_runner_raised =
        g_title_priority_exempt_runner.load(std::memory_order_relaxed);
    stats.exempt_recording =
        g_title_priority_exempt_recording.load(std::memory_order_relaxed);
    stats.failed = g_title_priority_failed.load(std::memory_order_relaxed);
    return stats;
}

void ResetTitleThreadPriorityClampStatsForTest() noexcept {
    g_title_priority_considered.store(0, std::memory_order_relaxed);
    g_title_priority_clamped.store(0, std::memory_order_relaxed);
    g_title_priority_unchanged.store(0, std::memory_order_relaxed);
    g_title_priority_exempt_runner.store(0, std::memory_order_relaxed);
    g_title_priority_exempt_recording.store(0, std::memory_order_relaxed);
    g_title_priority_failed.store(0, std::memory_order_relaxed);
}

void NoteRunnerRaisedThread(uint32_t thread_id) noexcept {
    NoteThreadInRegistry(g_runner_raised_threads, thread_id);
}

void MarkCurrentThreadRaisedByRunner() noexcept {
    NoteRunnerRaisedThread(CurrentThreadIdForPriorityCeiling());
}

bool ThreadPriorityRaisedByRunner(uint32_t thread_id) noexcept {
    return ThreadInRegistry(g_runner_raised_threads, thread_id);
}

void NoteRecordingThread(uint32_t thread_id) noexcept {
    NoteThreadInRegistry(g_recording_threads, thread_id);
}

void MarkCurrentThreadAsRecording() noexcept {
    NoteRecordingThread(CurrentThreadIdForPriorityCeiling());
}

bool ThreadPriorityIsRecording(uint32_t thread_id) noexcept {
    return ThreadInRegistry(g_recording_threads, thread_id) ||
           CurrentThreadDescriptionMarksRecording();
}

bool ThreadNameMarksRecording(const char* name) noexcept {
    if (name == nullptr || name[0] == '\0') return false;
    const std::string text = LowerAsciiPriorityText(name);
    return text.find("record") != std::string::npos ||
           text.find("capture") != std::string::npos;
}

bool QueryCurrentThreadPriority(int* out_priority) noexcept {
#if defined(_WIN32)
    if (out_priority == nullptr) return false;
    const int priority = GetThreadPriority(GetCurrentThread());
    if (priority == THREAD_PRIORITY_ERROR_RETURN) return false;
    *out_priority = priority;
    return true;
#else
    (void)out_priority;
    return false;
#endif
}

bool SetCurrentThreadPriority(int priority) noexcept {
#if defined(_WIN32)
    return SetThreadPriority(GetCurrentThread(), priority) != FALSE;
#else
    (void)priority;
    return false;
#endif
}

uint32_t CurrentThreadIdForPriorityCeiling() noexcept {
#if defined(_WIN32)
    return static_cast<uint32_t>(GetCurrentThreadId());
#else
    return static_cast<uint32_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
}

bool ApplyTitleThreadPriorityCeilingToCurrentThread() {
    const ThreadPriorityCeilingMode mode = ThreadPriorityCeilingModeFromEnvironment();
    if (mode == ThreadPriorityCeilingMode::Off) {
        return true;
    }
    const PriorityCeiling ceiling = DerivePriorityCeiling(mode, QueryHostPriorityProfile());
    int current = 0;
    if (!QueryCurrentThreadPriority(&current)) {
        g_title_priority_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_title_priority_considered.fetch_add(1, std::memory_order_relaxed);
    const uint32_t thread_id = CurrentThreadIdForPriorityCeiling();
    const bool runner_raised = ThreadPriorityRaisedByRunner(thread_id);
    const bool recording = ThreadPriorityIsRecording(thread_id);
    const TitleThreadPriorityClampDecision decision =
        DecideTitleThreadPriorityClamp(current, ceiling, runner_raised, recording);
    if (decision.exempt_runner_raised) {
        g_title_priority_exempt_runner.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (decision.exempt_recording) {
        g_title_priority_exempt_recording.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (!decision.clamp) {
        g_title_priority_unchanged.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (!SetCurrentThreadPriority(decision.after)) {
        g_title_priority_failed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_title_priority_clamped.fetch_add(1, std::memory_order_relaxed);
    const std::string line = FormatTitleThreadPriorityClampLine(thread_id, ceiling, decision);
    std::fprintf(stderr, "%s\n", line.c_str());
    std::fflush(stderr);
    return true;
}

}  // namespace blackwall
