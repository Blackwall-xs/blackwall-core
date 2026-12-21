// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/input/input_evidence.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

#include "blackwall/core/atomic_write.h"
#include "blackwall/runtime/child_run_state.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// The counters live in one page every module of the process maps, because a
// shim is a DLL with its own copy of this code: a count a shim made in its own
// statics would never reach the runner's snapshot. The page shape and the
// naming follow av_trace.cpp and boot_trace.cpp, which made the same argument
// for their shim-side fields.

namespace blackwall::input {

namespace {

// One state-change event. Written and read under the page lock, so the fields
// are plain values: the lock is the only synchronization the ring needs.
struct ChangeSlot {
    uint32_t kind;
    uint32_t detail;
    uint64_t sequence;
    uint64_t read_frame;
    uint64_t consumer_frame;
};

// The counters and the ring. The served word packs two 32-bit counters: the
// low half counts polls (reading requests), the high half counts readings
// returned, so a reading served is one relaxed add.
constexpr uint64_t kServedPollsOne = 1ull;
constexpr uint64_t kServedReadingsOne = 1ull << 32;

struct SharedInputEvidence {
    std::atomic<uint32_t> lock;
    std::atomic<uint32_t> armed;
    std::atomic<uint64_t> presented_frames;
    std::atomic<uint64_t> devices_connected[kInputEvidenceKindCount];
    std::atomic<uint64_t> disconnects[kInputEvidenceKindCount];
    std::atomic<uint64_t> served[kInputEvidenceKindCount];
    std::atomic<uint64_t> changes[kInputEvidenceKindCount];
    // Total change events ever recorded; it indexes the ring.
    std::atomic<uint64_t> change_total;
    // One pending event per kind: set by the poll that read the change, closed
    // by the next poll of that kind.
    std::atomic<uint32_t> pending[kInputEvidenceKindCount];
    std::atomic<uint32_t> pending_slot[kInputEvidenceKindCount];
    ChangeSlot ring[kInputEvidenceChangeRingCapacity];
};

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "the shared input evidence page needs lock-free 64-bit atomics");

void ResetPage(SharedInputEvidence& page) {
    page.presented_frames.store(0, std::memory_order_relaxed);
    page.change_total.store(0, std::memory_order_relaxed);
    for (uint32_t k = 0; k < kInputEvidenceKindCount; ++k) {
        page.devices_connected[k].store(0, std::memory_order_relaxed);
        page.disconnects[k].store(0, std::memory_order_relaxed);
        page.served[k].store(0, std::memory_order_relaxed);
        page.changes[k].store(0, std::memory_order_relaxed);
        page.pending[k].store(0, std::memory_order_relaxed);
        page.pending_slot[k].store(0, std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < kInputEvidenceChangeRingCapacity; ++i) {
        page.ring[i] = ChangeSlot{0, 0, 0, 0, kInputEvidenceNoFrame};
    }
}

#if defined(_WIN32)

SharedInputEvidence* SharedPage() {
    static SharedInputEvidence* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallInputEvidence-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedInputEvidence), name.c_str());
        void* view = nullptr;
        if (mapping != nullptr && mapping != INVALID_HANDLE_VALUE) {
            view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedInputEvidence));
        }
        // The mapping handle stays open for the life of the process so every
        // module that maps the same named section reaches the same memory.
        if (view != nullptr) {
            page = static_cast<SharedInputEvidence*>(view);
        }
    });
    // A host that refused the mapping still counts, into this module's copy:
    // the snapshot is then as local as the rest of the module.
    static SharedInputEvidence local{};
    return page != nullptr ? page : &local;
}

void LockPage(SharedInputEvidence& page) {
    while (page.lock.exchange(1, std::memory_order_acquire) != 0) {
        YieldProcessor();
    }
}

void UnlockPage(SharedInputEvidence& page) { page.lock.store(0, std::memory_order_release); }

#else

SharedInputEvidence* SharedPage() {
    static SharedInputEvidence local{};
    return &local;
}

void LockPage(SharedInputEvidence&) {}
void UnlockPage(SharedInputEvidence&) {}

