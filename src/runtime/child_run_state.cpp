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
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace blackwall::runtime {

namespace {

// The page layout. The magic and version are written by the parent before the
// child process exists, and the child validates them before it maps the page
// as its own. `ready` is published last, after the page is mapped and the
// counters are visible, so the parent never reads a half-initialised page.
constexpr uint32_t kChildRunStateMagicValue = 0x53525742u;  // "BWRS"
// Issue #926: layout version 3 adds the guest input counters and the fixed
// save-counter block. Issue #1110: layout version 4 appends the device-removal
// stop counters after the seqlock, so every earlier offset stays where it was.
// Version 3 and earlier read as absent.
constexpr uint32_t kChildRunStateVersionValue = 4u;

struct SharedChildRunState {
    std::atomic<uint32_t> magic;
    std::atomic<uint32_t> version;
    std::atomic<uint64_t> frames_presented;
    std::atomic<uint64_t> frames_refused;
    std::atomic<uint64_t> max_frames_stops;
    std::atomic<int64_t> last_present_tick_ms;
    // Issue #926: guest input counters. The served word packs polls (low 32)
    // and readings (high 32), matching the input evidence page.
    std::atomic<uint64_t> input_presented_frames;
    std::atomic<uint64_t> input_devices_connected[kChildRunStateInputKindCount];
    std::atomic<uint64_t> input_disconnects[kChildRunStateInputKindCount];
    std::atomic<uint64_t> input_served[kChildRunStateInputKindCount];
    std::atomic<uint64_t> input_changes[kChildRunStateInputKindCount];
    std::atomic<uint64_t> input_change_total;
    // Issue #926: the fixed save-counter block.
    std::atomic<uint64_t> save_present;
    std::atomic<uint64_t> save_write_count;
    std::atomic<uint64_t> save_readback_count;
    std::atomic<uint64_t> save_bytes_written;
    std::atomic<uint64_t> save_sequence;
    std::atomic<uint64_t> save_readback_ok;
    std::atomic<uint64_t> save_restart_ok;
    std::atomic<uint64_t> save_restart_cross_process;
    std::atomic<uint64_t> save_ledger_ignored;
    std::atomic<uint8_t> save_key[kChildRunStateSaveKeyCapacity];
    std::atomic<uint32_t> ready;
    // Issue #1015: sequence generation for the multi-field input block, the
    // save block and the variable-length save_key. Even is stable and odd is a
    // write in progress; see BeginSeqlockWrite/EndSeqlockWrite. Appended after
    // ready so the earlier field offsets stay the same as layout version 3.
    std::atomic<uint64_t> seqlock;
    // Issue #1110: the removal stops the shim's removal latch raised behind the
    // class B switch, and the removal reason the first one carried.
    std::atomic<uint64_t> device_lost_stops;
    std::atomic<int32_t> device_lost_hresult;
};

// Issue #1015: the sequence lock around the multi-field blocks. A writer claims
// an odd generation with a compare-exchange (a second writer spins until the
// first finishes), writes its fields, then publishes the next even generation
// with release ordering. A reader samples the generation, reads the fields and
// retries when it was odd or changed, so a concurrent parent read never tears.
void BeginSeqlockWrite(SharedChildRunState* page) noexcept {
    for (;;) {
        uint64_t sequence = page->seqlock.load(std::memory_order_relaxed);
        if ((sequence & 1u) == 0u &&
            page->seqlock.compare_exchange_weak(sequence, sequence + 1u,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
            std::atomic_thread_fence(std::memory_order_release);
            return;
        }
    }
}

void EndSeqlockWrite(SharedChildRunState* page) noexcept {
    const uint64_t sequence = page->seqlock.load(std::memory_order_relaxed);
    page->seqlock.store(sequence + 1u, std::memory_order_release);
}

constexpr uint64_t kChildRunStateServedPollsOne = 1ull;
constexpr uint64_t kChildRunStateServedReadingsOne = 1ull << 32;

void InitializeSharedPage(SharedChildRunState* page) noexcept {
    page->ready.store(0u, std::memory_order_relaxed);
    page->frames_presented.store(0, std::memory_order_relaxed);
    page->frames_refused.store(0, std::memory_order_relaxed);
    page->max_frames_stops.store(0, std::memory_order_relaxed);
    page->last_present_tick_ms.store(0, std::memory_order_relaxed);
    page->input_presented_frames.store(0, std::memory_order_relaxed);
    for (uint32_t k = 0; k < kChildRunStateInputKindCount; ++k) {
        page->input_devices_connected[k].store(0, std::memory_order_relaxed);
        page->input_disconnects[k].store(0, std::memory_order_relaxed);
        page->input_served[k].store(0, std::memory_order_relaxed);
        page->input_changes[k].store(0, std::memory_order_relaxed);
    }
    page->input_change_total.store(0, std::memory_order_relaxed);
    page->save_present.store(0, std::memory_order_relaxed);
    page->save_write_count.store(0, std::memory_order_relaxed);
    page->save_readback_count.store(0, std::memory_order_relaxed);
    page->save_bytes_written.store(0, std::memory_order_relaxed);
    page->save_sequence.store(0, std::memory_order_relaxed);
    page->save_readback_ok.store(0, std::memory_order_relaxed);
    page->save_restart_ok.store(0, std::memory_order_relaxed);
    page->save_restart_cross_process.store(0, std::memory_order_relaxed);
    page->save_ledger_ignored.store(0, std::memory_order_relaxed);
    for (size_t i = 0; i < kChildRunStateSaveKeyCapacity; ++i) {
        page->save_key[i].store(0u, std::memory_order_relaxed);
    }
    page->seqlock.store(0u, std::memory_order_relaxed);
    page->device_lost_stops.store(0, std::memory_order_relaxed);
    page->device_lost_hresult.store(0, std::memory_order_relaxed);
    page->version.store(kChildRunStateVersionValue, std::memory_order_relaxed);
    page->magic.store(kChildRunStateMagicValue, std::memory_order_release);
}

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "the child run-state page needs lock-free 64-bit atomics");
static_assert(std::atomic<int64_t>::is_always_lock_free,
              "the child run-state page needs a lock-free 64-bit tick");

// The page name prefix the parent builds: Local\ namespace, the build name and
// the parent process id plus a per-process counter, so two pages of one parent
// never collide and no other process can guess a name accidentally.
#if defined(_WIN32)
constexpr const char kPageNamePrefix[] = "Local\\BlackwallChildRunState-";
#else
constexpr const char kPageNamePrefix[] = "/BlackwallChildRunState-";
#endif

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
    const char* name = std::getenv(kChildRunStateSwitchName);
    if (name != nullptr && name[0] != '\0') {
#if defined(_WIN32)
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
#else
        // POSIX parity: open the parent's named shared-memory object, check its
        // length and layout, map it MAP_SHARED and close the descriptor because
        // the mapping keeps the object alive.
        const int fd = shm_open(name, O_RDWR, 0600);
        if (fd >= 0) {
            struct stat info {};
            const bool sized = fstat(fd, &info) == 0 &&
                               info.st_size >= static_cast<off_t>(sizeof(SharedChildRunState));
            if (sized) {
                void* view = mmap(nullptr, sizeof(SharedChildRunState), PROT_READ | PROT_WRITE,
                                  MAP_SHARED, fd, 0);
                if (view != MAP_FAILED) {
                    SharedChildRunState* candidate = static_cast<SharedChildRunState*>(view);
                    const bool valid =
                        candidate->magic.load(std::memory_order_acquire) ==
                            kChildRunStateMagicValue &&
                        candidate->version.load(std::memory_order_relaxed) ==
                            kChildRunStateVersionValue;
                    if (valid) {
                        page = candidate;
                        candidate->ready.store(1u, std::memory_order_release);
                    } else {
                        munmap(view, sizeof(SharedChildRunState));
                    }
                }
            }
            close(fd);
        }
#endif
    }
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

void ChildRunStateNoteDeviceLostStop(int32_t hresult) {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    if (page->device_lost_stops.fetch_add(1, std::memory_order_relaxed) == 0u) {
        page->device_lost_hresult.store(hresult, std::memory_order_relaxed);
    }
}

void ChildRunStateNoteInputDeviceConnected(uint32_t kind) {
    if (kind >= kChildRunStateInputKindCount) return;
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    page->input_devices_connected[kind].fetch_add(1, std::memory_order_relaxed);
}

void ChildRunStateNoteInputDeviceDisconnected(uint32_t kind) {
    if (kind >= kChildRunStateInputKindCount) return;
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    page->input_disconnects[kind].fetch_add(1, std::memory_order_relaxed);
}

void ChildRunStateNoteInputReading(uint32_t kind, bool changed) {
    if (kind >= kChildRunStateInputKindCount) return;
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    BeginSeqlockWrite(page);
    page->input_served[kind].fetch_add(
        kChildRunStateServedPollsOne + kChildRunStateServedReadingsOne,
        std::memory_order_relaxed);
    if (changed) {
        page->input_changes[kind].fetch_add(1, std::memory_order_relaxed);
        page->input_change_total.fetch_add(1, std::memory_order_relaxed);
    }
    EndSeqlockWrite(page);
}

void ChildRunStateNoteInputPresentedFrame() {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    page->input_presented_frames.fetch_add(1, std::memory_order_relaxed);
}

void ChildRunStateNoteSaveProviderOpened(const char* key) {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    BeginSeqlockWrite(page);
    if (key != nullptr && page->save_key[0].load(std::memory_order_relaxed) == 0u) {
        size_t index = 0;
        for (; key[index] != '\0' && index + 1 < kChildRunStateSaveKeyCapacity; ++index) {
            page->save_key[index].store(static_cast<uint8_t>(key[index]),
                                        std::memory_order_relaxed);
        }
        page->save_key[index].store(0u, std::memory_order_relaxed);
    }
    page->save_present.store(1, std::memory_order_relaxed);
    page->save_sequence.fetch_add(1, std::memory_order_relaxed);
    EndSeqlockWrite(page);
}

void ChildRunStateNoteSaveBlobWritten(uint64_t bytes) {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    BeginSeqlockWrite(page);
    page->save_present.store(1, std::memory_order_relaxed);
    page->save_sequence.fetch_add(1, std::memory_order_relaxed);
    page->save_write_count.fetch_add(1, std::memory_order_relaxed);
    page->save_bytes_written.fetch_add(bytes, std::memory_order_relaxed);
    EndSeqlockWrite(page);
}

void ChildRunStateNoteSaveBlobRead(bool readback_ok, bool restart_ok,
                                   bool restart_cross_process) {
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    BeginSeqlockWrite(page);
    page->save_present.store(1, std::memory_order_relaxed);
    page->save_sequence.fetch_add(1, std::memory_order_relaxed);
    page->save_readback_count.fetch_add(1, std::memory_order_relaxed);
    if (readback_ok) page->save_readback_ok.store(1, std::memory_order_relaxed);
    if (restart_ok) page->save_restart_ok.store(1, std::memory_order_relaxed);
    if (restart_cross_process) {
        page->save_restart_cross_process.store(1, std::memory_order_relaxed);
    }
    EndSeqlockWrite(page);
}

void ChildRunStateNoteSaveLedgerIgnored(uint64_t ignored) {
    if (ignored == 0) return;
    SharedChildRunState* page = OpenChildPage();
    if (page == nullptr) return;
    page->save_ledger_ignored.fetch_add(ignored, std::memory_order_relaxed);
}

bool ChildRunStateAttached() { return OpenChildPage() != nullptr; }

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
#else
    if (g_child_page.load(std::memory_order_relaxed) != nullptr) {
        munmap(g_child_page.load(std::memory_order_relaxed), sizeof(SharedChildRunState));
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
#else
    if (view_ != nullptr) {
        munmap(view_, sizeof(SharedChildRunState));
        view_ = nullptr;
    }
    if (descriptor_ >= 0) {
        close(descriptor_);
        descriptor_ = -1;
    }
    if (!name_.empty()) {
        shm_unlink(name_.c_str());
        name_.clear();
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
    if (ascii[0] == 0) return false;
    wchar_t wide[128] = {};
    size_t length = 0;
    for (; ascii[length] != 0 && length + 1 < sizeof(wide) / sizeof(wide[0]); ++length) {
        wide[length] = static_cast<wchar_t>(static_cast<unsigned char>(ascii[length]));
    }
    wide[length] = 0;
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedChildRunState), wide);
    if (mapping == nullptr || mapping == INVALID_HANDLE_VALUE) return false;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedChildRunState));
    if (view == nullptr) {
        CloseHandle(mapping);
        return false;
    }
    InitializeSharedPage(static_cast<SharedChildRunState*>(view));
    mapping_ = mapping;
    view_ = view;
    name_ = ascii;
    return true;
