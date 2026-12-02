/**
 * @file        rex/input/mnk/bind_modifiers.h
 * @brief       Keyboard binds' modifier keys: when a bind with or without modifiers fires.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstdint>

namespace rex::input::mnk {

// Bind modifiers: a bind such as "Shift+Up" needs Shift held.
constexpr uint8_t kModShift = 1u << 0;
constexpr uint8_t kModCtrl = 1u << 1;
constexpr uint8_t kModAlt = 1u << 2;

// Whether a bind that needs the modifiers `want` fires while `live` are held. Its own modifiers
// must be held; others held as well do not silence it (Shift held as a clutch leaves W working),
// unless another bind of the same key needs one of them (`claimed`: the modifiers the key's binds
// need), which then takes the key: "Up" and "Shift+Up" bound to two controls stay apart.
inline bool ModifiersMatch(uint8_t want, uint8_t live, uint8_t claimed) {
  if ((want & live) != want) {
    return false;
  }
  const uint8_t extra = static_cast<uint8_t>(live & ~want);
  return (extra & claimed) == 0;
}

}  // namespace rex::input::mnk
