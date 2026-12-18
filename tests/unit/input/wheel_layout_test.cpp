/**
 * @file        tests/unit/input/wheel_layout_test.cpp
 * @brief       Unit tests for the known wheel layouts and the pedal direction rule
 *              (rex/input/wheel_layout.h)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Recorded cases: a player's G29 on 0.7.8 (GitHub issue 154: 046d:c24f, DirectInput,
 *              the clutch pedal drove the brake) and a player's MOZA R5 (issue 180: 346e:0014, no
 *              gamepad mapping, not typed as a wheel by SDL, so never opened). The first case:
 *              a player's Logitech G29 on DirectInput (SDL's "system" route):
 *              opened with 4 axes, 25 buttons and 1 hat, all three pedal axes read 0 when the wheel
 *              had just opened, so the old rule (the direction from that first sample) took them
 *              as resting low and every pedal then read fully pressed at rest. Logitech pedals rest
 *              at the top of the range (+32767).
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <string>

#include <rex/input/input.h>
#include <rex/input/wheel_layout.h>

namespace wheel = rex::input::wheel;
using wheel::AxisUsage;
using wheel::DeviceKind;
using wheel::Route;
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
  // Linux (evdev numbers the G29's X, Y, Z, Rz in that order): gas Y, clutch Z, brake Rz.
  const wheel::Layout* g29 = wheel::FindLayout(0x046d, 0xc24f, Route::kEvdev);
  REQUIRE(g29 != nullptr);
  CHECK(g29->steering == 0);
  CHECK(g29->throttle == 1);  // Y
  CHECK(g29->clutch == 2);    // Z
  CHECK(g29->brake == 3);     // Rz
  CHECK(g29->pedals == wheel::PedalRest::kHigh);

  // Windows (Logitech's driver: X, Y, Rz, slider): brake 2, clutch 3.
  const wheel::Layout* g29_windows = wheel::FindLayout(0x046d, 0xc24f, Route::kDirectInput);
  REQUIRE(g29_windows != nullptr);
  CHECK(g29_windows->throttle == 1);
  CHECK(g29_windows->brake == 2);
  CHECK(g29_windows->clutch == 3);

  for (Route route : {Route::kDirectInput, Route::kEvdev}) {
    const wheel::Layout* g920 = wheel::FindLayout(0x046d, 0xc262, route);
    REQUIRE(g920 != nullptr);
    CHECK(g920->throttle == 1);  // Y
    CHECK(g920->brake == 2);     // Z
    CHECK(g920->clutch == 3);    // Rz
    CHECK(g920->pedals == wheel::PedalRest::kHigh);
  }

  // SDL's HIDAPI driver numbers the G29's pedals its own way: clutch 1, gas 2, brake 3.
  const wheel::Layout* g29_hidapi = wheel::FindLayout(0x046d, 0xc24f, Route::kHidapi);
  REQUIRE(g29_hidapi != nullptr);
  CHECK(g29_hidapi->throttle == 2);
  CHECK(g29_hidapi->brake == 3);
  CHECK(g29_hidapi->clutch == 1);
  CHECK(g29_hidapi->roles == nullptr);  // no usages to read on that route

  REQUIRE(wheel::FindLayout(0x046d, 0xc29b, Route::kDirectInput) != nullptr);  // G27: rest only
  CHECK(wheel::FindLayout(0x046d, 0xc29b, Route::kDirectInput)->pedals == wheel::PedalRest::kHigh);
  CHECK(wheel::FindLayout(0x046d, 0xc261, Route::kDirectInput) == nullptr);  // G920 Xbox mode
  CHECK(wheel::FindLayout(0x044f, 0xb66e, Route::kDirectInput) == nullptr);  // a Thrustmaster
  CHECK(wheel::GenericLayout().pedals == wheel::PedalRest::kUnknown);
  CHECK(wheel::GenericLayout().brake == 2);
}

TEST_CASE("The G29's buttons put the PlayStation symbols at the Xbox positions",
          "[input][wheel]") {
  const wheel::Layout* g29 = wheel::FindLayout(0x046d, 0xc24f, Route::kDirectInput);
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
  // The pedal-rest case of issue 154's first log, on Linux's numbering (brake 3, clutch 2).
  const wheel::Layout* g29 = wheel::FindLayout(0x046d, 0xc24f, Route::kEvdev);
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

// --- 0.7.9: axes by what the device says they are; wheels FM4ever does not know by name ---------

namespace {

wheel::DiAxis Gd(wheel::DiAxisType type, uint16_t usage) { return {type, 0x01, usage}; }

// Pedal readings through an AxisPick, as SdlWheel::ReadState reads them.
struct PickedPedals {
  wheel::AxisPick pick;
  wheel::PedalReader gas, brake, clutch;
  PickedPedals(const wheel::AxisPick& p, wheel::PedalRest rest) : pick(p) {
    gas.Configure(-1, rest);
    brake.Configure(-1, rest);
    clutch.Configure(-1, rest);
  }
  template <size_t N>
  Pedals Read(const std::array<int, N>& axes) {
    const auto at = [&](int axis) { return axis >= 0 ? axes[static_cast<size_t>(axis)] : 0; };
    return {gas.Read(at(pick.throttle)), brake.Read(at(pick.brake)), clutch.Read(at(pick.clutch))};
  }
};

}  // namespace

TEST_CASE("HID usages and evdev codes name the axes", "[input][wheel]") {
  CHECK(wheel::AxisUsageFromHid(0x01, 0x30) == AxisUsage::kX);
  CHECK(wheel::AxisUsageFromHid(0x01, 0x35) == AxisUsage::kRz);
  CHECK(wheel::AxisUsageFromHid(0x01, 0x36) == AxisUsage::kSlider);
  CHECK(wheel::AxisUsageFromHid(0x02, 0xc4) == AxisUsage::kAccelerator);
  CHECK(wheel::AxisUsageFromHid(0x02, 0xc5) == AxisUsage::kBrake);
  CHECK(wheel::AxisUsageFromHid(0x02, 0xc6) == AxisUsage::kClutch);
  CHECK(wheel::AxisUsageFromHid(0x02, 0xc8) == AxisUsage::kSteering);
  CHECK(wheel::AxisUsageFromHid(0x09, 0x01) == AxisUsage::kUnknown);
  // Linux: hid-input.c makes a HID slider ABS_THROTTLE (6), Accelerator ABS_GAS (9), Brake
  // ABS_BRAKE (10), Steering ABS_WHEEL (8).
  CHECK(wheel::AxisUsageFromEvdev(5) == AxisUsage::kRz);
  CHECK(wheel::AxisUsageFromEvdev(6) == AxisUsage::kSlider);
  CHECK(wheel::AxisUsageFromEvdev(8) == AxisUsage::kSteering);
  CHECK(wheel::AxisUsageFromEvdev(9) == AxisUsage::kAccelerator);
  CHECK(wheel::AxisUsageFromEvdev(10) == AxisUsage::kBrake);
  CHECK(wheel::AxisUsageFromEvdev(0x28) == AxisUsage::kUnknown);  // ABS_MISC
}

TEST_CASE("DirectInput's axis objects in SDL's order", "[input][wheel]") {
  using T = wheel::DiAxisType;
  // Listed in any order; SDL sorts X..Rz by offset, then the sliders in the order listed. An
  // object of another type is skipped, as SDL skips it.
  const auto usages = wheel::DirectInputAxisOrder({
      Gd(T::kSlider, 0x36),
      Gd(T::kRz, 0x35),
      {T::kOther, 0x01, 0x37},
      Gd(T::kX, 0x30),
      {T::kSlider, 0x02, 0xc6},  // a slider whose HID usage is the clutch
      Gd(T::kY, 0x31),
  });
  REQUIRE(usages.size() == 5);
  CHECK(usages[0] == AxisUsage::kX);
  CHECK(usages[1] == AxisUsage::kY);
  CHECK(usages[2] == AxisUsage::kRz);
  CHECK(usages[3] == AxisUsage::kSlider);
  CHECK(usages[4] == AxisUsage::kClutch);
  // No HID usage (a non-HID device): the DirectInput type says what it is.
  const auto plain = wheel::DirectInputAxisOrder({{T::kZ, 0, 0}, {T::kX, 0, 0}});
  REQUIRE(plain.size() == 2);
  CHECK(plain[0] == AxisUsage::kX);
  CHECK(plain[1] == AxisUsage::kZ);
  CHECK(wheel::DescribeUsages(usages) == "0 X, 1 Y, 2 Rz, 3 Slider, 4 Clutch");
}

TEST_CASE("evdev's axes in SDL's order, digital hats left out", "[input][wheel]") {
  // The G29's evtest dump (berarma/new-lg4ff issue 91): ABS_X, ABS_Y, ABS_Z, ABS_RZ and a hat
  // pair ranging -1..1.
  const auto usages = wheel::EvdevAxisOrder({{0x11, -1, 1, 0, 0, 0},
                                             {0x05, 0, 255, 0, 0, 0},
                                             {0x00, 0, 65535, 0, 0, 0},
                                             {0x10, -1, 1, 0, 0, 0},
                                             {0x01, 0, 255, 0, 0, 0},
                                             {0x02, 0, 255, 0, 0, 0}});
  REQUIRE(usages.size() == 4);
  CHECK(usages[0] == AxisUsage::kX);
  CHECK(usages[1] == AxisUsage::kY);
  CHECK(usages[2] == AxisUsage::kZ);
  CHECK(usages[3] == AxisUsage::kRz);
  // An analog pair in the hat codes (fuzz and a wide range) stays two axes, as in SDL.
  const auto analog = wheel::EvdevAxisOrder({{0x00, -32768, 32767, 16, 0, 0},
                                             {0x10, -32768, 32767, 16, 128, 0},
                                             {0x11, -32768, 32767, 16, 128, 0}});
  CHECK(analog.size() == 3);
}

TEST_CASE("Issue 154's G29 on Windows: the clutch no longer works as the brake", "[input][wheel]") {
  using T = wheel::DiAxisType;
  // The log: 046d:c24f on SDL's "system" route (DirectInput), 4 axes, 25 buttons, 1 hat, force
  // feedback; under Logitech's driver its axes are X, Y, Rz and a slider (the clutch).
  const auto usages = wheel::DirectInputAxisOrder(
      {Gd(T::kX, 0x30), Gd(T::kY, 0x31), Gd(T::kRz, 0x35), Gd(T::kSlider, 0x36)});
  REQUIRE(usages.size() == 4);  // = the log's "4 axes", so the description is used
  const wheel::Layout* g29 = wheel::FindLayout(0x046d, 0xc24f, Route::kDirectInput);
  REQUIRE(g29 != nullptr);
  const wheel::AxisPick pick = wheel::PickAxes(*g29, usages);
  CHECK(pick.by_usage);
  CHECK(pick.steering == 0);
  CHECK(pick.throttle == 1);
  CHECK(pick.brake == 2);
  CHECK(pick.clutch == 3);

  // 0.7.8 read the brake from axis 3 and the clutch from axis 2 (Linux's numbering): the
  // reporter's clutch pedal (axis 3, the slider) drove the brake.
  wheel::AxisPick old_pick;
  old_pick.throttle = 1, old_pick.brake = 3, old_pick.clutch = 2;
  PickedPedals before(old_pick, wheel::PedalRest::kHigh);
  before.Read(std::array<int, 4>{0, 32767, 32767, 32767});  // the first report: all at rest
  Pedals p = before.Read(std::array<int, 4>{0, 32767, 32767, -32768});  // clutch pedal down
  CHECK(Near(p.brake, 1.0f));
  CHECK(p.clutch == 0.0f);

  PickedPedals now(pick, g29->pedals);
  now.Read(std::array<int, 4>{0, 0, 0, 0});  // DirectInput's placeholder before the first report
  now.Read(std::array<int, 4>{0, 32767, 32767, 32767});
  p = now.Read(std::array<int, 4>{0, 32767, 32767, -32768});  // clutch pedal down
  CHECK(Near(p.clutch, 1.0f));
  CHECK(p.brake == 0.0f);
  CHECK(p.gas == 0.0f);
  p = now.Read(std::array<int, 4>{0, 32767, -32768, 32767});  // brake pedal down
  CHECK(Near(p.brake, 1.0f));
  CHECK(p.clutch == 0.0f);
  p = now.Read(std::array<int, 4>{0, 0, 32767, 32767});  // gas half down
  CHECK(Near(p.gas, 0.5f));

  // Without the description (it could not be read): Windows' numbers are the same.
  const wheel::AxisPick fallback = wheel::PickAxes(*g29, {});
  CHECK_FALSE(fallback.by_usage);
  CHECK(fallback.brake == 2);
  CHECK(fallback.clutch == 3);
}

TEST_CASE("A G29 read as X, Y, Z, Rz (Linux, or Windows without Logitech's driver)",
          "[input][wheel]") {
  using T = wheel::DiAxisType;
  const auto raw_hid = wheel::DirectInputAxisOrder(
      {Gd(T::kX, 0x30), Gd(T::kY, 0x31), Gd(T::kZ, 0x32), Gd(T::kRz, 0x35)});
  const auto evdev = wheel::EvdevAxisOrder(
      {{0, 0, 65535, 0, 0, 0}, {1, 0, 255, 0, 0, 0}, {2, 0, 255, 0, 0, 0}, {5, 0, 255, 0, 0, 0}});
  for (const auto& usages : {raw_hid, evdev}) {
    for (Route route : {Route::kDirectInput, Route::kEvdev}) {
      const wheel::AxisPick pick = wheel::PickAxes(*wheel::FindLayout(0x046d, 0xc24f, route), usages);
      CHECK(pick.throttle == 1);  // Y
      CHECK(pick.brake == 3);     // Rz
      CHECK(pick.clutch == 2);    // Z
    }
  }
  // The G923 (PlayStation / PC) follows the G29.
  const wheel::AxisPick g923 =
      wheel::PickAxes(*wheel::FindLayout(0x046d, 0xc266, Route::kDirectInput), raw_hid);
  CHECK(g923.brake == 3);
  CHECK(g923.clutch == 2);
}

TEST_CASE("The G920: brake Z and clutch Rz, or brake Rz and a slider clutch", "[input][wheel]") {
  using T = wheel::DiAxisType;
  const wheel::Layout* g920 = wheel::FindLayout(0x046d, 0xc262, Route::kDirectInput);
  REQUIRE(g920 != nullptr);
  const wheel::AxisPick wine = wheel::PickAxes(
      *g920, wheel::DirectInputAxisOrder(
                 {Gd(T::kX, 0x30), Gd(T::kY, 0x31), Gd(T::kZ, 0x32), Gd(T::kRz, 0x35)}));
  CHECK(wine.throttle == 1);
  CHECK(wine.brake == 2);
  CHECK(wine.clutch == 3);
  const wheel::AxisPick slider = wheel::PickAxes(
      *g920, wheel::DirectInputAxisOrder(
                 {Gd(T::kX, 0x30), Gd(T::kY, 0x31), Gd(T::kRz, 0x35), Gd(T::kSlider, 0x36)}));
  CHECK(slider.brake == 2);
  CHECK(slider.clutch == 3);
  const wheel::AxisPick g923 = wheel::PickAxes(
      *wheel::FindLayout(0x046d, 0xc26e, Route::kEvdev),
      wheel::EvdevAxisOrder({{0, 0, 65535, 0, 0, 0},
                             {1, 0, 255, 0, 0, 0},
                             {2, 0, 255, 0, 0, 0},
                             {5, 0, 255, 0, 0, 0}}));
  CHECK(g923.brake == 2);
  CHECK(g923.clutch == 3);
}

TEST_CASE("Issue 180's MOZA R5 is opened as a wheel", "[input][wheel]") {
  // The log: "Gudsen MOZA R5 Base", 346e:0014, HasGamepadMapping(false); SDL's wheel list has the
  // R5 only as 0x0004, so SDL did not type it as a wheel and 0.7.8 dropped it.
  wheel::DeviceFacts r5;
  r5.vendor = 0x346e;
  r5.product = 0x0014;
  r5.name = "Gudsen MOZA R5 Base";
  const wheel::DeviceClass decision = wheel::ClassifyDevice(r5);
  CHECK(decision.kind == DeviceKind::kWheel);
  CHECK(std::string(decision.reason) == "a wheel FM4ever knows by its USB ids");
  // Every MOZA base id in Linux's hid-ids.h, old and new firmware.
  for (uint16_t product : {0x0000, 0x0002, 0x0004, 0x0005, 0x0006, 0x0010, 0x0012, 0x0014, 0x0015,
                           0x0016}) {
    r5.product = product;
    CHECK(wheel::ClassifyDevice(r5).kind == DeviceKind::kWheel);
    REQUIRE(wheel::FindLayout(0x346e, product, Route::kDirectInput) != nullptr);
    REQUIRE(wheel::FindLayout(0x346e, product, Route::kEvdev) != nullptr);
  }

  const wheel::Layout* moza = wheel::FindLayout(0x346e, 0x0014, Route::kDirectInput);
  CHECK(moza->pedals == wheel::PedalRest::kLow);
  // The R5's evtest (berarma/oversteer issue 218): steering ABS_X, gas ABS_Z, brake ABS_RZ, clutch
  // ABS_THROTTLE.
  const auto evtest = wheel::EvdevAxisOrder({{0, -32768, 32767, 0, 0, 0},
                                             {2, -32768, 32767, 0, 0, 0},
                                             {5, -32768, 32767, 0, 0, 0},
                                             {6, -32768, 32767, 0, 0, 0}});
  wheel::AxisPick pick = wheel::PickAxes(*moza, evtest);
  CHECK(pick.steering == 0);
  CHECK(pick.throttle == 1);
  CHECK(pick.brake == 2);
  CHECK(pick.clutch == 3);
  // With more axes described (made up: the base's unused Y, Rx, Ry and a second slider), the
  // pedals stay on their usages.
  using T = wheel::DiAxisType;
  const auto many = wheel::DirectInputAxisOrder({Gd(T::kX, 0x30), Gd(T::kY, 0x31), Gd(T::kZ, 0x32),
                                                 Gd(T::kRx, 0x33), Gd(T::kRy, 0x34),
                                                 Gd(T::kRz, 0x35), Gd(T::kSlider, 0x36),
                                                 Gd(T::kSlider, 0x37)});
  pick = wheel::PickAxes(*moza, many);
  CHECK(pick.throttle == 2);
  CHECK(pick.brake == 5);
  CHECK(pick.clutch == 6);

  // Its pedals rest low: released at rest, pressed at the top (the evtest's ~+32600).
  PickedPedals pedals(wheel::PickAxes(*moza, evtest), moza->pedals);
  Pedals p = pedals.Read(std::array<int, 4>{0, -32768, -32768, -32768});
  CHECK(p.gas == 0.0f);
  CHECK(p.brake == 0.0f);
  p = pedals.Read(std::array<int, 4>{0, 32583, -32768, -32768});
  CHECK(Near(p.gas, 0.997f));
  CHECK(p.brake == 0.0f);
}

TEST_CASE("Unknown wheels get the generic layout", "[input][wheel]") {
  using T = wheel::DiAxisType;
  const wheel::Layout& generic = wheel::GenericLayout();
  // X, Y, Z, Rz: steering 0, gas 1, brake 2, clutch 3, as 0.7.8's generic numbers.
  wheel::AxisPick pick = wheel::PickAxes(
      generic, wheel::DirectInputAxisOrder(
                   {Gd(T::kX, 0x30), Gd(T::kY, 0x31), Gd(T::kZ, 0x32), Gd(T::kRz, 0x35)}));
  CHECK(pick.steering == 0);
  CHECK(pick.throttle == 1);
  CHECK(pick.brake == 2);
  CHECK(pick.clutch == 3);
  // Simulation usages win wherever they sit.
  pick = wheel::PickAxes(generic, {AxisUsage::kBrake, AxisUsage::kSteering, AxisUsage::kClutch,
                                   AxisUsage::kAccelerator});
  CHECK(pick.steering == 1);
  CHECK(pick.throttle == 3);
  CHECK(pick.brake == 0);
  CHECK(pick.clutch == 2);
  // Not described: by number.
  pick = wheel::PickAxes(generic, {});
  CHECK_FALSE(pick.by_usage);
  CHECK(pick.throttle == 1);
  CHECK(pick.brake == 2);
  // A wheel with only steering and one pedal axis: the others none.
  pick = wheel::PickAxes(generic, {AxisUsage::kX, AxisUsage::kY});
  CHECK(pick.throttle == 1);
  CHECK(pick.brake == -1);
  CHECK(pick.clutch == -1);
}

TEST_CASE("A separate pedal set is joined, its axes as gas, brake, clutch", "[input][wheel]") {
  wheel::DeviceFacts pedals;
  pedals.vendor = 0x1234;  // made up
  pedals.product = 0x0001;
  pedals.name = "Example Load Cell Pedals";
  CHECK(wheel::ClassifyDevice(pedals).kind == DeviceKind::kPedals);

  const wheel::Layout& layout = wheel::GenericPedalsLayout();
  wheel::AxisPick pick =
      wheel::PickAxes(layout, {AxisUsage::kX, AxisUsage::kY, AxisUsage::kZ});
  CHECK(pick.steering == -1);
  CHECK(pick.throttle == 0);
  CHECK(pick.brake == 1);
  CHECK(pick.clutch == 2);
  pick = wheel::PickAxes(layout, {AxisUsage::kRx, AxisUsage::kBrake, AxisUsage::kAccelerator});
  CHECK(pick.throttle == 2);
  CHECK(pick.brake == 1);
  CHECK(pick.clutch == 0);
  pick = wheel::PickAxes(layout, {});
  CHECK(pick.steering == -1);
  CHECK(pick.throttle == 0);
}

TEST_CASE("Pads and other controllers are not taken for wheels", "[input][wheel]") {
  wheel::DeviceFacts pad;
  pad.vendor = 0x045e;
  pad.product = 0x0b12;
  pad.name = "Xbox Series X Controller";
  pad.gamepad = true;
  CHECK(wheel::ClassifyDevice(pad).kind == DeviceKind::kOther);

  wheel::DeviceFacts xbox_wheel;  // a G920 before G HUB switches it: an XInput pad
  xbox_wheel.vendor = 0x046d;
  xbox_wheel.product = 0xc261;
  xbox_wheel.sdl_wheel = true;
  xbox_wheel.xbox_route = true;
  xbox_wheel.gamepad = true;
  CHECK(wheel::ClassifyDevice(xbox_wheel).kind == DeviceKind::kOther);

  wheel::DeviceFacts g29;
  g29.vendor = 0x046d;
  g29.product = 0xc24f;
  g29.name = "Logitech G29 Driving Force Racing Wheel";
  g29.sdl_wheel = true;
  CHECK(wheel::ClassifyDevice(g29).kind == DeviceKind::kWheel);

  wheel::DeviceFacts stick;
  stick.vendor = 0x044f;
  stick.product = 0x0402;
  stick.name = "Joystick - HOTAS Warthog";
  CHECK(wheel::ClassifyDevice(stick).kind == DeviceKind::kOther);
  stick.name = "Some Flight Device";
  stick.sdl_other_type = true;  // SDL's flight stick list
  CHECK(wheel::ClassifyDevice(stick).kind == DeviceKind::kOther);

  wheel::DeviceFacts vjoy;
  vjoy.vendor = 0x1234;
  vjoy.product = 0xbead;
  vjoy.name = "vJoy Device";
  CHECK(wheel::ClassifyDevice(vjoy).kind == DeviceKind::kOther);

  wheel::DeviceFacts handbrake;
  handbrake.vendor = 0x346e;
  handbrake.product = 0x1000;  // made up: a MOZA device that is not a base
  handbrake.name = "MOZA HBP Handbrake";
  CHECK(wheel::ClassifyDevice(handbrake).kind == DeviceKind::kOther);

  wheel::DeviceFacts named;
  named.vendor = 0x1234;  // made up
  named.name = "USB Racing Wheel";
  CHECK(wheel::ClassifyDevice(named).kind == DeviceKind::kWheel);

  wheel::DeviceFacts fanatec;  // a Fanatec base missing from SDL's list
  fanatec.vendor = 0x0eb7;
  fanatec.product = 0x0021;  // made up
  fanatec.name = "FANATEC Base";
  CHECK(wheel::ClassifyDevice(fanatec).kind == DeviceKind::kWheelIfForceFeedback);

  wheel::DeviceFacts unknown;  // anything else: a wheel only with force feedback
  unknown.vendor = 0x1234;
  unknown.name = "Something";
  CHECK(wheel::ClassifyDevice(unknown).kind == DeviceKind::kWheelIfForceFeedback);
}

TEST_CASE("A device that is neither is reported in the player's words", "[input][wheel]") {
  const std::string message = wheel::NotRecognizedMessage("Gudsen MOZA R5 Base");
  CHECK(message ==
        "\"Gudsen MOZA R5 Base\" was not recognized as a controller or wheel; please report it "
        "with this log.");
  CHECK(message.find("hid_mappings") == std::string::npos);
  CHECK(wheel::NotRecognizedMessage("").find("A device") != std::string::npos);
}