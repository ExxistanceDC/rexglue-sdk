/**
 * @file        input/device_assignment.cpp
 * @brief       Policies assigning input devices to guest user indices.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/input/device_assignment.h>

#include <algorithm>

namespace rex::input {

void SlotAssignment::OnDevicesChanged(const std::vector<DeviceInfo>& devices) {
  devices_ = devices;
  // With every pad gone the next one to connect takes ordinal 0, which must be user 0 again.
  if (std::none_of(devices_.begin(), devices_.end(),
                   [](const DeviceInfo& d) { return !d.synthetic; })) {
    first_ordinal_ = 0;
  }
  Rebuild();
}

uint32_t SlotAssignment::UserForOrdinal(uint32_t ordinal) const {
  if (ordinal == first_ordinal_) {
    return 0;
  }
  if (ordinal == 0) {
    return first_ordinal_;
  }
  return ordinal;
}

void SlotAssignment::Rebuild() {
  for (auto& user : users_) {
    user.clear();
  }

  // Key off the ordinal rather than list position, so unplugging pad one does
  // not promote pad two to player one.
  for (const auto& device : devices_) {
    if (device.synthetic) {
      users_[0].push_back(device.id);
      continue;
    }
    const uint32_t user = UserForOrdinal(device.ordinal);
    if (user < kMaxGuestUsers) {
      users_[user].push_back(device.id);
    }
  }
}

bool SlotAssignment::MakeFirstUser(const DeviceInfo& device) {
  if (device.synthetic || device.ordinal >= kMaxGuestUsers || device.ordinal == first_ordinal_) {
    return false;
  }
  first_ordinal_ = device.ordinal;
  Rebuild();
  return true;
}

void SlotAssignment::DevicesForUser(uint32_t user_index, std::vector<DeviceId>& out) const {
  out.clear();
  if (user_index >= kMaxGuestUsers) {
    return;
  }
  out = users_[user_index];
}

void SharedAssignment::OnDevicesChanged(const std::vector<DeviceInfo>& devices) {
  user0_.clear();
  user0_.reserve(devices.size());
  for (const auto& device : devices) {
    user0_.push_back(device.id);
  }
}

void SharedAssignment::DevicesForUser(uint32_t user_index, std::vector<DeviceId>& out) const {
  out.clear();
  if (user_index != 0) {
    return;
  }
  out = user0_;
}

}  // namespace rex::input