#else
    if (view_ != nullptr) return true;
    static std::atomic<uint32_t> page_counter{0};
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint32_t serial = page_counter.fetch_add(1, std::memory_order_relaxed) + 1u;
        char ascii[128] = {};
        const int written = std::snprintf(ascii, sizeof(ascii), "%s%ld-%u", kPageNamePrefix,
                                          static_cast<long>(getpid()),
                                          static_cast<unsigned>(serial));
        if (written <= 0 || static_cast<size_t>(written) >= sizeof(ascii)) return false;
        const int fd = shm_open(ascii, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return false;
        }
        if (ftruncate(fd, static_cast<off_t>(sizeof(SharedChildRunState))) != 0) {
            close(fd);
            shm_unlink(ascii);
            return false;
        }
        void* view = mmap(nullptr, sizeof(SharedChildRunState), PROT_READ | PROT_WRITE, MAP_SHARED,
                          fd, 0);
        if (view == MAP_FAILED) {
            close(fd);
            shm_unlink(ascii);
            return false;
        }
        InitializeSharedPage(static_cast<SharedChildRunState*>(view));
        descriptor_ = fd;
        view_ = view;
        name_ = ascii;
        return true;
    }
    return false;
#endif
}

namespace {

void ReadSnapshotFields(const SharedChildRunState* page,
                        ChildRunStateSnapshot* snapshot) noexcept {
    snapshot->frames_presented = page->frames_presented.load(std::memory_order_relaxed);
    snapshot->frames_refused = page->frames_refused.load(std::memory_order_relaxed);
    snapshot->max_frames_stops = page->max_frames_stops.load(std::memory_order_relaxed);
    snapshot->device_lost_stops = page->device_lost_stops.load(std::memory_order_relaxed);
    snapshot->device_lost_hresult = page->device_lost_hresult.load(std::memory_order_relaxed);
    snapshot->last_present_tick_ms =
        page->last_present_tick_ms.load(std::memory_order_relaxed);
    snapshot->input_presented_frames =
        page->input_presented_frames.load(std::memory_order_relaxed);
    for (uint32_t k = 0; k < kChildRunStateInputKindCount; ++k) {
        snapshot->input_devices_connected[k] =
            page->input_devices_connected[k].load(std::memory_order_relaxed);
        snapshot->input_disconnects[k] =
            page->input_disconnects[k].load(std::memory_order_relaxed);
        const uint64_t served = page->input_served[k].load(std::memory_order_relaxed);
        snapshot->input_polls[k] = served & 0xFFFFFFFFull;
        snapshot->input_readings[k] = served >> 32;
        snapshot->input_changes[k] = page->input_changes[k].load(std::memory_order_relaxed);
    }
    snapshot->input_changes_recorded =
        page->input_change_total.load(std::memory_order_relaxed);
    snapshot->save.present = page->save_present.load(std::memory_order_relaxed) != 0;
    snapshot->save.write_count = page->save_write_count.load(std::memory_order_relaxed);
    snapshot->save.readback_count = page->save_readback_count.load(std::memory_order_relaxed);
    snapshot->save.bytes_written = page->save_bytes_written.load(std::memory_order_relaxed);
    snapshot->save.sequence = page->save_sequence.load(std::memory_order_relaxed);
    snapshot->save.readback_ok = page->save_readback_ok.load(std::memory_order_relaxed) != 0;
    snapshot->save.restart_ok = page->save_restart_ok.load(std::memory_order_relaxed) != 0;
    snapshot->save.restart_cross_process =
        page->save_restart_cross_process.load(std::memory_order_relaxed) != 0;
    snapshot->save.ledger_ignored =
        page->save_ledger_ignored.load(std::memory_order_relaxed);
    char key[kChildRunStateSaveKeyCapacity] = {};
    size_t key_length = 0;
    for (; key_length + 1 < kChildRunStateSaveKeyCapacity; ++key_length) {
        const uint8_t byte = page->save_key[key_length].load(std::memory_order_relaxed);
        if (byte == 0u) break;
        key[key_length] = static_cast<char>(byte);
    }
    snapshot->save.key.assign(key, key_length);
    snapshot->present = true;
}

}  // namespace