#endif

// The per-module armed cache: -1 undecided, 0 off, 1 on. Once a module has
// checked the environment, the cache keeps that answer for the process. The
// page's armed flag is the source of truth, so a module whose cache says off
// still counts as soon as the runner or a test arms the page, and reading the
// flag set also stores 1 here. A run that arms the record after the switch was
// off starts through InputEvidenceBeginRun(), which reads the environment
// itself instead of the cache.
std::atomic<int> g_armed{-1};

bool EnvironmentArmed() {
    const char* value = std::getenv(kInputEvidenceSwitchName);
    return value != nullptr && value[0] != '\0';
}

uint32_t KindIndex(InputKind kind) {
    const uint32_t index = static_cast<uint32_t>(kind);
    return index < kInputEvidenceKindCount ? index : 0;
}

void AppendU64(std::string& out, uint64_t value) { out += std::to_string(value); }

void AppendQuoted(std::string& out, const char* text) {
    out.push_back('"');
    out += text;
    out.push_back('"');
}

// Closes the pending change event of `kind`, if one is open: the first poll of
// that kind after the change observes the consumer frame. Caller holds the
// page lock.
void ClosePendingLocked(SharedInputEvidence& page, uint32_t kind) {
    if (page.pending[kind].load(std::memory_order_relaxed) == 0) return;
    ChangeSlot& slot = page.ring[page.pending_slot[kind].load(std::memory_order_relaxed)];
    if (slot.consumer_frame == kInputEvidenceNoFrame) {
        const uint64_t now = page.presented_frames.load(std::memory_order_relaxed);
        slot.consumer_frame = now >= slot.read_frame ? now : slot.read_frame;
    }
    page.pending[kind].store(0, std::memory_order_relaxed);
}

