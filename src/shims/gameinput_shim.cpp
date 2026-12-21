// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/input/gameinput_abi.h"

#include "blackwall/input/input_evidence.h"
#include "gameinput_hid.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>
#include <vector>
namespace {

bool GameInputTraceEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_TRACE");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

constexpr int32_t kS_OK = 0;
constexpr int32_t kS_FALSE = 1;
constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_HANDLE = static_cast<int32_t>(0x80070006u);
constexpr int32_t kE_POINTER = static_cast<int32_t>(0x80004003u);
constexpr int32_t kE_NOTIMPL = static_cast<int32_t>(0x80004001u);
constexpr int32_t kGAMEINPUT_E_READING_NOT_FOUND = static_cast<int32_t>(0x838A0003u);
constexpr int32_t kGAMEINPUT_E_REFERENCE_READING_TOO_OLD = static_cast<int32_t>(0x838A0004u);
// Issue #749: the bounded ring of COM reading snapshots behind next/previous.
constexpr size_t kReadingRingCapacity = 64;
constexpr uint64_t kUnknownDeviceId = 0xFFFFFFFFFFFFFFFFull;

constexpr uint64_t kVirtualGamepadId = 1;
constexpr uint64_t kVirtualKeyboardId = 2;
constexpr uint64_t kVirtualMouseId = 3;
// Issue #943: the id an aggregate device reports; it names no entry in the
// flat device table, which keeps the three virtual devices.
constexpr uint64_t kVirtualAggregateId = 4;
// Issue #943: bound on the dispatcher queue. When full the oldest queued
// delivery is dropped and the next delivery carries the overrun flag.
constexpr size_t kDispatcherQueueCapacity = 64;

// Issue #845: the public header's device-not-found code (0x838A0002); the
// device-disconnected code sits below it at 0x838A0001 and the two reading
// codes follow at 0x838A0003 and 0x838A0004.
constexpr int32_t kGAMEINPUT_E_DEVICE_NOT_FOUND = static_cast<int32_t>(0x838A0002u);
// Exact "1" answers the offline-answerable IGameInput and IGameInputDevice
// slots from the virtual device model; unset or any other value leaves every
// one of them on the named counted E_NOTIMPL refusal. Read at each call.
constexpr const char* kInputDeviceSlotsSwitch = "BLACKWALL_INPUT_DEVICE_SLOTS";
// The report view a virtual device hands out is bounded like an injected raw
// HID report and is read only.
constexpr size_t kDeviceRawReportCapacity = 4096;

bool InputDeviceSlotsEnabled() {
    const char* value = std::getenv(kInputDeviceSlotsSwitch);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

#if defined(_WIN32)
#define BLACKWALL_GI_CALL __stdcall
#else
#define BLACKWALL_GI_CALL
#endif

using GiComFn = intptr_t (BLACKWALL_GI_CALL*)(void*, uintptr_t, uintptr_t, uintptr_t);

struct ReadingEntry {
    uint64_t handle = 0;
    uint64_t device_id = 0;
    uint32_t input_kind = 0;
    uint64_t timestamp_us = 0;
    GAMEINPUT_GAMEPAD_STATE gamepad{};
    std::vector<GAMEINPUT_KEY_STATE> keys;
    GAMEINPUT_MOUSE_STATE mouse{};
    std::vector<uint8_t> raw_report;
};

// Issue #749: one entry of the bounded COM reading ring. Next-reading and
// previous-reading walk it, and a reading callback receives a borrowed snapshot
// of the entry the state change produced.
struct GiReadingRingEntry {
    uint64_t snapshot_index = 0;
    uint64_t device_id = 0;
    uint32_t input_kind = 0;
    uint64_t sequence = 0;
    uint64_t timestamp = 0;
    GAMEINPUT_GAMEPAD_STATE gamepad{};
    std::vector<GAMEINPUT_KEY_STATE> keys;
    GAMEINPUT_MOUSE_STATE mouse{};
    std::vector<uint8_t> raw_report;
};

// One row of the callback table behind RegisterReadingCallback,
// RegisterDeviceCallback and RegisterSystemButtonCallback. StopCallback marks
// the row stopped; UnregisterCallback removes it.
enum GiCallbackType : uint32_t {
    kGiCallbackDevice = 0,
    kGiCallbackReading = 1,
    kGiCallbackSystemButton = 2,
    kGiCallbackKeyboardLayout = 3,
};

struct GiCallbackRecord {
    uint64_t token = 0;
    uint32_t type = 0;
    uintptr_t device = 0;
    uint32_t input_kind = 0;
    uint32_t status_filter = 0;
    uint32_t button_filter = 0;
    float analog_threshold = 0.0f;
    uintptr_t context = 0;
    uintptr_t callback = 0;
    bool stopped = false;
};

// Issue #943: one queued callback delivery behind IGameInputDispatcher. While
// a dispatcher object is held, state-change callbacks are appended here oldest
// first instead of firing inline; Dispatch drains them and StopCallback or
// UnregisterCallback drop the entries their token owns.
struct GiQueuedCallback {
    uint64_t token = 0;
    GiReadingRingEntry reading{};
    bool has_overrun = false;
};

struct GiDispatcherProxy;
struct GiDeviceProxy;

// Issue #850: the poll loop waits on this small control block, which outlives
// the client when a reading callback releases the last reference on the poll
// thread. The thread itself holds only a weak reference to the client.
struct GameInputPollControl {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
};

struct GameInputObject {
    // First field is the COM vtable pointer so real Xbox binaries can call
    // IGameInput methods directly through the pointer returned by GameInputCreate,
    // while synthetic C tests can still treat it as an opaque uint64_t handle.
    const GiComFn* lpVtbl = nullptr;
    std::atomic<uint32_t> ref_count{1};
    std::atomic<uint64_t> next_callback_token{1};
    std::mutex mu;
    std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
    uint64_t next_reading_id = 1;
    std::vector<GAMEINPUT_DEVICE_INFO> devices;
    std::unordered_map<uint64_t, GAMEINPUT_RUMBLE_PARAMS> rumble;
    std::deque<ReadingEntry> history;

    // Issue #749: bounded ring of the most recent COM reading snapshots, the
    // callback table the device callback shares with reading and system button
    // registrations, and the last focus policy a title set.
    std::deque<GiReadingRingEntry> reading_ring;
    uint64_t next_snapshot_index = 1;
    std::unordered_map<uint64_t, GiCallbackRecord> callbacks;
    uint32_t focus_policy = 0;
    // Issue #845: the OEM device support a title enabled through
    // IGameInput::EnableOemDeviceSupport (slot 20), recorded and never applied.
    bool oem_device_support = false;
    uint32_t oem_vendor_id = 0;
    uint32_t oem_product_id = 0;
    uint32_t oem_interface_num = 0;
    uint32_t oem_collection_num = 0;
    uint32_t oem_supported_input = 0;

    // State behind the guest-facing readings (IGameInput::GetCurrentReading).
    bool gamepad_injected = false;
    GAMEINPUT_GAMEPAD_STATE injected_gamepad{};
    // Issue #632: the raw HID bytes behind an injected gamepad state, empty
    // when the state came from the scripted injection or the keyboard map.
    std::vector<uint8_t> injected_raw_report;
    GAMEINPUT_GAMEPAD_STATE last_gamepad{};
    uint64_t gamepad_sequence = 1;

    // The keyboard and mouse readings advance their sequence only when the key
    // set or the mouse state changes, the same way the gamepad reading does.
    std::vector<GAMEINPUT_KEY_STATE> last_keys;
    GAMEINPUT_MOUSE_STATE last_mouse{};
    uint64_t keyboard_sequence = 1;
    uint64_t mouse_sequence = 1;

    // Issue #620: the last state of each kind the scripted C reading path
    // served, so a reading whose state differs from it counts as one state
    // change. Zero is the initial state, the same baseline the COM path uses,
    // and the fields are only touched while the input evidence record is armed.
    GAMEINPUT_GAMEPAD_STATE c_gamepad{};
    std::vector<GAMEINPUT_KEY_STATE> c_keys;
    GAMEINPUT_MOUSE_STATE c_mouse{};

    // Issue #943: the injected keyboard and mouse states, the way
    // gamepad_injected already backs the virtual gamepad, so the COM reading
    // path and the aggregate device carry an injected event.
    bool keyboard_injected = false;
    std::vector<GAMEINPUT_KEY_STATE> injected_keys;
    bool mouse_injected = false;
    GAMEINPUT_MOUSE_STATE injected_mouse{};

    // Issue #943: manual dispatch mode. While at least one dispatcher object
    // is alive, reading callback deliveries queue here oldest first and run on
    // IGameInputDispatcher::Dispatch; the last release returns to automatic
    // dispatch and drains what is left. The aggregate list holds the live
    // aggregate device proxies this client handed out, guarded by its own lock
    // so a device filter never nests under the callback lock.
    std::deque<GiQueuedCallback> dispatcher_queue;
    std::vector<GiDispatcherProxy*> dispatchers;
    std::atomic<uint32_t> live_dispatchers{0};
    std::mutex aggregates_mu;
    std::vector<uintptr_t> aggregates;

    // Issue #850: one poll thread per client, started on the first reading
    // callback when the cadence switch is positive and stopped when the client
    // is destroyed. It samples the virtual device state, records into the same
    // reading ring and fires active reading callbacks through the same path.
    std::weak_ptr<GameInputObject> self_weak;
    std::shared_ptr<GameInputPollControl> poll_control = std::make_shared<GameInputPollControl>();
    std::thread poll_thread;
    bool poll_started = false;

    ~GameInputObject() { RequestPollStop(); }

    void RequestPollStop() {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lk(poll_control->mu);
            poll_control->stop = true;
            to_join = std::move(poll_thread);
        }
        poll_control->cv.notify_all();
        if (!to_join.joinable()) return;
        if (to_join.get_id() == std::this_thread::get_id()) {
            to_join.detach();
        } else {
            to_join.join();
        }
    }

    uint64_t NowUs() const {
        const auto elapsed = std::chrono::steady_clock::now() - start_time;
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()) + 1;
    }

    void PushReading(ReadingEntry entry) {
        entry.handle = next_reading_id++;
        entry.timestamp_us = NowUs();
        history.push_back(std::move(entry));
        if (history.size() > 256) {
            history.pop_front();
        }
    }

    // A snapshot whose state did not move reuses the newest ring entry of the
    // same kind and device, so the ring holds one entry per real state change.
    const GiReadingRingEntry& RecordComReading(const GiReadingRingEntry& candidate) {
        for (auto it = reading_ring.rbegin(); it != reading_ring.rend(); ++it) {
            if (it->input_kind != candidate.input_kind || it->device_id != candidate.device_id) continue;
            if (it->sequence == candidate.sequence) return *it;
            break;
        }
        GiReadingRingEntry entry = candidate;
        entry.snapshot_index = next_snapshot_index++;
        entry.timestamp = NowUs();
        reading_ring.push_back(std::move(entry));
        if (reading_ring.size() > kReadingRingCapacity) {
            reading_ring.pop_front();
        }
        return reading_ring.back();
    }
};

struct InputState {
    std::mutex mu;
    std::unordered_map<uint64_t, std::shared_ptr<GameInputObject>> instances;
};

InputState& State() {
    static InputState s;
    return s;
}

std::shared_ptr<GameInputObject> GetInstance(uint64_t handle) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().instances.find(handle);
    return it == State().instances.end() ? nullptr : it->second;
}

intptr_t BLACKWALL_GI_CALL GiQueryInterface(void* self, uintptr_t /*riid*/, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<GameInputObject*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return kE_POINTER;
    if (!obj) {
        *out = nullptr;
        return kE_INVALIDARG;
    }
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL GiAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<GameInputObject*>(self);
    return obj ? static_cast<intptr_t>(obj->ref_count.fetch_add(1, std::memory_order_relaxed) + 1) : 0;
}

intptr_t BLACKWALL_GI_CALL GiRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<GameInputObject*>(self);
    if (!obj) return 0;
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
        std::shared_ptr<GameInputObject> removed;
        {
            std::lock_guard<std::mutex> lk(State().mu);
            auto it = State().instances.find(reinterpret_cast<uint64_t>(obj));
            if (it != State().instances.end()) {
                removed = std::move(it->second);
                State().instances.erase(it);
            }
        }
        if (removed) removed->RequestPollStop();
    }
    return static_cast<intptr_t>(rem);
}

intptr_t BLACKWALL_GI_CALL GiGetCurrentTimestamp(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<GameInputObject*>(self);
    return obj ? static_cast<intptr_t>(obj->NowUs()) : 0;
}

// ---------------------------------------------------------------------------
// Guest-facing IGameInput, IGameInputDevice and IGameInputReading.
//
// Slot numbers and layouts follow the public GameInput.h declaration order,
// which is also the console's:
//  - IGameInput: 22 slots (0..21). Reading history is 5 GetNextReading and 6
//    GetPreviousReading; the callback table is 8 RegisterReadingCallback,
//    9 RegisterDeviceCallback and 10 RegisterSystemButtonCallback, stopped by
//    12 StopCallback and removed by 13 UnregisterCallback; 21 SetFocusPolicy.
//  - device: 22 slots (0..21). Slot 3 returns a pointer to the device
//    information, slot 4 the status bits, slot 5 fills a 20-byte battery state
//    and slot 21 releases exclusive raw access.
//  - reading: slots 3..24 follow the public GameInput.h order: slot 14 counts
//    the keys a keyboard reading carries, slot 15 copies them, slot 16 copies
//    the 40-byte mouse state, and slot 22 copies the 28-byte gamepad state and
//    returns true. Slots 25..28 exist on the console only and are not
//    identified.
//  - the title reads three things from the device information: the 32-byte
//    device id at +0x20, the supported input kinds at +0x68 (it tests the
//    gamepad bit, 0x40000) and at +0x130 a pointer to a string whose
//    characters are at +8.
// The console objects answer QueryInterface for IUnknown and IAgileObject.
// ---------------------------------------------------------------------------

constexpr int32_t kE_NOINTERFACE = static_cast<int32_t>(0x80004002u);
constexpr int32_t kE_OUTOFMEMORY = static_cast<int32_t>(0x8007000Eu);

struct GiGuid {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t d4[8];
};
constexpr GiGuid kIidIUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr GiGuid kIidIAgileObject = {0x94EA2B94u, 0xE9CCu, 0x49E0u, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};
constexpr GiGuid kIidIGameInputDevice = {0x31DD86FBu, 0x4C1Bu, 0x408Au, {0x86, 0x8F, 0x43, 0x9B, 0x3C, 0xD4, 0x71, 0x25}};
constexpr GiGuid kIidIGameInputReading = {0x2156947Au, 0xE1FAu, 0x4DE0u, {0xA3, 0x0B, 0xD8, 0x12, 0x93, 0x1D, 0xBD, 0x8D}};
constexpr GiGuid kIidIGameInputRawDeviceReport = {0x61F08CF1u, 0x1FFCu, 0x40CAu, {0xA2, 0xB8, 0xE1, 0xAB, 0x8B, 0xC5, 0xB6, 0xDC}};
constexpr GiGuid kIidIGameInputDispatcher = {0x415EED2Eu, 0x98CBu, 0x42C2u, {0x8F, 0x28, 0xB9, 0x46, 0x01, 0x07, 0x4E, 0x31}};

bool GiGuidIs(uintptr_t riid, const GiGuid& guid) {
    return riid && std::memcmp(reinterpret_cast<const void*>(riid), &guid, sizeof(guid)) == 0;
}

constexpr size_t kDeviceInfoSize = 0x180;
constexpr size_t kInfoOffVendorId = 0x04;        // public header layout, not read by the test title
constexpr size_t kInfoOffProductId = 0x06;       // public header layout, not read by the test title
constexpr size_t kInfoOffDeviceId = 0x20;        // 32 bytes
constexpr size_t kInfoOffSupportedInput = 0x68;
constexpr size_t kInfoOffName = 0x130;
constexpr uint32_t kDeviceConnected = 0x1u;
constexpr uint32_t kDeviceInputEnabled = 0x2u;
constexpr uint32_t kPadStatus = kDeviceConnected | kDeviceInputEnabled;
constexpr uint32_t kPadSupportedInput =
    GAMEINPUT_KIND_GAMEPAD | GAMEINPUT_KIND_CONTROLLER_BUTTON | GAMEINPUT_KIND_CONTROLLER_AXIS;

struct GiString {
    uint32_t size_in_bytes;
    uint32_t code_point_count;
    const char* data;
};

struct GiDeviceProxy {
    const GiComFn* lpVtbl = nullptr;
    std::atomic<uint32_t> ref_count{1};
    std::atomic<bool> input_synchronized{false};
    uint64_t device_id = 0;
    GiString name{};
    alignas(8) uint8_t info[kDeviceInfoSize] = {};
    // Issue #943: set only on an aggregate device proxy. It keeps the client
    // that made it alive so a late release still unregisters from a live owner;
    // the three process-lifetime virtual devices leave it empty.
    std::shared_ptr<GameInputObject> owner;
};

// Issue #943: one live IGameInputDispatcher reference. Holding one switches
// the client to manual dispatch and releasing the last one returns it to the
// automatic poll-path delivery.
struct GiDispatcherProxy {
    const GiComFn* lpVtbl = nullptr;
    std::atomic<uint32_t> ref_count{1};
    std::shared_ptr<GameInputObject> owner;
#if defined(_WIN32)
    HANDLE wait_event = nullptr;
#endif
};

struct GiReadingProxy {
    const GiComFn* lpVtbl = nullptr;
    std::atomic<uint32_t> ref_count{1};
    uint32_t input_kind = 0;
    uint64_t device_id = 0;
    uint64_t sequence = 0;
    uint64_t timestamp = 0;
    // Issue #749: the ring entry this reading was copied from, which is what
    // next-reading and previous-reading walk from.
    uint64_t snapshot_index = 0;
    GAMEINPUT_GAMEPAD_STATE gamepad{};
    std::vector<GAMEINPUT_KEY_STATE> keys;
    GAMEINPUT_MOUSE_STATE mouse{};
    // Issue #632: the raw input report bytes ([report id, payload...]) the
    // snapshot was built from, empty for a reading with no raw report.
    std::vector<uint8_t> raw_report;
};

