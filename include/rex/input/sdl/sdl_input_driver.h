/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <rex/input/input_driver.h>
#include <rex/input/sdl/sdl_wheel.h>

#include <SDL3/SDL.h>

#define HID_SDL_THUMB_THRES 0x4E00
#define HID_SDL_TRIGG_THRES 0x1F
#define HID_SDL_REPEAT_DELAY 400
#define HID_SDL_REPEAT_RATE 100

namespace rex::input::sdl {

class SDLInputDriver final : public InputDriver, public rex::ui::WindowListener {
 public:
  explicit SDLInputDriver(rex::ui::Window* window, size_t window_z_order);
  ~SDLInputDriver() override;

  X_STATUS Setup() override;

  void EnumerateDevices(std::vector<DeviceInfo>& out) override;
  X_RESULT GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) override;
  X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                 X_INPUT_CAPABILITIES* out_caps) override;
  X_RESULT SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) override;
  X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t flags,
                              X_INPUT_KEYSTROKE* out_keystroke) override;
  X_RESULT SetDevicePadEffects(DeviceId id, const PadEffects& effects) override;
  X_RESULT SetDeviceTriggerRumble(DeviceId id, uint16_t left, uint16_t right,
                                  uint32_t duration_ms) override;
  X_RESULT SetDeviceWheelEffect(DeviceId id, const WheelEffect& effect) override;
  X_RESULT StartDeviceWheelEffect(DeviceId id, uint32_t effect_id, bool start) override;
  X_RESULT ResetDeviceWheel(DeviceId id) override;
  void OnWindowAvailable(rex::ui::Window* window) override;

 private:
  enum class RepeatState {
    Idle,       // no buttons pressed or repeating has ended
    Waiting,    // a button is held and the delay is awaited
    Repeating,  // actively repeating at a rate
  };
  struct KeystrokeState {
    uint64_t buttons;
    RepeatState repeat_state;
    // the button number that was pressed last:
    uint8_t repeat_butt_idx;
    // the last time (ms) a down (and/or repeat) event for that button was send:
    uint32_t repeat_time;
  };

  struct ControllerState {
    SDL_Gamepad* sdl;
    X_INPUT_CAPABILITIES caps;
    X_INPUT_STATE state;
    bool state_changed;
    bool is_active;
    DeviceId id;
    // Per pad rather than per guest user, so it survives reassignment.
    KeystrokeState keystroke;

    // A DualSense (SDL's PS5 type, driven by SDL itself): its player lights and colour are set by
    // this driver, and it takes pad effects. Cleared when SDL refuses an effects state.
    bool dualsense = false;
    bool improved_rumble = false;  // firmware 2.24 or later, or an Edge (as SDL decides)
    int player = 0;                // connection order: the colour and lights shown
    PadEffects effects;            // what the app asks for
    PadEffects shown;              // what was last sent (with shown_player)
    int shown_player = -1;         // -1: nothing sent yet
    bool triggers_used = false;    // an effect other than Off was ever sent
    bool triggers_held = false;    // Off sent while the window is inactive
    uint64_t lights_ms = 0;        // when the lights were last sent
    uint32_t focus_seen = 0;       // focus_count_ when they were
    uint8_t rumble_low = 0, rumble_high = 0;  // the guest's rumble, as SDL holds it
    uint64_t rumble_ms = 0;

    // Read once when the pad is opened (DeviceInfo's backend, path; Bluetooth from the path).
    std::string backend;
    std::string path;
    bool bluetooth = false;
  };

  // A wheel opened as a joystick (no gamepad layout), and what the guest last read of it.
  struct WheelEntry {
    std::shared_ptr<SdlWheel> wheel;
    X_INPUT_STATE state = {};
    bool is_active = false;
  };
  // A separate pedal set or shifter, opened for the wheel to read.
  struct WheelExtra {
    SDL_Joystick* joystick = nullptr;
    SDL_JoystickID instance_id = 0;
    bool pedals = false;
  };

  // WindowListener
  void OnClosing(rex::ui::UIEvent& e) override;
  void OnLostFocus(rex::ui::UISetupEvent& e) override;
  void OnGotFocus(rex::ui::UISetupEvent& e) override;

  // controllers_mutex_, held. Released, it posts the UI-thread work queued under it
  // (QueueUiWorkLocked): a post reaches SDL_PushEvent, which waits for SDL's event-watch lock, so
  // it is never made with the driver's lock held.
  class DriverLock {
   public:
    explicit DriverLock(SDLInputDriver* driver) : driver_(driver), lock_(driver->controllers_mutex_) {}
    DriverLock(DriverLock&& other) noexcept
        : driver_(other.driver_), lock_(std::move(other.lock_)) {}
    DriverLock(const DriverLock&) = delete;
    DriverLock& operator=(const DriverLock&) = delete;
    DriverLock& operator=(DriverLock&&) = delete;
    ~DriverLock();

   private:
    SDLInputDriver* driver_;
    std::unique_lock<std::mutex> lock_;
  };

  void HandleEvent(const SDL_Event& event);
  DriverLock DrainAndLock();
  // Work for the UI thread, posted once controllers_mutex_ is released.
  void QueueUiWorkLocked(std::function<void()> work);
  void ProcessEventLocked(const SDL_Event& event);
  void OnJoystickDeviceAddedLocked(const SDL_Event& event);
  void OnJoystickDeviceRemovedLocked(const SDL_Event& event);
  WheelEntry* FindWheel(DeviceId id);
  void AttachWheelExtrasLocked(SdlWheel& wheel);
  void QueueWheelFlush(const std::shared_ptr<SdlWheel>& wheel);
  void OnControllerDeviceAddedLocked(const SDL_Event& event);
  void OnControllerDeviceRemovedLocked(const SDL_Event& event);
  void OnControllerDeviceAxisMotionLocked(const SDL_Event& event);
  void OnControllerDeviceButtonChangedLocked(const SDL_Event& event);

  inline uint64_t AnalogToKeyfield(const X_INPUT_GAMEPAD& gamepad) const;
  std::optional<size_t> GetControllerIndexFromInstanceID(SDL_JoystickID instance_id);
  ControllerState* FindController(DeviceId id);
  DeviceId AllocateDeviceId();
  bool TestSDLVersion() const;
  void UpdateXCapabilities(ControllerState& state);
  void QueueControllerUpdate();
  // A DualSense's lights and / or triggers sent as `state` asks (its effects, or Off triggers
  // while held); false when SDL refused.
  bool SendDualSenseLocked(ControllerState& state, bool lights, bool triggers);
  // Lights again every few seconds while the window is active, and at once after it gains focus:
  // another program holding the pad (Steam lights it for its own numbering) cannot leave the
  // wrong player showing. Triggers held at Off while the window is inactive.
  void MaintainDualSenseLocked(ControllerState& state, bool is_active);

  rex::ui::Window* attached_window_ = nullptr;
  bool sdl_events_initialized_;
  bool SDL_Gamepad_initialized_;
  std::atomic<int> sdl_events_unflushed_;
  std::atomic<bool> sdl_pumpevents_queued_;
  std::atomic<uint32_t> focus_count_{0};  // times the window gained focus
  // Appended in connection order, never re-sorted, and unbounded: the
  // assignment decides how many the guest sees.
  std::vector<ControllerState> controllers_;
  std::vector<WheelEntry> wheels_;         // under controllers_mutex_, as is wheel_extras_
  std::vector<WheelExtra> wheel_extras_;
  bool haptic_initialized_ = false;
  std::mutex controllers_mutex_;
  std::vector<std::function<void()>> ui_work_;  // under controllers_mutex_
  std::mutex event_queue_mutex_;
  std::vector<SDL_Event> pending_events_;
  // Never rewound, so a handle held past a disconnect resolves to nothing.
  uint64_t next_device_id_ = 1;
};

}  // namespace rex::input::sdl
