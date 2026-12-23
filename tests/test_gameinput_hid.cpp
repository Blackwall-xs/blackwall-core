// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// GameInput's raw HID gamepads and keyboard + mouse mapper: DualShock 4 and
// DualSense report decoding over USB and Bluetooth, report validation, and the
// configurable keyboard + mouse to virtual gamepad translation.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iterator>
#include <vector>

#include "blackwall/input/gameinput_abi.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_gameinput_hid] FAILED: " #cond " at line "       \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_gameinput_hid] FAILED: " #a " == " #b " ("       \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_NEAR(a, b)                                                         \
    do {                                                                         \
        const double _a = (a);                                                   \
        const double _b = (b);                                                   \
        if (std::fabs(_a - _b) > 1.0e-4) {                                       \
            std::cerr << "[test_gameinput_hid] FAILED: " #a " ~ " #b " ("        \
                      << _a << " vs " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

// Win32 virtual-key codes, spelled out so the test does not need <windows.h>.
constexpr uint32_t kVkLeft = 0x25;
constexpr uint32_t kVkUp = 0x26;
constexpr uint32_t kVkRight = 0x27;
constexpr uint32_t kVkDown = 0x28;
constexpr uint32_t kVkEscape = 0x1B;
constexpr uint32_t kVkReturn = 0x0D;
constexpr uint32_t kVkF1 = 0x70;
constexpr uint32_t kVkF2 = 0x71;
constexpr uint32_t kVkLShift = 0xA0;

int32_t Decode(
    uint16_t vendor,
    uint16_t product,
    uint8_t report_id,
    const std::vector<uint8_t>& payload,
    GAMEINPUT_GAMEPAD_STATE* state) {
    GAMEINPUT_HID_REPORT report{};
    report.VendorId = vendor;
    report.ProductId = product;
    report.ReportId = report_id;
    report.Data = payload.data();
    report.Length = static_cast<uint32_t>(payload.size());
    return GameInputDecodeHidReport(&report, state);
}

void TestClassification() {
    CHECK_EQ(GameInputGetHidDeviceType(0x054C, 0x05C4), GAMEINPUT_HID_DEVICE_DUALSHOCK4);
    CHECK_EQ(GameInputGetHidDeviceType(0x054C, 0x09CC), GAMEINPUT_HID_DEVICE_DUALSHOCK4);
    CHECK_EQ(GameInputGetHidDeviceType(0x054C, 0x0CE6), GAMEINPUT_HID_DEVICE_DUALSENSE);
    CHECK_EQ(GameInputGetHidDeviceType(0x054C, 0x1234), GAMEINPUT_HID_DEVICE_NONE);
    CHECK_EQ(GameInputGetHidDeviceType(0x045E, 0x0B12), GAMEINPUT_HID_DEVICE_NONE);
    CHECK_EQ(GameInputGetHidDeviceType(0x0000, 0x0000), GAMEINPUT_HID_DEVICE_NONE);
}

void TestDualShock4Usb() {
    // Layout: 0..3 sticks, 4 buttons, 5 extra, 6 hat, 7 L2, 8 R2.
    std::vector<uint8_t> report(64, 0);
    report[0] = 0xFF;  // left X fully right
    report[1] = 0x00;  // left Y fully up
    report[2] = 0x00;  // right X fully left
    report[3] = 0xFF;  // right Y fully down
    report[4] = 0x02 | 0x10;  // cross (A) + L1 (left shoulder)
    report[5] = 0x02 | 0x04;  // options (Menu) + L3 click
    report[6] = 0x08;         // d-pad released
    report[7] = 0x00;         // L2 analogue at rest
    report[8] = 0x80;         // R2 analogue half

    GAMEINPUT_GAMEPAD_STATE state{};
    CHECK_EQ(Decode(0x054C, 0x09CC, 0x01, report, &state), 0);
    CHECK_NEAR(state.LeftThumbstickX, 1.0);
    CHECK_NEAR(state.LeftThumbstickY, 1.0);
    CHECK_NEAR(state.RightThumbstickX, -1.0);
    CHECK_NEAR(state.RightThumbstickY, -1.0);
    CHECK_EQ(state.Buttons, GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_LEFT_SHOULDER |
                                GAMEINPUT_GAMEPAD_MENU | GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK);
    CHECK_NEAR(state.LeftTrigger, 0.0);
    CHECK_NEAR(state.RightTrigger, 128.0 / 255.0);

    // Digital trigger switches count when the analogue value is zero.
    report[4] = 0x40;  // L2 switch
    report[5] = 0x00;
    report[8] = 0x00;
    CHECK_EQ(Decode(0x054C, 0x05C4, 0x01, report, &state), 0);
    CHECK_NEAR(state.LeftTrigger, 1.0);
    CHECK_NEAR(state.RightTrigger, 0.0);
    CHECK_EQ(state.Buttons, 0u);

    // D-pad hat positions: 0 is up, 2 east, 1 up-right, 4 down, 8 released.
    const struct {
        uint8_t hat;
        uint32_t buttons;
    } kHats[] = {
        {0x00, GAMEINPUT_GAMEPAD_DPAD_UP},
        {0x01, GAMEINPUT_GAMEPAD_DPAD_UP | GAMEINPUT_GAMEPAD_DPAD_RIGHT},
        {0x02, GAMEINPUT_GAMEPAD_DPAD_RIGHT},
        {0x03, GAMEINPUT_GAMEPAD_DPAD_DOWN | GAMEINPUT_GAMEPAD_DPAD_RIGHT},
        {0x04, GAMEINPUT_GAMEPAD_DPAD_DOWN},
        {0x05, GAMEINPUT_GAMEPAD_DPAD_DOWN | GAMEINPUT_GAMEPAD_DPAD_LEFT},
        {0x06, GAMEINPUT_GAMEPAD_DPAD_LEFT},
        {0x07, GAMEINPUT_GAMEPAD_DPAD_UP | GAMEINPUT_GAMEPAD_DPAD_LEFT},
        {0x08, 0u},
        {0x0F, 0u},
    };
    for (const auto& hat : kHats) {
        std::vector<uint8_t> pad(64, 0);
        pad[6] = hat.hat;
        CHECK_EQ(Decode(0x054C, 0x05C4, 0x01, pad, &state), 0);
        CHECK_EQ(state.Buttons, hat.buttons);
    }
}

void TestDualShock4Bluetooth() {
    // The Bluetooth report repeats the payload two bytes in.
    std::vector<uint8_t> report(78, 0);
    report[0] = 0xC0;
    report[1] = 0x00;
    report[2 + 0] = 0x40;  // left X slightly right of centre
    report[2 + 1] = 0xC0;  // left Y slightly down
    report[2 + 4] = 0x08;  // triangle (Y)
    report[2 + 5] = 0x01;  // share (View)
    report[2 + 6] = 0x06;  // d-pad west
    report[2 + 7] = 0x40;  // L2 analogue quarter
    report[2 + 8] = 0xFF;  // R2 analogue full

    GAMEINPUT_GAMEPAD_STATE state{};
    CHECK_EQ(Decode(0x054C, 0x09CC, 0x11, report, &state), 0);
    CHECK_NEAR(state.LeftThumbstickX, (64.0 - 127.5) / 127.5);
    CHECK_NEAR(state.LeftThumbstickY, -(192.0 - 127.5) / 127.5);
    CHECK_EQ(state.Buttons, GAMEINPUT_GAMEPAD_Y | GAMEINPUT_GAMEPAD_VIEW | GAMEINPUT_GAMEPAD_DPAD_LEFT);
    CHECK_NEAR(state.LeftTrigger, 64.0 / 255.0);
    CHECK_NEAR(state.RightTrigger, 1.0);

    // A USB report id on the Bluetooth path is not a report this pad sends.
    CHECK_EQ(Decode(0x054C, 0x09CC, 0x05, report, &state), 1);
}

void TestDualSense() {
    // Layout: 0..3 sticks, 4 L2, 5 R2, 6 sequence, 7 buttons, 8 extra, 9 hat.
    std::vector<uint8_t> report(64, 0);
    report[0] = 0x80;  // left X centred
    report[1] = 0x80;  // left Y centred
    report[2] = 0xFF;  // right X right
    report[3] = 0x00;  // right Y up
    report[4] = 0x20;  // L2 analogue
    report[5] = 0xC0;  // R2 analogue
    report[6] = 0x01;  // sequence number
    report[7] = 0x04 | 0x20 | 0x80;  // circle (B) + R1 + R2 switch
    report[8] = 0x08 | 0x10;         // R3 click + PS button
    report[9] = 0x02;                // d-pad east

    GAMEINPUT_GAMEPAD_STATE state{};
    CHECK_EQ(Decode(0x054C, 0x0CE6, 0x01, report, &state), 0);
    CHECK_NEAR(state.LeftThumbstickX, (128.0 - 127.5) / 127.5);
    CHECK_NEAR(state.LeftThumbstickY, -(128.0 - 127.5) / 127.5);
    CHECK_NEAR(state.RightThumbstickX, 1.0);
    CHECK_NEAR(state.RightThumbstickY, 1.0);
    CHECK_NEAR(state.LeftTrigger, 32.0 / 255.0);
    CHECK_NEAR(state.RightTrigger, 1.0);  // the switch and the analogue agree
    CHECK_EQ(state.Buttons, GAMEINPUT_GAMEPAD_B | GAMEINPUT_GAMEPAD_RIGHT_SHOULDER |
                                GAMEINPUT_GAMEPAD_RIGHT_THUMBSTICK | GAMEINPUT_GAMEPAD_MENU |
                                GAMEINPUT_GAMEPAD_DPAD_RIGHT);

    // Bluetooth variant: one header byte, so the payload starts one byte later.
    std::vector<uint8_t> bluetooth(78, 0);
    bluetooth[0] = 0x7F;
    bluetooth[1 + 0] = 0x80;
    bluetooth[1 + 1] = 0x80;
    bluetooth[1 + 2] = 0x80;
    bluetooth[1 + 3] = 0x80;
    bluetooth[1 + 4] = 0x00;
    bluetooth[1 + 5] = 0x00;
    bluetooth[1 + 7] = 0x01;  // square (X)
    bluetooth[1 + 9] = 0x08;  // d-pad released
    CHECK_EQ(Decode(0x054C, 0x0CE6, 0x31, bluetooth, &state), 0);
    CHECK_EQ(state.Buttons, GAMEINPUT_GAMEPAD_X);
    CHECK_NEAR(state.LeftTrigger, 0.0);
    CHECK_NEAR(state.RightTrigger, 0.0);
}

void TestRejectedReports() {
    GAMEINPUT_GAMEPAD_STATE state{};
    std::vector<uint8_t> report(64, 0);

    // A pad this shim does not decode.
    CHECK_EQ(Decode(0x045E, 0x0B12, 0x01, report, &state), 1);
    // A report that is too short for its layout.
    std::vector<uint8_t> short_report(4, 0);
    CHECK_EQ(Decode(0x054C, 0x09CC, 0x01, short_report, &state), 1);
    CHECK_EQ(Decode(0x054C, 0x0CE6, 0x01, short_report, &state), 1);
    // Only the Bluetooth header, no payload.
    std::vector<uint8_t> stub(2, 0);
    CHECK_EQ(Decode(0x054C, 0x0CE6, 0x31, stub, &state), 1);

    // A good report followed by a bad one leaves the previous state alone.
    std::vector<uint8_t> good(64, 0);
    good[4] = 0x01;  // square
    CHECK_EQ(Decode(0x054C, 0x09CC, 0x01, good, &state), 0);
    const uint32_t buttons = state.Buttons;
    CHECK_EQ(Decode(0x054C, 0x09CC, 0x02, good, &state), 1);
    CHECK_EQ(state.Buttons, buttons);

    GAMEINPUT_HID_REPORT null_report{};
    null_report.VendorId = 0x054C;
    null_report.ProductId = 0x09CC;
    CHECK_EQ(GameInputDecodeHidReport(&null_report, nullptr), static_cast<int32_t>(0x80070057u));
    CHECK_EQ(GameInputDecodeHidReport(nullptr, &state), static_cast<int32_t>(0x80070057u));
}

void TestKeyboardMapper() {
    CHECK_EQ(GameInputResetKeyboardMouseConfig(), 0);

    // Buttons from the built-in map.
    const uint32_t keys[] = {kVkUp, 'X', '1', kVkEscape};
    GAMEINPUT_KEYBOARD_MOUSE_STATE input{};
    input.PressedKeys = keys;
    input.PressedKeyCount = static_cast<uint32_t>(std::size(keys));
    GAMEINPUT_GAMEPAD_STATE state{};
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_EQ(state.Buttons,
             GAMEINPUT_GAMEPAD_DPAD_UP | GAMEINPUT_GAMEPAD_X | GAMEINPUT_GAMEPAD_B);
    CHECK_NEAR(state.LeftTrigger, 1.0);
    CHECK_NEAR(state.RightTrigger, 0.0);

    // WASD is the left stick, IJKL the right one, and opposite keys cancel. A
    // diagonal pair is normalized onto the unit circle rather than reaching
    // sqrt(2) of magnitude.
    const uint32_t wasd[] = {'W', 'D'};
    input.PressedKeys = wasd;
    input.PressedKeyCount = 2;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    const double diagonal = 1.0 / std::sqrt(2.0);
    CHECK_NEAR(state.LeftThumbstickX, diagonal);
    CHECK_NEAR(state.LeftThumbstickY, diagonal);
    CHECK_NEAR(std::sqrt(state.LeftThumbstickX * state.LeftThumbstickX +
                         state.LeftThumbstickY * state.LeftThumbstickY),
               1.0);
    CHECK_EQ(state.Buttons, 0u);

    // The other two diagonal pairs land on the same unit circle.
    const uint32_t wasd_left[] = {'W', 'A'};
    input.PressedKeys = wasd_left;
    input.PressedKeyCount = 2;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.LeftThumbstickX, -diagonal);
    CHECK_NEAR(state.LeftThumbstickY, diagonal);
    const uint32_t wasd_down[] = {'S', 'D'};
    input.PressedKeys = wasd_down;
    input.PressedKeyCount = 2;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.LeftThumbstickX, diagonal);
    CHECK_NEAR(state.LeftThumbstickY, -diagonal);

    // A single axis key stays at full deflection.
    const uint32_t wasd_single[] = {'D'};
    input.PressedKeys = wasd_single;
    input.PressedKeyCount = 1;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.LeftThumbstickX, 1.0);
    CHECK_NEAR(state.LeftThumbstickY, 0.0);

    const uint32_t opposite[] = {'A', 'D'};
    input.PressedKeys = opposite;
    input.PressedKeyCount = 2;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.LeftThumbstickX, 0.0);

    // Mouse: pointer motion is a velocity style right stick, with the dead zone
    // and the sensitivity of the default map, and screen Y is inverted.
    input.PressedKeys = nullptr;
    input.PressedKeyCount = 0;
    input.MouseDeltaX = 50.0f;   // 50 * 0.02 = 1.0
    input.MouseDeltaY = -25.0f;  // -25 * 0.02 -> up
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.RightThumbstickX, 1.0);
    CHECK_NEAR(state.RightThumbstickY, 0.5);

    input.MouseDeltaX = 200.0f;  // clamped
    input.MouseDeltaY = 0.0f;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.RightThumbstickX, 1.0);

    input.MouseDeltaX = 3.0f;  // below the dead zone
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.RightThumbstickX, 0.0);

    // Mouse buttons: left is the right trigger, right the left trigger, middle
    // the right stick click.
    input.MouseDeltaX = 0.0f;
    input.MouseButtons = 0x1u;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.RightTrigger, 1.0);
    CHECK_NEAR(state.LeftTrigger, 0.0);
    input.MouseButtons = 0x2u;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.LeftTrigger, 1.0);
    input.MouseButtons = 0x4u;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_EQ(state.Buttons, GAMEINPUT_GAMEPAD_RIGHT_THUMBSTICK);

    // Disabling the mapper silences it completely.
    CHECK_EQ(GameInputSetKeyboardMouseEnabled(0), 0);
    input.MouseButtons = 0x1u;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_EQ(state.Buttons, 0u);
    CHECK_NEAR(state.RightTrigger, 0.0);
    CHECK_EQ(GameInputSetKeyboardMouseEnabled(1), 0);
}