// One COM raw-report view over a reading snapshot. GetRawReport returns a new
// object each call, so two calls answer the same bytes and release separately.
struct GiRawReportProxy {
    const GiComFn* lpVtbl = nullptr;
    std::atomic<uint32_t> ref_count{1};
    uint64_t device_id = 0;
    // GameInputRawDeviceReportInfo layout from the public header: kind, id,
    // size, item count, items pointer. No parsed items are kept.
    int32_t kind = 0;  // GameInputRawInputReport
    uint32_t report_id = 0;
    uint32_t size = 0;
    uint32_t item_count = 0;
    const void* items = nullptr;
    // Issue #845: a report view a virtual device hands out is a read-only copy,
    // so a raw data write through it changes nothing.
    bool read_only = false;
    std::vector<uint8_t> data;
};

static_assert(sizeof(GAMEINPUT_GAMEPAD_STATE) == 0x1c, "the console copies 28 bytes of gamepad state");
static_assert(sizeof(GAMEINPUT_MOUSE_STATE) == 40, "the console copies 40 bytes of mouse state");

GiDeviceProxy& VirtualGamepad();
GiDeviceProxy& VirtualKeyboard();
GiDeviceProxy& VirtualMouse();
GiDeviceProxy& VirtualDeviceFor(uint64_t device_id);

intptr_t BLACKWALL_GI_CALL DevQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return kE_POINTER;
    *out = nullptr;
    if (!GiGuidIs(riid, kIidIUnknown) && !GiGuidIs(riid, kIidIAgileObject) &&
        !GiGuidIs(riid, kIidIGameInputDevice)) {
        return kE_NOINTERFACE;
    }
    static_cast<GiDeviceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL DevAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<GiDeviceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

// The virtual gamepad lives as long as the process: the count is kept for
// the guest's benefit and never drops below the reference this DLL holds.
intptr_t BLACKWALL_GI_CALL DevRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto& count = static_cast<GiDeviceProxy*>(self)->ref_count;
    uint32_t current = count.load(std::memory_order_relaxed);
    while (current > 1 && !count.compare_exchange_weak(current, current - 1, std::memory_order_acq_rel)) {
    }
    return static_cast<intptr_t>(current > 1 ? current - 1 : 1);
}

intptr_t BLACKWALL_GI_CALL DevGetDeviceInfo(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return reinterpret_cast<intptr_t>(static_cast<GiDeviceProxy*>(self)->info);
}

intptr_t BLACKWALL_GI_CALL DevGetDeviceStatus(void*, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(kPadStatus);
}

// The console DLL writes the same constant answer: zero charge figures and
// a status of -1.
intptr_t BLACKWALL_GI_CALL DevGetBatteryState(void*, uintptr_t out_state, uintptr_t, uintptr_t) {
    if (out_state) {
        auto* fields = reinterpret_cast<uint32_t*>(out_state);
        fields[0] = fields[1] = fields[2] = fields[3] = 0;
        fields[4] = 0xFFFFFFFFu;
    }
    return 0;
}

// The XInput slot of the host controller in use: found by ReadHostGamepad,
// and where rumble is sent.
std::atomic<uint32_t> g_host_pad_slot{0};

// Slot 10 by the public GameInput.h order, which also has 18 device methods.
// XInput only drives the two main motors; the trigger motors are dropped.
intptr_t BLACKWALL_GI_CALL DevSetRumbleState(void*, uintptr_t params, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    struct Vibration {
        uint16_t low, high;
    };
    using XInputSetStateFn = DWORD (WINAPI*)(DWORD, Vibration*);
    static const XInputSetStateFn set_state = [] {
        const HMODULE module = LoadLibraryW(L"xinput1_4.dll");
        return module ? reinterpret_cast<XInputSetStateFn>(
                            reinterpret_cast<void*>(GetProcAddress(module, "XInputSetState")))
                      : nullptr;
    }();
    if (params != 0 && params < 0x10000) return 0;  // not a pointer
    Vibration v{};
    if (params) {
        const auto* p = reinterpret_cast<const GAMEINPUT_RUMBLE_PARAMS*>(params);
        const auto motor = [](float f) {
            return static_cast<uint16_t>(std::clamp(f, 0.0f, 1.0f) * 65535.0f + 0.5f);
        };
        v.low = motor(p->LowFrequency);
        v.high = motor(p->HighFrequency);
    }
    if (set_state) set_state(g_host_pad_slot.load(), &v);
    if (params) blackwall::gameinput::SendHidRumble(*reinterpret_cast<const GAMEINPUT_RUMBLE_PARAMS*>(params));
#else
    (void)params;
#endif
    return 0;
}

// The public IGameInputDevice slot names for the 22-slot table this shim
// installs. An unsupported method answers the named E_NOTIMPL refusal and bumps
// the process-wide refusal counter so a run can say how often it was asked.
constexpr const char* kDeviceSlotNames[] = {
    "GetDeviceInfo",
    "GetDeviceStatus",
    "GetBatteryState",
    "CreateForceFeedbackEffect",
    "IsForceFeedbackMotorPoweredOn",
    "SetForceFeedbackMotorGain",
    "SetHapticMotorState",
    "SetRumbleState",
    "SetInputSynchronizationState",
    "SendInputSynchronizationHint",
    "PowerOff",
    "CreateRawDeviceReport",
    "GetRawDeviceFeature",
    "SetRawDeviceFeature",
    "SendRawDeviceOutput",
    "SendRawDeviceOutputWithResponse",
    "ExecuteRawDeviceIoControl",
    "AcquireExclusiveRawDeviceAccess",
    "ReleaseExclusiveRawDeviceAccess",
};

const char* DeviceSlotName(int slot) {
    return slot >= 3 && slot <= 21 ? kDeviceSlotNames[slot - 3] : "unknown";
}

std::atomic<uint64_t> g_device_refusals{0};

template <int Slot>
intptr_t BLACKWALL_GI_CALL DevTracedSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    const uint64_t count = g_device_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInputDevice::" << DeviceSlotName(Slot) << " (slot " << Slot
                  << ", a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3 << std::dec
                  << ") -> E_NOTIMPL (#" << count << ")\n";
    }
    return kE_NOTIMPL;
}

// Issue #845: the device slots answered from the virtual device model once the
// switch is armed. Defined after the raw report proxy they build.
intptr_t BLACKWALL_GI_CALL DevCreateRawDeviceReport(void*, uint32_t, uint32_t, uintptr_t);
intptr_t BLACKWALL_GI_CALL DevGetRawDeviceFeature(void*, uint32_t, uintptr_t);
intptr_t BLACKWALL_GI_CALL DevSetRawDeviceFeature(void*, uintptr_t);

// The virtual controller advertises no force feedback motors, so a motor is
// never powered and a gain write has nothing to change.
intptr_t BLACKWALL_GI_CALL DevIsForceFeedbackMotorPoweredOn(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 0;
}

intptr_t BLACKWALL_GI_CALL DevSetForceFeedbackMotorGain(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 0;
}

// Input synchronization is a void call whose state the device keeps.
intptr_t BLACKWALL_GI_CALL DevSetInputSynchronizationState(void* self, uintptr_t enabled, uintptr_t, uintptr_t) {
    static_cast<GiDeviceProxy*>(self)->input_synchronized.store(enabled != 0, std::memory_order_relaxed);
    return 0;
}

intptr_t BLACKWALL_GI_CALL DevSendInputSynchronizationHint(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 0;
}

// The virtual devices are process-lifetime handles; a power-off request is
// accepted and leaves them available.
intptr_t BLACKWALL_GI_CALL DevPowerOff(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 0;
}

// Raw device access is not supported by the virtual devices: the refusal is a
// bool, logged and counted when traced.
intptr_t BLACKWALL_GI_CALL DevAcquireExclusiveRawDeviceAccess(void*, uintptr_t, uintptr_t, uintptr_t) {
    const uint64_t count = g_device_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInputDevice::AcquireExclusiveRawDeviceAccess (slot 20) -> false (#"
                  << count << ")\n";
    }
    return 0;
}

// Issue #749: exclusive raw access is never acquired, so the void release the
// public device table ends with is accepted and traced.
intptr_t BLACKWALL_GI_CALL DevReleaseExclusiveRawDeviceAccess(void*, uintptr_t, uintptr_t, uintptr_t) {
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInputDevice::ReleaseExclusiveRawDeviceAccess (slot 21)\n";
    }
    return 0;
}

template <size_t... Is>
constexpr std::array<GiComFn, sizeof...(Is) + 3> MakeDeviceVtable(std::index_sequence<Is...>) {
    return {&DevQueryInterface, &DevAddRef, &DevRelease, &DevTracedSlot<static_cast<int>(Is + 3)>...};
}

std::array<GiComFn, 22> BuildDeviceVtable() {
    auto vtbl = MakeDeviceVtable(std::make_index_sequence<19>{});
    vtbl[3] = &DevGetDeviceInfo;
    vtbl[4] = &DevGetDeviceStatus;
    vtbl[5] = &DevGetBatteryState;
    vtbl[7] = &DevIsForceFeedbackMotorPoweredOn;
    vtbl[8] = &DevSetForceFeedbackMotorGain;
    vtbl[10] = &DevSetRumbleState;
    vtbl[11] = &DevSetInputSynchronizationState;
    vtbl[12] = &DevSendInputSynchronizationHint;
    vtbl[13] = &DevPowerOff;
    vtbl[14] = reinterpret_cast<GiComFn>(&DevCreateRawDeviceReport);
    vtbl[15] = reinterpret_cast<GiComFn>(&DevGetRawDeviceFeature);
    vtbl[16] = reinterpret_cast<GiComFn>(&DevSetRawDeviceFeature);
    vtbl[20] = &DevAcquireExclusiveRawDeviceAccess;
    vtbl[21] = &DevReleaseExclusiveRawDeviceAccess;
    return vtbl;
}

const auto kGiDeviceVtbl = BuildDeviceVtable();

// One device information block, laid out the way the console writes it: the
// 32-byte device id at +0x20, the supported input kinds at +0x68 and, at
// +0x130, a pointer to the length-prefixed name this proxy also owns.
GiDeviceProxy* MakeVirtualDevice(
    const char* name, const char* id, uint16_t vendor, uint16_t product, uint32_t supported,
    uint64_t device_id) {
    auto* d = new GiDeviceProxy();
    d->lpVtbl = kGiDeviceVtbl.data();
    d->device_id = device_id;
    const size_t name_len = std::strlen(name);
    d->name.size_in_bytes = static_cast<uint32_t>(name_len);
    d->name.code_point_count = static_cast<uint32_t>(name_len);
    d->name.data = name;
    std::memcpy(d->info + kInfoOffVendorId, &vendor, sizeof(vendor));
    std::memcpy(d->info + kInfoOffProductId, &product, sizeof(product));
    std::memcpy(d->info + kInfoOffDeviceId, id, std::min<size_t>(std::strlen(id), 32));
    std::memcpy(d->info + kInfoOffSupportedInput, &supported, sizeof(supported));
    const GiString* name_ptr = &d->name;
    std::memcpy(d->info + kInfoOffName, &name_ptr, sizeof(name_ptr));
    return d;
}

GiDeviceProxy& VirtualGamepad() {
    static GiDeviceProxy* const device =
        MakeVirtualDevice("Blackwall Virtual Gamepad", "Blackwall.VirtualGamepad.0", 0x045Eu, 0x0B12u,
                          kPadSupportedInput, kVirtualGamepadId);
    return *device;
}

// The keyboard and mouse are their own devices on the console, and a title that
// asks GetCurrentReading for one of those kinds reads the state through that
// device. They carry the same vendor and product ids the flat device table
// reports.
GiDeviceProxy& VirtualKeyboard() {
    static GiDeviceProxy* const device =
        MakeVirtualDevice("Blackwall Virtual Keyboard", "Blackwall.VirtualKeyboard.0", 0x045Eu, 0x0001u,
                          GAMEINPUT_KIND_KEYBOARD, kVirtualKeyboardId);
    return *device;
}

GiDeviceProxy& VirtualMouse() {
    static GiDeviceProxy* const device =
        MakeVirtualDevice("Blackwall Virtual Mouse", "Blackwall.VirtualMouse.0", 0x045Eu, 0x0002u,
                          GAMEINPUT_KIND_MOUSE, kVirtualMouseId);
    return *device;
}

GiDeviceProxy& VirtualDeviceFor(uint64_t device_id) {
    if (device_id == kVirtualKeyboardId) return VirtualKeyboard();
    if (device_id == kVirtualMouseId) return VirtualMouse();
    return VirtualGamepad();
}

// ---------------------------------------------------------------------------
// Issue #943: the aggregate device. There is one virtual device per kind, so
// an aggregate created with a supported kind presents the union of the three:
// its device information advertises every virtual kind, and the reading and
// state calls resolve the requested kind to the matching virtual device entry.
// The proxy is reference counted and owned by the client that created it.
// ---------------------------------------------------------------------------

constexpr uint32_t kVirtualAggregateKinds =
    kPadSupportedInput | GAMEINPUT_KIND_KEYBOARD | GAMEINPUT_KIND_MOUSE;

bool IsAggregateDevicePointer(GameInputObject* obj, uintptr_t device) {
    if (!obj || device == 0) return false;
    std::lock_guard<std::mutex> lk(obj->aggregates_mu);
    const auto& list = obj->aggregates;
    return std::find(list.begin(), list.end(), device) != list.end();
}

// A device filter of zero means any virtual device, the device pointer itself
// narrows to that device, and an aggregate device pointer matches every
// virtual device entry it presents.
bool ReadingFilterDeviceMatches(GameInputObject* obj, uintptr_t filter, uintptr_t device_ptr) {
    if (filter == 0 || filter == device_ptr) return true;
    return IsAggregateDevicePointer(obj, filter);
}

intptr_t BLACKWALL_GI_CALL AggQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return kE_POINTER;
    *out = nullptr;
    if (!GiGuidIs(riid, kIidIUnknown) && !GiGuidIs(riid, kIidIAgileObject) &&
        !GiGuidIs(riid, kIidIGameInputDevice)) {
        return kE_NOINTERFACE;
    }
    static_cast<GiDeviceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL AggAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<GiDeviceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GI_CALL AggRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* device = static_cast<GiDeviceProxy*>(self);
    const uint32_t remaining = device->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        const std::shared_ptr<GameInputObject> owner = device->owner;
        if (owner) {
            std::lock_guard<std::mutex> lk(owner->aggregates_mu);
            auto& list = owner->aggregates;
            const uintptr_t address = reinterpret_cast<uintptr_t>(device);
            list.erase(std::remove(list.begin(), list.end(), address), list.end());
        }
        delete device;
    }
    return static_cast<intptr_t>(remaining);
}

std::array<GiComFn, 22> BuildAggregateDeviceVtable() {
    std::array<GiComFn, 22> vtbl = kGiDeviceVtbl;
    vtbl[0] = &AggQueryInterface;
    vtbl[1] = &AggAddRef;
    vtbl[2] = &AggRelease;
    return vtbl;
}

const auto kGiAggregateDeviceVtbl = BuildAggregateDeviceVtable();

GiDeviceProxy* MakeVirtualAggregate(const std::shared_ptr<GameInputObject>& owner) {
    auto* d = new (std::nothrow) GiDeviceProxy();
    if (!d) return nullptr;
    d->lpVtbl = kGiAggregateDeviceVtbl.data();
    d->device_id = kVirtualAggregateId;
    d->owner = owner;
    static constexpr char kName[] = "Blackwall Virtual Aggregate Device";
    static constexpr char kId[] = "Blackwall.VirtualAggregate.0";
    const size_t name_len = sizeof(kName) - 1;
    d->name.size_in_bytes = static_cast<uint32_t>(name_len);
    d->name.code_point_count = static_cast<uint32_t>(name_len);
    d->name.data = kName;
    const uint16_t vendor = 0x045Eu;
    const uint16_t product = 0x0000u;
    const uint32_t supported = kVirtualAggregateKinds;
    std::memcpy(d->info + kInfoOffVendorId, &vendor, sizeof(vendor));
    std::memcpy(d->info + kInfoOffProductId, &product, sizeof(product));
    std::memcpy(d->info + kInfoOffDeviceId, kId, std::min<size_t>(std::strlen(kId), 32));
    std::memcpy(d->info + kInfoOffSupportedInput, &supported, sizeof(supported));
    const GiString* name_ptr = &d->name;
    std::memcpy(d->info + kInfoOffName, &name_ptr, sizeof(name_ptr));
    return d;
}

// ---------------------------------------------------------------------------
// IGameInputRawDeviceReport over a reading's raw HID bytes.
// ---------------------------------------------------------------------------

intptr_t BLACKWALL_GI_CALL ReadRawQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return kE_POINTER;
    *out = nullptr;
    if (!GiGuidIs(riid, kIidIUnknown) && !GiGuidIs(riid, kIidIAgileObject) &&
        !GiGuidIs(riid, kIidIGameInputRawDeviceReport)) {
        return kE_NOINTERFACE;
    }
    static_cast<GiRawReportProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL ReadRawAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<GiRawReportProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GI_CALL ReadRawRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* report = static_cast<GiRawReportProxy*>(self);
    const uint32_t remaining = report->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) delete report;
    return static_cast<intptr_t>(remaining);
}

intptr_t BLACKWALL_GI_CALL ReadRawGetDevice(void* self, uintptr_t out_device, uintptr_t, uintptr_t) {
    if (out_device) {
        GiDeviceProxy& device = VirtualDeviceFor(static_cast<GiRawReportProxy*>(self)->device_id);
        device.ref_count.fetch_add(1, std::memory_order_relaxed);
        *reinterpret_cast<void**>(out_device) = &device;
    }
    return 0;
}

intptr_t BLACKWALL_GI_CALL ReadRawGetReportInfo(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* report = static_cast<GiRawReportProxy*>(self);
    return reinterpret_cast<intptr_t>(&report->kind);
}

intptr_t BLACKWALL_GI_CALL ReadRawGetRawDataSize(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(static_cast<GiRawReportProxy*>(self)->data.size());
}

intptr_t BLACKWALL_GI_CALL ReadRawGetRawData(void* self, uintptr_t buffer_size, uintptr_t buffer, uintptr_t) {
    auto* report = static_cast<GiRawReportProxy*>(self);
    if (!buffer || buffer_size == 0) return 0;
    const size_t n = std::min<size_t>(buffer_size, report->data.size());
    if (n > 0) std::memcpy(reinterpret_cast<void*>(buffer), report->data.data(), n);
    return static_cast<intptr_t>(n);
}

