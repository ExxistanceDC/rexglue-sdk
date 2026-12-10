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

#include <algorithm>
#include <cmath>
#include <cstring>

#include <rex/chrono/clock.h>
#include <rex/dbg.h>
#include <rex/input/device_assignment.h>
#include <rex/input/flags.h>
#include <rex/input/input_driver.h>
#include <rex/input/input_system.h>
#include <rex/input/mnk/mnk_input_driver.h>
#include <rex/input/nop/nop_input_driver.h>
#include <rex/input/sdl/sdl_input_driver.h>
#include <rex/input/state_merge.h>
#include <rex/input/xinput/xinput_input_driver.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/virtual_key.h>

REXCVAR_DEFINE_STRING(input_backend, "sdl", "Input", "Input backend: sdl, xinput")
    .allowed({"sdl", "xinput"});

REXCVAR_DEFINE_BOOL(guide_button, false, "Input", "Enable guide button pass-through");

REXCVAR_DEFINE_BOOL(vibration, true, "Input", "Enable controller vibration");

REXCVAR_DEFINE_BOOL(input_wheel_log, false, "Input",
                    "Log a wheel's axes and buttons as they change and the guest's force-feedback "
                    "calls");

REXCVAR_DEFINE_DOUBLE(left_stick_deadzone_percentage, 0.0, "Input",
                      "Deadzone applied to the left stick, as a fraction of its range")
    .range(0.0, 1.0);
REXCVAR_DEFINE_DOUBLE(right_stick_deadzone_percentage, 0.0, "Input",
                      "Deadzone applied to the right stick, as a fraction of its range")
    .range(0.0, 1.0);