void TestKeyboardMapperConfig() {
    // A map of our own: F1 -> Menu, F2 -> View, arrows for the left stick, a
    // slower mouse with an inverted Y and no right button trigger.
    const GAMEINPUT_KBM_BINDING bindings[] = {        {kVkF1, GAMEINPUT_GAMEPAD_MENU},
        {kVkF2, GAMEINPUT_GAMEPAD_VIEW},
        {kVkLeft, GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK},
    };
    GAMEINPUT_KBM_CONFIG config{};
    config.Enabled = 1;
    config.BindingCount = static_cast<uint32_t>(std::size(bindings));
    config.Bindings = bindings;
    config.LeftStickUp = kVkUp;
    config.LeftStickDown = kVkDown;
    config.LeftStickLeft = kVkLeft;
    config.LeftStickRight = kVkRight;
    config.RightStickUp = 0;
    config.RightStickDown = 0;
    config.RightStickLeft = 0;
    config.RightStickRight = 0;
    config.LeftTriggerKey = kVkLShift;
    config.RightTriggerKey = 0;
    config.MouseButtons[0] = 0;  // left button unmapped
    config.MouseButtons[1] = 0;
    config.MouseButtons[2] = GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK;
    config.MouseSensitivity = 0.01f;
    config.MouseDeadZone = 0.0f;
    config.InvertMouseY = 1;
    config.RightButtonIsTrigger = 0;
    CHECK_EQ(GameInputSetKeyboardMouseConfig(&config), 0);

    const uint32_t keys[] = {kVkF1, kVkF2, kVkLeft, kVkDown, kVkLShift};
    GAMEINPUT_KEYBOARD_MOUSE_STATE input{};
    input.PressedKeys = keys;
    input.PressedKeyCount = static_cast<uint32_t>(std::size(keys));
    input.MouseButtons = 0;
    GAMEINPUT_GAMEPAD_STATE state{};
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_EQ(state.Buttons,
             GAMEINPUT_GAMEPAD_MENU | GAMEINPUT_GAMEPAD_VIEW | GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK);
    CHECK_NEAR(state.LeftThumbstickX, -1.0 / std::sqrt(2.0));  // left key down, normalized
    CHECK_NEAR(state.LeftThumbstickY, -1.0 / std::sqrt(2.0));  // down key down, normalized
    CHECK_NEAR(state.LeftTrigger, 1.0);                        // shift is the left trigger here

    // Inverted Y: the pointer moving down (positive delta) now pushes the stick up.
    input.PressedKeys = nullptr;
    input.PressedKeyCount = 0;
    input.MouseDeltaX = 10.0f;   // 10 * 0.01 = 0.1
    input.MouseDeltaY = 100.0f;  // inverted, so the stick goes up
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_NEAR(state.RightThumbstickX, 0.1);
    CHECK_NEAR(state.RightThumbstickY, 1.0);

    // The ignored bindings are really gone: the default A/B/X/Y keys do nothing
    // once a custom map is installed.
    const uint32_t defaults[] = {'X', 'Y', kVkReturn, '1'};
    input.PressedKeys = defaults;
    input.PressedKeyCount = static_cast<uint32_t>(std::size(defaults));
    input.MouseDeltaX = 0.0f;
    input.MouseDeltaY = 0.0f;
    input.MouseButtons = 0;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_EQ(state.Buttons, 0u);
    CHECK_NEAR(state.LeftTrigger, 0.0);

    // Resetting restores the built-in map and its A button on Enter.
    CHECK_EQ(GameInputResetKeyboardMouseConfig(), 0);
    const uint32_t enter[] = {kVkReturn};
    input.PressedKeys = enter;
    input.PressedKeyCount = 1;
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, &state), 0);
    CHECK_EQ(state.Buttons, GAMEINPUT_GAMEPAD_A);

    // A null config is refused and changes nothing.
    CHECK_EQ(GameInputSetKeyboardMouseConfig(nullptr), static_cast<int32_t>(0x80070057u));
    CHECK_EQ(GameInputTranslateKeyboardMouse(nullptr, &state), static_cast<int32_t>(0x80070057u));
    CHECK_EQ(GameInputTranslateKeyboardMouse(&input, nullptr), static_cast<int32_t>(0x80070057u));
}