intptr_t BLACKWALL_GI_CALL ReadRawSetRawData(void* self, uintptr_t buffer_size, uintptr_t buffer, uintptr_t) {
    auto* report = static_cast<GiRawReportProxy*>(self);
    if (report->read_only) return 0;
    if (!buffer || buffer_size != report->data.size()) return 0;
    if (buffer_size > 0) std::memcpy(report->data.data(), reinterpret_cast<const void*>(buffer), buffer_size);
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadRawGetItemValue(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 0;
}

intptr_t BLACKWALL_GI_CALL ReadRawSetItemValue(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 0;
}

intptr_t BLACKWALL_GI_CALL ReadRawResetItemValue(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 0;
}

intptr_t BLACKWALL_GI_CALL ReadRawResetAllItems(void*, uintptr_t, uintptr_t, uintptr_t) {
    return 1;
}

constexpr std::array<GiComFn, 12> BuildRawReportVtable() {
    return {
        &ReadRawQueryInterface,
        &ReadRawAddRef,
        &ReadRawRelease,
        &ReadRawGetDevice,
        &ReadRawGetReportInfo,
        &ReadRawGetRawDataSize,
        &ReadRawGetRawData,
        &ReadRawSetRawData,
        &ReadRawGetItemValue,
        &ReadRawSetItemValue,
        &ReadRawResetItemValue,
        &ReadRawResetAllItems,
    };
}

const std::array<GiComFn, 12> kGiRawReportVtbl = BuildRawReportVtable();

// ---------------------------------------------------------------------------
// Issue #845: the raw device report and feature slots of IGameInputDevice.
// The virtual pad keeps the bytes of its last injected raw HID report; the
// keyboard and mouse carry none. A report handed out for a device is a bounded
// read-only copy of those bytes, so no caller can write through it.
// ---------------------------------------------------------------------------

struct PadRawReportStore {
    std::mutex mu;
    std::vector<uint8_t> bytes;
};

PadRawReportStore& PadRawReports() {
    static PadRawReportStore store;
    return store;
}

std::vector<uint8_t> DeviceRawReportBytes(uint64_t device_id) {
    if (device_id != kVirtualGamepadId) return {};
    std::lock_guard<std::mutex> lk(PadRawReports().mu);
    return PadRawReports().bytes;
}

GiRawReportProxy* MakeDeviceReportView(uint64_t device_id, uint32_t report_id, int32_t kind) {
    auto* report = new (std::nothrow) GiRawReportProxy();
    if (!report) return nullptr;
    report->lpVtbl = kGiRawReportVtbl.data();
    report->device_id = device_id;
    report->kind = kind;
    report->report_id = report_id;
    report->read_only = true;
    report->data = DeviceRawReportBytes(device_id);
    if (report->data.size() > kDeviceRawReportCapacity) report->data.resize(kDeviceRawReportCapacity);
    report->size = static_cast<uint32_t>(report->data.size());
    return report;
}

// The public GameInputRawDeviceReportKind value for a feature report.
constexpr int32_t kRawFeatureReport = 2;

// CreateRawDeviceReport(reportId, reportKind, report) and
// GetRawDeviceFeature(reportId, report) answer the same bounded read-only view
// of the virtual pad's raw report bytes.
template <int Slot>
intptr_t MakeDeviceReportSlot(void* self, uint32_t report_id, uintptr_t out_report, int32_t kind) {
    if (!InputDeviceSlotsEnabled()) return DevTracedSlot<Slot>(self, report_id, out_report, 0);
    auto** out = reinterpret_cast<void**>(out_report);
    if (!out) return kE_INVALIDARG;
    *out = nullptr;
    GiRawReportProxy* report = MakeDeviceReportView(static_cast<GiDeviceProxy*>(self)->device_id, report_id, kind);
    if (!report) return kE_OUTOFMEMORY;
    *out = report;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL DevCreateRawDeviceReport(void* self, uint32_t report_id, uint32_t report_kind,
                                                    uintptr_t out_report) {
    return MakeDeviceReportSlot<14>(self, report_id, out_report, static_cast<int32_t>(report_kind));
}

intptr_t BLACKWALL_GI_CALL DevGetRawDeviceFeature(void* self, uint32_t report_id, uintptr_t out_report) {
    return MakeDeviceReportSlot<15>(self, report_id, out_report, kRawFeatureReport);
}

// SetRawDeviceFeature(report): the view is read only, so a write is accepted
// and changes nothing.
intptr_t BLACKWALL_GI_CALL DevSetRawDeviceFeature(void* self, uintptr_t report) {
    if (!InputDeviceSlotsEnabled()) return DevTracedSlot<16>(self, report, 0, 0);
    if (report == 0) return kE_INVALIDARG;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInputDevice::SetRawDeviceFeature (slot 16) accepted on the read-only "
                     "virtual device view\n";
    }
    (void)self;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL ReadQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return kE_POINTER;
    *out = nullptr;
    if (!GiGuidIs(riid, kIidIUnknown) && !GiGuidIs(riid, kIidIAgileObject) &&
        !GiGuidIs(riid, kIidIGameInputReading)) {
        return kE_NOINTERFACE;
    }
    static_cast<GiReadingProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL ReadAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<GiReadingProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GI_CALL ReadRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    const uint32_t remaining = reading->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) delete reading;
    return static_cast<intptr_t>(remaining);
}

intptr_t BLACKWALL_GI_CALL ReadGetInputKind(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(static_cast<GiReadingProxy*>(self)->input_kind);
}

intptr_t BLACKWALL_GI_CALL ReadGetSequenceNumber(void* self, uintptr_t input_kind, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    return (static_cast<uint32_t>(input_kind) & reading->input_kind) ? static_cast<intptr_t>(reading->sequence) : 0;
}

intptr_t BLACKWALL_GI_CALL ReadGetTimestamp(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(static_cast<GiReadingProxy*>(self)->timestamp);
}

intptr_t BLACKWALL_GI_CALL ReadGetDevice(void* self, uintptr_t out_device, uintptr_t, uintptr_t) {
    if (out_device) {
        GiDeviceProxy& device = VirtualDeviceFor(static_cast<GiReadingProxy*>(self)->device_id);
        device.ref_count.fetch_add(1, std::memory_order_relaxed);
        *reinterpret_cast<void**>(out_device) = &device;
    }
    return 0;
}

// Issue #632: the reading getters answer from the same snapshot in the
// public IGameInputReading declaration order. A kind the reading does not carry
// answers 0 or false rather than inventing a value.

constexpr uint32_t kGamepadButtonBits[GAMEINPUT_CONTROLLER_BUTTON_COUNT] = {
    GAMEINPUT_GAMEPAD_MENU,
    GAMEINPUT_GAMEPAD_VIEW,
    GAMEINPUT_GAMEPAD_A,
    GAMEINPUT_GAMEPAD_B,
    GAMEINPUT_GAMEPAD_X,
    GAMEINPUT_GAMEPAD_Y,
    GAMEINPUT_GAMEPAD_DPAD_UP,
    GAMEINPUT_GAMEPAD_DPAD_DOWN,
    GAMEINPUT_GAMEPAD_DPAD_LEFT,
    GAMEINPUT_GAMEPAD_DPAD_RIGHT,
    GAMEINPUT_GAMEPAD_LEFT_SHOULDER,
    GAMEINPUT_GAMEPAD_RIGHT_SHOULDER,
    GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK,
    GAMEINPUT_GAMEPAD_RIGHT_THUMBSTICK,
};

bool IsGamepadReading(const GiReadingProxy* reading) {
    return reading && (reading->input_kind & GAMEINPUT_KIND_GAMEPAD) != 0;
}

int32_t SwitchPositionFromGamepad(uint32_t buttons) {
    const bool up = (buttons & GAMEINPUT_GAMEPAD_DPAD_UP) != 0;
    const bool down = (buttons & GAMEINPUT_GAMEPAD_DPAD_DOWN) != 0;
    const bool left = (buttons & GAMEINPUT_GAMEPAD_DPAD_LEFT) != 0;
    const bool right = (buttons & GAMEINPUT_GAMEPAD_DPAD_RIGHT) != 0;
    if (up && right) return GAMEINPUT_SWITCH_UP_RIGHT;
    if (down && right) return GAMEINPUT_SWITCH_DOWN_RIGHT;
    if (down && left) return GAMEINPUT_SWITCH_DOWN_LEFT;
    if (up && left) return GAMEINPUT_SWITCH_UP_LEFT;
    if (up) return GAMEINPUT_SWITCH_UP;
    if (down) return GAMEINPUT_SWITCH_DOWN;
    if (left) return GAMEINPUT_SWITCH_LEFT;
    if (right) return GAMEINPUT_SWITCH_RIGHT;
    return GAMEINPUT_SWITCH_CENTER;
}

intptr_t BLACKWALL_GI_CALL ReadGetRawReport(void* self, uintptr_t out_report, uintptr_t, uintptr_t) {
    auto** out = reinterpret_cast<void**>(out_report);
    if (!out) return 0;
    *out = nullptr;
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (reading->raw_report.empty()) return 0;
    auto* report = new (std::nothrow) GiRawReportProxy();
    if (!report) return 0;
    report->lpVtbl = kGiRawReportVtbl.data();
    report->device_id = reading->device_id;
    report->report_id = reading->raw_report[0];
    report->size = static_cast<uint32_t>(reading->raw_report.size());
    report->data = reading->raw_report;
    *out = report;
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadGetControllerAxisCount(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return IsGamepadReading(static_cast<GiReadingProxy*>(self)) ? GAMEINPUT_CONTROLLER_AXIS_COUNT : 0;
}

intptr_t BLACKWALL_GI_CALL ReadGetControllerAxisState(void* self, uintptr_t count, uintptr_t array, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!IsGamepadReading(reading) || !array || count == 0) return 0;
    const float axes[GAMEINPUT_CONTROLLER_AXIS_COUNT] = {
        reading->gamepad.LeftTrigger,
        reading->gamepad.RightTrigger,
        reading->gamepad.LeftThumbstickX,
        reading->gamepad.LeftThumbstickY,
        reading->gamepad.RightThumbstickX,
        reading->gamepad.RightThumbstickY,
    };
    const size_t n = std::min<size_t>(count, GAMEINPUT_CONTROLLER_AXIS_COUNT);
    std::memcpy(reinterpret_cast<void*>(array), axes, n * sizeof(float));
    return static_cast<intptr_t>(n);
}

intptr_t BLACKWALL_GI_CALL ReadGetControllerButtonCount(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return IsGamepadReading(static_cast<GiReadingProxy*>(self)) ? GAMEINPUT_CONTROLLER_BUTTON_COUNT : 0;
}

intptr_t BLACKWALL_GI_CALL ReadGetControllerButtonState(void* self, uintptr_t count, uintptr_t array, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!IsGamepadReading(reading) || !array || count == 0) return 0;
    auto* out = reinterpret_cast<bool*>(array);
    const size_t n = std::min<size_t>(count, GAMEINPUT_CONTROLLER_BUTTON_COUNT);
    for (size_t i = 0; i < n; ++i) {
        out[i] = (reading->gamepad.Buttons & kGamepadButtonBits[i]) != 0;
    }
    return static_cast<intptr_t>(n);
}

intptr_t BLACKWALL_GI_CALL ReadGetControllerSwitchCount(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return IsGamepadReading(static_cast<GiReadingProxy*>(self)) ? GAMEINPUT_CONTROLLER_SWITCH_COUNT : 0;
}

intptr_t BLACKWALL_GI_CALL ReadGetControllerSwitchState(void* self, uintptr_t count, uintptr_t array, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!IsGamepadReading(reading) || !array || count == 0) return 0;
    auto* out = reinterpret_cast<int32_t*>(array);
    out[0] = SwitchPositionFromGamepad(reading->gamepad.Buttons);
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadGetKeyCount(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(static_cast<GiReadingProxy*>(self)->keys.size());
}

// GetKeyState(count, array): copies at most `count` key states and returns how
// many it wrote, which is what the public reading does.
intptr_t BLACKWALL_GI_CALL ReadGetKeyState(void* self, uintptr_t count, uintptr_t array, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    const size_t n = std::min<size_t>(count, reading->keys.size());
    if (array && n > 0) {
        std::memcpy(reinterpret_cast<void*>(array), reading->keys.data(), n * sizeof(GAMEINPUT_KEY_STATE));
    }
    return static_cast<intptr_t>(n);
}

// GetMouseState(state): true only for a mouse reading, which is the only kind
// that carries the 40-byte state.
intptr_t BLACKWALL_GI_CALL ReadGetMouseState(void* self, uintptr_t out_state, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!out_state || (reading->input_kind & GAMEINPUT_KIND_MOUSE) == 0) return 0;
    std::memcpy(reinterpret_cast<void*>(out_state), &reading->mouse, sizeof(GAMEINPUT_MOUSE_STATE));
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadGetArcadeStickState(void* self, uintptr_t out_state, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!out_state || (reading->input_kind & GAMEINPUT_KIND_ARCADE_STICK) == 0) return 0;
    GAMEINPUT_ARCADE_STICK_STATE state{};
    std::memcpy(reinterpret_cast<void*>(out_state), &state, sizeof(state));
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadGetFlightStickState(void* self, uintptr_t out_state, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!out_state || (reading->input_kind & GAMEINPUT_KIND_FLIGHT_STICK) == 0) return 0;
    GAMEINPUT_FLIGHT_STICK_STATE state{};
    state.HatSwitch = GAMEINPUT_SWITCH_CENTER;
    std::memcpy(reinterpret_cast<void*>(out_state), &state, sizeof(state));
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadGetGamepadState(void* self, uintptr_t out_state, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!out_state || !IsGamepadReading(reading)) return 0;
    std::memcpy(reinterpret_cast<void*>(out_state), &reading->gamepad, sizeof(GAMEINPUT_GAMEPAD_STATE));
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadGetRacingWheelState(void* self, uintptr_t out_state, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!out_state || (reading->input_kind & GAMEINPUT_KIND_RACING_WHEEL) == 0) return 0;
    GAMEINPUT_RACING_WHEEL_STATE state{};
    std::memcpy(reinterpret_cast<void*>(out_state), &state, sizeof(state));
    return 1;
}

intptr_t BLACKWALL_GI_CALL ReadGetUiNavigationState(void* self, uintptr_t out_state, uintptr_t, uintptr_t) {
    auto* reading = static_cast<GiReadingProxy*>(self);
    if (!out_state || (reading->input_kind & GAMEINPUT_KIND_UI_NAVIGATION) == 0) return 0;
    GAMEINPUT_UI_NAVIGATION_STATE state{};
    std::memcpy(reinterpret_cast<void*>(out_state), &state, sizeof(state));
    return 1;
}

// Issue #749: the reading slots the offline snapshot has no data for (touch,
// motion and the unidentified console-only slots 25..28) answer 0 through a
// named, counted refusal instead of a generic traced stub.
constexpr const char* kReadingSlotNames[] = {
    "GetInputKind",           "GetSequenceNumber",       "GetTimestamp",
    "GetDevice",              "GetRawReport",            "GetControllerAxisCount",
    "GetControllerAxisState", "GetControllerButtonCount", "GetControllerButtonState",
    "GetControllerSwitchCount", "GetControllerSwitchState", "GetKeyCount",
    "GetKeyState",            "GetMouseState",           "GetTouchCount",
    "GetTouchState",          "GetMotionState",          "GetArcadeStickState",
    "GetFlightStickState",    "GetGamepadState",         "GetRacingWheelState",
    "GetUiNavigationState",
};

const char* ReadingSlotName(int slot) {
    if (slot >= 3 && slot <= 24) return kReadingSlotNames[slot - 3];
    return "ConsoleOnlySlot";
}

std::atomic<uint64_t> g_reading_refusals{0};

template <int Slot>
intptr_t BLACKWALL_GI_CALL ReadNamedRefusalSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    const uint64_t count = g_reading_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInputReading::" << ReadingSlotName(Slot) << " (slot " << Slot
                  << ", a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3 << std::dec
                  << ") -> 0 (#" << count << ")\n";
    }
    return 0;
}

template <size_t... Is>
constexpr std::array<GiComFn, sizeof...(Is) + 3> MakeReadingVtable(std::index_sequence<Is...>) {
    return {&ReadQueryInterface, &ReadAddRef, &ReadRelease, &ReadNamedRefusalSlot<static_cast<int>(Is + 3)>...};
}

std::array<GiComFn, 29> BuildReadingVtable() {
    auto vtbl = MakeReadingVtable(std::make_index_sequence<26>{});
    vtbl[3] = &ReadGetInputKind;
    vtbl[4] = &ReadGetSequenceNumber;
    vtbl[5] = &ReadGetTimestamp;
    vtbl[6] = &ReadGetDevice;
    vtbl[7] = &ReadGetRawReport;
    vtbl[8] = &ReadGetControllerAxisCount;
    vtbl[9] = &ReadGetControllerAxisState;
    vtbl[10] = &ReadGetControllerButtonCount;
    vtbl[11] = &ReadGetControllerButtonState;
    vtbl[12] = &ReadGetControllerSwitchCount;
    vtbl[13] = &ReadGetControllerSwitchState;
    vtbl[14] = &ReadGetKeyCount;
    vtbl[15] = &ReadGetKeyState;
    vtbl[16] = &ReadGetMouseState;
    vtbl[20] = &ReadGetArcadeStickState;
    vtbl[21] = &ReadGetFlightStickState;
    vtbl[22] = &ReadGetGamepadState;
    vtbl[23] = &ReadGetRacingWheelState;
    vtbl[24] = &ReadGetUiNavigationState;
    return vtbl;
}

const auto kGiReadingVtbl = BuildReadingVtable();

// ---------------------------------------------------------------------------
// Issue #749: reading history, reading callbacks and the shared callback table.
// ---------------------------------------------------------------------------

uintptr_t DevicePointerForId(uint64_t device_id) {
    if (device_id == kVirtualKeyboardId) return reinterpret_cast<uintptr_t>(&VirtualKeyboard());
    if (device_id == kVirtualMouseId) return reinterpret_cast<uintptr_t>(&VirtualMouse());
    if (device_id == kVirtualGamepadId) return reinterpret_cast<uintptr_t>(&VirtualGamepad());
    return 0;
}

