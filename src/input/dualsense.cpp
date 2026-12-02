/**
 * @file        input/dualsense.cpp
 * @brief       DualSense effects state bytes (rex/input/dualsense.h)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/input/dualsense.h>

namespace rex::input::dualsense {

namespace {

// The effects state's fields (SDL_hidapi_ps5.c, DS5EffectsState_t).
constexpr size_t kEnableBits1 = 0;   // 0x01 rumble emulation, 0x02 audio haptics off,
                                     // 0x04 right trigger effect, 0x08 left trigger effect
constexpr size_t kEnableBits2 = 1;   // 0x04 light bar colour, 0x10 player lights
constexpr size_t kRumbleRight = 2;   // the high-frequency motor
constexpr size_t kRumbleLeft = 3;    // the low-frequency motor
constexpr size_t kRightTrigger = 10;
constexpr size_t kLeftTrigger = 21;
constexpr size_t kEnableBits3 = 38;  // 0x04 improved rumble emulation (firmware 2.24 on)
constexpr size_t kPadLights = 43;
constexpr size_t kLedRed = 44, kLedGreen = 45, kLedBlue = 46;

// Zone mask (2 bytes) and 3-bit values per zone (4 bytes), little-endian, after the mode byte.
TriggerEffect Zoned(Mode mode, uint16_t active, uint32_t values) {
  TriggerEffect e{};
  e[0] = mode;
  e[1] = uint8_t(active);
  e[2] = uint8_t(active >> 8);
  e[3] = uint8_t(values);
  e[4] = uint8_t(values >> 8);
  e[5] = uint8_t(values >> 16);
  e[6] = uint8_t(values >> 24);
  return e;
}

}  // namespace

TriggerEffect Off() {
  TriggerEffect e{};
  e[0] = kModeOff;
  return e;
}

TriggerEffect Feedback(int start_zone, int strength) {
  if (start_zone < 0 || start_zone >= kZones || strength <= 0 || strength > 8) return Off();
  std::array<uint8_t, kZones> strengths{};
  for (int z = start_zone; z < kZones; ++z) strengths[size_t(z)] = uint8_t(strength);
  return ZoneFeedback(strengths);
}

TriggerEffect ZoneFeedback(const std::array<uint8_t, kZones>& strengths) {
  uint16_t active = 0;
  uint32_t values = 0;
  for (int z = 0; z < kZones; ++z) {
    const int s = strengths[size_t(z)];
    if (s <= 0) continue;
    active |= uint16_t(1u << z);
    values |= uint32_t((s > 8 ? 8 : s) - 1) << (3 * z);
  }
  return active ? Zoned(kModeFeedback, active, values) : Off();
}

TriggerEffect SlopeFeedback(int start_zone, int end_zone, int start_strength, int end_strength) {
  if (start_zone < 0 || end_zone >= kZones || start_zone > end_zone || start_strength < 1 ||
      start_strength > 8 || end_strength < 1 || end_strength > 8) {
    return Off();
  }
  std::array<uint8_t, kZones> strengths{};
  const int span = end_zone - start_zone;
  for (int z = start_zone; z < kZones; ++z) {
    if (z >= end_zone || span == 0) {
      strengths[size_t(z)] = uint8_t(z >= end_zone ? end_strength : start_strength);
    } else {
      // Rounded to the nearest step, in integers so every build gives the same bytes.
      const int num = start_strength * span + (end_strength - start_strength) * (z - start_zone);
      strengths[size_t(z)] = uint8_t((2 * num + span) / (2 * span));
    }
  }
  return ZoneFeedback(strengths);
}

TriggerEffect Vibration(int start_zone, int amplitude, int frequency_hz) {
  if (start_zone < 0 || start_zone >= kZones || amplitude <= 0 || frequency_hz <= 0) return Off();
  if (amplitude > 8) amplitude = 8;
  if (frequency_hz > 255) frequency_hz = 255;
  uint16_t active = 0;
  uint32_t values = 0;
  for (int z = start_zone; z < kZones; ++z) {
    active |= uint16_t(1u << z);
    values |= uint32_t(amplitude - 1) << (3 * z);
  }
  TriggerEffect e = Zoned(kModeVibration, active, values);
  e[9] = uint8_t(frequency_hz);
  return e;
}

Rgb PlayerColour(int player_index) {
  // SDL's table (SetLedsForPlayerIndex), the Linux hid-sony one: the first four as a PS4 numbers
  // its pads.
  static constexpr Rgb kColours[] = {{0x00, 0x00, 0x40}, {0x40, 0x00, 0x00}, {0x00, 0x40, 0x00},
                                     {0x20, 0x00, 0x20}, {0x20, 0x10, 0x00}, {0x00, 0x10, 0x10},
                                     {0x10, 0x10, 0x10}};
  constexpr int kCount = int(sizeof(kColours) / sizeof(kColours[0]));
  return kColours[player_index >= 0 ? player_index % kCount : 0];
}

uint8_t PlayerLights(int player_index) {
  // SDL's table (SetLightsForPlayerIndex): one light, two, three, four, all five, ...
  static constexpr uint8_t kLights[] = {0x04, 0x0A, 0x15, 0x1B, 0x1F, 0x11, 0x0E};
  constexpr int kCount = int(sizeof(kLights));
  constexpr uint8_t kInstant = 0x20;
  return uint8_t(kLights[player_index >= 0 ? player_index % kCount : 0] | kInstant);
}

EffectsState BuildEffectsState(const EffectsRequest& request) {
  EffectsState s{};
  if (request.rumble_low || request.rumble_high) {
    if (request.improved_rumble) {
      s[kEnableBits3] |= 0x04;
      s[kRumbleLeft] = request.rumble_low;
      s[kRumbleRight] = request.rumble_high;
    } else {
      // SDL halves the legacy emulation to match an Xbox pad's strength.
      s[kEnableBits1] |= 0x01;
      s[kRumbleLeft] = uint8_t(request.rumble_low >> 1);
      s[kRumbleRight] = uint8_t(request.rumble_high >> 1);
    }
    s[kEnableBits1] |= 0x02;
  }
  if (request.right_trigger) {
    s[kEnableBits1] |= 0x04;
    for (size_t i = 0; i < kTriggerEffectSize; ++i) s[kRightTrigger + i] = (*request.right_trigger)[i];
  }
  if (request.left_trigger) {
    s[kEnableBits1] |= 0x08;
    for (size_t i = 0; i < kTriggerEffectSize; ++i) s[kLeftTrigger + i] = (*request.left_trigger)[i];
  }
  if (request.light_bar) {
    s[kEnableBits2] |= 0x04;
    s[kLedRed] = request.light_bar->red;
    s[kLedGreen] = request.light_bar->green;
    s[kLedBlue] = request.light_bar->blue;
  }
  if (request.player_lights) {
    s[kEnableBits2] |= 0x10;
    s[kPadLights] = *request.player_lights;
  }
  return s;
}

}  // namespace rex::input::dualsense
