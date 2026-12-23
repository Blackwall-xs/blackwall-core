// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// GameInput haptics parity: the four motors the console's rumble state carries
// reach the host pad the title actually has, and the mapping is the same
// whichever one that is. The test checks the motor mask each pad advertises, the
// exact output report a DualShock 4 and a DualSense accept over USB and
// Bluetooth, the clamping and capacity rules, and that the rumble state a title
// sets and reads back does not depend on which virtual device it names.
//
// Nothing here needs a pad attached: the encoders are pure functions over the
// rumble state, which is the point of exposing them.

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
            std::cerr << "[test_gameinput_haptics] FAILED: " #cond " at line "   \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_gameinput_haptics] FAILED: " #a " == " #b " ("   \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

constexpr int32_t kS_OK = 0;
constexpr int32_t kS_FALSE = 1;

// Sony's ids, spelled out so the test is readable.
constexpr uint16_t kSony = 0x054C;
constexpr uint16_t kDualShock4 = 0x05C4;
constexpr uint16_t kDualSense = 0x0CE6;
constexpr uint16_t kMicrosoft = 0x045E;

uint32_t MotorMask(uint16_t vendor, uint16_t product) {
    uint32_t mask = 0;
    const int32_t hr = GameInputGetHidHaptics(vendor, product, &mask);
    CHECK_EQ(hr, kS_OK);
    return mask;
}

// Encodes into a fresh report and returns it, asserting the byte count.
std::vector<uint8_t> Encode(
    uint16_t vendor,
    uint16_t product,
    uint32_t transport,
    float low,
    float high,
    float left_trigger = 0.0f,
    float right_trigger = 0.0f) {
    GAMEINPUT_RUMBLE_PARAMS params{};
    params.LowFrequency = low;
    params.HighFrequency = high;
    params.LeftTrigger = left_trigger;
    params.RightTrigger = right_trigger;
    std::vector<uint8_t> report(GAMEINPUT_HID_RUMBLE_CAPACITY, 0xAA);
    uint32_t bytes = 0;
    const int32_t hr = GameInputEncodeHidRumble(
        vendor, product, transport, &params, report.data(),
        static_cast<uint32_t>(report.size()), &bytes);
    CHECK_EQ(hr, kS_OK);
    CHECK(bytes > 0);
    report.resize(bytes);
    return report;
}

void TestMotorMasks() {
    // A DualShock 4 drives the two main motors; a DualSense drives those and the
    // two trigger motors, which is the whole of the console's four.
    CHECK_EQ(MotorMask(kSony, kDualShock4), 0x3u);
    CHECK_EQ(MotorMask(kSony, kDualSense), 0xFu);

    uint32_t mask = 0xFFFFFFFFu;
    CHECK_EQ(GameInputGetHidHaptics(kMicrosoft, 0x0B12, &mask), kS_FALSE);
    CHECK_EQ(mask, 0u);
    CHECK_EQ(GameInputGetHidHaptics(kSony, 0x1234, &mask), kS_FALSE);
    CHECK_EQ(GameInputGetHidHaptics(kSony, kDualSense, nullptr), static_cast<int32_t>(0x80070057u));
}

void TestDualShock4Reports() {
    const std::vector<uint8_t> usb = Encode(kSony, kDualShock4, GAMEINPUT_HID_TRANSPORT_USB, 1.0f, 0.5f);
    CHECK_EQ(usb.size(), 32u);
    CHECK_EQ(usb[0], 0x05u);
    CHECK_EQ(usb[1], 0xFFu);  // every output field enabled
    CHECK_EQ(usb[2], 0x00u);
    CHECK_EQ(usb[3], 128u);   // high-frequency (weak/right) motor
    CHECK_EQ(usb[4], 255u);   // low-frequency (strong/left) motor
    for (size_t i = 5; i < usb.size(); ++i) CHECK_EQ(usb[i], 0u);

    // A DualShock 4 has no trigger motors: the request survives, the report does
    // not carry it, and the report is still sent.
    const std::vector<uint8_t> triggers =
        Encode(kSony, kDualShock4, GAMEINPUT_HID_TRANSPORT_USB, 0.0f, 0.0f, 1.0f, 1.0f);
    CHECK_EQ(triggers.size(), 32u);
    for (size_t i = 3; i < triggers.size(); ++i) CHECK_EQ(triggers[i], 0u);

    const std::vector<uint8_t> bluetooth =
        Encode(kSony, kDualShock4, GAMEINPUT_HID_TRANSPORT_BLUETOOTH, 1.0f, 0.0f);
    CHECK_EQ(bluetooth.size(), 78u);
    CHECK_EQ(bluetooth[0], 0x11u);
    CHECK_EQ(bluetooth[1], 0xC0u);
    CHECK_EQ(bluetooth[2], 0x00u);
    CHECK_EQ(bluetooth[3], 0u);
    CHECK_EQ(bluetooth[4], 255u);
}