// A device pointer filter of zero means "any device"; an aggregate device
// pointer matches all three virtual devices; a pointer that is not one of them
// matches no reading.
uint64_t DeviceIdForPointer(uintptr_t device, GameInputObject* obj) {
    if (device == 0) return 0;
    if (device == reinterpret_cast<uintptr_t>(&VirtualGamepad())) return kVirtualGamepadId;
    if (device == reinterpret_cast<uintptr_t>(&VirtualKeyboard())) return kVirtualKeyboardId;
    if (device == reinterpret_cast<uintptr_t>(&VirtualMouse())) return kVirtualMouseId;
    if (IsAggregateDevicePointer(obj, device)) return 0;
    return kUnknownDeviceId;
}

// A gamepad snapshot carries the controller axis, button and switch kinds too,
// so a callback or history filter naming any of them matches a gamepad reading.
uint32_t ReadingKindMask(uint32_t input_kind) {
    if ((input_kind & GAMEINPUT_KIND_GAMEPAD) != 0) {
        return GAMEINPUT_KIND_GAMEPAD | GAMEINPUT_KIND_CONTROLLER_AXIS | GAMEINPUT_KIND_CONTROLLER_BUTTON |
               GAMEINPUT_KIND_CONTROLLER_SWITCH;
    }
    return input_kind;
}

bool ReadingKindMatches(uint32_t filter, uint32_t input_kind) {
    return filter == 0 || (ReadingKindMask(input_kind) & filter) != 0;
}

GiReadingProxy* CloneReadingProxy(const GiReadingProxy& source) {
    auto* reading = new (std::nothrow) GiReadingProxy();
    if (!reading) return nullptr;
    reading->lpVtbl = kGiReadingVtbl.data();
    reading->input_kind = source.input_kind;
    reading->device_id = source.device_id;
    reading->sequence = source.sequence;
    reading->timestamp = source.timestamp;
    reading->snapshot_index = source.snapshot_index;
    reading->gamepad = source.gamepad;
    reading->keys = source.keys;
    reading->mouse = source.mouse;
    reading->raw_report = source.raw_report;
    return reading;
}

GiReadingProxy* ReadingFromRingEntry(const GiReadingRingEntry& entry) {
    GiReadingProxy source;
    source.input_kind = entry.input_kind;
    source.device_id = entry.device_id;
    source.sequence = entry.sequence;
    source.timestamp = entry.timestamp;
    source.snapshot_index = entry.snapshot_index;
    source.gamepad = entry.gamepad;
    source.keys = entry.keys;
    source.mouse = entry.mouse;
    source.raw_report = entry.raw_report;
    return CloneReadingProxy(source);
}

typedef void (BLACKWALL_GI_CALL* GiReadingCallbackFn)(uint64_t token, void* context, void* reading,
                                                     bool has_overrun);

// Issue #943: signal or clear the dispatcher wait handles to match whether the
// queue holds work. Called with the object lock released.
void SyncDispatcherWaitEvents(GameInputObject* obj) {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lk(obj->mu);
    const bool pending = !obj->dispatcher_queue.empty();
    for (GiDispatcherProxy* dispatcher : obj->dispatchers) {
        if (!dispatcher->wait_event) continue;
        if (pending) {
            SetEvent(dispatcher->wait_event);
        } else {
            ResetEvent(dispatcher->wait_event);
        }
    }
#else
    (void)obj;
#endif
}

// Runs one queued delivery if its registration is still live, and releases the
// snapshot afterwards. A stopped or unregistered token drops its work here.
void DeliverQueuedCallback(GameInputObject* obj, const GiQueuedCallback& item) {
    GiCallbackRecord reg;
    bool active = false;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        const auto it = obj->callbacks.find(item.token);
        if (it != obj->callbacks.end() && !it->second.stopped && it->second.type == kGiCallbackReading &&
            it->second.callback != 0) {
            reg = it->second;
            active = true;
        }
    }
    if (!active) return;
    GiReadingProxy* reading = ReadingFromRingEntry(item.reading);
    if (!reading) return;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInputDispatcher::Dispatch callback tok=" << reg.token
                  << " kind=0x" << std::hex << item.reading.input_kind << std::dec
                  << " seq=" << item.reading.sequence << "\n";
    }
    reinterpret_cast<GiReadingCallbackFn>(reg.callback)(reg.token, reinterpret_cast<void*>(reg.context), reading,
                                                       item.has_overrun);
    ReadRelease(reading, 0, 0, 0);
}

// Delivers what is left of the queue in order once the last dispatcher is
// released and automatic dispatch resumes. A callback that creates a new
// dispatcher mid-drain hands the rest of the queue back to manual mode.
void DrainDispatcherQueue(GameInputObject* obj) {
    for (;;) {
        if (obj->live_dispatchers.load(std::memory_order_acquire) > 0) break;
        GiQueuedCallback item;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            if (obj->dispatcher_queue.empty()) break;
            item = std::move(obj->dispatcher_queue.front());
            obj->dispatcher_queue.pop_front();
        }
        DeliverQueuedCallback(obj, item);
    }
    SyncDispatcherWaitEvents(obj);
}

// The analog threshold filters a gamepad change: a change of buttons fires it,
// and an axis-only change fires it only when some axis moved at least the
// threshold away from the previous snapshot of the same kind.
bool ReadingChangeExceedsThreshold(GameInputObject* obj, const GiReadingProxy* changed, float threshold) {
    if (changed->input_kind != GAMEINPUT_KIND_GAMEPAD || threshold <= 0.0f) return true;
    GAMEINPUT_GAMEPAD_STATE previous{};
    bool have_previous = false;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        for (auto it = obj->reading_ring.rbegin(); it != obj->reading_ring.rend(); ++it) {
            if (it->snapshot_index >= changed->snapshot_index) continue;
            if (it->input_kind == changed->input_kind && it->device_id == changed->device_id) {
                previous = it->gamepad;
                have_previous = true;
                break;
            }
        }
    }
    if (!have_previous) return true;
    if (previous.Buttons != changed->gamepad.Buttons) return true;
    const float now_axes[] = {changed->gamepad.LeftTrigger,       changed->gamepad.RightTrigger,
                              changed->gamepad.LeftThumbstickX,    changed->gamepad.LeftThumbstickY,
                              changed->gamepad.RightThumbstickX,   changed->gamepad.RightThumbstickY};
    const float was_axes[] = {previous.LeftTrigger,        previous.RightTrigger,
                              previous.LeftThumbstickX,    previous.LeftThumbstickY,
                              previous.RightThumbstickX,   previous.RightThumbstickY};
    for (size_t i = 0; i < std::size(now_axes); ++i) {
        if (std::fabs(now_axes[i] - was_axes[i]) >= threshold) return true;
    }
    return false;
}

// Issue #943: while a dispatcher is held, the state-change deliveries the
// match loop would fire inline are appended to the dispatcher queue oldest
// first, one entry per matching registration, and run later on Dispatch.
void EnqueueReadingCallbacks(GameInputObject* obj, const GiReadingProxy* changed, uintptr_t device_ptr) {
    std::vector<GiCallbackRecord> matches;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        for (const auto& kv : obj->callbacks) {
            const GiCallbackRecord& reg = kv.second;
            if (reg.stopped || reg.type != kGiCallbackReading || reg.callback == 0) continue;
            if (!ReadingFilterDeviceMatches(obj, reg.device, device_ptr)) continue;
            if (!ReadingKindMatches(reg.input_kind, changed->input_kind)) continue;
            matches.push_back(reg);
        }
    }
    if (matches.empty()) return;
    GiReadingRingEntry snapshot;
    snapshot.device_id = changed->device_id;
    snapshot.input_kind = changed->input_kind;
    snapshot.sequence = changed->sequence;
    snapshot.timestamp = changed->timestamp;
    snapshot.snapshot_index = changed->snapshot_index;
    snapshot.gamepad = changed->gamepad;
    snapshot.keys = changed->keys;
    snapshot.mouse = changed->mouse;
    snapshot.raw_report = changed->raw_report;
    bool queued = false;
    for (const GiCallbackRecord& reg : matches) {
        if (!ReadingChangeExceedsThreshold(obj, changed, reg.analog_threshold)) continue;
        bool active = false;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            const auto it = obj->callbacks.find(reg.token);
            active = it != obj->callbacks.end() && !it->second.stopped;
        }
        if (!active) continue;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            GiQueuedCallback item;
            item.token = reg.token;
            item.reading = snapshot;
            if (obj->dispatcher_queue.size() >= kDispatcherQueueCapacity) {
                obj->dispatcher_queue.pop_front();
                item.has_overrun = true;
            }
            obj->dispatcher_queue.push_back(std::move(item));
        }
        queued = true;
    }
    if (queued) SyncDispatcherWaitEvents(obj);
}

// Fires every active reading callback whose device and kind filter match the
// snapshot a state change produced. The title runs with the object lock
// dropped on a reading of its own, and the lent reference is taken back after
// the call; the callback may stop or unregister itself. With a dispatcher held
// the delivery is queued instead of fired.
void NotifyReadingCallbacks(GameInputObject* obj, const GiReadingProxy* changed, uintptr_t device_ptr) {
    if (obj->live_dispatchers.load(std::memory_order_acquire) > 0) {
        EnqueueReadingCallbacks(obj, changed, device_ptr);
        return;
    }
    std::vector<GiCallbackRecord> matches;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        for (const auto& kv : obj->callbacks) {
            const GiCallbackRecord& reg = kv.second;
            if (reg.stopped || reg.type != kGiCallbackReading || reg.callback == 0) continue;
            if (!ReadingFilterDeviceMatches(obj, reg.device, device_ptr)) continue;
            if (!ReadingKindMatches(reg.input_kind, changed->input_kind)) continue;
            matches.push_back(reg);
        }
    }
    for (const GiCallbackRecord& reg : matches) {
        if (!ReadingChangeExceedsThreshold(obj, changed, reg.analog_threshold)) continue;
        bool active = false;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            const auto it = obj->callbacks.find(reg.token);
            active = it != obj->callbacks.end() && !it->second.stopped;
        }
        if (!active) continue;
        GiReadingProxy* callback_reading = CloneReadingProxy(*changed);
        if (!callback_reading) continue;
        if (GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::reading callback tok=" << reg.token
                      << " kind=0x" << std::hex << changed->input_kind << std::dec
                      << " seq=" << changed->sequence << "\n";
        }
        reinterpret_cast<GiReadingCallbackFn>(reg.callback)(reg.token, reinterpret_cast<void*>(reg.context),
                                                           callback_reading, false);
        ReadRelease(callback_reading, 0, 0, 0);
    }
}

// ---------------------------------------------------------------------------
// Host input for the virtual gamepad, in this order of precedence:
//  1. the first connected XInput pad;
//  2. else a raw HID pad (DualShock 4 / DualSense), decoded here because XInput
//     does not see it;
//  3. the keyboard + mouse map, whose buttons, sticks and triggers are merged
//     in. The map is the one GameInputSetKeyboardMouseConfig installed, or the
//     built-in one.
// Default keyboard: arrows = D-pad, WASD = left stick, IJKL = right stick,
// Enter/Space = A, Escape/Backspace = B, X = X, Y = Y, Q/E = shoulders,
// 1/3 = triggers, Tab = View, P = Menu. Mouse: pointer = right stick, left
// button = right trigger, right button = left trigger, middle = right stick.
// ---------------------------------------------------------------------------

std::mutex& KbmMutex() {
    static std::mutex mu;
    return mu;
}

blackwall::gameinput::KbmConfig& KbmConfig() {
    static blackwall::gameinput::KbmConfig config = blackwall::gameinput::DefaultKbmConfig();
    return config;
}

blackwall::gameinput::KbmConfig KbmConfigSnapshot() {
    std::lock_guard<std::mutex> lk(KbmMutex());
    return KbmConfig();
}

// The host answers input only while one of this process's windows has focus.
// The gamepad map and the keyboard/mouse readings share the test, so a title in
// the background never sees the desktop's typing.
bool HostWindowFocused() {
#if defined(_WIN32)
    DWORD focused_process = 0;
    const HWND foreground = GetForegroundWindow();
    if (foreground) GetWindowThreadProcessId(foreground, &focused_process);
    return focused_process == GetCurrentProcessId();
#else
    return false;
#endif
}

// A snapshot of the host keyboard and mouse in the shape a GameInput reading
// carries. Keys come from the thread's keyboard state, skipping the six
// mouse-button entries at the bottom of that array; the mouse position is the
// cursor in screen coordinates. The wheel axes stay zero: wheel deltas arrive
// in window messages, which this shim does not hook.
void SampleHostKeyboardMouse(std::vector<GAMEINPUT_KEY_STATE>* keys, GAMEINPUT_MOUSE_STATE* mouse) {
    keys->clear();
    *mouse = GAMEINPUT_MOUSE_STATE{};
#if defined(_WIN32)
    if (!HostWindowFocused()) return;
    std::array<uint8_t, 256> keyboard{};
    const bool have_state = GetKeyboardState(keyboard.data()) != FALSE;
    for (uint32_t vk = VK_XBUTTON2 + 1; vk < 256; ++vk) {
        const bool down = have_state ? (keyboard[vk] & 0x80) != 0
                                     : (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
        if (!down) continue;
        GAMEINPUT_KEY_STATE key{};
        key.VirtualKey = static_cast<uint8_t>(vk);
        key.ScanCode = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        const UINT mapped = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR);
        key.CodePoint = mapped & 0x7FFFFFFFu;
        key.IsDeadKey = ((mapped & 0x80000000u) != 0) ? 1 : 0;
        keys->push_back(key);
    }
    POINT cursor{};
    if (GetCursorPos(&cursor)) {
        mouse->PositionX = cursor.x;
        mouse->PositionY = cursor.y;
    }
    const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (down(VK_LBUTTON)) mouse->Buttons |= GAMEINPUT_MOUSE_LEFT;
    if (down(VK_RBUTTON)) mouse->Buttons |= GAMEINPUT_MOUSE_RIGHT;
    if (down(VK_MBUTTON)) mouse->Buttons |= GAMEINPUT_MOUSE_MIDDLE;
    if (down(VK_XBUTTON1)) mouse->Buttons |= GAMEINPUT_MOUSE_BUTTON4;
    if (down(VK_XBUTTON2)) mouse->Buttons |= GAMEINPUT_MOUSE_BUTTON5;
#endif
}

bool SameKeyState(const std::vector<GAMEINPUT_KEY_STATE>& left,
                  const std::vector<GAMEINPUT_KEY_STATE>& right) {
    if (left.size() != right.size()) return false;
    if (left.empty()) return true;
    return std::memcmp(left.data(), right.data(), left.size() * sizeof(GAMEINPUT_KEY_STATE)) == 0;
}

void ReadHostGamepad(GAMEINPUT_GAMEPAD_STATE* out, std::vector<uint8_t>* out_raw_report = nullptr) {
    *out = GAMEINPUT_GAMEPAD_STATE{};
    if (out_raw_report) out_raw_report->clear();
#if defined(_WIN32)
    struct XInputPad {
        uint16_t buttons;
        uint8_t left_trigger, right_trigger;
        int16_t lx, ly, rx, ry;
    };
    struct XInputStateBlock {
        uint32_t packet;
        XInputPad pad;
    };
    using XInputGetStateFn = DWORD (WINAPI*)(DWORD, XInputStateBlock*);
    static const XInputGetStateFn get_state = [] {
        const HMODULE module = LoadLibraryW(L"xinput1_4.dll");
        return module ? reinterpret_cast<XInputGetStateFn>(
                            reinterpret_cast<void*>(GetProcAddress(module, "XInputGetState")))
                      : nullptr;
    }();
    // The controller is not always in slot 0. Empty slots are slow to query,
    // so the others are only tried once a second.
    static std::atomic<ULONGLONG> next_scan{0};
    XInputStateBlock host{};
    bool connected = get_state && get_state(g_host_pad_slot.load(), &host) == 0;
    if (!connected && get_state && GetTickCount64() >= next_scan.load()) {
        next_scan.store(GetTickCount64() + 1000);
        for (DWORD i = 0; i < 4 && !connected; ++i) {
            connected = get_state(i, &host) == 0;
            if (connected) g_host_pad_slot.store(i);
        }
    }
    if (connected) {
        static const struct {
            uint16_t xinput;
            uint32_t gameinput;
        } kButtons[] = {
            {0x0001, GAMEINPUT_GAMEPAD_DPAD_UP},         {0x0002, GAMEINPUT_GAMEPAD_DPAD_DOWN},
            {0x0004, GAMEINPUT_GAMEPAD_DPAD_LEFT},       {0x0008, GAMEINPUT_GAMEPAD_DPAD_RIGHT},
            {0x0010, GAMEINPUT_GAMEPAD_MENU},            {0x0020, GAMEINPUT_GAMEPAD_VIEW},
            {0x0040, GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK}, {0x0080, GAMEINPUT_GAMEPAD_RIGHT_THUMBSTICK},
            {0x0100, GAMEINPUT_GAMEPAD_LEFT_SHOULDER},   {0x0200, GAMEINPUT_GAMEPAD_RIGHT_SHOULDER},
            {0x1000, GAMEINPUT_GAMEPAD_A},               {0x2000, GAMEINPUT_GAMEPAD_B},
            {0x4000, GAMEINPUT_GAMEPAD_X},               {0x8000, GAMEINPUT_GAMEPAD_Y},
        };
        for (const auto& b : kButtons) {
            if (host.pad.buttons & b.xinput) out->Buttons |= b.gameinput;
        }
        const auto axis = [](int16_t v) { return std::max(-1.0f, static_cast<float>(v) / 32767.0f); };
        out->LeftTrigger = static_cast<float>(host.pad.left_trigger) / 255.0f;
        out->RightTrigger = static_cast<float>(host.pad.right_trigger) / 255.0f;
        out->LeftThumbstickX = axis(host.pad.lx);
        out->LeftThumbstickY = axis(host.pad.ly);
        out->RightThumbstickX = axis(host.pad.rx);
        out->RightThumbstickY = axis(host.pad.ry);
    } else {
        // No XInput pad in any slot: try the raw HID pads next. They fill the
        // same state, so nothing downstream can tell them apart.
        GAMEINPUT_GAMEPAD_STATE hid{};
        if (blackwall::gameinput::PollHidPad(&hid, nullptr, nullptr, out_raw_report)) {
            *out = hid;
            static std::atomic<bool> traced{false};
            if (!traced.exchange(true, std::memory_order_relaxed) && GameInputTraceEnabled()) {
                std::cerr << "[Blackwall][GameInput] raw HID pad in use (DualShock 4 / DualSense)"
                          << " buttons=0x" << std::hex << hid.Buttons << std::dec << "\n";
            }
        }
    }

    // The pointer is only tracked while one of our windows has focus; dropping
    // the last position here keeps the first frame after refocusing from
    // reporting the whole jump as one look movement.
    static POINT last_cursor{};
    static bool have_cursor = false;
    if (!HostWindowFocused()) {
        have_cursor = false;
        return;
    }

    const blackwall::gameinput::KbmConfig config = KbmConfigSnapshot();
    if (!config.enabled) return;

    // Collect the key state of exactly the keys the map looks at.
    std::vector<uint32_t> bindings_keys;
    bindings_keys.reserve(config.bindings.size() + 10);
    for (const auto& binding : config.bindings) bindings_keys.push_back(binding.virtual_key);
    const uint32_t axis_keys[] = {
        config.left_stick_up,    config.left_stick_down,  config.left_stick_left,  config.left_stick_right,
        config.right_stick_up,   config.right_stick_down, config.right_stick_left, config.right_stick_right,
        config.left_trigger,     config.right_trigger,
    };
    bindings_keys.insert(bindings_keys.end(), std::begin(axis_keys), std::end(axis_keys));

    std::vector<uint32_t> pressed;
    pressed.reserve(bindings_keys.size());
    for (const uint32_t key : bindings_keys) {
        if (key != 0 && (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0) pressed.push_back(key);
    }
    // Enter with Alt held is a menu accelerator, not a button press.
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
        pressed.erase(std::remove(pressed.begin(), pressed.end(), static_cast<uint32_t>(VK_RETURN)), pressed.end());
    }

    blackwall::gameinput::KbmState kbm{};
    kbm.pressed_keys = pressed.data();
    kbm.pressed_key_count = static_cast<uint32_t>(pressed.size());
    POINT cursor{};
    if (GetCursorPos(&cursor)) {
        if (have_cursor) {
            kbm.mouse_delta_x = static_cast<float>(cursor.x - last_cursor.x);
            kbm.mouse_delta_y = static_cast<float>(cursor.y - last_cursor.y);
        }
        last_cursor = cursor;
        have_cursor = true;
    }
    const auto mouse_down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
    if (mouse_down(VK_LBUTTON)) kbm.mouse_buttons |= 0x1u;
    if (mouse_down(VK_RBUTTON)) kbm.mouse_buttons |= 0x2u;
    if (mouse_down(VK_MBUTTON)) kbm.mouse_buttons |= 0x4u;
    if (mouse_down(VK_XBUTTON1)) kbm.mouse_buttons |= 0x8u;
    if (mouse_down(VK_XBUTTON2)) kbm.mouse_buttons |= 0x10u;

    GAMEINPUT_GAMEPAD_STATE mapped{};
    blackwall::gameinput::TranslateKeyboardMouse(config, kbm, &mapped);
    // Merge: a real pad wins on the sticks, the map fills the rest in.
    out->Buttons |= mapped.Buttons;
    out->LeftTrigger = std::max(out->LeftTrigger, mapped.LeftTrigger);
    out->RightTrigger = std::max(out->RightTrigger, mapped.RightTrigger);
    if (mapped.LeftThumbstickX != 0.0f) out->LeftThumbstickX = mapped.LeftThumbstickX;
    if (mapped.LeftThumbstickY != 0.0f) out->LeftThumbstickY = mapped.LeftThumbstickY;
    if (mapped.RightThumbstickX != 0.0f) out->RightThumbstickX = mapped.RightThumbstickX;
    if (mapped.RightThumbstickY != 0.0f) out->RightThumbstickY = mapped.RightThumbstickY;
#endif
}

