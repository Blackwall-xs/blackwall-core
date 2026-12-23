// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gameinput_hid.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <hidsdi.h>
#include <setupapi.h>
#endif

namespace blackwall::gameinput {
namespace {

// Report ids of the pads' input reports. A DualShock 4 sends 0x01 over USB and
// 0x11 over Bluetooth, a DualSense 0x01 and 0x31.
constexpr uint8_t kReportDs4Usb = 0x01;
constexpr uint8_t kReportDs4Bluetooth = 0x11;
constexpr uint8_t kReportDsUsb = 0x01;
constexpr uint8_t kReportDsBluetooth = 0x31;

float AxisFromByte(uint8_t value) {
    // 0..255 with 128 at rest, scaled to [-1, 1] the way XInput reports it.
    const float centered = (static_cast<float>(value) - 127.5f) / 127.5f;
    return std::clamp(centered, -1.0f, 1.0f);
}

float TriggerFromByte(uint8_t value) {
    return std::clamp(static_cast<float>(value) / 255.0f, 0.0f, 1.0f);
}

// The low nibble of the hat byte is a clockwise compass position starting at
// "up"; 8 and above mean the d-pad is at rest.
void ApplyHat(uint8_t hat, uint32_t* buttons) {
    switch (hat & 0x0Fu) {
        case 0: *buttons |= GAMEINPUT_GAMEPAD_DPAD_UP; break;
        case 1:
            *buttons |= GAMEINPUT_GAMEPAD_DPAD_UP | GAMEINPUT_GAMEPAD_DPAD_RIGHT;
            break;
        case 2: *buttons |= GAMEINPUT_GAMEPAD_DPAD_RIGHT; break;
        case 3:
            *buttons |= GAMEINPUT_GAMEPAD_DPAD_DOWN | GAMEINPUT_GAMEPAD_DPAD_RIGHT;
            break;
        case 4: *buttons |= GAMEINPUT_GAMEPAD_DPAD_DOWN; break;
        case 5:
            *buttons |= GAMEINPUT_GAMEPAD_DPAD_DOWN | GAMEINPUT_GAMEPAD_DPAD_LEFT;
            break;
        case 6: *buttons |= GAMEINPUT_GAMEPAD_DPAD_LEFT; break;
        case 7:
            *buttons |= GAMEINPUT_GAMEPAD_DPAD_UP | GAMEINPUT_GAMEPAD_DPAD_LEFT;
            break;
        default: break;
    }
}

// Face, shoulder and trigger switches, both pads (bits 0..3 square, cross,
// circle, triangle; 4 L1; 5 R1; 6 L2; 7 R2).
uint32_t FaceAndShoulderButtons(uint8_t face, uint8_t extra, float* left_trigger, float* right_trigger) {
    uint32_t buttons = 0;
    if (face & 0x01u) buttons |= GAMEINPUT_GAMEPAD_X;  // square
    if (face & 0x02u) buttons |= GAMEINPUT_GAMEPAD_A;  // cross
    if (face & 0x04u) buttons |= GAMEINPUT_GAMEPAD_B;  // circle
    if (face & 0x08u) buttons |= GAMEINPUT_GAMEPAD_Y;  // triangle
    if (face & 0x10u) buttons |= GAMEINPUT_GAMEPAD_LEFT_SHOULDER;
    if (face & 0x20u) buttons |= GAMEINPUT_GAMEPAD_RIGHT_SHOULDER;
    if (face & 0x40u) *left_trigger = 1.0f;
    if (face & 0x80u) *right_trigger = 1.0f;
    if (extra & 0x01u) buttons |= GAMEINPUT_GAMEPAD_VIEW;  // create / share
    if (extra & 0x02u) buttons |= GAMEINPUT_GAMEPAD_MENU;  // options
    if (extra & 0x04u) buttons |= GAMEINPUT_GAMEPAD_LEFT_THUMBSTICK;
    if (extra & 0x08u) buttons |= GAMEINPUT_GAMEPAD_RIGHT_THUMBSTICK;
    if (extra & 0x10u) buttons |= GAMEINPUT_GAMEPAD_MENU;  // PS / home button
    return buttons;
}

// DualShock 4 layout, relative to the first payload byte (the sticks).
//   0..3  sticks (LX, LY, RX, RY), 4 buttons, 5 extra, 6 hat,
//   7 L2 analog, 8 R2 analog.
constexpr uint32_t kDs4MinPayload = 9;

// DualSense layout, relative to the first payload byte:
//   0..3  sticks, 4 L2 analog, 5 R2 analog, 6 sequence, 7 buttons,
//   8 extra, 9 hat.
constexpr uint32_t kDsMinPayload = 10;

}  // namespace

HidPadType ClassifyHidPad(uint16_t vendor_id, uint16_t product_id) {
    if (vendor_id != kSonyVendorId) return HidPadType::None;
    switch (product_id) {
        case kDualShock4ProductId:
        case kDualShock4V2ProductId:
            return HidPadType::DualShock4;
        case kDualSenseProductId:
            return HidPadType::DualSense;
        default:
            return HidPadType::None;
    }
}

bool DecodeHidReport(
    HidPadType type,
    uint8_t report_id,
    const uint8_t* payload,
    uint32_t length,
    GAMEINPUT_GAMEPAD_STATE* out) {
    if (type == HidPadType::None || payload == nullptr || out == nullptr) return false;

    uint32_t base = 0;
    if (type == HidPadType::DualShock4) {
        if (report_id == kReportDs4Usb) {
            base = 0;
        } else if (report_id == kReportDs4Bluetooth) {
            // The Bluetooth report carries a two byte header (0xC0, 0x00) before
            // the payload the USB report starts with.
            base = 2;
        } else {
            return false;
        }
        if (length < base + kDs4MinPayload) return false;
        GAMEINPUT_GAMEPAD_STATE state{};
        state.LeftThumbstickX = AxisFromByte(payload[base + 0]);
        state.LeftThumbstickY = -AxisFromByte(payload[base + 1]);
        state.RightThumbstickX = AxisFromByte(payload[base + 2]);
        state.RightThumbstickY = -AxisFromByte(payload[base + 3]);
        state.Buttons = FaceAndShoulderButtons(payload[base + 4], payload[base + 5], &state.LeftTrigger,
                                               &state.RightTrigger);
        ApplyHat(payload[base + 6], &state.Buttons);
        // An analogue trigger value wins over the switch when the pad reports
        // one; a released trigger reads zero.
        if (payload[base + 7] > 0) state.LeftTrigger = TriggerFromByte(payload[base + 7]);
        if (payload[base + 8] > 0) state.RightTrigger = TriggerFromByte(payload[base + 8]);
        *out = state;
        return true;
    }

    if (report_id == kReportDsUsb) {
        base = 0;
    } else if (report_id == kReportDsBluetooth) {
        // One extra header byte in the Bluetooth report.
        base = 1;
    } else {
        return false;
    }
    if (length < base + kDsMinPayload) return false;
    GAMEINPUT_GAMEPAD_STATE state{};
    state.LeftThumbstickX = AxisFromByte(payload[base + 0]);
    state.LeftThumbstickY = -AxisFromByte(payload[base + 1]);
    state.RightThumbstickX = AxisFromByte(payload[base + 2]);
    state.RightThumbstickY = -AxisFromByte(payload[base + 3]);
    state.LeftTrigger = TriggerFromByte(payload[base + 4]);
    state.RightTrigger = TriggerFromByte(payload[base + 5]);
    state.Buttons = FaceAndShoulderButtons(payload[base + 7], payload[base + 8], &state.LeftTrigger,
                                           &state.RightTrigger);
    ApplyHat(payload[base + 9], &state.Buttons);
    *out = state;
    return true;
}

// ---------------------------------------------------------------------------
// HID haptics
// ---------------------------------------------------------------------------

HidHapticsCapability HapticsForPad(HidPadType type) {
    HidHapticsCapability capability;
    switch (type) {
        case HidPadType::DualShock4:
            capability.low_frequency = true;
            capability.high_frequency = true;
            break;
        case HidPadType::DualSense:
            capability.low_frequency = true;
            capability.high_frequency = true;
            capability.left_trigger = true;
            capability.right_trigger = true;
            break;
        case HidPadType::None:
            break;
    }
    return capability;
}

namespace {

// A 0..1 motor value as the byte the pads take, the same scaling the XInput
// path applies: clamped, times 255, rounded half up.
uint8_t MotorByte(float value) {
    const float clamped = std::clamp(value, 0.0f, 1.0f);
    return static_cast<uint8_t>(clamped * 255.0f + 0.5f);
}

// DualSense output report offsets. The USB report 0x02 carries the common block
// from byte 1: valid flags [1..2], motors [3..4], reserved [5..8], mute LED [9],
// power save [10], right adaptive trigger [11..21], left adaptive trigger
// [22..32]. The Bluetooth report 0x31 puts the sequence tag after the report id
// and the same common block one byte later.
constexpr uint32_t kDualSenseUsbRightTriggerOffset = 11;
constexpr uint32_t kDualSenseUsbLeftTriggerOffset = 22;
constexpr uint32_t kDualSenseBluetoothShift = 1;

// One byte of IEEE CRC-32 (reflected polynomial 0xEDB88320).
uint32_t Crc32Update(uint32_t crc, uint8_t byte) {
    crc ^= byte;
    for (int bit = 0; bit < 8; ++bit) {
        crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
    }
    return crc;
}

// The Bluetooth 0x31 output report ends in a 4-byte little-endian CRC-32 over
// the HID output header byte 0xA2 followed by the report bytes before the
// trailer. DualSense hardware drops a Bluetooth output report whose CRC does
// not match.
void AppendDualSenseBluetoothCrc(uint8_t* out, uint32_t report_bytes) {
    const uint32_t crc_offset = report_bytes - 4u;
    uint32_t crc = 0xFFFFFFFFu;
    crc = Crc32Update(crc, 0xA2u);
    for (uint32_t i = 0; i < crc_offset; ++i) crc = Crc32Update(crc, out[i]);
    crc = ~crc;
    out[crc_offset + 0] = static_cast<uint8_t>(crc & 0xFFu);
    out[crc_offset + 1] = static_cast<uint8_t>((crc >> 8) & 0xFFu);
    out[crc_offset + 2] = static_cast<uint8_t>((crc >> 16) & 0xFFu);
    out[crc_offset + 3] = static_cast<uint8_t>((crc >> 24) & 0xFFu);
}

}  // namespace

uint32_t EncodeHidRumbleReport(
    HidPadType type,
    HidTransport transport,
    const GAMEINPUT_RUMBLE_PARAMS& params,
    uint8_t* out,
    uint32_t capacity) {
    if (out == nullptr) return 0;
    const HidHapticsCapability capability = HapticsForPad(type);
    if (!capability.low_frequency && !capability.high_frequency && !capability.left_trigger &&
        !capability.right_trigger) {
        return 0;
    }
    const uint8_t high = capability.high_frequency ? MotorByte(params.HighFrequency) : 0u;
    const uint8_t low = capability.low_frequency ? MotorByte(params.LowFrequency) : 0u;
    const uint8_t right_trigger = capability.right_trigger ? MotorByte(params.RightTrigger) : 0u;
    const uint8_t left_trigger = capability.left_trigger ? MotorByte(params.LeftTrigger) : 0u;

    if (type == HidPadType::DualShock4) {
        const uint32_t bytes =
            transport == HidTransport::Bluetooth ? kDs4BluetoothReportBytes : kDs4UsbReportBytes;
        if (capacity < bytes) return 0;
        std::memset(out, 0, bytes);
        if (transport == HidTransport::Bluetooth) {
            out[0] = kDs4BluetoothOutputReportId;
            out[1] = 0xC0;  // rumble and LED update flags
        } else {
            out[0] = kDs4UsbOutputReportId;
            out[1] = 0xFF;  // every output field enabled
        }
        out[3] = high;
        out[4] = low;
        return bytes;
    }

    // DualSense: the trigger motors ride along with the two rumble motors, in
    // the adaptive trigger blocks of the output report rather than the audio
    // and mute LED bytes.
    if (transport == HidTransport::Bluetooth) {
        const uint32_t bytes = kDualSenseBluetoothReportBytes;
        if (capacity < bytes) return 0;
        std::memset(out, 0, bytes);
        out[0] = kDualSenseBluetoothOutputReportId;
        out[1] = 0x10;  // sequence tag
        // The USB report from its flags byte on, so the flags sit at [2] and the
        // motor bytes at [3] through [6], one byte later than USB throughout.
        out[2] = 0x03;
        out[3] = 0x00;
        out[4] = high;
        out[5] = low;
        out[kDualSenseUsbRightTriggerOffset + kDualSenseBluetoothShift] = right_trigger;
        out[kDualSenseUsbLeftTriggerOffset + kDualSenseBluetoothShift] = left_trigger;
        AppendDualSenseBluetoothCrc(out, bytes);
        return bytes;
    }
    const uint32_t bytes = kDualSenseUsbReportBytes;
    if (capacity < bytes) return 0;
    std::memset(out, 0, bytes);
    out[0] = kDualSenseUsbOutputReportId;
    out[1] = 0x03;  // rumble and trigger feedback enabled
    out[2] = 0x00;
    out[3] = high;
    out[4] = low;
    out[kDualSenseUsbRightTriggerOffset] = right_trigger;
    out[kDualSenseUsbLeftTriggerOffset] = left_trigger;
    return bytes;
}

// ---------------------------------------------------------------------------
// Keyboard + mouse map
// ---------------------------------------------------------------------------

KbmConfig DefaultKbmConfig() {
    KbmConfig config;
    config.enabled = true;
    config.bindings = {
        // Win32 virtual-key codes, hard coded so the default map needs no
        // <windows.h> in a test.
        {0x26u, GAMEINPUT_GAMEPAD_DPAD_UP},
        {0x28u, GAMEINPUT_GAMEPAD_DPAD_DOWN},
        {0x25u, GAMEINPUT_GAMEPAD_DPAD_LEFT},
        {0x27u, GAMEINPUT_GAMEPAD_DPAD_RIGHT},
        {0x0Du, GAMEINPUT_GAMEPAD_A},  // Enter
        {0x20u, GAMEINPUT_GAMEPAD_A},  // Space
        {0x1Bu, GAMEINPUT_GAMEPAD_B},  // Escape
        {0x08u, GAMEINPUT_GAMEPAD_B},  // Backspace
        {'X', GAMEINPUT_GAMEPAD_X},
        {'Y', GAMEINPUT_GAMEPAD_Y},
        {'Q', GAMEINPUT_GAMEPAD_LEFT_SHOULDER},
        {'E', GAMEINPUT_GAMEPAD_RIGHT_SHOULDER},
        {0x09u, GAMEINPUT_GAMEPAD_VIEW},  // Tab
        {'P', GAMEINPUT_GAMEPAD_MENU},
    };
    config.left_stick_up = 'W';
    config.left_stick_down = 'S';
    config.left_stick_left = 'A';
    config.left_stick_right = 'D';
    config.right_stick_up = 'I';
    config.right_stick_down = 'K';
    config.right_stick_left = 'J';
    config.right_stick_right = 'L';
    config.left_trigger = '1';
    config.right_trigger = '3';
    config.mouse_buttons = {0u, 0u, GAMEINPUT_GAMEPAD_RIGHT_THUMBSTICK, 0u, 0u};
    config.mouse_sensitivity = 0.02f;
    config.mouse_dead_zone = 0.15f;
    config.invert_mouse_y = false;
    config.right_button_is_trigger = true;
    return config;
}

namespace {

uint32_t KeyIndex(uint32_t virtual_key) {
    return virtual_key < 256u ? virtual_key : 256u;
}

bool InSnapshot(const std::array<bool, 257>& pressed, uint32_t virtual_key) {
    if (virtual_key == 0) return false;
    return pressed[KeyIndex(virtual_key)];
}

std::array<bool, 257> BuildSnapshot(const KbmState& state) {
    std::array<bool, 257> pressed{};
    if (state.pressed_keys == nullptr) return pressed;
    for (uint32_t i = 0; i < state.pressed_key_count; ++i) {
        pressed[KeyIndex(state.pressed_keys[i])] = true;
    }
    return pressed;
}

}  // namespace

void TranslateKeyboardMouse(const KbmConfig& config, const KbmState& state, GAMEINPUT_GAMEPAD_STATE* out) {
    if (out == nullptr) return;
    if (!config.enabled) {
        *out = GAMEINPUT_GAMEPAD_STATE{};
        return;
    }
    const std::array<bool, 257> pressed = BuildSnapshot(state);
    GAMEINPUT_GAMEPAD_STATE result{};

    for (const auto& binding : config.bindings) {
        if (InSnapshot(pressed, binding.virtual_key)) result.Buttons |= binding.button;
    }

    const auto axis = [&](uint32_t negative, uint32_t positive) {
        return (InSnapshot(pressed, positive) ? 1.0f : 0.0f) - (InSnapshot(pressed, negative) ? 1.0f : 0.0f);
    };
    const float left_x = axis(config.left_stick_left, config.left_stick_right);
    const float left_y = axis(config.left_stick_down, config.left_stick_up);
    const float right_x = axis(config.right_stick_left, config.right_stick_right);
    const float right_y = axis(config.right_stick_down, config.right_stick_up);
    if (left_x != 0.0f || left_y != 0.0f) {
        // A diagonal WASD pair is two unit axes at once; scaling a magnitude
        // above one puts the vector on the unit circle instead of at sqrt(2).
        const float magnitude = std::sqrt(left_x * left_x + left_y * left_y);
        const float scale = magnitude > 1.0f ? 1.0f / magnitude : 1.0f;
        result.LeftThumbstickX = left_x * scale;
        result.LeftThumbstickY = left_y * scale;
    }
    if (right_x != 0.0f) result.RightThumbstickX = right_x;
    if (right_y != 0.0f) result.RightThumbstickY = right_y;
    if (InSnapshot(pressed, config.left_trigger)) result.LeftTrigger = 1.0f;
    if (InSnapshot(pressed, config.right_trigger)) result.RightTrigger = 1.0f;

    // The pointer is a velocity control: the right stick follows the delta, so
    // the value is already in gamepad units.
    const bool left_mouse = (state.mouse_buttons & 0x1u) != 0;
    const bool right_mouse = (state.mouse_buttons & 0x2u) != 0;
    const bool middle_mouse = (state.mouse_buttons & 0x4u) != 0;
    const bool back_mouse = (state.mouse_buttons & 0x8u) != 0;
    const bool forward_mouse = (state.mouse_buttons & 0x10u) != 0;
    const bool mouse_bits[5] = {left_mouse, right_mouse, middle_mouse, back_mouse, forward_mouse};
    for (size_t i = 0; i < config.mouse_buttons.size() && i < 5; ++i) {
        if (mouse_bits[i] && config.mouse_buttons[i] != 0) result.Buttons |= config.mouse_buttons[i];
    }
    if (left_mouse) result.RightTrigger = 1.0f;
    if (right_mouse) {
        if (config.right_button_is_trigger) {
            result.LeftTrigger = 1.0f;
        } else {
            result.Buttons |= GAMEINPUT_GAMEPAD_B;
        }
    }

    const float sensitivity = config.mouse_sensitivity > 0.0f ? config.mouse_sensitivity : 0.0f;
    float look_x = state.mouse_delta_x * sensitivity;
    float look_y = state.mouse_delta_y * sensitivity;
    if (config.invert_mouse_y) look_y = -look_y;
    // Screen coordinates grow downward; the gamepad's Y axis grows upward.
    look_y = -look_y;
    const float dead_zone = std::max(0.0f, config.mouse_dead_zone);
    if (std::fabs(look_x) < dead_zone) look_x = 0.0f;
    if (std::fabs(look_y) < dead_zone) look_y = 0.0f;
    if (look_x != 0.0f) result.RightThumbstickX = std::clamp(look_x, -1.0f, 1.0f);
    if (look_y != 0.0f) result.RightThumbstickY = std::clamp(look_y, -1.0f, 1.0f);

    *out = result;
}

// ---------------------------------------------------------------------------
// Host HID polling
// ---------------------------------------------------------------------------

#if defined(_WIN32)

namespace {

// One open hidraw device. The device is opened for overlapped reads so a poll
// never blocks the guest's frame.
struct HidPad {
    HANDLE handle = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;
    HidPadType type = HidPadType::None;
    uint16_t vendor_id = 0;
    uint16_t product_id = 0;
    // How the pad is attached, learned from the report id of its input reports:
    // the Bluetooth ids are the ones with a header byte in front of the payload.
    HidTransport transport = HidTransport::Usb;
    ULONG report_bytes = 64;
    std::vector<uint8_t> buffer;
    OVERLAPPED overlapped{};
    bool read_pending = false;

