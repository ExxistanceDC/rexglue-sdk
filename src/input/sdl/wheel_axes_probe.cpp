/**
 * @file        input/sdl/wheel_axes_probe.cpp
 * @brief       What a wheel's or pedal set's axes are, read from the device itself, in the order SDL
 *              numbers them (rex/input/sdl/sdl_wheel.h ReadAxisUsages).
 *
 * SDL tells a joystick's axes only by number, and the same wheel numbers them differently per
 * system and per driver (rex/input/wheel_layout.h). The device's own description says what each
 * axis is: on Windows DirectInput lists each axis object with its HID usage, on Linux evdev lists
 * the ABS codes the kernel gave the HID usages. Each is put in the order SDL's driver for that
 * route uses; the caller checks the count against SDL's and falls back to the layout's numbers
 * when they differ.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/input/sdl/sdl_wheel.h>

#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <windows.h>
#include <dinput.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace rex::input::sdl {

#if defined(_WIN32)

namespace {

struct FindContext {
  IDirectInput8W* dinput = nullptr;
  std::wstring want_path;  // upper case, as SDL keeps it
  uint16_t vendor = 0;
  uint16_t product = 0;
  GUID by_path = {};
  GUID by_ids = {};
  bool found_path = false;
  int found_ids = 0;
};

std::wstring Upper(std::wstring text) {
  for (wchar_t& c : text) {
    c = static_cast<wchar_t>(towupper(c));
  }
  return text;
}

BOOL CALLBACK FindDevice(LPCDIDEVICEINSTANCEW instance, LPVOID context_pointer) {
  auto* context = static_cast<FindContext*>(context_pointer);
  // guidProduct.Data1 holds the USB ids: product in the high word, vendor in the low.
  const uint16_t vendor = static_cast<uint16_t>(instance->guidProduct.Data1 & 0xffff);
  const uint16_t product = static_cast<uint16_t>(instance->guidProduct.Data1 >> 16);
  if (vendor != context->vendor || product != context->product) {
    return DIENUM_CONTINUE;
  }
  context->found_ids++;
  context->by_ids = instance->guidInstance;
  IDirectInputDevice8W* device = nullptr;
  if (SUCCEEDED(context->dinput->CreateDevice(instance->guidInstance, &device, nullptr))) {
    DIPROPGUIDANDPATH path = {};
    path.diph.dwSize = sizeof(path);
    path.diph.dwHeaderSize = sizeof(path.diph);
    path.diph.dwHow = DIPH_DEVICE;
    if (SUCCEEDED(device->GetProperty(DIPROP_GUIDANDPATH, &path.diph)) &&
        Upper(path.wszPath) == context->want_path) {
      context->by_path = instance->guidInstance;
      context->found_path = true;
    }
    device->Release();
  }
  return context->found_path ? DIENUM_STOP : DIENUM_CONTINUE;
}

BOOL CALLBACK ListAxis(LPCDIDEVICEOBJECTINSTANCEW object, LPVOID axes_pointer) {
  auto* axes = static_cast<std::vector<wheel::DiAxis>*>(axes_pointer);
  wheel::DiAxisType type = wheel::DiAxisType::kOther;
  const GUID& kind = object->guidType;
  if (kind == GUID_XAxis) {
    type = wheel::DiAxisType::kX;
  } else if (kind == GUID_YAxis) {
    type = wheel::DiAxisType::kY;
  } else if (kind == GUID_ZAxis) {
    type = wheel::DiAxisType::kZ;
  } else if (kind == GUID_RxAxis) {
    type = wheel::DiAxisType::kRx;
  } else if (kind == GUID_RyAxis) {
    type = wheel::DiAxisType::kRy;
  } else if (kind == GUID_RzAxis) {
    type = wheel::DiAxisType::kRz;
  } else if (kind == GUID_Slider) {
    type = wheel::DiAxisType::kSlider;
  }
  axes->push_back({type, object->wUsagePage, object->wUsage});
  return DIENUM_CONTINUE;
}

}  // namespace

std::vector<wheel::AxisUsage> ReadAxisUsages(const char* path, uint16_t vendor, uint16_t product,
                                             std::string* note) {
  using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
  HMODULE module = LoadLibraryW(L"dinput8.dll");
  if (!module) {
    *note = "dinput8.dll not loaded";
    return {};
  }
  std::vector<wheel::AxisUsage> usages;
  auto create = reinterpret_cast<DirectInput8CreateFn>(GetProcAddress(module, "DirectInput8Create"));
  IDirectInput8W* dinput = nullptr;
  if (!create || FAILED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W,
                               reinterpret_cast<LPVOID*>(&dinput), nullptr))) {
    *note = "DirectInput not available";
    FreeLibrary(module);
    return {};
  }
  FindContext context;
  context.dinput = dinput;
  context.vendor = vendor;
  context.product = product;
  if (path && *path) {
    const int length = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (length > 0) {
      std::wstring wide(static_cast<size_t>(length), L'\0');
      MultiByteToWideChar(CP_UTF8, 0, path, -1, wide.data(), length);
      wide.resize(wcslen(wide.c_str()));
      context.want_path = Upper(wide);
    }
  }
  dinput->EnumDevices(DI8DEVCLASS_GAMECTRL, FindDevice, &context, DIEDFL_ATTACHEDONLY);
  GUID instance = {};
  if (context.found_path) {
    instance = context.by_path;
  } else if (context.found_ids == 1) {
    instance = context.by_ids;  // one device with these ids: it, whatever its path reads
  }
  if (!context.found_path && context.found_ids != 1) {
    *note = context.found_ids ? "several devices with these ids, none with SDL's path"
                              : "not found in DirectInput's list";
  } else {
    IDirectInputDevice8W* device = nullptr;
    if (SUCCEEDED(dinput->CreateDevice(instance, &device, nullptr))) {
      std::vector<wheel::DiAxis> axes;
      device->EnumObjects(ListAxis, &axes, DIDFT_AXIS);
      device->Release();
      usages = wheel::DirectInputAxisOrder(axes);
      *note = "DirectInput's axis objects";
    } else {
      *note = "DirectInput could not open it";
    }
  }
  dinput->Release();
  FreeLibrary(module);
  return usages;
}

#elif defined(__linux__)

std::vector<wheel::AxisUsage> ReadAxisUsages(const char* path, uint16_t /*vendor*/,
                                             uint16_t /*product*/, std::string* note) {
  if (!path || std::strncmp(path, "/dev/input/event", 16) != 0) {
    *note = "not an evdev device";
    return {};
  }
  const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    *note = "could not open its event device";
    return {};
  }
  constexpr size_t kBitsPerLong = sizeof(unsigned long) * 8;
  unsigned long bits[(ABS_CNT + kBitsPerLong - 1) / kBitsPerLong] = {};
  std::vector<wheel::EvdevAxis> present;
  if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(bits)), bits) >= 0) {
    for (int code = 0; code < ABS_MAX; code++) {
      if (!(bits[code / kBitsPerLong] & (1ul << (code % kBitsPerLong)))) {
        continue;
      }
      input_absinfo info = {};
      if (ioctl(fd, EVIOCGABS(code), &info) < 0) {
        continue;  // SDL skips it too
      }
      present.push_back({code, info.minimum, info.maximum, info.fuzz, info.flat, info.resolution});
    }
    *note = "evdev's axis codes";
  } else {
    *note = "evdev did not list its axes";
  }
  close(fd);
  return wheel::EvdevAxisOrder(present);
}

#else

std::vector<wheel::AxisUsage> ReadAxisUsages(const char*, uint16_t, uint16_t, std::string* note) {
  *note = "not read on this system";
  return {};
}

#endif

}  // namespace rex::input::sdl
