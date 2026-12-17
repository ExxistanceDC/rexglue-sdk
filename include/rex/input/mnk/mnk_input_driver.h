/**
 * @file        rex/input/mnk/mnk_input_driver.h
 * @brief       Keyboard/mouse input driver - maps MnK to Xbox 360 controller.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/input/input_driver.h>
#include <rex/input/mnk/bind_modifiers.h>
#include <rex/input/mnk/wheel_presses.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>

namespace rex::input::mnk {

void SetMouseLookActive(bool active);
bool IsMouseLookActive();

// An app's own keyboard and mouse mapping, for a title whose controls depend on what is on the
// screen (driving, menus, a free camera). Given to the mapper on every read of the device, under
// the driver's lock (the mapper must not read input itself).
struct MnkFrame {
  const bool* key_down = nullptr;  // 256 entries, indexed by ui::VirtualKey (mouse buttons, the side buttons X1 / X2
                                   // and the wheel's notches as momentary presses too: wheel_presses.h)
  double seconds = 0.0;            // since the previous read, by the clock (0 on the first)
  float mouse_dx = 0.0f;           // pointer motion since the previous read, in pixels
  float mouse_dy = 0.0f;
  bool mouse_captured = false;     // the pointer is held by the window (mouse look)
};
// What the mapper returns: the pad, and whether the pointer is to be held by the window.
struct MnkPad {
  uint16_t buttons = 0;  // X_INPUT_GAMEPAD_* masks
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
  int16_t thumb_lx = 0;
  int16_t thumb_ly = 0;
  int16_t thumb_rx = 0;
  int16_t thumb_ry = 0;
  bool capture_mouse = false;
};
using MnkPadMapper = std::function<MnkPad(const MnkFrame&)>;
// Set, the mapper makes the pad instead of the keybind_* cvars and mnk_mouse, and decides when the
// pointer is held (while the window has the focus, and SetMouseLookActive allows). Empty: the
// cvars' mapping. The keystroke queue keeps the cvars' binds either way.
void SetPadMapper(MnkPadMapper mapper);

class MnkInputDriver final : public InputDriver,
                             public rex::ui::WindowInputListener,
                             public rex::ui::WindowListener {
 public:
  explicit MnkInputDriver(rex::ui::Window* window, size_t window_z_order);
  ~MnkInputDriver() override;

  X_STATUS Setup() override;

  void EnumerateDevices(std::vector<DeviceInfo>& out) override;
  X_RESULT GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) override;
  X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                 X_INPUT_CAPABILITIES* out_caps) override;
  X_RESULT SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) override;
  X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t flags,
                              X_INPUT_KEYSTROKE* out_keystroke) override;

  void OnWindowAvailable(rex::ui::Window* window) override;

  // WindowInputListener
  void OnKeyDown(rex::ui::KeyEvent& e) override;
  void OnKeyUp(rex::ui::KeyEvent& e) override;
  void OnKeyChar(rex::ui::KeyEvent& e) override;
  void OnMouseDown(rex::ui::MouseEvent& e) override;
  void OnMouseUp(rex::ui::MouseEvent& e) override;
  void OnMouseMove(rex::ui::MouseEvent& e) override;
  void OnMouseWheel(rex::ui::MouseEvent& e) override;

  // WindowListener
  void OnClosing(rex::ui::UIEvent& e) override;
  void OnLostFocus(rex::ui::UISetupEvent& e) override;
  void OnGotFocus(rex::ui::UISetupEvent& e) override;

 private:
  bool IsEnabled() const;
  void SetKeyState(uint16_t vk, bool down);
  void EnqueueKeystroke(uint16_t vk_pad, bool down);
  /// Appends to the keystroke queue, evicting the oldest entry once it is full.
  void PushKeystroke(const X_INPUT_KEYSTROKE& ks);
  /// Queues one raw key for the guest, with its unicode and modifier state.
  /// Passthrough only.
  void EnqueueRawKeystroke(const rex::ui::KeyEvent& e, bool down);
  /// Re-evaluates every bind against the current key state and queues a
  /// keystroke for each pad button that changed. Call with state_mutex_ held
  /// after any key or mouse button moves.
  void RefreshBoundKeystrokesLocked();
  /// Brings the wheel's two keys in key_down_ up to now (wheel_presses_): before a read,
  /// and with a wheel event's `scroll`. Call with state_mutex_ held.
  void AdvanceWheelLocked(int32_t scroll = 0);

  // Called from the guest thread. The rest of the capture path stays on the UI
  // thread, since every Window call in it reaches SDL.
  void QueueMouseCaptureUpdate(bool should_capture);
  void ApplyMouseCaptureFromUIThread();
  void ReleaseMouseCaptureFromUIThread(rex::ui::Window* window);
  void RecenterCursorFromUIThread(int32_t x, int32_t y);
  // Safe to call from any thread.
  void DetachFromWindow();

  // Only the UI thread writes it, so only guest thread access needs the lock.
  rex::ui::Window* attached_window_ = nullptr;

  // What a queued capture update reaches the driver through. DetachFromWindow
  // cuts it, so an update still queued then does nothing. The pointer is read
  // and written on the UI thread only; the member itself is under state_mutex_.
  struct CaptureLink {
    MnkInputDriver* driver = nullptr;
  };
  std::shared_ptr<CaptureLink> capture_link_;

  // Never held across a call into SDL or a post to the UI thread: the UI thread
  // takes it in focus and close handling, which may run while SDL holds its own
  // locks.
  std::mutex state_mutex_;
  bool key_down_[256] = {};

  // Mouse delta tracking. Fractional because relative motion arrives in
  // fractions of a pixel, and truncating each event drops slow movement.
  // Filled on the UI thread, drained on the guest thread, hence the lock.
  float mouse_dx_ = 0.0f;
  float mouse_dy_ = 0.0f;

  // The wheel's notches as momentary presses of kMouseWheelUp / kMouseWheelDown in
  // key_down_. Under state_mutex_.
  WheelPresses wheel_presses_;

  // UI thread only.
  int32_t prev_mouse_x_ = 0;
  int32_t prev_mouse_y_ = 0;
  // Written on the UI thread; an app's mapper reads it on the guest thread.
  std::atomic<bool> mouse_captured_{false};
  // Whether the window has the pointer locked and is reporting relative motion.
  bool relative_mouse_mode_ = false;
  // Cursor visibility to restore on capture release - the window owner may run
  // an auto-hide policy that capture must not permanently override.
  rex::ui::Window::CursorVisibility precapture_cursor_visibility_ =
      rex::ui::Window::CursorVisibility::kVisible;

  // Guest thread to UI thread. The queued flag coalesces the posts.
  std::atomic<bool> mouse_capture_requested_{false};
  std::atomic<bool> mouse_capture_update_queued_{false};

  std::atomic<bool> has_focus_{true};

  // Keystroke queue. In passthrough it carries raw keys; otherwise the
  // VK_PAD_* codes of the bound buttons.
  std::queue<X_INPUT_KEYSTROKE> keystroke_queue_;
  // Which binds were pressed at the last evaluation, to diff against. One bit
  // per entry of the bind table.
  uint32_t bound_pressed_ = 0;

  // Packet number incremented on state change
  uint32_t packet_number_ = 0;

  // The previous read, for the mapper's clock (guest thread, under state_mutex_).
  std::chrono::steady_clock::time_point last_read_{};
};

}  // namespace rex::input::mnk