    void Close() {
        if (handle != INVALID_HANDLE_VALUE) {
            if (read_pending) {
                CancelIoEx(handle, &overlapped);
                DWORD ignored = 0;
                GetOverlappedResult(handle, &overlapped, &ignored, TRUE);
            }
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
        if (event) {
            CloseHandle(event);
            event = nullptr;
        }
        read_pending = false;
        buffer.clear();
        type = HidPadType::None;
        transport = HidTransport::Usb;
        vendor_id = 0;
        product_id = 0;
    }
};

// Extracts VID_1234/PID_5678 from a device interface path such as
// \\?\HID#VID_054C&PID_0CE6#...
uint16_t PathId(const wchar_t* path, const wchar_t* tag) {
    if (!path) return 0;
    const wchar_t* found = wcsstr(path, tag);
    if (!found) return 0;
    uint16_t value = 0;
    for (int i = 0; i < 4; ++i) {
        const wchar_t c = found[4 + i];
        int digit = -1;
        if (c >= L'0' && c <= L'9') {
            digit = c - L'0';
        } else if (c >= L'A' && c <= L'F') {
            digit = c - L'A' + 10;
        } else if (c >= L'a' && c <= L'f') {
            digit = c - L'a' + 10;
        }
        if (digit < 0) return 0;
        value = static_cast<uint16_t>((value << 4) | static_cast<uint16_t>(digit));
    }
    return value;
}

bool OpenFirstSupported(HidPad& pad) {
    GUID hid_guid{};
    HidD_GetHidGuid(&hid_guid);
    HDEVINFO devices = SetupDiGetClassDevsW(&hid_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE) return false;
    bool opened = false;
    for (DWORD index = 0; !opened; ++index) {
        SP_DEVICE_INTERFACE_DATA interface_data{};
        interface_data.cbSize = sizeof(interface_data);
        if (!SetupDiEnumDeviceInterfaces(devices, nullptr, &hid_guid, index, &interface_data)) break;
        DWORD required = 0;
        SetupDiGetDeviceInterfaceDetailW(devices, &interface_data, nullptr, 0, &required, nullptr);
        if (required == 0) continue;
        std::vector<uint8_t> storage(required);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(storage.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devices, &interface_data, detail, required, &required, nullptr)) continue;

        const uint16_t vendor = PathId(detail->DevicePath, L"VID_");
        const uint16_t product = PathId(detail->DevicePath, L"PID_");
        const HidPadType type = ClassifyHidPad(vendor, product);
        if (type == HidPadType::None) continue;

        HANDLE handle = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OVERLAPPED, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            handle = CreateFileW(detail->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        }
        if (handle == INVALID_HANDLE_VALUE) continue;

        PHIDP_PREPARSED_DATA preparsed = nullptr;
        HIDP_CAPS caps{};
        ULONG report_bytes = 64;
        if (HidD_GetPreparsedData(handle, &preparsed) && preparsed != nullptr) {
            if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS && caps.InputReportByteLength > 0) {
                report_bytes = caps.InputReportByteLength;
            }
            HidD_FreePreparsedData(preparsed);
        }

