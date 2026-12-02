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
REXCVAR_DEFINE_INT32(wheel_steering_axis, 0, "Input", "The wheel's steering axis");
REXCVAR_DEFINE_INT32(wheel_throttle_axis, 1, "Input", "The throttle pedal's axis, -1 for none");
REXCVAR_DEFINE_INT32(wheel_brake_axis, 2, "Input", "The brake pedal's axis, -1 for none");
REXCVAR_DEFINE_INT32(wheel_clutch_axis, 3, "Input", "The clutch pedal's axis, -1 for none");
REXCVAR_DEFINE_INT32(wheel_handbrake_axis, -1, "Input", "The handbrake's axis, -1 for none");
REXCVAR_DEFINE_INT32(wheel_pedals_inverted, -1, "Input",
                     "Pedal direction: 0 low at rest, 1 high at rest, -1 from where each rests")
    .range(-1, 1);
REXCVAR_DEFINE_STRING(wheel_buttons, "a=0,b=1,x=2,y=3,rb=4,lb=5,back=8,start=9,rthumb=10,lthumb=11",
                      "Input", "The wheel's buttons for the guest's: name=button number");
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
// A raw value this far off centre at rest means the axis is a pedal that rests at an end.
constexpr int kPedalRestThreshold = 16384;
constexpr int kLoggedAxisStep = 2048;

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

int GuestButton(std::string_view name) {
  static constexpr struct {
    std::string_view name;
    int button;
  } kButtons[] = {
      {"a", X_INPUT_GAMEPAD_A},
      {"b", X_INPUT_GAMEPAD_B},
      {"x", X_INPUT_GAMEPAD_X},
      {"y", X_INPUT_GAMEPAD_Y},
      {"lb", X_INPUT_GAMEPAD_LEFT_SHOULDER},
      {"rb", X_INPUT_GAMEPAD_RIGHT_SHOULDER},
      {"back", X_INPUT_GAMEPAD_BACK},
      {"start", X_INPUT_GAMEPAD_START},
      {"lthumb", X_INPUT_GAMEPAD_LEFT_THUMB},
      {"rthumb", X_INPUT_GAMEPAD_RIGHT_THUMB},
      {"up", X_INPUT_GAMEPAD_DPAD_UP},
      {"down", X_INPUT_GAMEPAD_DPAD_DOWN},
      {"left", X_INPUT_GAMEPAD_DPAD_LEFT},
      {"right", X_INPUT_GAMEPAD_DPAD_RIGHT},
  };
  for (const auto& entry : kButtons) {
    if (entry.name == name) {
      return entry.button;
    }
  }
  return 0;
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

bool SdlWheel::IsWheel(SDL_JoystickID instance_id) {
  if (Names(REXCVAR_GET(wheel_device), instance_id)) {
    return true;
  }
  if (SDL_GetJoystickTypeForID(instance_id) != SDL_JOYSTICK_TYPE_WHEEL) {
    return false;
  }
  // A wheel in its Xbox mode already reads as an XInput pad with a wheel's subtype. SDL has no
  // force feedback for it, and its layout is the pad's: left on the gamepad path.
  const std::string backend = BackendOf(SDL_GetJoystickGUIDForID(instance_id));
  return backend != "XInput" && backend != "WGI" && backend != "GameInput";
}

bool SdlWheel::IsPedals(SDL_JoystickID instance_id) {
  return Names(REXCVAR_GET(wheel_pedals_device), instance_id);
}

bool SdlWheel::IsShifter(SDL_JoystickID instance_id) {
  return Names(REXCVAR_GET(wheel_shifter_device), instance_id);
}

std::shared_ptr<SdlWheel> SdlWheel::Open(SDL_JoystickID instance_id, DeviceId id) {
  SDL_Joystick* joystick = SDL_OpenJoystick(instance_id);
  if (!joystick) {
    REXLOG_WARN("Wheel: could not open joystick {}: {}", instance_id, SDL_GetError());
    return nullptr;
  }
  std::shared_ptr<SdlWheel> wheel(new SdlWheel());
  wheel->joystick_ = joystick;
  wheel->instance_id_ = instance_id;
  wheel->id_ = id;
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

  const int buttons = std::max(SDL_GetNumJoystickButtons(joystick), 0);
  wheel->button_map_.assign(static_cast<size_t>(buttons), 0);
  ForEachPair(REXCVAR_GET(wheel_buttons), [&](std::string_view guest, int number) {
    if (number >= 0 && number < buttons) {
      wheel->button_map_[static_cast<size_t>(number)] = GuestButton(guest);
    }
  });
  wheel->gear_buttons_.fill(-1);
  ForEachPair(REXCVAR_GET(wheel_gears), [&](std::string_view gear, int number) {
    const size_t index = gear == "r" ? 0 : static_cast<size_t>(std::atoi(std::string(gear).c_str()));
    if (index < wheel->gear_buttons_.size() && number >= 0) {
      wheel->gear_buttons_[index] = number;
      wheel->has_gears_ = true;
    }
  });

  SDL_Haptic* haptic = SDL_OpenHapticFromJoystick(joystick);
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
    } else {
      SDL_CloseHaptic(haptic);
    }
  }
  REXLOG_INFO(
      "Wheel: \"{}\" ({:04x}:{:04x}, {}), {} axes, {} buttons, {} hats, force feedback: {}{}",
      wheel->name_, wheel->vendor_, wheel->product_, wheel->backend_, SDL_GetNumJoystickAxes(joystick),
      buttons, SDL_GetNumJoystickHats(joystick), wheel->haptic_ ? "yes" : "no",
      wheel->haptic_ ? "" : (std::string(" (") + SDL_GetError() + ")").c_str());
  return wheel;
}

