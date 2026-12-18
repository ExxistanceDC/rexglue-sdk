/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <string_view>

#include <rex/assert.h>
#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/input/flags.h>
#include <rex/input/sdl/sdl_input_driver.h>
#include <rex/logging.h>
#include <rex/ui/virtual_key.h>

REXCVAR_DEFINE_STRING(hid_mappings_file, "gamecontrollerdb.txt", "Input",
                      "Path to SDL gamecontroller mappings file");
REXCVAR_DEFINE_BOOL(input_developer_log, false, "Input",
                    "Developer detail in the log for devices that are neither pads nor wheels "
                    "(their GUID, how to add a gamepad layout); off, the player's line only");

namespace rex::input::sdl {

namespace {

// SDL clamps to SDL_MAX_RUMBLE_DURATION_MS, which is not a public constant.
constexpr uint32_t kRumbleDurationMs = 0xFFFF;

// A DualSense's lights are sent again this often while the window is active (another program
// holding the pad may have lit it for its own numbering), and the guest's rumble is mirrored into
// our effects states only while younger than SDL's own rumble expiry.
constexpr uint64_t kLightsRefreshMs = 2000;
constexpr uint64_t kRumbleMirrorMs = 60000;
constexpr uint16_t kVendorSony = 0x054C;
constexpr uint16_t kVendorValve = 0x28DE;     // Steam's virtual pads
constexpr uint16_t kProductDualSenseEdge = 0x0DF2;

const char* JoystickTypeName(SDL_JoystickType t) {
  switch (t) {
    case SDL_JOYSTICK_TYPE_UNKNOWN:
      return "Unknown";
    case SDL_JOYSTICK_TYPE_GAMEPAD:
      return "Gamepad";
    case SDL_JOYSTICK_TYPE_WHEEL:
      return "Wheel";
    case SDL_JOYSTICK_TYPE_ARCADE_STICK:
      return "ArcadeStick";
    case SDL_JOYSTICK_TYPE_FLIGHT_STICK:
      return "FlightStick";
    case SDL_JOYSTICK_TYPE_DANCE_PAD:
      return "DancePad";
    case SDL_JOYSTICK_TYPE_GUITAR:
      return "Guitar";
    case SDL_JOYSTICK_TYPE_DRUM_KIT:
      return "DrumKit";
    case SDL_JOYSTICK_TYPE_ARCADE_PAD:
      return "ArcadePad";
    case SDL_JOYSTICK_TYPE_THROTTLE:
      return "Throttle";
    default:
      return "?";
  }
}

const char* XInputSubTypeName(uint8_t s) {
  switch (s) {
    case XINPUT_DEVSUBTYPE_GAMEPAD:
      return "GAMEPAD";
    case XINPUT_DEVSUBTYPE_WHEEL:
      return "WHEEL";
    case XINPUT_DEVSUBTYPE_ARCADE_STICK:
      return "ARCADE_STICK";
    case XINPUT_DEVSUBTYPE_FLIGHT_STICK:
      return "FLIGHT_STICK";
    case XINPUT_DEVSUBTYPE_DANCE_PAD:
      return "DANCE_PAD";
    case XINPUT_DEVSUBTYPE_GUITAR:
      return "GUITAR";
    case XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE:
      return "GUITAR_ALTERNATE";
    case XINPUT_DEVSUBTYPE_DRUM_KIT:
      return "DRUM_KIT";
    case XINPUT_DEVSUBTYPE_GUITAR_BASS:
      return "GUITAR_BASS";
    case XINPUT_DEVSUBTYPE_ARCADE_PAD:
      return "ARCADE_PAD";
    default:
      return "?";
  }
}

// 'needle' must be lowercase ASCII.
bool NameContainsCI(const char* name, std::string_view needle) {
  if (!name || needle.empty()) {
    return false;
  }
  const std::string_view haystack(name);
  return std::search(
             haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == static_cast<unsigned char>(b);
             }) != haystack.end();
}

// SDL_JoystickType numbering diverges from XINPUT_DEVSUBTYPE_* past value 6,
// so it cannot simply be cast.
uint8_t SdlTypeToXInputSubType(SDL_JoystickType t, const char* name) {
  switch (t) {
    case SDL_JOYSTICK_TYPE_GAMEPAD:
      // SDL's XInput backend bakes the SubType into the device name, e.g.
      // "XInput Guitar #1".
      if (NameContainsCI(name, "guitar")) {
        return XINPUT_DEVSUBTYPE_GUITAR;
      }
      if (NameContainsCI(name, "drum")) {
        return XINPUT_DEVSUBTYPE_DRUM_KIT;
      }
      if (NameContainsCI(name, "wheel")) {
        return XINPUT_DEVSUBTYPE_WHEEL;
      }
      if (NameContainsCI(name, "dancepad") || NameContainsCI(name, "dance pad")) {
        return XINPUT_DEVSUBTYPE_DANCE_PAD;
      }
      if (NameContainsCI(name, "flightstick") || NameContainsCI(name, "flight stick") ||
          NameContainsCI(name, "hotas")) {
        return XINPUT_DEVSUBTYPE_FLIGHT_STICK;
      }
      if (NameContainsCI(name, "arcadepad") || NameContainsCI(name, "arcade pad")) {
        return XINPUT_DEVSUBTYPE_ARCADE_PAD;
      }
      if (NameContainsCI(name, "arcade")) {
        return XINPUT_DEVSUBTYPE_ARCADE_STICK;
      }
      return XINPUT_DEVSUBTYPE_GAMEPAD;
    case SDL_JOYSTICK_TYPE_WHEEL:
      return XINPUT_DEVSUBTYPE_WHEEL;
    case SDL_JOYSTICK_TYPE_ARCADE_STICK:
      return XINPUT_DEVSUBTYPE_ARCADE_STICK;
    case SDL_JOYSTICK_TYPE_FLIGHT_STICK:
      return XINPUT_DEVSUBTYPE_FLIGHT_STICK;
    case SDL_JOYSTICK_TYPE_DANCE_PAD:
      return XINPUT_DEVSUBTYPE_DANCE_PAD;
    case SDL_JOYSTICK_TYPE_GUITAR:
      return XINPUT_DEVSUBTYPE_GUITAR;
    case SDL_JOYSTICK_TYPE_DRUM_KIT:
      return XINPUT_DEVSUBTYPE_DRUM_KIT;
    case SDL_JOYSTICK_TYPE_ARCADE_PAD:
      return XINPUT_DEVSUBTYPE_ARCADE_PAD;
    default:
      return XINPUT_DEVSUBTYPE_GAMEPAD;
  }
}

// The joystick backend that opened a device: SDL writes its driver's letter into byte 14 of the
// GUID (SDL_joystick.c, SDL_IsJoystickXInput and the checks beside it); DirectInput and the
// platforms' own joystick drivers leave it 0.
std::string BackendName(SDL_GUID guid) {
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
    case 'm':
      return "MFi";
    case 0:
      return "system";
    default:
      return std::string("'") + static_cast<char>(guid.data[14]) + "'";
  }
}

