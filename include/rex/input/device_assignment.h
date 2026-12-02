#pragma once
/**
 * @file        rex/input/device_assignment.h
 * @brief       Policy assigning physical input devices to guest user indices.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <vector>

#include <rex/input/device.h>

namespace rex::input {

class DeviceAssignment {
 public:
  virtual ~DeviceAssignment() = default;

  /// Devices arrive sorted by ordinal.
  virtual void OnDevicesChanged(const std::vector<DeviceInfo>& devices) = 0;

  /// An empty result means the guest sees X_ERROR_DEVICE_NOT_CONNECTED.
  virtual void DevicesForUser(uint32_t user_index, std::vector<DeviceId>& out) const = 0;

  /// Makes the physical `device` feed guest user 0 (a title screen that signs in whichever pad
  /// presses start). False when the policy has no such move, the device is synthetic or feeds no
  /// guest user, or it already feeds user 0.
  virtual bool MakeFirstUser(const DeviceInfo& /*device*/) { return false; }
};

/// Device ordinal N feeds guest user N. Synthetic devices feed user 0. After MakeFirstUser, the
/// chosen pad's ordinal and ordinal 0 trade users; that holds while the chosen pad is unplugged
/// (its ordinal stays free for it, so it comes back as user 0) and ends once no physical device
/// is left.
class SlotAssignment final : public DeviceAssignment {
 public:
  void OnDevicesChanged(const std::vector<DeviceInfo>& devices) override;
  void DevicesForUser(uint32_t user_index, std::vector<DeviceId>& out) const override;
  bool MakeFirstUser(const DeviceInfo& device) override;

 private:
  uint32_t UserForOrdinal(uint32_t ordinal) const;
  void Rebuild();

  std::vector<DeviceInfo> devices_;
  uint32_t first_ordinal_ = 0;  // the physical ordinal feeding user 0
  std::vector<std::vector<DeviceId>> users_ = std::vector<std::vector<DeviceId>>(kMaxGuestUsers);
};

/// Every device feeds guest user 0. Users 1 and up report not connected. For
/// single-player titles that only ever poll user 0.
class SharedAssignment final : public DeviceAssignment {
 public:
  void OnDevicesChanged(const std::vector<DeviceInfo>& devices) override;
  void DevicesForUser(uint32_t user_index, std::vector<DeviceId>& out) const override;

 private:
  std::vector<DeviceId> user0_;
};

}  // namespace rex::input