// Independent IEEE CRC-32 over the 0xA2 HID output header byte and the report
// bytes before the 4-byte trailer.
uint32_t DualSenseBluetoothCrc(const std::vector<uint8_t>& report) {
    uint32_t crc = 0xFFFFFFFFu;
    const auto update = [&crc](uint8_t byte) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
        }
    };
    update(0xA2u);
    for (size_t i = 0; i + 4 < report.size(); ++i) update(report[i]);
    return ~crc;
}

void TestDualSenseReports() {
    const std::vector<uint8_t> usb =
        Encode(kSony, kDualSense, GAMEINPUT_HID_TRANSPORT_USB, 1.0f, 0.25f, 0.5f, 1.0f);
    CHECK_EQ(usb.size(), 48u);
    CHECK_EQ(usb[0], 0x02u);
    CHECK_EQ(usb[1], 0x03u);  // rumble and trigger feedback enabled
    CHECK_EQ(usb[2], 0x00u);
    CHECK_EQ(usb[3], 64u);    // high-frequency motor
    CHECK_EQ(usb[4], 255u);   // low-frequency motor
    // The audio and mute LED bytes between the motors and the trigger blocks
    // stay untouched.
    for (size_t i = 5; i <= 10; ++i) CHECK_EQ(usb[i], 0u);
    CHECK_EQ(usb[11], 255u);  // right adaptive trigger payload block start
    for (size_t i = 12; i <= 21; ++i) CHECK_EQ(usb[i], 0u);
    CHECK_EQ(usb[22], 128u);  // left adaptive trigger payload block start
    for (size_t i = 23; i < usb.size(); ++i) CHECK_EQ(usb[i], 0u);

    const std::vector<uint8_t> bluetooth =
        Encode(kSony, kDualSense, GAMEINPUT_HID_TRANSPORT_BLUETOOTH, 1.0f, 1.0f, 0.0f, 1.0f);
    CHECK_EQ(bluetooth.size(), 78u);
    CHECK_EQ(bluetooth[0], 0x31u);
    CHECK_EQ(bluetooth[1], 0x10u);  // sequence tag
    CHECK_EQ(bluetooth[2], 0x03u);  // the USB report's flags, one byte later
    CHECK_EQ(bluetooth[3], 0x00u);
    CHECK_EQ(bluetooth[4], 255u);   // high-frequency motor
    CHECK_EQ(bluetooth[5], 255u);   // low-frequency motor
    for (size_t i = 6; i <= 11; ++i) CHECK_EQ(bluetooth[i], 0u);
    CHECK_EQ(bluetooth[12], 255u);  // right trigger payload block start
    for (size_t i = 13; i <= 22; ++i) CHECK_EQ(bluetooth[i], 0u);
    CHECK_EQ(bluetooth[23], 0u);    // left trigger stays off when not requested
    for (size_t i = 24; i < 74; ++i) CHECK_EQ(bluetooth[i], 0u);

    // The Bluetooth trailer is the little-endian CRC-32 over 0xA2 and bytes
    // [0..73], and it changes with the payload.
    const uint32_t expected_crc = DualSenseBluetoothCrc(bluetooth);
    const uint32_t stored_crc = static_cast<uint32_t>(bluetooth[74]) |
                                (static_cast<uint32_t>(bluetooth[75]) << 8) |
                                (static_cast<uint32_t>(bluetooth[76]) << 16) |
                                (static_cast<uint32_t>(bluetooth[77]) << 24);
    CHECK_EQ(stored_crc, expected_crc);
    // Fixed vector for this report (0x31, 0x10, 0x03, 0x00, 0xFF, 0xFF,
    // 0xFF at [12], rest zero): 0xC4DAE22D stored little-endian.
    CHECK_EQ(stored_crc, 0xC4DAE22Du);

    const std::vector<uint8_t> bluetooth_left =
        Encode(kSony, kDualSense, GAMEINPUT_HID_TRANSPORT_BLUETOOTH, 0.0f, 0.0f, 1.0f, 0.0f);
    CHECK_EQ(bluetooth_left.size(), 78u);
    CHECK_EQ(bluetooth_left[12], 0u);
    CHECK_EQ(bluetooth_left[23], 255u);  // left trigger payload block start
    const uint32_t left_crc = static_cast<uint32_t>(bluetooth_left[74]) |
                              (static_cast<uint32_t>(bluetooth_left[75]) << 8) |
                              (static_cast<uint32_t>(bluetooth_left[76]) << 16) |
                              (static_cast<uint32_t>(bluetooth_left[77]) << 24);
    CHECK_EQ(left_crc, DualSenseBluetoothCrc(bluetooth_left));
    CHECK(left_crc != stored_crc);
}

