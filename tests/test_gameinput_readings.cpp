// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #632: the GameInput reading getters answer from the reading snapshot in
// the public IGameInputReading declaration order, the raw HID report bytes stay
// on the snapshot, and the device vtable's remaining public methods answer or
// refuse by name rather than falling through a silent stub.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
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
constexpr int kReadGetArcadeStickState = 20;
constexpr int kReadGetFlightStickState = 21;
constexpr int kReadGetGamepadState = 22;
constexpr int kReadGetRacingWheelState = 23;
constexpr int kReadGetUiNavigationState = 24;
constexpr int kDevRelease = 2;
constexpr int kDevCreateForceFeedbackEffect = 6;
constexpr int kDevIsForceFeedbackMotorPoweredOn = 7;
constexpr int kDevSetForceFeedbackMotorGain = 8;
constexpr int kDevSetHapticMotorState = 9;
constexpr int kDevSetInputSynchronizationState = 11;
constexpr int kDevSendInputSynchronizationHint = 12;
constexpr int kDevPowerOff = 13;
constexpr int kDevCreateRawDeviceReport = 14;
constexpr int kDevExecuteRawDeviceIoControl = 19;
constexpr int kDevAcquireExclusiveRawDeviceAccess = 20;

constexpr intptr_t kE_NOTIMPL = static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
constexpr intptr_t kE_INVALIDARG = static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));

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

}  // namespace

int main() {
    TestSyntheticDualShock4Reading();
    if (g_failures != 0) {
        std::cerr << "[test_gameinput_readings] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_gameinput_readings] All reading and device vtable checks passed.\n";
    return 0;
}