// Issue #850: one reading sample path shared by the synchronous
// GetCurrentReading call and the background poll pump. The caller chooses the
// virtual device kind; the sequence advances only when that device state moves
// and the snapshot joins the shared reading ring.
enum class ComSampleKind { Gamepad, Keyboard, Mouse };

struct ComSampleResult {
    GiReadingProxy* reading = nullptr;
    bool state_changed = false;
};

ComSampleResult SampleComReading(GameInputObject* obj, ComSampleKind which, bool trace_first_poll) {
    ComSampleResult result;
    auto* reading = new (std::nothrow) GiReadingProxy();
    if (!reading) return result;
    reading->lpVtbl = kGiReadingVtbl.data();
    // Polls are frequent: trace the first one and every change of state.
    bool changed = trace_first_poll;
    // The evidence record counts a state change only when the sequence moves,
    // not on the first poll the trace flags above.
    bool state_changed = false;
    if (which == ComSampleKind::Gamepad) {
        reading->input_kind = GAMEINPUT_KIND_GAMEPAD;
        reading->device_id = kVirtualGamepadId;
        std::lock_guard<std::mutex> lk(obj->mu);
        GAMEINPUT_GAMEPAD_STATE now{};
        if (obj->gamepad_injected) {
            now = obj->injected_gamepad;
            reading->raw_report = obj->injected_raw_report;
        } else {
            ReadHostGamepad(&now, &reading->raw_report);
        }
        if (std::memcmp(&now, &obj->last_gamepad, sizeof(now)) != 0) {
            obj->last_gamepad = now;
            ++obj->gamepad_sequence;
            changed = true;
            state_changed = true;
        }
        reading->gamepad = now;
        reading->sequence = obj->gamepad_sequence;
        GiReadingRingEntry entry;
        entry.input_kind = reading->input_kind;
        entry.device_id = reading->device_id;
        entry.sequence = reading->sequence;
        entry.gamepad = reading->gamepad;
        entry.raw_report = reading->raw_report;
        const GiReadingRingEntry& recorded = obj->RecordComReading(entry);
        reading->timestamp = recorded.timestamp;
        reading->snapshot_index = recorded.snapshot_index;
        if (changed && GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::GetCurrentReading: gamepad buttons=0x" << std::hex
                      << reading->gamepad.Buttons << std::dec << " seq=" << reading->sequence << "\n";
        }
    } else if (which == ComSampleKind::Keyboard) {
        reading->input_kind = GAMEINPUT_KIND_KEYBOARD;
        reading->device_id = kVirtualKeyboardId;
        bool injected = false;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            if (obj->keyboard_injected) {
                reading->keys = obj->injected_keys;
                injected = true;
            }
        }
        if (!injected) SampleHostKeyboardMouse(&reading->keys, &reading->mouse);
        std::lock_guard<std::mutex> lk(obj->mu);
        if (!SameKeyState(reading->keys, obj->last_keys)) {
            obj->last_keys = reading->keys;
            ++obj->keyboard_sequence;
            changed = true;
            state_changed = true;
        }
        reading->sequence = obj->keyboard_sequence;
        GiReadingRingEntry entry;
        entry.input_kind = reading->input_kind;
        entry.device_id = reading->device_id;
        entry.sequence = reading->sequence;
        entry.keys = reading->keys;
        entry.mouse = reading->mouse;
        const GiReadingRingEntry& recorded = obj->RecordComReading(entry);
        reading->timestamp = recorded.timestamp;
        reading->snapshot_index = recorded.snapshot_index;
        if (changed && GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::GetCurrentReading: keyboard keys="
                      << reading->keys.size() << " seq=" << reading->sequence << "\n";
        }
    } else {
        reading->input_kind = GAMEINPUT_KIND_MOUSE;
        reading->device_id = kVirtualMouseId;
        bool injected = false;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            if (obj->mouse_injected) {
                reading->mouse = obj->injected_mouse;
                injected = true;
            }
        }
        if (!injected) {
            std::vector<GAMEINPUT_KEY_STATE> unused_keys;
            SampleHostKeyboardMouse(&unused_keys, &reading->mouse);
        }
        std::lock_guard<std::mutex> lk(obj->mu);
        if (std::memcmp(&reading->mouse, &obj->last_mouse, sizeof(GAMEINPUT_MOUSE_STATE)) != 0) {
            obj->last_mouse = reading->mouse;
            ++obj->mouse_sequence;
            changed = true;
            state_changed = true;
        }
        reading->sequence = obj->mouse_sequence;
        GiReadingRingEntry entry;
        entry.input_kind = reading->input_kind;
        entry.device_id = reading->device_id;
        entry.sequence = reading->sequence;
        entry.mouse = reading->mouse;
        const GiReadingRingEntry& recorded = obj->RecordComReading(entry);
        reading->timestamp = recorded.timestamp;
        reading->snapshot_index = recorded.snapshot_index;
        if (changed && GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::GetCurrentReading: mouse buttons=0x" << std::hex
                      << reading->mouse.Buttons << std::dec << " pos=" << reading->mouse.PositionX << ","
                      << reading->mouse.PositionY << " seq=" << reading->sequence << "\n";
        }
    }
    result.reading = reading;
    result.state_changed = state_changed;
    return result;
}

// Issue #620: count the reading and, when the state moved, one change event
// stamped with the shared present counter. Inert with the switch unset: one
// armed check.
void NoteComReadingEvidence(const GiReadingProxy* reading, bool state_changed) {
    if (reading->input_kind == GAMEINPUT_KIND_GAMEPAD) {
        blackwall::input::InputEvidenceNoteReading(blackwall::input::InputKind::Gamepad, state_changed,
                                                   reading->sequence, reading->gamepad.Buttons);
    } else if (reading->input_kind == GAMEINPUT_KIND_KEYBOARD) {
        blackwall::input::InputEvidenceNoteReading(blackwall::input::InputKind::Keyboard, state_changed,
                                                   reading->sequence, reading->keys.size());
    } else {
        blackwall::input::InputEvidenceNoteReading(blackwall::input::InputKind::Mouse, state_changed,
                                                   reading->sequence, reading->mouse.Buttons);
    }
}

// Issue #850: parse BLACKWALL_INPUT_POLL_MS. Unset, empty, zero or any
// non-decimal text leaves the poll thread off; a plain positive decimal is
// capped at the bounded cadence maximum.
int InputPollCadenceMs() {
    const char* value = std::getenv(blackwall::input::kInputPollCadenceSwitchName);
    if (!value || value[0] == '\0') return 0;
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return 0;
        parsed = parsed * 10 + static_cast<uint64_t>(*p - '0');
        if (parsed > blackwall::input::kInputPollCadenceMaxMs) {
            parsed = blackwall::input::kInputPollCadenceMaxMs;
        }
    }
    return static_cast<int>(parsed);
}

bool PollNeedsKind(GameInputObject* obj, uint32_t kind, uintptr_t device_ptr) {
    std::lock_guard<std::mutex> lk(obj->mu);
    for (const auto& kv : obj->callbacks) {
        const GiCallbackRecord& reg = kv.second;
        if (reg.stopped || reg.type != kGiCallbackReading || reg.callback == 0) continue;
        if (!ReadingFilterDeviceMatches(obj, reg.device, device_ptr)) continue;
        if (ReadingKindMatches(reg.input_kind, kind)) return true;
    }
    return false;
}

void PollOnce(GameInputObject* obj) {
    const struct {
        ComSampleKind sample;
        uint32_t kind;
        uintptr_t device_ptr;
    } kinds[] = {
        {ComSampleKind::Gamepad, GAMEINPUT_KIND_GAMEPAD, reinterpret_cast<uintptr_t>(&VirtualGamepad())},
        {ComSampleKind::Keyboard, GAMEINPUT_KIND_KEYBOARD, reinterpret_cast<uintptr_t>(&VirtualKeyboard())},
        {ComSampleKind::Mouse, GAMEINPUT_KIND_MOUSE, reinterpret_cast<uintptr_t>(&VirtualMouse())},
    };
    for (const auto& plan : kinds) {
        if (!PollNeedsKind(obj, plan.kind, plan.device_ptr)) continue;
        const ComSampleResult sample = SampleComReading(obj, plan.sample, false);
        if (!sample.reading) continue;
        NoteComReadingEvidence(sample.reading, sample.state_changed);
        if (sample.state_changed) {
            NotifyReadingCallbacks(obj, sample.reading, plan.device_ptr);
        }
        ReadRelease(sample.reading, 0, 0, 0);
    }
}

void PollLoop(std::weak_ptr<GameInputObject> weak, std::shared_ptr<GameInputPollControl> control,
              int cadence_ms) {
    std::unique_lock<std::mutex> lk(control->mu);
    while (!control->stop) {
        if (control->cv.wait_for(lk, std::chrono::milliseconds(cadence_ms),
                                 [&control]() { return control->stop; })) {
            break;
        }
        lk.unlock();
        bool alive = true;
        {
            const std::shared_ptr<GameInputObject> self = weak.lock();
            if (!self) {
                alive = false;
            } else {
                PollOnce(self.get());
            }
        }
        if (!alive) break;
        lk.lock();
    }
}

void StartPollThread(GameInputObject* obj) {
    if (!obj) return;
    const int cadence_ms = InputPollCadenceMs();
    if (cadence_ms <= 0) return;
    const std::shared_ptr<GameInputObject> self = obj->self_weak.lock();
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(obj->poll_control->mu);
        if (obj->poll_started) return;
        obj->poll_started = true;
        obj->poll_control->stop = false;
        try {
            obj->poll_thread = std::thread(PollLoop, std::weak_ptr<GameInputObject>(self),
                                           obj->poll_control, cadence_ms);
        } catch (...) {
            obj->poll_started = false;
            obj->poll_thread = std::thread();
        }
    }
}

