// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/frame_stall_watchdog.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>

#include "blackwall/runtime/av_trace.h"
#include "blackwall/runtime/thread_dump.h"
#include "blackwall/runtime/virtual_drive.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall::runtime {

namespace {

constexpr size_t kWaitNoteChars = 32;

// A plain decimal in [0, max]; empty, non-decimal or negative is not a value.
bool ParseU32(const char* text, uint32_t max_value, uint32_t* out) {
    if (out == nullptr) return false;
    *out = 0;
    if (text == nullptr || text[0] == '\0') return false;
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') return false;
    *out = value > max_value ? max_value : static_cast<uint32_t>(value);
    return true;
}

uint32_t StallMsFromValue(const char* text) {
    uint32_t value = 0;
    if (!ParseU32(text, kMaxFrameStallMs, &value)) return kDefaultFrameStallMs;
    return value;
}

uint32_t GraceMsFromValue(const char* text) {
    uint32_t value = 0;
    if (!ParseU32(text, kMaxFrameStallGraceMs, &value)) return kDefaultFrameStallGraceMs;
    return value;
}

uint32_t PollMsFromValue(const char* text) {
    uint32_t value = 0;
    if (!ParseU32(text, 1000, &value) || value == 0) return kDefaultFrameStallPollMs;
    return value;
}

#if defined(_WIN32)
uint32_t CurrentThreadId32() {
    const DWORD id = GetCurrentThreadId();
    return id == 0 ? 1u : static_cast<uint32_t>(id);
}
#else
uint32_t CurrentThreadId32() {
    const size_t hashed = std::hash<std::thread::id>{}(std::this_thread::get_id());
    const uint32_t id = static_cast<uint32_t>(hashed) | 1u;
    return id;
}
#endif

// One wait slot. `thread_id` 0 means free. `seq` is a per-slot seqlock: the
// owner bumps it to an odd value before the fields and the note are written
// and to the next even value after, and a snapshot copies only a slot whose
// `seq` was even and unchanged across the copy, so a note is never read torn.
// `ready` is published last, after the fields and the closing `seq` bump.
struct SharedWaitSlot {
    std::atomic<uint32_t> thread_id;
    std::atomic<uint32_t> ready;
    std::atomic<uint32_t> seq;
    std::atomic<uint32_t> kind;
    std::atomic<uint64_t> key;
    std::atomic<int64_t> started_ms;
    char note[kWaitNoteChars];
};

// The counters and wait table every module of the process maps. Lock-free:
// the producers run on the hot frame and compile paths.
struct SharedFrameStallState {
    std::atomic<uint32_t> armed;
    std::atomic<uint64_t> presented;
    std::atomic<uint32_t> compiles_in_flight;
    SharedWaitSlot slots[kMaxFrameStallWaitSlots];
};

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "the shared frame-stall page needs lock-free 64-bit atomics");

void ClearSlot(SharedWaitSlot& slot) {
    slot.ready.store(0, std::memory_order_relaxed);
    slot.thread_id.store(0, std::memory_order_relaxed);
    slot.seq.store(0, std::memory_order_relaxed);
    slot.kind.store(0, std::memory_order_relaxed);
    slot.key.store(0, std::memory_order_relaxed);
    slot.started_ms.store(0, std::memory_order_relaxed);
    slot.note[0] = '\0';
}

void ClearPage(SharedFrameStallState& page) {
    page.armed.store(0, std::memory_order_relaxed);
    page.presented.store(0, std::memory_order_relaxed);
    page.compiles_in_flight.store(0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < kMaxFrameStallWaitSlots; ++i) ClearSlot(page.slots[i]);
}

#if defined(_WIN32)

SharedFrameStallState* SharedPage() {
    static SharedFrameStallState* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallFrameStall-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedFrameStallState), name.c_str());
        void* view = nullptr;
        if (mapping != nullptr && mapping != INVALID_HANDLE_VALUE) {
            view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                 sizeof(SharedFrameStallState));
        }
        // The mapping handle stays open for the life of the process so every
        // module that maps the same named section reaches the same memory.
        if (view != nullptr) {
            page = static_cast<SharedFrameStallState*>(view);
        }
    });
    static SharedFrameStallState local{};
    return page != nullptr ? page : &local;
}

#else

SharedFrameStallState* SharedPage() {
    static SharedFrameStallState local{};
    return &local;
}

#endif

