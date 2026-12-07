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
// `out`. `out_vendor_id` / `out_product_id` report which pad answered. Returns
// false on hosts without HID support.
bool PollHidPad(GAMEINPUT_GAMEPAD_STATE* out, uint16_t* out_vendor_id, uint16_t* out_product_id);

// Drops the open device handle and rescans on the next poll. Used by tests and
// by a title that changes its controller.
void ResetHidPad();

}  // namespace blackwall::gameinput