// The virtual gamepad a title reads through IGameInput still answers, and a pad
// injected by the harness still reaches GetCurrentReading.
void TestVirtualGamepadStillReads() {
    uint64_t game_input = 0;
    CHECK_EQ(GameInputCreate(&game_input), 0);
    CHECK(game_input != 0);

    GAMEINPUT_GAMEPAD_STATE inject{};
    inject.Buttons = GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_DPAD_LEFT;
    inject.LeftThumbstickX = 0.5f;
    CHECK_EQ(GameInputInjectGamepadState(game_input, 0, &inject), 0);

    uint64_t reading = 0;
    CHECK_EQ(GameInputGetCurrentReading(game_input, GAMEINPUT_KIND_GAMEPAD, 0, &reading), 0);
    GAMEINPUT_GAMEPAD_STATE state{};
    CHECK_EQ(GameInputGetGamepadState(game_input, reading, &state), 0);
    CHECK_EQ(state.Buttons, inject.Buttons);
    CHECK_NEAR(state.LeftThumbstickX, 0.5);

    CHECK_EQ(GameInputDestroy(game_input), 0);
}

}  // namespace

int main() {
    TestClassification();
    TestDualShock4Usb();
    TestDualShock4Bluetooth();
    TestDualSense();
    TestRejectedReports();
    TestKeyboardMapper();
    TestKeyboardMapperConfig();
    TestVirtualGamepadStillReads();
    if (g_failures != 0) {
        std::cerr << "[test_gameinput_hid] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_gameinput_hid] All HID and keyboard+mouse checks passed.\n";
    return 0;
}