// The per-module armed cache: -1 undecided, 0 off, 1 on. It is the source of
// truth for this module's hot-path hooks: the environment is read once and the
// shared page is not mapped while the switch is off. A test override wins over
// the cache and also mirrors its value into the page's `armed` word, which is
// kept for diagnostics and read by no hook.
std::atomic<int> g_test_armed{-1};
std::atomic<int> g_armed_cache{-1};

bool EnvironmentArmed() {
    return StallMsFromValue(std::getenv(kFrameStallSwitchName)) > 0;
}

void CopyNote(char (&dst)[kWaitNoteChars], const char* src) {
    dst[0] = '\0';
    if (src == nullptr) return;
    size_t i = 0;
    for (; i + 1 < kWaitNoteChars && src[i] != '\0'; ++i) dst[i] = src[i];
    dst[i] = '\0';
}

std::string SlotNote(const char* note) {
    char buffer[kWaitNoteChars];
    std::memcpy(buffer, note, sizeof(buffer));
    buffer[kWaitNoteChars - 1] = '\0';
    return std::string(buffer);
}

void DefaultReportSink(const std::string& text, const std::string& report_path) {
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
    if (report_path.empty()) return;
    std::ofstream out(report_path, std::ios::binary | std::ios::trunc);
    if (out) {
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (out.good()) return;
    }
    std::fprintf(stderr, "[Blackwall][frame-stall] report file write failed\n");
    std::fflush(stderr);
}

}  // namespace

const char* StallWaitKindName(StallWaitKind kind) noexcept {
    switch (kind) {
        case StallWaitKind::None: return "none";
        case StallWaitKind::FenceWait: return "fence-wait";
        case StallWaitKind::CompilePoolWait: return "pipeline-pool-wait";
        case StallWaitKind::CompileGateWait: return "compile-gate-wait";
        case StallWaitKind::PresentWait: return "present-wait";
        case StallWaitKind::CommandQueueWait: return "command-queue-wait";
        case StallWaitKind::GuestCall: return "guest-call";
    }
    return "none";
}

bool StallWaitKindFromName(const std::string& name, StallWaitKind* out) noexcept {
    if (out == nullptr) return false;
    const StallWaitKind kinds[] = {
        StallWaitKind::None,         StallWaitKind::FenceWait,
        StallWaitKind::CompilePoolWait, StallWaitKind::CompileGateWait,
        StallWaitKind::PresentWait,  StallWaitKind::CommandQueueWait,
        StallWaitKind::GuestCall,
    };
    for (StallWaitKind kind : kinds) {
        if (name == StallWaitKindName(kind)) {
            *out = kind;
            return true;
        }
    }
    return false;
}

FrameStallConfig FrameStallConfigFromValues(const char* stall_ms, const char* grace_ms,
                                            const char* report_path, const char* poll_ms) {
    FrameStallConfig config;
    config.stall_ms = StallMsFromValue(stall_ms);
    config.grace_ms = GraceMsFromValue(grace_ms);
    config.poll_ms = PollMsFromValue(poll_ms);
    config.report_path = report_path != nullptr ? report_path : "";
    return config;
}

FrameStallConfig FrameStallConfigFromEnvironment() {
    return FrameStallConfigFromValues(std::getenv(kFrameStallSwitchName),
                                      std::getenv(kFrameStallGraceSwitchName),
                                      std::getenv(kFrameStallReportSwitchName));
}

bool FrameStallWantedByEnvironment() {
    return EnvironmentArmed();
}

int64_t FrameStallSteadyNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool FrameStallStateArmed() {
    const int override_value = g_test_armed.load(std::memory_order_acquire);
    if (override_value >= 0) return override_value != 0;
    int state = g_armed_cache.load(std::memory_order_acquire);
    if (state < 0) {
        state = EnvironmentArmed() ? 1 : 0;
        g_armed_cache.store(state, std::memory_order_release);
    }
    return state != 0;
}

void FrameStallStateSetArmedForTest(bool armed) {
    g_test_armed.store(armed ? 1 : 0, std::memory_order_release);
    g_armed_cache.store(armed ? 1 : 0, std::memory_order_release);
    SharedFrameStallState* page = SharedPage();
    page->armed.store(armed ? 1 : 0, std::memory_order_release);
}

void FrameStallStateResetForTest() {
    g_test_armed.store(-1, std::memory_order_release);
    g_armed_cache.store(-1, std::memory_order_release);
    ClearPage(*SharedPage());
}