// IGameInput::GetCurrentReading (vtable[4]): a snapshot of the virtual
// gamepad, keyboard or mouse - whichever of the requested kinds resolves first,
// with the pad taking precedence because the console combines those kinds into
// one controller. The sequence number advances only when the state changes.
intptr_t BLACKWALL_GI_CALL GiGetCurrentReading(
    void* self, uintptr_t input_kind, uintptr_t device, uintptr_t ppReading) {
    auto* obj = static_cast<GameInputObject*>(self);
    auto** out = reinterpret_cast<void**>(ppReading);
    if (!obj || !out) return kE_INVALIDARG;
    *out = nullptr;
    const uint32_t kind = static_cast<uint32_t>(input_kind);
    const uintptr_t pad_ptr = reinterpret_cast<uintptr_t>(&VirtualGamepad());
    const uintptr_t keyboard_ptr = reinterpret_cast<uintptr_t>(&VirtualKeyboard());
    const uintptr_t mouse_ptr = reinterpret_cast<uintptr_t>(&VirtualMouse());
    // Issue #943: an aggregate device presents all three virtual entries, so
    // the requested kind resolves to its matching entry.
    const bool aggregate = IsAggregateDevicePointer(obj, device);
    const bool wants_gamepad =
        (kind & GAMEINPUT_KIND_GAMEPAD) != 0 && (device == 0 || device == pad_ptr || aggregate);
    const bool wants_keyboard = !wants_gamepad && (kind & GAMEINPUT_KIND_KEYBOARD) != 0 &&
                                (device == 0 || device == keyboard_ptr || aggregate);
    const bool wants_mouse = !wants_gamepad && !wants_keyboard && (kind & GAMEINPUT_KIND_MOUSE) != 0 &&
                             (device == 0 || device == mouse_ptr || aggregate);
    if (!wants_gamepad && !wants_keyboard && !wants_mouse) {
        if (GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::GetCurrentReading(kind=0x" << std::hex << input_kind
                      << ", device=0x" << device << std::dec << ") -> GAMEINPUT_E_READING_NOT_FOUND\n";
        }
        return kGAMEINPUT_E_READING_NOT_FOUND;
    }
    static std::atomic<bool> first_poll{true};
    const bool trace_first_poll = first_poll.exchange(false, std::memory_order_relaxed);
    const ComSampleKind which = wants_gamepad ? ComSampleKind::Gamepad
                                 : wants_keyboard ? ComSampleKind::Keyboard
                                                  : ComSampleKind::Mouse;
    const ComSampleResult sample = SampleComReading(obj, which, trace_first_poll);
    if (!sample.reading) return kE_OUTOFMEMORY;
    GiReadingProxy* reading = sample.reading;
    NoteComReadingEvidence(reading, sample.state_changed);
    // Issue #749: a state change is delivered to the reading callbacks on the
    // same snapshot, after the ring entry is recorded.
    if (sample.state_changed) {
        NotifyReadingCallbacks(obj, reading, DevicePointerForId(reading->device_id));
    }
    *out = reading;
    return kS_OK;
}

// IGameInput::GetNextReading (vtable[5]) and GetPreviousReading (vtable[6]):
// walk the bounded ring of reading snapshots from a reference reading, for the
// first snapshot after (or before) it whose kind and device match the filter.
intptr_t WalkReadingRing(void* self, uintptr_t reference, uint32_t input_kind, uintptr_t device,
                         uintptr_t ppReading, bool forward) {
    auto* obj = static_cast<GameInputObject*>(self);
    auto** out = reinterpret_cast<void**>(ppReading);
    if (!obj || !out || reference < 0x10000) return kE_INVALIDARG;
    *out = nullptr;
    const auto* ref = reinterpret_cast<const GiReadingProxy*>(reference);
    const uint64_t device_id = DeviceIdForPointer(device, obj);
    GiReadingProxy* answer = nullptr;
    bool found_reference = false;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        const size_t count = obj->reading_ring.size();
        for (size_t step = 0; step < count; ++step) {
            const GiReadingRingEntry& entry = forward ? obj->reading_ring[step] : obj->reading_ring[count - 1 - step];
            if (!found_reference) {
                found_reference = entry.snapshot_index == ref->snapshot_index;
                continue;
            }
            if (device_id == kUnknownDeviceId) continue;
            if (device_id != 0 && entry.device_id != device_id) continue;
            if (!ReadingKindMatches(input_kind, entry.input_kind)) continue;
            answer = ReadingFromRingEntry(entry);
            break;
        }
    }
    const char* verb = forward ? "GetNextReading" : "GetPreviousReading";
    if (!found_reference) {
        if (GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::" << verb << " -> GAMEINPUT_E_REFERENCE_READING_TOO_OLD\n";
        }
        return kGAMEINPUT_E_REFERENCE_READING_TOO_OLD;
    }
    if (!answer) {
        if (GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::" << verb << "(kind=0x" << std::hex << input_kind
                      << std::dec << ") -> GAMEINPUT_E_READING_NOT_FOUND\n";
        }
        return kGAMEINPUT_E_READING_NOT_FOUND;
    }
    *out = answer;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::" << verb << "(kind=0x" << std::hex << input_kind
                  << std::dec << ") -> S_OK (seq=" << answer->sequence << ")\n";
    }
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL GiGetNextReading(
    void* self, uintptr_t reference, uint32_t input_kind, uintptr_t device, uintptr_t ppReading) {
    return WalkReadingRing(self, reference, input_kind, device, ppReading, true);
}

intptr_t BLACKWALL_GI_CALL GiGetPreviousReading(
    void* self, uintptr_t reference, uint32_t input_kind, uintptr_t device, uintptr_t ppReading) {
    return WalkReadingRing(self, reference, input_kind, device, ppReading, false);
}

// IGameInput::RegisterDeviceCallback (vtable[9] / +0x48):
//   HRESULT RegisterDeviceCallback(
//       IGameInputDevice* device, GameInputKind inputFilter,
//       GameInputDeviceStatus statusFilter, GameInputEnumerationKind enumKind,
//       void* context, GameInputDeviceCallback callbackFunc,
//       GameInputCallbackToken* callbackToken);
intptr_t BLACKWALL_GI_CALL GiRegisterDeviceCallback(
    void* self, uintptr_t device, uintptr_t input_filter, uintptr_t status_filter,
    uintptr_t enum_kind, uintptr_t context, uintptr_t callback_fn, uintptr_t out_token_ptr) {
    auto* obj = static_cast<GameInputObject*>(self);
    const uint64_t tok = obj ? obj->next_callback_token.fetch_add(1, std::memory_order_relaxed) : 1;
    if (out_token_ptr) {
        *reinterpret_cast<uint64_t*>(out_token_ptr) = tok;
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::RegisterDeviceCallback(kind=0x"
                  << std::hex << input_filter << ", status=0x" << status_filter
                  << ", enum=" << std::dec << static_cast<uint32_t>(enum_kind) << ", context=0x" << std::hex
                  << context << ", callback=0x" << callback_fn << std::dec << ") -> S_OK (tok=" << tok << ")\n";
    }
    // Issue #749: the registration joins the shared callback table so
    // StopCallback and UnregisterCallback reach it on the same shape as the
    // reading and system button callbacks.
    if (obj && callback_fn) {
        GiCallbackRecord reg;
        reg.token = tok;
        reg.type = kGiCallbackDevice;
        reg.device = device;
        reg.input_kind = static_cast<uint32_t>(input_filter);
        reg.status_filter = static_cast<uint32_t>(status_filter);
        reg.context = context;
        reg.callback = callback_fn;
        std::lock_guard<std::mutex> lk(obj->mu);
        obj->callbacks[tok] = reg;
    }
    // Every virtual device is always connected, so an enumerating registration
    // reports each one the filter matches, before returning (the title asks for
    // blocking enumeration). None of them ever disconnects, so no later device
    // callbacks exist to fire.
    using DeviceCallback = void (BLACKWALL_GI_CALL*)(uint64_t token, void* context, void* device, uint64_t timestamp,
                                                     uint32_t current_status, uint32_t previous_status);
    const uint32_t filter_kind = static_cast<uint32_t>(input_filter);
    GiDeviceProxy* const devices[] = {&VirtualGamepad(), &VirtualKeyboard(), &VirtualMouse()};
    const uint32_t supported[] = {kPadSupportedInput, GAMEINPUT_KIND_KEYBOARD, GAMEINPUT_KIND_MOUSE};
    if (callback_fn && static_cast<uint32_t>(enum_kind) != 0 &&
        (static_cast<uint32_t>(status_filter) & kPadStatus) != 0) {
        for (size_t i = 0; i < std::size(devices); ++i) {
            if (device != 0 && device != reinterpret_cast<uintptr_t>(devices[i])) continue;
            if ((filter_kind & supported[i]) == 0) continue;
            reinterpret_cast<DeviceCallback>(callback_fn)(tok, reinterpret_cast<void*>(context), devices[i],
                                                          obj ? obj->NowUs() : 0, kPadStatus, 0);
        }
    }
    return kS_OK;
}

// Adds a registration to the shared callback table and answers its token.
uint64_t StoreCallback(GameInputObject* obj, GiCallbackRecord reg, uintptr_t out_token_ptr) {
    const uint64_t tok = obj->next_callback_token.fetch_add(1, std::memory_order_relaxed);
    reg.token = tok;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        obj->callbacks[tok] = reg;
    }
    if (out_token_ptr) *reinterpret_cast<uint64_t*>(out_token_ptr) = tok;
    return tok;
}

// IGameInput::RegisterReadingCallback (vtable[8]):
//   HRESULT RegisterReadingCallback(
//       IGameInputDevice* device, GameInputKind inputKind, float analogThreshold,
//       void* context, GameInputReadingCallback callbackFunc,
//       GameInputCallbackToken* callbackToken);
intptr_t BLACKWALL_GI_CALL GiRegisterReadingCallback(
    void* self, uintptr_t device, uint32_t input_filter, float analog_threshold, uintptr_t context,
    uintptr_t callback_fn, uintptr_t out_token_ptr) {
    auto* obj = static_cast<GameInputObject*>(self);
    if (!obj || !callback_fn) {
        if (out_token_ptr) *reinterpret_cast<uint64_t*>(out_token_ptr) = 0;
        return kE_INVALIDARG;
    }
    GiCallbackRecord reg;
    reg.type = kGiCallbackReading;
    reg.device = device;
    reg.input_kind = input_filter;
    reg.analog_threshold = analog_threshold > 0.0f ? analog_threshold : 0.0f;
    reg.context = context;
    reg.callback = callback_fn;
    const uint64_t tok = StoreCallback(obj, reg, out_token_ptr);
    StartPollThread(obj);
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::RegisterReadingCallback(kind=0x" << std::hex
                  << input_filter << std::dec << ", threshold=" << analog_threshold << ", tok=" << tok
                  << ") -> S_OK\n";
    }
    return kS_OK;
}

// IGameInput::RegisterSystemButtonCallback (vtable[10]):
//   HRESULT RegisterSystemButtonCallback(
//       IGameInputDevice* device, GameInputSystemButtons buttonFilter,
//       void* context, GameInputSystemButtonCallback callbackFunc,
//       GameInputCallbackToken* callbackToken);
// The virtual gamepad carries no Guide or Share button, so the registration is
// kept in the callback table and no state change can fire it.
intptr_t BLACKWALL_GI_CALL GiRegisterSystemButtonCallback(
    void* self, uintptr_t device, uint32_t button_filter, uintptr_t context, uintptr_t callback_fn,
    uintptr_t out_token_ptr) {
    auto* obj = static_cast<GameInputObject*>(self);
    if (!obj || !callback_fn) {
        if (out_token_ptr) *reinterpret_cast<uint64_t*>(out_token_ptr) = 0;
        return kE_INVALIDARG;
    }
    GiCallbackRecord reg;
    reg.type = kGiCallbackSystemButton;
    reg.device = device;
    reg.button_filter = button_filter;
    reg.context = context;
    reg.callback = callback_fn;
    const uint64_t tok = StoreCallback(obj, reg, out_token_ptr);
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::RegisterSystemButtonCallback(buttons=0x" << std::hex
                  << button_filter << std::dec << ", tok=" << tok << ") -> S_OK\n";
    }
    return kS_OK;
}

// IGameInput::StopCallback (vtable[12], void): the registration stays in the
// table and stops being delivered. Issue #943: queued dispatcher work for the
// token is dropped with it.
intptr_t BLACKWALL_GI_CALL GiStopCallback(void* self, uintptr_t tok, uintptr_t, uintptr_t) {
    auto* obj = static_cast<GameInputObject*>(self);
    bool stopped = false;
    if (obj) {
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            const auto it = obj->callbacks.find(tok);
            if (it != obj->callbacks.end()) {
                it->second.stopped = true;
                stopped = true;
            }
            auto& queued = obj->dispatcher_queue;
            queued.erase(std::remove_if(queued.begin(), queued.end(),
                                        [tok](const GiQueuedCallback& item) { return item.token == tok; }),
                         queued.end());
        }
        SyncDispatcherWaitEvents(obj);
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::StopCallback(tok=" << tok
                  << ") -> " << (stopped ? "stopped" : "unknown token") << "\n";
    }
    return 0;
}

// IGameInput::UnregisterCallback (vtable[13], bool): true when a registration
// was removed. Delivery is synchronous, so there is no in-flight callback to
// wait for and the timeout is not spent. Issue #943: queued dispatcher work for
// the token is dropped with it.
intptr_t BLACKWALL_GI_CALL GiUnregisterCallback(void* self, uintptr_t tok, uintptr_t timeout_us, uintptr_t) {
    auto* obj = static_cast<GameInputObject*>(self);
    bool removed = false;
    if (obj) {
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            removed = obj->callbacks.erase(tok) != 0;
            auto& queued = obj->dispatcher_queue;
            queued.erase(std::remove_if(queued.begin(), queued.end(),
                                        [tok](const GiQueuedCallback& item) { return item.token == tok; }),
                         queued.end());
        }
        SyncDispatcherWaitEvents(obj);
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::UnregisterCallback(tok=" << tok
                  << ", timeout=" << timeout_us << ") -> " << (removed ? "true" : "false") << "\n";
    }
    return removed ? 1 : 0;
}

intptr_t BLACKWALL_GI_CALL GiSetFocusPolicy(void* self, uintptr_t policy, uintptr_t, uintptr_t) {
    auto* obj = static_cast<GameInputObject*>(self);
    if (obj) {
        std::lock_guard<std::mutex> lk(obj->mu);
        obj->focus_policy = static_cast<uint32_t>(policy);
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::SetFocusPolicy(0x"
                  << std::hex << policy << std::dec << ")\n";
    }
    return 0;
}

// Issue #749: every IGameInput slot the offline model does not serve answers a
// named, counted E_NOTIMPL refusal.
constexpr const char* kIGameInputSlotNames[] = {
    "GetCurrentTimestamp",           "GetCurrentReading",          "GetNextReading",
    "GetPreviousReading",            "GetTemporalReading",         "RegisterReadingCallback",
    "RegisterDeviceCallback",        "RegisterSystemButtonCallback", "RegisterKeyboardLayoutCallback",
    "StopCallback",                  "UnregisterCallback",         "CreateDispatcher",
    "CreateAggregateDevice",         "FindDeviceFromId",           "FindDeviceFromObject",
    "FindDeviceFromPlatformHandle",  "FindDeviceFromPlatformString", "EnableOemDeviceSupport",
    "SetFocusPolicy",
};

const char* IGameInputSlotName(int slot) {
    return slot >= 3 && slot <= 21 ? kIGameInputSlotNames[slot - 3] : "unknown";
}

std::atomic<uint64_t> g_gameinput_refusals{0};

template <int Slot>
intptr_t BLACKWALL_GI_CALL GiNamedRefusalSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    const uint64_t count = g_gameinput_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::" << IGameInputSlotName(Slot) << " (slot " << Slot
                  << ", a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3 << std::dec
                  << ") -> E_NOTIMPL (#" << count << ")\n";
    }
    return kE_NOTIMPL;
}

// ---------------------------------------------------------------------------
// Issue #845: the remaining offline-answerable IGameInput slots. Each answers
// from the virtual device model once BLACKWALL_INPUT_DEVICE_SLOTS is exact
// "1"; otherwise it keeps the named counted E_NOTIMPL refusal above.
// ---------------------------------------------------------------------------

template <int Slot>
intptr_t BLACKWALL_GI_CALL GiNamedRefusalSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3);

void GiveVirtualDevice(GiDeviceProxy* device, uintptr_t out_device) {
    device->ref_count.fetch_add(1, std::memory_order_relaxed);
    *reinterpret_cast<void**>(out_device) = device;
}

const std::array<GiDeviceProxy*, 3>& VirtualDevices() {
    static const std::array<GiDeviceProxy*, 3> devices = {&VirtualGamepad(), &VirtualKeyboard(), &VirtualMouse()};
    return devices;
}

intptr_t GiRefuseUnknownDevice(const char* method, uintptr_t value) {
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::" << method << "(0x" << std::hex << value << std::dec
                  << ") -> GAMEINPUT_E_DEVICE_NOT_FOUND\n";
    }
    return kGAMEINPUT_E_DEVICE_NOT_FOUND;
}

// GetTemporalReading (vtable[7]): the newest retained reading at or before the
// timestamp, filtered by device when one is named. A timestamp older than the
// oldest snapshot the bounded ring still keeps answers REFERENCE_READING_TOO_OLD.
intptr_t BLACKWALL_GI_CALL GiGetTemporalReading(void* self, uint64_t timestamp, uintptr_t device,
                                                uintptr_t pp_reading) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<7>(self, timestamp, device, pp_reading);
    auto* obj = static_cast<GameInputObject*>(self);
    auto** out = reinterpret_cast<void**>(pp_reading);
    if (!obj || !out || timestamp == 0) return kE_INVALIDARG;
    *out = nullptr;
    const uint64_t device_id = DeviceIdForPointer(device, obj);
    if (device_id == kUnknownDeviceId) return GiRefuseUnknownDevice("GetTemporalReading", device);
    GiReadingProxy* answer = nullptr;
    const GiReadingRingEntry* best = nullptr;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        for (const auto& entry : obj->reading_ring) {
            if (device_id != 0 && entry.device_id != device_id) continue;
            if (entry.timestamp <= timestamp && (!best || entry.timestamp >= best->timestamp)) best = &entry;
        }
        if (best) answer = ReadingFromRingEntry(*best);
    }
    if (!answer) {
        if (GameInputTraceEnabled()) {
            std::cerr << "[Blackwall][GameInput] IGameInput::GetTemporalReading(t=" << timestamp
                      << ") -> GAMEINPUT_E_REFERENCE_READING_TOO_OLD\n";
        }
        return kGAMEINPUT_E_REFERENCE_READING_TOO_OLD;
    }
    *out = answer;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::GetTemporalReading(t=" << timestamp
                  << ") -> S_OK (seq=" << answer->sequence << ")\n";
    }
    return kS_OK;
}

// RegisterKeyboardLayoutCallback (vtable[11]) registers on the shared callback
// table like the reading, device and system button callbacks, so StopCallback
// and UnregisterCallback reach its token. Nothing in the offline model changes
// the keyboard layout, so it never fires.
intptr_t BLACKWALL_GI_CALL GiRegisterKeyboardLayoutCallback(
    void* self, uintptr_t device, uintptr_t context, uintptr_t callback_fn, uintptr_t out_token_ptr) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<11>(self, device, context, callback_fn);
    auto* obj = static_cast<GameInputObject*>(self);
    if (!obj || !callback_fn) {
        if (out_token_ptr) *reinterpret_cast<uint64_t*>(out_token_ptr) = 0;
        return kE_INVALIDARG;
    }
    GiCallbackRecord reg;
    reg.type = kGiCallbackKeyboardLayout;
    reg.device = device;
    reg.context = context;
    reg.callback = callback_fn;
    const uint64_t tok = StoreCallback(obj, reg, out_token_ptr);
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::RegisterKeyboardLayoutCallback(tok=" << tok
                  << ") -> S_OK\n";
    }
    return kS_OK;
}

// FindDeviceFromId (vtable[16]): the 32-byte device id of the device
// information block at +0x20 names one of the virtual devices.
intptr_t BLACKWALL_GI_CALL GiFindDeviceFromId(void* self, uintptr_t value, uintptr_t out_device, uintptr_t) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<16>(self, value, out_device, 0);
    auto** out = reinterpret_cast<void**>(out_device);
    if (!out || value == 0) return kE_INVALIDARG;
    *out = nullptr;
    for (GiDeviceProxy* device : VirtualDevices()) {
        if (std::memcmp(device->info + kInfoOffDeviceId, reinterpret_cast<const void*>(value), 32) == 0) {
            GiveVirtualDevice(device, out_device);
            return kS_OK;
        }
    }
    return GiRefuseUnknownDevice("FindDeviceFromId", value);
}

// FindDeviceFromObject (vtable[17]): the virtual device COM object itself.
intptr_t BLACKWALL_GI_CALL GiFindDeviceFromObject(void* self, uintptr_t value, uintptr_t out_device, uintptr_t) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<17>(self, value, out_device, 0);
    auto** out = reinterpret_cast<void**>(out_device);
    if (!out || value == 0) return kE_INVALIDARG;
    *out = nullptr;
    for (GiDeviceProxy* device : VirtualDevices()) {
        if (value == reinterpret_cast<uintptr_t>(device)) {
            GiveVirtualDevice(device, out_device);
            return kS_OK;
        }
    }
    return GiRefuseUnknownDevice("FindDeviceFromObject", value);
}

// FindDeviceFromPlatformHandle (vtable[18]): the virtual devices have no host
// handle, so the null handle names the virtual gamepad and any other handle is
// refused by name.
intptr_t BLACKWALL_GI_CALL GiFindDeviceFromPlatformHandle(void* self, uintptr_t handle, uintptr_t out_device,
                                                          uintptr_t) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<18>(self, handle, out_device, 0);
    auto** out = reinterpret_cast<void**>(out_device);
    if (!out) return kE_INVALIDARG;
    *out = nullptr;
    if (handle == 0) {
        GiveVirtualDevice(&VirtualGamepad(), out_device);
        return kS_OK;
    }
    return GiRefuseUnknownDevice("FindDeviceFromPlatformHandle", handle);
}

bool PlatformStringMatches(const wchar_t* wide, const char* ascii, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        if (wide[i] != static_cast<wchar_t>(static_cast<unsigned char>(ascii[i]))) return false;
    }
    return wide[length] == L'\0';
}

// FindDeviceFromPlatformString (vtable[19]): the device's own display name or
// its 32-byte device id string in UTF-16.
intptr_t BLACKWALL_GI_CALL GiFindDeviceFromPlatformString(void* self, uintptr_t value, uintptr_t out_device,
                                                          uintptr_t) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<19>(self, value, out_device, 0);
    auto** out = reinterpret_cast<void**>(out_device);
    if (!out || value == 0) return kE_INVALIDARG;
    *out = nullptr;
    const auto* wide = reinterpret_cast<const wchar_t*>(value);
    for (GiDeviceProxy* device : VirtualDevices()) {
        const char* id = reinterpret_cast<const char*>(device->info + kInfoOffDeviceId);
        size_t id_length = 0;
        while (id_length < 32 && id[id_length] != '\0') ++id_length;
        if (PlatformStringMatches(wide, device->name.data, device->name.size_in_bytes) ||
            PlatformStringMatches(wide, id, id_length)) {
            GiveVirtualDevice(device, out_device);
            return kS_OK;
        }
    }
    return GiRefuseUnknownDevice("FindDeviceFromPlatformString", value);
}

