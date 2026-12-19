// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #632: the GameInput reading getters answer from the reading snapshot in
// the public IGameInputReading declaration order, the raw HID report bytes stay
// on the snapshot, and the device vtable's remaining public methods answer or
// refuse by name rather than falling through a silent stub.

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

#include "blackwall/input/gameinput_abi.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_gameinput_readings] FAILED: " #cond " at line "  \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_gameinput_readings] FAILED: " #a " == " #b " ("  \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_NEAR(a, b)                                                         \
    do {                                                                         \
        const double _a = (a);                                                   \
        const double _b = (b);                                                   \
        if (std::fabs(_a - _b) > 1.0e-4) {                                       \
            std::cerr << "[test_gameinput_readings] FAILED: " #a " ~ " #b " ("   \
                      << _a << " vs " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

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

constexpr int kGiGetCurrentReading = 4;
constexpr int kGiRegisterReadingCallback = 8;
constexpr int kGiStopCallback = 12;
constexpr int kReadGetSequenceNumber = 4;
constexpr int kRawRelease = 2;
constexpr int kRawGetDevice = 3;
constexpr int kRawGetRawDataSize = 5;
constexpr int kRawGetRawData = 6;
constexpr int kReadGetDevice = 6;
constexpr int kReadGetRawReport = 7;
constexpr int kReadGetControllerAxisCount = 8;
constexpr int kReadGetControllerAxisState = 9;
constexpr int kReadGetControllerButtonCount = 10;
constexpr int kReadGetControllerButtonState = 11;
constexpr int kReadGetControllerSwitchCount = 12;
constexpr int kReadGetControllerSwitchState = 13;
constexpr int kReadGetTouchCount = 17;
constexpr int kReadGetTouchState = 18;
constexpr int kReadGetMotionState = 19;
constexpr int kReadGetArcadeStickState = 20;
constexpr int kReadGetFlightStickState = 21;
constexpr int kReadGetGamepadState = 22;
constexpr int kReadGetRacingWheelState = 23;
constexpr int kReadGetUiNavigationState = 24;
constexpr int kGiGetNextReading = 5;
constexpr int kGiGetPreviousReading = 6;
constexpr int kDevRelease = 2;
constexpr int kDevGetDeviceInfo = 3;
constexpr int kDevGetDeviceStatus = 4;
constexpr int kDevGetBatteryState = 5;
constexpr int kDevCreateForceFeedbackEffect = 6;
constexpr int kDevIsForceFeedbackMotorPoweredOn = 7;
constexpr int kDevSetForceFeedbackMotorGain = 8;
constexpr int kDevSetHapticMotorState = 9;
constexpr int kDevSetRumbleState = 10;
constexpr int kDevSetInputSynchronizationState = 11;
constexpr int kDevSendInputSynchronizationHint = 12;
constexpr int kDevPowerOff = 13;
constexpr int kDevCreateRawDeviceReport = 14;
constexpr int kDevGetRawDeviceFeature = 15;
constexpr int kDevSetRawDeviceFeature = 16;
constexpr int kDevSendRawDeviceOutput = 17;
constexpr int kDevSendRawDeviceOutputWithResponse = 18;
constexpr int kDevExecuteRawDeviceIoControl = 19;
constexpr int kDevAcquireExclusiveRawDeviceAccess = 20;
constexpr int kDevReleaseExclusiveRawDeviceAccess = 21;

constexpr intptr_t kE_NOTIMPL = static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
constexpr intptr_t kE_INVALIDARG = static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));
constexpr intptr_t kReadingNotFound = static_cast<intptr_t>(static_cast<int32_t>(0x838A0003u));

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

