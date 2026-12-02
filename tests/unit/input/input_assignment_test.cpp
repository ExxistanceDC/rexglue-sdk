#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include <rex/input/device_assignment.h>
#include <rex/input/input_system.h>

// The X_STATUS_* / X_ERROR_* macros cast through these unqualified, so
// FakeDriver cannot match the base class signatures without them.
using rex::X_RESULT;
using rex::X_STATUS;

using rex::input::DeviceAssignment;
using rex::input::DeviceId;
using rex::input::DeviceInfo;
using rex::input::InputDriver;
using rex::input::InputSystem;
using rex::input::PadType;
using rex::input::SharedAssignment;
using rex::input::SlotAssignment;
using rex::input::X_INPUT_CAPABILITIES;
using rex::input::X_INPUT_GAMEPAD_A;
using rex::input::X_INPUT_GAMEPAD_B;
using rex::input::X_INPUT_KEYSTROKE;
using rex::input::X_INPUT_STATE;
using rex::input::X_INPUT_VIBRATION;

namespace {

DeviceInfo Pad(uint64_t id, uint32_t ordinal) {
  DeviceInfo info;
  info.id = static_cast<DeviceId>(id);
  info.ordinal = ordinal;
  return info;
}

std::vector<DeviceId> For(const DeviceAssignment& a, uint32_t user) {
  std::vector<DeviceId> out;
  a.DevicesForUser(user, out);
  return out;
}

/// Exercises assignment with no SDL, window, or OS behind it.
class FakeDriver final : public InputDriver {
 public:
  FakeDriver() : InputDriver(nullptr, 0) {}

  X_STATUS Setup() override { return X_STATUS_SUCCESS; }

  void Add(uint64_t id, bool synthetic = false, PadType pad_type = PadType::kUnknown,
           uint16_t vendor = 0, uint16_t product = 0) {
    DeviceInfo info;
    info.id = static_cast<DeviceId>(id);
    info.synthetic = synthetic;
    info.pad_type = pad_type;
    info.vendor = vendor;
    info.product = product;
    devices_.push_back(info);
    states_[static_cast<DeviceId>(id)] = {};
  }

  void Remove(uint64_t id) {
    std::erase_if(devices_, [&](const DeviceInfo& d) { return d.id == static_cast<DeviceId>(id); });
    states_.erase(static_cast<DeviceId>(id));
  }

  void SetButtons(uint64_t id, uint16_t buttons) {
    states_[static_cast<DeviceId>(id)].gamepad.buttons = buttons;
  }

  void QueueKeystroke(uint64_t id, uint16_t vk) {
    X_INPUT_KEYSTROKE ks = {};
    ks.virtual_key = vk;
    keystrokes_[static_cast<DeviceId>(id)] = ks;
  }

  void EnumerateDevices(std::vector<DeviceInfo>& out) override { out = devices_; }

  X_RESULT GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) override {
    auto it = states_.find(id);
    if (it == states_.end()) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    *out_state = it->second;
    return X_ERROR_SUCCESS;
  }

  X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t, X_INPUT_CAPABILITIES* out) override {
    if (states_.find(id) == states_.end()) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    *out = {};
    // Stamp the id so the test can tell which device answered.
    out->sub_type = static_cast<uint8_t>(id);
    return X_ERROR_SUCCESS;
  }

  X_RESULT SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION*) override {
    return states_.count(id) ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
  }

  X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t, X_INPUT_KEYSTROKE* out) override {
    if (states_.find(id) == states_.end()) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    auto it = keystrokes_.find(id);
    if (it == keystrokes_.end()) {
      return X_ERROR_EMPTY;
    }
    *out = it->second;
    return X_ERROR_SUCCESS;
  }

 private:
  std::vector<DeviceInfo> devices_;
  std::map<DeviceId, X_INPUT_STATE> states_;
  std::map<DeviceId, X_INPUT_KEYSTROKE> keystrokes_;
};

std::unique_ptr<InputSystem> SharedSystem(FakeDriver** out_driver) {
  auto driver = std::make_unique<FakeDriver>();
  *out_driver = driver.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(driver));
  system->SetDeviceAssignment(std::make_unique<SharedAssignment>());
  return system;
}

}  // namespace

