/**
 * @file        tests/unit/input/dualsense_test.cpp
 * @brief       Unit tests for the DualSense effects state bytes (rex/input/dualsense.h)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     The expected bytes are the DualSense's documented trigger effect modes: Off 0x05;
 *              Feedback 0x21 with the zone mask at bytes 1-2 and (strength - 1) in 3 bits per
 *              zone at bytes 3-6, little-endian; Vibration 0x26 with the same layout of
 *              (amplitude - 1) and the frequency in Hz at byte 9. The effects state is SDL's
 *              DS5EffectsState_t (SDL_hidapi_ps5.c): enable bits at 0, 1 and 38, the motors at
 *              2-3, the right trigger at 10, the left at 21, the player lights at 43 and the
 *              light bar at 44-46. SDL's own testcontroller clears an effect with 0x05 too.
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>

#include <rex/input/dualsense.h>

namespace ds = rex::input::dualsense;

namespace {

ds::TriggerEffect Bytes(std::array<uint8_t, ds::kTriggerEffectSize> b) { return b; }

}  // namespace

TEST_CASE("DualSense trigger Off is mode 0x05 and nothing else", "[input][dualsense]") {
  CHECK(ds::Off() == Bytes({0x05, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
}

TEST_CASE("DualSense Feedback packs a zone mask and 3-bit strengths", "[input][dualsense]") {
  // Full travel at the most: zones 0-9 (0x03FF), 7 in every 3-bit field (0x3FFFFFFF).
  CHECK(ds::Feedback(0, 8) == Bytes({0x21, 0xFF, 0x03, 0xFF, 0xFF, 0xFF, 0x3F, 0, 0, 0, 0}));
  // Zones 3-9 at strength 4 (field value 3): mask 0x03F8; 3 << 9 | 3 << 12 | ... | 3 << 27.
  uint32_t v = 0;
  for (int z = 3; z < 10; ++z) v |= 3u << (3 * z);
  CHECK(ds::Feedback(3, 4) == Bytes({0x21, 0xF8, 0x03, uint8_t(v), uint8_t(v >> 8),
                                     uint8_t(v >> 16), uint8_t(v >> 24), 0, 0, 0, 0}));
  // Strength 1 is field value 0, but the zones are still active.
  CHECK(ds::Feedback(9, 1) == Bytes({0x21, 0x00, 0x02, 0, 0, 0, 0, 0, 0, 0, 0}));
  CHECK(ds::Feedback(0, 0) == ds::Off());
  CHECK(ds::Feedback(10, 4) == ds::Off());
  CHECK(ds::Feedback(-1, 4) == ds::Off());
}

TEST_CASE("DualSense ZoneFeedback sets only the zones asked for", "[input][dualsense]") {
  std::array<uint8_t, ds::kZones> s{};
  CHECK(ds::ZoneFeedback(s) == ds::Off());
  s[0] = 2;  // field 1 at bits 0-2
  s[5] = 8;  // field 7 at bits 15-17
  const uint32_t v = 1u | (7u << 15);
  CHECK(ds::ZoneFeedback(s) == Bytes({0x21, 0x21, 0x00, uint8_t(v), uint8_t(v >> 8),
                                      uint8_t(v >> 16), uint8_t(v >> 24), 0, 0, 0, 0}));
  s[5] = 12;  // clamped to 8
  CHECK(ds::ZoneFeedback(s) == Bytes({0x21, 0x21, 0x00, uint8_t(v), uint8_t(v >> 8),
                                      uint8_t(v >> 16), uint8_t(v >> 24), 0, 0, 0, 0}));
}

TEST_CASE("DualSense SlopeFeedback rises in a line and holds its end", "[input][dualsense]") {
  // 1 at zone 1 to 8 at zone 8: 1, 2, 3, 4, 5, 6, 7, 8 for zones 1-8, then 8 at zone 9.
  std::array<uint8_t, ds::kZones> s{};
  for (int z = 1; z <= 8; ++z) s[size_t(z)] = uint8_t(z);
  s[9] = 8;
  CHECK(ds::SlopeFeedback(1, 8, 1, 8) == ds::ZoneFeedback(s));
  // A flat slope is Feedback.
  CHECK(ds::SlopeFeedback(2, 6, 5, 5) == ds::Feedback(2, 5));
  // 2 at zone 0 to 6 at zone 4: 2, 3, 4, 5, 6 then 6.
  std::array<uint8_t, ds::kZones> t = {2, 3, 4, 5, 6, 6, 6, 6, 6, 6};
  CHECK(ds::SlopeFeedback(0, 4, 2, 6) == ds::ZoneFeedback(t));
  // Rounded to the nearest step: 1 to 4 over zones 0-6 is 1, 1.5, 2, 2.5, 3, 3.5, 4 -> 1 2 2 3 3 4 4.
  std::array<uint8_t, ds::kZones> r = {1, 2, 2, 3, 3, 4, 4, 4, 4, 4};
  CHECK(ds::SlopeFeedback(0, 6, 1, 4) == ds::ZoneFeedback(r));
  CHECK(ds::SlopeFeedback(5, 4, 1, 4) == ds::Off());
  CHECK(ds::SlopeFeedback(0, 4, 0, 4) == ds::Off());
  CHECK(ds::SlopeFeedback(0, 10, 1, 4) == ds::Off());
}

TEST_CASE("DualSense Vibration packs amplitude and frequency", "[input][dualsense]") {
  CHECK(ds::Vibration(0, 8, 20) ==
        Bytes({0x26, 0xFF, 0x03, 0xFF, 0xFF, 0xFF, 0x3F, 0, 0, 20, 0}));
  uint32_t v = 0;
  for (int z = 2; z < 10; ++z) v |= 4u << (3 * z);  // amplitude 5
  CHECK(ds::Vibration(2, 5, 300) == Bytes({0x26, 0xFC, 0x03, uint8_t(v), uint8_t(v >> 8),
                                           uint8_t(v >> 16), uint8_t(v >> 24), 0, 0, 255, 0}));
  CHECK(ds::Vibration(0, 0, 20) == ds::Off());
  CHECK(ds::Vibration(0, 4, 0) == ds::Off());
}

TEST_CASE("DualSense player colours and lights are SDL's", "[input][dualsense]") {
  CHECK(ds::PlayerColour(0) == ds::Rgb{0x00, 0x00, 0x40});  // player 1 blue
  CHECK(ds::PlayerColour(1) == ds::Rgb{0x40, 0x00, 0x00});  // player 2 red
  CHECK(ds::PlayerColour(7) == ds::PlayerColour(0));
  CHECK(ds::PlayerColour(-1) == ds::PlayerColour(0));
  CHECK(ds::PlayerLights(0) == (0x04 | 0x20));  // the middle light, switched at once
  CHECK(ds::PlayerLights(1) == (0x0A | 0x20));
  CHECK(ds::PlayerLights(3) == (0x1B | 0x20));
}

TEST_CASE("DualSense effects state places every part with its enable bit", "[input][dualsense]") {
  SECTION("nothing asked: all zero") {
    const ds::EffectsState s = ds::BuildEffectsState({});
    for (uint8_t b : s) CHECK(b == 0);
  }
  SECTION("triggers") {
    ds::EffectsRequest r;
    r.right_trigger = ds::Vibration(0, 8, 20);
    r.left_trigger = ds::Feedback(0, 8);
    const ds::EffectsState s = ds::BuildEffectsState(r);
    CHECK(s[0] == (0x04 | 0x08));
    CHECK(s[1] == 0);
    for (size_t i = 0; i < ds::kTriggerEffectSize; ++i) {
      CHECK(s[10 + i] == (*r.right_trigger)[i]);
      CHECK(s[21 + i] == (*r.left_trigger)[i]);
    }
  }
  SECTION("light bar and player lights") {
    ds::EffectsRequest r;
    r.light_bar = ds::Rgb{0x12, 0x34, 0x56};
    r.player_lights = ds::PlayerLights(0);
    const ds::EffectsState s = ds::BuildEffectsState(r);
    CHECK(s[0] == 0);
    CHECK(s[1] == (0x04 | 0x10));
    CHECK(s[43] == 0x24);
    CHECK(s[44] == 0x12);
    CHECK(s[45] == 0x34);
    CHECK(s[46] == 0x56);
  }
  SECTION("running rumble rides along as SDL sends it") {
    ds::EffectsRequest r;
    r.left_trigger = ds::Off();
    r.rumble_low = 200;
    r.rumble_high = 100;
    ds::EffectsState s = ds::BuildEffectsState(r);
    CHECK(s[0] == (0x08 | 0x01 | 0x02));  // legacy emulation, halved
    CHECK(s[3] == 100);
    CHECK(s[2] == 50);
    CHECK(s[38] == 0);
    r.improved_rumble = true;
    s = ds::BuildEffectsState(r);
    CHECK(s[0] == (0x08 | 0x02));
    CHECK(s[38] == 0x04);
    CHECK(s[3] == 200);
    CHECK(s[2] == 100);
  }
}