void TestSyntheticDualShock4Reading() {
    uint64_t gi = 0;
    CHECK_EQ(GameInputCreate(&gi), 0);
    CHECK(gi != 0);
    void* input = reinterpret_cast<void*>(gi);

    // A synthetic DualShock 4 USB report: sticks, cross (A), L1, R1, View,
    // Menu, d-pad right, L2 at a quarter and R2 at half.
    std::vector<uint8_t> payload(64, 0);
    payload[0] = 0x40;
    payload[1] = 0xC0;
    payload[2] = 0x20;
    payload[3] = 0xA0;
    payload[4] = 0x02 | 0x10 | 0x20;
    payload[5] = 0x01 | 0x02;
    payload[6] = 0x02;
    payload[7] = 64;
    payload[8] = 128;

    GAMEINPUT_HID_REPORT report{};
    report.VendorId = 0x054Cu;
    report.ProductId = 0x09CCu;
    report.ReportId = 0x01u;
    report.Data = payload.data();
    report.Length = static_cast<uint32_t>(payload.size());
    CHECK_EQ(GameInputInjectHidReport(gi, 0, &report), 0);

    GAMEINPUT_GAMEPAD_STATE decoded{};
    CHECK_EQ(GameInputDecodeHidReport(&report, &decoded), 0);

    void* reading = nullptr;
    CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &reading),
             0);
    CHECK(reading != nullptr);

    GAMEINPUT_GAMEPAD_STATE got{};
    CHECK_EQ(Call(reading, kReadGetGamepadState, &got) & 0xFF, intptr_t{1});
    CHECK_EQ(got.Buttons, decoded.Buttons);
    CHECK_NEAR(got.LeftTrigger, decoded.LeftTrigger);
    CHECK_NEAR(got.RightTrigger, decoded.RightTrigger);
    CHECK_NEAR(got.LeftThumbstickX, decoded.LeftThumbstickX);
    CHECK_NEAR(got.RightThumbstickY, decoded.RightThumbstickY);

    // The snapshot carries the raw report bytes, report id byte first, and two
    // GetRawReport calls answer the same bytes.
    std::vector<uint8_t> expected;
    expected.reserve(1 + payload.size());
    expected.push_back(report.ReportId);
    expected.insert(expected.end(), payload.begin(), payload.end());
    for (int call = 0; call < 2; ++call) {
        void* raw = nullptr;
        CHECK_EQ(Call(reading, kReadGetRawReport, &raw) & 0xFF, intptr_t{1});
        CHECK(raw != nullptr);
        if (!raw) continue;
        CHECK_EQ(Call(raw, kRawGetRawDataSize), static_cast<intptr_t>(expected.size()));
        std::vector<uint8_t> bytes(expected.size(), 0xAA);
        CHECK_EQ(Call(raw, kRawGetRawData, uintptr_t{bytes.size()}, bytes.data()),
                 static_cast<intptr_t>(expected.size()));
        CHECK(bytes == expected);
        uint8_t prefix[4] = {};
        CHECK_EQ(Call(raw, kRawGetRawData, uintptr_t{sizeof(prefix)}, prefix), intptr_t{4});
        CHECK_EQ(std::memcmp(prefix, expected.data(), sizeof(prefix)), 0);
        void* raw_device = nullptr;
        Call(raw, kRawGetDevice, &raw_device);
        CHECK(raw_device != nullptr);
        Call(raw, kRawRelease);
    }

    // Controller axis count and state agree with the gamepad snapshot.
    CHECK_EQ(Call(reading, kReadGetControllerAxisCount), intptr_t{GAMEINPUT_CONTROLLER_AXIS_COUNT});
    float axes[GAMEINPUT_CONTROLLER_AXIS_COUNT] = {};
    CHECK_EQ(Call(reading, kReadGetControllerAxisState, uintptr_t{GAMEINPUT_CONTROLLER_AXIS_COUNT}, axes),
             intptr_t{GAMEINPUT_CONTROLLER_AXIS_COUNT});
    CHECK_NEAR(axes[0], decoded.LeftTrigger);
    CHECK_NEAR(axes[1], decoded.RightTrigger);
    CHECK_NEAR(axes[2], decoded.LeftThumbstickX);
    CHECK_NEAR(axes[3], decoded.LeftThumbstickY);
    CHECK_NEAR(axes[4], decoded.RightThumbstickX);
    CHECK_NEAR(axes[5], decoded.RightThumbstickY);
    float one_axis[1] = {};
    CHECK_EQ(Call(reading, kReadGetControllerAxisState, uintptr_t{1}, one_axis), intptr_t{1});
    CHECK_NEAR(one_axis[0], decoded.LeftTrigger);

    // The button count equals the number of states copied, and every state
    // agrees with the decoded gamepad button mask.
    const intptr_t button_count = Call(reading, kReadGetControllerButtonCount);
    CHECK_EQ(button_count, intptr_t{GAMEINPUT_CONTROLLER_BUTTON_COUNT});
    bool buttons[GAMEINPUT_CONTROLLER_BUTTON_COUNT] = {};
    const intptr_t copied = Call(reading, kReadGetControllerButtonState,
                                 uintptr_t{GAMEINPUT_CONTROLLER_BUTTON_COUNT}, buttons);
    CHECK_EQ(copied, button_count);
    for (size_t i = 0; i < GAMEINPUT_CONTROLLER_BUTTON_COUNT; ++i) {
        CHECK_EQ(buttons[i], (decoded.Buttons & kGamepadButtonBits[i]) != 0);
    }
    CHECK_EQ(Call(reading, kReadGetControllerButtonState, uintptr_t{0}, static_cast<void*>(nullptr)),
             intptr_t{0});

    // The one controller switch is the d-pad hat position.
    CHECK_EQ(Call(reading, kReadGetControllerSwitchCount), intptr_t{GAMEINPUT_CONTROLLER_SWITCH_COUNT});
    int32_t switch_position = -1;
    CHECK_EQ(Call(reading, kReadGetControllerSwitchState, uintptr_t{1}, &switch_position), intptr_t{1});
    CHECK_EQ(switch_position, static_cast<int32_t>(GAMEINPUT_SWITCH_RIGHT));

    // The touch, motion and console-only reading slots answer 0 through the
    // named counted refusal on a reading that carries none of them.
    CHECK_EQ(Call(reading, kReadGetTouchCount), intptr_t{0});
    uint8_t touch_buffer[64] = {};
    CHECK_EQ(Call(reading, kReadGetTouchState, uintptr_t{1}, touch_buffer), intptr_t{0});
    CHECK_EQ(Call(reading, kReadGetMotionState, touch_buffer), intptr_t{0});
    CHECK_EQ(Call(reading, 25), intptr_t{0});
    CHECK_EQ(Call(reading, 28), intptr_t{0});

    // Unpowered per-kind getters answer false.
    GAMEINPUT_ARCADE_STICK_STATE arcade{};
    GAMEINPUT_FLIGHT_STICK_STATE flight{};
    GAMEINPUT_RACING_WHEEL_STATE wheel{};
    GAMEINPUT_UI_NAVIGATION_STATE ui{};
    CHECK_EQ(Call(reading, kReadGetArcadeStickState, &arcade), intptr_t{0});
    CHECK_EQ(Call(reading, kReadGetFlightStickState, &flight), intptr_t{0});
    CHECK_EQ(Call(reading, kReadGetRacingWheelState, &wheel), intptr_t{0});
    CHECK_EQ(Call(reading, kReadGetUiNavigationState, &ui), intptr_t{0});

    // The device vtable answers where state exists and names E_NOTIMPL where a
    // method is unsupported.
    void* device = nullptr;
    Call(reading, kReadGetDevice, &device);
    CHECK(device != nullptr);
    if (device) {
        CHECK_EQ(Call(device, kDevIsForceFeedbackMotorPoweredOn, uintptr_t{0}), intptr_t{0});
        CHECK_EQ(Call(device, kDevSetForceFeedbackMotorGain, uintptr_t{0}, uintptr_t{0}), intptr_t{0});
        CHECK_EQ(Call(device, kDevSetInputSynchronizationState, uintptr_t{1}), intptr_t{0});
        CHECK_EQ(Call(device, kDevSendInputSynchronizationHint), intptr_t{0});
        CHECK_EQ(Call(device, kDevPowerOff), intptr_t{0});
        CHECK_EQ(Call(device, kDevAcquireExclusiveRawDeviceAccess, uintptr_t{0}), intptr_t{0});
        void* effect = nullptr;
        CHECK_EQ(Call(device, kDevCreateForceFeedbackEffect, uintptr_t{0}, static_cast<void*>(nullptr),
                      &effect),
                 kE_NOTIMPL);
        CHECK_EQ(Call(device, kDevSetHapticMotorState, uintptr_t{0}, static_cast<void*>(nullptr)),
                 kE_NOTIMPL);
        void* raw_report = nullptr;
        CHECK_EQ(Call(device, kDevCreateRawDeviceReport, uintptr_t{0}, uintptr_t{0}, &raw_report),
                 kE_NOTIMPL);
        CHECK_EQ(Call(device, kDevExecuteRawDeviceIoControl, uintptr_t{0}, uintptr_t{0},
                      static_cast<void*>(nullptr), uintptr_t{0}, static_cast<void*>(nullptr),
                      static_cast<void*>(nullptr)),
                 kE_NOTIMPL);
        Call(device, kDevRelease);
    }
    Call(reading, 2);

    // A keyboard reading carries none of the controller kinds and no raw report.
    void* keyboard = nullptr;
    CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_KEYBOARD},
                  static_cast<void*>(nullptr), &keyboard),
             0);
    CHECK(keyboard != nullptr);
    if (keyboard) {
        void* raw = reinterpret_cast<void*>(0x1);
        CHECK_EQ(Call(keyboard, kReadGetRawReport, &raw), intptr_t{0});
        CHECK(raw == nullptr);
        CHECK_EQ(Call(keyboard, kReadGetControllerAxisCount), intptr_t{0});
        CHECK_EQ(Call(keyboard, kReadGetControllerButtonCount), intptr_t{0});
        CHECK_EQ(Call(keyboard, kReadGetControllerSwitchCount), intptr_t{0});
        float axes_kb[GAMEINPUT_CONTROLLER_AXIS_COUNT] = {};
        CHECK_EQ(Call(keyboard, kReadGetControllerAxisState, uintptr_t{GAMEINPUT_CONTROLLER_AXIS_COUNT},
                      axes_kb),
                 intptr_t{0});
        bool buttons_kb[GAMEINPUT_CONTROLLER_BUTTON_COUNT] = {};
        CHECK_EQ(Call(keyboard, kReadGetControllerButtonState,
                      uintptr_t{GAMEINPUT_CONTROLLER_BUTTON_COUNT}, buttons_kb),
                 intptr_t{0});
        int32_t switch_kb = -1;
        CHECK_EQ(Call(keyboard, kReadGetControllerSwitchState, uintptr_t{1}, &switch_kb), intptr_t{0});
        GAMEINPUT_GAMEPAD_STATE not_pad{};
        CHECK_EQ(Call(keyboard, kReadGetGamepadState, &not_pad), intptr_t{0});
        GAMEINPUT_ARCADE_STICK_STATE not_arcade{};
        CHECK_EQ(Call(keyboard, kReadGetArcadeStickState, &not_arcade), intptr_t{0});
        GAMEINPUT_FLIGHT_STICK_STATE not_flight{};
        CHECK_EQ(Call(keyboard, kReadGetFlightStickState, &not_flight), intptr_t{0});
        GAMEINPUT_RACING_WHEEL_STATE not_wheel{};
        CHECK_EQ(Call(keyboard, kReadGetRacingWheelState, &not_wheel), intptr_t{0});
        GAMEINPUT_UI_NAVIGATION_STATE not_ui{};
        CHECK_EQ(Call(keyboard, kReadGetUiNavigationState, &not_ui), intptr_t{0});
        Call(keyboard, 2);
    }

    // Unsupported and malformed raw reports create no reading.
    GAMEINPUT_HID_REPORT unsupported = report;
    unsupported.VendorId = 0x045Eu;
    unsupported.ProductId = 0x0B12u;
    CHECK_EQ(GameInputInjectHidReport(gi, 0, &unsupported), 1);
    GAMEINPUT_HID_REPORT short_report = report;
    short_report.Length = 4;
    CHECK_EQ(GameInputInjectHidReport(gi, 0, &short_report), 1);
    CHECK_EQ(GameInputInjectHidReport(gi, 0, nullptr), kE_INVALIDARG);
    CHECK_EQ(GameInputDestroy(gi), 0);
}