void TestClampingAndCapacity() {
    // Out-of-range values clamp to the motor's own range rather than wrapping.
    const std::vector<uint8_t> clamped =
        Encode(kSony, kDualSense, GAMEINPUT_HID_TRANSPORT_USB, -5.0f, 9.0f);
    CHECK_EQ(clamped[3], 255u);
    CHECK_EQ(clamped[4], 0u);

    // The rounding is half up, the same scaling the XInput path applies.
    const std::vector<uint8_t> half =
        Encode(kSony, kDualShock4, GAMEINPUT_HID_TRANSPORT_USB, 0.5f, 0.5f);
    CHECK_EQ(half[3], 128u);
    CHECK_EQ(half[4], 128u);

    // A buffer that cannot hold the report is refused instead of truncated.
    GAMEINPUT_RUMBLE_PARAMS params{};
    uint8_t small[8]{};
    uint32_t bytes = 99;
    CHECK_EQ(
        GameInputEncodeHidRumble(kSony, kDualShock4, GAMEINPUT_HID_TRANSPORT_USB, &params, small,
                                 sizeof(small), &bytes),
        kS_FALSE);
    CHECK_EQ(bytes, 0u);

    // A null params pointer is a zeroed request, not a refusal.
    uint8_t report[GAMEINPUT_HID_RUMBLE_CAPACITY]{};
    CHECK_EQ(
        GameInputEncodeHidRumble(kSony, kDualShock4, GAMEINPUT_HID_TRANSPORT_USB, nullptr, report,
                                 sizeof(report), &bytes),
        kS_OK);
    CHECK_EQ(bytes, 32u);
    for (size_t i = 3; i < 5; ++i) CHECK_EQ(report[i], 0u);

    CHECK_EQ(
        GameInputEncodeHidRumble(kSony, kDualShock4, GAMEINPUT_HID_TRANSPORT_USB, &params, report,
                                 sizeof(report), nullptr),
        static_cast<int32_t>(0x80070057u));
}

