// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#endif

#include "blackwall/input/gameinput_abi.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_gameinput] FAILED: " #cond                      \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_gameinput] FAILED: " #a " == " #b               \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

// ---------------------------------------------------------------------------
// The COM surface a title uses: IGameInput*, IGameInputDevice* and
// IGameInputReading* are called through their vtables, with the slot numbers
// and structure offsets of the console GameInput.dll.
// ---------------------------------------------------------------------------
#if defined(_WIN32)
#define GI_CALL __stdcall
#else
#define GI_CALL
#endif

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t (GI_CALL*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

struct Guid {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t d4[8];
};
const Guid kIidIUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidUnrelated = {0x12345678u, 0x1234u, 0x5678u, {1, 2, 3, 4, 5, 6, 7, 8}};

struct DeviceEvents {
    int count = 0;
    void* devices[8] = {};
    uint64_t token = 0;
    void* device = nullptr;
    uint64_t timestamp = 0;
    uint32_t current_status = 0;
    uint32_t previous_status = 0xFFFFFFFFu;
};

void GI_CALL OnDevice(uint64_t token, void* context, void* device, uint64_t timestamp, uint32_t current_status,
                      uint32_t previous_status) {
    auto* events = static_cast<DeviceEvents*>(context);
    if (events->count < static_cast<int>(std::size(events->devices))) {
        events->devices[events->count] = device;
    }
    ++events->count;
    events->token = token;
    events->device = device;
    events->timestamp = timestamp;
    events->current_status = current_status;
    events->previous_status = previous_status;
}

constexpr int kGiGetCurrentReading = 4;
constexpr int kGiGetNextReading = 5;
constexpr int kGiGetPreviousReading = 6;
constexpr int kGiGetTemporalReading = 7;
constexpr int kGiRegisterReadingCallback = 8;
constexpr int kGiRegisterDeviceCallback = 9;
constexpr int kGiRegisterSystemButtonCallback = 10;
constexpr int kGiRegisterKeyboardLayoutCallback = 11;
constexpr int kGiStopCallback = 12;
constexpr int kGiUnregisterCallback = 13;
constexpr int kGiCreateDispatcher = 14;
constexpr int kGiCreateAggregateDevice = 15;
constexpr int kGiFindDeviceFromId = 16;
constexpr int kGiFindDeviceFromObject = 17;
constexpr int kGiFindDeviceFromPlatformHandle = 18;
constexpr int kGiFindDeviceFromPlatformString = 19;
constexpr int kGiEnableOemDeviceSupport = 20;
constexpr int kGiSetFocusPolicy = 21;
constexpr int kDevGetDeviceInfo = 3;
constexpr int kDevGetDeviceStatus = 4;
constexpr int kDevSetRumbleState = 10;
constexpr int kReadGetInputKind = 3;
constexpr int kReadGetSequenceNumber = 4;
constexpr int kReadGetTimestamp = 5;
constexpr int kReadGetDevice = 6;
constexpr int kReadGetKeyCount = 14;
constexpr int kReadGetKeyState = 15;
constexpr int kReadGetMouseState = 16;
constexpr int kReadGetGamepadState = 22;
constexpr uint32_t kKindGamepad = 0x00040000u;  // the bit the test title checks
constexpr uint32_t kKindKeyboard = 0x00000010u;
constexpr uint32_t kKindMouse = 0x00000020u;
constexpr uint32_t kKindControllerAxis = 0x00000002u;
constexpr intptr_t kReadingNotFound = static_cast<intptr_t>(static_cast<int32_t>(0x838A0003u));
constexpr intptr_t kReferenceTooOld = static_cast<intptr_t>(static_cast<int32_t>(0x838A0004u));
constexpr intptr_t kNoInterface = static_cast<intptr_t>(static_cast<int32_t>(0x80004002u));
constexpr intptr_t kInvalidArg = static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));
constexpr intptr_t kDeviceNotFound = static_cast<intptr_t>(static_cast<int32_t>(0x838A0002u));

// Issue #845: the keyboard layout callback shape. Nothing changes the layout in
// the offline model, so the callback is registered and unregistered, never run.
void GI_CALL OnKeyboardLayout(uint64_t, void*, void*, uint64_t, uint32_t, uint32_t) {}

void SetDeviceSlotsSwitch(const char* value) {
#if defined(_WIN32)
    _putenv_s("BLACKWALL_INPUT_DEVICE_SLOTS", value);
#else
    if (value && value[0] != '\0') {
        setenv("BLACKWALL_INPUT_DEVICE_SLOTS", value, 1);
    } else {
        unsetenv("BLACKWALL_INPUT_DEVICE_SLOTS");
    }
#endif
}

// Captures what the shim writes to stderr for the duration of one call, so a
// refused slot can be checked for its name and count. Windows CRT descriptor
// only; the non-Windows build captures nothing.
template <typename Fn>
std::string CaptureStderr(Fn&& run) {
#if defined(_WIN32)
    std::fflush(stderr);
    const int saved_fd = _dup(_fileno(stderr));
    char path[64];
    std::snprintf(path, sizeof(path), "bw_gi_stderr_%ld.txt", static_cast<long>(_getpid()));
    std::FILE* file = nullptr;
    if (fopen_s(&file, path, "w+") != 0) file = nullptr;
    if (saved_fd < 0 || file == nullptr) return {};
    _dup2(_fileno(file), _fileno(stderr));
    run();
    std::fflush(stderr);
    _dup2(saved_fd, _fileno(stderr));
    _close(saved_fd);
    std::string out;
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    if (size > 0) {
        out.resize(static_cast<size_t>(size));
        std::fseek(file, 0, SEEK_SET);
        out.resize(std::fread(&out[0], 1, out.size(), file));
    }
    std::fclose(file);
    std::remove(path);
    return out;
#else
    run();
    return {};
#endif
}

struct ReadingEvents {
    int count = 0;
    uint64_t token = 0;
    uint32_t buttons = 0;
    uint64_t sequence = 0;
    bool has_overrun = true;
};

void GI_CALL OnReading(uint64_t token, void* context, void* reading, bool has_overrun) {
    auto* events = static_cast<ReadingEvents*>(context);
    ++events->count;
    events->token = token;
    events->has_overrun = has_overrun;
    if (reading) {
        GAMEINPUT_GAMEPAD_STATE state{};
        const intptr_t ok = Call(reading, kReadGetGamepadState, &state);
        if ((ok & 0xFF) != 0) events->buttons = state.Buttons;
        events->sequence = static_cast<uint64_t>(Call(reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad}));
    }
}

struct SystemButtonEvents {
    int count = 0;
};

void GI_CALL OnSystemButton(uint64_t, void* context, void*, uint64_t, uint32_t, uint32_t) {
    ++static_cast<SystemButtonEvents*>(context)->count;
}