void FrameStallNotePresented() {
    if (!FrameStallStateArmed()) return;
    SharedFrameStallState& page = *SharedPage();
    page.presented.fetch_add(1, std::memory_order_relaxed);
}

uint64_t FrameStallPresentedCount() {
    SharedFrameStallState& page = *SharedPage();
    return page.presented.load(std::memory_order_relaxed);
}

void FrameStallNoteCompileInFlight(int delta) noexcept {
    if (delta == 0 || !FrameStallStateArmed()) return;
    SharedFrameStallState& page = *SharedPage();
    if (delta > 0) {
        page.compiles_in_flight.fetch_add(static_cast<uint32_t>(delta), std::memory_order_relaxed);
        return;
    }
    uint32_t current = page.compiles_in_flight.load(std::memory_order_relaxed);
    const uint32_t decrement = static_cast<uint32_t>(-delta);
    while (current != 0) {
        const uint32_t next = current > decrement ? current - decrement : 0;
        if (page.compiles_in_flight.compare_exchange_weak(current, next,
                                                          std::memory_order_relaxed)) {
            break;
        }
    }
}

uint32_t FrameStallCompilesInFlight() {
    SharedFrameStallState& page = *SharedPage();
    return page.compiles_in_flight.load(std::memory_order_relaxed);
}

BootFrameCounts FrameStallExitFrameCounts() noexcept {
    BootFrameCounts counts;
    counts.presented = FrameStallPresentedCount();
    return counts;
}

uint32_t FrameStallWaitEnter(StallWaitKind kind, uint64_t key, const char* note,
                             int64_t started_ms) {
    if (!FrameStallStateArmed()) return kInvalidFrameStallWaitSlot;
    SharedFrameStallState& page = *SharedPage();
    const uint32_t tid = CurrentThreadId32();
    for (uint32_t i = 0; i < kMaxFrameStallWaitSlots; ++i) {
        SharedWaitSlot& slot = page.slots[i];
        uint32_t expected = 0;
        if (slot.thread_id.load(std::memory_order_relaxed) != 0) continue;
        if (!slot.thread_id.compare_exchange_strong(expected, tid,
                                                    std::memory_order_acq_rel)) {
            continue;
        }
        slot.ready.store(0, std::memory_order_relaxed);
        slot.seq.fetch_add(1, std::memory_order_release);  // odd: write in progress
        slot.kind.store(static_cast<uint32_t>(kind), std::memory_order_relaxed);
        slot.key.store(key, std::memory_order_relaxed);
        slot.started_ms.store(started_ms, std::memory_order_relaxed);
        CopyNote(slot.note, note);
        slot.seq.fetch_add(1, std::memory_order_release);  // even: stable
        slot.ready.store(1, std::memory_order_release);
        return i;
    }
    return kInvalidFrameStallWaitSlot;
}

uint32_t FrameStallWaitEnter(StallWaitKind kind, uint64_t key, const char* note) {
    return FrameStallWaitEnter(kind, key, note, FrameStallSteadyNowMs());
}

void FrameStallWaitLeave(uint32_t slot) noexcept {
    if (slot >= kMaxFrameStallWaitSlots) return;
    if (!FrameStallStateArmed()) return;
    SharedFrameStallState& page = *SharedPage();
    SharedWaitSlot& entry = page.slots[slot];
    entry.ready.store(0, std::memory_order_release);
    entry.thread_id.store(0, std::memory_order_release);
}

std::vector<FrameStallWaitEntry> FrameStallSnapshotWaitSlots() {
    std::vector<FrameStallWaitEntry> out;
    SharedFrameStallState& page = *SharedPage();
    for (uint32_t i = 0; i < kMaxFrameStallWaitSlots; ++i) {
        const SharedWaitSlot& slot = page.slots[i];
        if (slot.ready.load(std::memory_order_acquire) == 0) continue;
        // Copy only a stable slot: seq even and unchanged across the copy. A
        // slot being written or released is skipped, never read torn.
        const uint32_t seq = slot.seq.load(std::memory_order_acquire);
        if (seq == 0 || (seq & 1u) != 0) continue;
        const uint32_t tid = slot.thread_id.load(std::memory_order_relaxed);
        if (tid == 0) continue;
        FrameStallWaitEntry entry;
        entry.slot = i;
        entry.thread_id = tid;
        entry.kind = static_cast<StallWaitKind>(slot.kind.load(std::memory_order_relaxed));
        entry.key = slot.key.load(std::memory_order_relaxed);
        entry.started_ms = slot.started_ms.load(std::memory_order_relaxed);
        entry.note = SlotNote(slot.note);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) != seq) continue;
        if (slot.ready.load(std::memory_order_relaxed) == 0) continue;
        out.push_back(std::move(entry));
    }
    return out;
}

