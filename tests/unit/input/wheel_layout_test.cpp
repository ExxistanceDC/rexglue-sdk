/**
 * @file        tests/unit/input/wheel_layout_test.cpp
 * @brief       Unit tests for the known wheel layouts and the pedal direction rule
 *              (rex/input/wheel_layout.h)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     The recorded case is a player's Logitech G29 on DirectInput (SDL's "system" route):
 *              opened with 4 axes, 25 buttons and 1 hat, all three pedal axes read 0 when the wheel
 *              had just opened, so the old rule (the direction from that first sample) took them
 *              as resting low and every pedal then read fully pressed at rest. Logitech pedals rest
 *              at the top of the range (+32767).
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>

#include <rex/input/input.h>
#include <rex/input/wheel_layout.h>

namespace wheel = rex::input::wheel;
using rex::input::X_INPUT_GAMEPAD_A;
using rex::input::X_INPUT_GAMEPAD_B;
using rex::input::X_INPUT_GAMEPAD_BACK;
using rex::input::X_INPUT_GAMEPAD_LEFT_SHOULDER;
using rex::input::X_INPUT_GAMEPAD_LEFT_THUMB;
using rex::input::X_INPUT_GAMEPAD_RIGHT_SHOULDER;
using rex::input::X_INPUT_GAMEPAD_RIGHT_THUMB;
using rex::input::X_INPUT_GAMEPAD_START;
using rex::input::X_INPUT_GAMEPAD_X;
using rex::input::X_INPUT_GAMEPAD_Y;

namespace {

using Decided = wheel::PedalReader::Decided;

bool Near(float a, float b) { return std::fabs(a - b) < 1e-3f; }

// The guest's triggers and clutch from a wheel's raw axes, as SdlWheel::ReadState reads them.
struct Pedals {
  float gas, brake, clutch;
};
struct PedalSet {
  const wheel::Layout& layout;
  wheel::PedalReader gas, brake, clutch;
  explicit PedalSet(const wheel::Layout& l, int setting = -1) : layout(l) {
    gas.Configure(setting, l.pedals);
    brake.Configure(setting, l.pedals);
    clutch.Configure(setting, l.pedals);
  }
  Pedals Read(const std::array<int, 4>& axes) {
    return {gas.Read(axes[layout.throttle]), brake.Read(axes[layout.brake]),
            clutch.Read(axes[layout.clutch])};
  }
};

}  // namespace

TEST_CASE("Logitech wheels have known layouts; others do not", "[input][wheel]") {
  const wheel::Layout* g29 = wheel::FindLayout(0x046d, 0xc24f, false);
  REQUIRE(g29 != nullptr);
  CHECK(g29->steering == 0);
  CHECK(g29->throttle == 1);  // Y
  CHECK(g29->clutch == 2);    // Z
  CHECK(g29->brake == 3);     // Rz
  CHECK(g29->pedals == wheel::PedalRest::kHigh);

  const wheel::Layout* g920 = wheel::FindLayout(0x046d, 0xc262, false);
  REQUIRE(g920 != nullptr);
  CHECK(g920->throttle == 1);  // Y
  CHECK(g920->brake == 2);     // Z
  CHECK(g920->clutch == 3);    // Rz
  CHECK(g920->pedals == wheel::PedalRest::kHigh);

  // SDL's HIDAPI driver numbers the G29's pedals its own way: clutch 1, gas 2, brake 3.
  const wheel::Layout* g29_hidapi = wheel::FindLayout(0x046d, 0xc24f, true);
  REQUIRE(g29_hidapi != nullptr);
  CHECK(g29_hidapi->throttle == 2);
  CHECK(g29_hidapi->brake == 3);
  CHECK(g29_hidapi->clutch == 1);

  REQUIRE(wheel::FindLayout(0x046d, 0xc29b, false) != nullptr);  // G27: the rest only
  CHECK(wheel::FindLayout(0x046d, 0xc29b, false)->pedals == wheel::PedalRest::kHigh);
  CHECK(wheel::FindLayout(0x046d, 0xc261, false) == nullptr);  // G920 in its Xbox mode: a pad
  CHECK(wheel::FindLayout(0x044f, 0xb66e, false) == nullptr);  // a Thrustmaster: generic
  CHECK(wheel::GenericLayout().pedals == wheel::PedalRest::kUnknown);
  CHECK(wheel::GenericLayout().brake == 2);
}

TEST_CASE("The G29's buttons put the PlayStation symbols at the Xbox positions",
          "[input][wheel]") {
  const wheel::Layout* g29 = wheel::FindLayout(0x046d, 0xc24f, false);
  REQUIRE(g29 != nullptr);
  const auto map = wheel::ParseButtonMap(g29->buttons, 25);
  REQUIRE(map.size() == 25);
  CHECK(map[0] == X_INPUT_GAMEPAD_A);               // cross
  CHECK(map[1] == X_INPUT_GAMEPAD_X);               // square
  CHECK(map[2] == X_INPUT_GAMEPAD_B);               // circle
  CHECK(map[3] == X_INPUT_GAMEPAD_Y);               // triangle
  CHECK(map[4] == X_INPUT_GAMEPAD_RIGHT_SHOULDER);  // right paddle: shift up
  CHECK(map[5] == X_INPUT_GAMEPAD_LEFT_SHOULDER);   // left paddle: shift down
  CHECK(map[6] == 0);                               // R2
  CHECK(map[7] == 0);                               // L2
  CHECK(map[8] == X_INPUT_GAMEPAD_BACK);            // share
  CHECK(map[9] == X_INPUT_GAMEPAD_START);           // options
  CHECK(map[10] == X_INPUT_GAMEPAD_RIGHT_THUMB);    // R3
  CHECK(map[11] == X_INPUT_GAMEPAD_LEFT_THUMB);     // L3
  for (size_t i = 12; i < map.size(); i++) {
    CHECK(map[i] == 0);  // shifter, plus / minus, dial, enter, PS
  }
}

TEST_CASE("A button list drops unknown names and numbers outside the wheel", "[input][wheel]") {
  const auto map = wheel::ParseButtonMap("a=0,b=40,nonsense=1,y=-2,start=3", 4);
  REQUIRE(map.size() == 4);
  CHECK(map[0] == X_INPUT_GAMEPAD_A);
  CHECK(map[1] == 0);
  CHECK(map[2] == 0);
  CHECK(map[3] == X_INPUT_GAMEPAD_START);
  CHECK(wheel::ParseButtonMap("", 0).empty());
}

TEST_CASE("The recorded G29: pedals read released before the first report, then right",
          "[input][wheel]") {
  const wheel::Layout* g29 = wheel::FindLayout(0x046d, 0xc24f, false);
  REQUIRE(g29 != nullptr);
  PedalSet pedals(*g29);

  // Just opened: DirectInput's placeholder state, every axis 0 (the log's "rests at 0").
  Pedals p = pedals.Read({0, 0, 0, 0});
  CHECK(p.gas == 0.0f);
  CHECK(p.brake == 0.0f);
  CHECK(p.clutch == 0.0f);
  CHECK(pedals.gas.decided() == Decided::kNotYet);

  // The first real report: Logitech pedals at rest read the top.
  p = pedals.Read({0, 32767, 32767, 32767});
  CHECK(p.gas == 0.0f);
  CHECK(p.brake == 0.0f);
  CHECK(p.clutch == 0.0f);
  CHECK(pedals.gas.decided() == Decided::kByTable);
  CHECK(pedals.gas.inverted());
  CHECK_FALSE(pedals.gas.against_table());

  // Brake (Rz, axis 3) fully down; gas and clutch untouched.
  p = pedals.Read({0, 32767, 32767, -32768});
  CHECK(p.gas == 0.0f);
  CHECK(Near(p.brake, 1.0f));
  CHECK(p.clutch == 0.0f);

  // Gas half down, brake released, clutch (Z, axis 2) fully down.
  p = pedals.Read({0, 0, -32768, 32767});
  CHECK(Near(p.gas, 0.5f));
  CHECK(Near(p.clutch, 1.0f));
  CHECK(p.brake == 0.0f);
}

TEST_CASE("The recorded G29 under the old rule and layout read every pedal pressed at rest",
          "[input][wheel]") {
  // The old build: the generic axes (gas 1, brake 2, clutch 3) and the direction from the first
  // sample (0: "low at rest", not inverted). Reproduced with the setting that forces low.
  PedalSet old(wheel::GenericLayout(), 0);
  old.Read({0, 0, 0, 0});
  const Pedals p = old.Read({0, 32767, 32767, 32767});
  CHECK(Near(p.gas, 1.0f));
  CHECK(Near(p.brake, 1.0f));   // the G29's clutch pedal, read as the brake
  CHECK(Near(p.clutch, 1.0f));  // the G29's brake pedal, read as the clutch
}

TEST_CASE("A known wheel's pedal held down at start still comes out right", "[input][wheel]") {
  wheel::PedalReader pedal;
  pedal.Configure(-1, wheel::PedalRest::kHigh);
  CHECK(pedal.Read(0) == 0.0f);
  CHECK(Near(pedal.Read(-32768), 1.0f));  // pressed: the table, not the reading, decides
  CHECK(pedal.decided() == Decided::kByTable);
  CHECK(pedal.against_table());
  CHECK(pedal.Read(32767) == 0.0f);  // let go: released
}

TEST_CASE("An unknown wheel's pedal takes its direction from its first reading at an end",
          "[input][wheel]") {
  wheel::PedalReader low;
  low.Configure(-1, wheel::PedalRest::kUnknown);
  CHECK(low.Read(0) == 0.0f);
  CHECK(low.Read(-16383) == 0.0f);  // not yet at an end
  CHECK(low.decided() == Decided::kNotYet);
  CHECK(low.Read(-32768) == 0.0f);
  CHECK(low.decided() == Decided::kByReading);
  CHECK_FALSE(low.inverted());
  CHECK(Near(low.Read(32767), 1.0f));

  wheel::PedalReader high;
  high.Configure(-1, wheel::PedalRest::kUnknown);
  bool decided = false;
  CHECK(Near(high.Read(16384, &decided), 0.25f));  // a quarter of the way from the top
  CHECK(decided);
  CHECK(high.inverted());
  CHECK(high.rest() == 16384);
  CHECK(Near(high.Read(-32768), 1.0f));
}

TEST_CASE("wheel_pedals_inverted wins over the known wheel", "[input][wheel]") {
  wheel::PedalReader pedal;
  pedal.Configure(0, wheel::PedalRest::kHigh);
  CHECK(Near(pedal.Read(32767), 1.0f));
  CHECK(pedal.decided() == Decided::kBySetting);
  CHECK_FALSE(pedal.inverted());

  pedal.Configure(1, wheel::PedalRest::kUnknown);
  CHECK(pedal.decided() == Decided::kNotYet);
  CHECK(pedal.Read(32767) == 0.0f);
  CHECK(pedal.decided() == Decided::kBySetting);
  CHECK(pedal.inverted());
}

TEST_CASE("A pedal that stays in the middle never reads pressed", "[input][wheel]") {
  // Combined pedals (one axis, both pedals) rest in the middle: not a separate pedal.
  wheel::PedalReader pedal;
  pedal.Configure(-1, wheel::PedalRest::kHigh);
  for (int raw : {0, 1200, -9000, 16383, -16383, 40}) {
    CHECK(pedal.Read(raw) == 0.0f);
  }
  CHECK(pedal.decided() == Decided::kNotYet);
}

TEST_CASE("A decision is made once", "[input][wheel]") {
  wheel::PedalReader pedal;
  pedal.Configure(-1, wheel::PedalRest::kUnknown);
  bool decided = false;
  pedal.Read(32767, &decided);
  CHECK(decided);
  pedal.Read(-32768, &decided);
  CHECK_FALSE(decided);
  CHECK(pedal.inverted());
  CHECK(pedal.rest() == 32767);
}
