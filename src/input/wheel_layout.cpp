/**
 * @file        input/wheel_layout.cpp
 * @brief       Racing wheels: which devices are wheels, their controls, and the pedal direction
 *              rule (rex/input/wheel_layout.h).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Evidence (no wheel was at hand; the FM4 project's research note on racing wheels
 *              has the detail and the links). Facts only were taken from these sources; no code.
 *              - Logitech G29 (046d:c24f): its input report (SDL_hidapi_lg4ff.c, and the field
 *                names of sonik-br/lgff_wheel_adapter reports.h that it cites): a 4-bit hat, then
 *                the buttons cross, square, circle, triangle, R1, L1, R2, L2, share, options, R3,
 *                L3, shifter 1-6, shifter R, plus, minus, dial cw, dial ccw, enter, PS (25), the
 *                16-bit wheel, then the gas, brake and clutch bytes. R1 / L1 are the paddles.
 *                Its axes: Linux evdev lists ABS_X, ABS_Y, ABS_Z, ABS_RZ (an evtest dump,
 *                berarma/new-lg4ff issue 91); the gas is Y (the lg4ff combine_pedals sysfs
 *                attribute puts the combined pedals on Y by rewriting the gas byte), the brake Rz
 *                (evtest, Wine merge request 11319; Rewired's G29 definition has the brake on
 *                "Rotation Z" for DirectInput and Raw Input), so the clutch is Z on Linux. Under
 *                Logitech's Windows driver the clutch is a slider (a Joystick Gremlin set-up for
 *                the G29: "the Y axis is the Gas Pedal, and the Slider is the Clutch Pedal", brake
 *                "Z Rotation"), which SDL's DirectInput driver numbers after Rz: axes X, Y, Rz,
 *                slider. A player's G29 on Windows confirmed it (GitHub issue 154: with the Linux
 *                numbering, brake 3 and clutch 2, the clutch pedal drove the brake). All three
 *                pedals rest at the top (evtest: 255).
 *              - Logitech G920 (046d:c262, PC mode): Wine's winebus.sys bus_sdl.c gives its four
 *                axes the usages X wheel, Y accelerator, Z brake, Rz clutch, as Windows has them.
 *                Its pedals read full at rest in G HUB and DirectInput games (users' reports). Its
 *                button numbers are not documented; the row's are the Xbox order, unconfirmed.
 *              - SDL's HIDAPI Logitech driver (Linux and macOS when it can open the device) sends
 *                the wheel as axis 0, the clutch byte as 1, the gas as 2 and the brake as 3, the
 *                buttons in report order, and the pedals as byte * 257 - 32768 (255 at rest).
 *              - MOZA wheel bases (vendor 0x346e): the Linux kernel's hid-ids.h names the bases
 *                R16 / R21 0x0000 and 0x0010, R9 0x0002 / 0x0012, R5 0x0004 / 0x0014, R3 0x0005 /
 *                0x0015, R12 0x0006 / 0x0016 (the second id: newer firmware; SDL's wheel list has
 *                only the first). An R5 with pedals on the base, evtest (berarma/oversteer issue
 *                218): steering ABS_X, gas ABS_Z, brake ABS_RZ, clutch ABS_THROTTLE (a HID
 *                slider), each pedal reading about +32600 fully pressed, so resting low.
 */

#include <rex/input/wheel_layout.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

#include <rex/input/input.h>

