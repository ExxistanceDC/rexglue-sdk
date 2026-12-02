#pragma once
/**
 * @file        rex/input/dualsense.h
 * @brief       DualSense output: adaptive-trigger effects, the light bar and the player lights, as
 *              the bytes SDL_SendGamepadEffect takes for a PS5 pad (SDL's DS5EffectsState_t)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     The trigger blocks follow the DualSense's documented effect modes (Off 0x05,
 *              Feedback 0x21: a 10-bit zone mask and 3 bits of strength - 1 per zone; Vibration
 *              0x26: the same with amplitude - 1, and the frequency in Hz at byte 9). SDL sends
 *              the state as given, over USB or Bluetooth; only the parts whose enable bits are
 *              set change on the pad.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace rex::input::dualsense {

/// One trigger's effect block: a mode byte and ten parameter bytes.
constexpr size_t kTriggerEffectSize = 11;
/// The effects state SDL wraps into the USB (0x02) or Bluetooth (0x31) output report.
constexpr size_t kEffectsStateSize = 47;
/// A trigger's travel is ten zones, 0 (at rest) to 9 (fully pulled).
constexpr int kZones = 10;

using TriggerEffect = std::array<uint8_t, kTriggerEffectSize>;
using EffectsState = std::array<uint8_t, kEffectsStateSize>;

/// Trigger effect modes (the first byte of a block).
enum Mode : uint8_t {
  kModeOff = 0x05,        // no effect: the trigger moves freely
  kModeFeedback = 0x21,   // resistance per zone
  kModeVibration = 0x26,  // vibration per zone, at a frequency
};

/// No effect.
TriggerEffect Off();
/// Resistance of `strength` (1-8) from `start_zone` (0-9) to the end of the travel. Strength 0 or
/// a zone out of range gives Off.
TriggerEffect Feedback(int start_zone, int strength);
/// Resistance per zone, `strengths[z]` 0-8 (0: none in that zone). All zero gives Off.
TriggerEffect ZoneFeedback(const std::array<uint8_t, kZones>& strengths);
/// Resistance rising (or falling) in a straight line from `start_strength` at `start_zone` to
/// `end_strength` at `end_zone`, and staying at `end_strength` to the end of the travel; nothing
/// before `start_zone`. Strengths 1-8, zones 0-9 with start <= end; anything else gives Off.
TriggerEffect SlopeFeedback(int start_zone, int end_zone, int start_strength, int end_strength);
/// Vibration of `amplitude` (1-8) at `frequency_hz` (1-255) while the trigger is at or past
/// `start_zone` (0-9). Amplitude or frequency 0, or a zone out of range, gives Off.
TriggerEffect Vibration(int start_zone, int amplitude, int frequency_hz);

struct Rgb {
  uint8_t red = 0, green = 0, blue = 0;
  bool operator==(const Rgb&) const = default;
};

/// The light bar colour SDL gives a player number (0 = player 1: blue), as the PS4 / PS5 do.
Rgb PlayerColour(int player_index);
/// The five player lights below the touchpad for a player number (0 = player 1: the middle one),
/// with the bit that switches them at once instead of fading.
uint8_t PlayerLights(int player_index);

/// What one effects state changes; anything left empty keeps what the pad shows.
struct EffectsRequest {
  std::optional<TriggerEffect> left_trigger, right_trigger;
  std::optional<Rgb> light_bar;
  std::optional<uint8_t> player_lights;
  /// The rumble running now (0-255 each), sent along as SDL sends it with every state while the
  /// motors run, so a state of ours does not stop them or switch the pad back to audio haptics.
  uint8_t rumble_low = 0, rumble_high = 0;
  /// Firmware 2.24 and later (and the DualSense Edge): full-strength rumble emulation.
  bool improved_rumble = false;
};

/// The effects state for SDL_SendGamepadEffect.
EffectsState BuildEffectsState(const EffectsRequest& request);

}  // namespace rex::input::dualsense
