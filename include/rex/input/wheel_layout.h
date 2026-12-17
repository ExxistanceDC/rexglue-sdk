#pragma once
/**
 * @file        rex/input/wheel_layout.h
 * @brief       Known racing wheels' controls (which joystick axis is the steering, gas, brake and
 *              clutch, which button is A / B / X / Y), and the direction of each pedal: no SDL here,
 *              so the rules can be tested on recorded and made-up readings.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Axis numbers are SDL's joystick axes. On Windows SDL's DirectInput driver sorts a
 *              device's axes by their DIJOYSTATE2 offset (X, Y, Z, Rx, Ry, Rz, sliders;
 *              SDL_dinputjoystick.c SortDevObjects); Linux's evdev driver lists them in ABS code
 *              order, which is the same order for the HID usages X, Y, Z, Rz. SDL's HIDAPI driver for
 *              the older Logitech wheels (SDL_hidapi_lg4ff.c, off on Windows) numbers them its own
 *              way, so it has rows of its own. Each row names its evidence.
 */

#include <cstdint>
#include <string_view>
#include <vector>

namespace rex::input::wheel {

/// Where a wheel's separate pedals rest: at the top of the axis range (+32767) or the bottom.
enum class PedalRest : uint8_t { kUnknown, kLow, kHigh };

struct Layout {
  const char* name;  // "Logitech G29"
  int steering;      // SDL joystick axes; -1: none
  int throttle;
  int brake;
  int clutch;
  int handbrake;
  const char* buttons;  // in wheel_buttons' form: "a=0,b=1,..."
  PedalRest pedals;     // kUnknown: from each pedal's own first reading
  const char* source;   // the evidence, for the log and the notes
};

/// The layout for a wheel nobody has described: the wheel_* settings' defaults.
const Layout& GenericLayout();

/// A known wheel by USB ids. `hidapi`: SDL reads it through its HIDAPI driver (GUID letter 'h'),
/// which numbers the axes differently from DirectInput / evdev. Null when not known.
const Layout* FindLayout(uint16_t vendor, uint16_t product, bool hidapi);

/// The guest's button (X_INPUT_GAMEPAD_*) for a name of wheel_buttons ("a", "rb", "start"...), 0
/// for an unknown name.
uint16_t GuestButton(std::string_view name);

/// A "name=number,..." list as a per-joystick-button table of guest buttons (0: unused). Numbers
/// outside 0..buttons-1 are dropped.
std::vector<uint16_t> ParseButtonMap(std::string_view list, int buttons);

/// One pedal's reading, from its raw SDL axis value to 0 (released) .. 1 (pressed).
///
/// A separate pedal rests at one end of its range. Until the axis has once read near an end it
/// is taken as released and no direction is chosen: a device just opened can report the middle
/// (0) before its first input report reaches the driver (DirectInput did exactly that for a
/// player's G29), and a pedal that sits in the middle is not a separate pedal (a wheel set to
/// combined pedals) and must not read half pressed. The first reading near an end decides the
/// direction: the user's setting if there is one, else the wheel's known rest (Logitech's pedals
/// rest high, whichever end the first reading is at, so a pedal held down while the game starts
/// still comes out right), else the end it was read at.
class PedalReader {
 public:
  /// A raw value at least this far from the middle counts as at an end.
  static constexpr int kEndThreshold = 16384;

  enum class Decided : uint8_t { kNotYet, kBySetting, kByTable, kByReading };

  /// `setting`: wheel_pedals_inverted (-1 from the rest, 0 low at rest, 1 high at rest).
  void Configure(int setting, PedalRest table) {
    setting_ = setting;
    table_ = table;
    decided_ = Decided::kNotYet;
    inverted_ = false;
    rest_ = 0;
  }

  /// The pedal's position for a raw axis value. Sets *just_decided when this reading chose the
  /// direction (once).
  float Read(int raw, bool* just_decided = nullptr);

  Decided decided() const { return decided_; }
  bool inverted() const { return inverted_; }
  /// The reading that decided (the first one near an end).
  int rest() const { return rest_; }
  /// The table and the reading disagree (a table pedal first seen at its pressed end).
  bool against_table() const {
    return decided_ == Decided::kByTable && ((rest_ > 0) != (table_ == PedalRest::kHigh));
  }

 private:
  int setting_ = -1;
  PedalRest table_ = PedalRest::kUnknown;
  Decided decided_ = Decided::kNotYet;
  bool inverted_ = false;
  int rest_ = 0;
};

}  // namespace rex::input::wheel