struct PollReadingEvents {
    std::atomic<int> count{0};
    std::atomic<uint32_t> buttons{0};
    std::atomic<uint64_t> sequence{0};
    std::atomic<uint64_t> thread_token{0};
    std::atomic<uint64_t> main_token{0};
    std::atomic<bool> on_poll_thread{false};
};

void GI_CALL OnPollReading(uint64_t, void* context, void* reading, bool) {
    auto* events = static_cast<PollReadingEvents*>(context);
    const uint64_t token = std::hash<std::thread::id>{}(std::this_thread::get_id());
    events->thread_token.store(token);
    if (token != events->main_token.load()) events->on_poll_thread.store(true);
    if (reading) {
        GAMEINPUT_GAMEPAD_STATE state{};
        if ((Call(reading, kReadGetGamepadState, &state) & 0xFF) != 0) {
            events->buttons.store(state.Buttons);
        }
        events->sequence.store(
            static_cast<uint64_t>(Call(reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad})));
    }
    ++events->count;
}

void SetPollCadence(const char* value) {
#if defined(_WIN32)
    _putenv_s("BLACKWALL_INPUT_POLL_MS", value);
#else
    if (value && value[0] != '\0') {
        setenv("BLACKWALL_INPUT_POLL_MS", value, 1);
    } else {
        unsetenv("BLACKWALL_INPUT_POLL_MS");
    }
#endif
}

void WaitForPollCount(const std::atomic<int>& counter, int expected, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (counter.load() < expected && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void WaitPollTicks(int milliseconds) {
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

// Issue #850: one background poll thread starts on the first reading callback
// when the cadence switch is positive, samples the virtual device state,
// records into the shared ring and fires active reading callbacks on that
// thread. A zero cadence leaves the synchronous path unchanged.
int RunPollPumpChecks() {
    const uint64_t main_token = std::hash<std::thread::id>{}(std::this_thread::get_id());
    SetPollCadence("5");
    uint64_t gi = 0;
    SX_CHECK_EQ(GameInputCreate(&gi), 0);
    void* input = reinterpret_cast<void*>(gi);
    GAMEINPUT_GAMEPAD_STATE neutral{};
    SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &neutral), 0);

    void* r0 = nullptr;
    SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr), &r0),
                intptr_t{0});
    SX_CHECK(r0 != nullptr);
    const intptr_t seq0 = Call(r0, kReadGetSequenceNumber, uintptr_t{kKindGamepad});

    PollReadingEvents events;
    events.main_token.store(main_token);
    uint64_t token = 0;
    SX_CHECK_EQ(Call(input, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                     uintptr_t{kKindGamepad}, 0.0f, static_cast<void*>(&events), &OnPollReading, &token),
                intptr_t{0});
    SX_CHECK(token != 0);
    SX_CHECK_EQ(events.count.load(), 0);

    GAMEINPUT_GAMEPAD_STATE step1{};
    step1.Buttons = GAMEINPUT_GAMEPAD_A;
    SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step1), 0);
    WaitForPollCount(events.count, 1, 2000);
    SX_CHECK_EQ(events.count.load(), 1);
    SX_CHECK_EQ(events.buttons.load(), static_cast<uint32_t>(GAMEINPUT_GAMEPAD_A));
    SX_CHECK_EQ(events.sequence.load(), static_cast<uint64_t>(seq0 + 1));
    SX_CHECK(events.on_poll_thread.load());

    // Repeated polls with no state change neither re-fire nor append a ring entry.
    WaitPollTicks(150);
    SX_CHECK_EQ(events.count.load(), 1);
    void* r1 = nullptr;
    SX_CHECK_EQ(Call(input, kGiGetNextReading, r0, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr), &r1),
                intptr_t{0});
    SX_CHECK(r1 != nullptr);
    SX_CHECK_EQ(Call(r1, kReadGetSequenceNumber, uintptr_t{kKindGamepad}), seq0 + 1);
    void* extra = nullptr;
    SX_CHECK_EQ(Call(input, kGiGetNextReading, r1, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr), &extra),
                kReadingNotFound);
    SX_CHECK(extra == nullptr);

    // A second registration shares the one poll thread; a threshold above the
    // analog delta holds its callback back until an axis change meets it.
    PollReadingEvents threshold_events;
    threshold_events.main_token.store(main_token);
    uint64_t threshold_token = 0;
    SX_CHECK_EQ(Call(input, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                     uintptr_t{kKindGamepad}, 0.25f, static_cast<void*>(&threshold_events), &OnPollReading,
                     &threshold_token),
                intptr_t{0});
    SX_CHECK(threshold_token != 0 && threshold_token != token);
    WaitPollTicks(100);
    SX_CHECK_EQ(threshold_events.count.load(), 0);

    GAMEINPUT_GAMEPAD_STATE step2 = step1;
    step2.LeftThumbstickX = 0.1f;
    SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step2), 0);
    WaitForPollCount(events.count, 2, 2000);
    SX_CHECK_EQ(events.count.load(), 2);
    WaitPollTicks(150);
    SX_CHECK_EQ(threshold_events.count.load(), 0);

    GAMEINPUT_GAMEPAD_STATE step3 = step2;
    step3.LeftThumbstickX = 0.6f;
    SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step3), 0);
    WaitForPollCount(threshold_events.count, 1, 2000);
    SX_CHECK_EQ(threshold_events.count.load(), 1);
    SX_CHECK_EQ(events.count.load(), 3);
    SX_CHECK(threshold_events.on_poll_thread.load());
    SX_CHECK_EQ(threshold_events.thread_token.load(), events.thread_token.load());
    SX_CHECK_EQ(threshold_events.buttons.load(), static_cast<uint32_t>(GAMEINPUT_GAMEPAD_A));
    Call(r0, 2);
    Call(r1, 2);
    SX_CHECK_EQ(GameInputDestroy(gi), 0);

    // Cadence zero disables the thread: no callback or ring entry appears
    // without the synchronous reading call, which keeps firing the callback.
    SetPollCadence("0");
    uint64_t gi_zero = 0;
    SX_CHECK_EQ(GameInputCreate(&gi_zero), 0);
    void* input_zero = reinterpret_cast<void*>(gi_zero);
    GAMEINPUT_GAMEPAD_STATE zero_neutral{};
    SX_CHECK_EQ(GameInputInjectGamepadState(gi_zero, 0, &zero_neutral), 0);
    void* z0 = nullptr;
    SX_CHECK_EQ(Call(input_zero, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr), &z0),
                intptr_t{0});
    SX_CHECK(z0 != nullptr);
    const intptr_t zseq0 = Call(z0, kReadGetSequenceNumber, uintptr_t{kKindGamepad});
    PollReadingEvents zero_events;
    zero_events.main_token.store(main_token);
    uint64_t zero_token = 0;
    SX_CHECK_EQ(Call(input_zero, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                     uintptr_t{kKindGamepad}, 0.0f, static_cast<void*>(&zero_events), &OnPollReading,
                     &zero_token),
                intptr_t{0});
    SX_CHECK(zero_token != 0);
    GAMEINPUT_GAMEPAD_STATE z_step{};
    z_step.Buttons = GAMEINPUT_GAMEPAD_B;
    SX_CHECK_EQ(GameInputInjectGamepadState(gi_zero, 0, &z_step), 0);
    WaitPollTicks(150);
    SX_CHECK_EQ(zero_events.count.load(), 0);
    void* z_next = nullptr;
    SX_CHECK_EQ(Call(input_zero, kGiGetNextReading, z0, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                     &z_next),
                kReadingNotFound);
    SX_CHECK(z_next == nullptr);
    void* z1 = nullptr;
    SX_CHECK_EQ(Call(input_zero, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr), &z1),
                intptr_t{0});
    SX_CHECK(z1 != nullptr);
    SX_CHECK_EQ(zero_events.count.load(), 1);
    SX_CHECK(!zero_events.on_poll_thread.load());
    SX_CHECK_EQ(Call(z1, kReadGetSequenceNumber, uintptr_t{kKindGamepad}), zseq0 + 1);
    Call(z0, 2);
    Call(z1, 2);
    SX_CHECK_EQ(GameInputDestroy(gi_zero), 0);
    SetPollCadence("");
    return 0;
}