std::string FormatFrameStallReport(const FrameStallReportInputs& inputs) {
    std::string out;
    char line[512];
    int written = std::snprintf(
        line, sizeof(line),
        "[Blackwall][frame-stall] FRAME STALL: no frame presented for %lld ms "
        "(threshold %u ms, grace %u ms)\n",
        static_cast<long long>(inputs.elapsed_since_last_present_ms), inputs.stall_ms,
        inputs.grace_ms);
    if (written > 0) out.append(line, static_cast<size_t>(written));

    written = std::snprintf(
        line, sizeof(line),
        "[Blackwall][frame-stall] frames_presented=%llu elapsed_since_last_present_ms=%lld "
        "last_present_at_ms=%lld started_at_ms=%lld now_ms=%lld\n",
        static_cast<unsigned long long>(inputs.frames_presented),
        static_cast<long long>(inputs.elapsed_since_last_present_ms),
        static_cast<long long>(inputs.last_present_ms),
        static_cast<long long>(inputs.started_ms), static_cast<long long>(inputs.now_ms));
    if (written > 0) out.append(line, static_cast<size_t>(written));

    written = std::snprintf(line, sizeof(line),
                            "[Blackwall][frame-stall] pipeline_compiles_in_flight=%u\n",
                            inputs.compiles_in_flight);
    if (written > 0) out.append(line, static_cast<size_t>(written));

    written = std::snprintf(line, sizeof(line), "[Blackwall][frame-stall] wait_slots=%u\n",
                            static_cast<unsigned>(inputs.wait_slots.size()));
    if (written > 0) out.append(line, static_cast<size_t>(written));
    for (const FrameStallWaitEntry& entry : inputs.wait_slots) {
        const int64_t waited = inputs.now_ms > entry.started_ms
                                   ? inputs.now_ms - entry.started_ms
                                   : 0;
        written = std::snprintf(
            line, sizeof(line),
            "[Blackwall][frame-stall]   thread=%u kind=%s key=0x%llx waited_ms=%lld note=%s\n",
            entry.thread_id, StallWaitKindName(entry.kind),
            static_cast<unsigned long long>(entry.key), static_cast<long long>(waited),
            entry.note.c_str());
        if (written > 0) out.append(line, static_cast<size_t>(written));
    }

    out += "[Blackwall][frame-stall] shim_result_ring:\n";
    if (inputs.shim_ring.empty()) {
        out += "  (ring empty)\n";
    } else {
        out += inputs.shim_ring;
        if (inputs.shim_ring.back() != '\n') out += "\n";
    }

    out += "[Blackwall][frame-stall] thread_dump:\n";
    if (inputs.thread_dump.empty()) {
        out += "  (thread dump empty)\n";
    } else {
        out += inputs.thread_dump;
        if (inputs.thread_dump.back() != '\n') out += "\n";
    }
    out += "[Blackwall][frame-stall] end\n";
    return out;
}

FrameStallWatchdog::FrameStallWatchdog(FrameStallConfig config) : config_(std::move(config)) {
    present_count_ = []() { return FrameStallPresentedCount(); };
    clock_ = []() { return FrameStallSteadyNowMs(); };
    wait_slots_ = []() { return FrameStallSnapshotWaitSlots(); };
    compiles_ = []() { return FrameStallCompilesInFlight(); };
    shim_ring_ = []() { return AvTraceSnapshot(); };
    thread_dump_ = []() {
        char buffer[16384];
        unsigned count = 0;
        const size_t bytes = DumpAllThreadsText(/*include_self*/ true, buffer, sizeof(buffer),
                                                &count);
        return bytes > 0 ? std::string(buffer, bytes) : std::string();
    };
    report_sink_ = [this](const std::string& text) { DefaultReportSink(text, config_.report_path); };
    exit_fn_ = [](int code) { FrameStallDefaultExit(code); };
}

void FrameStallWatchdog::SetPresentCounter(PresentCountFn fn) {
    if (fn) present_count_ = std::move(fn);
}

void FrameStallWatchdog::SetClock(ClockMsFn fn) {
    if (fn) clock_ = std::move(fn);
}

void FrameStallWatchdog::SetWaitSlots(WaitSlotsFn fn) {
    if (fn) wait_slots_ = std::move(fn);
}