        pad.Close();
        pad.handle = handle;
        pad.type = type;
        pad.vendor_id = vendor;
        pad.product_id = product;
        pad.report_bytes = std::min<ULONG>(report_bytes, 4096);
        pad.buffer.assign(pad.report_bytes, 0);
        pad.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (pad.event == nullptr) {
            pad.Close();
            continue;
        }
        opened = true;
    }
    SetupDiDestroyDeviceInfoList(devices);
    return opened;
}

}  // namespace

namespace {

std::mutex& HidMutex() {
    static std::mutex mu;
    return mu;
}

HidPad& HidDevice() {
    static HidPad pad;
    return pad;
}

ULONGLONG& NextScanTick() {
    static ULONGLONG next = 0;
    return next;
}

// Writes one output report. The handle is opened for overlapped I/O, so the
// write needs its own event and a bounded wait: a rumble update must never stall
// a frame when the pad has stopped answering.
bool WritePadReport(HidPad& pad, const uint8_t* data, uint32_t bytes) {
    if (pad.handle == INVALID_HANDLE_VALUE || data == nullptr || bytes == 0) return false;
    OVERLAPPED write{};
    write.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (write.hEvent == nullptr) return false;
    DWORD written = 0;
    bool ok = WriteFile(pad.handle, data, bytes, &written, &write) != FALSE;
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        ok = WaitForSingleObject(write.hEvent, 100) == WAIT_OBJECT_0 &&
             GetOverlappedResult(pad.handle, &write, &written, FALSE) != FALSE;
    }
    CloseHandle(write.hEvent);
    return ok && written == bytes;
}