namespace rex::input::wheel {

namespace {

using U = AxisUsage;
constexpr U kEnd = U::kUnknown;

constexpr const char* kGenericButtons =
    "a=0,b=1,x=2,y=3,rb=4,lb=5,back=8,start=9,rthumb=10,lthumb=11";

// Unknown wheels: the steering on its usage or X, the pedals on their simulation usages, else the
// axes in order after the steering (X, Y, Z, Rz on most wheels: steering 0, gas 1, brake 2,
// clutch 3, the wheel_* settings' defaults).
constexpr AxisRoles kGenericRoles = {{U::kSteering, U::kX, kEnd, kEnd},
                                     {U::kAccelerator, kEnd, kEnd, kEnd},
                                     {U::kBrake, kEnd, kEnd, kEnd},
                                     {U::kClutch, kEnd, kEnd, kEnd},
                                     true};
constexpr AxisRoles kGenericPedalRoles = {{kEnd, kEnd, kEnd, kEnd},
                                          {U::kAccelerator, kEnd, kEnd, kEnd},
                                          {U::kBrake, kEnd, kEnd, kEnd},
                                          {U::kClutch, kEnd, kEnd, kEnd},
                                          true};
constexpr Layout kGeneric = {"generic", 0,     1, 2, 3, -1, kGenericButtons, PedalRest::kUnknown,
                             "steering on X, the pedals by their usages or in order",
                             &kGenericRoles};
constexpr Layout kGenericPedals = {"generic pedals",
                                   -1,
                                   0,
                                   1,
                                   2,
                                   -1,
                                   "",
                                   PedalRest::kUnknown,
                                   "the pedals by their usages or in order: gas, brake, clutch",
                                   &kGenericPedalRoles};

// The G29: gas Y; brake Rz; clutch Z (Linux, and Windows without Logitech's driver) or a slider
// (Logitech's Windows driver).
constexpr AxisRoles kG29Roles = {{U::kSteering, U::kX, kEnd, kEnd},
                                 {U::kAccelerator, U::kY, kEnd, kEnd},
                                 {U::kBrake, U::kRz, U::kZ, kEnd},
                                 {U::kClutch, U::kZ, U::kSlider, U::kRz},
                                 false};
// The G920: gas Y, brake Z, clutch Rz (Wine's table, as Windows has them); a slider clutch with
// the brake on Rz, as the G29 under Logitech's driver, also comes out right.
constexpr AxisRoles kG920Roles = {{U::kSteering, U::kX, kEnd, kEnd},
                                  {U::kAccelerator, U::kY, kEnd, kEnd},
                                  {U::kBrake, U::kZ, U::kRz, kEnd},
                                  {U::kClutch, U::kRz, U::kSlider, kEnd},
                                  false};
// MOZA bases with pedals on the base: gas Z, brake Rz, clutch a slider (evtest of an R5).
constexpr AxisRoles kMozaRoles = {{U::kSteering, U::kX, kEnd, kEnd},
                                  {U::kAccelerator, U::kZ, kEnd, kEnd},
                                  {U::kBrake, U::kRz, kEnd, kEnd},
                                  {U::kClutch, U::kSlider, kEnd, kEnd},
                                  false};

// The G29's report order with the PlayStation symbols at the Xbox positions: cross A, circle B,
// square X, triangle Y; share Back, options Start.
constexpr const char* kG29Buttons = "a=0,x=1,b=2,y=3,rb=4,lb=5,back=8,start=9,rthumb=10,lthumb=11";
constexpr const char* kG920Buttons = "a=0,b=1,x=2,y=3,rb=4,lb=5,start=6,back=7,rthumb=8,lthumb=9";

constexpr const char* kG29Source =
    "G29 report order (SDL lg4ff driver); gas Y, brake Rz (Linux lg4ff, Wine MR 11319, Rewired); "
    "clutch Z on Linux, a slider under Logitech's Windows driver (Joystick Gremlin set-up, GitHub "
    "issue 154); pedals rest high (evtest)";

// Windows (DirectInput) numbering when the usages can't be read: Logitech's driver, X, Y, Rz,
// slider.
constexpr Layout kG29DirectInput = {"Logitech G29", 0, 1, 2, 3, -1, kG29Buttons, PedalRest::kHigh,
                                    kG29Source, &kG29Roles};
// Linux (evdev) numbering: X, Y, Z, Rz.
constexpr Layout kG29Evdev = {"Logitech G29", 0, 1, 3, 2, -1, kG29Buttons, PedalRest::kHigh,
                              kG29Source, &kG29Roles};
constexpr Layout kG923PsDirectInput = {"Logitech G923 (PlayStation / PC)",
                                       0,
                                       1,
                                       2,
                                       3,
                                       -1,
                                       kG29Buttons,
                                       PedalRest::kHigh,
                                       "taken as the G29's (its successor), unconfirmed",
                                       &kG29Roles};
constexpr Layout kG923PsEvdev = {"Logitech G923 (PlayStation / PC)",
                                 0,
                                 1,
                                 3,
                                 2,
                                 -1,
                                 kG29Buttons,
                                 PedalRest::kHigh,
                                 "taken as the G29's (its successor), unconfirmed",
                                 &kG29Roles};
constexpr Layout kG920 = {"Logitech G920",
                          0,
                          1,
                          2,
                          3,
                          -1,
                          kG920Buttons,
                          PedalRest::kHigh,
                          "axes from Wine's G920 table (gas Y, brake Z, clutch Rz); pedals rest "
                          "high (G HUB); buttons in Xbox order, unconfirmed",
                          &kG920Roles};
constexpr Layout kG923Xbox = {"Logitech G923 (Xbox / PC)",
                              0,
                              1,
                              2,
                              3,
                              -1,
                              kG920Buttons,
                              PedalRest::kHigh,
                              "taken as the G920's (its successor), unconfirmed",
                              &kG920Roles};
// Older Logitech wheels: only the pedal rest is known (their pedal bytes rest at 255, as the
// G29's); axes and buttons stay the generic ones.
constexpr Layout kG27 = {"Logitech G27",
                         0,
                         1,
                         2,
                         3,
                         -1,
                         kGenericButtons,
                         PedalRest::kHigh,
                         "pedals rest high (Logitech); axes and buttons generic",
                         nullptr};
constexpr Layout kG25 = {"Logitech G25",       0, 1, 2, 3, -1, kGenericButtons, PedalRest::kHigh,
                         kG27.source, nullptr};
constexpr Layout kDfgt = {"Logitech Driving Force GT", 0, 1, 2, 3, -1, kGenericButtons,
                          PedalRest::kHigh, kG27.source, nullptr};

// SDL's HIDAPI Logitech driver: wheel 0, clutch 1, gas 2, brake 3, buttons in report order. Its
// axes have no usages to read: by number.
constexpr Layout kG29Hidapi = {"Logitech G29 (SDL HIDAPI)",
                               0,
                               2,
                               3,
                               1,
                               -1,
                               kG29Buttons,
                               PedalRest::kHigh,
                               "SDL lg4ff driver: wheel 0, clutch 1, gas 2, brake 3; report order",
                               nullptr};
constexpr Layout kG27Hidapi = {"Logitech G27 / G25 (SDL HIDAPI)",
                               0,
                               2,
                               3,
                               1,
                               -1,
                               kGenericButtons,
                               PedalRest::kHigh,
                               "SDL lg4ff driver: wheel 0, clutch 1, gas 2, brake 3",
                               nullptr};

// MOZA bases. By number (when the usages can't be read): the four axes the evtest showed, in
// order.
constexpr Layout kMoza = {"MOZA wheel base",
                          0,
                          1,
                          2,
                          3,
                          -1,
                          kGenericButtons,
                          PedalRest::kLow,
                          "MOZA R5 with pedals on the base (evtest, berarma/oversteer issue 218): "
                          "steering X, gas Z, brake Rz, clutch a slider, pedals rest low; buttons "
                          "generic",
                          &kMozaRoles};

constexpr uint16_t kLogitech = 0x046d;
constexpr uint16_t kMozaVendor = 0x346e;
constexpr uint16_t kFanatec = 0x0eb7;

struct Row {
  uint16_t vendor;
  uint16_t product;
  const Layout* layout;
};

constexpr Row kDirectInputRows[] = {
    {kLogitech, 0xc24f, &kG29DirectInput},     // G29 (PlayStation 3 mode, the one PCs see)
    {kLogitech, 0xc260, &kG29DirectInput},     // G29 (PlayStation 4 mode)
    {kLogitech, 0xc266, &kG923PsDirectInput},  // G923 for PlayStation 4 and PC (PC mode)
    {kLogitech, 0xc267, &kG923PsDirectInput},  // G923 for PlayStation 4 and PC (PS4 mode)
    {kLogitech, 0xc262, &kG920},               // G920 (PC mode, after Logitech's software)
    {kLogitech, 0xc26e, &kG923Xbox},           // G923 for Xbox and PC (PC mode)
    {kLogitech, 0xc29b, &kG27},
    {kLogitech, 0xc299, &kG25},
    {kLogitech, 0xc29a, &kDfgt},
};
constexpr Row kEvdevRows[] = {
    {kLogitech, 0xc24f, &kG29Evdev},    {kLogitech, 0xc260, &kG29Evdev},
    {kLogitech, 0xc266, &kG923PsEvdev}, {kLogitech, 0xc267, &kG923PsEvdev},
    {kLogitech, 0xc262, &kG920},        {kLogitech, 0xc26e, &kG923Xbox},
    {kLogitech, 0xc29b, &kG27},         {kLogitech, 0xc299, &kG25},
    {kLogitech, 0xc29a, &kDfgt},
};
constexpr Row kHidapiRows[] = {
    {kLogitech, 0xc24f, &kG29Hidapi},
    {kLogitech, 0xc29b, &kG27Hidapi},
    {kLogitech, 0xc299, &kG27Hidapi},
    // SDL's HIDAPI driver also opens the DFGT / DFP, numbered otherwise: only their rest is known.
    {kLogitech, 0xc29a, &kDfgt},
};
// The MOZA bases (Linux hid-ids.h), the same on every route that reads their HID axes.
constexpr uint16_t kMozaBases[] = {0x0000, 0x0002, 0x0004, 0x0005, 0x0006,
                                   0x0010, 0x0012, 0x0014, 0x0015, 0x0016};

bool NameHas(std::string_view name, std::string_view needle) {
  if (needle.empty() || name.size() < needle.size()) {
    return false;
  }
  return std::search(name.begin(), name.end(), needle.begin(), needle.end(), [](char a, char b) {
           return std::tolower(static_cast<unsigned char>(a)) ==
                  std::tolower(static_cast<unsigned char>(b));
         }) != name.end();
}

}  // namespace

const char* AxisUsageName(AxisUsage usage) {
  switch (usage) {
    case U::kX:
      return "X";
    case U::kY:
      return "Y";
    case U::kZ:
      return "Z";
    case U::kRx:
      return "Rx";
    case U::kRy:
      return "Ry";
    case U::kRz:
      return "Rz";
    case U::kSlider:
      return "Slider";
    case U::kDial:
      return "Dial";
    case U::kSteering:
      return "Steering";
    case U::kAccelerator:
      return "Accelerator";
    case U::kBrake:
      return "Brake";
    case U::kClutch:
      return "Clutch";
    case U::kUnknown:
      break;
  }
  return "?";
}

AxisUsage AxisUsageFromHid(uint16_t page, uint16_t usage) {
  if (page == 0x01) {
    switch (usage) {
      case 0x30:
        return U::kX;
      case 0x31:
        return U::kY;
      case 0x32:
        return U::kZ;
      case 0x33:
        return U::kRx;
      case 0x34:
        return U::kRy;
      case 0x35:
        return U::kRz;
      case 0x36:
        return U::kSlider;
      case 0x37:
        return U::kDial;
      case 0x38:
        return U::kSteering;  // Wheel; Linux makes it ABS_WHEEL, as Steering
      default:
        return U::kUnknown;
    }
  }
  if (page == 0x02) {
    switch (usage) {
      case 0xba:
        return U::kDial;  // Rudder; Linux ABS_RUDDER, as a dial
      case 0xbb:
        return U::kSlider;  // Throttle; Linux ABS_THROTTLE, as a slider
      case 0xc4:
        return U::kAccelerator;
      case 0xc5:
        return U::kBrake;
      case 0xc6:
        return U::kClutch;
      case 0xc8:
        return U::kSteering;
      default:
        return U::kUnknown;
    }
  }
  return U::kUnknown;
}

AxisUsage AxisUsageFromEvdev(int abs_code) {
  switch (abs_code) {
    case 0x00:
      return U::kX;
    case 0x01:
      return U::kY;
    case 0x02:
      return U::kZ;
    case 0x03:
      return U::kRx;
    case 0x04:
      return U::kRy;
    case 0x05:
      return U::kRz;
    case 0x06:
      return U::kSlider;  // ABS_THROTTLE
    case 0x07:
      return U::kDial;  // ABS_RUDDER
    case 0x08:
      return U::kSteering;  // ABS_WHEEL
    case 0x09:
      return U::kAccelerator;  // ABS_GAS
    case 0x0a:
      return U::kBrake;  // ABS_BRAKE
    default:
      return U::kUnknown;
  }
}

const Layout& GenericLayout() { return kGeneric; }
const Layout& GenericPedalsLayout() { return kGenericPedals; }

const Layout* FindLayout(uint16_t vendor, uint16_t product, Route route) {
  if (vendor == kMozaVendor && route != Route::kHidapi) {
    for (uint16_t base : kMozaBases) {
      if (base == product) {
        return &kMoza;
      }
    }
    return nullptr;
  }
  const auto find = [&](const auto& rows) -> const Layout* {
    for (const Row& row : rows) {
      if (row.vendor == vendor && row.product == product) {
        return row.layout;
      }
    }
    return nullptr;
  };
  switch (route) {
    case Route::kDirectInput:
      return find(kDirectInputRows);
    case Route::kEvdev:
      return find(kEvdevRows);
    case Route::kHidapi:
      return find(kHidapiRows);
  }
  return nullptr;
}

AxisPick PickAxes(const Layout& layout, const std::vector<AxisUsage>& usages) {
  AxisPick pick;
  if (!layout.roles || usages.empty()) {
    pick.steering = layout.steering;
    pick.throttle = layout.throttle;
    pick.brake = layout.brake;
    pick.clutch = layout.clutch;
    pick.handbrake = layout.handbrake;
    return pick;
  }
  pick.by_usage = true;
  const AxisRoles& roles = *layout.roles;
  std::vector<bool> taken(usages.size(), false);
  const auto take = [&](const std::array<AxisUsage, 4>& wanted) {
    for (AxisUsage usage : wanted) {
      if (usage == kEnd) {
        break;
      }
      for (size_t i = 0; i < usages.size(); i++) {
        if (!taken[i] && usages[i] == usage) {
          taken[i] = true;
          return static_cast<int>(i);
        }
      }
    }
    return -1;
  };
  const auto next = [&]() {
    for (size_t i = 0; i < usages.size(); i++) {
      if (!taken[i]) {
        taken[i] = true;
        return static_cast<int>(i);
      }
    }
    return -1;
  };
  pick.steering = take(roles.steering);
  pick.throttle = take(roles.gas);
  pick.brake = take(roles.brake);
  pick.clutch = take(roles.clutch);
  if (roles.fill_in_order) {
    if (pick.steering < 0 && layout.steering >= 0) {
      pick.steering = next();
    }
    for (int* pedal : {&pick.throttle, &pick.brake, &pick.clutch}) {
      if (*pedal < 0) {
        *pedal = next();
      }
    }
  }
  return pick;
}

std::string DescribeUsages(const std::vector<AxisUsage>& usages) {
  std::string out;
  for (size_t i = 0; i < usages.size(); i++) {
    out += i ? ", " : "";
    out += std::to_string(i) + " " + AxisUsageName(usages[i]);
  }
  return out;
}

std::vector<AxisUsage> DirectInputAxisOrder(const std::vector<DiAxis>& listed) {
  struct Item {
    int offset;
    AxisUsage usage;
  };
  std::vector<Item> items;
  int sliders = 0;
  for (const DiAxis& axis : listed) {
    int offset = 0;
    AxisUsage from_type = U::kUnknown;
    switch (axis.type) {
      case DiAxisType::kX:
        offset = 0, from_type = U::kX;
        break;
      case DiAxisType::kY:
        offset = 1, from_type = U::kY;
        break;
      case DiAxisType::kZ:
        offset = 2, from_type = U::kZ;
        break;
      case DiAxisType::kRx:
        offset = 3, from_type = U::kRx;
        break;
      case DiAxisType::kRy:
        offset = 4, from_type = U::kRy;
        break;
      case DiAxisType::kRz:
        offset = 5, from_type = U::kRz;
        break;
      case DiAxisType::kSlider:
        offset = 6 + sliders++, from_type = U::kSlider;
        break;
      case DiAxisType::kOther:
        continue;  // SDL skips the axes it can't place
    }
    AxisUsage usage = axis.usage_page ? AxisUsageFromHid(axis.usage_page, axis.usage) : U::kUnknown;
    items.push_back({offset, usage != U::kUnknown ? usage : from_type});
  }
  std::stable_sort(items.begin(), items.end(),
                   [](const Item& a, const Item& b) { return a.offset < b.offset; });
  std::vector<AxisUsage> out;
  out.reserve(items.size());
  for (const Item& item : items) {
    out.push_back(item.usage);
  }
  return out;
}

std::vector<AxisUsage> EvdevAxisOrder(const std::vector<EvdevAxis>& present) {
  constexpr int kHat0X = 0x10, kHat3Y = 0x17, kAbsMax = 0x3f;
  const auto find = [&](int code) -> const EvdevAxis* {
    for (const EvdevAxis& axis : present) {
      if (axis.code == code) {
        return &axis;
      }
    }
    return nullptr;
  };
  // SDL's GuessIfAxesAreDigitalHat (without its hint): a pair whose present axes all range -1..1,
  // or all lack fuzz, flat and resolution.
  bool digital_hat[4] = {};
  for (int pair = 0; pair < 4; pair++) {
    const EvdevAxis* x = find(kHat0X + pair * 2);
    const EvdevAxis* y = find(kHat0X + pair * 2 + 1);
    if (!x && !y) {
      continue;
    }
    const auto unit = [](const EvdevAxis* a) { return !a || (a->minimum == -1 && a->maximum == 1); };
    const auto bare = [](const EvdevAxis* a) {
      return !a || (a->fuzz == 0 && a->flat == 0 && a->resolution == 0);
    };
    digital_hat[pair] = (unit(x) && unit(y)) || (bare(x) && bare(y));
  }
  std::vector<AxisUsage> out;
  for (int code = 0; code < kAbsMax; code++) {
    if (code >= kHat0X && code <= kHat3Y && digital_hat[(code - kHat0X) / 2]) {
      continue;
    }
    if (find(code)) {
      out.push_back(AxisUsageFromEvdev(code));
    }
  }
  return out;
}

DeviceClass ClassifyDevice(const DeviceFacts& facts) {
  if (facts.xbox_route) {
    return {DeviceKind::kOther, "read as an Xbox controller (an Xbox-mode wheel stays a pad)"};
  }
  if (facts.virtual_device) {
    return {DeviceKind::kOther, "a virtual device"};
  }
  if (facts.sdl_wheel) {
    return {DeviceKind::kWheel, "SDL knows it as a wheel"};
  }
  if (FindLayout(facts.vendor, facts.product, Route::kDirectInput)) {
    return {DeviceKind::kWheel, "a wheel FM4ever knows by its USB ids"};
  }
  if (facts.gamepad) {
    return {DeviceKind::kOther, "a gamepad"};
  }
  if (NameHas(facts.name, "pedal")) {
    return {DeviceKind::kPedals, "its name says pedals"};
  }
  if (facts.sdl_other_type) {
    return {DeviceKind::kOther, "SDL knows it as another kind of controller"};
  }
  // Devices that are something else by name: a flight stick with force feedback must not read as
  // a wheel, nor vJoy's virtual devices, which can have force feedback.
  static constexpr std::string_view kNotWheels[] = {
      "stick",    "hotas",   "flight",   "yoke",       "rudder",   "throttle", "vjoy",
      "shifter",  "handbrake", "gamepad", "controller", "keyboard", "mouse",   "button box"};
  for (std::string_view word : kNotWheels) {
    if (NameHas(facts.name, word)) {
      return {DeviceKind::kOther, "its name says it is not a wheel"};
    }
  }
  if (NameHas(facts.name, "wheel")) {
    return {DeviceKind::kWheel, "its name says wheel"};
  }
  if (facts.vendor == kMozaVendor || facts.vendor == kFanatec) {
    return {DeviceKind::kWheelIfForceFeedback, "made by a wheel maker"};
  }
  return {DeviceKind::kWheelIfForceFeedback, "an unknown device"};
}

std::string NotRecognizedMessage(std::string_view name) {
  return "\"" + std::string(name.empty() ? "A device" : name) +
         "\" was not recognized as a controller or wheel; please report it with this log.";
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