// The rumble contract is the same whichever virtual device a title names, and a
// HID pad that is not attached is a plain "not there" rather than an error.
void TestRumbleStateParity() {
    uint64_t gi = 0;
    CHECK_EQ(GameInputCreate(&gi), kS_OK);
    if (gi == 0) return;

    GAMEINPUT_RUMBLE_PARAMS requested{};
    requested.LowFrequency = 0.75f;
    requested.HighFrequency = 0.25f;
    requested.LeftTrigger = 0.5f;
    requested.RightTrigger = 1.0f;

    // The gamepad device and the keyboard device both record the state a title
    // set, so a title that rumble-targets the wrong device still reads back what
    // it wrote instead of a zeroed struct.
    const uint64_t devices[] = {1u, 2u, 3u};
    for (const uint64_t device : devices) {
        CHECK_EQ(GameInputSetRumbleState(gi, device, &requested), kS_OK);
        GAMEINPUT_RUMBLE_PARAMS readback{};
        CHECK_EQ(GameInputGetRumbleState(gi, device, &readback), kS_OK);
        CHECK(std::fabs(readback.LowFrequency - 0.75f) < 1.0e-6f);
        CHECK(std::fabs(readback.HighFrequency - 0.25f) < 1.0e-6f);
        CHECK(std::fabs(readback.LeftTrigger - 0.5f) < 1.0e-6f);
        CHECK(std::fabs(readback.RightTrigger - 1.0f) < 1.0e-6f);
    }

    // Out-of-range values arrive clamped, so the pad never sees 300%.
    GAMEINPUT_RUMBLE_PARAMS wild{};
    wild.LowFrequency = 4.0f;
    wild.HighFrequency = -3.0f;
    CHECK_EQ(GameInputSetRumbleState(gi, 1u, &wild), kS_OK);
    GAMEINPUT_RUMBLE_PARAMS readback{};
    CHECK_EQ(GameInputGetRumbleState(gi, 1u, &readback), kS_OK);
    CHECK(std::fabs(readback.LowFrequency - 1.0f) < 1.0e-6f);
    CHECK(std::fabs(readback.HighFrequency - 0.0f) < 1.0e-6f);

    // No HID pad is expected on a build machine: the send reports that honestly.
    (void)GameInputSetHidRumble(&requested);
    // A rumble on an unknown instance is still an error, HID pad or not.
    CHECK_EQ(GameInputSetRumbleState(0u, 1u, &requested), static_cast<int32_t>(0x80070006u));

    CHECK_EQ(GameInputDestroy(gi), kS_OK);
}

// The keyboard + mouse mapper's device surface: a title that enumerates
// keyboards and mice sees both, and the map still produces the same gamepad.
void TestKeyboardMouseParity() {
    uint64_t gi = 0;
    CHECK_EQ(GameInputCreate(&gi), kS_OK);
    if (gi == 0) return;

    uint64_t ids[8]{};
    uint32_t count = 0;
    CHECK_EQ(GameInputEnumerateDevices(gi, GAMEINPUT_KIND_KEYBOARD, ids, 8, &count), kS_OK);
    CHECK_EQ(count, 1u);
    const uint64_t keyboard_id = ids[0];
    count = 0;
    CHECK_EQ(GameInputEnumerateDevices(gi, GAMEINPUT_KIND_MOUSE, ids, 8, &count), kS_OK);
    CHECK_EQ(count, 1u);
    const uint64_t mouse_id = ids[0];
    CHECK(keyboard_id != mouse_id);

    GAMEINPUT_DEVICE_INFO mouse{};
    CHECK_EQ(GameInputGetDeviceInfo(gi, mouse_id, &mouse), kS_OK);
    CHECK_EQ(mouse.SupportedInput, static_cast<uint32_t>(GAMEINPUT_KIND_MOUSE));
    CHECK_EQ(mouse.SupportedRumbleMotors, 0u);

    // A keyboard + mouse snapshot still maps onto the virtual gamepad, and the
    // mapper accepts a rumble state for that pad.
    const uint32_t keys[] = {0x57u /* W */};  // left stick up in the default map
    GAMEINPUT_KEYBOARD_MOUSE_STATE state{};
    state.PressedKeys = keys;
    state.PressedKeyCount = 1;
    GAMEINPUT_GAMEPAD_STATE mapped{};
    CHECK_EQ(GameInputTranslateKeyboardMouse(&state, &mapped), kS_OK);
    CHECK(mapped.LeftThumbstickY > 0.0f);

    GAMEINPUT_RUMBLE_PARAMS rumble{};
    rumble.LowFrequency = 0.5f;
    CHECK_EQ(GameInputSetRumbleState(gi, 1u, &rumble), kS_OK);
    CHECK_EQ(GameInputDestroy(gi), kS_OK);
}

}  // namespace

int main() {
    TestMotorMasks();
    TestDualShock4Reports();
    TestDualSenseReports();
    TestClampingAndCapacity();
    TestRumbleStateParity();
    TestKeyboardMouseParity();

    if (g_failures == 0) {
        std::cout << "[test_gameinput_haptics] all checks passed\n";
        return 0;
    }
    std::cerr << "[test_gameinput_haptics] " << g_failures << " check(s) failed\n";
    return 1;
}
