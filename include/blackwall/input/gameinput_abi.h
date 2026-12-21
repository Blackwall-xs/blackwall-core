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
    GAMEINPUT_KIND_ARCADE_STICK = 0x00010000,
    GAMEINPUT_KIND_FLIGHT_STICK = 0x00020000,
    GAMEINPUT_KIND_GAMEPAD = 0x00040000,
    GAMEINPUT_KIND_RACING_WHEEL = 0x00080000,
    GAMEINPUT_KIND_UI_NAVIGATION = 0x01000000,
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

// GameInputMouseButtons, in the public header's bit order.
enum GAMEINPUT_MOUSE_BUTTONS : uint32_t {
    GAMEINPUT_MOUSE_NONE = 0x00000000,
    GAMEINPUT_MOUSE_LEFT = 0x00000001,
    GAMEINPUT_MOUSE_RIGHT = 0x00000002,
    GAMEINPUT_MOUSE_MIDDLE = 0x00000004,
    GAMEINPUT_MOUSE_BUTTON4 = 0x00000008,
    GAMEINPUT_MOUSE_BUTTON5 = 0x00000010,
    GAMEINPUT_MOUSE_WHEEL_TILT_LEFT = 0x00000020,
    GAMEINPUT_MOUSE_WHEEL_TILT_RIGHT = 0x00000040,
};

// GameInputMouseState. The console struct is 40 bytes: the 32-bit button mask,
// four bytes of padding, then the four 64-bit position and wheel fields. The
// padding is named so the layout does not depend on the compiler.
struct GAMEINPUT_MOUSE_STATE {
    uint32_t Buttons;
    uint32_t Reserved;
    int64_t PositionX;
    int64_t PositionY;
    int64_t WheelX;
    int64_t WheelY;
};

struct GAMEINPUT_RUMBLE_PARAMS {
    float LowFrequency;
    float HighFrequency;
    float LeftTrigger;
    float RightTrigger;
};

// The virtual controller exposes these counts from a gamepad reading: six
// axes in GAMEINPUT_GAMEPAD_STATE field order, the fourteen public button
// bits, and one switch (the d-pad hat) as a GameInputSwitchPosition value.
#define GAMEINPUT_CONTROLLER_AXIS_COUNT 6u
#define GAMEINPUT_CONTROLLER_BUTTON_COUNT 14u
#define GAMEINPUT_CONTROLLER_SWITCH_COUNT 1u

// GameInputSystemButtons values, in the public enum order. The virtual gamepad
// carries neither the Guide nor the Share button, so a system button callback
// registers on the callback table and never fires.
enum GAMEINPUT_SYSTEM_BUTTONS : uint32_t {
    GAMEINPUT_SYSTEM_BUTTON_NONE = 0x00000000,
    GAMEINPUT_SYSTEM_BUTTON_GUIDE = 0x00000001,
    GAMEINPUT_SYSTEM_BUTTON_SHARE = 0x00000002,
};

// The callback function shapes the public GameInput.h declares. A reading
// callback receives a borrowed IGameInputReading* valid for the call; a device
// callback receives the device and the status transition; a system button
// callback receives the Guide and Share button masks.
#if defined(_WIN32)
#  define BLACKWALL_GAMEINPUT_CALLBACK __stdcall
#else
#  define BLACKWALL_GAMEINPUT_CALLBACK
#endif

typedef uint64_t GAMEINPUT_CALLBACK_TOKEN;
typedef void (BLACKWALL_GAMEINPUT_CALLBACK* GAMEINPUT_READING_CALLBACK)(
    GAMEINPUT_CALLBACK_TOKEN callback_token, void* context, void* reading, uint8_t has_overrun);
typedef void (BLACKWALL_GAMEINPUT_CALLBACK* GAMEINPUT_DEVICE_CALLBACK)(
    GAMEINPUT_CALLBACK_TOKEN callback_token, void* context, void* device, uint64_t timestamp,
    uint32_t current_status, uint32_t previous_status);
typedef void (BLACKWALL_GAMEINPUT_CALLBACK* GAMEINPUT_SYSTEM_BUTTON_CALLBACK)(
    GAMEINPUT_CALLBACK_TOKEN callback_token, void* context, void* device, uint64_t timestamp,
    uint32_t current_buttons, uint32_t previous_buttons);

// GameInputSwitchPosition values, in the public enum order. The one switch a
// gamepad reading carries is the d-pad hat.
enum GAMEINPUT_SWITCH_POSITION : int32_t {
    GAMEINPUT_SWITCH_CENTER = 0,
    GAMEINPUT_SWITCH_UP = 1,
    GAMEINPUT_SWITCH_UP_RIGHT = 2,
    GAMEINPUT_SWITCH_RIGHT = 3,
    GAMEINPUT_SWITCH_DOWN_RIGHT = 4,
    GAMEINPUT_SWITCH_DOWN = 5,
    GAMEINPUT_SWITCH_DOWN_LEFT = 6,
    GAMEINPUT_SWITCH_LEFT = 7,
    GAMEINPUT_SWITCH_UP_LEFT = 8,
};

