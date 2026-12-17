/**
 * @file        input/wheel_layout.cpp
 * @brief       Known racing wheels' controls and the pedal direction rule (rex/input/wheel_layout.h).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Evidence for the Logitech rows (no wheel was at hand; the FM4 project's research
 *              note on racing wheels has the detail):
 *              - The G29's input report (SDL_hidapi_lg4ff.c, and the field names of
 *                sonik-br/lgff_wheel_adapter reports.h that it cites): a 4-bit hat, then the
 *                buttons cross, square, circle, triangle, R1, L1, R2, L2, share, options, R3, L3,
 *                shifter 1-6, shifter R, plus, minus, dial cw, dial ccw, enter, PS (25), the 16-bit
 *                wheel, then the gas, brake and clutch bytes. R1 / L1 are the right / left paddles.
 *              - The G29's pedal usages: the Linux driver's combine_pedals puts the combined gas
 *                and brake on the Y axis (sysfs-driver-hid-logitech-lg4ff) by rewriting byte 6, the
 *                gas, so the gas is Y; the brake reads on Rz (evtest, Wine merge request 11319, which
 *                also says Windows games expect it there); the clutch is the remaining Z. All three
 *                read 255, the top, at rest (evtest dump, berarma/new-lg4ff issue 91).
 *              - The G920 (PC mode, 046d:c262): Wine's winebus.sys bus_sdl.c gives its four axes
 *                the usages X wheel, Y accelerator, Z brake, Rz clutch, as Windows has them. Its
 *                pedals read full at rest in Logitech G HUB and DirectInput games (users' reports).
 *                Its button numbers are not documented; the row's are the Xbox order (A, B, X, Y,
 *                right paddle, left paddle, Menu, View, right stick, left stick), unconfirmed.
 *              - SDL's HIDAPI Logitech driver (Linux and macOS when it can open the device) sends
 *                the wheel as axis 0, the clutch byte as 1, the gas as 2 and the brake as 3, the
 *                buttons in report order, and the pedals as byte * 257 - 32768 (255 at rest: the top).
 */

#include <rex/input/wheel_layout.h>

#include <algorithm>
#include <cstdlib>
#include <string>

#include <rex/input/input.h>

