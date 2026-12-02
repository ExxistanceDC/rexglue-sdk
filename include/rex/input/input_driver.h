#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <cstddef>
#include <functional>
#include <optional>
#include <vector>

#include <rex/input/device.h>
#include <rex/input/dualsense.h>
#include <rex/input/input.h>
#include <rex/kernel.h>
#include <rex/ui/window.h>

namespace rex::ui {
class Window;
}

namespace rex::input {

class InputSystem;

/// What an app asks a pad to show besides the guest's rumble: a DualSense's trigger effects and
/// light bar. The default is the pad as the driver leaves it: free triggers, and the light bar in
/// the colour of the device's player number (with the player lights below the touchpad to match).
struct PadEffects {
  dualsense::TriggerEffect left_trigger = dualsense::Off();
  dualsense::TriggerEffect right_trigger = dualsense::Off();
  std::optional<dualsense::Rgb> light_bar;  // empty: the player number's colour
  bool operator==(const PadEffects&) const = default;
};

/// The effect types of the guest's force-feedback calls (XInputdFFSetEffect).
enum class WheelEffectType : uint32_t {
  kConstant = 1,
  kSpring = 8,
  kDamper = 9,
  kInertia = 10,
  kFriction = 11,
};

/// One force-feedback effect as the guest describes it, in its own units.
struct WheelEffect {
  uint32_t id = 0;  // the guest's number for the effect
  WheelEffectType type = WheelEffectType::kConstant;
  int32_t gain = 255;                  // 0-255
  int32_t magnitude = 0;               // kConstant: -127-127, positive = towards positive steering
  int32_t coefficient_positive = 0;    // conditions: -127-127
  int32_t coefficient_negative = 0;    //
  int32_t saturation_positive = 255;   // conditions: 0-255
  int32_t saturation_negative = 255;   //
  int32_t dead_band = 0;               // conditions: 0-255
};

class InputDriver {
 public:
  virtual ~InputDriver() = default;

  virtual X_STATUS Setup() = 0;

  /// Devices this driver has open, in its own arrival order. InputSystem
  /// assigns the cross-driver ordinal, so leave DeviceInfo::ordinal at zero.
  virtual void EnumerateDevices(std::vector<DeviceInfo>& out) = 0;

  virtual X_RESULT GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) = 0;
  virtual X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                         X_INPUT_CAPABILITIES* out_caps) = 0;
  virtual X_RESULT SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) = 0;
  virtual X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t flags,
                                      X_INPUT_KEYSTROKE* out_keystroke) = 0;
  /// Shows `effects` on the device. X_ERROR_FUNCTION_FAILED where the device has no such
  /// output (anything but a DualSense the driver reaches directly).
  virtual X_RESULT SetDevicePadEffects(DeviceId /*id*/, const PadEffects& /*effects*/) {
    return X_ERROR_FUNCTION_FAILED;
  }
  /// Runs the trigger motors (an Xbox One / Series pad's) at `left` / `right` (0-65535) for
  /// `duration_ms`, independently of the guest's rumble; each call replaces the previous one and
  /// zeros stop them. X_ERROR_FUNCTION_FAILED where the device, or the way it is connected, has
  /// no trigger motors the driver can reach.
  virtual X_RESULT SetDeviceTriggerRumble(DeviceId /*id*/, uint16_t /*left*/, uint16_t /*right*/,
                                          uint32_t /*duration_ms*/) {
    return X_ERROR_FUNCTION_FAILED;
  }
  /// Creates the wheel's effect `effect.id`, or replaces what it does. Takes effect soon after the
  /// call, off the caller's thread: a wheel's USB write can take milliseconds.
  virtual X_RESULT SetDeviceWheelEffect(DeviceId /*id*/, const WheelEffect& /*effect*/) {
    return X_ERROR_FUNCTION_FAILED;
  }
  virtual X_RESULT StartDeviceWheelEffect(DeviceId /*id*/, uint32_t /*effect_id*/, bool /*start*/) {
    return X_ERROR_FUNCTION_FAILED;
  }
  /// Stops and forgets every effect of the wheel: no force left on it.
  virtual X_RESULT ResetDeviceWheel(DeviceId /*id*/) { return X_ERROR_FUNCTION_FAILED; }

  virtual void OnWindowAvailable(rex::ui::Window* /*window*/) {}

  void set_is_active_callback(std::function<bool()> is_active_callback) {
    is_active_callback_ = is_active_callback;
  }

 protected:
  explicit InputDriver(rex::ui::Window* window, size_t window_z_order)
      : window_(window), window_z_order_(window_z_order) {}

  rex::ui::Window* window() const { return window_; }
  size_t window_z_order() const { return window_z_order_; }

  bool is_active() const { return !is_active_callback_ || is_active_callback_(); }

 private:
  rex::ui::Window* window_;
  size_t window_z_order_;
  std::function<bool()> is_active_callback_ = nullptr;
};

}  // namespace rex::input