// Issue #749: sweep every slot of the IGameInputDevice table. Each slot must
// answer a non-refusal value or the named counted E_NOTIMPL refusal; slot 21
// (ReleaseExclusiveRawDeviceAccess) exists on the public table and previously
// fell off the end of the 21-slot shim vtable.
void TestDeviceSlotSweep() {
    uint64_t gi = 0;
    CHECK_EQ(GameInputCreate(&gi), 0);
    void* input = reinterpret_cast<void*>(gi);
    void* reading = nullptr;
    CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &reading),
             0);
    CHECK(reading != nullptr);
    void* device = nullptr;
    Call(reading, kReadGetDevice, &device);
    CHECK(device != nullptr);
    if (device) {
        intptr_t answer[22] = {};
        answer[kDevGetDeviceInfo] = Call(device, kDevGetDeviceInfo);
        CHECK(answer[kDevGetDeviceInfo] != 0);
        answer[kDevGetDeviceStatus] = Call(device, kDevGetDeviceStatus);
        CHECK_EQ(answer[kDevGetDeviceStatus] & 3, intptr_t{3});
        uint32_t battery[5] = {};
        answer[kDevGetBatteryState] = Call(device, kDevGetBatteryState, battery);
        CHECK_EQ(answer[kDevGetBatteryState], intptr_t{0});
        CHECK_EQ(battery[4], 0xFFFFFFFFu);
        void* effect = nullptr;
        answer[kDevCreateForceFeedbackEffect] =
            Call(device, kDevCreateForceFeedbackEffect, uintptr_t{0}, static_cast<void*>(nullptr), &effect);
        CHECK_EQ(answer[kDevCreateForceFeedbackEffect], kE_NOTIMPL);
        answer[kDevIsForceFeedbackMotorPoweredOn] = Call(device, kDevIsForceFeedbackMotorPoweredOn, uintptr_t{0});
        CHECK_EQ(answer[kDevIsForceFeedbackMotorPoweredOn], intptr_t{0});
        answer[kDevSetForceFeedbackMotorGain] = Call(device, kDevSetForceFeedbackMotorGain, uintptr_t{0}, 0.5f);
        CHECK_EQ(answer[kDevSetForceFeedbackMotorGain], intptr_t{0});
        answer[kDevSetHapticMotorState] =
            Call(device, kDevSetHapticMotorState, uintptr_t{0}, static_cast<void*>(nullptr));
        CHECK_EQ(answer[kDevSetHapticMotorState], kE_NOTIMPL);
        answer[kDevSetRumbleState] = Call(device, kDevSetRumbleState, static_cast<void*>(nullptr));
        CHECK_EQ(answer[kDevSetRumbleState], intptr_t{0});
        answer[kDevSetInputSynchronizationState] = Call(device, kDevSetInputSynchronizationState, uintptr_t{1});
        CHECK_EQ(answer[kDevSetInputSynchronizationState], intptr_t{0});
        answer[kDevSendInputSynchronizationHint] = Call(device, kDevSendInputSynchronizationHint);
        CHECK_EQ(answer[kDevSendInputSynchronizationHint], intptr_t{0});
        answer[kDevPowerOff] = Call(device, kDevPowerOff);
        CHECK_EQ(answer[kDevPowerOff], intptr_t{0});
        void* raw_report = nullptr;
        answer[kDevCreateRawDeviceReport] =
            Call(device, kDevCreateRawDeviceReport, uintptr_t{0}, uintptr_t{1}, &raw_report);
        CHECK_EQ(answer[kDevCreateRawDeviceReport], kE_NOTIMPL);
        answer[kDevGetRawDeviceFeature] = Call(device, kDevGetRawDeviceFeature, uintptr_t{0}, &raw_report);
        CHECK_EQ(answer[kDevGetRawDeviceFeature], kE_NOTIMPL);
        answer[kDevSetRawDeviceFeature] = Call(device, kDevSetRawDeviceFeature, static_cast<void*>(nullptr));
        CHECK_EQ(answer[kDevSetRawDeviceFeature], kE_NOTIMPL);
        answer[kDevSendRawDeviceOutput] = Call(device, kDevSendRawDeviceOutput, static_cast<void*>(nullptr));
        CHECK_EQ(answer[kDevSendRawDeviceOutput], kE_NOTIMPL);
        answer[kDevSendRawDeviceOutputWithResponse] =
            Call(device, kDevSendRawDeviceOutputWithResponse, static_cast<void*>(nullptr), &raw_report);
        CHECK_EQ(answer[kDevSendRawDeviceOutputWithResponse], kE_NOTIMPL);
        answer[kDevExecuteRawDeviceIoControl] =
            Call(device, kDevExecuteRawDeviceIoControl, uintptr_t{0}, uintptr_t{0}, static_cast<void*>(nullptr),
                 uintptr_t{0}, static_cast<void*>(nullptr), static_cast<void*>(nullptr));
        CHECK_EQ(answer[kDevExecuteRawDeviceIoControl], kE_NOTIMPL);
        answer[kDevAcquireExclusiveRawDeviceAccess] =
            Call(device, kDevAcquireExclusiveRawDeviceAccess, uint64_t{0});
        CHECK_EQ(answer[kDevAcquireExclusiveRawDeviceAccess], intptr_t{0});
        answer[kDevReleaseExclusiveRawDeviceAccess] = Call(device, kDevReleaseExclusiveRawDeviceAccess);
        CHECK_EQ(answer[kDevReleaseExclusiveRawDeviceAccess], intptr_t{0});
        Call(device, kDevRelease);
    }
    Call(reading, 2);
    CHECK_EQ(GameInputDestroy(gi), 0);
}