namespace rex::input {

namespace {

// Synthetic devices are parked past every physical ordinal so they cannot push
// a real pad off guest user 0. SlotAssignment routes them by their synthetic
// flag and never reads this value.
constexpr uint32_t kSyntheticOrdinal = UINT32_MAX;

// XN_SYS_INPUTDEVICESCHANGED
constexpr uint32_t kXNotificationSystemInputDevicesChanged = 0x00000012;

// What the guest asks of a wheel before it starts its force feedback (sub_828CE838: at least 5).
constexpr uint32_t kWheelEffectSlots = 8;

}  // namespace

InputSystem::InputSystem(rex::ui::Window* window) : window_(window) {}

InputSystem::~InputSystem() = default;

X_STATUS InputSystem::Setup() {
  return X_STATUS_SUCCESS;
}

void InputSystem::Shutdown() {
  // device_owners_ holds raw driver pointers.
  devices_.clear();
  device_owners_.clear();
  drivers_.clear();
}

void InputSystem::AddDriver(std::unique_ptr<InputDriver> driver) {
  drivers_.push_back(std::move(driver));
}

void InputSystem::AttachWindow(rex::ui::Window* window) {
  window_ = window;
  for (auto& driver : drivers_) {
    driver->OnWindowAvailable(window);
  }
}

void InputSystem::SetActiveCallback(std::function<bool()> callback) {
  for (auto& driver : drivers_) {
    driver->set_is_active_callback(callback);
  }
}

void InputSystem::SetDeviceAssignment(std::unique_ptr<DeviceAssignment> assignment) {
  assignment_ = std::move(assignment);
  if (assignment_) {
    assignment_->OnDevicesChanged(devices_);
  }
}

void InputSystem::RefreshDevices() {
  std::vector<DeviceInfo> seen;
  std::vector<InputDriver*> owners;
  std::vector<DeviceInfo> enumerated;
  for (auto& driver : drivers_) {
    enumerated.clear();
    driver->EnumerateDevices(enumerated);
    for (auto& info : enumerated) {
      seen.push_back(info);
      owners.push_back(driver.get());
    }
  }

  // Carry forward ordinals already handed out, so a device keeps its guest user
  // when another pad is unplugged.
  bool changed = seen.size() != devices_.size();
  std::vector<bool> fresh(seen.size(), false);
  for (size_t i = 0; i < seen.size(); i++) {
    auto existing = std::find_if(devices_.begin(), devices_.end(),
                                 [&](const DeviceInfo& d) { return d.id == seen[i].id; });
    if (existing != devices_.end()) {
      seen[i].ordinal = existing->ordinal;
      continue;
    }
    fresh[i] = true;
    changed = true;
  }

  // Runs after the carry-forward pass so a new device cannot take an ordinal a
  // live one is still holding. Lowest free rather than a growing counter,
  // because a reconnected pad arrives as a new device and would otherwise walk
  // off the end of the guest users.
  for (size_t i = 0; i < seen.size(); i++) {
    if (!fresh[i]) {
      continue;
    }
    // Only physical devices consume an ordinal, so the first pad to connect is
    // guest user 0 however many synthetic devices enumerated ahead of it.
    if (seen[i].synthetic) {
      seen[i].ordinal = kSyntheticOrdinal;
      fresh[i] = false;
      continue;
    }
    auto taken = [&](uint32_t candidate) {
      for (size_t j = 0; j < seen.size(); j++) {
        if (!fresh[j] && !seen[j].synthetic && seen[j].ordinal == candidate) {
          return true;
        }
      }
      return false;
    };
    uint32_t ordinal = 0;
    while (taken(ordinal)) {
      ordinal++;
    }
    seen[i].ordinal = ordinal;
    fresh[i] = false;
  }

  for (const auto& old : devices_) {
    if (std::none_of(seen.begin(), seen.end(),
                     [&](const DeviceInfo& d) { return d.id == old.id; })) {
      active_devices_.Forget(old.id);
      changed = true;
    }
  }

  std::vector<size_t> order(seen.size());
  for (size_t i = 0; i < order.size(); i++) {
    order[i] = i;
  }
  // Stable: synthetic devices share one ordinal, and their relative order
  // decides which answers GetCapabilities when no pad is attached.
  std::stable_sort(order.begin(), order.end(),
                   [&](size_t a, size_t b) { return seen[a].ordinal < seen[b].ordinal; });

  devices_.clear();
  device_owners_.clear();
  for (size_t i : order) {
    devices_.push_back(seen[i]);
    device_owners_.push_back(owners[i]);
  }

  if (changed && assignment_) {
    assignment_->OnDevicesChanged(devices_);
  }
}

InputDriver* InputSystem::DriverForDevice(DeviceId id) {
  for (size_t i = 0; i < devices_.size(); i++) {
    if (devices_[i].id == id) {
      return device_owners_[i];
    }
  }
  return nullptr;
}

const DeviceInfo* InputSystem::DeviceInfoFor(DeviceId id) const {
  for (const auto& device : devices_) {
    if (device.id == id) {
      return &device;
    }
  }
  return nullptr;
}

DeviceId InputSystem::ChooseDeviceForUser(uint32_t user_index) const {
  if (!assignment_) {
    return DeviceId::kInvalid;
  }
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);
  if (ids.empty()) {
    return DeviceId::kInvalid;
  }
  // Prefer the pad in hand, so button glyphs follow it rather than whichever
  // device enumerated first.
  DeviceId chosen = active_devices_.Active(user_index);
  if (std::find(ids.begin(), ids.end(), chosen) == ids.end()) {
    chosen = ids.front();
  }
  return chosen;
}

bool InputSystem::ActiveDevice(uint32_t user_index, DeviceInfo* out_info) {
  std::lock_guard lock(mutex_);
  const DeviceId id = ChooseDeviceForUser(user_index);
  const DeviceInfo* info = id == DeviceId::kInvalid ? nullptr : DeviceInfoFor(id);
  if (!info) {
    return false;
  }
  if (out_info) {
    *out_info = *info;
  }
  return true;
}

