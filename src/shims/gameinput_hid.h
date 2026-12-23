// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host input behind GameInput.dll: raw HID gamepads (PlayStation DualShock 4 and
// DualSense, which XInput does not report) and the keyboard + mouse to virtual
// gamepad mapper.
//
// The report decoders and the key translator are pure functions over caller
// supplied bytes and key state, so a unit test drives them without hardware; the
// HID enumeration and read loop is Windows-only and lives in the .cpp.

#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "blackwall/input/gameinput_abi.h"

namespace blackwall::gameinput {

enum class HidPadType {
    None = 0,
    DualShock4 = 1,
    DualSense = 2,
};

// Sony's vendor id and the product ids of the two pads the report layouts below
// describe: DualShock 4 (launch and v2) and DualSense.
constexpr uint16_t kSonyVendorId = 0x054Cu;
constexpr uint16_t kDualShock4ProductId = 0x05C4u;
constexpr uint16_t kDualShock4V2ProductId = 0x09CCu;
constexpr uint16_t kDualSenseProductId = 0x0CE6u;

HidPadType ClassifyHidPad(uint16_t vendor_id, uint16_t product_id);

// Decodes one input report. `payload` is the report after its report id byte.
// Returns false when the report id or the length does not match the device, in
// which case the state is left untouched.
bool DecodeHidReport(
    HidPadType type,
    uint8_t report_id,
    const uint8_t* payload,
    uint32_t length,
    GAMEINPUT_GAMEPAD_STATE* out);

// ---------------------------------------------------------------------------
// Keyboard + mouse to virtual gamepad
// ---------------------------------------------------------------------------

struct KbmBinding {
    uint32_t virtual_key = 0;  // Win32 virtual-key code
    uint32_t button = 0;       // GAMEINPUT_GAMEPAD_BUTTONS bit
};

struct KbmConfig {
    bool enabled = true;
    std::vector<KbmBinding> bindings;
    uint32_t left_stick_up = 0;
    uint32_t left_stick_down = 0;
    uint32_t left_stick_left = 0;
    uint32_t left_stick_right = 0;
    uint32_t right_stick_up = 0;
    uint32_t right_stick_down = 0;
    uint32_t right_stick_left = 0;
    uint32_t right_stick_right = 0;
    uint32_t left_trigger = 0;
    uint32_t right_trigger = 0;
    // Mouse buttons in the order left, right, middle, back, forward. Each entry
    // is a GAMEINPUT_GAMEPAD_BUTTONS bit, 0 for unmapped.
    std::array<uint32_t, 5> mouse_buttons{};
    float mouse_sensitivity = 0.02f;
    float mouse_dead_zone = 0.15f;
    bool invert_mouse_y = false;
    // Treat the mouse's right button as the right trigger rather than as a
    // button, for titles that shoot with the trigger.
    bool right_button_is_trigger = false;
};

KbmConfig DefaultKbmConfig();

struct KbmState {
    const uint32_t* pressed_keys = nullptr;
    uint32_t pressed_key_count = 0;
    float mouse_delta_x = 0.0f;
    float mouse_delta_y = 0.0f;
    uint32_t mouse_buttons = 0;  // bit 0 left, 1 right, 2 middle, 3 back, 4 forward
};

// Maps a key and mouse snapshot onto a gamepad state. The mouse is a velocity
// style mapping: the right stick follows the pointer delta scaled by
// mouse_sensitivity, so a still mouse leaves the stick centred.
void TranslateKeyboardMouse(const KbmConfig& config, const KbmState& state, GAMEINPUT_GAMEPAD_STATE* out);

// ---------------------------------------------------------------------------
// Host HID gamepad polling
// ---------------------------------------------------------------------------

// True when a supported HID pad is connected and its newest report decoded into
// `out`. `out_vendor_id` / `out_product_id` report which pad answered. When
// `out_raw_report` is non-null it receives the complete input report bytes read
// from the pad, report id byte first. Returns false on hosts without HID support.
bool PollHidPad(
    GAMEINPUT_GAMEPAD_STATE* out,
    uint16_t* out_vendor_id,
    uint16_t* out_product_id,
    std::vector<uint8_t>* out_raw_report = nullptr);

// ---------------------------------------------------------------------------
// HID haptics
//
// The console's rumble state carries four motors: low frequency, high frequency,
// left trigger and right trigger. The XInput path reaches the first two and drops
// the triggers. A DualShock 4 reaches the same two; a DualSense reaches all four,
// with the trigger motors driven by its own output report bytes. Encoding the
// state here keeps rumble on the same contract whichever host pad a title found:
// the same GameInput call, the same request, the pad's own report underneath.
// ---------------------------------------------------------------------------

// Which of the four console motors a pad's output reports can drive.
struct HidHapticsCapability {
    bool low_frequency = false;
    bool high_frequency = false;
    bool left_trigger = false;
    bool right_trigger = false;

