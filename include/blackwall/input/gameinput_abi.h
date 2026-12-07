// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_GAMEINPUT)
#    define BLACKWALL_GAMEINPUT_API __declspec(dllexport)
#  else
#    define BLACKWALL_GAMEINPUT_API __declspec(dllimport)
#  endif
#else
#  define BLACKWALL_GAMEINPUT_API __attribute__((visibility("default")))
#endif

extern "C" {

enum GAMEINPUT_KIND : uint32_t {
    GAMEINPUT_KIND_UNKNOWN = 0x00000000,
    GAMEINPUT_KIND_RAW_DEVICE_REPORT = 0x00000001,
    GAMEINPUT_KIND_CONTROLLER_AXIS = 0x00000002,
    GAMEINPUT_KIND_CONTROLLER_BUTTON = 0x00000004,
    GAMEINPUT_KIND_CONTROLLER_SWITCH = 0x00000008,
    GAMEINPUT_KIND_KEYBOARD = 0x00000010,
    GAMEINPUT_KIND_MOUSE = 0x00000020,
    GAMEINPUT_KIND_GAMEPAD = 0x00040000,
};

enum GAMEINPUT_GAMEPAD_BUTTONS : uint32_t {
    GAMEINPUT_GAMEPAD_NONE = 0x00000000,
    GAMEINPUT_GAMEPAD_MENU = 0x00000001,
    GAMEINPUT_GAMEPAD_VIEW = 0x00000002,
    GAMEINPUT_GAMEPAD_A = 0x00000004,
    GAMEINPUT_GAMEPAD_B = 0x00000008,
    GAMEINPUT_GAMEPAD_X = 0x00000010,
    GAMEINPUT_GAMEPAD_Y = 0x00000020,
    GAMEINPUT_GAMEPAD_DPAD_UP = 0x00000040,
    GAMEINPUT_GAMEPAD_DPAD_DOWN = 0x00000080,
    GAMEINPUT_GAMEPAD_DPAD_LEFT = 0x00000100,
    GAMEINPUT_GAMEPAD_DPAD_RIGHT = 0x00000200,
    GAMEINPUT_GAMEPAD_LEFT_SHOULDER = 0x00000400,
    GAMEINPUT_GAMEPAD_RIGHT_SHOULDER = 0x00000800,
    GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK = 0x00001000,
    GAMEINPUT_GAMEPAD_RIGHT_THUMBSTICK = 0x00002000,
};

struct GAMEINPUT_DEVICE_INFO {
    uint64_t DeviceId;
    uint16_t VendorId;
    uint16_t ProductId;
    uint32_t SupportedInput;
    uint32_t SupportedRumbleMotors;
    char DisplayName[64];
};

struct GAMEINPUT_GAMEPAD_STATE {
    uint32_t Buttons;
    float LeftTrigger;
    float RightTrigger;
    float LeftThumbstickX;
    float LeftThumbstickY;
    float RightThumbstickX;
    float RightThumbstickY;
};

struct GAMEINPUT_KEY_STATE {
    uint32_t ScanCode;
    uint32_t CodePoint;
    uint8_t VirtualKey;
    uint8_t IsDeadKey;
    uint16_t Reserved;
};

struct GAMEINPUT_RUMBLE_PARAMS {
    float LowFrequency;
    float HighFrequency;
    float LeftTrigger;
    float RightTrigger;
};

BLACKWALL_GAMEINPUT_API int32_t GameInputCreate(uint64_t* out_game_input);
BLACKWALL_GAMEINPUT_API int32_t GameInputDestroy(uint64_t game_input);
BLACKWALL_GAMEINPUT_API uint64_t GameInputGetCurrentTimestamp(uint64_t game_input);

BLACKWALL_GAMEINPUT_API int32_t GameInputEnumerateDevices(
    uint64_t game_input,
    uint32_t input_kind,
    uint64_t* out_device_ids,
    uint32_t capacity,
    uint32_t* out_count);
BLACKWALL_GAMEINPUT_API int32_t GameInputGetDeviceInfo(
    uint64_t game_input,
    uint64_t device_id,
    GAMEINPUT_DEVICE_INFO* out_info);

BLACKWALL_GAMEINPUT_API int32_t GameInputGetCurrentReading(
    uint64_t game_input,
    uint32_t input_kind,
    uint64_t device_id,
    uint64_t* out_reading);
BLACKWALL_GAMEINPUT_API int32_t GameInputGetNextReading(
    uint64_t game_input,
    uint64_t reference_reading,
    uint32_t input_kind,
    uint64_t device_id,
    uint64_t* out_reading);
BLACKWALL_GAMEINPUT_API int32_t GameInputGetPreviousReading(
    uint64_t game_input,
    uint64_t reference_reading,
    uint32_t input_kind,
    uint64_t device_id,
    uint64_t* out_reading);
BLACKWALL_GAMEINPUT_API uint64_t GameInputGetReadingTimestamp(
    uint64_t game_input,
    uint64_t reading);
BLACKWALL_GAMEINPUT_API int32_t GameInputGetGamepadState(
    uint64_t game_input,
    uint64_t reading,
    GAMEINPUT_GAMEPAD_STATE* out_state);
BLACKWALL_GAMEINPUT_API uint32_t GameInputGetKeyState(
    uint64_t game_input,
    uint64_t reading,
    uint32_t max_keys,
    GAMEINPUT_KEY_STATE* out_keys);

// ---------------------------------------------------------------------------
// Raw HID gamepads and the keyboard + mouse mapper
//
// The XInput path only sees Xbox pads. A PlayStation DualShock 4 or DualSense is
// a plain HID device, so its input reports are decoded here: a report is turned
// into the same 28-byte gamepad state a title reads through GameInput, which
// keeps the guest-facing surface unchanged whatever the host controller is.
// ---------------------------------------------------------------------------
enum GAMEINPUT_HID_DEVICE_TYPE : uint32_t {
    GAMEINPUT_HID_DEVICE_NONE = 0,
    GAMEINPUT_HID_DEVICE_DUALSHOCK4 = 1,
    GAMEINPUT_HID_DEVICE_DUALSENSE = 2,
};

struct GAMEINPUT_HID_REPORT {
    uint16_t VendorId;
    uint16_t ProductId;
    uint8_t ReportId;      // the report id byte that preceded the payload
    uint8_t Reserved[3];
    const uint8_t* Data;   // payload, i.e. the report without its id byte
    uint32_t Length;       // payload bytes
};

struct GAMEINPUT_KBM_BINDING {
    uint32_t VirtualKey;   // Win32 virtual-key code
    uint32_t Button;       // GAMEINPUT_GAMEPAD_BUTTONS bit
};

// A full keyboard + mouse to gamepad map. `Bindings` and `BindingCount` describe
// the digital buttons; the axis keys are the four stick directions and the two
// triggers; the mouse contributes the right stick (velocity style) and its
// buttons. Every VirtualKey of 0 means "unbound".
struct GAMEINPUT_KBM_CONFIG {
    uint32_t Enabled;
    uint32_t BindingCount;
    const GAMEINPUT_KBM_BINDING* Bindings;
    uint32_t LeftStickUp;
    uint32_t LeftStickDown;
    uint32_t LeftStickLeft;
    uint32_t LeftStickRight;
    uint32_t RightStickUp;
    uint32_t RightStickDown;
    uint32_t RightStickLeft;
    uint32_t RightStickRight;
    uint32_t LeftTriggerKey;
    uint32_t RightTriggerKey;
    uint32_t MouseButtons[5];  // left, right, middle, back, forward; 0 = unmapped
    float MouseSensitivity;    // gamepad units per mouse count
    float MouseDeadZone;
    uint32_t InvertMouseY;
    uint32_t RightButtonIsTrigger;
};

struct GAMEINPUT_KEYBOARD_MOUSE_STATE {
    const uint32_t* PressedKeys;  // Win32 virtual-key codes currently down
    uint32_t PressedKeyCount;
    float MouseDeltaX;
    float MouseDeltaY;
    uint32_t MouseButtons;        // bit 0 left, 1 right, 2 middle, 3 back, 4 forward
};

// Device type of a HID (vendor, product) pair, as GAMEINPUT_HID_DEVICE_TYPE.
BLACKWALL_GAMEINPUT_API int32_t GameInputGetHidDeviceType(uint16_t vendor_id, uint16_t product_id);

// Decodes one HID input report into a gamepad state. S_FALSE when the report id
// or length does not belong to the device.
BLACKWALL_GAMEINPUT_API int32_t GameInputDecodeHidReport(
    const GAMEINPUT_HID_REPORT* report,
    GAMEINPUT_GAMEPAD_STATE* out_state);

// Installs or resets (null) the keyboard + mouse map. The bindings are copied.
BLACKWALL_GAMEINPUT_API int32_t GameInputSetKeyboardMouseConfig(
    const GAMEINPUT_KBM_CONFIG* config);
BLACKWALL_GAMEINPUT_API int32_t GameInputResetKeyboardMouseConfig(void);

// Runs the current map over a key and mouse snapshot.
BLACKWALL_GAMEINPUT_API int32_t GameInputTranslateKeyboardMouse(
    const GAMEINPUT_KEYBOARD_MOUSE_STATE* input,
    GAMEINPUT_GAMEPAD_STATE* out_state);

// Enables or disables the host keyboard + mouse mapper at runtime.
BLACKWALL_GAMEINPUT_API int32_t GameInputSetKeyboardMouseEnabled(uint32_t enabled);

BLACKWALL_GAMEINPUT_API int32_t GameInputSetRumbleState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_RUMBLE_PARAMS* params);
BLACKWALL_GAMEINPUT_API int32_t GameInputGetRumbleState(
    uint64_t game_input,
    uint64_t device_id,
    GAMEINPUT_RUMBLE_PARAMS* out_params);

// Synthetic input injection for autonomous testing & headless automation
BLACKWALL_GAMEINPUT_API int32_t GameInputInjectGamepadState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_GAMEPAD_STATE* state);
BLACKWALL_GAMEINPUT_API int32_t GameInputInjectKeyState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_KEY_STATE* keys,
    uint32_t key_count);

}  // extern "C"