namespace rex::input::wheel {

namespace {

constexpr Layout kGeneric = {
    "generic", 0, 1, 2, 3, -1, "a=0,b=1,x=2,y=3,rb=4,lb=5,back=8,start=9,rthumb=10,lthumb=11",
    PedalRest::kUnknown, "the settings' defaults"};

// The G29's report order with the PlayStation symbols at the Xbox positions: cross A, circle B,
// square X, triangle Y; share Back, options Start.
constexpr const char* kG29Buttons = "a=0,x=1,b=2,y=3,rb=4,lb=5,back=8,start=9,rthumb=10,lthumb=11";

constexpr Layout kG29 = {"Logitech G29",
                         0,
                         1,
                         3,
                         2,
                         -1,
                         kG29Buttons,
                         PedalRest::kHigh,
                         "G29 report order (SDL lg4ff driver); gas Y, clutch Z, brake Rz (Linux "
                         "lg4ff, Wine MR 11319); pedals rest high (evtest)"};
constexpr Layout kG923Ps = {"Logitech G923 (PlayStation / PC)", 0, 1, 3, 2, -1, kG29Buttons,
                            PedalRest::kHigh, "taken as the G29's (its successor), unconfirmed"};
constexpr Layout kG920 = {"Logitech G920",
                          0,
                          1,
                          2,
                          3,
                          -1,
                          "a=0,b=1,x=2,y=3,rb=4,lb=5,start=6,back=7,rthumb=8,lthumb=9",
                          PedalRest::kHigh,
                          "axes from Wine's G920 table (gas Y, brake Z, clutch Rz); pedals rest "
                          "high (G HUB); buttons in Xbox order, unconfirmed"};
constexpr Layout kG923Xbox = {"Logitech G923 (Xbox / PC)",
                              0,
                              1,
                              2,
                              3,
                              -1,
                              "a=0,b=1,x=2,y=3,rb=4,lb=5,start=6,back=7,rthumb=8,lthumb=9",
                              PedalRest::kHigh,
                              "taken as the G920's (its successor), unconfirmed"};
// Older Logitech wheels: only the pedal rest is known (their pedal bytes rest at 255, as the
// G29's); axes and buttons stay the generic ones.
constexpr Layout kG27 = {"Logitech G27",
                         0,
                         1,
                         2,
                         3,
                         -1,
                         kGeneric.buttons,
                         PedalRest::kHigh,
                         "pedals rest high (Logitech); axes and buttons generic"};
constexpr Layout kG25 = {"Logitech G25",       0, 1, 2, 3, -1, kGeneric.buttons, PedalRest::kHigh,
                         kG27.source};
constexpr Layout kDfgt = {"Logitech Driving Force GT", 0, 1, 2, 3, -1, kGeneric.buttons,
                          PedalRest::kHigh, kG27.source};

// SDL's HIDAPI Logitech driver: wheel 0, clutch 1, gas 2, brake 3, buttons in report order.
constexpr Layout kG29Hidapi = {"Logitech G29 (SDL HIDAPI)",
                               0,
                               2,
                               3,
                               1,
                               -1,
                               kG29Buttons,
                               PedalRest::kHigh,
                               "SDL lg4ff driver: wheel 0, clutch 1, gas 2, brake 3; report order"};
constexpr Layout kG27Hidapi = {"Logitech G27 / G25 (SDL HIDAPI)",
                               0,
                               2,
                               3,
                               1,
                               -1,
                               kGeneric.buttons,
                               PedalRest::kHigh,
                               "SDL lg4ff driver: wheel 0, clutch 1, gas 2, brake 3"};

constexpr uint16_t kLogitech = 0x046d;

struct Row {
  uint16_t product;
  const Layout* layout;
};

constexpr Row kRows[] = {
    {0xc24f, &kG29},       // G29 (PlayStation 3 mode, the one PCs see); G923 PS in its G29 mode
    {0xc260, &kG29},       // G29 (PlayStation 4 mode)
    {0xc266, &kG923Ps},    // G923 for PlayStation 4 and PC (PC mode)
    {0xc267, &kG923Ps},    // G923 for PlayStation 4 and PC (PlayStation 4 mode)
    {0xc262, &kG920},      // G920 (PC mode, after Logitech's software switches it)
    {0xc26e, &kG923Xbox},  // G923 for Xbox and PC (PC mode)
    {0xc29b, &kG27},       // G27
    {0xc299, &kG25},       // G25
    {0xc29a, &kDfgt},      // Driving Force GT
};

constexpr Row kHidapiRows[] = {
    {0xc24f, &kG29Hidapi},
    {0xc29b, &kG27Hidapi},
    {0xc299, &kG27Hidapi},
};

}  // namespace

const Layout& GenericLayout() { return kGeneric; }

const Layout* FindLayout(uint16_t vendor, uint16_t product, bool hidapi) {
  if (vendor != kLogitech) {
    return nullptr;
  }
  if (hidapi) {
    for (const Row& row : kHidapiRows) {
      if (row.product == product) {
        return row.layout;
      }
    }
    // SDL's HIDAPI driver also opens the DFGT / DFP, numbered otherwise: only their rest is known.
    if (product == 0xc29a) {
      return &kDfgt;
    }
    return nullptr;
  }
  for (const Row& row : kRows) {
    if (row.product == product) {
      return row.layout;
    }
  }
  return nullptr;
}

uint16_t GuestButton(std::string_view name) {
  static constexpr struct {
    std::string_view name;
    uint16_t button;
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

std::vector<uint16_t> ParseButtonMap(std::string_view list, int buttons) {
  std::vector<uint16_t> map(static_cast<size_t>(std::max(buttons, 0)), 0);
  while (!list.empty()) {
    const size_t comma = list.find(',');
    const std::string_view item = list.substr(0, comma);
    const size_t equals = item.find('=');
    if (equals != std::string_view::npos) {
      const int number = std::atoi(std::string(item.substr(equals + 1)).c_str());
      if (number >= 0 && number < buttons) {
        map[static_cast<size_t>(number)] = GuestButton(item.substr(0, equals));
      }
    }
    list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
  }
  return map;
}

float PedalReader::Read(int raw, bool* just_decided) {
  if (just_decided) {
    *just_decided = false;
  }
  if (decided_ == Decided::kNotYet) {
    if (raw > -kEndThreshold && raw < kEndThreshold) {
      return 0.0f;  // no real reading yet, or not a separate pedal: released
    }
    rest_ = raw;
    if (setting_ == 0 || setting_ == 1) {
      inverted_ = setting_ == 1;
      decided_ = Decided::kBySetting;
    } else if (table_ != PedalRest::kUnknown) {
      inverted_ = table_ == PedalRest::kHigh;
      decided_ = Decided::kByTable;
    } else {
      inverted_ = raw > 0;
      decided_ = Decided::kByReading;
    }
    if (just_decided) {
      *just_decided = true;
    }
  }
  const float full = (static_cast<float>(raw) + 32768.0f) / 65535.0f;
  return std::clamp(inverted_ ? 1.0f - full : full, 0.0f, 1.0f);
}

}  // namespace rex::input::wheel