// A Bluetooth device's path names the Bluetooth bus or the HID service it is reached through
// (classic HID 0x1124, HID over GATT 0x1812); SDL's connection state says only "wireless".
bool PathIsBluetooth(const char* path) {
  return NameContainsCI(path, "bthenum") || NameContainsCI(path, "bthledevice") ||
         NameContainsCI(path, "00001124-0000-1000-8000-00805f9b34fb") ||
         NameContainsCI(path, "00001812-0000-1000-8000-00805f9b34fb");
}

uint8_t GamepadSubType(SDL_Gamepad* gamepad) {
  return SdlTypeToXInputSubType(SDL_GetJoystickType(SDL_GetGamepadJoystick(gamepad)),
                                SDL_GetGamepadName(gamepad));
}

PadType PadTypeOf(SDL_GamepadType type) {
  switch (type) {
    case SDL_GAMEPAD_TYPE_STANDARD:
      return PadType::kStandard;
    case SDL_GAMEPAD_TYPE_XBOX360:
      return PadType::kXbox360;
    case SDL_GAMEPAD_TYPE_XBOXONE:
      return PadType::kXboxOne;
    case SDL_GAMEPAD_TYPE_PS3:
      return PadType::kPS3;
    case SDL_GAMEPAD_TYPE_PS4:
      return PadType::kPS4;
    case SDL_GAMEPAD_TYPE_PS5:
      return PadType::kPS5;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
      return PadType::kSwitchPro;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
      return PadType::kSwitchJoyConLeft;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
      return PadType::kSwitchJoyConRight;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
      return PadType::kSwitchJoyConPair;
    case SDL_GAMEPAD_TYPE_GAMECUBE:
      return PadType::kGameCube;
    default:
      return PadType::kUnknown;
  }
}

}  // namespace

SDLInputDriver::SDLInputDriver(rex::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order),
      sdl_events_initialized_(false),
      SDL_Gamepad_initialized_(false),
      sdl_events_unflushed_(0),
      sdl_pumpevents_queued_(false),
      controllers_(),
      controllers_mutex_() {}

SDLInputDriver::~SDLInputDriver() {}

X_STATUS SDLInputDriver::Setup() {
  if (!TestSDLVersion()) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

void SDLInputDriver::OnWindowAvailable(rex::ui::Window* window) {
  if (window && !attached_window_) {
    attached_window_ = window;
    window->AddListener(this);
    window->app_context().CallInUIThreadSynchronous([this]() {
      // Initialize SDL events subsystem
      if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
        REXLOG_ERROR("SDL: Failed to init events subsystem: {}", SDL_GetError());
        return;
      }
      sdl_events_initialized_ = true;
      pending_events_.reserve(64);

      // With an event watch we will always get notified, even if the event queue
      // is full, which can happen if another subsystem does not clear its events.
      SDL_AddEventWatch(
          [](void* userdata, SDL_Event* event) -> bool {
            if (!userdata || !event) {
              assert_always();
              return false;
            }

            const auto type = event->type;
            if (type < SDL_EVENT_JOYSTICK_AXIS_MOTION || type >= SDL_EVENT_FINGER_DOWN) {
              return false;
            }

            // If another part of rex uses another SDL subsystem that generates
            // events, this may seem like a bad idea. They will however not
            // subscribe to controller events so we get away with that.
            const auto driver = static_cast<SDLInputDriver*>(userdata);
            driver->HandleEvent(*event);

            return false;
          },
          this);

      // Initialize game controller subsystem
      if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        REXLOG_ERROR("SDL: Failed to init gamecontroller subsystem: {}", SDL_GetError());
        return;
      }
      SDL_Gamepad_initialized_ = true;

      // A wheel's force feedback; without it a wheel still steers.
      haptic_initialized_ = SDL_InitSubSystem(SDL_INIT_HAPTIC);
      if (!haptic_initialized_) {
        REXLOG_WARN("SDL: no haptics subsystem, so no force feedback: {}", SDL_GetError());
      }

      // Load custom controller mappings if available
      if (!REXCVAR_GET(hid_mappings_file).empty()) {
        std::filesystem::path mappings_path(REXCVAR_GET(hid_mappings_file));
        if (!std::filesystem::exists(mappings_path)) {
          REXLOG_WARN("SDL GameControllerDB: file '{}' does not exist.",
                      REXCVAR_GET(hid_mappings_file));
        } else {
          auto mappings_result =
              SDL_AddGamepadMappingsFromFile(REXCVAR_GET(hid_mappings_file).c_str());
          if (mappings_result < 0) {
            REXLOG_ERROR("SDL GameControllerDB: error loading file '{}': {}.",
                         REXCVAR_GET(hid_mappings_file), SDL_GetError());
          } else {
            REXLOG_INFO("SDL GameControllerDB: loaded {} mappings.", mappings_result);
          }
        }
      }
      REXLOG_INFO("SDL input driver initialized successfully");
    });
  }
}

void SDLInputDriver::OnClosing(rex::ui::UIEvent&) {
  if (attached_window_) {
    attached_window_->RemoveListener(this);
    if (sdl_pumpevents_queued_) {
      attached_window_->app_context().CallInUIThreadSynchronous(
          [this]() { attached_window_->app_context().ExecutePendingFunctionsFromUIThread(); });
    }
    {
      // No trigger resistance or shift light left on a DualSense after the game: free triggers
      // and the player's colour, given SDL's rumble thread a moment to send them before closing.
      auto guard = DrainAndLock();
      bool sent = false;
      for (auto& controller : controllers_) {
        if (!controller.dualsense || controller.shown_player < 0) {
          continue;
        }
        if (controller.effects == PadEffects{} && controller.shown == PadEffects{} &&
            !controller.triggers_used) {
          continue;
        }
        controller.effects = PadEffects{};
        controller.triggers_held = false;
        sent |= SendDualSenseLocked(controller, true, true);
      }
      if (sent) {
        SDL_Delay(50);
      }
      for (auto& controller : controllers_) {
        SDL_CloseGamepad(controller.sdl);
      }
      controllers_.clear();
      // No force left on a wheel after the game.
      for (auto& entry : wheels_) {
        entry.wheel->Close();
      }
      wheels_.clear();
      for (auto& extra : wheel_extras_) {
        SDL_CloseJoystick(extra.joystick);
      }
      wheel_extras_.clear();
    }
    if (haptic_initialized_) {
      SDL_QuitSubSystem(SDL_INIT_HAPTIC);
      haptic_initialized_ = false;
    }
    if (SDL_Gamepad_initialized_) {
      SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
      SDL_Gamepad_initialized_ = false;
    }
    if (sdl_events_initialized_) {
      SDL_QuitSubSystem(SDL_INIT_EVENTS);
      sdl_events_initialized_ = false;
    }
    attached_window_ = nullptr;
  }
}

void SDLInputDriver::OnLostFocus(rex::ui::UISetupEvent&) {}

