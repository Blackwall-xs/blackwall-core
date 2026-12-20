// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/child_run_state.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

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

// The page layout. The magic and version are written by the parent before the
// child process exists, and the child validates them before it maps the page
// as its own. `ready` is published last, after the page is mapped and the
// counters are visible, so the parent never reads a half-initialised page.
constexpr uint32_t kChildRunStateMagicValue = 0x53525742u;  // "BWRS"
constexpr uint32_t kChildRunStateVersionValue = 2u;

struct SharedChildRunState {
    std::atomic<uint32_t> magic;
    std::atomic<uint32_t> version;
    std::atomic<uint64_t> frames_presented;
    std::atomic<uint64_t> frames_refused;
    std::atomic<uint64_t> max_frames_stops;
    std::atomic<int64_t> last_present_tick_ms;
    std::atomic<uint32_t> ready;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "the child run-state page needs lock-free 64-bit atomics");
static_assert(std::atomic<int64_t>::is_always_lock_free,
              "the child run-state page needs a lock-free 64-bit tick");

// The page name prefix the parent builds: Local\ namespace, the build name and
// the parent process id plus a per-process counter, so two pages of one parent
// never collide and no other process can guess a name accidentally.
constexpr const char kPageNamePrefix[] = "Local\\BlackwallChildRunState-";

// The child module's cached answer: -1 undecided, 0 off, 1 mapped. The page
// pointer and the mapping handle stay for the life of the module so the page
// outlives every present call.
std::atomic<int> g_child_state{-1};
std::atomic<SharedChildRunState*> g_child_page{nullptr};
std::mutex g_child_open_mutex;
#if defined(_WIN32)
void* g_child_mapping = nullptr;
#endif

// Reads the switch and maps the named page once. A module that opened no page
// keeps the off answer and the switch is not read again.
SharedChildRunState* OpenChildPage() {
    const int cached = g_child_state.load(std::memory_order_acquire);
    if (cached == 0) return nullptr;
    if (cached == 1) return g_child_page.load(std::memory_order_acquire);

    std::lock_guard<std::mutex> lock(g_child_open_mutex);
    const int again = g_child_state.load(std::memory_order_relaxed);
    if (again == 0) return nullptr;
    if (again == 1) return g_child_page.load(std::memory_order_relaxed);

    SharedChildRunState* page = nullptr;
#if defined(_WIN32)
    const char* name = std::getenv(kChildRunStateSwitchName);
    if (name != nullptr && name[0] != '\0') {
        wchar_t wide[128] = {};
        size_t length = 0;
        for (; name[length] != '\0' && length + 1 < sizeof(wide) / sizeof(wide[0]); ++length) {
            wide[length] = static_cast<wchar_t>(static_cast<unsigned char>(name[length]));
        }
        wide[length] = L'\0';
        HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, wide);
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedChildRunState));
            if (view != nullptr) {
                SharedChildRunState* candidate = static_cast<SharedChildRunState*>(view);
                const bool valid =
                    candidate->magic.load(std::memory_order_acquire) ==
                        kChildRunStateMagicValue &&
                    candidate->version.load(std::memory_order_relaxed) ==
                        kChildRunStateVersionValue;
                if (valid) {
                    page = candidate;
                    g_child_mapping = mapping;
                    // Ready is published last: the parent sees a mapped page
                    // with every field visible before it reads a counter.
                    candidate->ready.store(1u, std::memory_order_release);
                } else {
                    UnmapViewOfFile(view);
                    CloseHandle(mapping);
                }
            } else {
                CloseHandle(mapping);
            }
        }
    }
#endif
    g_child_page.store(page, std::memory_order_release);
    g_child_state.store(page != nullptr ? 1 : 0, std::memory_order_release);
    return page;
}

}  // namespace

int64_t ChildRunStateSteadyNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void ChildRunStateMarkReady() { (void)OpenChildPage(); }

void ChildRunStateNotePresented() {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    page->last_present_tick_ms.store(ChildRunStateSteadyNowMs(), std::memory_order_relaxed);
    page->frames_presented.fetch_add(1, std::memory_order_relaxed);
}

