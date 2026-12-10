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

#include <array>
#include <atomic>
#include <bitset>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/input/device_assignment.h>
#include <rex/input/input.h>
#include <rex/input/input_driver.h>
#include <rex/input/state_merge.h>
#include <rex/system/interfaces/input.h>

namespace rex::ui {
class Window;
}

namespace rex::input {

class InputSystem : public system::IInputSystem {
 public:
  explicit InputSystem(rex::ui::Window* window);
  ~InputSystem() override;

  rex::ui::Window* window() const { return window_; }

  X_STATUS Setup() override;
  void Shutdown() override;

  void AddDriver(std::unique_ptr<InputDriver> driver);
  void AttachWindow(rex::ui::Window* window);
  void SetActiveCallback(std::function<bool()> callback);

  /// Replaces any previous assignment. Call before the guest starts polling.
  void SetDeviceAssignment(std::unique_ptr<DeviceAssignment> assignment);

  X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags, X_INPUT_CAPABILITIES* out_caps);
  X_RESULT GetState(uint32_t user_index, X_INPUT_STATE* out_state);
  /// GetState for the emulator's own UI, which reads while the guest is blocked.
  X_RESULT GetStateForUI(uint32_t user_index, X_INPUT_STATE* out_state);
  X_RESULT SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration);
  X_RESULT GetKeystroke(uint32_t user_index, uint32_t flags, X_INPUT_KEYSTROKE* out_keystroke);

  /// While any blocker is held the guest reads a neutral pad. Buttons still
  /// held when the last one drops stay masked until released, so the press
  /// that dismissed the dialog does not also reach the game.
  void AddUIInputBlocker();
  void RemoveUIInputBlocker();

  /// While set, the guest reads only the devices `filter` accepts (an app driving the game
  /// itself with a device of its own): the others read as idle but stay connected, their
  /// keystrokes are dropped, and GetStateForUI still reads them. An empty filter clears it;
  /// buttons held then stay masked until released, as with the UI blockers.
  void SetGuestDeviceFilter(std::function<bool(const DeviceInfo&)> filter);

  /// While set, the A and B buttons of the devices `swap` accepts trade places before anyone reads
  /// them - the guest, its keystrokes and GetStateForUI alike (a Nintendo pad's confirm on its
  /// right-hand button). Asked per device on every read, so it may change its answer at any time;
  /// an empty function clears it.
  void SetFaceButtonSwap(std::function<bool(const DeviceInfo&)> swap);

  /// While set, the guest's buttons pass through `filter` on every GetState: it is given the user
  /// and the buttons the guest would read, and returns the buttons the guest reads instead (an app
  /// holding a button back for a moment, the first of a two-button chord; or keeping one to
  /// itself). Called under the input lock on the guest's reads only, not while a UI blocker is
  /// held, nor for GetStateForUI or keystrokes. An empty function clears it.
  void SetGuestButtonFilter(std::function<uint16_t(uint32_t user_index, uint16_t buttons)> filter);

  /// While set (a title screen that signs in whichever controller presses start, with the one
  /// profile on guest user 0): a button pressed on a pad that does not feed user 0, while user 0's
  /// own pads are idle, makes that pad user 0's (DeviceAssignment::MakeFirstUser), and the guest
  /// reads users 1 and up as idle but connected, their keystrokes dropped - so a pad that presses
  /// along with the one in hand (a virtual copy of it) cannot take the press. GetStateForUI still
  /// reads every user. Cleared, buttons held on users 1 and up stay masked until released.
  void SetFirstUserFollowsPress(bool follow);

  bool GetVibrationEnabled() const;
  void ToggleVibration();

  std::bitset<kMaxGuestUsers> GetConnectedUsers() const { return connected_users_; }
  /// Guest user whose device most recently produced a button press.
  uint32_t GetLastUsedUser() const { return last_used_user_; }

  /// The device that speaks for a guest user: the one that last produced real input, else the
  /// user's first device (as GetState chooses). False when the user has none. The device list is
  /// the one the last query saw; it does not enumerate the drivers again.
  bool ActiveDevice(uint32_t user_index, DeviceInfo* out_info);

  /// A DualSense's trigger effects and light bar (PadEffects); default-constructed effects put the
  /// pad back as the driver leaves it. X_ERROR_FUNCTION_FAILED for a device without them,
  /// X_ERROR_DEVICE_NOT_CONNECTED for one the last query did not see.
  X_RESULT SetPadEffects(DeviceId id, const PadEffects& effects);

  /// The device's trigger motors (InputDriver::SetDeviceTriggerRumble).
  /// X_ERROR_DEVICE_NOT_CONNECTED for a device the last query did not see.
  X_RESULT SetTriggerRumble(DeviceId id, uint16_t left, uint16_t right, uint32_t duration_ms);

  /// The devices the last query saw, by ordinal (synthetic ones included). It does not enumerate
  /// the drivers again.
  std::vector<DeviceInfo> Devices();

  /// A guest user's force-feedback wheel, for the guest's XInputdFF* calls. Each returns
  /// X_ERROR_DEVICE_NOT_CONNECTED when the user has none. GetWheelEffectSlots gives how many
  /// effects it holds; the others pass on to InputDriver's calls of the same name, and a wheel
  /// refusing one is logged, not reported: the guest restarts all its effects on an error.
  X_RESULT GetWheelEffectSlots(uint32_t user_index, uint32_t* out_slots);
  X_RESULT SetWheelEffect(uint32_t user_index, const WheelEffect& effect);
  X_RESULT StartWheelEffect(uint32_t user_index, uint32_t effect_id, bool start);
  X_RESULT ResetWheel(uint32_t user_index);

  /// Testing without a wheel: the guest sees the user's first device as a force-feedback wheel,
  /// and its constant force turns a pad's left or right motor by its sign.
  void SetFakeWheel(bool fake);

 private:
  using JoystickValue = std::pair<uint16_t, uint16_t>;
  /// Re-enumerates every driver and notifies the assignment when the set
  /// changed.
  void RefreshDevices();
  InputDriver* DriverForDevice(DeviceId id);
  const DeviceInfo* DeviceInfoFor(DeviceId id) const;
  /// The device that speaks for a user, preferring the one most recently in
  /// the player's hands.
  DeviceId ChooseDeviceForUser(uint32_t user_index) const;
  /// The user's force-feedback wheel (with SetFakeWheel, the user's first device), else
  /// kInvalid. The guest decides wheel or pad once per connection, so a wheel keeps answering
  /// for its user whatever else was touched last.
  DeviceId WheelForUser(uint32_t user_index) const;
  /// input_wheel_log: one line per call, the per-frame constant force summed up per second.
  void LogWheelEffect(const WheelEffect& effect);

  /// The user's devices merged; with `for_guest` and a guest device filter, the devices it
  /// refuses still count as connected but add nothing.
  X_RESULT MergeState(uint32_t user_index, bool for_guest, X_INPUT_STATE* out_state);
  bool GuestReads(DeviceId id) const;
  void MaskHeldButtons();
  void UpdateConnectedUser(uint32_t user_index, bool connected);
  /// The stick maxima the deadzones scale against, from the user's device.
  void ReadStickRange(uint32_t user_index);
  /// SetFirstUserFollowsPress: hands user 0 to a pad pressed elsewhere.
  void FollowPress();
  /// SetFirstUserFollowsPress: the guest reads this user as idle.
  bool MutedForGuest(uint32_t user_index) const;
  void AdjustDeadzoneLevels(uint32_t user_index, X_INPUT_GAMEPAD* gamepad) const;
  X_INPUT_VIBRATION ModifyVibrationLevel(const X_INPUT_VIBRATION* vibration) const;

  rex::ui::Window* window_ = nullptr;

  std::vector<std::unique_ptr<InputDriver>> drivers_;

  std::unique_ptr<DeviceAssignment> assignment_;
  ActiveDeviceTracker active_devices_;

  // Ordered by ordinal. Ordinals are never recycled, so unplugging pad one
  // does not renumber pad two.
  std::vector<DeviceInfo> devices_;
  std::vector<InputDriver*> device_owners_;

  std::bitset<kMaxGuestUsers> connected_users_;
  uint32_t last_used_user_ = 0;
  // {left, right} stick maxima, scaling the deadzone percentages.
  std::array<std::pair<JoystickValue, JoystickValue>, kMaxGuestUsers> user_max_joystick_value_ = {};

  std::atomic<int> ui_input_blockers_{0};
  std::function<bool(const DeviceInfo&)> guest_device_filter_;  // under mutex_
  std::function<bool(const DeviceInfo&)> face_button_swap_;     // under mutex_
  std::function<uint16_t(uint32_t, uint16_t)> guest_button_filter_;  // under mutex_
  bool SwapsFaceButtons(DeviceId id) const;
  bool first_user_follows_press_ = false;  // under mutex_
  // Masked out per user until the guest sees them released.
  std::array<uint16_t, kMaxGuestUsers> consumed_buttons_ = {};

  // input_wheel_log: the constant force since the last summary line (under mutex_).
  uint64_t wheel_log_ms_ = 0;
  uint32_t wheel_log_updates_ = 0;
  int32_t wheel_log_min_ = 0, wheel_log_max_ = 0, wheel_log_last_ = 0;
  bool fake_wheel_ = false;  // under mutex_

  // The device list is re-enumerated on every query, from the guest's threads and from host UI
  // reading the pads while a dialog is open (the drawing thread): one query at a time.
  std::recursive_mutex mutex_;
};

/// Create a default InputSystem with SDL + MnK + NOP drivers.
/// In tool mode, only the NOP driver is added.
std::unique_ptr<InputSystem> CreateDefaultInputSystem(bool tool_mode);

/// Sets an SDL hint (SDL_SetHint) for the SDL input driver, such as SDL_JOYSTICK_RAWINPUT. The
/// joystick backend hints are read when the driver starts SDL's gamepad subsystem, so set them
/// before the window is attached. An environment variable of the same name wins over it. False
/// when SDL refused it (that environment variable set).
bool SetSdlInputHint(const char* name, const char* value);

}  // namespace rex::input