// Issue #749: the COM reading-history slots walk the bounded ring of reading
// snapshots from a reference reading, filtering by kind and device.
void TestComReadingHistory() {
    uint64_t gi = 0;
    CHECK_EQ(GameInputCreate(&gi), 0);
    void* input = reinterpret_cast<void*>(gi);
    GAMEINPUT_GAMEPAD_STATE neutral{};
    CHECK_EQ(GameInputInjectGamepadState(gi, 0, &neutral), 0);
    void* r0 = nullptr;
    CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &r0),
             0);
    CHECK(r0 != nullptr);
    GAMEINPUT_GAMEPAD_STATE step{};
    step.Buttons = GAMEINPUT_GAMEPAD_Y;
    step.LeftThumbstickY = 0.75f;
    CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step), 0);
    void* r1 = nullptr;
    CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &r1),
             0);
    CHECK(r1 != nullptr);
    void* next = nullptr;
    CHECK_EQ(Call(input, kGiGetNextReading, r0, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &next),
             0);
    CHECK(next != nullptr);
    if (next) {
        GAMEINPUT_GAMEPAD_STATE got{};
        CHECK_EQ(Call(next, kReadGetGamepadState, &got) & 0xFF, intptr_t{1});
        CHECK_EQ(got.Buttons, step.Buttons);
        CHECK_NEAR(got.LeftThumbstickY, step.LeftThumbstickY);
        void* previous = nullptr;
        CHECK_EQ(Call(input, kGiGetPreviousReading, next, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                      static_cast<void*>(nullptr), &previous),
                 0);
        CHECK(previous != nullptr);
        if (previous) {
            GAMEINPUT_GAMEPAD_STATE back{};
            CHECK_EQ(Call(previous, kReadGetGamepadState, &back) & 0xFF, intptr_t{1});
            CHECK_EQ(back.Buttons, 0u);
            Call(previous, 2);
        }
        Call(next, 2);
    }
    void* none = nullptr;
    CHECK_EQ(Call(input, kGiGetNextReading, r1, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &none),
             kReadingNotFound);
    CHECK(none == nullptr);
    // The first snapshot of the ring has no previous reading.
    CHECK_EQ(Call(input, kGiGetPreviousReading, r0, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &none),
             kReadingNotFound);
    CHECK(none == nullptr);
    Call(r0, 2);
    Call(r1, 2);
    CHECK_EQ(GameInputDestroy(gi), 0);
}