ChildRunStateSnapshot ChildRunStatePage::Read() const noexcept {
    ChildRunStateSnapshot snapshot;
    if (view_ == nullptr) return snapshot;
    const SharedChildRunState* page = static_cast<const SharedChildRunState*>(view_);
    if (page->magic.load(std::memory_order_acquire) != kChildRunStateMagicValue) return snapshot;
    if (page->version.load(std::memory_order_relaxed) != kChildRunStateVersionValue) return snapshot;
    if (page->ready.load(std::memory_order_acquire) != 1u) return snapshot;
    // Issue #1015: retry while a writer holds the sequence odd or moved it, so
    // every field of the returned snapshot belongs to one stable generation.
    // A writer's critical section is a handful of stores with no wait and no
    // call, so an odd generation only stays put when the writer died inside it
    // (a preempted writer resumes inside a scheduler quantum, far below this
    // window): after the window the block is read once as the writer left it,
    // which is then not racing anyone.
    uint64_t stuck_odd_value = 0;
    std::chrono::steady_clock::time_point stuck_odd_since{};
    for (;;) {
        const uint64_t start = page->seqlock.load(std::memory_order_acquire);
        if ((start & 1u) != 0u) {
            const auto now = std::chrono::steady_clock::now();
            if (start != stuck_odd_value) {
                stuck_odd_value = start;
                stuck_odd_since = now;
            } else if (now - stuck_odd_since > std::chrono::seconds(2)) {
                ReadSnapshotFields(page, &snapshot);
                return snapshot;
            }
            continue;
        }
        stuck_odd_value = 0;
        ReadSnapshotFields(page, &snapshot);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (page->seqlock.load(std::memory_order_relaxed) == start) {
            return snapshot;
        }
    }
}

void ChildRunStatePage::SetVersionForTest(uint32_t version) noexcept {
    if (view_ == nullptr) return;
    auto* page = static_cast<SharedChildRunState*>(view_);
    page->version.store(version, std::memory_order_relaxed);
}

}  // namespace blackwall::runtime
