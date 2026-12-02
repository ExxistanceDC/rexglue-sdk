/**
 * @file        rex/input/sdl/sdl_wheel.h
 * @brief       A PC racing wheel read through SDL's joystick API, as an Xbox 360 force-feedback
 *              wheel: the guest's XInput layout, and its effects through SDL's haptic API.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rex/input/input_driver.h>

#include <SDL3/SDL.h>

namespace rex::input::sdl {

class SdlWheel {
 public:
  /// A device to open as a wheel: one SDL knows as a wheel on a route that has no gamepad layout of
  /// its own, or the device named by wheel_device.
  static bool IsWheel(SDL_JoystickID instance_id);
  /// A separate pedal set or shifter named by wheel_pedals_device / wheel_shifter_device.
  static bool IsPedals(SDL_JoystickID instance_id);
  static bool IsShifter(SDL_JoystickID instance_id);

  /// Null when SDL cannot open it. A wheel SDL has no haptics for still steers; it reports no
  /// force feedback.
  static std::shared_ptr<SdlWheel> Open(SDL_JoystickID instance_id, DeviceId id);
  ~SdlWheel();

  DeviceId id() const { return id_; }
  SDL_JoystickID instance_id() const { return instance_id_; }
  bool force_feedback() const { return haptic_ != nullptr; }

  /// Separate devices this wheel reads its pedals / gears from. Null: the wheel itself.
  void SetPedals(SDL_Joystick* joystick);
  void SetShifter(SDL_Joystick* joystick);
  void ForgetDevice(SDL_Joystick* joystick);

  void FillInfo(DeviceInfo* info) const;
  void FillCapabilities(X_INPUT_CAPABILITIES* caps) const;
  void ReadState(X_INPUT_GAMEPAD* gamepad);

  // The guest's effects, recorded here and sent by Flush. True when Flush should run.
  bool SetEffect(const WheelEffect& effect);
  bool StartEffect(uint32_t effect_id, bool start);
  bool Reset();
  /// An inactive window holds every force at zero; true when that changed.
  bool SetActive(bool active);

  /// Sends what changed to the wheel. Runs on the UI thread, never on the guest's: a USB write to
  /// a wheel can take milliseconds. Claim first, so a change after the claim queues another.
  bool ClaimFlush() { return !flush_queued_.exchange(true); }
  void Flush();
  /// No force left on the wheel, the devices closed. On the UI thread.
  void Close();

 private:
  struct Slot {
    WheelEffect effect;
    SDL_HapticEffectID sdl_id = -1;
    bool used = false;
    bool changed = false;
    bool run = false;      // what the guest asks
    bool running = false;  // what the wheel was told
  };
  // Where one pedal reads from; a pedal's rest decides its direction (see wheel_pedals_inverted).
  struct PedalAxis {
    bool known = false;
    bool inverted = false;
  };

  SdlWheel() = default;
  float ReadPedal(SDL_Joystick* joystick, int axis, PedalAxis& pedal) const;
  void LogChanges(SDL_Joystick* joystick);

  SDL_Joystick* joystick_ = nullptr;
  SDL_Joystick* pedals_ = nullptr;
  SDL_Joystick* shifter_ = nullptr;
  SDL_Haptic* haptic_ = nullptr;
  SDL_JoystickID instance_id_ = 0;
  DeviceId id_ = DeviceId::kInvalid;
  std::string name_;
  std::string guid_;
  std::string path_;
  std::string backend_;
  uint16_t vendor_ = 0;
  uint16_t product_ = 0;

  std::array<PedalAxis, 4> pedal_axes_ = {};
  std::vector<int> button_map_;  // per wheel button: the X_INPUT_GAMEPAD button, or 0
  std::array<int, 9> gear_buttons_ = {};  // [0] reverse, [1-8] gears: a shifter button, or -1
  bool has_gears_ = false;

  std::mutex effects_mutex_;  // slots_, reset_, active_: the guest's thread against Flush
  std::array<Slot, 9> slots_ = {};
  bool reset_ = false;
  bool active_ = true;
  bool holding_ = false;  // Flush's: the wheel was told to stop for an inactive window
  std::atomic<bool> flush_queued_{false};

  // input_wheel_log: the last raw values logged.
  std::vector<int16_t> logged_axes_;
  std::vector<bool> logged_buttons_;
};

}  // namespace rex::input::sdl