// Records one state change: the slot takes the presented frame count at the
// read, and the event is pending until the next poll of its kind closes it.
// Caller holds the page lock.
void RecordChangeLocked(SharedInputEvidence& page, InputKind kind, uint64_t sequence, uint64_t detail) {
    const uint32_t k = KindIndex(kind);
    const uint64_t total = page.change_total.load(std::memory_order_relaxed);
    page.change_total.store(total + 1, std::memory_order_relaxed);
    const uint32_t index = static_cast<uint32_t>(total % kInputEvidenceChangeRingCapacity);
    ChangeSlot& slot = page.ring[index];
    slot.kind = k;
    slot.detail = detail > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(detail);
    slot.sequence = sequence;
    slot.read_frame = page.presented_frames.load(std::memory_order_relaxed);
    slot.consumer_frame = kInputEvidenceNoFrame;
    page.pending_slot[k].store(index, std::memory_order_relaxed);
    page.pending[k].store(1, std::memory_order_release);
    page.changes[k].fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

const char* InputKindName(InputKind kind) noexcept {
    switch (kind) {
        case InputKind::Gamepad: return "gamepad";
        case InputKind::Keyboard: return "keyboard";
        case InputKind::Mouse: return "mouse";
    }
    return "unknown";
}

bool InputEvidenceArmed() {
    SharedInputEvidence& page = *SharedPage();
    if (page.armed.load(std::memory_order_relaxed) != 0) {
        g_armed.store(1, std::memory_order_relaxed);
        return true;
    }
    int state = g_armed.load(std::memory_order_relaxed);
    if (state < 0) {
        state = EnvironmentArmed() ? 1 : 0;
        if (state != 0) page.armed.store(1, std::memory_order_relaxed);
        g_armed.store(state, std::memory_order_relaxed);
    }
    return state != 0;
}

void InputEvidenceBeginRun() {
    SharedInputEvidence& page = *SharedPage();
    // The cold once-per-run entry reads the page and the environment directly:
    // a module that already checked the switch while it was off carries an off
    // cache from that check, and the runner must still arm and reset for a run
    // whose switch is set now.
    if (page.armed.load(std::memory_order_relaxed) == 0 && !EnvironmentArmed()) return;
    page.armed.store(1, std::memory_order_relaxed);
    g_armed.store(1, std::memory_order_relaxed);
    LockPage(page);
    ResetPage(page);
    UnlockPage(page);
}

void InputEvidenceNoteDeviceConnected(InputKind kind) {
    // Issue #926: mirror the guest counter into the child run-state page first;
    // it is inert when the page is not armed and does not depend on the input
    // evidence switch.
    blackwall::runtime::ChildRunStateNoteInputDeviceConnected(KindIndex(kind));
    if (!InputEvidenceArmed()) return;
    SharedInputEvidence& page = *SharedPage();
    page.devices_connected[KindIndex(kind)].fetch_add(1, std::memory_order_relaxed);
}

void InputEvidenceNoteDeviceDisconnected(InputKind kind) {
    blackwall::runtime::ChildRunStateNoteInputDeviceDisconnected(KindIndex(kind));
    if (!InputEvidenceArmed()) return;
    SharedInputEvidence& page = *SharedPage();
    page.disconnects[KindIndex(kind)].fetch_add(1, std::memory_order_relaxed);
}

void InputEvidenceNoteReading(InputKind kind, bool changed, uint64_t sequence, uint64_t detail) {
    blackwall::runtime::ChildRunStateNoteInputReading(KindIndex(kind), changed);
    if (!InputEvidenceArmed()) return;
    SharedInputEvidence& page = *SharedPage();
    const uint32_t k = KindIndex(kind);
    // One relaxed add covers the poll and the reading returned. A reading that
    // closes a pending change or opens a new one is rare and takes the lock.
    page.served[k].fetch_add(kServedPollsOne + kServedReadingsOne, std::memory_order_relaxed);
    const bool close_pending = page.pending[k].load(std::memory_order_relaxed) != 0;
    if (!close_pending && !changed) return;
    LockPage(page);
    ClosePendingLocked(page, k);
    if (changed) RecordChangeLocked(page, kind, sequence, detail);
    UnlockPage(page);
}

void InputEvidenceNotePresentedFrame() {
    // Issue #747: the present path's frame also feeds the child-process
    // run-state page. Inert when BLACKWALL_CHILD_RUN_STATE is unset, and
    // updated even when the input evidence record itself is off.
    blackwall::runtime::ChildRunStateNotePresented();
    blackwall::runtime::ChildRunStateNoteInputPresentedFrame();
    if (!InputEvidenceArmed()) return;
    SharedInputEvidence& page = *SharedPage();
    page.presented_frames.fetch_add(1, std::memory_order_relaxed);
}

InputEvidenceSnapshot SnapshotInputEvidence() {
    InputEvidenceSnapshot out;
    if (!InputEvidenceArmed()) return out;
    SharedInputEvidence& page = *SharedPage();
    LockPage(page);
    uint64_t devices = 0;
    for (uint32_t k = 0; k < kInputEvidenceKindCount; ++k) {
        InputKindCounts& counts = out.counts[k];
        counts.devices_connected = page.devices_connected[k].load(std::memory_order_relaxed);
        counts.disconnects = page.disconnects[k].load(std::memory_order_relaxed);
        const uint64_t served = page.served[k].load(std::memory_order_relaxed);
        counts.polls = served & 0xFFFFFFFFull;
        counts.readings = served >> 32;
        counts.changes = page.changes[k].load(std::memory_order_relaxed);
        devices += counts.devices_connected;
    }
    out.present = devices > 0;
    out.presented_frames = page.presented_frames.load(std::memory_order_relaxed);
    const uint64_t total = page.change_total.load(std::memory_order_relaxed);
    out.changes_recorded = total;
    const uint64_t kept = total < kInputEvidenceChangeRingCapacity ? total : kInputEvidenceChangeRingCapacity;
    out.change_events.reserve(static_cast<size_t>(kept));
    for (uint64_t i = total - kept; i < total; ++i) {
        const ChangeSlot& slot = page.ring[i % kInputEvidenceChangeRingCapacity];
        InputChangeEvent event;
        event.kind = static_cast<InputKind>(slot.kind);
        event.sequence = slot.sequence;
        event.detail = slot.detail;
        event.read_frame = slot.read_frame;
        event.consumer_frame = slot.consumer_frame;
        out.change_events.push_back(event);
    }
    UnlockPage(page);
    return out;
}

InputEvidenceSnapshot SnapshotInputEvidenceForChild(
    const runtime::ChildRunStateSnapshot& child) {
    InputEvidenceSnapshot out;
    if (!child.present) return out;
    uint64_t devices = 0;
    for (uint32_t k = 0; k < kInputEvidenceKindCount; ++k) {
        InputKindCounts& counts = out.counts[k];
        counts.devices_connected = child.input_devices_connected[k];
        counts.disconnects = child.input_disconnects[k];
        counts.polls = child.input_polls[k];
        counts.readings = child.input_readings[k];
        counts.changes = child.input_changes[k];
        devices += counts.devices_connected;
    }
    out.present = devices > 0;
    out.presented_frames = child.input_presented_frames;
    out.changes_recorded = child.input_changes_recorded;
    return out;
}

std::string FormatInputEvidenceJson(const InputEvidenceSnapshot& snapshot) {
    uint64_t totals[5] = {};
    for (uint32_t k = 0; k < kInputEvidenceKindCount; ++k) {
        const InputKindCounts& c = snapshot.counts[k];
        totals[0] += c.devices_connected;
        totals[1] += c.polls;
        totals[2] += c.readings;
        totals[3] += c.changes;
        totals[4] += c.disconnects;
    }
    uint64_t observed = 0;
    uint64_t max_latency = 0;
    for (const InputChangeEvent& event : snapshot.change_events) {
        if (event.consumer_frame == kInputEvidenceNoFrame) continue;
        ++observed;
        const uint64_t frames = event.consumer_frame >= event.read_frame ? event.consumer_frame - event.read_frame : 0;
        if (frames > max_latency) max_latency = frames;
    }

    std::string out;
    out.reserve(1024 + snapshot.change_events.size() * 128);
    out += "{\n";
    out += "  \"schema\": ";
    AppendQuoted(out, kInputEvidenceSchema);
    out += ",\n";
    out += "  \"present\": ";
    out += snapshot.present ? "true" : "false";
    out += ",\n";
    out += "  \"counts\": {\n";
    for (uint32_t k = 0; k < kInputEvidenceKindCount; ++k) {
        const InputKindCounts& c = snapshot.counts[k];
        const InputKind kind = static_cast<InputKind>(k);
        out += "    ";
        AppendQuoted(out, InputKindName(kind));
        out += ": {\"devices_connected\": ";
        AppendU64(out, c.devices_connected);
        out += ", \"polls\": ";
        AppendU64(out, c.polls);
        out += ", \"readings\": ";
        AppendU64(out, c.readings);
        out += ", \"changes\": ";
        AppendU64(out, c.changes);
        out += ", \"disconnects\": ";
        AppendU64(out, c.disconnects);
        out += "}";
        out += (k + 1 < kInputEvidenceKindCount) ? ",\n" : "\n";
    }
    out += "  },\n";
    out += "  \"totals\": {\"devices_connected\": ";
    AppendU64(out, totals[0]);
    out += ", \"polls\": ";
    AppendU64(out, totals[1]);
    out += ", \"readings\": ";
    AppendU64(out, totals[2]);
    out += ", \"changes\": ";
    AppendU64(out, totals[3]);
    out += ", \"disconnects\": ";
    AppendU64(out, totals[4]);
    out += "},\n";
    out += "  \"high_water\": {\"presented_frames\": ";
    AppendU64(out, snapshot.presented_frames);
    out += ", \"changes_recorded\": ";
    AppendU64(out, snapshot.changes_recorded);
    out += ", \"events_in_ring\": ";
    AppendU64(out, static_cast<uint64_t>(snapshot.change_events.size()));
    out += ", \"ring_capacity\": ";
    AppendU64(out, kInputEvidenceChangeRingCapacity);
    out += ", \"max_latency_frames\": ";
    AppendU64(out, max_latency);
    out += "},\n";
    out += "  \"latency_sample_count\": ";
    AppendU64(out, observed);
    out += ",\n";
    out += "  \"latency_samples\": [";
    bool first = true;
    for (const InputChangeEvent& event : snapshot.change_events) {
        if (event.consumer_frame == kInputEvidenceNoFrame) continue;
        const uint64_t frames = event.consumer_frame >= event.read_frame ? event.consumer_frame - event.read_frame : 0;
        out += first ? "\n    " : ",\n    ";
        first = false;
        out += "{\"kind\": ";
        AppendQuoted(out, InputKindName(event.kind));
        out += ", \"sequence\": ";
        AppendU64(out, event.sequence);
        out += ", \"frames\": ";
        AppendU64(out, frames);
        out += "}";
    }
    if (!first) out += "\n  ";
    out += "],\n";
    out += "  \"change_events\": [";
    first = true;
    for (const InputChangeEvent& event : snapshot.change_events) {
        out += first ? "\n    " : ",\n    ";
        first = false;
        out += "{\"kind\": ";
        AppendQuoted(out, InputKindName(event.kind));
        out += ", \"sequence\": ";
        AppendU64(out, event.sequence);
        out += ", \"detail\": ";
        AppendU64(out, event.detail);
        out += ", \"read_frame\": ";
        AppendU64(out, event.read_frame);
        out += ", \"consumer_frame\": ";
        if (event.consumer_frame == kInputEvidenceNoFrame) {
            out += "null";
        } else {
            AppendU64(out, event.consumer_frame);
        }
        out += "}";
    }
    if (!first) out += "\n  ";
    out += "]\n}\n";
    return out;
}

std::string FormatInputEvidenceStatsLine(const InputEvidenceSnapshot& snapshot,
                                         const std::string& document_path) {
    uint64_t devices = 0;
    uint64_t polls = 0;
    uint64_t readings = 0;
    uint64_t changes = 0;
    uint64_t disconnects = 0;
    for (uint32_t k = 0; k < kInputEvidenceKindCount; ++k) {
        devices += snapshot.counts[k].devices_connected;
        polls += snapshot.counts[k].polls;
        readings += snapshot.counts[k].readings;
        changes += snapshot.counts[k].changes;
        disconnects += snapshot.counts[k].disconnects;
    }
    uint64_t samples = 0;
    uint64_t max_latency = 0;
    for (const InputChangeEvent& event : snapshot.change_events) {
        if (event.consumer_frame == kInputEvidenceNoFrame) continue;
        ++samples;
        const uint64_t frames = event.consumer_frame >= event.read_frame ? event.consumer_frame - event.read_frame : 0;
        if (frames > max_latency) max_latency = frames;
    }
    std::string line = "[Blackwall][input-evidence] present=";
    line += snapshot.present ? "yes" : "no";
    line += " devices=";
    AppendU64(line, devices);
    line += " polls=";
    AppendU64(line, polls);
    line += " readings=";
    AppendU64(line, readings);
    line += " changes=";
    AppendU64(line, changes);
    line += " disconnects=";
    AppendU64(line, disconnects);
    line += " latency_samples=";
    AppendU64(line, samples);
    line += " max_latency_frames=";
    AppendU64(line, max_latency);
    line += " presented_frames=";
    AppendU64(line, snapshot.presented_frames);
    line += " document=";
    line += document_path;
    return line;
}

bool WriteInputEvidenceDocument(const std::string& path, const InputEvidenceSnapshot& snapshot,
                                std::string* error) {
    const std::string text = FormatInputEvidenceJson(snapshot);
    const AtomicWriteOutcome outcome = WriteFileAtomicWithRetry(path, text.data(), text.size());
    if (!outcome.ok) {
        if (error != nullptr) {
            char detail[64] = {};
            std::snprintf(detail, sizeof(detail), " (error %lu)", outcome.last_error);
            *error = "cannot write " + path + detail;
        }
        return false;
    }
    return true;
}

}  // namespace blackwall::input