int main() {
#if defined(_WIN32)
    // Issue #845: arm the shim trace so a refused slot's printed name and count
    // can be read from captured stderr. The flag is cached on first use.
    _putenv_s("BLACKWALL_TRACE", "1");
#endif
    SX_CHECK_EQ(RunPollPumpChecks(), 0);
    uint64_t gi = 0;
    SX_CHECK_EQ(GameInputCreate(&gi), 0);
    SX_CHECK(gi != 0);
    SX_CHECK(GameInputGetCurrentTimestamp(gi) > 0);

    // 1. Enumerate virtual Scarlett controller
    uint64_t dev_ids[4] = {};
    uint32_t dev_count = 0;
    SX_CHECK_EQ(GameInputEnumerateDevices(gi, GAMEINPUT_KIND_GAMEPAD, dev_ids, 4, &dev_count), 0);
    SX_CHECK_EQ(dev_count, 1u);

    GAMEINPUT_DEVICE_INFO info{};
    SX_CHECK_EQ(GameInputGetDeviceInfo(gi, dev_ids[0], &info), 0);
    SX_CHECK_EQ(info.VendorId, 0x045Eu);
    SX_CHECK_EQ(info.ProductId, 0x0B12u);
    SX_CHECK_EQ(info.SupportedRumbleMotors, 0x0Fu);
    SX_CHECK(std::string(info.DisplayName).find("Xbox Series") != std::string::npos);

    // 2. Initial neutral reading
    uint64_t r0 = 0;
    SX_CHECK_EQ(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, dev_ids[0], &r0), 0);
    GAMEINPUT_GAMEPAD_STATE s0{};
    SX_CHECK_EQ(GameInputGetGamepadState(gi, r0, &s0), 0);
    SX_CHECK_EQ(s0.Buttons, 0u);

    // 3. Inject two consecutive gamepad states and traverse Next/Previous history
    GAMEINPUT_GAMEPAD_STATE inj1{};
    inj1.Buttons = GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_RIGHT_SHOULDER;
    inj1.RightTrigger = 0.75f;
    inj1.LeftThumbstickX = 0.5f;
    inj1.LeftThumbstickY = -1.5f;  // should clamp to -1.0f
    SX_CHECK_EQ(GameInputInjectGamepadState(gi, dev_ids[0], &inj1), 0);

    GAMEINPUT_GAMEPAD_STATE inj2{};
    inj2.Buttons = GAMEINPUT_GAMEPAD_X;
    inj2.LeftTrigger = 1.0f;
    SX_CHECK_EQ(GameInputInjectGamepadState(gi, dev_ids[0], &inj2), 0);

    uint64_t r1 = 0;
    SX_CHECK_EQ(GameInputGetNextReading(gi, r0, GAMEINPUT_KIND_GAMEPAD, dev_ids[0], &r1), 0);
    GAMEINPUT_GAMEPAD_STATE s1{};
    SX_CHECK_EQ(GameInputGetGamepadState(gi, r1, &s1), 0);
    SX_CHECK_EQ(s1.Buttons, static_cast<uint32_t>(GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_RIGHT_SHOULDER));
    SX_CHECK(std::fabs(s1.RightTrigger - 0.75f) < 1e-5f);
    SX_CHECK(std::fabs(s1.LeftThumbstickY - (-1.0f)) < 1e-5f);

    uint64_t r2 = 0;
    SX_CHECK_EQ(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, dev_ids[0], &r2), 0);
    SX_CHECK(r2 > r1);
    uint64_t prev = 0;
    SX_CHECK_EQ(GameInputGetPreviousReading(gi, r2, GAMEINPUT_KIND_GAMEPAD, dev_ids[0], &prev), 0);
    SX_CHECK_EQ(prev, r1);
    SX_CHECK(GameInputGetReadingTimestamp(gi, r2) >= GameInputGetReadingTimestamp(gi, r1));

    // 4. Impulse-trigger + main rumble motors
    GAMEINPUT_RUMBLE_PARAMS rumble{0.6f, 0.4f, 0.8f, 0.25f};
    SX_CHECK_EQ(GameInputSetRumbleState(gi, dev_ids[0], &rumble), 0);
    GAMEINPUT_RUMBLE_PARAMS got_rumble{};
    SX_CHECK_EQ(GameInputGetRumbleState(gi, dev_ids[0], &got_rumble), 0);
    SX_CHECK(std::fabs(got_rumble.LowFrequency - 0.6f) < 1e-5f);
    SX_CHECK(std::fabs(got_rumble.LeftTrigger - 0.8f) < 1e-5f);

    // 5. Keyboard injection & reading
    GAMEINPUT_KEY_STATE keys[2]{};
    keys[0].VirtualKey = 'W';
    keys[0].CodePoint = 'w';
    keys[1].VirtualKey = ' ';
    keys[1].CodePoint = ' ';
    SX_CHECK_EQ(GameInputInjectKeyState(gi, 0, keys, 2), 0);

    uint64_t rkb = 0;
    SX_CHECK_EQ(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_KEYBOARD, 0, &rkb), 0);
    GAMEINPUT_KEY_STATE read_keys[4]{};
    const uint32_t nkeys = GameInputGetKeyState(gi, rkb, 4, read_keys);
    SX_CHECK_EQ(nkeys, 2u);
    SX_CHECK_EQ(read_keys[0].VirtualKey, 'W');

    // A reading of zero asks for the live host keyboard, not a snapshot. With
    // no capacity it reports nothing whatever the host has held down.
    SX_CHECK_EQ(GameInputGetKeyState(gi, 0, 0, nullptr), 0u);

    // 6. Mouse injection & reading
    GAMEINPUT_MOUSE_STATE injected_mouse{};
    injected_mouse.Buttons = GAMEINPUT_MOUSE_LEFT | GAMEINPUT_MOUSE_BUTTON5 | 0xFFFFFF80u;
    injected_mouse.PositionX = 960;
    injected_mouse.PositionY = 540;
    injected_mouse.WheelX = -1;
    injected_mouse.WheelY = 2;
    SX_CHECK_EQ(GameInputInjectMouseState(gi, 0, &injected_mouse), 0);

    uint64_t rmouse = 0;
    SX_CHECK_EQ(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_MOUSE, 0, &rmouse), 0);
    SX_CHECK(rmouse != 0 && rmouse != rkb);
    GAMEINPUT_MOUSE_STATE read_mouse{};
    SX_CHECK_EQ(GameInputGetMouseState(gi, rmouse, &read_mouse), 0);
    // The bits the public enum does not define are dropped.
    SX_CHECK_EQ(read_mouse.Buttons,
                static_cast<uint32_t>(GAMEINPUT_MOUSE_LEFT | GAMEINPUT_MOUSE_BUTTON5));
    SX_CHECK_EQ(read_mouse.PositionX, int64_t{960});
    SX_CHECK_EQ(read_mouse.PositionY, int64_t{540});
    SX_CHECK_EQ(read_mouse.WheelX, int64_t{-1});
    SX_CHECK_EQ(read_mouse.WheelY, int64_t{2});
    // A keyboard reading carries no mouse state, and vice versa.
    SX_CHECK(GameInputGetMouseState(gi, rkb, &read_mouse) != 0);
    SX_CHECK_EQ(GameInputGetKeyState(gi, rmouse, 4, read_keys), 0u);
    SX_CHECK(GameInputGetMouseState(gi, 0, nullptr) != 0);

    // 7. The same object through its vtable, as a title calls it.
    {
        void* input = reinterpret_cast<void*>(gi);

        // A blocking-enumeration registration reports every connected device
        // before it returns: the gamepad, the keyboard and the mouse (values as
        // the test title passes them).
        DeviceEvents events;
        uint64_t token = 0;
        SX_CHECK_EQ(Call(input, kGiRegisterDeviceCallback, static_cast<void*>(nullptr), uintptr_t{0x0FFFFFFF},
                         uintptr_t{0x00FFFFFF}, uintptr_t{0x100000002ull}, static_cast<void*>(&events), &OnDevice,
                         &token),
                    intptr_t{0});
        SX_CHECK_EQ(events.count, 3);
        SX_CHECK(token != 0 && events.token == token);
        SX_CHECK(events.device != nullptr);
        SX_CHECK_EQ(events.current_status & 3u, 3u);
        SX_CHECK_EQ(events.previous_status, 0u);
        SX_CHECK(events.devices[0] != nullptr && events.devices[1] != nullptr && events.devices[2] != nullptr);
        SX_CHECK(events.devices[0] != events.devices[1] && events.devices[1] != events.devices[2] &&
                 events.devices[0] != events.devices[2]);

        // A keyboard-only registration reports the keyboard and nothing else.
        DeviceEvents keyboard_events;
        SX_CHECK_EQ(Call(input, kGiRegisterDeviceCallback, static_cast<void*>(nullptr), uintptr_t{kKindKeyboard},
                         uintptr_t{0x00FFFFFF}, uintptr_t{2}, static_cast<void*>(&keyboard_events), &OnDevice,
                         &token),
                    intptr_t{0});
        SX_CHECK_EQ(keyboard_events.count, 1);
        SX_CHECK(keyboard_events.device != nullptr && keyboard_events.device != events.devices[0]);

        void* device = events.devices[0];
        void* same = nullptr;
        SX_CHECK_EQ(Call(device, 0, &kIidUnrelated, &same), kNoInterface);
        SX_CHECK(same == nullptr);
        SX_CHECK_EQ(Call(device, 0, &kIidIUnknown, &same), intptr_t{0});
        SX_CHECK(same == device);
        Call(device, 2);

        // The three things the test title reads from the device information.
        const auto* device_info = reinterpret_cast<const uint8_t*>(Call(device, kDevGetDeviceInfo));
        SX_CHECK(device_info != nullptr);
        uint32_t supported = 0;
        std::memcpy(&supported, device_info + 0x68, sizeof(supported));
        SX_CHECK((supported & kKindGamepad) != 0);
        bool id_set = false;
        for (int i = 0; i < 32; ++i) id_set = id_set || device_info[0x20 + i] != 0;
        SX_CHECK(id_set);
        const uint8_t* name = nullptr;
        std::memcpy(&name, device_info + 0x130, sizeof(name));
        SX_CHECK(name != nullptr);
        const char* name_text = nullptr;
        std::memcpy(&name_text, name + 8, sizeof(name_text));
        SX_CHECK(name_text != nullptr && std::strlen(name_text) > 0);
        SX_CHECK_EQ(Call(device, kDevGetDeviceStatus) & 3, intptr_t{3});

        // Rumble is accepted, with or without a host controller; null stops it.
        const GAMEINPUT_RUMBLE_PARAMS buzz{0.25f, 0.25f, 0.0f, 0.0f};
        SX_CHECK_EQ(Call(device, kDevSetRumbleState, &buzz), intptr_t{0});
        SX_CHECK_EQ(Call(device, kDevSetRumbleState, static_cast<void*>(nullptr)), intptr_t{0});

        // Readings carry the injected state.
        GAMEINPUT_GAMEPAD_STATE pressed{};
        pressed.Buttons = GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_DPAD_LEFT;
        pressed.RightTrigger = 0.5f;
        pressed.LeftThumbstickX = -0.25f;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &pressed), 0);

        void* reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, device, &reading), intptr_t{0});
        SX_CHECK(reading != nullptr);
        SX_CHECK_EQ(static_cast<uint32_t>(Call(reading, kReadGetInputKind)), kKindGamepad);
        SX_CHECK(Call(reading, kReadGetTimestamp) != 0);
        GAMEINPUT_GAMEPAD_STATE got{};
        SX_CHECK_EQ(Call(reading, kReadGetGamepadState, &got) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(got.Buttons, pressed.Buttons);
        SX_CHECK(got.RightTrigger == 0.5f && got.LeftThumbstickX == -0.25f && got.LeftTrigger == 0.0f);
        void* reading_device = nullptr;
        Call(reading, kReadGetDevice, &reading_device);
        SX_CHECK(reading_device == device);
        Call(reading_device, 2);
        SX_CHECK_EQ(Call(reading, 0, &kIidUnrelated, &same), kNoInterface);
        // A reading has no keys, switches or raw report.
        SX_CHECK_EQ(Call(reading, 14), intptr_t{0});
        const intptr_t sequence = Call(reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad});
        SX_CHECK(sequence != 0);
        SX_CHECK_EQ(Call(reading, kReadGetSequenceNumber, uintptr_t{kKindKeyboard}), intptr_t{0});
        SX_CHECK_EQ(Call(reading, 2), intptr_t{0});

        // The sequence number moves only when the state does.
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr), &reading),
                    intptr_t{0});
        SX_CHECK_EQ(Call(reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad}), sequence);
        Call(reading, 2);
        pressed.Buttons = GAMEINPUT_GAMEPAD_B;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &pressed), 0);
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr), &reading),
                    intptr_t{0});
        SX_CHECK_EQ(Call(reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad}), sequence + 1);
        SX_CHECK_EQ(Call(reading, kReadGetGamepadState, &got) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(got.Buttons, static_cast<uint32_t>(GAMEINPUT_GAMEPAD_B));
        Call(reading, 2);

        // A keyboard reading names the keyboard device, counts its keys in
        // slot 14 and copies them in slot 15; a mouse reading carries the
        // 40-byte state in slot 16 and has no keys at all.
        void* keyboard_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindKeyboard}, static_cast<void*>(nullptr),
                         &keyboard_reading),
                    intptr_t{0});
        SX_CHECK(keyboard_reading != nullptr);
        SX_CHECK_EQ(static_cast<uint32_t>(Call(keyboard_reading, kReadGetInputKind)), kKindKeyboard);
        const intptr_t key_count = Call(keyboard_reading, kReadGetKeyCount);
        SX_CHECK(key_count >= 0);
        GAMEINPUT_KEY_STATE key_buffer[16]{};
        SX_CHECK_EQ(Call(keyboard_reading, kReadGetKeyState, uintptr_t{16}, key_buffer), key_count);
        SX_CHECK_EQ(Call(keyboard_reading, kReadGetKeyState, uintptr_t{0}, static_cast<void*>(nullptr)), intptr_t{0});
        GAMEINPUT_MOUSE_STATE not_a_mouse{};
        SX_CHECK_EQ(Call(keyboard_reading, kReadGetMouseState, &not_a_mouse), intptr_t{0});
        void* keyboard_device = nullptr;
        Call(keyboard_reading, kReadGetDevice, &keyboard_device);
        SX_CHECK(keyboard_device != nullptr && keyboard_device != device);
        const auto* keyboard_info = reinterpret_cast<const uint8_t*>(Call(keyboard_device, kDevGetDeviceInfo));
        SX_CHECK(keyboard_info != nullptr);
        uint32_t keyboard_supported = 0;
        std::memcpy(&keyboard_supported, keyboard_info + 0x68, sizeof(keyboard_supported));
        SX_CHECK_EQ(keyboard_supported & kKindKeyboard, kKindKeyboard);
        SX_CHECK_EQ(Call(keyboard_device, kDevGetDeviceStatus) & 3, intptr_t{3});
        Call(keyboard_device, 2);
        Call(keyboard_reading, 2);

        void* mouse_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindMouse}, static_cast<void*>(nullptr),
                         &mouse_reading),
                    intptr_t{0});
        SX_CHECK(mouse_reading != nullptr);
        SX_CHECK_EQ(static_cast<uint32_t>(Call(mouse_reading, kReadGetInputKind)), kKindMouse);
        GAMEINPUT_MOUSE_STATE mouse_now{};
        SX_CHECK_EQ(Call(mouse_reading, kReadGetMouseState, &mouse_now) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(mouse_now.Buttons & ~uint32_t{0x7F}, 0u);
        SX_CHECK_EQ(Call(mouse_reading, kReadGetKeyCount), intptr_t{0});
        Call(mouse_reading, 2);

        // A kind the named device does not carry is not a reading.
        reading = input;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindKeyboard}, device, &reading), kReadingNotFound);
        SX_CHECK(reading == nullptr);
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, input, &reading), kReadingNotFound);
    }

    // 8. Issue #749: COM reading history, the reading callback and every
    //    IGameInput slot the public GameInput.h table declares.
    {
        void* input = reinterpret_cast<void*>(gi);
        SX_CHECK_EQ(Call(input, kGiSetFocusPolicy, uintptr_t{1}), intptr_t{0});

        // A non-enumerating device callback only registers; StopCallback and
        // UnregisterCallback reach it through the shared callback table.
        DeviceEvents quiet;
        uint64_t device_token = 0;
        SX_CHECK_EQ(Call(input, kGiRegisterDeviceCallback, static_cast<void*>(nullptr), uintptr_t{0x0FFFFFFF},
                         uintptr_t{0x00FFFFFF}, uintptr_t{0}, static_cast<void*>(&quiet), &OnDevice,
                         &device_token),
                    intptr_t{0});
        SX_CHECK(device_token != 0);
        SX_CHECK_EQ(quiet.count, 0);

        // RegisterReadingCallback (slot 8) with an axis filter and a zero
        // threshold: a gamepad reading carries the controller axis kind. It
        // does not fire at registration.
        ReadingEvents reading_events;
        uint64_t reading_token = 0;
        SX_CHECK_EQ(Call(input, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                         uintptr_t{kKindControllerAxis}, 0.0f, static_cast<void*>(&reading_events), &OnReading,
                         &reading_token),
                    intptr_t{0});
        SX_CHECK(reading_token != 0);
        SX_CHECK_EQ(reading_events.count, 0);
        uint64_t rejected_token = 123;
        SX_CHECK_EQ(Call(input, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                         uintptr_t{kKindGamepad}, 0.0f, static_cast<void*>(&reading_events),
                         static_cast<void (*)(uint64_t, void*, void*, bool)>(nullptr), &rejected_token),
                    kInvalidArg);
        SX_CHECK_EQ(rejected_token, uint64_t{0});

        // A system button callback registers on the same table; the virtual pad
        // has no Guide or Share button so it never fires.
        SystemButtonEvents system_events;
        uint64_t system_token = 0;
        SX_CHECK_EQ(Call(input, kGiRegisterSystemButtonCallback, static_cast<void*>(nullptr),
                         uintptr_t{GAMEINPUT_SYSTEM_BUTTON_GUIDE}, static_cast<void*>(&system_events),
                         &OnSystemButton, &system_token),
                    intptr_t{0});
        SX_CHECK(system_token != 0);
        SX_CHECK(system_token != reading_token && system_token != device_token);

        // A neutral starting snapshot, then two injected state changes polled
        // through GetCurrentReading.
        void* r0_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &r0_reading),
                    intptr_t{0});
        SX_CHECK(r0_reading != nullptr);
        const intptr_t seq0 = Call(r0_reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad});

        GAMEINPUT_GAMEPAD_STATE step1{};
        step1.Buttons = GAMEINPUT_GAMEPAD_A;
        step1.LeftThumbstickX = 0.5f;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step1), 0);
        void* r1_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &r1_reading),
                    intptr_t{0});
        const intptr_t seq1 = Call(r1_reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad});
        SX_CHECK_EQ(seq1, seq0 + 1);
        SX_CHECK_EQ(reading_events.count, 1);
        SX_CHECK_EQ(reading_events.token, reading_token);
        SX_CHECK_EQ(reading_events.buttons, static_cast<uint32_t>(GAMEINPUT_GAMEPAD_A));
        SX_CHECK_EQ(reading_events.sequence, static_cast<uint64_t>(seq1));
        SX_CHECK(!reading_events.has_overrun);
        // Polling without a state change fires no callback.
        void* r1_again = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &r1_again),
                    intptr_t{0});
        SX_CHECK_EQ(reading_events.count, 1);
        Call(r1_again, 2);

        GAMEINPUT_GAMEPAD_STATE step2{};
        step2.Buttons = GAMEINPUT_GAMEPAD_B;
        step2.RightTrigger = 0.75f;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step2), 0);
        void* r2_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &r2_reading),
                    intptr_t{0});
        SX_CHECK_EQ(reading_events.count, 2);
        SX_CHECK_EQ(reading_events.buttons, static_cast<uint32_t>(GAMEINPUT_GAMEPAD_B));
        SX_CHECK_EQ(Call(r2_reading, kReadGetSequenceNumber, uintptr_t{kKindGamepad}), seq1 + 1);

        // GetNextReading (slot 5) and GetPreviousReading (slot 6) walk the
        // bounded ring of snapshots.
        void* next1 = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetNextReading, r0_reading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &next1),
                    intptr_t{0});
        SX_CHECK(next1 != nullptr);
        GAMEINPUT_GAMEPAD_STATE got_next{};
        SX_CHECK_EQ(Call(next1, kReadGetGamepadState, &got_next) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(got_next.Buttons, step1.Buttons);
        SX_CHECK_EQ(Call(next1, kReadGetSequenceNumber, uintptr_t{kKindGamepad}), seq1);
        void* next2 = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetNextReading, next1, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &next2),
                    intptr_t{0});
        SX_CHECK(next2 != nullptr);
        SX_CHECK_EQ(Call(next2, kReadGetGamepadState, &got_next) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(got_next.Buttons, step2.Buttons);
        void* previous1 = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetPreviousReading, r2_reading, uintptr_t{kKindGamepad},
                         static_cast<void*>(nullptr), &previous1),
                    intptr_t{0});
        SX_CHECK(previous1 != nullptr);
        SX_CHECK_EQ(Call(previous1, kReadGetGamepadState, &got_next) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(got_next.Buttons, step1.Buttons);
        SX_CHECK_EQ(Call(previous1, kReadGetSequenceNumber, uintptr_t{kKindGamepad}), seq1);
        void* none = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetNextReading, r2_reading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &none),
                    kReadingNotFound);
        SX_CHECK(none == nullptr);
        // A device pointer filter that names another device finds no gamepad
        // reading, and a reference that is not a reading pointer is invalid.
        void* pad_device = nullptr;
        Call(r0_reading, kReadGetDevice, &pad_device);
        SX_CHECK(pad_device != nullptr);
        void* keyboard_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindKeyboard}, static_cast<void*>(nullptr),
                         &keyboard_reading),
                    intptr_t{0});
        void* keyboard_device = nullptr;
        if (keyboard_reading) {
            Call(keyboard_reading, kReadGetDevice, &keyboard_device);
            Call(keyboard_reading, 2);
        }
        SX_CHECK(keyboard_device != nullptr && keyboard_device != pad_device);
        SX_CHECK_EQ(Call(input, kGiGetNextReading, r0_reading, uintptr_t{kKindGamepad}, keyboard_device, &none),
                    kReadingNotFound);
        void* pad_next = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetNextReading, r0_reading, uintptr_t{kKindGamepad}, pad_device, &pad_next),
                    intptr_t{0});
        SX_CHECK(pad_next != nullptr);
        Call(pad_next, 2);
        SX_CHECK_EQ(Call(input, kGiGetNextReading, r2_reading, uintptr_t{kKindKeyboard}, static_cast<void*>(nullptr),
                         &none),
                    kReadingNotFound);
        SX_CHECK_EQ(Call(input, kGiGetNextReading, uintptr_t{1}, uintptr_t{kKindGamepad},
                         static_cast<void*>(nullptr), &none),
                    kInvalidArg);
        if (pad_device) Call(pad_device, 2);
        if (keyboard_device) Call(keyboard_device, 2);

        // StopCallback (slot 12) stops delivery; the registration stays until
        // UnregisterCallback (slot 13) removes it.
        SX_CHECK_EQ(Call(input, kGiStopCallback, reading_token), intptr_t{0});
        GAMEINPUT_GAMEPAD_STATE step3{};
        step3.Buttons = GAMEINPUT_GAMEPAD_X;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step3), 0);
        void* r3 = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &r3),
                    intptr_t{0});
        SX_CHECK_EQ(reading_events.count, 2);
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, reading_token, uint64_t{0}), intptr_t{1});
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, reading_token, uint64_t{0}), intptr_t{0});
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, system_token, uint64_t{0}), intptr_t{1});
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, device_token, uint64_t{0}), intptr_t{1});
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, uint64_t{999999}, uint64_t{0}), intptr_t{0});

        // The analog threshold holds back an axis-only change below it and
        // lets a change at or above it through.
        ReadingEvents threshold_events;
        uint64_t threshold_token = 0;
        SX_CHECK_EQ(Call(input, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                         uintptr_t{kKindGamepad}, 0.25f, static_cast<void*>(&threshold_events), &OnReading,
                         &threshold_token),
                    intptr_t{0});
        GAMEINPUT_GAMEPAD_STATE step4{};
        step4.Buttons = GAMEINPUT_GAMEPAD_X;
        step4.LeftThumbstickX = 0.1f;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step4), 0);
        void* r4 = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &r4),
                    intptr_t{0});
        SX_CHECK_EQ(threshold_events.count, 0);
        GAMEINPUT_GAMEPAD_STATE step5 = step4;
        step5.LeftThumbstickX = 0.5f;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step5), 0);
        void* r5 = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &r5),
                    intptr_t{0});
        SX_CHECK_EQ(threshold_events.count, 1);
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, threshold_token, uint64_t{0}), intptr_t{1});
        Call(r0_reading, 2);
        Call(r1_reading, 2);
        Call(r2_reading, 2);
        Call(r3, 2);
        Call(r4, 2);
        Call(r5, 2);
        Call(next1, 2);
        Call(next2, 2);
        Call(previous1, 2);

        // Issue #1150: with the switch unset the offline-answerable resolution
        // and dispatcher slots answer from the virtual device model instead of
        // refusing. GetTemporalReading returns a retained reading at or before
        // a live timestamp and FindDeviceFromId resolves the pad's 32-byte
        // device id, and neither slot writes a refusal line or moves the
        // refusal counter.
        void* live_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad},
                         static_cast<void*>(nullptr), &live_reading),
                    intptr_t{0});
        SX_CHECK(live_reading != nullptr);
        const uint64_t live_timestamp = static_cast<uint64_t>(Call(live_reading, kReadGetTimestamp));
        void* temporal = reinterpret_cast<void*>(0x1);
        const std::string temporal_trace = CaptureStderr([&] {
            Call(input, kGiGetTemporalReading, live_timestamp, static_cast<void*>(nullptr), &temporal);
        });
        SX_CHECK(temporal != nullptr && temporal != reinterpret_cast<void*>(0x1));
        SX_CHECK(temporal_trace.find("IGameInput::GetTemporalReading (slot 7,") == std::string::npos);
        if (temporal && temporal != reinterpret_cast<void*>(0x1)) Call(temporal, 2);

        void* default_pad_device = nullptr;
        Call(live_reading, kReadGetDevice, &default_pad_device);
        SX_CHECK(default_pad_device != nullptr);
        const auto* default_pad_info =
            reinterpret_cast<const uint8_t*>(Call(default_pad_device, kDevGetDeviceInfo));
        SX_CHECK(default_pad_info != nullptr);
        alignas(8) uint8_t pad_id_bytes[32] = {};
        std::memcpy(pad_id_bytes, default_pad_info + 0x20, sizeof(pad_id_bytes));
        void* found_by_id = reinterpret_cast<void*>(0x1);
        const std::string find_trace = CaptureStderr([&] {
            Call(input, kGiFindDeviceFromId, static_cast<void*>(pad_id_bytes), &found_by_id);
        });
        SX_CHECK(found_by_id == default_pad_device);
        SX_CHECK(find_trace.find("IGameInput::FindDeviceFromId (slot 16,") == std::string::npos);
        if (found_by_id && found_by_id != reinterpret_cast<void*>(0x1)) Call(found_by_id, 2);

        // The other resolution, layout and OEM slots answer identically with
        // the switch unset: object and null-handle lookups, the display name
        // match, the keyboard layout token and the OEM flag record.
        void* found_object = nullptr;
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromObject, default_pad_device, &found_object), intptr_t{0});
        SX_CHECK(found_object == default_pad_device);
        if (found_object) Call(found_object, 2);
        void* found_handle = nullptr;
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromPlatformHandle, uintptr_t{0}, &found_handle),
                    intptr_t{0});
        SX_CHECK(found_handle == default_pad_device);
        if (found_handle) Call(found_handle, 2);
        void* found_name = nullptr;
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromPlatformString, L"Blackwall Virtual Gamepad", &found_name),
                    intptr_t{0});
        SX_CHECK(found_name == default_pad_device);
        if (found_name) Call(found_name, 2);
        uint64_t default_layout_token = 0;
        SX_CHECK_EQ(Call(input, kGiRegisterKeyboardLayoutCallback, static_cast<void*>(nullptr),
                         static_cast<void*>(nullptr), &OnKeyboardLayout, &default_layout_token),
                    intptr_t{0});
        SX_CHECK(default_layout_token != 0);
        if (default_layout_token) {
            SX_CHECK_EQ(Call(input, kGiUnregisterCallback, default_layout_token, uint64_t{0}), intptr_t{1});
        }
        SX_CHECK_EQ(Call(input, kGiEnableOemDeviceSupport, uint16_t{0x045Eu}, uint16_t{0x0B12u}, uint8_t{0},
                         uint8_t{0}, uint32_t{kKindGamepad}),
                    intptr_t{0});

        if (default_pad_device) Call(default_pad_device, 2);
        Call(live_reading, 2);

        // Dispatcher creation and the aggregate device query answer objects
        // with the switch unset, exactly as with it set.
        void* dispatcher = nullptr;
        SX_CHECK_EQ(Call(input, kGiCreateDispatcher, &dispatcher), intptr_t{0});
        SX_CHECK(dispatcher != nullptr);
        if (dispatcher) Call(dispatcher, 2);
        void* aggregate = nullptr;
        SX_CHECK_EQ(Call(input, kGiCreateAggregateDevice, uintptr_t{kKindGamepad}, &aggregate),
                    intptr_t{0});
        SX_CHECK(aggregate != nullptr);
        if (aggregate) Call(aggregate, 2);

        // The ring is bounded: after 70 further state changes the reference
        // taken before them has fallen out and answers REFERENCE_READING_TOO_OLD.
        void* oldest = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad}, static_cast<void*>(nullptr),
                         &oldest),
                    intptr_t{0});
        for (int i = 0; i < 70; ++i) {
            GAMEINPUT_GAMEPAD_STATE spin{};
            spin.Buttons = (i & 1) != 0 ? GAMEINPUT_GAMEPAD_A : GAMEINPUT_GAMEPAD_B;
            spin.LeftThumbstickY = static_cast<float>(i) / 100.0f;
            SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &spin), 0);
            void* current = nullptr;
            SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad},
                             static_cast<void*>(nullptr), &current),
                        intptr_t{0});
            Call(current, 2);
        }
        SX_CHECK_EQ(Call(input, kGiGetNextReading, oldest, uintptr_t{kKindGamepad},
                         static_cast<void*>(nullptr), &none),
                    kReferenceTooOld);
        Call(oldest, 2);
    }

    // 9. Issue #1150: the offline-answerable IGameInput slots answer from the
    //    virtual device model whether BLACKWALL_INPUT_DEVICE_SLOTS is unset or
    //    exact 1; this pass re-checks every resolution, layout, OEM, dispatcher
    //    and aggregate slot with the switch armed.
    {
        SetDeviceSlotsSwitch("1");
        void* input = reinterpret_cast<void*>(gi);
        void* pad_reading = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad},
                         static_cast<void*>(nullptr), &pad_reading),
                    intptr_t{0});
        void* pad_device = nullptr;
        Call(pad_reading, kReadGetDevice, &pad_device);
        SX_CHECK(pad_device != nullptr);

        // FindDeviceFromObject answers the virtual gamepad's own COM object.
        void* found = nullptr;
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromObject, pad_device, &found), intptr_t{0});
        SX_CHECK(found == pad_device);
        if (found) Call(found, 2);
        found = reinterpret_cast<void*>(0x1);
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromObject, input, &found), kDeviceNotFound);
        SX_CHECK(found == nullptr);

        // FindDeviceFromId matches the 32-byte device id at +0x20 of the device
        // information block and refuses an id no virtual device carries.
        const auto* pad_info = reinterpret_cast<const uint8_t*>(Call(pad_device, kDevGetDeviceInfo));
        SX_CHECK(pad_info != nullptr);
        alignas(8) uint8_t id_bytes[32] = {};
        std::memcpy(id_bytes, pad_info + 0x20, sizeof(id_bytes));
        found = nullptr;
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromId, static_cast<void*>(id_bytes), &found), intptr_t{0});
        SX_CHECK(found == pad_device);
        if (found) Call(found, 2);
        uint8_t unknown_id[32] = {};
        found = reinterpret_cast<void*>(0x1);
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromId, static_cast<void*>(unknown_id), &found),
                    kDeviceNotFound);
        SX_CHECK(found == nullptr);

        // FindDeviceFromPlatformString matches the display name (and a device
        // id string) in UTF-16.
        found = nullptr;
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromPlatformString, L"Blackwall Virtual Gamepad", &found),
                    intptr_t{0});
        SX_CHECK(found == pad_device);
        if (found) Call(found, 2);
        found = reinterpret_cast<void*>(0x1);
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromPlatformString, L"Blackwall No Such Device", &found),
                    kDeviceNotFound);
        SX_CHECK(found == nullptr);

        // FindDeviceFromPlatformHandle answers the virtual gamepad for the null
        // handle and refuses any other handle by name.
        found = nullptr;
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromPlatformHandle, uintptr_t{0}, &found), intptr_t{0});
        SX_CHECK(found == pad_device);
        if (found) Call(found, 2);
        found = reinterpret_cast<void*>(0x1);
        SX_CHECK_EQ(Call(input, kGiFindDeviceFromPlatformHandle, uintptr_t{0x1234}, &found),
                    kDeviceNotFound);
        SX_CHECK(found == nullptr);

        // EnableOemDeviceSupport records its flag and returns success.
        SX_CHECK_EQ(Call(input, kGiEnableOemDeviceSupport, uint16_t{0x045Eu}, uint16_t{0x0B12u},
                         uint8_t{0}, uint8_t{0}, uint32_t{kKindGamepad}),
                    intptr_t{0});

        // RegisterKeyboardLayoutCallback answers a token the shared callback
        // table unregisters once.
        uint64_t layout_token = 0;
        SX_CHECK_EQ(Call(input, kGiRegisterKeyboardLayoutCallback, static_cast<void*>(nullptr),
                         static_cast<void*>(nullptr), &OnKeyboardLayout, &layout_token),
                    intptr_t{0});
        SX_CHECK(layout_token != 0);
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, layout_token, uint64_t{0}), intptr_t{1});
        SX_CHECK_EQ(Call(input, kGiUnregisterCallback, layout_token, uint64_t{0}), intptr_t{0});

        // GetTemporalReading answers the previous retained reading at or before
        // the timestamp, and a timestamp older than the retained ring refuses.
        GAMEINPUT_GAMEPAD_STATE early{};
        early.Buttons = GAMEINPUT_GAMEPAD_Y;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &early), 0);
        void* r_early = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad},
                         static_cast<void*>(nullptr), &r_early),
                    intptr_t{0});
        const intptr_t t_early = Call(r_early, kReadGetTimestamp);
        GAMEINPUT_GAMEPAD_STATE late{};
        late.Buttons = GAMEINPUT_GAMEPAD_X;
        SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &late), 0);
        void* r_late = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad},
                         static_cast<void*>(nullptr), &r_late),
                    intptr_t{0});
        const intptr_t t_late = Call(r_late, kReadGetTimestamp);
        SX_CHECK(t_late > t_early);
        GAMEINPUT_GAMEPAD_STATE got_temporal{};
        void* temporal = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetTemporalReading, static_cast<uint64_t>(t_early),
                         static_cast<void*>(nullptr), &temporal),
                    intptr_t{0});
        SX_CHECK(temporal != nullptr);
        SX_CHECK_EQ(Call(temporal, kReadGetGamepadState, &got_temporal) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(got_temporal.Buttons, early.Buttons);
        SX_CHECK_EQ(Call(temporal, kReadGetTimestamp), t_early);
        Call(temporal, 2);
        // Filtered by the pad's device, the later timestamp answers the later
        // reading.
        temporal = nullptr;
        SX_CHECK_EQ(Call(input, kGiGetTemporalReading, static_cast<uint64_t>(t_late), pad_device, &temporal),
                    intptr_t{0});
        SX_CHECK(temporal != nullptr);
        SX_CHECK_EQ(Call(temporal, kReadGetGamepadState, &got_temporal) & 0xFF, intptr_t{1});
        SX_CHECK_EQ(got_temporal.Buttons, late.Buttons);
        Call(temporal, 2);
        // 70 further state changes evict the earlier snapshot from the bounded
        // ring, so a temporal reading at its timestamp is beyond the window.
        for (int i = 0; i < 70; ++i) {
            GAMEINPUT_GAMEPAD_STATE spin{};
            spin.Buttons = (i & 1) != 0 ? GAMEINPUT_GAMEPAD_A : GAMEINPUT_GAMEPAD_B;
            spin.LeftThumbstickY = static_cast<float>(i + 1) / 100.0f;
            SX_CHECK_EQ(GameInputInjectGamepadState(gi, 0, &spin), 0);
            void* current = nullptr;
            SX_CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{kKindGamepad},
                             static_cast<void*>(nullptr), &current),
                        intptr_t{0});
            Call(current, 2);
        }
        temporal = reinterpret_cast<void*>(0x1);
        SX_CHECK_EQ(Call(input, kGiGetTemporalReading, static_cast<uint64_t>(t_early),
                         static_cast<void*>(nullptr), &temporal),
                    kReferenceTooOld);
        SX_CHECK(temporal == nullptr);
        SX_CHECK_EQ(Call(input, kGiGetTemporalReading, static_cast<uint64_t>(t_late),
                         uintptr_t{0x1234}, &temporal),
                    kDeviceNotFound);
        Call(r_early, 2);
        Call(r_late, 2);
        Call(pad_reading, 2);

        // Issue #943/#1150: CreateDispatcher returns a dispatcher object and
        // CreateAggregateDevice returns an aggregate device, each released
        // through its own Release.
        void* dispatcher = nullptr;
        SX_CHECK_EQ(Call(input, kGiCreateDispatcher, &dispatcher), intptr_t{0});
        SX_CHECK(dispatcher != nullptr);
        if (dispatcher) Call(dispatcher, 2);
        void* aggregate = nullptr;
        SX_CHECK_EQ(Call(input, kGiCreateAggregateDevice,
                         uintptr_t{kKindGamepad | kKindKeyboard | kKindMouse}, &aggregate),
                    intptr_t{0});
        SX_CHECK(aggregate != nullptr);
        if (aggregate) Call(aggregate, 2);
        if (pad_device) Call(pad_device, 2);
        SetDeviceSlotsSwitch("");
    }

    SX_CHECK_EQ(GameInputDestroy(gi), 0);
    std::cout << "[test_gameinput] All GameInput HLE checks passed.\n";
    return 0;
}