void ChildRunStateNoteRefused() {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    page->frames_refused.fetch_add(1, std::memory_order_relaxed);
}

void ChildRunStateNoteFrameCapStop() {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    page->max_frames_stops.fetch_add(1, std::memory_order_relaxed);
}

void ChildRunStateResetForTest() {
    std::lock_guard<std::mutex> lock(g_child_open_mutex);
#if defined(_WIN32)
    if (g_child_page.load(std::memory_order_relaxed) != nullptr) {
        UnmapViewOfFile(g_child_page.load(std::memory_order_relaxed));
    }
    if (g_child_mapping != nullptr) {
        CloseHandle(static_cast<HANDLE>(g_child_mapping));
        g_child_mapping = nullptr;
    }
#endif
    g_child_page.store(nullptr, std::memory_order_relaxed);
    g_child_state.store(-1, std::memory_order_relaxed);
}

ChildRunStatePage::ChildRunStatePage() = default;

ChildRunStatePage::~ChildRunStatePage() {
#if defined(_WIN32)
    if (view_ != nullptr) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (mapping_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(mapping_));
        mapping_ = nullptr;
    }
#endif
}

bool ChildRunStatePage::Create() {
#if defined(_WIN32)
    if (view_ != nullptr) return true;
    static std::atomic<uint32_t> page_counter{0};
    const uint32_t serial = page_counter.fetch_add(1, std::memory_order_relaxed) + 1u;
    char ascii[128] = {};
    std::snprintf(ascii, sizeof(ascii), "%s%lu-%lu", kPageNamePrefix,
                  static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long>(serial));
    if (ascii[0] == '\0') return false;
    wchar_t wide[128] = {};
    size_t length = 0;
    for (; ascii[length] != '\0' && length + 1 < sizeof(wide) / sizeof(wide[0]); ++length) {
        wide[length] = static_cast<wchar_t>(static_cast<unsigned char>(ascii[length]));
    }
    wide[length] = L'\0';
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedChildRunState), wide);
    if (mapping == nullptr || mapping == INVALID_HANDLE_VALUE) return false;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedChildRunState));
    if (view == nullptr) {
        CloseHandle(mapping);
        return false;
    }
    SharedChildRunState* page = static_cast<SharedChildRunState*>(view);
    page->ready.store(0u, std::memory_order_relaxed);
    page->frames_presented.store(0, std::memory_order_relaxed);
    page->frames_refused.store(0, std::memory_order_relaxed);
    page->max_frames_stops.store(0, std::memory_order_relaxed);
    page->last_present_tick_ms.store(0, std::memory_order_relaxed);
    page->version.store(kChildRunStateVersionValue, std::memory_order_relaxed);
    page->magic.store(kChildRunStateMagicValue, std::memory_order_release);
    mapping_ = mapping;
    view_ = view;
    name_ = ascii;
    return true;
#else
    return false;
#endif
}

ChildRunStateSnapshot ChildRunStatePage::Read() const noexcept {
    ChildRunStateSnapshot snapshot;
    if (view_ == nullptr) return snapshot;
    const SharedChildRunState* page = static_cast<const SharedChildRunState*>(view_);
    if (page->magic.load(std::memory_order_acquire) != kChildRunStateMagicValue) return snapshot;
    if (page->version.load(std::memory_order_relaxed) != kChildRunStateVersionValue) return snapshot;
    if (page->ready.load(std::memory_order_acquire) != 1u) return snapshot;
    snapshot.frames_presented = page->frames_presented.load(std::memory_order_relaxed);
    snapshot.frames_refused = page->frames_refused.load(std::memory_order_relaxed);
    snapshot.max_frames_stops = page->max_frames_stops.load(std::memory_order_relaxed);
    snapshot.last_present_tick_ms = page->last_present_tick_ms.load(std::memory_order_relaxed);
    snapshot.present = true;
    return snapshot;
}

}  // namespace blackwall::runtime