struct PollSharedEvents {
    std::atomic<int> count{0};
    std::atomic<uint32_t> buttons{0};
    std::atomic<uint64_t> sequence{0};
    std::atomic<uint64_t> thread_token{0};
    std::atomic<uint64_t> main_token{0};
};

void GI_CALL OnPollSharedReading(uint64_t, void* context, void* reading, bool) {
    auto* events = static_cast<PollSharedEvents*>(context);
    events->thread_token.store(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    if (reading) {
        GAMEINPUT_GAMEPAD_STATE state{};
        if ((Call(reading, kReadGetGamepadState, &state) & 0xFF) != 0) {
            events->buttons.store(state.Buttons);
        }
        events->sequence.store(
            static_cast<uint64_t>(Call(reading, kReadGetSequenceNumber, uintptr_t{GAMEINPUT_KIND_GAMEPAD})));
    }
    ++events->count;
}

void SetPollSharedCadence(const char* value) {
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

void WaitPollSharedCount(const std::atomic<int>& counter, int expected, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (counter.load() < expected && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// Issue #850: the poll thread and the synchronous GetCurrentReading call share
// one reading ring and one callback dispatch path; a zero cadence keeps the
// synchronous path alone.
void TestPollPumpSharedRing() {
    const uint64_t main_token = std::hash<std::thread::id>{}(std::this_thread::get_id());
    SetPollSharedCadence("5");
    uint64_t gi = 0;
    CHECK_EQ(GameInputCreate(&gi), 0);
    void* input = reinterpret_cast<void*>(gi);
    void* r0 = nullptr;
    CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &r0),
             0);
    CHECK(r0 != nullptr);
    const intptr_t seq0 = Call(r0, kReadGetSequenceNumber, uintptr_t{GAMEINPUT_KIND_GAMEPAD});

    PollSharedEvents events;
    events.main_token.store(main_token);
    uint64_t token = 0;
    CHECK_EQ(Call(input, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                  uintptr_t{GAMEINPUT_KIND_GAMEPAD}, 0.0f, static_cast<void*>(&events),
                  &OnPollSharedReading, &token),
             0);
    CHECK(token != 0);
    GAMEINPUT_GAMEPAD_STATE step{};
    step.Buttons = GAMEINPUT_GAMEPAD_A;
    step.LeftThumbstickX = 0.25f;
    CHECK_EQ(GameInputInjectGamepadState(gi, 0, &step), 0);
    WaitPollSharedCount(events.count, 1, 2000);
    CHECK_EQ(events.count.load(), 1);
    CHECK_EQ(events.buttons.load(), static_cast<uint32_t>(GAMEINPUT_GAMEPAD_A));
    CHECK_EQ(events.sequence.load(), static_cast<uint64_t>(seq0 + 1));
    CHECK(events.thread_token.load() != main_token);

    // The synchronous call sees the same snapshot and sequence the poll thread
    // recorded, appends no second ring entry and fires no duplicate callback.
    void* r1 = nullptr;
    CHECK_EQ(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &r1),
             0);
    CHECK(r1 != nullptr);
    CHECK_EQ(Call(r1, kReadGetSequenceNumber, uintptr_t{GAMEINPUT_KIND_GAMEPAD}), seq0 + 1);
    GAMEINPUT_GAMEPAD_STATE got{};
    CHECK_EQ(Call(r1, kReadGetGamepadState, &got) & 0xFF, intptr_t{1});
    CHECK_EQ(got.Buttons, static_cast<uint32_t>(GAMEINPUT_GAMEPAD_A));
    CHECK_NEAR(got.LeftThumbstickX, 0.25f);
    CHECK_EQ(events.count.load(), 1);
    void* next = nullptr;
    CHECK_EQ(Call(input, kGiGetNextReading, r0, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &next),
             0);
    CHECK(next != nullptr);
    CHECK_EQ(Call(next, kReadGetSequenceNumber, uintptr_t{GAMEINPUT_KIND_GAMEPAD}), seq0 + 1);
    void* extra = nullptr;
    CHECK_EQ(Call(input, kGiGetNextReading, r1, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &extra),
             kReadingNotFound);
    CHECK(extra == nullptr);
    Call(next, 2);
    Call(r0, 2);
    Call(r1, 2);
    CHECK_EQ(GameInputDestroy(gi), 0);

    SetPollSharedCadence("0");
    uint64_t gi_zero = 0;
    CHECK_EQ(GameInputCreate(&gi_zero), 0);
    void* input_zero = reinterpret_cast<void*>(gi_zero);
    GAMEINPUT_GAMEPAD_STATE zero_neutral{};
    CHECK_EQ(GameInputInjectGamepadState(gi_zero, 0, &zero_neutral), 0);
    void* z0 = nullptr;
    CHECK_EQ(Call(input_zero, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &z0),
             0);
    CHECK(z0 != nullptr);
    PollSharedEvents zero_events;
    zero_events.main_token.store(main_token);
    uint64_t zero_token = 0;
    CHECK_EQ(Call(input_zero, kGiRegisterReadingCallback, static_cast<void*>(nullptr),
                  uintptr_t{GAMEINPUT_KIND_GAMEPAD}, 0.0f, static_cast<void*>(&zero_events),
                  &OnPollSharedReading, &zero_token),
             0);
    CHECK(zero_token != 0);
    GAMEINPUT_GAMEPAD_STATE zero_step{};
    zero_step.Buttons = GAMEINPUT_GAMEPAD_B;
    CHECK_EQ(GameInputInjectGamepadState(gi_zero, 0, &zero_step), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_EQ(zero_events.count.load(), 0);
    void* z1 = nullptr;
    CHECK_EQ(Call(input_zero, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                  static_cast<void*>(nullptr), &z1),
             0);
    CHECK(z1 != nullptr);
    CHECK_EQ(zero_events.count.load(), 1);
    CHECK_EQ(zero_events.thread_token.load(), main_token);
    CHECK_EQ(zero_events.buttons.load(), static_cast<uint32_t>(GAMEINPUT_GAMEPAD_B));
    Call(z0, 2);
    Call(z1, 2);
    CHECK_EQ(GameInputDestroy(gi_zero), 0);
    SetPollSharedCadence("");
}

}  // namespace

int main() {
    TestSyntheticDualShock4Reading();
    TestDeviceSlotSweep();
    TestComReadingHistory();
    TestPollPumpSharedRing();
    if (g_failures != 0) {
        std::cerr << "[test_gameinput_readings] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_gameinput_readings] All reading and device vtable checks passed.\n";
    return 0;
}