X_RESULT InputSystem::SetPadEffects(DeviceId id, const PadEffects& effects) {
  std::lock_guard lock(mutex_);
  auto* driver = DriverForDevice(id);
  return driver ? driver->SetDevicePadEffects(id, effects) : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::SetTriggerRumble(DeviceId id, uint16_t left, uint16_t right,
                                       uint32_t duration_ms) {
  std::lock_guard lock(mutex_);
  auto* driver = DriverForDevice(id);
  return driver ? driver->SetDeviceTriggerRumble(id, left, right, duration_ms)
                : X_ERROR_DEVICE_NOT_CONNECTED;
}

std::vector<DeviceInfo> InputSystem::Devices() {
  std::lock_guard lock(mutex_);
  return devices_;
}

X_RESULT InputSystem::GetCapabilities(uint32_t user_index, uint32_t flags,
                                      X_INPUT_CAPABILITIES* out_caps) {
  SCOPE_profile_cpu_f("hid");
  std::lock_guard lock(mutex_);
  if (!out_caps || !assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  const DeviceId wheel = WheelForUser(user_index);
  DeviceId chosen = wheel != DeviceId::kInvalid ? wheel : ChooseDeviceForUser(user_index);
  auto* driver = DriverForDevice(chosen);
  if (!driver) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  const X_RESULT result = driver->GetDeviceCapabilities(chosen, flags, out_caps);
  if (result == X_ERROR_SUCCESS && wheel != DeviceId::kInvalid && fake_wheel_) {
    out_caps->sub_type = XINPUT_DEVSUBTYPE_WHEEL;
    out_caps->flags = static_cast<uint16_t>(out_caps->flags | X_INPUT_CAPS_FFB_SUPPORTED);
    out_caps->gamepad.thumb_lx = 900;
    out_caps->gamepad.thumb_rx = 0;
  }
  return result;
}

DeviceId InputSystem::WheelForUser(uint32_t user_index) const {
  if (!assignment_) {
    return DeviceId::kInvalid;
  }
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);
  for (DeviceId id : ids) {
    const DeviceInfo* info = DeviceInfoFor(id);
    if (info && (info->force_feedback || fake_wheel_)) {
      return id;
    }
  }
  return DeviceId::kInvalid;
}

void InputSystem::SetFakeWheel(bool fake) {
  std::lock_guard lock(mutex_);
  fake_wheel_ = fake;
}

X_RESULT InputSystem::GetWheelEffectSlots(uint32_t user_index, uint32_t* out_slots) {
  std::lock_guard lock(mutex_);
  if (WheelForUser(user_index) == DeviceId::kInvalid) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  *out_slots = kWheelEffectSlots;
  if (REXCVAR_GET(input_wheel_log)) {
    REXLOG_INFO("[wheel] GetDeviceInfo: {} effect slots", kWheelEffectSlots);
  }
  return X_ERROR_SUCCESS;
}

void InputSystem::LogWheelEffect(const WheelEffect& effect) {
  if (effect.type != WheelEffectType::kConstant) {
    REXLOG_INFO(
        "[wheel] effect {}: type {}, gain {}, coefficient {} / {}, saturation {} / {}, dead band {}",
        effect.id, static_cast<uint32_t>(effect.type), effect.gain, effect.coefficient_positive,
        effect.coefficient_negative, effect.saturation_positive, effect.saturation_negative,
        effect.dead_band);
    return;
  }
  if (wheel_log_updates_ == 0) {
    wheel_log_min_ = wheel_log_max_ = effect.magnitude;
  }
  wheel_log_updates_++;
  wheel_log_min_ = std::min(wheel_log_min_, effect.magnitude);
  wheel_log_max_ = std::max(wheel_log_max_, effect.magnitude);
  wheel_log_last_ = effect.magnitude;
  const uint64_t now = rex::chrono::Clock::QueryHostUptimeMillis();
  if (now - wheel_log_ms_ >= 1000) {
    REXLOG_INFO("[wheel] constant force {}: gain {}, {} updates, {} to {}, last {}", effect.id,
                effect.gain, wheel_log_updates_, wheel_log_min_, wheel_log_max_, wheel_log_last_);
    wheel_log_ms_ = now;
    wheel_log_updates_ = 0;
  }
}

X_RESULT InputSystem::SetWheelEffect(uint32_t user_index, const WheelEffect& effect) {
  std::lock_guard lock(mutex_);
  const DeviceId wheel = WheelForUser(user_index);
  auto* driver = DriverForDevice(wheel);
  if (!driver) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (REXCVAR_GET(input_wheel_log)) {
    LogWheelEffect(effect);
  }
  if (fake_wheel_) {
    if (effect.type == WheelEffectType::kConstant && GetVibrationEnabled()) {
      const auto motor = static_cast<uint16_t>(std::min(std::abs(effect.magnitude), 127) * 516);
      X_INPUT_VIBRATION vibration = {};
      vibration.left_motor_speed = static_cast<uint16_t>(effect.magnitude < 0 ? motor : 0);
      vibration.right_motor_speed = static_cast<uint16_t>(effect.magnitude > 0 ? motor : 0);
      driver->SetDeviceVibration(wheel, &vibration);
    }
    return X_ERROR_SUCCESS;
  }
  const X_RESULT result = driver->SetDeviceWheelEffect(wheel, effect);
  if (result != X_ERROR_SUCCESS) {
    REXLOG_WARN("Wheel: effect {} refused ({:08X}).", effect.id, result);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::StartWheelEffect(uint32_t user_index, uint32_t effect_id, bool start) {
  std::lock_guard lock(mutex_);
  const DeviceId wheel = WheelForUser(user_index);
  auto* driver = DriverForDevice(wheel);
  if (!driver) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (REXCVAR_GET(input_wheel_log)) {
    REXLOG_INFO("[wheel] effect {} {}", effect_id, start ? "started" : "stopped");
  }
  if (!fake_wheel_) {
    driver->StartDeviceWheelEffect(wheel, effect_id, start);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::ResetWheel(uint32_t user_index) {
  std::lock_guard lock(mutex_);
  const DeviceId wheel = WheelForUser(user_index);
  auto* driver = DriverForDevice(wheel);
  if (!driver) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (REXCVAR_GET(input_wheel_log)) {
    REXLOG_INFO("[wheel] reset");
  }
  if (fake_wheel_) {
    X_INPUT_VIBRATION silence = {};
    driver->SetDeviceVibration(wheel, &silence);
  } else {
    driver->ResetDeviceWheel(wheel);
  }
  return X_ERROR_SUCCESS;
}

void InputSystem::UpdateConnectedUser(uint32_t user_index, bool connected) {
  if (user_index >= kMaxGuestUsers || connected_users_.test(user_index) == connected) {
    return;
  }
  connected_users_.set(user_index, connected);
  if (connected) {
    REXLOG_INFO("New controller connected to slot {}.", user_index);
  } else {
    REXLOG_INFO("Controller disconnected from slot {}.", user_index);
  }

  // Titles poll capabilities off this rather than every frame, so without it
  // a pad plugged in mid-game is never noticed.
  if (auto* kernel_state = REX_KERNEL_STATE()) {
    kernel_state->BroadcastNotification(kXNotificationSystemInputDevicesChanged, 0);
  }

  if (!connected) {
    user_max_joystick_value_[user_index] = {};
    consumed_buttons_[user_index] = 0;
    return;
  }
  ReadStickRange(user_index);
}

void InputSystem::ReadStickRange(uint32_t user_index) {
  if (user_index >= kMaxGuestUsers) {
    return;
  }
  // Deadzone percentages scale against the device's own range.
  DeviceId chosen = ChooseDeviceForUser(user_index);
  auto* driver = DriverForDevice(chosen);
  if (!driver) {
    return;
  }
  X_INPUT_CAPABILITIES caps = {};
  if (driver->GetDeviceCapabilities(chosen, 0, &caps) != X_ERROR_SUCCESS) {
    return;
  }
  user_max_joystick_value_[user_index] = {{caps.gamepad.thumb_lx, caps.gamepad.thumb_ly},
                                          {caps.gamepad.thumb_rx, caps.gamepad.thumb_ry}};
}

X_RESULT InputSystem::GetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  SCOPE_profile_cpu_f("hid");
  std::lock_guard lock(mutex_);

  // A dialog owns the controller.
  if (ui_input_blockers_.load() > 0) {
    if (out_state) {
      std::memset(out_state, 0, sizeof(*out_state));
    }
    return X_ERROR_SUCCESS;
  }

  X_RESULT result = MergeState(user_index, true, out_state);

  if (result == X_ERROR_SUCCESS && out_state && user_index < kMaxGuestUsers &&
      consumed_buttons_[user_index] != 0) {
    const uint16_t buttons = out_state->gamepad.buttons;
    // Each button leaves the mask once the player lets go of it.
    consumed_buttons_[user_index] &= buttons;
    out_state->gamepad.buttons = static_cast<uint16_t>(buttons & ~consumed_buttons_[user_index]);
  }

  if (result == X_ERROR_SUCCESS && out_state && guest_button_filter_) {
    out_state->gamepad.buttons =
        guest_button_filter_(user_index, static_cast<uint16_t>(out_state->gamepad.buttons));
  }

  return result;
}

X_RESULT InputSystem::GetStateForUI(uint32_t user_index, X_INPUT_STATE* out_state) {
  return MergeState(user_index, false, out_state);
}

X_RESULT InputSystem::MergeState(uint32_t user_index, bool for_guest,
                                 X_INPUT_STATE* out_state) {
  SCOPE_profile_cpu_f("hid");
  std::lock_guard lock(mutex_);
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  if (for_guest && first_user_follows_press_ && user_index == 0) {
    FollowPress();
  }
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  X_INPUT_STATE merged = {};
  bool any = false;
  bool any_merged = false;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    if (!driver) {
      continue;
    }
    X_INPUT_STATE state = {};
    if (driver->GetDeviceState(id, &state) != X_ERROR_SUCCESS) {
      continue;
    }
    any = true;
    if (SwapsFaceButtons(id)) {
      const uint16_t buttons = state.gamepad.buttons;
      const uint16_t ab = X_INPUT_GAMEPAD_A | X_INPUT_GAMEPAD_B;
      state.gamepad.buttons = static_cast<uint16_t>(
          (buttons & ~ab) | ((buttons & X_INPUT_GAMEPAD_A) ? X_INPUT_GAMEPAD_B : 0) |
          ((buttons & X_INPUT_GAMEPAD_B) ? X_INPUT_GAMEPAD_A : 0));
    }
    if (for_guest && !GuestReads(id)) {
      // Connected, but the guest does not see what it does.
      continue;
    }
    active_devices_.Observe(user_index, id, state.gamepad);
    if (!any_merged) {
      merged = state;
      any_merged = true;
    } else {
      MergeInto(merged, state);
    }
  }

  if (!any) {
    UpdateConnectedUser(user_index, false);
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  UpdateConnectedUser(user_index, true);
  if (for_guest && MutedForGuest(user_index)) {
    merged.gamepad = {};
  }
  AdjustDeadzoneLevels(user_index, &merged.gamepad);
  if (static_cast<uint16_t>(merged.gamepad.buttons) != 0 && user_index < kMaxGuestUsers) {
    last_used_user_ = user_index;
  }
  if (out_state) {
    *out_state = merged;
  }
  return X_ERROR_SUCCESS;
}

void InputSystem::AddUIInputBlocker() {
  ui_input_blockers_.fetch_add(1);
}

void InputSystem::RemoveUIInputBlocker() {
  std::lock_guard lock(mutex_);
  MaskHeldButtons();
  ui_input_blockers_.fetch_sub(1);
}

void InputSystem::SetGuestDeviceFilter(std::function<bool(const DeviceInfo&)> filter) {
  std::lock_guard lock(mutex_);
  const bool clearing = !filter;
  guest_device_filter_ = std::move(filter);
  if (clearing) {
    // What the player holds as the game gets the devices back stays hidden from it.
    MaskHeldButtons();
  }
}

void InputSystem::SetFaceButtonSwap(std::function<bool(const DeviceInfo&)> swap) {
  std::lock_guard lock(mutex_);
  face_button_swap_ = std::move(swap);
}

void InputSystem::SetGuestButtonFilter(std::function<uint16_t(uint32_t, uint16_t)> filter) {
  std::lock_guard lock(mutex_);
  guest_button_filter_ = std::move(filter);
}

void InputSystem::SetFirstUserFollowsPress(bool follow) {
  std::lock_guard lock(mutex_);
  if (first_user_follows_press_ == follow) {
    return;
  }
  first_user_follows_press_ = follow;
  REXLOG_INFO("Guest user 0 {} the controller pressed.", follow ? "follows" : "no longer follows");
  if (follow) {
    return;
  }
  // What users 1 and up hold as they are read again stays hidden until let go: the press that
  // started the game, on a copy of the pad in hand, is not also a press of another player.
  X_INPUT_STATE state = {};
  for (uint32_t user_index = 1; user_index < kMaxGuestUsers; user_index++) {
    if (MergeState(user_index, true, &state) == X_ERROR_SUCCESS) {
      consumed_buttons_[user_index] |= static_cast<uint16_t>(state.gamepad.buttons);
    }
  }
}

bool InputSystem::MutedForGuest(uint32_t user_index) const {
  return first_user_follows_press_ && user_index != 0;
}

void InputSystem::FollowPress() {
  if (!assignment_) {
    return;
  }
  std::vector<DeviceId> first;
  assignment_->DevicesForUser(0, first);
  const DeviceInfo* pressed = nullptr;
  for (const auto& device : devices_) {
    if (device.synthetic || !GuestReads(device.id)) {
      continue;
    }
    auto* driver = DriverForDevice(device.id);
    X_INPUT_STATE state = {};
    if (!driver || driver->GetDeviceState(device.id, &state) != X_ERROR_SUCCESS ||
        static_cast<uint16_t>(state.gamepad.buttons) == 0) {
      continue;
    }
    if (std::find(first.begin(), first.end(), device.id) != first.end()) {
      return;  // user 0's own pad is in use: it keeps the user
    }
    if (!pressed) {
      pressed = &device;
    }
  }
  if (!pressed) {
    return;
  }
  const DeviceInfo chosen = *pressed;
  if (!assignment_->MakeFirstUser(chosen)) {
    return;
  }
  REXLOG_INFO("Controller \"{}\" (connection {}) is guest user 0 now: it pressed a button.",
              chosen.name, chosen.ordinal);
  for (uint32_t user_index = 0; user_index < kMaxGuestUsers; user_index++) {
    if (connected_users_.test(user_index)) {
      ReadStickRange(user_index);
    }
  }
}

bool InputSystem::SwapsFaceButtons(DeviceId id) const {
  if (!face_button_swap_) {
    return false;
  }
  const DeviceInfo* info = DeviceInfoFor(id);
  return info && face_button_swap_(*info);
}

bool InputSystem::GuestReads(DeviceId id) const {
  if (!guest_device_filter_) {
    return true;
  }
  const DeviceInfo* info = DeviceInfoFor(id);
  return info && guest_device_filter_(*info);
}

void InputSystem::MaskHeldButtons() {
  // Whatever the guest would read as held right now stays masked until released, so the press
  // that dismissed the dialog is not also read as a press in the game. Only what the guest reads:
  // with a guest device filter, a button the player holds on another device must not mask the
  // same button of the device the guest is kept on.
  X_INPUT_STATE state = {};
  for (uint32_t user_index = 0; user_index < kMaxGuestUsers; user_index++) {
    if (MergeState(user_index, true, &state) == X_ERROR_SUCCESS) {
      consumed_buttons_[user_index] |= static_cast<uint16_t>(state.gamepad.buttons);
    }
  }
}

bool InputSystem::GetVibrationEnabled() const {
  return REXCVAR_GET(vibration);
}

void InputSystem::ToggleVibration() {
  REXCVAR_SET(vibration, !REXCVAR_GET(vibration));
  // The guest's next SetState may never come while a motor is running.
  X_INPUT_VIBRATION silence = {};
  for (uint32_t user_index = 0; user_index < kMaxGuestUsers; user_index++) {
    SetState(user_index, &silence);
  }
}

void InputSystem::AdjustDeadzoneLevels(uint32_t user_index, X_INPUT_GAMEPAD* gamepad) const {
  if (user_index >= kMaxGuestUsers || !gamepad) {
    return;
  }

  // Radial: the cutoff follows the stick's angle, so a diagonal is not held to
  // a larger displacement than a cardinal push.
  auto apply = [](double percentage, const JoystickValue& max, int16_t& axis_x, int16_t& axis_y) {
    if (percentage <= 0.0 || percentage >= 1.0) {
      return;
    }
    const double deadzone_x = max.first * percentage;
    const double deadzone_y = max.second * percentage;
    const double theta = std::atan2(static_cast<double>(axis_y), static_cast<double>(axis_x));
    const double cutoff_x = std::cos(theta) * deadzone_x;
    const double cutoff_y = std::sin(theta) * deadzone_y;
    if (axis_x > -cutoff_x && axis_x < cutoff_x) {
      axis_x = 0;
    }
    if (axis_y > -cutoff_y && axis_y < cutoff_y) {
      axis_y = 0;
    }
  };

  const auto& maxima = user_max_joystick_value_[user_index];
  int16_t lx = gamepad->thumb_lx;
  int16_t ly = gamepad->thumb_ly;
  apply(REXCVAR_GET(left_stick_deadzone_percentage), maxima.first, lx, ly);
  gamepad->thumb_lx = lx;
  gamepad->thumb_ly = ly;

  int16_t rx = gamepad->thumb_rx;
  int16_t ry = gamepad->thumb_ry;
  apply(REXCVAR_GET(right_stick_deadzone_percentage), maxima.second, rx, ry);
  gamepad->thumb_rx = rx;
  gamepad->thumb_ry = ry;
}

X_INPUT_VIBRATION InputSystem::ModifyVibrationLevel(const X_INPUT_VIBRATION* vibration) const {
  X_INPUT_VIBRATION modified = *vibration;
  if (!REXCVAR_GET(vibration)) {
    modified.left_motor_speed = 0;
    modified.right_motor_speed = 0;
  }
  return modified;
}

X_RESULT InputSystem::SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) {
  SCOPE_profile_cpu_f("hid");
  std::lock_guard lock(mutex_);
  if (!assignment_ || !vibration) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  const X_INPUT_VIBRATION modified = ModifyVibrationLevel(vibration);

  // Every pad on this user belongs to the same player, so all of them buzz.
  // Only pads decide the result: synthetic devices accept any vibration and
  // would otherwise report success for a pad that never rumbled.
  bool any_pad = false;
  bool any_synthetic = false;
  bool pad_rumbled = false;
  X_RESULT pad_error = X_ERROR_DEVICE_NOT_CONNECTED;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    const DeviceInfo* info = DeviceInfoFor(id);
    if (!driver || !info) {
      continue;
    }
    X_INPUT_VIBRATION per_device = modified;
    X_RESULT result = driver->SetDeviceVibration(id, &per_device);
    if (info->synthetic) {
      any_synthetic = true;
      continue;
    }
    any_pad = true;
    if (result == X_ERROR_SUCCESS) {
      pad_rumbled = true;
    } else {
      pad_error = result;
    }
  }
  if (any_pad) {
    return pad_rumbled ? X_ERROR_SUCCESS : pad_error;
  }
  return any_synthetic ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetKeystroke(uint32_t user_index, uint32_t flags,
                                   X_INPUT_KEYSTROKE* out_keystroke) {
  SCOPE_profile_cpu_f("hid");
  std::lock_guard lock(mutex_);
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  bool any_connected = false;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    if (!driver) {
      continue;
    }
    if (!GuestReads(id) || MutedForGuest(user_index)) {
      // Drained, so nothing typed now arrives once the guest reads it again.
      X_INPUT_KEYSTROKE dropped = {};
      X_RESULT result = driver->GetDeviceKeystroke(id, flags, &dropped);
      if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
        any_connected = true;
      }
      continue;
    }
    X_RESULT result = driver->GetDeviceKeystroke(id, flags, out_keystroke);
    if (result == X_ERROR_SUCCESS) {
      if (SwapsFaceButtons(id)) {
        const auto pad_a = static_cast<uint16_t>(rex::ui::VirtualKey::kXInputPadA);
        const auto pad_b = static_cast<uint16_t>(rex::ui::VirtualKey::kXInputPadB);
        const uint16_t vk = out_keystroke->virtual_key;
        if (vk == pad_a) {
          out_keystroke->virtual_key = pad_b;
        } else if (vk == pad_b) {
          out_keystroke->virtual_key = pad_a;
        }
      }
      out_keystroke->user_index = static_cast<uint8_t>(user_index);
      return result;
    }
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

std::unique_ptr<InputSystem> CreateDefaultInputSystem(bool tool_mode) {
  auto input = std::make_unique<InputSystem>(nullptr);

  if (!tool_mode) {
#if REX_PLATFORM_WIN32
    if (REXCVAR_GET(input_backend) == "xinput") {
      auto xinput_driver = std::make_unique<xinput::XinputInputDriver>(nullptr, 0);
      if (xinput_driver->Setup() == X_STATUS_SUCCESS) {
        input->AddDriver(std::move(xinput_driver));
      }
    }
#endif

    if (REXCVAR_GET(input_backend) == "sdl") {
      auto sdl_driver = std::make_unique<sdl::SDLInputDriver>(nullptr, 0);
      if (sdl_driver->Setup() == X_STATUS_SUCCESS) {
        input->AddDriver(std::move(sdl_driver));
      }
    }

    // MnK driver (keyboard/mouse -> controller emulation)
    auto mnk_driver = std::make_unique<mnk::MnkInputDriver>(nullptr, 0);
    if (mnk_driver->Setup() == X_STATUS_SUCCESS) {
      input->AddDriver(std::move(mnk_driver));
    }
  }

  // NOP driver (primary in tool mode, fallback otherwise)
  uint8_t nop_index = tool_mode ? 0 : 1;
  input->AddDriver(std::make_unique<nop::NopInputDriver>(nullptr, nop_index));
  input->SetDeviceAssignment(std::make_unique<SlotAssignment>());
  return input;
}

bool SetSdlInputHint(const char* name, const char* value) {
  if (!SDL_SetHint(name, value)) {
    REXLOG_WARN("SDL input: hint {} = {} not set: {}", name ? name : "?", value ? value : "?",
                SDL_GetError());
    return false;
  }
  REXLOG_INFO("SDL input: hint {} = {}", name, value ? value : "(default)");
  return true;
}

}  // namespace rex::input
