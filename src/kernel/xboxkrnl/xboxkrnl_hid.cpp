/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

// Disable warnings about unused parameters for kernel functions
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <rex/input/input_system.h>
#include <rex/kernel/xboxkrnl/private.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xtypes.h>

namespace rex::kernel::xboxkrnl {

u32 HidReadKeys_entry(u32 unk1, u32 unk2, u32 unk3) {
  /* TODO(gibbed):
   * Games check for the following errors:
   *   0xC000009D - translated to 0x48F  - ERROR_DEVICE_NOT_CONNECTED
   *   0x103      - translated to 0x10D2 - ERROR_EMPTY
   * Other errors appear to be ignored?
   *
   * unk1 is 0
   * unk2 is a pointer to &unk3[2], possibly a 6-byte buffer
   * unk3 is a pointer to a 20-byte buffer
   */
  return 0xC000009D;
}

u32 HidGetCapabilities_entry(u32 unk1, u32 caps_ptr) {
  // HidGetCapabilities - ordinal 0x01EA
  // Returns capabilities for HID device (keyboard/mouse)
  // Not supported in rexglue - return unsuccessful
  return X_STATUS_UNSUCCESSFUL;
}

u32 HidGetLastInputTime_entry(mapped_u32 time_ptr) {
  // HidGetLastInputTime - ordinal 0x01F1
  // Returns the last time any HID input was received
  if (time_ptr) {
    *time_ptr = 0;
  }
  return X_STATUS_SUCCESS;
}

u32 HidReadMouseChanges_entry(u32 unk1, u32 unk2) {
  // HidReadMouseChanges - ordinal 0x0273
  // Reads mouse input changes - not supported in rexglue
  return X_STATUS_UNSUCCESSFUL;
}

// The force-feedback calls of a wheel. Undocumented; the arguments and the descriptor are as
// Forza Motorsport 4 uses them (its wrappers sub_82CA9C08 to sub_82CA9E68, its descriptors
// sub_828CE8D0), docs in the FM4 project's research note on racing wheels. Every call but
// GetDeviceInfo and CancelIo takes an XOVERLAPPED the guest polls for completion; its wrappers turn
// STATUS_PENDING into ERROR_IO_PENDING and treat that as success. The device context is the one
// XamUserGetDeviceContext gives: 0, for user 0 alone.
namespace {

struct X_WHEEL_EFFECT {
  be<uint32_t> id;         // +0: 1-based, the guest's own number for the effect
  be<uint32_t> type;       // +4: rex::input::WheelEffectType
  be<uint32_t> unk_08;     // +8: 4
  be<int32_t> gain;        // +12: 0-255
  be<uint32_t> unk_10;     // +16: 0xFF0
  be<uint32_t> unk_14[6];  // +20: 0, 0, 255, 255, 0, 0
  be<int32_t> magnitude;   // +44: the constant force, -127-127
  be<int32_t> coefficient_positive;  // +48
  be<int32_t> coefficient_negative;  // +52
  be<int32_t> saturation_positive;   // +56
  be<int32_t> saturation_negative;   // +60
  be<int32_t> dead_band;             // +64
  be<uint32_t> unk_44[12];           // +68
};
static_assert(sizeof(X_WHEEL_EFFECT) == 116);

constexpr uint32_t kWheelUser = 0;
constexpr uint32_t kWheelDeviceControlReset = 3;
constexpr uint32_t kWheelEffectOperationStart = 2;

rex::input::InputSystem* input_system() {
  return static_cast<rex::input::InputSystem*>(REX_KERNEL_STATE()->emulator()->input_system());
}

rex::input::WheelEffect ToWheelEffect(const X_WHEEL_EFFECT& guest) {
  rex::input::WheelEffect effect;
  effect.id = guest.id;
  effect.type = static_cast<rex::input::WheelEffectType>(static_cast<uint32_t>(guest.type));
  effect.gain = guest.gain;
  effect.magnitude = guest.magnitude;
  effect.coefficient_positive = guest.coefficient_positive;
  effect.coefficient_negative = guest.coefficient_negative;
  effect.saturation_positive = guest.saturation_positive;
  effect.saturation_negative = guest.saturation_negative;
  effect.dead_band = guest.dead_band;
  return effect;
}

u32 WheelResult(X_RESULT result, uint32_t overlapped) {
  if (result != X_ERROR_SUCCESS) {
    return X_STATUS_DEVICE_NOT_CONNECTED;
  }
  if (!overlapped) {
    return X_STATUS_SUCCESS;
  }
  REX_KERNEL_STATE()->CompleteOverlappedImmediate(overlapped, X_ERROR_SUCCESS);
  return X_STATUS_PENDING;
}

}  // namespace

u32 XInputdFFGetDeviceInfo_entry(u32 context, mapped_u32 info) {
  uint32_t slots = 0;
  const X_RESULT result = input_system()->GetWheelEffectSlots(kWheelUser, &slots);
  if (result != X_ERROR_SUCCESS) {
    return X_STATUS_DEVICE_NOT_CONNECTED;
  }
  info.host_address()[0] = 0;
  info.host_address()[1] = slots;  // +4, the one field the guest reads
  return X_STATUS_SUCCESS;
}

u32 XInputdFFSetEffect_entry(u32 context, ppc_ptr_t<X_WHEEL_EFFECT> effects, u32 count,
                             u32 overlapped) {
  X_RESULT result = X_ERROR_SUCCESS;
  for (uint32_t i = 0; i < count && result == X_ERROR_SUCCESS; i++) {
    result = input_system()->SetWheelEffect(kWheelUser, ToWheelEffect(effects.host_address()[i]));
  }
  return WheelResult(result, overlapped);
}

u32 XInputdFFUpdateEffect_entry(u32 context, ppc_ptr_t<X_WHEEL_EFFECT> effect, u32 flags,
                                u32 overlapped) {
  // flags name what changed (1024 the constant force, 256 the gain); the descriptor is whole.
  return WheelResult(input_system()->SetWheelEffect(kWheelUser, ToWheelEffect(*effect)),
                     overlapped);
}

u32 XInputdFFEffectOperation_entry(u32 context, mapped_u32 operations, u32 count, u32 iterations,
                                   u32 overlapped) {
  X_RESULT result = X_ERROR_SUCCESS;
  for (uint32_t i = 0; i < count && result == X_ERROR_SUCCESS; i++) {
    const uint32_t effect_id = operations.host_address()[i * 2];
    const uint32_t operation = operations.host_address()[i * 2 + 1];
    result = input_system()->StartWheelEffect(kWheelUser, effect_id,
                                              operation == kWheelEffectOperationStart);
  }
  return WheelResult(result, overlapped);
}

u32 XInputdFFDeviceControl_entry(u32 context, u32 code, u32 overlapped) {
  X_RESULT result = X_ERROR_SUCCESS;
  if (code == kWheelDeviceControlReset) {
    result = input_system()->ResetWheel(kWheelUser);
  } else {
    REXKRNL_WARN("XInputdFFDeviceControl: code {} not known.", static_cast<uint32_t>(code));
  }
  return WheelResult(result, overlapped);
}

u32 XInputdFFSetDeviceGain_entry(u32 context, u32 gain, u32 overlapped) {
  // Nothing in FM4 calls it: its gains are per effect.
  return WheelResult(X_ERROR_SUCCESS, overlapped);
}

u32 XInputdFFCancelIo_entry(u32 context, u32 unk1, u32 unk2) {
  // Nothing is ever left to cancel: the calls above complete before they return.
  return X_STATUS_SUCCESS;
}

u32 XInputdFFSetRumble_entry(u32 context, mapped_u32 vibration, u32 overlapped) {
  // A wheel's body rumble (the game's <Wheel> rumble): off; PC wheels have no rumble motors.
  return WheelResult(X_ERROR_SUCCESS, overlapped);
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__HidReadKeys, rex::kernel::xboxkrnl::HidReadKeys_entry)
REX_EXPORT(__imp__HidGetCapabilities, rex::kernel::xboxkrnl::HidGetCapabilities_entry)
REX_EXPORT(__imp__HidGetLastInputTime, rex::kernel::xboxkrnl::HidGetLastInputTime_entry)
REX_EXPORT(__imp__HidReadMouseChanges, rex::kernel::xboxkrnl::HidReadMouseChanges_entry)

// XInputd stubs
REX_EXPORT_STUB(__imp__XInputdGetCapabilities);
REX_EXPORT_STUB(__imp__XInputdReadState);
REX_EXPORT_STUB(__imp__XInputdWriteState);
REX_EXPORT_STUB(__imp__XInputdNotify);
REX_EXPORT_STUB(__imp__XInputdRawState);
REX_EXPORT_STUB(__imp__XInputdGetDeviceStats);
REX_EXPORT_STUB(__imp__XInputdResetDevice);
REX_EXPORT_STUB(__imp__XInputdSetRingOfLight);
REX_EXPORT_STUB(__imp__XInputdSetRFPowerMode);
REX_EXPORT_STUB(__imp__XInputdSetRadioFrequency);
REX_EXPORT_STUB(__imp__XInputdPassThroughRFCommand);
REX_EXPORT_STUB(__imp__XInputdPowerDownDevice);
REX_EXPORT_STUB(__imp__XInputdReadTextKeystroke);
REX_EXPORT_STUB(__imp__XInputdSendStayAliveRequest);
REX_EXPORT(__imp__XInputdFFGetDeviceInfo, rex::kernel::xboxkrnl::XInputdFFGetDeviceInfo_entry)
REX_EXPORT(__imp__XInputdFFSetEffect, rex::kernel::xboxkrnl::XInputdFFSetEffect_entry)
REX_EXPORT(__imp__XInputdFFUpdateEffect, rex::kernel::xboxkrnl::XInputdFFUpdateEffect_entry)
REX_EXPORT(__imp__XInputdFFEffectOperation, rex::kernel::xboxkrnl::XInputdFFEffectOperation_entry)
REX_EXPORT(__imp__XInputdFFDeviceControl, rex::kernel::xboxkrnl::XInputdFFDeviceControl_entry)
REX_EXPORT(__imp__XInputdFFSetDeviceGain, rex::kernel::xboxkrnl::XInputdFFSetDeviceGain_entry)
REX_EXPORT(__imp__XInputdFFCancelIo, rex::kernel::xboxkrnl::XInputdFFCancelIo_entry)
REX_EXPORT(__imp__XInputdFFSetRumble, rex::kernel::xboxkrnl::XInputdFFSetRumble_entry)
REX_EXPORT_STUB(__imp__XInputdGetLastTextInputTime);
REX_EXPORT_STUB(__imp__XInputdSetTextMessengerIndicator);
REX_EXPORT_STUB(__imp__XInputdSetTextDeviceKeyLocks);
REX_EXPORT_STUB(__imp__XInputdGetTextDeviceKeyLocks);
REX_EXPORT_STUB(__imp__XInputdControl);
REX_EXPORT_STUB(__imp__XInputdSetWifiChannel);
REX_EXPORT_STUB(__imp__XInputdGetDevicePid);
REX_EXPORT_STUB(__imp__XInputdGetFailedConnectionOrBind);
REX_EXPORT_STUB(__imp__XInputdSetFailedConnectionOrBindCallback);
REX_EXPORT_STUB(__imp__XInputdSetMinMaxAuthDelay);

// Drv stubs
REX_EXPORT_STUB(__imp__DrvSetSysReqCallback);
REX_EXPORT_STUB(__imp__DrvSetUserBindingCallback);
REX_EXPORT_STUB(__imp__DrvSetContentStorageCallback);
REX_EXPORT_STUB(__imp__DrvSetAutobind);
REX_EXPORT_STUB(__imp__DrvGetContentStorageNotification);
REX_EXPORT_STUB(__imp__DrvXenonButtonPressed);
REX_EXPORT_STUB(__imp__DrvBindToUser);
REX_EXPORT_STUB(__imp__DrvSetDeviceConfigChangeCallback);
REX_EXPORT_STUB(__imp__DrvDeviceConfigChange);
REX_EXPORT_STUB(__imp__DrvSetMicArrayStartCallback);
REX_EXPORT_STUB(__imp__DrvSetAudioLatencyCallback);
