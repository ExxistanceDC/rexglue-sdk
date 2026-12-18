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
#include <rex/input/wheel_layout.h>

#include <SDL3/SDL.h>

namespace rex::input::sdl {

/// What a joystick's axes are, from the device's own description, in SDL's axis order
/// (wheel_axes_probe.cpp): DirectInput's axis objects on Windows, evdev's ABS codes on Linux.
/// Empty when they can't be read; *note says how it went, for the log.
std::vector<wheel::AxisUsage> ReadAxisUsages(const char* path, uint16_t vendor, uint16_t product,
                                             std::string* note);

class SdlWheel {
 public:
  /// What to do with a joystick that was added: the wheel_device / wheel_pedals_device settings
  /// first, then wheel::ClassifyDevice on what SDL tells of it.
  static wheel::DeviceClass Classify(SDL_JoystickID instance_id);
  /// A device to open as a wheel whatever its force feedback (Classify's kWheel).
  static bool IsWheel(SDL_JoystickID instance_id);
  /// A device SDL knows as a wheel that is in its Xbox mode (an XInput-class route): it stays a
  /// pad, without force feedback.
  static bool IsXboxModeWheel(SDL_JoystickID instance_id);
  /// A separate pedal set (wheel_pedals_device, or one Classify takes for pedals) or shifter
  /// (wheel_shifter_device).
  static bool IsPedals(SDL_JoystickID instance_id);
  static bool IsShifter(SDL_JoystickID instance_id);

  /// Null when SDL cannot open it, or when `require_force_feedback` and it has no constant force
  /// or no axis (it is closed again). A wheel SDL has no haptics for still steers; it reports no
  /// force feedback. `reason`: why it is taken for a wheel, for the log.
  static std::shared_ptr<SdlWheel> Open(SDL_JoystickID instance_id, DeviceId id,
                                        bool require_force_feedback, const char* reason);
  ~SdlWheel();

  DeviceId id() const { return id_; }
  SDL_JoystickID instance_id() const { return instance_id_; }
  bool force_feedback() const { return haptic_ != nullptr; }

  /// Separate devices this wheel reads its pedals / gears from. Null: the wheel itself. A pedal
  /// set's axes are read from it (ReadAxisUsages) and laid out as its known layout or the generic
  /// pedals'.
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
    // Flush's own: a failed create waits before the next try; each failure kind logs once until
    // it next succeeds.
    uint64_t retry_ms = 0;
    bool create_failed = false;
    bool update_failed = false;
    bool run_failed = false;
    bool restarted = false;  // started again after the wheel said it had stopped
  };
  // One pedal: its axis, and the reader that decides its direction (see PedalReader).
  struct PedalAxis {
    int axis = -1;
    wheel::PedalReader reader;
    bool waiting_logged = false;
  };

  SdlWheel() = default;
  // The axes and buttons from the settings the user set, else the wheel's known layout, else the
  // generic one; again when a setting changes.
  void ResolveLayout();
  float ReadPedal(SDL_Joystick* joystick, size_t which);
  void LogChanges(SDL_Joystick* joystick);
  void CheckEffectsPlaying(uint64_t now_ms);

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
  const wheel::Layout* layout_ = nullptr;  // the known wheel's; null: the generic one
  std::vector<wheel::AxisUsage> usages_;   // the wheel's axes as it describes them; empty: unknown
  // A separate pedal set's layout and axes (with pedals_).
  const wheel::Layout* pedals_layout_ = nullptr;
  std::vector<wheel::AxisUsage> pedals_usages_;
  std::string pedals_name_;
  uint64_t opened_ms_ = 0;                 // SDL_GetTicks when opened
  uint64_t settings_generation_ = ~0ull;   // rex::cvar::ValueGeneration at the last ResolveLayout
  std::string resolved_key_;               // what ResolveLayout last set up

  int steering_axis_ = 0;
  std::array<PedalAxis, 4> pedal_axes_ = {};
  std::vector<uint16_t> button_map_;  // per wheel button: the X_INPUT_GAMEPAD button, or 0
  std::array<int, 9> gear_buttons_ = {};  // [0] reverse, [1-8] gears: a shifter button, or -1
  bool has_gears_ = false;

  std::mutex effects_mutex_;  // slots_, reset_, active_: the guest's thread against Flush
  std::array<Slot, 9> slots_ = {};
  bool reset_ = false;
  bool active_ = true;
  bool holding_ = false;  // Flush's: the wheel was told to stop for an inactive window
  std::atomic<bool> flush_queued_{false};
  // Flush's: SDL's haptic features, the last check that the running effects still play, and
  // whether the driver's answer to that check can be trusted.
  uint32_t features_ = 0;
  uint64_t status_checked_ms_ = 0;
  bool status_unreliable_ = false;
  uint32_t missing_types_logged_ = 0;  // bit per WheelEffectType the wheel lacks, logged

  // input_wheel_log: the last raw values logged.
  std::vector<int16_t> logged_axes_;
  std::vector<bool> logged_buttons_;
};

}  // namespace rex::input::sdl
