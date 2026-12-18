#pragma once
/**
 * @file        rex/input/wheel_layout.h
 * @brief       Racing wheels and pedal sets: which devices are wheels, which joystick axis is the
 *              steering, gas, brake and clutch, which button is A / B / X / Y, and the direction of
 *              each pedal. No SDL here, so the rules can be tested on recorded and made-up devices.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Axis numbers are SDL's joystick axes. On Windows SDL's DirectInput driver sorts a
 *              device's axes by their DIJOYSTATE2 offset (X, Y, Z, Rx, Ry, Rz, then the sliders;
 *              SDL_dinputjoystick.c SortDevObjects); Linux's evdev driver lists them in ABS code
 *              order. The same wheel can therefore number its axes differently on the two systems,
 *              and on Windows differently again with or without its maker's driver (a Logitech G29's
 *              clutch is Z on Linux and a slider under Logitech's Windows driver). So each known
 *              wheel names its axes by what they are (their HID usages, read from the device when
 *              it opens), with axis numbers per route only as the fallback when they can't be read.
 *              Each row names its evidence.
 */

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace rex::input::wheel {

/// Where a wheel's separate pedals rest: at the top of the axis range (+32767) or the bottom.
enum class PedalRest : uint8_t { kUnknown, kLow, kHigh };

/// What an axis is, from the device's own description: its HID usage (Windows) or its evdev code
/// (Linux, which the kernel took from the HID usage).
enum class AxisUsage : uint8_t {
  kUnknown,
  // Generic desktop page
  kX,
  kY,
  kZ,
  kRx,
  kRy,
  kRz,
  kSlider,  // also Linux's ABS_THROTTLE, which a HID slider becomes
  kDial,    // also Linux's ABS_RUDDER
  // Simulation controls page
  kSteering,  // also the generic Wheel usage, and Linux's ABS_WHEEL
  kAccelerator,
  kBrake,
  kClutch,
};

const char* AxisUsageName(AxisUsage usage);
/// A HID usage (page 1 generic desktop, page 2 simulation controls) as an AxisUsage.
AxisUsage AxisUsageFromHid(uint16_t page, uint16_t usage);
/// A Linux evdev ABS_* code as an AxisUsage (linux/input-event-codes.h numbering; hid-input.c
/// maps HID X..Rz, Slider, Dial, Wheel to ABS_X + (usage & 0xf), the simulation page's
/// Accelerator / Brake / Steering to ABS_GAS / ABS_BRAKE / ABS_WHEEL).
AxisUsage AxisUsageFromEvdev(int abs_code);

/// The SDL route a device is read through. SDL numbers the same device's axes differently per
/// route, so a known wheel's fallback axis numbers are per route.
enum class Route : uint8_t {
  kDirectInput,  // Windows: SDL's DirectInput joystick driver (GUID driver byte 0, "system")
  kEvdev,        // Linux: SDL's evdev joystick driver (GUID driver byte 0, "system")
  kHidapi,       // SDL's own HIDAPI driver (GUID driver byte 'h')
};

/// The usages each control may have on a wheel, best first; kUnknown ends a list.
struct AxisRoles {
  std::array<AxisUsage, 4> steering;
  std::array<AxisUsage, 4> gas;
  std::array<AxisUsage, 4> brake;
  std::array<AxisUsage, 4> clutch;
  /// A control none of whose usages is on the device takes the next unused axis in SDL's order
  /// (the generic layout: steering, then gas, brake, clutch as the axes come).
  bool fill_in_order;
};

struct Layout {
  const char* name;  // "Logitech G29"
  int steering;      // SDL joystick axes when the device's usages can't be read; -1: none
  int throttle;
  int brake;
  int clutch;
  int handbrake;
  const char* buttons;  // in wheel_buttons' form: "a=0,b=1,..."
  PedalRest pedals;     // kUnknown: from each pedal's own first reading
  const char* source;   // the evidence, for the log and the notes
  const AxisRoles* roles;  // the axes by usage; null: by number only
};

/// The layout for a wheel nobody has described: steering on the steering / X axis, the pedals on
/// the simulation usages if the device has them, else the next axes in order; the wheel_*
/// settings' default buttons.
const Layout& GenericLayout();
/// The layout for a separate pedal set nobody has described: no steering; the pedals on their
/// simulation usages, else the axes in order (gas, brake, clutch).
const Layout& GenericPedalsLayout();

/// A known wheel by USB ids, for the route SDL reads it through. Null when not known.
const Layout* FindLayout(uint16_t vendor, uint16_t product, Route route);

/// The axes a layout gives on one device.
struct AxisPick {
  int steering = -1, throttle = -1, brake = -1, clutch = -1, handbrake = -1;
  bool by_usage = false;  // from the device's own description; false: the layout's numbers
};
/// `usages`: the device's axes in SDL's order, empty when they could not be read (or did not
/// match the number of axes SDL has).
AxisPick PickAxes(const Layout& layout, const std::vector<AxisUsage>& usages);

/// "X, Y, Rz, Slider" for the log.
std::string DescribeUsages(const std::vector<AxisUsage>& usages);

// --- Reading the device's own description, in SDL's axis order ------------------------------

/// A DirectInput axis object as IDirectInputDevice8::EnumObjects lists it: its guidType, and its
/// HID usage (DIDEVICEOBJECTINSTANCE wUsagePage / wUsage; 0 when the device is not HID).
enum class DiAxisType : uint8_t { kX, kY, kZ, kRx, kRy, kRz, kSlider, kOther };
struct DiAxis {
  DiAxisType type;
  uint16_t usage_page;
  uint16_t usage;
};
/// The axes as SDL's DirectInput driver numbers them (SDL_dinputjoystick.c: EnumDevObjectsCallback
/// keeps X..Rz and sliders, the k-th slider at DIJOFS_SLIDER(k), skips other types; SortDevObjects
/// orders by offset), each with what it is (its HID usage, else its DirectInput type).
std::vector<AxisUsage> DirectInputAxisOrder(const std::vector<DiAxis>& listed);

/// An evdev absolute axis as EVIOCGBIT / EVIOCGABS report it.
struct EvdevAxis {
  int code;
  int minimum, maximum;
  int fuzz, flat, resolution;
};
/// The axes as SDL's Linux evdev driver numbers them (SDL_sysjoystick.c ConfigJoystick: codes in
/// ascending order, a hat pair left out when GuessIfAxesAreDigitalHat takes it for a digital hat).
std::vector<AxisUsage> EvdevAxisOrder(const std::vector<EvdevAxis>& present);

// --- Which devices are wheels ---------------------------------------------------------------

/// What can be told about a joystick before opening it.
struct DeviceFacts {
  uint16_t vendor = 0;
  uint16_t product = 0;
  std::string_view name;
  bool sdl_wheel = false;       // SDL types it as a wheel (its built-in list of wheels)
  bool sdl_other_type = false;  // SDL types it as something else: flight stick, throttle, guitar...
  bool xbox_route = false;      // read through XInput / WGI / GameInput: an Xbox-mode wheel is a pad
  bool virtual_device = false;  // SDL's virtual driver
  bool gamepad = false;         // SDL has a gamepad layout for it
};

enum class DeviceKind : uint8_t {
  kOther,                  // not ours: a pad (the gamepad path), or nothing usable
  kWheel,                  // open as a wheel
  kWheelIfForceFeedback,   // open as a wheel if it has a constant force and an axis; else not ours
  kPedals,                 // a separate pedal set: joined to the wheel
};
struct DeviceClass {
  DeviceKind kind;
  const char* reason;  // for the Wheel: log line
};
DeviceClass ClassifyDevice(const DeviceFacts& facts);

/// The log line for a joystick that is neither a pad nor a wheel, in the player's words.
std::string NotRecognizedMessage(std::string_view name);

// --- Buttons and pedals ---------------------------------------------------------------------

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