void SDLInputDriver::OnGotFocus(rex::ui::UISetupEvent&) {
  focus_count_.fetch_add(1, std::memory_order_relaxed);
}

void SDLInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  // Polling can start before the window exists and the subsystems are up.
  if (!sdl_events_initialized_ || !SDL_Gamepad_initialized_) {
    return;
  }

  auto guard = DrainAndLock();

  for (const auto& controller : controllers_) {
    DeviceInfo info;
    info.id = controller.id;
    const char* name = SDL_GetGamepadName(controller.sdl);
    info.name = name ? name : "";
    char guid_text[33] = {};
    SDL_GUIDToString(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(controller.sdl)), guid_text,
                     static_cast<int>(sizeof(guid_text)));
    info.guid = guid_text;
    info.subtype = GamepadSubType(controller.sdl);
    info.synthetic = false;
    info.pad_type = PadTypeOf(SDL_GetGamepadType(controller.sdl));
    info.vendor = SDL_GetGamepadVendor(controller.sdl);
    info.product = SDL_GetGamepadProduct(controller.sdl);
    info.backend = controller.backend;
    info.path = controller.path;
    switch (SDL_GetGamepadConnectionState(controller.sdl)) {
      case SDL_JOYSTICK_CONNECTION_WIRED:
        info.connection = Connection::kWired;
        break;
      case SDL_JOYSTICK_CONNECTION_WIRELESS:
        info.connection = Connection::kWireless;
        break;
      default:
        break;
    }
    if (controller.bluetooth) {
      info.connection = Connection::kBluetooth;
    }
    const SDL_PropertiesID props = SDL_GetGamepadProperties(controller.sdl);
    info.rumble = SDL_GetBooleanProperty(props, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
    info.trigger_rumble =
        SDL_GetBooleanProperty(props, SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false);
    out.push_back(info);
  }
  for (const auto& entry : wheels_) {
    DeviceInfo info;
    entry.wheel->FillInfo(&info);
    out.push_back(info);
  }
}

X_RESULT SDLInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                               X_INPUT_CAPABILITIES* out_caps) {
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);
  if (!out_caps) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  QueueControllerUpdate();

  auto guard = DrainAndLock();

  if (auto* entry = FindWheel(id)) {
    entry->wheel->FillCapabilities(out_caps);
    return X_ERROR_SUCCESS;
  }

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Unfortunately drivers can't present all information immediately (e.g.
  // battery information) so this needs to be refreshed every time.
  UpdateXCapabilities(*controller);

  std::memcpy(out_caps, &controller->caps, sizeof(*out_caps));

  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);

  auto is_active = this->is_active();

  if (is_active) {
    QueueControllerUpdate();
  }

  auto guard = DrainAndLock();

  if (auto* entry = FindWheel(id)) {
    // Inactive, the wheel reads as untouched and holds no force.
    if (entry->wheel->SetActive(is_active)) {
      QueueWheelFlush(entry->wheel);
    }
    X_INPUT_GAMEPAD gamepad = {};
    if (is_active) {
      entry->wheel->ReadState(&gamepad);
    }
    if (is_active != entry->is_active ||
        std::memcmp(&gamepad, &entry->state.gamepad, sizeof(gamepad)) != 0) {
      entry->state.packet_number++;
      entry->is_active = is_active;
      entry->state.gamepad = gamepad;
    }
    std::memcpy(out_state, &entry->state, sizeof(*out_state));
    return X_ERROR_SUCCESS;
  }

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (controller->dualsense) {
    MaintainDualSenseLocked(*controller, is_active);
  }

  // Make sure packet_number is only incremented by 1, even if there have been
  // multiple updates between GetState calls. Also track `is_active` to
  // increment the packet number if it changed.
  if ((is_active != controller->is_active) || (is_active && controller->state_changed)) {
    controller->state.packet_number++;
    controller->is_active = is_active;
    controller->state_changed = false;
  }
  std::memcpy(out_state, &controller->state, sizeof(*out_state));
  if (!is_active) {
    // Simulate an "untouched" controller. When we become active again the
    // pressed buttons aren't lost and will be visible again.
    std::memset(&out_state->gamepad, 0, sizeof(out_state->gamepad));
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) {
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);

  QueueControllerUpdate();

  auto guard = DrainAndLock();

  if (FindWheel(id)) {
    return X_ERROR_SUCCESS;  // no rumble motors: its force feedback is the wheel's output
  }

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // What SDL will hold (it keeps the high byte), for our DualSense effects states to carry.
  controller->rumble_low = static_cast<uint8_t>(vibration->left_motor_speed >> 8);
  controller->rumble_high = static_cast<uint8_t>(vibration->right_motor_speed >> 8);
  controller->rumble_ms = SDL_GetTicks();

  // XInput vibration holds until the guest changes it, but SDL rumble expires,
  // and a zero duration expires on the next SDL_UpdateJoysticks. Arm it for
  // SDL's maximum instead; each call cancels the previous effect anyway.
  return SDL_RumbleGamepad(controller->sdl, vibration->left_motor_speed,
                           vibration->right_motor_speed, kRumbleDurationMs)
             ? X_ERROR_SUCCESS
             : X_ERROR_FUNCTION_FAILED;
}