// Learns the transport from the input report id: 0x11 and 0x31 are the pads'
// Bluetooth ids, everything else is USB.
HidTransport TransportFromReportId(uint8_t report_id) {
    return report_id == kReportDs4Bluetooth || report_id == kReportDsBluetooth ? HidTransport::Bluetooth
                                                                              : HidTransport::Usb;
}

// Reads one pending report without blocking. Returns false when no report is
// ready, and closes the device when the pad has gone away.
void KeepRawReport(HidPad& pad, DWORD bytes, std::vector<uint8_t>* out_raw_report) {
    if (!out_raw_report) return;
    const DWORD kept = std::min<DWORD>(bytes, static_cast<DWORD>(pad.buffer.size()));
    out_raw_report->assign(pad.buffer.begin(), pad.buffer.begin() + kept);
}

bool ReadPadReport(HidPad& pad, GAMEINPUT_GAMEPAD_STATE* out, std::vector<uint8_t>* out_raw_report) {
    if (pad.handle == INVALID_HANDLE_VALUE) return false;
    if (!pad.read_pending) {
        std::memset(&pad.overlapped, 0, sizeof(pad.overlapped));
        pad.overlapped.hEvent = pad.event;
        ResetEvent(pad.event);
        DWORD read = 0;
        if (ReadFile(pad.handle, pad.buffer.data(), static_cast<DWORD>(pad.buffer.size()), &read,
                     &pad.overlapped)) {
            pad.read_pending = false;
            if (read == 0) return false;
            const bool ok = DecodeHidReport(pad.type, pad.buffer[0], pad.buffer.data() + 1, read - 1, out);
            if (ok) KeepRawReport(pad, read, out_raw_report);
            return ok;
        }
        if (GetLastError() != ERROR_IO_PENDING) {
            pad.Close();
            return false;
        }
        pad.read_pending = true;
    }
    if (WaitForSingleObject(pad.event, 0) != WAIT_OBJECT_0) return false;
    DWORD transferred = 0;
    if (!GetOverlappedResult(pad.handle, &pad.overlapped, &transferred, FALSE)) {
        pad.read_pending = false;
        if (GetLastError() == ERROR_OPERATION_ABORTED) return false;
        pad.Close();
        return false;
    }
    pad.read_pending = false;
    if (transferred == 0) return false;
    const bool ok = DecodeHidReport(pad.type, pad.buffer[0], pad.buffer.data() + 1, transferred - 1, out);
    if (ok) KeepRawReport(pad, transferred, out_raw_report);
    return ok;
}

}  // namespace