    uint32_t mask() const {
        return (low_frequency ? 0x1u : 0u) | (high_frequency ? 0x2u : 0u) |
               (left_trigger ? 0x4u : 0u) | (right_trigger ? 0x8u : 0u);
    }
};

HidHapticsCapability HapticsForPad(HidPadType type);

// The two ways a pad is attached, which change the report that carries a rumble
// update and nothing else.
enum class HidTransport {
    Usb = 0,
    Bluetooth = 1,
};

// Every output report either pad takes fits in this many bytes.
constexpr uint32_t kHidRumbleCapacity = 78;

// Report ids and sizes of the output reports below.
constexpr uint8_t kDs4UsbOutputReportId = 0x05;
constexpr uint8_t kDs4BluetoothOutputReportId = 0x11;
constexpr uint8_t kDualSenseUsbOutputReportId = 0x02;
constexpr uint8_t kDualSenseBluetoothOutputReportId = 0x31;
constexpr uint32_t kDs4UsbReportBytes = 32;
constexpr uint32_t kDs4BluetoothReportBytes = 78;
constexpr uint32_t kDualSenseUsbReportBytes = 48;
constexpr uint32_t kDualSenseBluetoothReportBytes = 78;

// Encodes `params` into the output report `type` accepts over `transport`.
// Returns the report's byte count, or 0 when the pad has no haptics, the report
// does not fit in `capacity`, or `out` is null. The motor byte is the clamped
// value times 255 rounded half up, which is the same scaling the XInput path
// applies to its two motors.
//
// USB (DualShock 4, report 0x05, 32 bytes)
//   [0] report id, [1] flags 0xFF (rumble and LED enabled), [2] flags 0x00,
//   [3] high-frequency (right/weak) motor, [4] low-frequency (left/strong) motor,
//   [5..31] zero.
// Bluetooth (DualShock 4, report 0x11, 78 bytes)
//   [0] report id, [1] flags 0xC0, [2] flags 0x00, then the same two motor bytes
//   at [3] and [4], the rest zero.
// USB (DualSense, report 0x02, 48 bytes)
//   [0] report id, [1] flags 0x03 (rumble and trigger feedback enabled),
//   [2] flags 0x00, [3] high-frequency motor, [4] low-frequency motor,
//   [11..21] right adaptive trigger payload, [22..32] left adaptive trigger
//   payload, the rest zero.
// Bluetooth (DualSense, report 0x31, 78 bytes)
//   [0] report id, [1] sequence tag 0x10, then the USB common block from [1] on
//   shifted by one byte ([2] flags, [3] flags 0x00, [4] high motor, [5] low
//   motor, [12..22] right trigger payload, [23..33] left trigger payload), the
//   rest zero, and a 4-byte little-endian CRC-32 trailer at [74..77] over the
//   0xA2 HID output header byte and bytes [0..73].
//
// A pad without a motor leaves that byte at zero rather than dropping the
// report: a title that sets only the trigger motors still reaches the pad.
uint32_t EncodeHidRumbleReport(
    HidPadType type,
    HidTransport transport,
    const GAMEINPUT_RUMBLE_PARAMS& params,
    uint8_t* out,
    uint32_t capacity);

// Sends the rumble state to the open HID pad, if one is attached, in the report
// form that pad's transport takes (the polling side records which one that is).
// Returns false when no pad is open or the write failed; the state is kept
// either way by the caller.
bool SendHidRumble(const GAMEINPUT_RUMBLE_PARAMS& params);

// True while a HID pad is open, with the pad's ids when asked for.
bool HidPadConnected(uint16_t* out_vendor_id, uint16_t* out_product_id);

// Drops the open device handle and rescans on the next poll. Used by tests and
// by a title that changes its controller.
void ResetHidPad();

}  // namespace blackwall::gameinput