TEST_CASE("SharedAssignment puts every device on user 0", "[input]") {
  SharedAssignment shared;
  shared.OnDevicesChanged({Pad(10, 0), Pad(11, 1)});

  REQUIRE(For(shared, 0) ==
          std::vector<DeviceId>{static_cast<DeviceId>(10), static_cast<DeviceId>(11)});
  REQUIRE(For(shared, 1).empty());
}

TEST_CASE("SlotAssignment does not renumber survivors when a pad is unplugged", "[input]") {
  SlotAssignment slots;
  slots.OnDevicesChanged({Pad(10, 0), Pad(11, 1)});
  slots.OnDevicesChanged({Pad(11, 1)});

  REQUIRE(For(slots, 0).empty());
  REQUIRE(For(slots, 1) == std::vector<DeviceId>{static_cast<DeviceId>(11)});
}

TEST_CASE("Both controllers reach one guest user", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);
  driver->SetButtons(1, X_INPUT_GAMEPAD_A);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);

  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == (X_INPUT_GAMEPAD_A | X_INPUT_GAMEPAD_B));
}

TEST_CASE("Unplugging one controller leaves the other working", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);

  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  driver->Remove(1);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
}

TEST_CASE("Capabilities follow the controller in hand", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);

  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  X_INPUT_CAPABILITIES caps = {};
  REQUIRE(system->GetCapabilities(0, 0, &caps) == X_ERROR_SUCCESS);
  REQUIRE(caps.sub_type == 2);
}

TEST_CASE("A keystroke from the second controller reaches the guest", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1);
  driver->Add(2);
  driver->QueueKeystroke(2, 0x5800);

  X_INPUT_KEYSTROKE ks = {};
  REQUIRE(system->GetKeystroke(0, 0, &ks) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(ks.virtual_key) == 0x5800);
}

TEST_CASE("A reconnected pad comes back to guest user 0", "[input]") {
  auto owned = std::make_unique<FakeDriver>();
  FakeDriver* driver = owned.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(owned));
  system->SetDeviceAssignment(std::make_unique<SlotAssignment>());

  driver->Add(1);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  // Replugging arrives as a new device id, not as the old one coming back.
  driver->Remove(1);
  driver->Add(2);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
}

TEST_CASE("A synthetic device does not push the first pad off guest user 0", "[input]") {
  auto owned = std::make_unique<FakeDriver>();
  FakeDriver* driver = owned.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(owned));
  system->SetDeviceAssignment(std::make_unique<SlotAssignment>());

  // The NOP stand-in is always present and enumerates before any pad connects.
  driver->Add(1, true);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  driver->Add(2);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(1, &state) == X_ERROR_DEVICE_NOT_CONNECTED);
}