bool PollHidPad(
    GAMEINPUT_GAMEPAD_STATE* out, uint16_t* out_vendor_id, uint16_t* out_product_id,
    std::vector<uint8_t>* out_raw_report) {
    if (out == nullptr) return false;
    std::lock_guard<std::mutex> lk(HidMutex());
    HidPad& pad = HidDevice();
    if (pad.handle == INVALID_HANDLE_VALUE) {
        const ULONGLONG now = GetTickCount64();
        if (now < NextScanTick()) return false;
        // Scanning enumerates every HID interface, which is not cheap: retry
        // once a second at most while no pad is attached.
        NextScanTick() = now + 1000;
        if (!OpenFirstSupported(pad)) return false;
    }
    GAMEINPUT_GAMEPAD_STATE state{};
    if (!ReadPadReport(pad, &state, out_raw_report)) return false;
    pad.transport = TransportFromReportId(pad.buffer.empty() ? 0u : pad.buffer[0]);
    *out = state;
    if (out_vendor_id) *out_vendor_id = pad.vendor_id;
    if (out_product_id) *out_product_id = pad.product_id;
    return true;
}

bool SendHidRumble(const GAMEINPUT_RUMBLE_PARAMS& params) {
    std::lock_guard<std::mutex> lk(HidMutex());
    HidPad& pad = HidDevice();
    if (pad.handle == INVALID_HANDLE_VALUE || pad.type == HidPadType::None) return false;
    uint8_t report[kHidRumbleCapacity]{};
    const uint32_t bytes = EncodeHidRumbleReport(pad.type, pad.transport, params, report, sizeof(report));
    if (bytes == 0) return false;
    return WritePadReport(pad, report, bytes);
}