// EnableOemDeviceSupport (vtable[20]): the flag and its description are
// recorded on the client and no host device is opened.
intptr_t BLACKWALL_GI_CALL GiEnableOemDeviceSupport(void* self, uint16_t vendor_id, uint16_t product_id,
                                                    uint8_t interface_num, uint8_t collection_num,
                                                    uint32_t supported_input) {
    if (!InputDeviceSlotsEnabled()) {
        return GiNamedRefusalSlot<20>(self, vendor_id, product_id, (uintptr_t{interface_num} << 8) | collection_num);
    }
    auto* obj = static_cast<GameInputObject*>(self);
    if (!obj) return kE_INVALIDARG;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        obj->oem_device_support = true;
        obj->oem_vendor_id = vendor_id;
        obj->oem_product_id = product_id;
        obj->oem_interface_num = interface_num;
        obj->oem_collection_num = collection_num;
        obj->oem_supported_input = supported_input;
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::EnableOemDeviceSupport(vendor=0x" << std::hex << vendor_id
                  << ", product=0x" << product_id << std::dec << ", iface=" << static_cast<uint32_t>(interface_num)
                  << ", collection=" << static_cast<uint32_t>(collection_num) << ", kind=0x" << std::hex
                  << supported_input << std::dec << ") -> S_OK (recorded)\n";
    }
    return kS_OK;
}

// ---------------------------------------------------------------------------
// Issue #943: IGameInputDispatcher (public IID 415EED2E-98CB-42C2-8F28-
// B94601074E31, five slots). Slot 3 Dispatch(quotaInMicroseconds) drains the
// queued callback deliveries oldest first and answers whether work remains;
// slot 4 OpenWaitHandle(HANDLE*) hands out a duplicate of the event that is
// signalled while the queue holds work. A held dispatcher switches the client
// to manual dispatch, and releasing the last reference restores the automatic
// poll-path delivery.
// ---------------------------------------------------------------------------

intptr_t BLACKWALL_GI_CALL DispQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return kE_POINTER;
    *out = nullptr;
    if (!GiGuidIs(riid, kIidIUnknown) && !GiGuidIs(riid, kIidIAgileObject) &&
        !GiGuidIs(riid, kIidIGameInputDispatcher)) {
        return kE_NOINTERFACE;
    }
    static_cast<GiDispatcherProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return kS_OK;
}

intptr_t BLACKWALL_GI_CALL DispAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<GiDispatcherProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GI_CALL DispRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* dispatcher = static_cast<GiDispatcherProxy*>(self);
    const uint32_t remaining = dispatcher->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining != 0) return static_cast<intptr_t>(remaining);
    const std::shared_ptr<GameInputObject> owner = dispatcher->owner;
#if defined(_WIN32)
    if (dispatcher->wait_event) CloseHandle(dispatcher->wait_event);
#endif
    if (!owner) {
        delete dispatcher;
        return 0;
    }
    bool was_last = false;
    {
        std::lock_guard<std::mutex> lk(owner->mu);
        auto& list = owner->dispatchers;
        list.erase(std::remove(list.begin(), list.end(), dispatcher), list.end());
        was_last = owner->live_dispatchers.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }
    delete dispatcher;
    if (was_last) DrainDispatcherQueue(owner.get());
    return 0;
}

intptr_t BLACKWALL_GI_CALL DispDispatch(void* self, uint64_t quota_us, uintptr_t, uintptr_t) {
    auto* dispatcher = static_cast<GiDispatcherProxy*>(self);
    if (!dispatcher || !dispatcher->owner) return 0;
    GameInputObject* obj = dispatcher->owner.get();
    const auto started = std::chrono::steady_clock::now();
    const uint64_t kMaxQuotaUs = 0x7FFFFFFFFFFFFFFFull;
    const uint64_t capped_quota = quota_us > kMaxQuotaUs ? kMaxQuotaUs : quota_us;
    for (;;) {
        GiQueuedCallback item;
        bool have_item = false;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            if (!obj->dispatcher_queue.empty()) {
                item = std::move(obj->dispatcher_queue.front());
                obj->dispatcher_queue.pop_front();
                have_item = true;
            }
        }
        if (!have_item) break;
        DeliverQueuedCallback(obj, item);
        bool more = false;
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            more = !obj->dispatcher_queue.empty();
        }
        if (!more) break;
        // A zero quota flushes exactly one item, as Dispatch documents.
        if (capped_quota == 0) break;
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        if (elapsed >= static_cast<int64_t>(capped_quota)) break;
    }
    SyncDispatcherWaitEvents(obj);
    bool pending = false;
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        pending = !obj->dispatcher_queue.empty();
    }
    return pending ? 1 : 0;
}

intptr_t BLACKWALL_GI_CALL DispOpenWaitHandle(void* self, uintptr_t out_handle, uintptr_t, uintptr_t) {
    auto* dispatcher = static_cast<GiDispatcherProxy*>(self);
    auto** out = reinterpret_cast<void**>(out_handle);
    if (!dispatcher || !out) return kE_INVALIDARG;
    *out = nullptr;
#if defined(_WIN32)
    if (!dispatcher->wait_event) return kE_NOTIMPL;
    HANDLE duplicate = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), dispatcher->wait_event, GetCurrentProcess(), &duplicate, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        return static_cast<int32_t>(0x80004005u);
    }
    *out = duplicate;
    return kS_OK;
#else
    return kE_NOTIMPL;
#endif
}

const std::array<GiComFn, 5> kGiDispatcherVtbl = {
    &DispQueryInterface,
    &DispAddRef,
    &DispRelease,
    reinterpret_cast<GiComFn>(&DispDispatch),
    reinterpret_cast<GiComFn>(&DispOpenWaitHandle),
};

// IGameInput::CreateDispatcher (vtable[14]): with the switch armed, returns a
// dispatcher object and switches the client to manual dispatch until its last
// reference is released. With the switch off it keeps the named counted
// E_NOTIMPL refusal.
intptr_t BLACKWALL_GI_CALL GiCreateDispatcher(void* self, uintptr_t out_dispatcher, uintptr_t, uintptr_t) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<14>(self, out_dispatcher, 0, 0);
    auto* obj = static_cast<GameInputObject*>(self);
    auto** out = reinterpret_cast<void**>(out_dispatcher);
    if (!obj || !out) return kE_INVALIDARG;
    *out = nullptr;
    const std::shared_ptr<GameInputObject> owner = obj->self_weak.lock();
    if (!owner) return kE_INVALIDARG;
    auto* dispatcher = new (std::nothrow) GiDispatcherProxy();
    if (!dispatcher) return kE_OUTOFMEMORY;
    dispatcher->lpVtbl = kGiDispatcherVtbl.data();
    dispatcher->owner = owner;
#if defined(_WIN32)
    dispatcher->wait_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!dispatcher->wait_event) {
        delete dispatcher;
        return kE_OUTOFMEMORY;
    }
#endif
    {
        std::lock_guard<std::mutex> lk(obj->mu);
        obj->dispatchers.push_back(dispatcher);
        obj->live_dispatchers.fetch_add(1, std::memory_order_release);
    }
    SyncDispatcherWaitEvents(obj);
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::CreateDispatcher -> S_OK\n";
    }
    *out = dispatcher;
    return kS_OK;
}

// IGameInput::CreateAggregateDevice (vtable[15], inputKind, device): with the
// switch armed, returns a reference-counted aggregate device that presents the
// union of the virtual gamepad, keyboard and mouse, or E_INVALIDARG when the
// requested kind names none of them. With the switch off it keeps the named
// counted E_NOTIMPL refusal.
intptr_t BLACKWALL_GI_CALL GiCreateAggregateDevice(void* self, uintptr_t input_kind, uintptr_t out_device,
                                                   uintptr_t) {
    if (!InputDeviceSlotsEnabled()) return GiNamedRefusalSlot<15>(self, input_kind, out_device, 0);
    auto* obj = static_cast<GameInputObject*>(self);
    auto** out = reinterpret_cast<void**>(out_device);
    if (!obj || !out) return kE_INVALIDARG;
    *out = nullptr;
    if ((static_cast<uint32_t>(input_kind) & kVirtualAggregateKinds) == 0) return kE_INVALIDARG;
    const std::shared_ptr<GameInputObject> owner = obj->self_weak.lock();
    if (!owner) return kE_INVALIDARG;
    GiDeviceProxy* device = MakeVirtualAggregate(owner);
    if (!device) return kE_OUTOFMEMORY;
    {
        std::lock_guard<std::mutex> lk(obj->aggregates_mu);
        obj->aggregates.push_back(reinterpret_cast<uintptr_t>(device));
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] IGameInput::CreateAggregateDevice(kind=0x" << std::hex << input_kind
                  << std::dec << ") -> S_OK\n";
    }
    *out = device;
    return kS_OK;
}

template <size_t... Is>
constexpr std::array<GiComFn, sizeof...(Is) + 3> MakeGiVtable(std::index_sequence<Is...>) {
    return {
        &GiQueryInterface,
        &GiAddRef,
        &GiRelease,
        &GiNamedRefusalSlot<static_cast<int>(Is + 3)>...,
    };
}

std::array<GiComFn, 22> BuildGiVtable() {
    auto vtbl = MakeGiVtable(std::make_index_sequence<19>{});
    vtbl[3] = &GiGetCurrentTimestamp;
    vtbl[4] = &GiGetCurrentReading;
    vtbl[5] = reinterpret_cast<GiComFn>(&GiGetNextReading);
    vtbl[6] = reinterpret_cast<GiComFn>(&GiGetPreviousReading);
    vtbl[7] = reinterpret_cast<GiComFn>(&GiGetTemporalReading);
    vtbl[8] = reinterpret_cast<GiComFn>(&GiRegisterReadingCallback);
    vtbl[9] = reinterpret_cast<GiComFn>(&GiRegisterDeviceCallback);
    vtbl[10] = reinterpret_cast<GiComFn>(&GiRegisterSystemButtonCallback);
    vtbl[11] = reinterpret_cast<GiComFn>(&GiRegisterKeyboardLayoutCallback);
    vtbl[12] = &GiStopCallback;
    vtbl[13] = &GiUnregisterCallback;
    vtbl[14] = reinterpret_cast<GiComFn>(&GiCreateDispatcher);
    vtbl[15] = reinterpret_cast<GiComFn>(&GiCreateAggregateDevice);
    vtbl[16] = reinterpret_cast<GiComFn>(&GiFindDeviceFromId);
    vtbl[17] = reinterpret_cast<GiComFn>(&GiFindDeviceFromObject);
    vtbl[18] = reinterpret_cast<GiComFn>(&GiFindDeviceFromPlatformHandle);
    vtbl[19] = reinterpret_cast<GiComFn>(&GiFindDeviceFromPlatformString);
    vtbl[20] = reinterpret_cast<GiComFn>(&GiEnableOemDeviceSupport);
    vtbl[21] = &GiSetFocusPolicy;
    return vtbl;
}

const auto kIGameInputVtbl = BuildGiVtable();

}  // namespace

extern "C" {

int32_t GameInputCreate(uint64_t* out_game_input) {
    if (!out_game_input) return kE_INVALIDARG;
    auto obj = std::make_shared<GameInputObject>();
    obj->self_weak = obj;
    obj->lpVtbl = kIGameInputVtbl.data();

    GAMEINPUT_DEVICE_INFO pad{};
    pad.DeviceId = kVirtualGamepadId;
    pad.VendorId = 0x045Eu;   // Microsoft
    pad.ProductId = 0x0B12u;  // Xbox Series X|S Wireless Controller
    pad.SupportedInput = GAMEINPUT_KIND_GAMEPAD | GAMEINPUT_KIND_CONTROLLER_BUTTON |
                         GAMEINPUT_KIND_CONTROLLER_AXIS;
    pad.SupportedRumbleMotors = 0x0Fu;  // Low, High, LeftTrigger, RightTrigger
    std::strncpy(pad.DisplayName, "Blackwall Virtual Xbox Series Controller", sizeof(pad.DisplayName) - 1);
    obj->devices.push_back(pad);

    GAMEINPUT_DEVICE_INFO kb{};
    kb.DeviceId = kVirtualKeyboardId;
    kb.VendorId = 0x045Eu;
    kb.ProductId = 0x0001u;
    kb.SupportedInput = GAMEINPUT_KIND_KEYBOARD;
    kb.SupportedRumbleMotors = 0;
    std::strncpy(kb.DisplayName, "Blackwall Virtual Keyboard", sizeof(kb.DisplayName) - 1);
    obj->devices.push_back(kb);

    // The keyboard + mouse mapper produces one gamepad stream, so a title that
    // enumerates GAMEINPUT_KIND_KEYBOARD | GAMEINPUT_KIND_MOUSE must see both
    // host devices rather than the keyboard alone.
    GAMEINPUT_DEVICE_INFO mouse{};
    mouse.DeviceId = kVirtualMouseId;
    mouse.VendorId = 0x045Eu;
    mouse.ProductId = 0x0002u;
    mouse.SupportedInput = GAMEINPUT_KIND_MOUSE;
    mouse.SupportedRumbleMotors = 0;
    std::strncpy(mouse.DisplayName, "Blackwall Virtual Mouse", sizeof(mouse.DisplayName) - 1);
    obj->devices.push_back(mouse);

    // Seed initial neutral readings so GetCurrentReading succeeds immediately.
    ReadingEntry pad_init{};
    pad_init.device_id = kVirtualGamepadId;
    pad_init.input_kind = GAMEINPUT_KIND_GAMEPAD;
    obj->PushReading(std::move(pad_init));

    ReadingEntry kb_init{};
    kb_init.device_id = kVirtualKeyboardId;
    kb_init.input_kind = GAMEINPUT_KIND_KEYBOARD;
    obj->PushReading(std::move(kb_init));

    ReadingEntry mouse_init{};
    mouse_init.device_id = kVirtualMouseId;
    mouse_init.input_kind = GAMEINPUT_KIND_MOUSE;
    obj->PushReading(std::move(mouse_init));

    // Issue #620: the three virtual devices this client makes available. With
    // BLACKWALL_INPUT_EVIDENCE unset each call is one armed check.
    blackwall::input::InputEvidenceNoteDeviceConnected(blackwall::input::InputKind::Gamepad);
    blackwall::input::InputEvidenceNoteDeviceConnected(blackwall::input::InputKind::Keyboard);
    blackwall::input::InputEvidenceNoteDeviceConnected(blackwall::input::InputKind::Mouse);

    const uint64_t h = reinterpret_cast<uint64_t>(obj.get());
    {
        std::lock_guard<std::mutex> lk(State().mu);
        State().instances[h] = std::move(obj);
    }
    *out_game_input = h;
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] GameInputCreate() -> S_OK (IGameInput*=0x"
                  << std::hex << h << std::dec << ")\n";
    }
    return kS_OK;
}

int32_t GameInputDestroy(uint64_t game_input) {
    std::shared_ptr<GameInputObject> removed;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().instances.find(game_input);
        if (it == State().instances.end()) return kE_HANDLE;
        removed = std::move(it->second);
        State().instances.erase(it);
    }
    // Stop and join the poll thread outside the instance map lock: a callback
    // running on that thread may take the client lock or ask for its handle.
    removed->RequestPollStop();
    return kS_OK;
}

uint64_t GameInputGetCurrentTimestamp(uint64_t game_input) {
    auto obj = GetInstance(game_input);
    if (!obj) return 0;
    return obj->NowUs();
}

int32_t GameInputEnumerateDevices(
    uint64_t game_input,
    uint32_t input_kind,
    uint64_t* out_device_ids,
    uint32_t capacity,
    uint32_t* out_count) {
    if (!out_count) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    std::lock_guard<std::mutex> lk(obj->mu);
    uint32_t count = 0;
    for (const auto& d : obj->devices) {
        if (input_kind == GAMEINPUT_KIND_UNKNOWN || (d.SupportedInput & input_kind) != 0) {
            if (out_device_ids && count < capacity) {
                out_device_ids[count] = d.DeviceId;
            }
            ++count;
        }
    }
    *out_count = count;
    return kS_OK;
}

int32_t GameInputGetDeviceInfo(
    uint64_t game_input,
    uint64_t device_id,
    GAMEINPUT_DEVICE_INFO* out_info) {
    if (!out_info) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    std::lock_guard<std::mutex> lk(obj->mu);
    for (const auto& d : obj->devices) {
        if (d.DeviceId == device_id) {
            *out_info = d;
            return kS_OK;
        }
    }
    return kE_INVALIDARG;
}

int32_t GameInputGetCurrentReading(
    uint64_t game_input,
    uint32_t input_kind,
    uint64_t device_id,
    uint64_t* out_reading) {
    if (!out_reading) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    std::lock_guard<std::mutex> lk(obj->mu);
    for (auto it = obj->history.rbegin(); it != obj->history.rend(); ++it) {
        const bool kind_ok = (input_kind == GAMEINPUT_KIND_UNKNOWN) || ((it->input_kind & input_kind) != 0);
        const bool dev_ok = (device_id == 0) || (it->device_id == device_id);
        if (kind_ok && dev_ok) {
            *out_reading = it->handle;
            // Issue #620: the scripted C reading path counts the reading and a
            // state change whenever the state served differs from the previous
            // one for that kind. Inert with the switch unset.
            if (blackwall::input::InputEvidenceArmed()) {
                bool state_changed = false;
                uint64_t detail = 0;
                blackwall::input::InputKind kind = blackwall::input::InputKind::Mouse;
                if (it->input_kind == GAMEINPUT_KIND_GAMEPAD) {
                    kind = blackwall::input::InputKind::Gamepad;
                    state_changed =
                        std::memcmp(&it->gamepad, &obj->c_gamepad, sizeof(it->gamepad)) != 0;
                    obj->c_gamepad = it->gamepad;
                    detail = it->gamepad.Buttons;
                } else if (it->input_kind == GAMEINPUT_KIND_KEYBOARD) {
                    kind = blackwall::input::InputKind::Keyboard;
                    state_changed = !SameKeyState(it->keys, obj->c_keys);
                    obj->c_keys = it->keys;
                    detail = it->keys.size();
                } else {
                    state_changed =
                        std::memcmp(&it->mouse, &obj->c_mouse, sizeof(it->mouse)) != 0;
                    obj->c_mouse = it->mouse;
                    detail = it->mouse.Buttons;
                }
                blackwall::input::InputEvidenceNoteReading(kind, state_changed, it->handle, detail);
            }
            return kS_OK;
        }
    }
    return kGAMEINPUT_E_READING_NOT_FOUND;
}