TEST_CASE("The active device is the pad last pressed, with its type and ids", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);

  DeviceInfo info;
  REQUIRE_FALSE(system->ActiveDevice(0, &info));

  driver->Add(1, false, PadType::kXboxOne, 0x045E, 0x02EA);
  driver->Add(2, false, PadType::kPS5, 0x054C, 0x0CE6);
  X_INPUT_STATE state = {};
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);

  // Nothing pressed yet: the user's first device.
  REQUIRE(system->ActiveDevice(0, &info));
  REQUIRE(info.id == static_cast<DeviceId>(1));
  REQUIRE(info.pad_type == PadType::kXboxOne);

  driver->SetButtons(2, X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetStateForUI(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(system->ActiveDevice(0, &info));
  REQUIRE(info.id == static_cast<DeviceId>(2));
  REQUIRE(info.pad_type == PadType::kPS5);
  REQUIRE(info.vendor == 0x054C);
  REQUIRE(info.product == 0x0CE6);

  // Released, it stays the pad in hand; the other pad idle does not take over.
  driver->SetButtons(2, 0);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(system->ActiveDevice(0, &info));
  REQUIRE(info.id == static_cast<DeviceId>(2));

  driver->SetButtons(1, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(system->ActiveDevice(0, &info));
  REQUIRE(info.pad_type == PadType::kXboxOne);

  REQUIRE_FALSE(system->ActiveDevice(1, &info));
}

TEST_CASE("A and B trade places on the devices the swap accepts", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SharedSystem(&driver);
  driver->Add(1, false, PadType::kSwitchPro);
  driver->Add(2, false, PadType::kXboxOne);
  system->SetFaceButtonSwap(
      [](const DeviceInfo& d) { return d.pad_type == PadType::kSwitchPro; });

  X_INPUT_STATE state = {};
  driver->SetButtons(1, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetStateForUI(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_A);

  driver->SetButtons(1, 0);
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);

  driver->QueueKeystroke(1, 0x5800);  // VK_PAD_A
  X_INPUT_KEYSTROKE ks = {};
  REQUIRE(system->GetKeystroke(0, 0, &ks) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(ks.virtual_key) == 0x5801);  // VK_PAD_B

  system->SetFaceButtonSwap({});
  driver->SetButtons(2, 0);
  driver->SetButtons(1, X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(state.gamepad.buttons) == X_INPUT_GAMEPAD_B);
}

namespace {

std::unique_ptr<InputSystem> SlotSystem(FakeDriver** out_driver) {
  auto driver = std::make_unique<FakeDriver>();
  *out_driver = driver.get();
  auto system = std::make_unique<InputSystem>(nullptr);
  system->AddDriver(std::move(driver));
  system->SetDeviceAssignment(std::make_unique<SlotAssignment>());
  return system;
}

uint16_t Buttons(InputSystem& system, uint32_t user) {
  X_INPUT_STATE state = {};
  REQUIRE(system.GetState(user, &state) == X_ERROR_SUCCESS);
  return static_cast<uint16_t>(state.gamepad.buttons);
}

}  // namespace

TEST_CASE("SlotAssignment hands user 0 to the chosen pad and back to ordinal 0 with no pads",
          "[input]") {
  SlotAssignment slots;
  slots.OnDevicesChanged({Pad(10, 0), Pad(11, 1), Pad(12, 2)});
  REQUIRE(slots.MakeFirstUser(Pad(11, 1)));
  REQUIRE_FALSE(slots.MakeFirstUser(Pad(11, 1)));
  REQUIRE(For(slots, 0) == std::vector<DeviceId>{static_cast<DeviceId>(11)});
  REQUIRE(For(slots, 1) == std::vector<DeviceId>{static_cast<DeviceId>(10)});
  REQUIRE(For(slots, 2) == std::vector<DeviceId>{static_cast<DeviceId>(12)});

  // The chosen pad unplugged: its user waits for it, the others stay where they are.
  slots.OnDevicesChanged({Pad(10, 0), Pad(12, 2)});
  REQUIRE(For(slots, 0).empty());
  REQUIRE(For(slots, 1) == std::vector<DeviceId>{static_cast<DeviceId>(10)});
  // Back (a new id on its free ordinal): user 0 again.
  slots.OnDevicesChanged({Pad(10, 0), Pad(13, 1), Pad(12, 2)});
  REQUIRE(For(slots, 0) == std::vector<DeviceId>{static_cast<DeviceId>(13)});

  // Every pad gone: the next one is user 0 whatever ordinal it takes.
  slots.OnDevicesChanged({});
  slots.OnDevicesChanged({Pad(14, 0)});
  REQUIRE(For(slots, 0) == std::vector<DeviceId>{static_cast<DeviceId>(14)});

  // Synthetic devices are never chosen and stay on user 0; a fifth pad feeds no user.
  DeviceInfo synthetic = Pad(20, UINT32_MAX);
  synthetic.synthetic = true;
  slots.OnDevicesChanged({Pad(14, 0), Pad(15, 1), synthetic});
  REQUIRE_FALSE(slots.MakeFirstUser(synthetic));
  REQUIRE_FALSE(slots.MakeFirstUser(Pad(16, 4)));
  REQUIRE(slots.MakeFirstUser(Pad(15, 1)));
  REQUIRE(For(slots, 0) ==
          std::vector<DeviceId>{static_cast<DeviceId>(15), static_cast<DeviceId>(20)});
  REQUIRE(For(slots, 1) == std::vector<DeviceId>{static_cast<DeviceId>(14)});
}

TEST_CASE("While user 0 follows the press, the pad that presses becomes user 0", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SlotSystem(&driver);
  driver->Add(1);
  driver->Add(2);
  REQUIRE(Buttons(*system, 0) == 0);

  // Without following, the second pad is user 1.
  driver->SetButtons(2, X_INPUT_GAMEPAD_A);
  REQUIRE(Buttons(*system, 0) == 0);
  REQUIRE(Buttons(*system, 1) == X_INPUT_GAMEPAD_A);
  driver->SetButtons(2, 0);
  REQUIRE(Buttons(*system, 1) == 0);

  system->SetFirstUserFollowsPress(true);
  driver->SetButtons(2, X_INPUT_GAMEPAD_A);
  REQUIRE(Buttons(*system, 0) == X_INPUT_GAMEPAD_A);
  REQUIRE(system->GetLastUsedUser() == 0);
  // The pad that was user 0 is user 1 now, and idle for the guest while following.
  driver->SetButtons(1, X_INPUT_GAMEPAD_B);
  REQUIRE(Buttons(*system, 1) == 0);
  X_INPUT_STATE ui = {};
  REQUIRE(system->GetStateForUI(1, &ui) == X_ERROR_SUCCESS);
  REQUIRE(static_cast<uint16_t>(ui.gamepad.buttons) == X_INPUT_GAMEPAD_B);
  // User 0's pad is still held, so the other pad's press does not take user 0 back.
  REQUIRE(Buttons(*system, 0) == X_INPUT_GAMEPAD_A);

  system->SetFirstUserFollowsPress(false);
  // Held as following ended: masked until let go.
  REQUIRE(Buttons(*system, 1) == 0);
  driver->SetButtons(1, 0);
  REQUIRE(Buttons(*system, 1) == 0);
  driver->SetButtons(1, X_INPUT_GAMEPAD_B);
  REQUIRE(Buttons(*system, 1) == X_INPUT_GAMEPAD_B);
  // No longer following: a press on user 1's pad leaves user 0 where it is.
  driver->SetButtons(2, 0);
  REQUIRE(Buttons(*system, 0) == 0);
  REQUIRE(Buttons(*system, 1) == X_INPUT_GAMEPAD_B);
}

TEST_CASE("A pad pressing along with user 0's own does not take user 0", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SlotSystem(&driver);
  driver->Add(1);
  driver->Add(2);  // e.g. a virtual copy of pad 1
  system->SetFirstUserFollowsPress(true);

  driver->SetButtons(1, X_INPUT_GAMEPAD_A);
  driver->SetButtons(2, X_INPUT_GAMEPAD_A);
  REQUIRE(Buttons(*system, 0) == X_INPUT_GAMEPAD_A);
  REQUIRE(Buttons(*system, 1) == 0);

  X_INPUT_CAPABILITIES caps = {};
  REQUIRE(system->GetCapabilities(0, 0, &caps) == X_ERROR_SUCCESS);
  REQUIRE(caps.sub_type == 1);
}

TEST_CASE("While following, users 1 and up give the guest no keystrokes", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SlotSystem(&driver);
  driver->Add(1);
  driver->Add(2);
  system->SetFirstUserFollowsPress(true);
  driver->QueueKeystroke(2, 0x5800);

  X_INPUT_KEYSTROKE ks = {};
  REQUIRE(system->GetKeystroke(1, 0, &ks) == X_ERROR_EMPTY);
  system->SetFirstUserFollowsPress(false);
  REQUIRE(system->GetKeystroke(1, 0, &ks) == X_ERROR_SUCCESS);
}

TEST_CASE("A synthetic device's press does not move user 0", "[input]") {
  FakeDriver* driver = nullptr;
  auto system = SlotSystem(&driver);
  driver->Add(9, true);
  driver->Add(1);
  driver->Add(2);
  system->SetFirstUserFollowsPress(true);

  driver->SetButtons(9, X_INPUT_GAMEPAD_A);
  REQUIRE(Buttons(*system, 0) == X_INPUT_GAMEPAD_A);
  driver->SetButtons(9, 0);
  X_INPUT_CAPABILITIES caps = {};
  REQUIRE(system->GetCapabilities(1, 0, &caps) == X_ERROR_SUCCESS);
  REQUIRE(caps.sub_type == 2);

  // The pad moved to user 0 joins the synthetic device there.
  driver->SetButtons(2, X_INPUT_GAMEPAD_B);
  REQUIRE(Buttons(*system, 0) == X_INPUT_GAMEPAD_B);
  REQUIRE(system->GetCapabilities(1, 0, &caps) == X_ERROR_SUCCESS);
  REQUIRE(caps.sub_type == 1);
}