void FrameStallWatchdog::SetCompilesInFlight(CompilesFn fn) {
    if (fn) compiles_ = std::move(fn);
}

void FrameStallWatchdog::SetShimRing(ShimRingFn fn) {
    if (fn) shim_ring_ = std::move(fn);
}

void FrameStallWatchdog::SetThreadDump(ThreadDumpFn fn) {
    if (fn) thread_dump_ = std::move(fn);
}

void FrameStallWatchdog::SetReportSink(ReportSink fn) {
    if (fn) report_sink_ = std::move(fn);
}

void FrameStallWatchdog::SetExitHook(ExitHookFn fn) { exit_hook_ = std::move(fn); }

void FrameStallWatchdog::SetExitFn(ExitFn fn) {
    if (fn) exit_fn_ = std::move(fn);
}

void FrameStallWatchdog::Start() {
    started_ = true;
    in_grace_ = false;
    recovered_once_ = false;
    exited_ = false;
    reports_written_ = 0;
    stall_windows_ = 0;
    last_exit_code_ = 0;
    const int64_t now = clock_();
    started_ms_ = now;
    last_present_ms_ = now;
    grace_deadline_ms_ = 0;
    last_count_ = present_count_();
}

void FrameStallWatchdog::WriteReport(int64_t now_ms, int64_t elapsed_ms) {
    FrameStallReportInputs inputs;
    inputs.stall_ms = config_.stall_ms;
    inputs.grace_ms = config_.grace_ms;
    inputs.frames_presented = last_count_;
    inputs.elapsed_since_last_present_ms = elapsed_ms;
    inputs.started_ms = started_ms_;
    inputs.last_present_ms = last_present_ms_;
    inputs.now_ms = now_ms;
    inputs.compiles_in_flight = compiles_ ? compiles_() : 0;
    inputs.wait_slots = wait_slots_ ? wait_slots_() : std::vector<FrameStallWaitEntry>{};
    if (shim_ring_) inputs.shim_ring = shim_ring_();
    if (thread_dump_) inputs.thread_dump = thread_dump_();
    ++reports_written_;
    if (report_sink_) report_sink_(FormatFrameStallReport(inputs));
}

void FrameStallWatchdog::ExitNow() {
    exited_ = true;
    last_exit_code_ = kFrameStallExitCode;
    if (exit_hook_) exit_hook_();
    if (exit_fn_) exit_fn_(kFrameStallExitCode);
}

FrameStallWatchdog::Step FrameStallWatchdog::Poll() {
    if (!config_.Enabled() || !started_ || exited_) return Step::Idle;
    const int64_t now = clock_();
    const uint64_t count = present_count_();
    const bool advanced = count != last_count_;
    if (advanced) {
        last_count_ = count;
        last_present_ms_ = now;
    }
    if (last_present_ms_ > now) last_present_ms_ = now;

    if (in_grace_) {
        if (advanced) {
            in_grace_ = false;
            recovered_once_ = true;
            return Step::Recovered;
        }
        if (now >= grace_deadline_ms_) {
            ExitNow();
            return Step::Exited;
        }
        return Step::Idle;
    }

    const int64_t elapsed = now - last_present_ms_;
    if (elapsed < static_cast<int64_t>(config_.stall_ms)) return Step::Idle;

    ++stall_windows_;
    if (recovered_once_ || stall_windows_ > 1) {
        // A second trigger exits: the one report already went out.
        ExitNow();
        return Step::Exited;
    }
    if (reports_written_ == 0) WriteReport(now, elapsed);
    if (config_.grace_ms == 0) {
        ExitNow();
        return Step::Exited;
    }
    in_grace_ = true;
    grace_deadline_ms_ = now + static_cast<int64_t>(config_.grace_ms);
    return Step::Reported;
}

void FrameStallDefaultExit(int code) {
    // The stall exit kills this process without running the scope guard, the
    // atexit handler or the exception filter, so release the package drive
    // mapping here before the process disappears.
    vfs::UnmapPackageDrive();
#if defined(_WIN32)
    // TerminateProcess, not ExitProcess: a stall exits while the guest and its
    // threads are still live, and a DLL detach handler that faults during
    // ExitProcess would replace the stall exit code with a fast-fail code.
    // TerminateProcess stamps the code and runs no detach handler.
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
    ::ExitProcess(static_cast<UINT>(code));
#else
    std::_Exit(code);
#endif
}

}  // namespace blackwall::runtime