// The per-kind state structures the reading getters fill when the reading
// carries that kind. Flight, racing and UI navigation layouts match the public
// GameInput structs; a reading whose input kind does not include the kind
// answers false for its state getter.
struct GAMEINPUT_ARCADE_STICK_STATE {
    uint32_t Buttons;
};

struct GAMEINPUT_FLIGHT_STICK_STATE {
    uint32_t Buttons;
    int32_t HatSwitch;
    float Roll;
    float Pitch;
    float Yaw;
    float Throttle;
};

struct GAMEINPUT_RACING_WHEEL_STATE {
    uint32_t Buttons;
    int32_t PatternShifterGear;
    float Wheel;
    float Throttle;
    float Brake;
    float Clutch;
    float Handbrake;
};

struct GAMEINPUT_UI_NAVIGATION_STATE {
    uint32_t Buttons;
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
// The mouse half of a reading. S_OK and the state for a mouse reading; the
// reading-not-found code for any other reading. A `reading` of zero reads the
// host mouse right now instead of a snapshot.
BLACKWALL_GAMEINPUT_API int32_t GameInputGetMouseState(
    uint64_t game_input,
    uint64_t reading,
    GAMEINPUT_MOUSE_STATE* out_state);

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

// ---------------------------------------------------------------------------
// HID haptics parity
//
// The console's rumble state carries four motors: low frequency, high frequency,
// left trigger and right trigger. GameInputSetRumbleState takes all four whatever
// the host pad is, and the pad underneath decides which of them it can drive:
// the XInput path reaches the two main motors, a DualShock 4 the same two, and a
// DualSense all four. The exports below expose that mapping and the output report
// it becomes, so a test can check the parity without a pad attached.
// ---------------------------------------------------------------------------
enum GAMEINPUT_HID_TRANSPORT : uint32_t {
    GAMEINPUT_HID_TRANSPORT_USB = 0,
    GAMEINPUT_HID_TRANSPORT_BLUETOOTH = 1,
};

// Every output report either HID pad takes fits in this many bytes.
#define GAMEINPUT_HID_RUMBLE_CAPACITY 78u

// Which of the four console motors the pad at (vendor_id, product_id) can drive,
// as a mask of the GAMEINPUT_RUMBLE_MOTOR_* bits.
enum GAMEINPUT_RUMBLE_MOTOR : uint32_t {
    GAMEINPUT_RUMBLE_MOTOR_LOW_FREQUENCY = 0x1,
    GAMEINPUT_RUMBLE_MOTOR_HIGH_FREQUENCY = 0x2,
    GAMEINPUT_RUMBLE_MOTOR_LEFT_TRIGGER = 0x4,
    GAMEINPUT_RUMBLE_MOTOR_RIGHT_TRIGGER = 0x8,
};

// Writes the motor mask of the pad into `out_motor_mask`; S_FALSE for a device
// this shim does not drive (the mask is left at zero).
BLACKWALL_GAMEINPUT_API int32_t GameInputGetHidHaptics(
    uint16_t vendor_id,
    uint16_t product_id,
    uint32_t* out_motor_mask);

// Encodes a rumble state into the output report the pad takes over the given
// transport (a GAMEINPUT_HID_TRANSPORT value), and reports how many bytes it is.
BLACKWALL_GAMEINPUT_API int32_t GameInputEncodeHidRumble(
    uint16_t vendor_id,
    uint16_t product_id,
    uint32_t transport,
    const GAMEINPUT_RUMBLE_PARAMS* params,
    uint8_t* out_report,
    uint32_t capacity,
    uint32_t* out_bytes);

// Sends a rumble state to the attached HID pad, if there is one.
// S_FALSE when no pad is attached or it has no haptics.
BLACKWALL_GAMEINPUT_API int32_t GameInputSetHidRumble(const GAMEINPUT_RUMBLE_PARAMS* params);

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
BLACKWALL_GAMEINPUT_API int32_t GameInputInjectMouseState(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_MOUSE_STATE* state);
// Issue #632: injects one raw HID report as a gamepad reading. The report is
// classified and decoded with the same decoder as GameInputDecodeHidReport; the
// decoded state becomes the reading's gamepad state and the raw bytes are kept
// on the snapshot as [ReportId, Data...], so IGameInputReading::GetRawReport
// answers the same bytes. S_OK when decoded, S_FALSE for an unsupported or
// short report (no reading is created), E_INVALIDARG for a null or oversized
// report (over 4096 bytes).
BLACKWALL_GAMEINPUT_API int32_t GameInputInjectHidReport(
    uint64_t game_input,
    uint64_t device_id,
    const GAMEINPUT_HID_REPORT* report);

}  // extern "C"