bool HidPadConnected(uint16_t* out_vendor_id, uint16_t* out_product_id) {
    std::lock_guard<std::mutex> lk(HidMutex());
    const HidPad& pad = HidDevice();
    if (pad.handle == INVALID_HANDLE_VALUE) return false;
    if (out_vendor_id) *out_vendor_id = pad.vendor_id;
    if (out_product_id) *out_product_id = pad.product_id;
    return true;
}

void ResetHidPad() {
    std::lock_guard<std::mutex> lk(HidMutex());
    HidDevice().Close();
    NextScanTick() = 0;
}

#else

bool PollHidPad(
    GAMEINPUT_GAMEPAD_STATE* out, uint16_t* out_vendor_id, uint16_t* out_product_id,
    std::vector<uint8_t>* out_raw_report) {
    (void)out;
    (void)out_vendor_id;
    (void)out_product_id;
    (void)out_raw_report;
    return false;
}

bool SendHidRumble(const GAMEINPUT_RUMBLE_PARAMS& params) {
    (void)params;
    return false;
}

bool HidPadConnected(uint16_t* out_vendor_id, uint16_t* out_product_id) {
    (void)out_vendor_id;
    (void)out_product_id;
    return false;
}

void ResetHidPad() {}

#endif

}  // namespace blackwall::gameinput
