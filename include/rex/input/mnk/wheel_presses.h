/**
 * @file        rex/input/mnk/wheel_presses.h
 * @brief       The mouse wheel's notches as momentary key presses (WheelUp, WheelDown): no SDL or
 *              clock here, so the timing can be tested.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace rex::input::mnk {

// The wheel's notches as presses of two keys (ui::VirtualKey::kMouseWheelUp / kMouseWheelDown), so a bind can take
// the wheel like a key. A title polls its pad once a frame and acts on the frame a button goes down, so a notch must
// be a press the title sees, and two notches two presses:
//   - a notch holds its key down until a read of the device has seen it down and kHold has passed (two reads at
//     60 Hz, one at 30 Hz), then up until a read has seen it up and kGap has passed (a read at 60 Hz) before the next
//     notch of that direction goes down. Fast scrolling queues the notches, each its own press, at most kMaxQueued
//     waiting (about two thirds of a second of presses at 60 Hz); notches beyond that are dropped, so a long spin
//     stops acting soon after the wheel stops.
//   - a press no read has seen within kStale is let go and its direction's queue dropped (nothing was polling: no
//     press acts long after the wheel moved), and queued notches older than kExpire are dropped too.
//   - the two directions are apart: turning the wheel back queues the other key's presses beside the first's.
// Fractions of a notch (smooth-scrolling wheels and touchpads) add up per direction until a whole notch; a turn
// the other way starts over. Times in seconds on any steady clock. Not thread-safe: the caller locks.
class WheelPresses {
 public:
  static constexpr double kHold = 0.040;
  static constexpr double kGap = 0.020;
  static constexpr double kStale = 0.5;
  static constexpr double kExpire = 1.2;
  static constexpr int kMaxQueued = 10;
  static constexpr int32_t kPerNotch = 120;  // ui::MouseEvent::kScrollPerDetent

  enum Direction : int { kUp = 0, kDown = 1 };

  // A wheel event: `amount` up (negative down), kPerNotch a notch. Whether a key went up or down.
  bool Scroll(int32_t amount, double now) {
    if (amount == 0) {
      return false;
    }
    if (remainder_ != 0 && (remainder_ > 0) != (amount > 0)) {
      remainder_ = 0;
    }
    remainder_ += amount;
    const int32_t notches = remainder_ / kPerNotch;  // toward zero, so a remainder keeps its sign
    remainder_ -= notches * kPerNotch;
    if (notches != 0) {
      Dir& d = dirs_[notches > 0 ? kUp : kDown];
      d.queued = std::min(kMaxQueued, d.queued + int(std::abs(notches)));
      d.last_notch = now;
    }
    return Advance(now);
  }

  // Brings the keys up to `now`: call before a read uses Down(). Whether a key went up or down.
  bool Advance(double now) {
    bool changed = false;
    for (Dir& d : dirs_) {
      if (d.queued > 0 && now - d.last_notch > kExpire) {
        d.queued = 0;
      }
      if (d.down) {
        const double held = now - d.since;
        if (!d.seen && held >= kStale) {
          d.down = false;
          d.queued = 0;
          d.since = now;
          d.seen = true;  // nothing reads: the next notch need not wait for one
          changed = true;
        } else if (d.seen && held >= kHold) {
          d.down = false;
          d.since = now;
          d.seen = false;
          changed = true;
        }
      }
      if (!d.down && d.queued > 0 && d.seen && now - d.since >= kGap) {
        d.down = true;
        --d.queued;
        d.since = now;
        d.seen = false;
        changed = true;
      }
    }
    return changed;
  }

  // A read of the device used the keys as they are now.
  void Seen() {
    for (Dir& d : dirs_) {
      d.seen = true;
    }
  }

  bool Down(Direction direction) const { return dirs_[direction].down; }
  int Queued(Direction direction) const { return dirs_[direction].queued; }

  // Everything let go and forgotten (the window lost the focus).
  void Clear() {
    for (Dir& d : dirs_) {
      d = Dir{};
    }
    remainder_ = 0;
  }

 private:
  struct Dir {
    int queued = 0;
    bool down = false;
    bool seen = true;  // a read has seen the key as it is
    double since = -1e9;
    double last_notch = -1e9;
  };
  Dir dirs_[2];
  int32_t remainder_ = 0;
};

}  // namespace rex::input::mnk