int32_t GameInputGetNextReading(
    uint64_t game_input,
    uint64_t reference_reading,
    uint32_t input_kind,
    uint64_t device_id,
    uint64_t* out_reading) {
    if (!out_reading) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    std::lock_guard<std::mutex> lk(obj->mu);
    for (const auto& e : obj->history) {
        if (e.handle <= reference_reading) continue;
        const bool kind_ok = (input_kind == GAMEINPUT_KIND_UNKNOWN) || ((e.input_kind & input_kind) != 0);
        const bool dev_ok = (device_id == 0) || (e.device_id == device_id);
        if (kind_ok && dev_ok) {
            *out_reading = e.handle;
            return kS_OK;
        }
    }
    return kGAMEINPUT_E_READING_NOT_FOUND;
}

int32_t GameInputGetPreviousReading(
    uint64_t game_input,
    uint64_t reference_reading,
    uint32_t input_kind,
    uint64_t device_id,
    uint64_t* out_reading) {
    if (!out_reading) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    std::lock_guard<std::mutex> lk(obj->mu);
    for (auto it = obj->history.rbegin(); it != obj->history.rend(); ++it) {
        if (it->handle >= reference_reading) continue;
        const bool kind_ok = (input_kind == GAMEINPUT_KIND_UNKNOWN) || ((it->input_kind & input_kind) != 0);
        const bool dev_ok = (device_id == 0) || (it->device_id == device_id);
        if (kind_ok && dev_ok) {
            *out_reading = it->handle;
            return kS_OK;
        }
    }
    return kGAMEINPUT_E_READING_NOT_FOUND;
}

uint64_t GameInputGetReadingTimestamp(uint64_t game_input, uint64_t reading) {
    auto obj = GetInstance(game_input);
    if (!obj) return 0;
    std::lock_guard<std::mutex> lk(obj->mu);
    for (const auto& e : obj->history) {
        if (e.handle == reading) return e.timestamp_us;
    }
    return 0;
}

int32_t GameInputGetGamepadState(
    uint64_t game_input,
    uint64_t reading,
    GAMEINPUT_GAMEPAD_STATE* out_state) {
    if (!out_state) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    std::lock_guard<std::mutex> lk(obj->mu);
    for (const auto& e : obj->history) {
        if (e.handle == reading && e.input_kind == GAMEINPUT_KIND_GAMEPAD) {
            *out_state = e.gamepad;
            return kS_OK;
        }
    }
    return kGAMEINPUT_E_READING_NOT_FOUND;
}

uint32_t GameInputGetKeyState(
    uint64_t game_input,
    uint64_t reading,
    uint32_t max_keys,
    GAMEINPUT_KEY_STATE* out_keys) {
    auto obj = GetInstance(game_input);
    if (!obj) return 0;
    if (reading == 0) {
        // No reading named: the host keyboard right now, in the same shape. A
        // convenience for a script that wants live state; a real reading is
        // still a snapshot and never changes.
        std::vector<GAMEINPUT_KEY_STATE> live;
        GAMEINPUT_MOUSE_STATE unused_mouse{};
        SampleHostKeyboardMouse(&live, &unused_mouse);
        const uint32_t n = std::min<uint32_t>(max_keys, static_cast<uint32_t>(live.size()));
        if (out_keys && n > 0) {
            std::memcpy(out_keys, live.data(), n * sizeof(GAMEINPUT_KEY_STATE));
        }
        return n;
    }
    std::lock_guard<std::mutex> lk(obj->mu);
    for (const auto& e : obj->history) {
        if (e.handle == reading && e.input_kind == GAMEINPUT_KIND_KEYBOARD) {
            const uint32_t n = std::min<uint32_t>(max_keys, static_cast<uint32_t>(e.keys.size()));
            if (out_keys && n > 0) {
                std::memcpy(out_keys, e.keys.data(), n * sizeof(GAMEINPUT_KEY_STATE));
            }
            return n;
        }
    }
    return 0;
}

int32_t GameInputGetMouseState(
    uint64_t game_input,
    uint64_t reading,
    GAMEINPUT_MOUSE_STATE* out_state) {
    if (!out_state) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;
    if (reading == 0) {
        std::vector<GAMEINPUT_KEY_STATE> unused_keys;
        SampleHostKeyboardMouse(&unused_keys, out_state);
        return kS_OK;
    }
    std::lock_guard<std::mutex> lk(obj->mu);
    for (const auto& e : obj->history) {
        if (e.handle == reading && e.input_kind == GAMEINPUT_KIND_MOUSE) {
            *out_state = e.mouse;
            return kS_OK;
        }
    }
    return kGAMEINPUT_E_READING_NOT_FOUND;
}

int32_t GameInputSetRumbleState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_RUMBLE_PARAMS* params) {
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;
    std::lock_guard<std::mutex> lk(obj->mu);
    GAMEINPUT_RUMBLE_PARAMS p{};
    if (params) {
        p.LowFrequency = std::clamp(params->LowFrequency, 0.0f, 1.0f);
        p.HighFrequency = std::clamp(params->HighFrequency, 0.0f, 1.0f);
        p.LeftTrigger = std::clamp(params->LeftTrigger, 0.0f, 1.0f);
        p.RightTrigger = std::clamp(params->RightTrigger, 0.0f, 1.0f);
    }
    obj->rumble[device_id] = p;
    // The same clamp-and-send reaches the raw HID pad when one is attached: a
    // DualShock 4 or DualSense takes the two main motors and a DualSense takes
    // the trigger motors too, so a title's four-motor request lands where the
    // pad can carry it. A pad that is not there answers false and nothing else
    // changes.
    blackwall::gameinput::SendHidRumble(p);
    return kS_OK;
}

int32_t GameInputGetRumbleState(
    uint64_t game_input,
    uint64_t device_id,
    GAMEINPUT_RUMBLE_PARAMS* out_params) {
    if (!out_params) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;
    std::lock_guard<std::mutex> lk(obj->mu);
    auto it = obj->rumble.find(device_id);
    if (it == obj->rumble.end()) {
        *out_params = {};
    } else {
        *out_params = it->second;
    }
    return kS_OK;
}

int32_t GameInputInjectGamepadState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_GAMEPAD_STATE* state) {
    if (!state) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    ReadingEntry entry{};
    entry.device_id = device_id == 0 ? kVirtualGamepadId : device_id;
    entry.input_kind = GAMEINPUT_KIND_GAMEPAD;
    entry.gamepad = *state;
    entry.gamepad.LeftTrigger = std::clamp(entry.gamepad.LeftTrigger, 0.0f, 1.0f);
    entry.gamepad.RightTrigger = std::clamp(entry.gamepad.RightTrigger, 0.0f, 1.0f);
    entry.gamepad.LeftThumbstickX = std::clamp(entry.gamepad.LeftThumbstickX, -1.0f, 1.0f);
    entry.gamepad.LeftThumbstickY = std::clamp(entry.gamepad.LeftThumbstickY, -1.0f, 1.0f);
    entry.gamepad.RightThumbstickX = std::clamp(entry.gamepad.RightThumbstickX, -1.0f, 1.0f);
    entry.gamepad.RightThumbstickY = std::clamp(entry.gamepad.RightThumbstickY, -1.0f, 1.0f);

    std::lock_guard<std::mutex> lk(obj->mu);
    obj->injected_gamepad = entry.gamepad;
    obj->gamepad_injected = true;
    obj->injected_raw_report.clear();
    {
        std::lock_guard<std::mutex> pad_lk(PadRawReports().mu);
        PadRawReports().bytes.clear();
    }
    obj->PushReading(std::move(entry));
    return kS_OK;
}

int32_t GameInputInjectHidReport(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_HID_REPORT* report) {
    if (!report) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;
    if (report->Length > 4096u) return kE_INVALIDARG;
    if (report->Length > 0 && !report->Data) return kE_INVALIDARG;
    const auto type = blackwall::gameinput::ClassifyHidPad(report->VendorId, report->ProductId);
    GAMEINPUT_GAMEPAD_STATE decoded{};
    if (!blackwall::gameinput::DecodeHidReport(type, report->ReportId, report->Data, report->Length, &decoded)) {
        return kS_FALSE;
    }
    std::vector<uint8_t> raw;
    raw.reserve(1 + report->Length);
    raw.push_back(report->ReportId);
    if (report->Length > 0) raw.insert(raw.end(), report->Data, report->Data + report->Length);
    ReadingEntry entry{};
    entry.device_id = device_id == 0 ? kVirtualGamepadId : device_id;
    entry.input_kind = GAMEINPUT_KIND_GAMEPAD;
    entry.gamepad = decoded;
    entry.raw_report = raw;
    std::lock_guard<std::mutex> lk(obj->mu);
    obj->injected_gamepad = decoded;
    obj->gamepad_injected = true;
    obj->injected_raw_report = raw;
    {
        std::lock_guard<std::mutex> pad_lk(PadRawReports().mu);
        PadRawReports().bytes = std::move(raw);
    }
    obj->PushReading(std::move(entry));
    return kS_OK;
}

int32_t GameInputInjectKeyState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_KEY_STATE* keys,
    uint32_t key_count) {
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    ReadingEntry entry{};
    entry.device_id = device_id == 0 ? kVirtualKeyboardId : device_id;
    entry.input_kind = GAMEINPUT_KIND_KEYBOARD;
    if (keys && key_count > 0) {
        entry.keys.assign(keys, keys + key_count);
    }

    std::lock_guard<std::mutex> lk(obj->mu);
    obj->injected_keys = entry.keys;
    obj->keyboard_injected = true;
    obj->PushReading(std::move(entry));
    return kS_OK;
}

int32_t GameInputInjectMouseState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_MOUSE_STATE* state) {
    if (!state) return kE_INVALIDARG;
    auto obj = GetInstance(game_input);
    if (!obj) return kE_HANDLE;

    ReadingEntry entry{};
    entry.device_id = device_id == 0 ? kVirtualMouseId : device_id;
    entry.input_kind = GAMEINPUT_KIND_MOUSE;
    entry.mouse = *state;
    // Only the seven button bits the public enum defines are kept.
    entry.mouse.Buttons &=
        GAMEINPUT_MOUSE_LEFT | GAMEINPUT_MOUSE_RIGHT | GAMEINPUT_MOUSE_MIDDLE | GAMEINPUT_MOUSE_BUTTON4 |
        GAMEINPUT_MOUSE_BUTTON5 | GAMEINPUT_MOUSE_WHEEL_TILT_LEFT | GAMEINPUT_MOUSE_WHEEL_TILT_RIGHT;

    std::lock_guard<std::mutex> lk(obj->mu);
    obj->injected_mouse = entry.mouse;
    obj->mouse_injected = true;
    obj->PushReading(std::move(entry));
    return kS_OK;
}

// ---------------------------------------------------------------------------
// Raw HID gamepads (DualShock 4 / DualSense)
// ---------------------------------------------------------------------------

int32_t GameInputGetHidDeviceType(uint16_t vendor_id, uint16_t product_id) {
    return static_cast<int32_t>(blackwall::gameinput::ClassifyHidPad(vendor_id, product_id));
}

int32_t GameInputDecodeHidReport(const GAMEINPUT_HID_REPORT* report, GAMEINPUT_GAMEPAD_STATE* out_state) {
    if (!report || !out_state) return kE_INVALIDARG;
    const blackwall::gameinput::HidPadType type =
        blackwall::gameinput::ClassifyHidPad(report->VendorId, report->ProductId);
    if (type == blackwall::gameinput::HidPadType::None) return 1;  // S_FALSE: not a PlayStation pad
    const bool ok = blackwall::gameinput::DecodeHidReport(type, report->ReportId, report->Data, report->Length,
                                                          out_state);
    return ok ? kS_OK : 1;  // S_FALSE: a report this pad does not send, or a short one
}

// ---------------------------------------------------------------------------
// Keyboard + mouse to virtual gamepad
// ---------------------------------------------------------------------------

int32_t GameInputSetKeyboardMouseConfig(const GAMEINPUT_KBM_CONFIG* config) {
    if (!config) return kE_INVALIDARG;
    blackwall::gameinput::KbmConfig next = blackwall::gameinput::DefaultKbmConfig();
    next.enabled = config->Enabled != 0;
    if (config->Bindings && config->BindingCount > 0) {
        if (config->BindingCount > 256u) return kE_INVALIDARG;
        next.bindings.clear();
        next.bindings.reserve(config->BindingCount);
        for (uint32_t i = 0; i < config->BindingCount; ++i) {
            blackwall::gameinput::KbmBinding binding;
            binding.virtual_key = config->Bindings[i].VirtualKey;
            binding.button = config->Bindings[i].Button;
            next.bindings.push_back(binding);
        }
    }
    next.left_stick_up = config->LeftStickUp;
    next.left_stick_down = config->LeftStickDown;
    next.left_stick_left = config->LeftStickLeft;
    next.left_stick_right = config->LeftStickRight;
    next.right_stick_up = config->RightStickUp;
    next.right_stick_down = config->RightStickDown;
    next.right_stick_left = config->RightStickLeft;
    next.right_stick_right = config->RightStickRight;
    next.left_trigger = config->LeftTriggerKey;
    next.right_trigger = config->RightTriggerKey;
    for (size_t i = 0; i < next.mouse_buttons.size(); ++i) next.mouse_buttons[i] = config->MouseButtons[i];
    next.mouse_sensitivity = config->MouseSensitivity > 0.0f ? config->MouseSensitivity : 0.0f;
    next.mouse_dead_zone = std::max(0.0f, config->MouseDeadZone);
    next.invert_mouse_y = config->InvertMouseY != 0;
    next.right_button_is_trigger = config->RightButtonIsTrigger != 0;
    {
        std::lock_guard<std::mutex> lk(KbmMutex());
        KbmConfig() = std::move(next);
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] keyboard + mouse map installed (" << config->BindingCount
                  << " button bindings)\n";
    }
    return kS_OK;
}

int32_t GameInputResetKeyboardMouseConfig(void) {
    {
        std::lock_guard<std::mutex> lk(KbmMutex());
        KbmConfig() = blackwall::gameinput::DefaultKbmConfig();
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] keyboard + mouse map reset to the built-in one\n";
    }
    return kS_OK;
}

int32_t GameInputTranslateKeyboardMouse(
    const GAMEINPUT_KEYBOARD_MOUSE_STATE* input,
    GAMEINPUT_GAMEPAD_STATE* out_state) {
    if (!input || !out_state) return kE_INVALIDARG;
    blackwall::gameinput::KbmState state;
    state.pressed_keys = input->PressedKeys;
    state.pressed_key_count = input->PressedKeyCount;
    state.mouse_delta_x = input->MouseDeltaX;
    state.mouse_delta_y = input->MouseDeltaY;
    state.mouse_buttons = input->MouseButtons;
    blackwall::gameinput::TranslateKeyboardMouse(KbmConfigSnapshot(), state, out_state);
    return kS_OK;
}

int32_t GameInputGetHidHaptics(uint16_t vendor_id, uint16_t product_id, uint32_t* out_motor_mask) {
    if (!out_motor_mask) return kE_INVALIDARG;
    *out_motor_mask = 0;
    const auto type = blackwall::gameinput::ClassifyHidPad(vendor_id, product_id);
    if (type == blackwall::gameinput::HidPadType::None) return kS_FALSE;
    *out_motor_mask = blackwall::gameinput::HapticsForPad(type).mask();
    return kS_OK;
}

int32_t GameInputEncodeHidRumble(
    uint16_t vendor_id,
    uint16_t product_id,
    uint32_t transport,
    const GAMEINPUT_RUMBLE_PARAMS* params,
    uint8_t* out_report,
    uint32_t capacity,
    uint32_t* out_bytes) {
    if (!out_bytes) return kE_INVALIDARG;
    *out_bytes = 0;
    const auto type = blackwall::gameinput::ClassifyHidPad(vendor_id, product_id);
    if (type == blackwall::gameinput::HidPadType::None) return kS_FALSE;
    GAMEINPUT_RUMBLE_PARAMS p{};
    if (params) {
        p.LowFrequency = std::clamp(params->LowFrequency, 0.0f, 1.0f);
        p.HighFrequency = std::clamp(params->HighFrequency, 0.0f, 1.0f);
        p.LeftTrigger = std::clamp(params->LeftTrigger, 0.0f, 1.0f);
        p.RightTrigger = std::clamp(params->RightTrigger, 0.0f, 1.0f);
    }
    const auto way = transport == GAMEINPUT_HID_TRANSPORT_BLUETOOTH
                         ? blackwall::gameinput::HidTransport::Bluetooth
                         : blackwall::gameinput::HidTransport::Usb;
    *out_bytes = blackwall::gameinput::EncodeHidRumbleReport(type, way, p, out_report, capacity);
    return *out_bytes != 0 ? kS_OK : kS_FALSE;
}

int32_t GameInputSetHidRumble(const GAMEINPUT_RUMBLE_PARAMS* params) {
    GAMEINPUT_RUMBLE_PARAMS p{};
    if (params) {
        p.LowFrequency = std::clamp(params->LowFrequency, 0.0f, 1.0f);
        p.HighFrequency = std::clamp(params->HighFrequency, 0.0f, 1.0f);
        p.LeftTrigger = std::clamp(params->LeftTrigger, 0.0f, 1.0f);
        p.RightTrigger = std::clamp(params->RightTrigger, 0.0f, 1.0f);
    }
    return blackwall::gameinput::SendHidRumble(p) ? kS_OK : kS_FALSE;
}

int32_t GameInputSetKeyboardMouseEnabled(uint32_t enabled) {
    {
        std::lock_guard<std::mutex> lk(KbmMutex());
        KbmConfig().enabled = enabled != 0;
    }
    if (GameInputTraceEnabled()) {
        std::cerr << "[Blackwall][GameInput] keyboard + mouse mapper " << (enabled ? "enabled" : "disabled")
                  << "\n";
    }
    return kS_OK;
}

}  // extern "C"
