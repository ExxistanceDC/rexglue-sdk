#pragma once
/**
 * @file        rex/input/device.h
 * @brief       Input device identity shared by drivers and device assignment.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <string>

namespace rex::input {

constexpr uint32_t kMaxGuestUsers = 4;

/// Driver-scoped device handle. Never reused within a process run, so a handle
/// that outlives its device resolves to nothing rather than aliasing whichever
/// device took the freed slot.
enum class DeviceId : uint64_t { kInvalid = 0 };

/// What kind of pad a device is, as SDL tells it (SDL_GetGamepadType), so an app can show
/// the buttons of the pad in the player's hands. An Xbox pad on the XInput path reads as
/// kXboxOne whatever its model; the Steam Deck and Steam Controller read as kStandard.
enum class PadType : uint8_t {
  kUnknown = 0,  // no type known: the xinput backend, a synthetic device, an unmapped pad
  kStandard,
  kXbox360,
  kXboxOne,
  kPS3,
  kPS4,
  kPS5,
  kSwitchPro,
  kSwitchJoyConLeft,
  kSwitchJoyConRight,
  kSwitchJoyConPair,
  kGameCube,
};

/// How a device reaches the PC, as far as its driver can tell. SDL reports wired / wireless; a
/// Bluetooth device is recognised by its device path.
enum class Connection : uint8_t {
  kUnknown = 0,
  kWired,
  kWireless,
  kBluetooth,
};

struct DeviceInfo {
  DeviceId id = DeviceId::kInvalid;
  uint32_t ordinal = 0;  // connection order, assigned by InputSystem
  std::string name;
  std::string guid;
  uint8_t subtype = 0x01;  // XINPUT_DEVSUBTYPE_*
  bool synthetic = false;  // keyboard/mouse emulation or the NOP stand-in
  PadType pad_type = PadType::kUnknown;
  uint16_t vendor = 0;   // USB vendor id, 0 when unknown
  uint16_t product = 0;  // USB product id, 0 when unknown
  // The SDL driver's view of the device: the joystick backend that opened it ("XInput",
  // "RawInput", "HIDAPI", "WGI", "GameInput", "Virtual", ...; empty for other drivers), its device
  // path (empty when unknown), the connection, and the motors SDL can drive (its capability
  // properties; trigger_rumble = an Xbox One / Series pad's trigger motors).
  std::string backend;
  std::string path;
  Connection connection = Connection::kUnknown;
  bool rumble = false;
  bool trigger_rumble = false;
  bool force_feedback = false;  // a wheel whose driver takes SetDeviceWheelEffect
};

}  // namespace rex::input