X_RESULT SDLInputDriver::SetDevicePadEffects(DeviceId id, const PadEffects& effects) {
  if (!sdl_events_initialized_ || !SDL_Gamepad_initialized_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  auto guard = DrainAndLock();
  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (!controller->dualsense) {
    return X_ERROR_FUNCTION_FAILED;
  }
  controller->effects = effects;
  const bool lights = effects.light_bar != controller->shown.light_bar;
  const bool triggers = !controller->triggers_held &&
                        (effects.left_trigger != controller->shown.left_trigger ||
                         effects.right_trigger != controller->shown.right_trigger);
  if ((lights || triggers) && !SendDualSenseLocked(*controller, lights, triggers)) {
    return X_ERROR_FUNCTION_FAILED;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::SetDeviceTriggerRumble(DeviceId id, uint16_t left, uint16_t right,
                                                uint32_t duration_ms) {
  if (!sdl_events_initialized_ || !SDL_Gamepad_initialized_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  auto guard = DrainAndLock();
  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (!SDL_RumbleGamepadTriggers(controller->sdl, left, right,
                                 std::min(duration_ms, kRumbleDurationMs))) {
    const char* name = SDL_GetGamepadName(controller->sdl);
    REXLOG_WARN("SDL trigger rumble: \"{}\" ({}) did not take it: {}", name ? name : "?",
                controller->backend, SDL_GetError());
    return X_ERROR_FUNCTION_FAILED;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::SetDeviceWheelEffect(DeviceId id, const WheelEffect& effect) {
  auto guard = DrainAndLock();
  auto* entry = FindWheel(id);
  if (!entry || !entry->wheel->force_feedback()) {
    return X_ERROR_FUNCTION_FAILED;
  }
  if (entry->wheel->SetEffect(effect)) {
    QueueWheelFlush(entry->wheel);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::StartDeviceWheelEffect(DeviceId id, uint32_t effect_id, bool start) {
  auto guard = DrainAndLock();
  auto* entry = FindWheel(id);
  if (!entry || !entry->wheel->force_feedback()) {
    return X_ERROR_FUNCTION_FAILED;
  }
  if (entry->wheel->StartEffect(effect_id, start)) {
    QueueWheelFlush(entry->wheel);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::ResetDeviceWheel(DeviceId id) {
  auto guard = DrainAndLock();
  auto* entry = FindWheel(id);
  if (!entry || !entry->wheel->force_feedback()) {
    return X_ERROR_FUNCTION_FAILED;
  }
  if (entry->wheel->Reset()) {
    QueueWheelFlush(entry->wheel);
  }
  return X_ERROR_SUCCESS;
}

SDLInputDriver::WheelEntry* SDLInputDriver::FindWheel(DeviceId id) {
  for (auto& entry : wheels_) {
    if (entry.wheel->id() == id) {
      return &entry;
    }
  }
  return nullptr;
}

void SDLInputDriver::QueueWheelFlush(const std::shared_ptr<SdlWheel>& wheel) {
  // Called under controllers_mutex_: posted when it is released.
  if (attached_window_ && wheel->ClaimFlush()) {
    QueueUiWorkLocked([wheel]() { wheel->Flush(); });
  }
}

void SDLInputDriver::AttachWheelExtrasLocked(SdlWheel& wheel) {
  for (const auto& extra : wheel_extras_) {
    if (extra.pedals) {
      wheel.SetPedals(extra.joystick);
    } else {
      wheel.SetShifter(extra.joystick);
    }
  }
}

bool SDLInputDriver::SendDualSenseLocked(ControllerState& state, bool lights, bool triggers) {
  if (!state.dualsense || (!lights && !triggers)) {
    return false;
  }
  dualsense::EffectsRequest request;
  const uint64_t now = SDL_GetTicks();
  if (now - state.rumble_ms < kRumbleMirrorMs) {
    request.rumble_low = state.rumble_low;
    request.rumble_high = state.rumble_high;
  }
  request.improved_rumble = state.improved_rumble;
  const dualsense::TriggerEffect off = dualsense::Off();
  if (triggers) {
    request.left_trigger = state.triggers_held ? off : state.effects.left_trigger;
    request.right_trigger = state.triggers_held ? off : state.effects.right_trigger;
  }
  if (lights) {
    // The light bar goes through SDL's own LED call, not our effects state: over Bluetooth a
    // DualSense ignores colours until its lights are released after its connection animation
    // (SDL's LED reset, k_EDS5EffectLEDReset), and SDL does that only for its own LED writes made
    // once the pad sends its full reports (HIDAPI_DriverPS5_UpdateEffects / CheckPendingLEDReset).
    // A pad first opened in its simple reports (the firmware then reads 0) got the switch from our
    // first effects state, before those reports, so no reset was ever pending and the colours we
    // wrote never showed - the player saw the pad's own blue. SDL keeps the colour and sends it
    // after the reset itself; a call with the same colour within 5 s is held back by SDL.
    const dualsense::Rgb colour =
        state.effects.light_bar.value_or(dualsense::PlayerColour(state.player));
    if (!SDL_SetGamepadLED(state.sdl, colour.red, colour.green, colour.blue)) {
      REXLOG_WARN("SDL DualSense: light bar not taken ({}).", SDL_GetError());
    }
    request.player_lights = dualsense::PlayerLights(state.player);
  }
  const dualsense::EffectsState bytes = dualsense::BuildEffectsState(request);
  if (!SDL_SendGamepadEffect(state.sdl, bytes.data(), static_cast<int>(bytes.size()))) {
    // Not a pad SDL drives itself (another backend, a virtual pad): no effects for it.
    REXLOG_WARN("SDL DualSense: effects not taken ({}); left as they are.", SDL_GetError());
    state.dualsense = false;
    return false;
  }
  if (triggers) {
    state.shown.left_trigger = *request.left_trigger;
    state.shown.right_trigger = *request.right_trigger;
    state.triggers_used |= *request.left_trigger != off || *request.right_trigger != off;
  }
  if (lights) {
    state.shown.light_bar = state.effects.light_bar;
    state.shown_player = state.player;
    state.lights_ms = now;
  }
  if (state.shown_player < 0) {
    state.shown_player = state.player;
  }
  return true;
}

void SDLInputDriver::MaintainDualSenseLocked(ControllerState& state, bool is_active) {
  // While the window is inactive the guest reads an untouched pad; the triggers go free with it
  // (the player may be using the pad elsewhere) and come back with the window.
  if (!is_active != state.triggers_held) {
    state.triggers_held = !is_active;
    const bool differs = state.triggers_held
                             ? state.shown.left_trigger != dualsense::Off() ||
                                   state.shown.right_trigger != dualsense::Off()
                             : state.shown.left_trigger != state.effects.left_trigger ||
                                   state.shown.right_trigger != state.effects.right_trigger;
    if (differs) {
      SendDualSenseLocked(state, false, true);
    }
  }
  if (!is_active || !state.dualsense) {
    return;
  }
  const uint32_t focus = focus_count_.load(std::memory_order_relaxed);
  if (focus != state.focus_seen || SDL_GetTicks() - state.lights_ms >= kLightsRefreshMs) {
    state.focus_seen = focus;
    SendDualSenseLocked(state, true, false);
  }
}

X_RESULT SDLInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t flags,
                                            X_INPUT_KEYSTROKE* out_keystroke) {
  // TODO(JoelLinn): Figure out the flags
  // https://github.com/evilC/UCR/blob/0489929e2a8e39caa3484c67f3993d3fba39e46f/Libraries/XInput.ahk#L85-L98
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);
  if (!out_keystroke) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  {
    auto guard = DrainAndLock();
    if (FindWheel(id)) {
      return X_ERROR_EMPTY;  // the guest reads a wheel through its state
    }
  }

  // The order of this list is also the order in which events are send if
  // multiple buttons change at once.
  static_assert(sizeof(X_INPUT_GAMEPAD::buttons) == 2);
  static constexpr std::array<rex::ui::VirtualKey, 34> kVkLookup = {
      // 00 - True buttons from xinput button field
      rex::ui::VirtualKey::kXInputPadDpadUp,
      rex::ui::VirtualKey::kXInputPadDpadDown,
      rex::ui::VirtualKey::kXInputPadDpadLeft,
      rex::ui::VirtualKey::kXInputPadDpadRight,
      rex::ui::VirtualKey::kXInputPadStart,
      rex::ui::VirtualKey::kXInputPadBack,
      rex::ui::VirtualKey::kXInputPadLThumbPress,
      rex::ui::VirtualKey::kXInputPadRThumbPress,
      rex::ui::VirtualKey::kXInputPadLShoulder,
      rex::ui::VirtualKey::kXInputPadRShoulder,
      rex::ui::VirtualKey::kNone, /* Guide has no VK */
      rex::ui::VirtualKey::kNone, /* Unknown */
      rex::ui::VirtualKey::kXInputPadA,
      rex::ui::VirtualKey::kXInputPadB,
      rex::ui::VirtualKey::kXInputPadX,
      rex::ui::VirtualKey::kXInputPadY,
      // 16 - Fake buttons generated from analog inputs
      rex::ui::VirtualKey::kXInputPadLTrigger,
      rex::ui::VirtualKey::kXInputPadRTrigger,
      // 18
      rex::ui::VirtualKey::kXInputPadLThumbUp,
      rex::ui::VirtualKey::kXInputPadLThumbDown,
      rex::ui::VirtualKey::kXInputPadLThumbRight,
      rex::ui::VirtualKey::kXInputPadLThumbLeft,
      rex::ui::VirtualKey::kXInputPadLThumbUpLeft,
      rex::ui::VirtualKey::kXInputPadLThumbUpRight,
      rex::ui::VirtualKey::kXInputPadLThumbDownRight,
      rex::ui::VirtualKey::kXInputPadLThumbDownLeft,
      // 26
      rex::ui::VirtualKey::kXInputPadRThumbUp,
      rex::ui::VirtualKey::kXInputPadRThumbDown,
      rex::ui::VirtualKey::kXInputPadRThumbRight,
      rex::ui::VirtualKey::kXInputPadRThumbLeft,
      rex::ui::VirtualKey::kXInputPadRThumbUpLeft,
      rex::ui::VirtualKey::kXInputPadRThumbUpRight,
      rex::ui::VirtualKey::kXInputPadRThumbDownRight,
      rex::ui::VirtualKey::kXInputPadRThumbDownLeft,
  };

  auto is_active = this->is_active();

  if (is_active) {
    QueueControllerUpdate();
  }

  auto guard = DrainAndLock();

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // If input is not active (e.g. due to a dialog overlay), force buttons to
  // "unpressed". The algorithm will automatically send UP events when
  // 'is_active()' goes low and DOWN events when it goes high again.
  const uint64_t curr_butts =
      is_active ? (static_cast<uint64_t>(static_cast<uint16_t>(controller->state.gamepad.buttons)) |
                   AnalogToKeyfield(controller->state.gamepad))
                : uint64_t(0);
  KeystrokeState& last = controller->keystroke;

  // Handle repeating
  auto guest_now = rex::chrono::Clock::QueryGuestUptimeMillis();
  static_assert(HID_SDL_REPEAT_DELAY >= HID_SDL_REPEAT_RATE);
  if (last.repeat_state == RepeatState::Waiting &&
      (last.repeat_time + HID_SDL_REPEAT_DELAY < guest_now)) {
    last.repeat_state = RepeatState::Repeating;
  }
  if (last.repeat_state == RepeatState::Repeating &&
      (last.repeat_time + HID_SDL_REPEAT_RATE < guest_now)) {
    last.repeat_time = guest_now;
    rex::ui::VirtualKey vk = kVkLookup.at(last.repeat_butt_idx);
    assert_true(vk != rex::ui::VirtualKey::kNone);
    out_keystroke->virtual_key = uint16_t(vk);
    out_keystroke->unicode = 0;
    // InputSystem stamps the guest user this device is assigned to.
    out_keystroke->user_index = 0;
    out_keystroke->hid_code = 0;
    out_keystroke->flags = X_INPUT_KEYSTROKE_KEYDOWN | X_INPUT_KEYSTROKE_REPEAT;
    return X_ERROR_SUCCESS;
  }

  auto butts_changed = curr_butts ^ last.buttons;
  if (!butts_changed) {
    return X_ERROR_EMPTY;
  }

  // First try to clear buttons with up events. This is to match xinput
  // behavior when transitioning thumb sticks, e.g. so that THUMB_UPLEFT is
  // up before THUMB_LEFT is down.
  for (auto [clear_pass, pass] = std::tuple{true, 0}; pass < 2; clear_pass = false, pass++) {
    for (uint8_t i = 0; i < uint8_t(std::size(kVkLookup)); i++) {
      auto fbutton = uint64_t(1) << i;
      if (!(butts_changed & fbutton)) {
        continue;
      }
      rex::ui::VirtualKey vk = kVkLookup.at(i);
      if (vk == rex::ui::VirtualKey::kNone) {
        continue;
      }

      out_keystroke->virtual_key = uint16_t(vk);
      out_keystroke->unicode = 0;
      out_keystroke->user_index = 0;
      out_keystroke->hid_code = 0;

      bool is_pressed = curr_butts & fbutton;
      if (clear_pass && !is_pressed) {
        // up
        out_keystroke->flags = X_INPUT_KEYSTROKE_KEYUP;
        last.buttons &= ~fbutton;
        last.repeat_state = RepeatState::Idle;
        return X_ERROR_SUCCESS;
      }
      if (!clear_pass && is_pressed) {
        // down
        out_keystroke->flags = X_INPUT_KEYSTROKE_KEYDOWN;
        last.buttons |= fbutton;
        last.repeat_state = RepeatState::Waiting;
        last.repeat_butt_idx = i;
        last.repeat_time = guest_now;
        return X_ERROR_SUCCESS;
      }
    }
  }
  return X_ERROR_EMPTY;
}

void SDLInputDriver::HandleEvent(const SDL_Event& event) {
  // This callback will likely run on the thread that posts the event, which
  // may be a dedicated thread SDL has created for the joystick subsystem.

  // Event queue should never be (this) full
  assert(SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) < 0xFFFF);

  // The queue could grow up to 3.5MB since it is never polled.
  if (++sdl_events_unflushed_ > 64) {
    SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_FINGER_DOWN - 1);
    sdl_events_unflushed_ = 0;
  }

  // Buffer only - no controllers_mutex_ acquisition here.
  // This breaks the lock ordering inversion between controllers_mutex_ and
  // SDL's internal joystick lock that caused deadlocks.
  std::lock_guard<std::mutex> guard(event_queue_mutex_);
  pending_events_.push_back(event);
}

SDLInputDriver::DriverLock SDLInputDriver::DrainAndLock() {
  std::vector<SDL_Event> events;
  {
    std::lock_guard<std::mutex> guard(event_queue_mutex_);
    events.swap(pending_events_);
  }
  DriverLock guard(this);
  for (const auto& event : events) {
    ProcessEventLocked(event);
  }
  return guard;
}

SDLInputDriver::DriverLock::~DriverLock() {
  if (!lock_.owns_lock()) {
    return;  // moved from
  }
  std::vector<std::function<void()>> work;
  work.swap(driver_->ui_work_);
  rex::ui::Window* window = driver_->attached_window_;
  lock_.unlock();
  // Posted with no driver lock held: on the UI thread a close may take
  // controllers_mutex_ (OnClosing) while SDL holds its own locks for it.
  for (auto& item : work) {
    if (window) {
      window->app_context().CallInUIThread(std::move(item));
    }
  }
}

void SDLInputDriver::QueueUiWorkLocked(std::function<void()> work) {
  ui_work_.push_back(std::move(work));
}

void SDLInputDriver::ProcessEventLocked(const SDL_Event& event) {
  switch (event.type) {
    case SDL_EVENT_JOYSTICK_ADDED:
      OnJoystickDeviceAddedLocked(event);
      break;
    case SDL_EVENT_JOYSTICK_REMOVED:
      OnJoystickDeviceRemovedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_ADDED:
      OnControllerDeviceAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      OnControllerDeviceRemovedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      OnControllerDeviceAxisMotionLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      OnControllerDeviceButtonChangedLocked(event);
      break;
    default:
      break;
  }
}

void SDLInputDriver::OnJoystickDeviceAddedLocked(const SDL_Event& event) {
  // Devices SDL cannot promote to a gamepad, such as some guitars and drum
  // kits, never reach the gamepad event and would otherwise vanish silently.
  const SDL_JoystickID id = event.jdevice.which;
  const char* name = SDL_GetJoystickNameForID(id);
  char guid_text[33] = {};
  SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid_text, static_cast<int>(sizeof(guid_text)));
  const bool is_gamepad = SDL_IsGamepad(id);
  REXLOG_INFO(
      "SDL JoystickAdded: \"{}\", VendorID(0x{:04X}), ProductID(0x{:04X}), GUID({}), "
      "HasGamepadMapping({})",
      name ? name : "?", SDL_GetJoystickVendorForID(id), SDL_GetJoystickProductForID(id), guid_text,
      is_gamepad);
  const uint16_t vendor = SDL_GetJoystickVendorForID(id);
  const uint16_t product = SDL_GetJoystickProductForID(id);
  if (SdlWheel::IsXboxModeWheel(id)) {
    // A Logitech G920 / G923 for Xbox comes up like this until Logitech G HUB switches it to its
    // PC mode (a new product id, opened as a force-feedback wheel).
    REXLOG_INFO(
        "Wheel: \"{}\" ({:04x}:{:04x}) is in its Xbox mode: it reads as a pad, without force "
        "feedback.",
        name ? name : "?", vendor, product);
  }
  const bool shifter = SdlWheel::IsShifter(id);
  const wheel::DeviceClass decision =
      shifter ? wheel::DeviceClass{wheel::DeviceKind::kOther, "named by wheel_shifter_device"}
              : SdlWheel::Classify(id);
  if (decision.kind == wheel::DeviceKind::kWheel ||
      decision.kind == wheel::DeviceKind::kWheelIfForceFeedback) {
    const bool look = decision.kind == wheel::DeviceKind::kWheelIfForceFeedback;
    if (auto wheel = SdlWheel::Open(id, AllocateDeviceId(), look, decision.reason)) {
      AttachWheelExtrasLocked(*wheel);
      WheelEntry entry;
      entry.wheel = std::move(wheel);
      wheels_.push_back(std::move(entry));
      return;
    }
    if (!look) {
      return;  // could not be opened: logged
    }
  } else if (shifter || decision.kind == wheel::DeviceKind::kPedals) {
    SDL_Joystick* joystick = SDL_OpenJoystick(id);
    if (!joystick) {
      REXLOG_WARN("Wheel: could not open \"{}\": {}", name ? name : "?", SDL_GetError());
      return;
    }
    WheelExtra extra;
    extra.joystick = joystick;
    extra.instance_id = id;
    extra.pedals = !shifter;
    wheel_extras_.push_back(extra);
    REXLOG_INFO("Wheel: \"{}\" ({:04x}:{:04x}) read as the wheel's {}: {}.", name ? name : "?",
                vendor, product, extra.pedals ? "pedals" : "shifter", decision.reason);
    for (auto& entry : wheels_) {
      AttachWheelExtrasLocked(*entry.wheel);
    }
    return;
  } else if (!is_gamepad) {
    REXLOG_INFO("Wheel: \"{}\" ({:04x}:{:04x}) is not a wheel: {}.", name ? name : "?", vendor,
                product, decision.reason);
  }
  if (!is_gamepad) {
    // Neither a pad nor a wheel. The player's words first; how to add a gamepad layout is for
    // developers (hid_mappings_file is not a player's setting).
    REXLOG_WARN("{}", wheel::NotRecognizedMessage(name ? name : ""));
    if (REXCVAR_GET(input_developer_log)) {
      REXLOG_INFO(
          "SDL JoystickAdded: \"{}\" has no gamepad mapping (GUID {}); a line for it in the file "
          "named by hid_mappings_file would make it a pad.",
          name ? name : "?", guid_text);
    }
  }
}

void SDLInputDriver::OnJoystickDeviceRemovedLocked(const SDL_Event& event) {
  const SDL_JoystickID id = event.jdevice.which;
  for (auto it = wheels_.begin(); it != wheels_.end(); ++it) {
    if (it->wheel->instance_id() == id) {
      REXLOG_INFO("Wheel: removed.");
      auto wheel = it->wheel;
      wheels_.erase(it);
      if (attached_window_) {
        QueueUiWorkLocked([wheel]() { wheel->Close(); });
      }
      return;
    }
  }
  for (auto it = wheel_extras_.begin(); it != wheel_extras_.end(); ++it) {
    if (it->instance_id == id) {
      for (auto& entry : wheels_) {
        entry.wheel->ForgetDevice(it->joystick);
      }
      SDL_CloseJoystick(it->joystick);
      wheel_extras_.erase(it);
      return;
    }
  }
}

void SDLInputDriver::OnControllerDeviceAddedLocked(const SDL_Event& event) {
  // Opened as a joystick when it was added (OnJoystickDeviceAddedLocked), also if SDL or the
  // mappings file has a gamepad layout for it.
  for (const auto& entry : wheels_) {
    if (entry.wheel->instance_id() == event.gdevice.which) {
      return;
    }
  }
  for (const auto& extra : wheel_extras_) {
    if (extra.instance_id == event.gdevice.which) {
      return;
    }
  }
  if (SdlWheel::IsWheel(event.gdevice.which) || SdlWheel::IsPedals(event.gdevice.which) ||
      SdlWheel::IsShifter(event.gdevice.which)) {
    return;
  }
  const auto controller = SDL_OpenGamepad(event.gdevice.which);
  if (!controller) {
    assert_always();
    return;
  }
  char guid_text[33] = {};
  SDL_GUIDToString(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(controller)), guid_text,
                   static_cast<int>(sizeof(guid_text)));
  const SDL_JoystickType joy_type = SDL_GetJoystickType(SDL_GetGamepadJoystick(controller));
  const uint8_t subtype = GamepadSubType(controller);
  REXLOG_INFO(
      "SDL OnControllerDeviceAdded: \"{}\", "
      "JoystickType({}), "
      "GameControllerType({}), "
      "XInputSubType({} = 0x{:02X}), "
      "VendorID(0x{:04X}), "
      "ProductID(0x{:04X}), "
      "GUID({})",
      SDL_GetGamepadName(controller), JoystickTypeName(joy_type),
      static_cast<int>(SDL_GetGamepadType(controller)), XInputSubTypeName(subtype), subtype,
      SDL_GetGamepadVendor(controller), SDL_GetGamepadProduct(controller), guid_text);

  // SDL_GetGamepadPlayerIndex is deliberately ignored: on Windows it reports
  // the XInput user index the OS assigned, which is unrelated to connection
  // order and leaves non-XInput pads unnumbered.
  ControllerState state = {};
  state.sdl = controller;
  state.id = AllocateDeviceId();
  state.state_changed = true;  // XInput starts with packet_number = 1
  state.backend = BackendName(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(controller)));
  const char* path = SDL_GetGamepadPath(controller);
  state.path = path ? path : "";
  state.bluetooth = PathIsBluetooth(path);
  UpdateXCapabilities(state);
  controllers_.push_back(state);

  const int ordinal = static_cast<int>(controllers_.size()) - 1;
  SDL_SetGamepadPlayerIndex(controller, ordinal);

  REXLOG_INFO("SDL OnControllerDeviceAdded: connection order {}, device {}.", ordinal,
              static_cast<uint64_t>(state.id));

  // A DualSense shows its player number in its light bar and lights. SDL sets them from the player
  // index only when that changes or when it first switches a Bluetooth pad to its full reports, so
  // a colour another program gave the pad stayed: Steam, running beside the game, numbers pads its
  // own way and lights them for it (its log had the DualSense as its controller 2, after an Xbox
  // pad, and the pad showed red). Set here, with the triggers freed in case a program left an
  // effect on them, and kept (MaintainDualSenseLocked).
  ControllerState& added = controllers_.back();
  const uint16_t vendor = SDL_GetGamepadVendor(controller);
  if (SDL_GetGamepadType(controller) == SDL_GAMEPAD_TYPE_PS5 && vendor != kVendorValve) {
    const uint16_t firmware = SDL_GetGamepadFirmwareVersion(controller);
    added.dualsense = true;
    added.player = ordinal;
    added.improved_rumble = vendor == kVendorSony &&
                            (SDL_GetGamepadProduct(controller) == kProductDualSenseEdge ||
                             firmware == 0 || firmware >= 0x0224);
    if (SendDualSenseLocked(added, true, true)) {
      REXLOG_INFO("SDL DualSense: player {} lights set (firmware 0x{:04X}).", ordinal + 1, firmware);
    }
  }
  const char* mapping = SDL_GetGamepadMapping(controller);
  REXLOG_INFO("SDL Controller {}: {}", ordinal, mapping ? mapping : "<none>");
}

void SDLInputDriver::OnControllerDeviceRemovedLocked(const SDL_Event& event) {
  auto idx = GetControllerIndexFromInstanceID(event.gdevice.which);
  if (!idx) {
    // Expected when the pad was never opened, e.g. it had no gamepad mapping.
    REXLOG_WARN("SDL OnControllerDeviceRemoved: Ignored, instance_id({}) not in use.",
                event.gdevice.which);
    return;
  }
  SDL_Gamepad* removed = controllers_.at(*idx).sdl;
  const char* removed_name = SDL_GetGamepadName(removed);
  char removed_guid[33] = {};
  SDL_GUIDToString(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(removed)), removed_guid,
                   static_cast<int>(sizeof(removed_guid)));
  REXLOG_INFO("SDL OnControllerDeviceRemoved: \"{}\", GUID({}).", removed_name ? removed_name : "?",
              removed_guid);
  SDL_CloseGamepad(removed);
  controllers_.erase(controllers_.begin() + static_cast<ptrdiff_t>(*idx));

  // LEDs only. Guest user assignment does not shift, because InputSystem holds
  // each device's ordinal.
  for (size_t i = 0; i < controllers_.size(); i++) {
    SDL_SetGamepadPlayerIndex(controllers_[i].sdl, static_cast<int>(i));
    ControllerState& remaining = controllers_[i];
    if (remaining.dualsense && remaining.player != static_cast<int>(i)) {
      remaining.player = static_cast<int>(i);
      SendDualSenseLocked(remaining, true, false);
    }
  }
  REXLOG_INFO("SDL OnControllerDeviceRemoved: {} device(s) remain.", controllers_.size());
}

void SDLInputDriver::OnControllerDeviceAxisMotionLocked(const SDL_Event& event) {
  auto idx = GetControllerIndexFromInstanceID(event.gaxis.which);
  if (!idx) {
    // The pad can be removed between the event being posted and drained.
    return;
  }
  auto& pad = controllers_.at(*idx).state.gamepad;
  switch (event.gaxis.axis) {
    case SDL_GAMEPAD_AXIS_LEFTX:
      pad.thumb_lx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_LEFTY:
      pad.thumb_ly = ~event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_RIGHTX:
      pad.thumb_rx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_RIGHTY:
      pad.thumb_ry = ~event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
      pad.left_trigger = static_cast<uint8_t>(event.gaxis.value >> 7);
      break;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
      pad.right_trigger = static_cast<uint8_t>(event.gaxis.value >> 7);
      break;
    default:
      assert_always();
      break;
  }
  controllers_.at(*idx).state_changed = true;
}

void SDLInputDriver::OnControllerDeviceButtonChangedLocked(const SDL_Event& event) {
  // Define a lookup table to map between SDL and XInput button codes.
  // These need to be in the order of the SDL_GamepadButton enum.
  static constexpr std::array<std::underlying_type<X_INPUT_GAMEPAD_BUTTON>::type, 21>
      xbutton_lookup = {
          // Standard buttons:
          X_INPUT_GAMEPAD_A,
          X_INPUT_GAMEPAD_B,
          X_INPUT_GAMEPAD_X,
          X_INPUT_GAMEPAD_Y,
          X_INPUT_GAMEPAD_BACK,
          X_INPUT_GAMEPAD_GUIDE,
          X_INPUT_GAMEPAD_START,
          X_INPUT_GAMEPAD_LEFT_THUMB,
          X_INPUT_GAMEPAD_RIGHT_THUMB,
          X_INPUT_GAMEPAD_LEFT_SHOULDER,
          X_INPUT_GAMEPAD_RIGHT_SHOULDER,
          X_INPUT_GAMEPAD_DPAD_UP,
          X_INPUT_GAMEPAD_DPAD_DOWN,
          X_INPUT_GAMEPAD_DPAD_LEFT,
          X_INPUT_GAMEPAD_DPAD_RIGHT,
          // There are additional buttons only available on some controllers.
          // For now just assign sensible defaults
          // Misc:
          X_INPUT_GAMEPAD_GUIDE,
          // Xbox Elite paddles:
          X_INPUT_GAMEPAD_Y,
          X_INPUT_GAMEPAD_B,
          X_INPUT_GAMEPAD_X,
          X_INPUT_GAMEPAD_A,
          // PS touchpad button
          X_INPUT_GAMEPAD_GUIDE,
      };
  static_assert(SDL_GAMEPAD_BUTTON_SOUTH == 0);
  static_assert(SDL_GAMEPAD_BUTTON_DPAD_RIGHT == 14);

  auto idx = GetControllerIndexFromInstanceID(event.gbutton.which);
  if (!idx) {
    // The pad can be removed between the event being posted and drained.
    return;
  }
  auto& controller = controllers_.at(*idx);

  uint16_t xbuttons = controller.state.gamepad.buttons;
  // Lookup the XInput button code.
  if (event.gbutton.button >= xbutton_lookup.size()) {
    // A newer SDL Version may have added new buttons.
    REXLOG_INFO("SDL HID: Unknown button was pressed: {}.", event.gbutton.button);
    return;
  }
  auto xbutton = xbutton_lookup.at(event.gbutton.button);
  // Pressed or released?
  if (event.gbutton.down) {
    if (xbutton == X_INPUT_GAMEPAD_GUIDE && !REXCVAR_GET(guide_button)) {
      return;
    }
    xbuttons |= xbutton;
  } else {
    xbuttons &= ~xbutton;
  }
  controller.state.gamepad.buttons = xbuttons;
  controller.state_changed = true;
}

std::optional<size_t> SDLInputDriver::GetControllerIndexFromInstanceID(SDL_JoystickID instance_id) {
  // Loop through our controllers and try to match the given ID.
  for (size_t i = 0; i < controllers_.size(); i++) {
    auto controller = controllers_.at(i).sdl;
    auto joystick = SDL_GetGamepadJoystick(controller);
    assert(joystick);
    auto joy_instance_id = SDL_GetJoystickID(joystick);
    assert(joy_instance_id >= 0);
    if (joy_instance_id == instance_id) {
      return i;
    }
  }
  return std::nullopt;
}

SDLInputDriver::ControllerState* SDLInputDriver::FindController(DeviceId id) {
  if (id == DeviceId::kInvalid) {
    return nullptr;
  }
  for (auto& controller : controllers_) {
    if (controller.id == id) {
      return &controller;
    }
  }
  return nullptr;
}

DeviceId SDLInputDriver::AllocateDeviceId() {
  return static_cast<DeviceId>(next_device_id_++);
}

bool SDLInputDriver::TestSDLVersion() const {
  REXLOG_DEBUG("SDL: Using version {}.{}.{}", SDL_MAJOR_VERSION, SDL_MINOR_VERSION,
               SDL_MICRO_VERSION);
  return true;
}

void SDLInputDriver::UpdateXCapabilities(ControllerState& state) {
  assert(state.sdl);
  uint16_t cap_flags = 0x0;

  // The RAWINPUT driver combines and enhances input from different APIs. For
  // details, see `SDL_rawinputjoystick.c`. This correlation however has latency
  // which might confuse games calling `GetCapabilities()` (The power level is
  // only available after the controller has been "touched"). Generally that
  // should not be a problem, when in doubt disable the RAWINPUT driver via hint
  // (env var).

  SDL_Joystick* joystick = SDL_GetGamepadJoystick(state.sdl);
  if (SDL_GetJoystickConnectionState(joystick) == SDL_JOYSTICK_CONNECTION_WIRELESS) {
    cap_flags |= X_INPUT_CAPS_WIRELESS;
  } else {
    // Backends leaving the connection state UNKNOWN still report power.
    const SDL_PowerState power_state = SDL_GetJoystickPowerInfo(joystick, nullptr);
    if (power_state == SDL_POWERSTATE_ON_BATTERY || power_state == SDL_POWERSTATE_CHARGING ||
        power_state == SDL_POWERSTATE_CHARGED) {
      cap_flags |= X_INPUT_CAPS_WIRELESS;
    }
  }

  // Check if all navigational buttons are present
  static constexpr std::array<SDL_GamepadButton, 6> nav_buttons = {
      SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,      SDL_GAMEPAD_BUTTON_DPAD_UP,
      SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
  };
  for (auto it = nav_buttons.begin(); it < nav_buttons.end(); it++) {
    if (!SDL_GamepadHasButton(state.sdl, *it)) {
      cap_flags |= X_INPUT_CAPS_NO_NAVIGATION;
      break;
    }
  }

  auto& c = state.caps;
  c.type = XINPUT_DEVTYPE_GAMEPAD;
  c.sub_type = GamepadSubType(state.sdl);
  c.flags = cap_flags;
  c.gamepad.buttons = 0xF3FF | (REXCVAR_GET(guide_button) ? X_INPUT_GAMEPAD_GUIDE : 0x0);
  c.gamepad.left_trigger = 0xFF;
  c.gamepad.right_trigger = 0xFF;
  c.gamepad.thumb_lx = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_ly = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_rx = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_ry = static_cast<int16_t>(0xFFFFu);
  c.vibration.left_motor_speed = 0xFFFFu;
  c.vibration.right_motor_speed = 0xFFFFu;
}

void SDLInputDriver::QueueControllerUpdate() {
  // Pump SDL events to ensure controller state is up to date.
  bool is_queued = false;
  sdl_pumpevents_queued_.compare_exchange_strong(is_queued, true);
  if (!is_queued) {
    attached_window_->app_context().CallInUIThread([this]() {
      SDL_PumpEvents();
      sdl_pumpevents_queued_ = false;
    });
  }
}

// Check if the analog inputs exceed their thresholds to become a button press
// and build the bitfield.
inline uint64_t SDLInputDriver::AnalogToKeyfield(const X_INPUT_GAMEPAD& gamepad) const {
  uint64_t f = 0;

  f |= static_cast<uint64_t>(gamepad.left_trigger > HID_SDL_TRIGG_THRES) << 16;
  f |= static_cast<uint64_t>(gamepad.right_trigger > HID_SDL_TRIGG_THRES) << 17;

  auto thumb_x = static_cast<int16_t>(gamepad.thumb_lx);
  auto thumb_y = static_cast<int16_t>(gamepad.thumb_ly);
  for (size_t i = 0; i <= 8; i = i + 8) {
    uint64_t u = thumb_y > HID_SDL_THUMB_THRES;
    uint64_t d = thumb_y < ~HID_SDL_THUMB_THRES;
    uint64_t r = thumb_x > HID_SDL_THUMB_THRES;
    uint64_t l = thumb_x < ~HID_SDL_THUMB_THRES;
    if (u && l) {
      u = l = 0;
      f |= uint64_t(1) << (22 + i);
    }
    if (u && r) {
      u = r = 0;
      f |= uint64_t(1) << (23 + i);
    }
    if (d && r) {
      d = r = 0;
      f |= uint64_t(1) << (24 + i);
    }
    if (d && l) {
      d = l = 0;
      f |= uint64_t(1) << (25 + i);
    }
    f |= u << (18 + i);
    f |= d << (19 + i);
    f |= r << (20 + i);
    f |= l << (21 + i);

    thumb_x = static_cast<int16_t>(gamepad.thumb_rx);
    thumb_y = static_cast<int16_t>(gamepad.thumb_ry);
  }
  return f;
}

}  // namespace rex::input::sdl
