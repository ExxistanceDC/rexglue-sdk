/**
 * @file        input/sdl/sdl_wheel.cpp
 * @brief       A PC racing wheel as an Xbox 360 force-feedback wheel.
 *
 * What the guest reads (Forza Motorsport 4's wheel layout, the FM4 project's research note on
 * racing wheels): steering on the left stick's X, gas and brake on the triggers, the handbrake on
 * the left stick's Y and the clutch on the right stick's Y, each 0 to full in one direction, and an
 * H-pattern shifter on the right stick's X: -1 reverse, 0 neutral, 1-8 the gear. The capabilities
 * say which of them exist: the left stick's X reads 900 for a 900-degree wheel, the right stick's X
 * holds the number of gears in its high byte when there is a shifter.
 *
 * Which joystick axis and button is which comes from the settings the user set, else from the
 * wheel's known layout (rex/input/wheel_layout.h), else from the generic one; a layout places the
 * axes by what the device says they are (ReadAxisUsages), or by number when that can't be read. A
 * separate pedal set, when one is joined, gives the pedals.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/input/sdl/sdl_wheel.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string_view>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(wheel_device, "", "Input",
                      "A wheel SDL does not know as one, as vendor:product in hex (046d:c24f)");
REXCVAR_DEFINE_STRING(wheel_pedals_device, "", "Input",
                      "A separate pedal set, as vendor:product in hex; empty: on the wheel");
REXCVAR_DEFINE_STRING(wheel_shifter_device, "", "Input",
                      "A separate shifter, as vendor:product in hex; empty: on the wheel");
REXCVAR_DEFINE_INT32(wheel_steering_axis, 0, "Input",
                     "The wheel's steering axis; unset: the known wheel's");
REXCVAR_DEFINE_INT32(wheel_throttle_axis, 1, "Input",
                     "The throttle pedal's axis, -1 for none; unset: the known wheel's");
REXCVAR_DEFINE_INT32(wheel_brake_axis, 2, "Input",
                     "The brake pedal's axis, -1 for none; unset: the known wheel's");
REXCVAR_DEFINE_INT32(wheel_clutch_axis, 3, "Input",
                     "The clutch pedal's axis, -1 for none; unset: the known wheel's");
REXCVAR_DEFINE_INT32(wheel_handbrake_axis, -1, "Input",
                     "The handbrake's axis, -1 for none; unset: the known wheel's");
REXCVAR_DEFINE_INT32(wheel_pedals_inverted, -1, "Input",
                     "Pedal direction: 0 low at rest, 1 high at rest, -1 the known wheel's or from "
                     "where each rests")
    .range(-1, 1);
REXCVAR_DEFINE_STRING(wheel_buttons, "a=0,b=1,x=2,y=3,rb=4,lb=5,back=8,start=9,rthumb=10,lthumb=11",
                      "Input",
                      "The wheel's buttons for the guest's: name=button number; unset: the known "
                      "wheel's");
REXCVAR_DEFINE_STRING(wheel_gears, "", "Input",
                      "An H-pattern shifter's buttons: r=button,1=button,2=button...; empty: none");
REXCVAR_DEFINE_INT32(wheel_force_strength, 100, "Input",
                     "All force feedback on the wheel, in percent")
    .range(0, 100);
REXCVAR_DEFINE_BOOL(wheel_force_invert, false, "Input",
                    "Turn the force the other way, for a wheel that pulls away from centre");
REXCVAR_DEFINE_BOOL(wheel_900_degrees, true, "Input",
                    "Tell the guest it is a 900-degree wheel; off, a 270-degree one");
REXCVAR_DECLARE(bool, input_wheel_log);

namespace rex::input::sdl {

namespace {

constexpr uint16_t kCapsDegrees900 = 900;
constexpr uint16_t kCapsDegreesSmall = 270;
constexpr size_t kPedalThrottle = 0, kPedalBrake = 1, kPedalClutch = 2, kPedalHandbrake = 3;
constexpr const char* kPedalNames[] = {"gas", "brake", "clutch", "handbrake"};
constexpr int kLoggedAxisStep = 2048;
// A pedal still in the middle this long after the wheel opened is reported once.
constexpr uint64_t kPedalWaitReportMs = 10000;
// How often Flush asks the wheel whether the effects it was told to run still play, and how long
// a failed effect waits before it is created again.
constexpr uint64_t kStatusCheckMs = 1000;
constexpr uint64_t kCreateRetryMs = 2000;

bool ParseVendorProduct(std::string_view text, uint16_t* vendor, uint16_t* product) {
  const size_t colon = text.find(':');
  if (colon == std::string_view::npos) {
    return false;
  }
  *vendor = static_cast<uint16_t>(std::strtoul(std::string(text.substr(0, colon)).c_str(), nullptr, 16));
  *product = static_cast<uint16_t>(std::strtoul(std::string(text.substr(colon + 1)).c_str(), nullptr, 16));
  return true;
}

bool Names(const std::string& setting, SDL_JoystickID instance_id) {
  uint16_t vendor = 0, product = 0;
  return !setting.empty() && ParseVendorProduct(setting, &vendor, &product) &&
         SDL_GetJoystickVendorForID(instance_id) == vendor &&
         SDL_GetJoystickProductForID(instance_id) == product;
}

// As sdl_input_driver.cpp's BackendName: byte 14 of the GUID is the joystick driver's letter.
std::string BackendOf(SDL_GUID guid) {
  switch (guid.data[14]) {
    case 'x':
      return "XInput";
    case 'r':
      return "RawInput";
    case 'h':
      return "HIDAPI";
    case 'w':
      return "WGI";
    case 'g':
      return "GameInput";
    case 'v':
      return "Virtual";
    case 0:
      return "system";
    default:
      return std::string("'") + static_cast<char>(guid.data[14]) + "'";
  }
}

bool IsXboxClassBackend(const std::string& backend) {
  return backend == "XInput" || backend == "WGI" || backend == "GameInput";
}

// The route SDL reads a device through, for the known layouts' axis numbers: its HIDAPI driver,
// else the system's own (DirectInput on Windows, evdev on Linux).
wheel::Route RouteOf(const std::string& backend) {
  if (backend == "HIDAPI") {
    return wheel::Route::kHidapi;
  }
#if defined(_WIN32)
  return wheel::Route::kDirectInput;
#else
  return wheel::Route::kEvdev;
#endif
}

// The joystick's axes as the device describes them, in SDL's order; empty (with the reason in
// *note) when they can't be read or don't match the axes SDL has.
std::vector<wheel::AxisUsage> DescribedAxes(SDL_Joystick* joystick, std::string* note) {
  const std::string backend = BackendOf(SDL_GetJoystickGUID(joystick));
  if (backend != "system") {
    *note = "SDL reads it through its " + backend + " driver, which numbers the axes itself";
    return {};
  }
  const char* path = SDL_GetJoystickPath(joystick);
  std::vector<wheel::AxisUsage> usages = ReadAxisUsages(
      path, SDL_GetJoystickVendor(joystick), SDL_GetJoystickProduct(joystick), note);
  const int axes = SDL_GetNumJoystickAxes(joystick);
  if (usages.empty()) {
    *note += ", no axes listed";
    return {};
  }
  if (static_cast<int>(usages.size()) != axes) {
    *note += ", " + std::to_string(usages.size()) + " axes where SDL has " + std::to_string(axes);
    return {};
  }
  return usages;
}

void LogDescribedAxes(const char* what, const std::vector<wheel::AxisUsage>& usages,
                      const std::string& note) {
  if (usages.empty()) {
    REXLOG_INFO("Wheel: the {}'s axes could not be read ({}); the layout's axis numbers are used.",
                what, note);
  } else {
    REXLOG_INFO("Wheel: the {}'s axes as it describes them ({}): {}.", what, note,
                wheel::DescribeUsages(usages));
  }
}

// Calls `use(name, number)` per "name=number" of a comma-separated list.
template <typename Use>
void ForEachPair(std::string_view list, Use use) {
  while (!list.empty()) {
    const size_t comma = list.find(',');
    const std::string_view item = list.substr(0, comma);
    const size_t equals = item.find('=');
    if (equals != std::string_view::npos) {
      use(item.substr(0, equals), std::atoi(std::string(item.substr(equals + 1)).c_str()));
    }
    list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
  }
}

// A setting the user set (config file, environment, command line or at run time) wins over the
// wheel's known layout; one left at its default does not.
bool UserSet(std::string_view name) {
  return rex::cvar::GetFlagSource(name) != rex::cvar::Source::kDefault;
}

int Scaled(int value) {
  return value * std::clamp(REXCVAR_GET(wheel_force_strength), 0, 100) / 100;
}

// The guest's bytes in SDL's 16-bit ranges: full scale 127 to 32767, 255 to 65535.
Sint16 ToSdlSigned(int value) {
  return static_cast<Sint16>(std::clamp(Scaled(value) * 258, -32767, 32767));
}
Uint16 ToSdlUnsigned(int value) {
  return static_cast<Uint16>(std::clamp(value * 257, 0, 65535));
}

Uint32 SdlFeatureOf(WheelEffectType type) {
  switch (type) {
    case WheelEffectType::kConstant:
      return SDL_HAPTIC_CONSTANT;
    case WheelEffectType::kSpring:
      return SDL_HAPTIC_SPRING;
    case WheelEffectType::kDamper:
      return SDL_HAPTIC_DAMPER;
    case WheelEffectType::kInertia:
      return SDL_HAPTIC_INERTIA;
    case WheelEffectType::kFriction:
      return SDL_HAPTIC_FRICTION;
  }
  return 0;
}

const char* TypeName(WheelEffectType type) {
  switch (type) {
    case WheelEffectType::kConstant:
      return "constant force";
    case WheelEffectType::kSpring:
      return "spring";
    case WheelEffectType::kDamper:
      return "damper";
    case WheelEffectType::kInertia:
      return "inertia";
    case WheelEffectType::kFriction:
      return "friction";
  }
  return "?";
}

std::string FeatureList(Uint32 features) {
  std::string out;
  const auto add = [&](Uint32 bit, const char* name) {
    if (features & bit) {
      out += out.empty() ? "" : ", ";
      out += name;
    }
  };
  add(SDL_HAPTIC_CONSTANT, "constant");
  add(SDL_HAPTIC_SPRING, "spring");
  add(SDL_HAPTIC_DAMPER, "damper");
  add(SDL_HAPTIC_INERTIA, "inertia");
  add(SDL_HAPTIC_FRICTION, "friction");
  add(SDL_HAPTIC_GAIN, "gain");
  add(SDL_HAPTIC_AUTOCENTER, "autocentre");
  add(SDL_HAPTIC_STATUS, "status");
  return out;
}

SDL_HapticEffect ToSdlEffect(const WheelEffect& effect) {
  SDL_HapticEffect out = {};
  const int gain = std::clamp(effect.gain, 0, 255);
  if (effect.type == WheelEffectType::kConstant) {
    const int magnitude = effect.magnitude * gain / 255;
    out.type = SDL_HAPTIC_CONSTANT;
    out.constant.type = SDL_HAPTIC_CONSTANT;
    out.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
    out.constant.length = SDL_HAPTIC_INFINITY;
    out.constant.level = ToSdlSigned(REXCVAR_GET(wheel_force_invert) ? -magnitude : magnitude);
    return out;
  }
  Uint16 type = SDL_HAPTIC_SPRING;
  switch (effect.type) {
    case WheelEffectType::kDamper:
      type = SDL_HAPTIC_DAMPER;
      break;
    case WheelEffectType::kInertia:
      type = SDL_HAPTIC_INERTIA;
      break;
    case WheelEffectType::kFriction:
      type = SDL_HAPTIC_FRICTION;
      break;
    default:
      break;
  }
  out.type = type;
  out.condition.type = type;
  out.condition.direction.type = SDL_HAPTIC_STEERING_AXIS;
  out.condition.length = SDL_HAPTIC_INFINITY;
  out.condition.right_sat[0] = ToSdlUnsigned(effect.saturation_positive);
  out.condition.left_sat[0] = ToSdlUnsigned(effect.saturation_negative);
  out.condition.right_coeff[0] = ToSdlSigned(effect.coefficient_positive * gain / 255);
  out.condition.left_coeff[0] = ToSdlSigned(effect.coefficient_negative * gain / 255);
  out.condition.deadband[0] = ToSdlUnsigned(effect.dead_band);
  return out;
}

}  // namespace

wheel::DeviceClass SdlWheel::Classify(SDL_JoystickID instance_id) {
  if (Names(REXCVAR_GET(wheel_device), instance_id)) {
    return {wheel::DeviceKind::kWheel, "named by wheel_device"};
  }
  if (Names(REXCVAR_GET(wheel_pedals_device), instance_id)) {
    return {wheel::DeviceKind::kPedals, "named by wheel_pedals_device"};
  }
  const SDL_JoystickType type = SDL_GetJoystickTypeForID(instance_id);
  const std::string backend = BackendOf(SDL_GetJoystickGUIDForID(instance_id));
  const char* name = SDL_GetJoystickNameForID(instance_id);
  wheel::DeviceFacts facts;
  facts.vendor = SDL_GetJoystickVendorForID(instance_id);
  facts.product = SDL_GetJoystickProductForID(instance_id);
  facts.name = name ? name : "";
  facts.sdl_wheel = type == SDL_JOYSTICK_TYPE_WHEEL;
  facts.sdl_other_type = type != SDL_JOYSTICK_TYPE_WHEEL && type != SDL_JOYSTICK_TYPE_UNKNOWN;
  // A wheel in its Xbox mode already reads as an XInput pad with a wheel's subtype. SDL has no
  // force feedback for it, and its layout is the pad's: left on the gamepad path.
  facts.xbox_route = IsXboxClassBackend(backend);
  facts.virtual_device = backend == "Virtual";
  facts.gamepad = SDL_IsGamepad(instance_id);
  return wheel::ClassifyDevice(facts);
}

bool SdlWheel::IsWheel(SDL_JoystickID instance_id) {
  return Classify(instance_id).kind == wheel::DeviceKind::kWheel;
}

bool SdlWheel::IsXboxModeWheel(SDL_JoystickID instance_id) {
  return SDL_GetJoystickTypeForID(instance_id) == SDL_JOYSTICK_TYPE_WHEEL &&
         IsXboxClassBackend(BackendOf(SDL_GetJoystickGUIDForID(instance_id)));
}

bool SdlWheel::IsPedals(SDL_JoystickID instance_id) {
  return Classify(instance_id).kind == wheel::DeviceKind::kPedals;
}

bool SdlWheel::IsShifter(SDL_JoystickID instance_id) {
  return Names(REXCVAR_GET(wheel_shifter_device), instance_id);
}

std::shared_ptr<SdlWheel> SdlWheel::Open(SDL_JoystickID instance_id, DeviceId id,
                                         bool require_force_feedback, const char* reason) {
  SDL_Joystick* joystick = SDL_OpenJoystick(instance_id);
  if (!joystick) {
    REXLOG_WARN("Wheel: could not open joystick {}: {}", instance_id, SDL_GetError());
    return nullptr;
  }
  std::shared_ptr<SdlWheel> wheel(new SdlWheel());
  wheel->joystick_ = joystick;
  wheel->instance_id_ = instance_id;
  wheel->id_ = id;
  wheel->opened_ms_ = SDL_GetTicks();
  const char* name = SDL_GetJoystickName(joystick);
  wheel->name_ = name ? name : "";
  const char* path = SDL_GetJoystickPath(joystick);
  wheel->path_ = path ? path : "";
  const SDL_GUID guid = SDL_GetJoystickGUID(joystick);
  char guid_text[33] = {};
  SDL_GUIDToString(guid, guid_text, static_cast<int>(sizeof(guid_text)));
  wheel->guid_ = guid_text;
  wheel->backend_ = BackendOf(guid);
  wheel->vendor_ = SDL_GetJoystickVendor(joystick);
  wheel->product_ = SDL_GetJoystickProduct(joystick);
  wheel->layout_ = wheel::FindLayout(wheel->vendor_, wheel->product_, RouteOf(wheel->backend_));

  SDL_Haptic* haptic = SDL_OpenHapticFromJoystick(joystick);
  std::string haptic_note;
  if (haptic) {
    const Uint32 features = SDL_GetHapticFeatures(haptic);
    if (features & SDL_HAPTIC_CONSTANT) {
      // The guest builds its own centring spring: the wheel's own would fight it.
      if (features & SDL_HAPTIC_AUTOCENTER) {
        SDL_SetHapticAutocenter(haptic, 0);
      }
      if (features & SDL_HAPTIC_GAIN) {
        SDL_SetHapticGain(haptic, 100);
      }
      wheel->haptic_ = haptic;
      wheel->features_ = features;
      haptic_note = " (" + FeatureList(features) + ")";
    } else {
      haptic_note = " (no constant force; it has " + FeatureList(features) + ")";
      SDL_CloseHaptic(haptic);
    }
  } else {
    haptic_note = std::string(" (") + SDL_GetError() + ")";
  }
  const int axis_count = SDL_GetNumJoystickAxes(joystick);
  if (require_force_feedback && (!wheel->haptic_ || axis_count < 1)) {
    REXLOG_INFO("Wheel: \"{}\" ({:04x}:{:04x}, {}) looked at as a wheel ({}): {}, so not one.",
                wheel->name_, wheel->vendor_, wheel->product_, wheel->backend_, reason,
                axis_count < 1 ? std::string("no axes") : "no force feedback" + haptic_note);
    wheel->Close();
    return nullptr;
  }
  REXLOG_INFO(
      "Wheel: \"{}\" ({:04x}:{:04x}, {}), {} axes, {} buttons, {} hats, force feedback: {}{}; "
      "opened as a wheel: {}.",
      wheel->name_, wheel->vendor_, wheel->product_, wheel->backend_, axis_count,
      SDL_GetNumJoystickButtons(joystick), SDL_GetNumJoystickHats(joystick),
      wheel->haptic_ ? "yes" : "no", haptic_note, reason);
  std::string note;
  wheel->usages_ = DescribedAxes(joystick, &note);
  LogDescribedAxes("wheel", wheel->usages_, note);
  wheel->ResolveLayout();
  return wheel;
}

SdlWheel::~SdlWheel() = default;

void SdlWheel::ResolveLayout() {
  settings_generation_ = rex::cvar::ValueGeneration();
  const wheel::Layout& layout = layout_ ? *layout_ : wheel::GenericLayout();
  // The steering from the wheel; the pedals from a separate pedal set when one is joined.
  const wheel::AxisPick wheel_axes = wheel::PickAxes(layout, usages_);
  const wheel::Layout& pedal_layout =
      pedals_ ? (pedals_layout_ ? *pedals_layout_ : wheel::GenericPedalsLayout()) : layout;
  const wheel::AxisPick pedal_axes =
      pedals_ ? wheel::PickAxes(pedal_layout, pedals_usages_) : wheel_axes;
  std::string overridden;
  const auto pick = [&](std::string_view setting, int value, int from_layout) {
    if (!UserSet(setting)) {
      return from_layout;
    }
    overridden += overridden.empty() ? "" : ", ";
    overridden += setting;
    return value;
  };
  steering_axis_ =
      pick("wheel_steering_axis", REXCVAR_GET(wheel_steering_axis), wheel_axes.steering);
  const int axes[4] = {
      pick("wheel_throttle_axis", REXCVAR_GET(wheel_throttle_axis), pedal_axes.throttle),
      pick("wheel_brake_axis", REXCVAR_GET(wheel_brake_axis), pedal_axes.brake),
      pick("wheel_clutch_axis", REXCVAR_GET(wheel_clutch_axis), pedal_axes.clutch),
      pick("wheel_handbrake_axis", REXCVAR_GET(wheel_handbrake_axis), pedal_axes.handbrake),
  };
  const std::string buttons = UserSet("wheel_buttons") ? REXCVAR_GET(wheel_buttons) : layout.buttons;
  if (UserSet("wheel_buttons")) {
    overridden += overridden.empty() ? "wheel_buttons" : ", wheel_buttons";
  }
  const int setting = REXCVAR_GET(wheel_pedals_inverted);
  if (UserSet("wheel_pedals_inverted") && setting >= 0) {
    overridden += overridden.empty() ? "wheel_pedals_inverted" : ", wheel_pedals_inverted";
  }
  // Any setting moves the generation; only a change of the wheel's own ones starts over (a pedal
  // decides its direction again from its next reading at an end).
  std::string key = std::to_string(steering_axis_);
  for (int axis : axes) {
    key += "," + std::to_string(axis);
  }
  key += "|" + buttons + "|" + std::to_string(setting) + "|" + REXCVAR_GET(wheel_gears);
  if (key == resolved_key_) {
    return;
  }
  resolved_key_ = key;
  for (size_t i = 0; i < pedal_axes_.size(); i++) {
    PedalAxis& pedal = pedal_axes_[i];
    pedal.axis = axes[i];
    pedal.reader.Configure(setting, pedal_layout.pedals);
    pedal.waiting_logged = false;
  }

  const int button_count = std::max(SDL_GetNumJoystickButtons(joystick_), 0);
  button_map_ = wheel::ParseButtonMap(buttons, button_count);
  gear_buttons_.fill(-1);
  has_gears_ = false;
  ForEachPair(REXCVAR_GET(wheel_gears), [&](std::string_view gear, int number) {
    const size_t index = gear == "r" ? 0 : static_cast<size_t>(std::atoi(std::string(gear).c_str()));
    if (index < gear_buttons_.size() && number >= 0) {
      gear_buttons_[index] = number;
      has_gears_ = true;
    }
  });
  std::string pedals_note;
  if (pedals_) {
    pedals_note = "; pedals from \"" + pedals_name_ + "\" (" + pedal_layout.name + ", " +
                  (pedal_axes.by_usage ? "by what its axes are" : "by axis number") + ")";
  }
  REXLOG_INFO(
      "Wheel: layout \"{}\"{}: steering axis {}, gas {}, brake {}, clutch {}, handbrake {} ({}){}; "
      "buttons {}{}{}",
      layout.name, layout_ ? "" : " (not a known wheel)", steering_axis_, axes[0], axes[1], axes[2],
      axes[3], wheel_axes.by_usage ? "by what its axes are" : "by axis number", pedals_note,
      buttons, overridden.empty() ? "" : "; set by the user: ", overridden);
  REXLOG_INFO("Wheel: the \"{}\" layout's source: {}.", layout.name, layout.source);
}

void SdlWheel::SetPedals(SDL_Joystick* joystick) {
  if (pedals_ == joystick) {
    return;  // already joined: the pedals keep their direction
  }
  pedals_ = joystick;
  pedals_layout_ = nullptr;
  pedals_usages_.clear();
  pedals_name_.clear();
  if (joystick) {
    const char* name = SDL_GetJoystickName(joystick);
    pedals_name_ = name ? name : "";
    const std::string backend = BackendOf(SDL_GetJoystickGUID(joystick));
    pedals_layout_ = wheel::FindLayout(SDL_GetJoystickVendor(joystick),
                                       SDL_GetJoystickProduct(joystick), RouteOf(backend));
    std::string note;
    pedals_usages_ = DescribedAxes(joystick, &note);
    LogDescribedAxes("pedal set", pedals_usages_, note);
  }
  settings_generation_ = ~0ull;  // the pedals decide their direction again
  resolved_key_.clear();
}

void SdlWheel::SetShifter(SDL_Joystick* joystick) {
  shifter_ = joystick;
}

void SdlWheel::ForgetDevice(SDL_Joystick* joystick) {
  if (pedals_ == joystick) {
    SetPedals(nullptr);
  }
  if (shifter_ == joystick) {
    shifter_ = nullptr;
  }
}

void SdlWheel::FillInfo(DeviceInfo* info) const {
  info->id = id_;
  info->name = name_;
  info->guid = guid_;
  info->subtype = XINPUT_DEVSUBTYPE_WHEEL;
  info->synthetic = false;
  info->vendor = vendor_;
  info->product = product_;
  info->backend = backend_;
  info->path = path_;
  info->force_feedback = haptic_ != nullptr;
}

void SdlWheel::FillCapabilities(X_INPUT_CAPABILITIES* caps) const {
  *caps = {};
  caps->type = XINPUT_DEVTYPE_GAMEPAD;
  caps->sub_type = XINPUT_DEVSUBTYPE_WHEEL;
  caps->flags = haptic_ ? X_INPUT_CAPS_FFB_SUPPORTED : 0;
  caps->gamepad.buttons = 0xF3FF;
  caps->gamepad.left_trigger = 0xFF;
  caps->gamepad.right_trigger = 0xFF;
  caps->gamepad.thumb_lx = REXCVAR_GET(wheel_900_degrees) ? kCapsDegrees900 : kCapsDegreesSmall;
  if (has_gears_) {
    int gears = 0;
    for (size_t i = 1; i < gear_buttons_.size(); i++) {
      if (gear_buttons_[i] >= 0) {
        gears = static_cast<int>(i);
      }
    }
    caps->gamepad.thumb_rx = static_cast<int16_t>(gears << 8);
  }
}

float SdlWheel::ReadPedal(SDL_Joystick* joystick, size_t which) {
  PedalAxis& pedal = pedal_axes_[which];
  if (pedal.axis < 0 || !joystick || pedal.axis >= SDL_GetNumJoystickAxes(joystick)) {
    return 0.0f;
  }
  const int raw = SDL_GetJoystickAxis(joystick, pedal.axis);
  bool decided = false;
  const float value = pedal.reader.Read(raw, &decided);
  const uint64_t since_open = SDL_GetTicks() - opened_ms_;
  if (decided) {
    const char* how = "";
    switch (pedal.reader.decided()) {
      case wheel::PedalReader::Decided::kBySetting:
        how = "wheel_pedals_inverted";
        break;
      case wheel::PedalReader::Decided::kByTable:
        how = pedal.reader.against_table()
                  ? "the known wheel's rule; it was read at the pressed end, held down at start?"
                  : "the known wheel's rule, matching the reading";
        break;
      default:
        how = "from that reading";
        break;
    }
    REXLOG_INFO("Wheel: {} pedal (axis {}) first read {} at an end, {} ms after the wheel opened: "
                "rests {}, read {} ({}).",
                kPedalNames[which], pedal.axis, pedal.reader.rest(), since_open,
                pedal.reader.inverted() ? "high" : "low",
                pedal.reader.inverted() ? "inverted" : "as is", how);
  } else if (pedal.reader.decided() == wheel::PedalReader::Decided::kNotYet &&
             !pedal.waiting_logged && since_open >= kPedalWaitReportMs) {
    pedal.waiting_logged = true;
    REXLOG_WARN("Wheel: {} pedal (axis {}) still reads {}, the middle, {} ms after the wheel "
                "opened; it reads released until it is seen at an end (combined pedals in the "
                "wheel's software, or not a pedal axis?).",
                kPedalNames[which], pedal.axis, raw, since_open);
  }
  return value;
}

void SdlWheel::LogChanges(SDL_Joystick* joystick) {
  const int axes = std::max(SDL_GetNumJoystickAxes(joystick), 0);
  logged_axes_.resize(static_cast<size_t>(axes), 0);
  for (int i = 0; i < axes; i++) {
    const int16_t value = SDL_GetJoystickAxis(joystick, i);
    int16_t& logged = logged_axes_[static_cast<size_t>(i)];
    if (std::abs(static_cast<int>(value) - logged) >= kLoggedAxisStep) {
      REXLOG_INFO("[wheel] axis {} = {}", i, static_cast<int>(value));
      logged = value;
    }
  }
  const int buttons = std::max(SDL_GetNumJoystickButtons(joystick), 0);
  logged_buttons_.resize(static_cast<size_t>(buttons), false);
  for (int i = 0; i < buttons; i++) {
    const bool down = SDL_GetJoystickButton(joystick, i);
    if (down != logged_buttons_[static_cast<size_t>(i)]) {
      REXLOG_INFO("[wheel] button {} {}", i, down ? "down" : "up");
      logged_buttons_[static_cast<size_t>(i)] = down;
    }
  }
}

void SdlWheel::ReadState(X_INPUT_GAMEPAD* gamepad) {
  *gamepad = {};
  if (settings_generation_ != rex::cvar::ValueGeneration()) {
    ResolveLayout();
  }
  if (REXCVAR_GET(input_wheel_log)) {
    LogChanges(joystick_);
  }

  const int steering = steering_axis_ >= 0 ? SDL_GetJoystickAxis(joystick_, steering_axis_) : 0;
  gamepad->thumb_lx = static_cast<int16_t>(std::max(steering, -32767));

  SDL_Joystick* pedals = pedals_ ? pedals_ : joystick_;
  const auto to_stick = [](float value) { return static_cast<int16_t>(value * 32767.0f); };
  gamepad->right_trigger = static_cast<uint8_t>(ReadPedal(pedals, kPedalThrottle) * 255.0f);
  gamepad->left_trigger = static_cast<uint8_t>(ReadPedal(pedals, kPedalBrake) * 255.0f);
  gamepad->thumb_ry = to_stick(ReadPedal(pedals, kPedalClutch));
  gamepad->thumb_ly = to_stick(ReadPedal(pedals, kPedalHandbrake));

  uint16_t buttons = 0;
  for (size_t i = 0; i < button_map_.size(); i++) {
    if (button_map_[i] != 0 && SDL_GetJoystickButton(joystick_, static_cast<int>(i))) {
      buttons = static_cast<uint16_t>(buttons | button_map_[i]);
    }
  }
  if (SDL_GetNumJoystickHats(joystick_) > 0) {
    const Uint8 hat = SDL_GetJoystickHat(joystick_, 0);
    if (hat & SDL_HAT_UP) buttons |= X_INPUT_GAMEPAD_DPAD_UP;
    if (hat & SDL_HAT_DOWN) buttons |= X_INPUT_GAMEPAD_DPAD_DOWN;
    if (hat & SDL_HAT_LEFT) buttons |= X_INPUT_GAMEPAD_DPAD_LEFT;
    if (hat & SDL_HAT_RIGHT) buttons |= X_INPUT_GAMEPAD_DPAD_RIGHT;
  }
  gamepad->buttons = buttons;

  if (has_gears_) {
    SDL_Joystick* shifter = shifter_ ? shifter_ : joystick_;
    int16_t gear = 0;
    if (gear_buttons_[0] >= 0 && SDL_GetJoystickButton(shifter, gear_buttons_[0])) {
      gear = -1;
    }
    for (size_t i = 1; i < gear_buttons_.size(); i++) {
      if (gear_buttons_[i] >= 0 && SDL_GetJoystickButton(shifter, gear_buttons_[i])) {
        gear = static_cast<int16_t>(i);
      }
    }
    gamepad->thumb_rx = gear;
  }
}

bool SdlWheel::SetEffect(const WheelEffect& effect) {
  if (!haptic_ || effect.id >= slots_.size()) {
    return false;
  }
  std::lock_guard guard(effects_mutex_);
  Slot& slot = slots_[effect.id];
  const WheelEffect& old = slot.effect;
  const bool same = slot.used && old.type == effect.type && old.gain == effect.gain &&
                    old.magnitude == effect.magnitude &&
                    old.coefficient_positive == effect.coefficient_positive &&
                    old.coefficient_negative == effect.coefficient_negative &&
                    old.saturation_positive == effect.saturation_positive &&
                    old.saturation_negative == effect.saturation_negative &&
                    old.dead_band == effect.dead_band;
  if (same) {
    return false;
  }
  slot.effect = effect;
  slot.used = true;
  slot.changed = true;
  return true;
}

bool SdlWheel::StartEffect(uint32_t effect_id, bool start) {
  if (!haptic_ || effect_id >= slots_.size()) {
    return false;
  }
  std::lock_guard guard(effects_mutex_);
  slots_[effect_id].run = start;
  return true;
}

bool SdlWheel::Reset() {
  if (!haptic_) {
    return false;
  }
  std::lock_guard guard(effects_mutex_);
  reset_ = true;
  for (Slot& slot : slots_) {
    slot.used = false;
    slot.run = false;
    slot.changed = false;
  }
  return true;
}

bool SdlWheel::SetActive(bool active) {
  if (!haptic_) {
    return false;
  }
  std::lock_guard guard(effects_mutex_);
  if (active_ == active) {
    return false;
  }
  active_ = active;
  return true;
}

// A wheel can drop the effects it was told to play without SDL hearing of it: DirectInput stops
// every effect when the device is unacquired (a USB reset, another program taking the device),
// and SDL acquires it again on its next call without starting them. Where the wheel can say what
// it plays, an effect that should run and does not is started again.
void SdlWheel::CheckEffectsPlaying(uint64_t now_ms) {
  if (!(features_ & SDL_HAPTIC_STATUS) || status_unreliable_ ||
      now_ms - status_checked_ms_ < kStatusCheckMs) {
    return;
  }
  status_checked_ms_ = now_ms;
  for (size_t i = 0; i < slots_.size(); i++) {
    Slot& sent = slots_[i];
    if (sent.sdl_id < 0 || !sent.running) {
      continue;
    }
    const int status = SDL_GetHapticEffectStatus(haptic_, sent.sdl_id);
    if (status != 0) {
      sent.restarted = false;  // playing, or the wheel cannot tell (-1)
      continue;
    }
    if (sent.restarted) {
      // Started again a check ago and still "not playing": this driver's answer means nothing.
      status_unreliable_ = true;
      REXLOG_INFO("Wheel: the wheel reports effects as stopped right after they start; no longer "
                  "asking it.");
      return;
    }
    if (SDL_RunHapticEffect(haptic_, sent.sdl_id, 1)) {
      sent.restarted = true;
      REXLOG_WARN("Wheel: effect {} ({}) had stopped on the wheel; started again.", i,
                  TypeName(sent.effect.type));
    } else {
      sent.running = false;
      REXLOG_WARN("Wheel: effect {} ({}) had stopped on the wheel and did not start again: {}", i,
                  TypeName(sent.effect.type), SDL_GetError());
    }
  }
}

void SdlWheel::Flush() {
  flush_queued_ = false;
  if (!haptic_) {
    return;
  }
  bool reset = false;
  bool active = true;
  std::array<Slot, 9> slots;
  {
    std::lock_guard guard(effects_mutex_);
    reset = reset_;
    reset_ = false;
    active = active_;
    slots = slots_;
    for (Slot& slot : slots_) {
      slot.changed = false;
    }
  }
  if (reset) {
    SDL_StopHapticEffects(haptic_);
    for (Slot& slot : slots_) {
      if (slot.sdl_id >= 0) {
        SDL_DestroyHapticEffect(haptic_, slot.sdl_id);
      }
      slot.sdl_id = -1;
      slot.running = false;
      slot.retry_ms = 0;
      slot.restarted = false;
    }
  }
  if (!active) {
    if (!holding_) {
      SDL_StopHapticEffects(haptic_);
      holding_ = true;
      REXLOG_INFO("Wheel: forces held at zero while the game window is inactive.");
    }
    return;
  }
  const bool resume = holding_;
  if (resume) {
    REXLOG_INFO("Wheel: the game window is active again; forces back on.");
  }
  holding_ = false;
  const uint64_t now_ms = SDL_GetTicks();
  for (size_t i = 0; i < slots.size(); i++) {
    const Slot& wanted = slots[i];
    Slot& sent = slots_[i];  // sdl_id, running and the failure state are Flush's alone
    if (!wanted.used) {
      continue;
    }
    const Uint32 feature = SdlFeatureOf(wanted.effect.type);
    if (!(features_ & feature)) {
      // A wheel without inertia, say: the other effects go on without it.
      const uint32_t bit = 1u << (static_cast<uint32_t>(wanted.effect.type) & 31);
      if (!(missing_types_logged_ & bit)) {
        missing_types_logged_ |= bit;
        REXLOG_INFO("Wheel: the wheel has no {} effect; the game's is left out.",
                    TypeName(wanted.effect.type));
      }
      continue;
    }
    if (sent.sdl_id < 0 || wanted.changed) {
      SDL_HapticEffect effect = ToSdlEffect(wanted.effect);
      if (sent.sdl_id < 0) {
        if (now_ms < sent.retry_ms) {
          continue;
        }
        sent.sdl_id = SDL_CreateHapticEffect(haptic_, &effect);
        if (sent.sdl_id < 0) {
          if (!sent.create_failed) {
            REXLOG_WARN("Wheel: effect {} ({}) not created, trying again every {} s: {}", i,
                        TypeName(wanted.effect.type), kCreateRetryMs / 1000, SDL_GetError());
          }
          sent.create_failed = true;
          sent.retry_ms = now_ms + kCreateRetryMs;
          continue;
        }
        if (sent.create_failed) {
          REXLOG_INFO("Wheel: effect {} ({}) created after all.", i, TypeName(wanted.effect.type));
        }
        sent.create_failed = false;
        sent.running = false;
      } else if (!SDL_UpdateHapticEffect(haptic_, sent.sdl_id, &effect)) {
        if (!sent.update_failed) {
          REXLOG_WARN("Wheel: effect {} ({}) not updated: {}", i, TypeName(wanted.effect.type),
                      SDL_GetError());
        }
        sent.update_failed = true;
      } else {
        sent.update_failed = false;
      }
    }
    if (wanted.run && (!sent.running || resume)) {
      sent.running = SDL_RunHapticEffect(haptic_, sent.sdl_id, 1);
      if (!sent.running && !sent.run_failed) {
        REXLOG_WARN("Wheel: effect {} ({}) did not start: {}", i, TypeName(wanted.effect.type),
                    SDL_GetError());
      }
      sent.run_failed = !sent.running;
      sent.restarted = false;
    } else if (!wanted.run && sent.running) {
      if (!SDL_StopHapticEffect(haptic_, sent.sdl_id)) {
        REXLOG_WARN("Wheel: effect {} ({}) did not stop: {}", i, TypeName(wanted.effect.type),
                    SDL_GetError());
      }
      sent.running = false;
    }
  }
  CheckEffectsPlaying(now_ms);
}

void SdlWheel::Close() {
  if (haptic_) {
    SDL_StopHapticEffects(haptic_);
    for (Slot& slot : slots_) {
      if (slot.sdl_id >= 0) {
        SDL_DestroyHapticEffect(haptic_, slot.sdl_id);
        slot.sdl_id = -1;
      }
    }
    SDL_CloseHaptic(haptic_);
    haptic_ = nullptr;
  }
  if (joystick_) {
    SDL_CloseJoystick(joystick_);
    joystick_ = nullptr;
  }
}

}  // namespace rex::input::sdl