SdlWheel::~SdlWheel() = default;

void SdlWheel::SetPedals(SDL_Joystick* joystick) {
  pedals_ = joystick;
  pedal_axes_ = {};
}

void SdlWheel::SetShifter(SDL_Joystick* joystick) {
  shifter_ = joystick;
}

void SdlWheel::ForgetDevice(SDL_Joystick* joystick) {
  if (pedals_ == joystick) {
    pedals_ = nullptr;
    pedal_axes_ = {};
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

float SdlWheel::ReadPedal(SDL_Joystick* joystick, int axis, PedalAxis& pedal) const {
  if (axis < 0 || !joystick) {
    return 0.0f;
  }
  const int raw = SDL_GetJoystickAxis(joystick, axis);
  if (!pedal.known) {
    Sint16 rest = 0;
    if (!SDL_GetJoystickAxisInitialState(joystick, axis, &rest)) {
      return 0.0f;
    }
    const int setting = REXCVAR_GET(wheel_pedals_inverted);
    pedal.inverted = setting < 0 ? rest > kPedalRestThreshold : setting == 1;
    pedal.known = true;
    REXLOG_INFO("Wheel: pedal axis {} rests at {}: {}.", axis, static_cast<int>(rest),
                pedal.inverted ? "high at rest" : "low at rest");
  }
  const float full = (static_cast<float>(raw) + 32768.0f) / 65535.0f;
  return std::clamp(pedal.inverted ? 1.0f - full : full, 0.0f, 1.0f);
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
  if (REXCVAR_GET(input_wheel_log)) {
    LogChanges(joystick_);
  }

  const int steering = SDL_GetJoystickAxis(joystick_, REXCVAR_GET(wheel_steering_axis));
  gamepad->thumb_lx = static_cast<int16_t>(std::max(steering, -32767));

  SDL_Joystick* pedals = pedals_ ? pedals_ : joystick_;
  const auto to_stick = [](float value) { return static_cast<int16_t>(value * 32767.0f); };
  gamepad->right_trigger = static_cast<uint8_t>(
      ReadPedal(pedals, REXCVAR_GET(wheel_throttle_axis), pedal_axes_[kPedalThrottle]) * 255.0f);
  gamepad->left_trigger = static_cast<uint8_t>(
      ReadPedal(pedals, REXCVAR_GET(wheel_brake_axis), pedal_axes_[kPedalBrake]) * 255.0f);
  gamepad->thumb_ry =
      to_stick(ReadPedal(pedals, REXCVAR_GET(wheel_clutch_axis), pedal_axes_[kPedalClutch]));
  gamepad->thumb_ly =
      to_stick(ReadPedal(pedals, REXCVAR_GET(wheel_handbrake_axis), pedal_axes_[kPedalHandbrake]));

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
    }
  }
  if (!active) {
    if (!holding_) {
      SDL_StopHapticEffects(haptic_);
      holding_ = true;
    }
    return;
  }
  const bool resume = holding_;
  holding_ = false;
  for (size_t i = 0; i < slots.size(); i++) {
    const Slot& wanted = slots[i];
    Slot& sent = slots_[i];  // sdl_id and running are Flush's alone
    if (!wanted.used) {
      continue;
    }
    if (sent.sdl_id < 0 || wanted.changed) {
      SDL_HapticEffect effect = ToSdlEffect(wanted.effect);
      if (sent.sdl_id < 0) {
        sent.sdl_id = SDL_CreateHapticEffect(haptic_, &effect);
        if (sent.sdl_id < 0) {
          // A wheel without inertia, say: the other effects go on without it.
          REXLOG_WARN("Wheel: effect {} (type {}) not created: {}", i,
                      static_cast<uint32_t>(wanted.effect.type), SDL_GetError());
          std::lock_guard guard(effects_mutex_);
          slots_[i].used = false;
          continue;
        }
        sent.running = false;
      } else if (!SDL_UpdateHapticEffect(haptic_, sent.sdl_id, &effect)) {
        REXLOG_WARN("Wheel: effect {} not updated: {}", i, SDL_GetError());
      }
    }
    if (wanted.run && (!sent.running || resume)) {
      sent.running = SDL_RunHapticEffect(haptic_, sent.sdl_id, 1);
    } else if (!wanted.run && sent.running) {
      SDL_StopHapticEffect(haptic_, sent.sdl_id);
      sent.running = false;
    }
  }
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
