/**
 * @file        ui/window_sdl.cpp
 * @brief       SDL3 implementation of the Window abstraction
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's window_win.cc (Ben Vanik, 2020).
 */

#include <rex/ui/window_sdl.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

#define UTF_CPP_CPLUSPLUS 201703L  // -fno-char8_t
#include <utf8.h>

#include <rex/cvar.h>
#include <rex/graphics/video_mode_util.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/flags.h>
#include <rex/ui/sdl_virtual_key.h>

#if REX_PLATFORM_WIN32
#include <rex/ui/surface_win.h>
#elif REX_PLATFORM_MAC
#include <CoreFoundation/CoreFoundation.h>
#include <SDL3/SDL_metal.h>

#include <rex/ui/surface_mac.h>
#else
#include <X11/Xlib-xcb.h>
#include <rex/ui/surface_gnulinux.h>
#endif

namespace rex::ui {

namespace {

// SDL timer callback (runs on SDL's timer thread): defer the actual hide to
// the UI thread. The deferred function only touches the global SDL cursor and
// the window's nonvirtual cursor-visibility getter; the window owns the timer
// and removes it before destroying the SDL window.
Uint32 CursorAutoHideTimerCallback(void* userdata, SDL_TimerID timer_id, Uint32 interval) {
  (void)timer_id;
  (void)interval;
  auto* window = static_cast<WindowSDL*>(userdata);
  window->app_context().CallInUIThreadDeferred([window] {
    if (window->GetCursorVisibility() == Window::CursorVisibility::kAutoHidden) {
      SDL_HideCursor();
    }
  });
  return 0;  // One-shot.
}

MouseEvent::Button TranslateSDLMouseButton(Uint8 button) {
  switch (button) {
    case SDL_BUTTON_LEFT:
      return MouseEvent::Button::kLeft;
    case SDL_BUTTON_RIGHT:
      return MouseEvent::Button::kRight;
    case SDL_BUTTON_MIDDLE:
      return MouseEvent::Button::kMiddle;
    case SDL_BUTTON_X1:
      return MouseEvent::Button::kX1;
    case SDL_BUTTON_X2:
      return MouseEvent::Button::kX2;
    default:
      return MouseEvent::Button::kNone;
  }
}

}  // namespace

std::unique_ptr<Window> Window::Create(WindowedAppContext& app_context,
                                       const std::string_view title) {
  uint32_t width = 0;
  uint32_t height = 0;
  ResolveConfiguredLogicalSize(width, height);
  return std::make_unique<WindowSDL>(app_context, title, width, height);
}

WindowSDL::WindowSDL(WindowedAppContext& app_context, const std::string_view title,
                     uint32_t desired_logical_width, uint32_t desired_logical_height)
    : Window(app_context, title, desired_logical_width, desired_logical_height) {}

WindowSDL::~WindowSDL() {
  EnterDestructor();
  DestroySDLWindow();
}

bool WindowSDL::OpenImpl() {
  // SDL window coordinates are physical pixels on Windows and X11. Cocoa
  // uses logical points and applies the backing scale itself.
  SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
  // A desired position opens the window there, at its size on that display -
  // fullscreen goes to that display too. Without one SDL centers the window on
  // the primary display (the monitor cvar may then move it).
  const bool positioned = HasDesiredPosition();
  SDL_DisplayID display = 0;
  if (positioned) {
    const SDL_Point corner = {GetDesiredX(), GetDesiredY()};
    display = SDL_GetDisplayForPoint(&corner);
  }
  int initial_width = 0;
  int initial_height = 0;
  DesiredWindowSize(display, initial_width, initial_height);
  SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, GetTitle().c_str());
  SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, initial_width);
  SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, initial_height);
  SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, Sint64(flags));
  if (positioned) {
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, GetDesiredX());
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, GetDesiredY());
  }
  sdl_window_ = SDL_CreateWindowWithProperties(props);
  SDL_DestroyProperties(props);
  if (!sdl_window_) {
    REXLOG_ERROR("SDL_CreateWindow failed: {}", SDL_GetError());
    return false;
  }
  sdl_window_id_ = SDL_GetWindowID(sdl_window_);
  sdl_app_context().RegisterWindow(sdl_window_id_, this);

  if (!positioned) {
    CenterOnConfiguredDisplay();
  }
  if (IsDesiredMaximized()) {
    // Hidden: SDL maximizes it when shown, before fullscreen, so leaving fullscreen returns to it.
    SDL_MaximizeWindow(sdl_window_);
  }

  if (IsFullscreen()) {
    ApplyFullscreenModeNow();
    SDL_SetWindowFullscreen(sdl_window_, true);
  }
#if REX_PLATFORM_MAC
  CFPreferencesSetAppValue(CFSTR("ApplePressAndHoldEnabled"), kCFBooleanFalse,
                           kCFPreferencesCurrentApplication);
  CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
#endif
  // SDL3 requires explicit opt in for text input events. Reapplied from the
  // desired state so a reopened window comes back with the state it had.
  ApplyTextInputActiveNow();
  ApplyCursorVisibilityNow();
  SDL_ShowWindow(sdl_window_);
  if (!IsFullscreen()) {
    SDL_SyncWindow(sdl_window_);
    FitWindowOnDisplay(!positioned);
  }

  // Actualize state for the common Window code. Listener dispatch is handled
  // by Window::Open after OpenImpl returns; these only record initial state.
  int pixel_width = 0;
  int pixel_height = 0;
  SDL_GetWindowSizeInPixels(sdl_window_, &pixel_width, &pixel_height);
  WindowDestructionReceiver destruction_receiver(this);
  OnActualSizeUpdate(uint32_t(pixel_width), uint32_t(pixel_height), destruction_receiver);
  if (destruction_receiver.IsWindowDestroyed()) {
    return true;
  }
  if (SDL_GetWindowFlags(sdl_window_) & SDL_WINDOW_INPUT_FOCUS) {
    OnFocusUpdate(true, destruction_receiver);
  }
  return true;
}

void WindowSDL::RequestCloseImpl() {
  PerformClose();
}

void WindowSDL::PerformClose() {
  WindowDestructionReceiver destruction_receiver(this);
  OnBeforeClose(destruction_receiver);
  if (destruction_receiver.IsWindowDestroyed()) {
    return;
  }
  DestroySDLWindow();
  OnAfterClose();
}

void WindowSDL::DestroySDLWindow() {
  if (cursor_hide_timer_) {
    SDL_RemoveTimer(cursor_hide_timer_);
    cursor_hide_timer_ = 0;
  }
  if (sdl_window_) {
    sdl_app_context().UnregisterWindow(sdl_window_id_);
    SDL_DestroyWindow(sdl_window_);
    sdl_window_ = nullptr;
    sdl_window_id_ = 0;
  }
}

void* WindowSDL::GetNativeWindowHandle() const {
#if REX_PLATFORM_WIN32
  if (!sdl_window_) {
    return nullptr;
  }
  return SDL_GetPointerProperty(SDL_GetWindowProperties(sdl_window_),
                                SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
#else
  return nullptr;
#endif
}

bool WindowSDL::SetRelativeMouseMode(bool enable) {
  if (!sdl_window_) {
    return false;
  }
  if (!SDL_SetWindowRelativeMouseMode(sdl_window_, enable)) {
    REXLOG_WARN("SDL_SetWindowRelativeMouseMode({}) failed: {}", enable, SDL_GetError());
    return false;
  }
  return enable;
}

bool WindowSDL::WarpMouseToCenter(int32_t& x_out, int32_t& y_out) {
  if (!sdl_window_) {
    return false;
  }
  int width = 0;
  int height = 0;
  SDL_GetWindowSize(sdl_window_, &width, &height);
  if (width <= 0 || height <= 0) {
    return false;
  }
  float center_x = float(width) * 0.5f;
  float center_y = float(height) * 0.5f;
  SDL_WarpMouseInWindow(sdl_window_, center_x, center_y);
  // The warp reports nothing back and compositors may drop it, so confirm.
  float actual_x = 0.0f;
  float actual_y = 0.0f;
  SDL_GetMouseState(&actual_x, &actual_y);
  if (std::fabs(actual_x - center_x) > 1.0f || std::fabs(actual_y - center_y) > 1.0f) {
    return false;
  }
  float density = GetPixelDensity();
  x_out = int32_t(center_x * density);
  y_out = int32_t(center_y * density);
  return true;
}

bool WindowSDL::GetDisplayPixelSize(uint32_t& width, uint32_t& height) const {
  if (!sdl_window_) {
    return false;
  }
  const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(sdl_window_));
  if (!mode) {
    return false;
  }
  width = uint32_t(float(mode->w) * mode->pixel_density);
  height = uint32_t(float(mode->h) * mode->pixel_density);
  return width > 0 && height > 0;
}

float WindowSDL::GetPixelDensity() const {
  float density = sdl_window_ ? SDL_GetWindowPixelDensity(sdl_window_) : 1.0f;
  return density > 0.0f ? density : 1.0f;
}

uint32_t WindowSDL::GetLatestDpiImpl() const {
  float scale = sdl_window_ ? SDL_GetWindowDisplayScale(sdl_window_)
                            : SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
  if (scale <= 0.0f) {
    return GetMediumDpi();
  }
  return uint32_t(scale * float(GetMediumDpi()) + 0.5f);
}

void WindowSDL::ApplyNewFullscreen() {
  if (!sdl_window_) {
    return;
  }
  const bool was_fullscreen = (SDL_GetWindowFlags(sdl_window_) & SDL_WINDOW_FULLSCREEN) != 0;
  ApplyFullscreenModeNow();
  SDL_SetWindowFullscreen(sdl_window_, IsFullscreen());
  if (!IsFullscreen() && was_fullscreen) {
    // Back to the desired place - also a size requested while fullscreen (dropped by
    // ApplyNewDesiredLogicalSize) - rather than where SDL restores it: a window opened fullscreen
    // has no windowed rectangle of its own yet. It also brings the title bar back on screen. (A
    // windowed window stays as it is: RefreshFullscreen comes for a new fullscreen mode too.)
    SDL_SyncWindow(sdl_window_);
    ApplyWindowedPlacement();
  }
}

void WindowSDL::DesiredWindowSize(SDL_DisplayID display, int& width, int& height) const {
#if REX_PLATFORM_MAC
  (void)display;
  width = int(GetDesiredLogicalWidth());
  height = int(GetDesiredLogicalHeight());
#else
  // At the DPI of the display the window goes to (its own before it exists is the primary's).
  uint32_t dpi = GetDpi();
  if (display) {
    const float scale = SDL_GetDisplayContentScale(display);
    if (scale > 0.0f) {
      dpi = uint32_t(scale * float(GetMediumDpi()) + 0.5f);
    }
  }
  width = int(ConvertSizeDpi(GetDesiredLogicalWidth(), dpi, GetMediumDpi()));
  height = int(ConvertSizeDpi(GetDesiredLogicalHeight(), dpi, GetMediumDpi()));
#endif
}

void WindowSDL::ApplyWindowedPlacement() {
  if (!sdl_window_ || IsFullscreen()) {
    return;
  }
  const SDL_WindowFlags flags = SDL_GetWindowFlags(sdl_window_);
  if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) {
    return;
  }
  if (IsDesiredMaximized()) {
    // Maximized already (SDL returns a window from fullscreen to it): on the display it is on.
    if (!(flags & SDL_WINDOW_MAXIMIZED)) {
      PlaceNormalWindow();  // where it returns to from maximized
      SDL_MaximizeWindow(sdl_window_);
      SDL_SyncWindow(sdl_window_);
    }
    return;
  }
  if (flags & SDL_WINDOW_MAXIMIZED) {
    SDL_RestoreWindow(sdl_window_);
    SDL_SyncWindow(sdl_window_);
  }
  PlaceNormalWindow();
}

void WindowSDL::PlaceNormalWindow() {
  const bool positioned = HasDesiredPosition();
  SDL_DisplayID display = 0;
  if (positioned) {
    const SDL_Point corner = {GetDesiredX(), GetDesiredY()};
    display = SDL_GetDisplayForPoint(&corner);
  }
  int width = 0, height = 0;
  DesiredWindowSize(display, width, height);
  if (width > 0 && height > 0) {
    SDL_SetWindowSize(sdl_window_, width, height);
  }
  if (positioned) {
    SDL_SetWindowPosition(sdl_window_, GetDesiredX(), GetDesiredY());
  }
  SDL_SyncWindow(sdl_window_);
  FitWindowOnDisplay(!positioned);
}

void WindowSDL::FitWindowOnDisplay(bool center) {
  if (!sdl_window_ || (SDL_GetWindowFlags(sdl_window_) &
                       (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) {
    return;
  }
  const SDL_DisplayID display = SDL_GetDisplayForWindow(sdl_window_);
  SDL_Rect usable = {};
  if (!display || !SDL_GetDisplayUsableBounds(display, &usable)) {
    return;
  }
  // The frame counts too: a window leaving fullscreen keeps its client area at the screen's
  // corner, and one as tall as the screen has its title bar above the top edge - either way
  // there is nothing to grab it by.
  int top = 0, left = 0, bottom = 0, right = 0;
  SDL_GetWindowBordersSize(sdl_window_, &top, &left, &bottom, &right);
  const int max_width = usable.w - left - right;
  const int max_height = usable.h - top - bottom;
  if (max_width <= 0 || max_height <= 0) {
    return;
  }
  int width = 0, height = 0;
  SDL_GetWindowSize(sdl_window_, &width, &height);
  if (width > max_width || height > max_height) {
    width = std::min(width, max_width);
    height = std::min(height, max_height);
    SDL_SetWindowSize(sdl_window_, width, height);
  }
  // The client area's corner: centered, or moved only as far as needed to bring the window in.
  const int min_x = usable.x + left, max_x = min_x + max_width - width;
  const int min_y = usable.y + top, max_y = min_y + max_height - height;
  int x = 0, y = 0;
  SDL_GetWindowPosition(sdl_window_, &x, &y);
  const int new_x = center ? min_x + (max_width - width) / 2 : std::clamp(x, min_x, max_x);
  const int new_y = center ? min_y + (max_height - height) / 2 : std::clamp(y, min_y, max_y);
  if (new_x != x || new_y != y) {
    SDL_SetWindowPosition(sdl_window_, new_x, new_y);
  }
}

bool WindowSDL::NormalPlacementOnDisplay(SDL_DisplayID display, NormalPlacement& placement) const {
  if (!display || !HasDesiredPosition()) {
    return false;
  }
  int width = 0, height = 0;
  DesiredWindowSize(0, width, height);
  const SDL_Point middle = {GetDesiredX() + width / 2, GetDesiredY() + height / 2};
  if (SDL_GetDisplayForPoint(&middle) == display) {
    return false;
  }
  SDL_Rect usable = {};
  if (!SDL_GetDisplayUsableBounds(display, &usable)) {
    return false;
  }
  DesiredWindowSize(display, width, height);
  placement.x = usable.x + std::max(0, (usable.w - width) / 2);
  placement.y = usable.y + std::max(0, (usable.h - height) / 2);
  placement.logical_width = GetDesiredLogicalWidth();
  placement.logical_height = GetDesiredLogicalHeight();
  return true;
}

void WindowSDL::TrackPlacement(WindowDestructionReceiver& destruction_receiver) {
  // While fullscreen (also on the way in or out, when IsFullscreen already says where it is going)
  // the window's rectangle is the display's, not the place it returns to.
  if (!sdl_window_ || IsFullscreen()) {
    return;
  }
  const SDL_WindowFlags flags = SDL_GetWindowFlags(sdl_window_);
  if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) {
    return;
  }
  NormalPlacement normal = {};
  if (flags & SDL_WINDOW_MAXIMIZED) {
    // Maximized on another display than its normal place (dragged to that display's top edge):
    // it returns from maximized there, centered, as SDL does when leaving fullscreen.
    const bool moved = NormalPlacementOnDisplay(SDL_GetDisplayForWindow(sdl_window_), normal);
    OnPlacementUpdate(true, moved ? &normal : nullptr, destruction_receiver);
    return;
  }
  int width = 0, height = 0;
  SDL_GetWindowPosition(sdl_window_, &normal.x, &normal.y);
  SDL_GetWindowSize(sdl_window_, &width, &height);
  if (width <= 0 || height <= 0) {
    return;
  }
#if REX_PLATFORM_MAC
  // Cocoa reports the client size in logical points.
  normal.logical_width = uint32_t(width);
  normal.logical_height = uint32_t(height);
#else
  // The desired logical size stays if it still gives this size: converting back and forth would
  // creep by a pixel at a scaled DPI.
  normal.logical_width = SizeToPhysical(GetDesiredLogicalWidth()) == uint32_t(width)
                             ? GetDesiredLogicalWidth()
                             : SizeToLogical(uint32_t(width));
  normal.logical_height = SizeToPhysical(GetDesiredLogicalHeight()) == uint32_t(height)
                              ? GetDesiredLogicalHeight()
                              : SizeToLogical(uint32_t(height));
#endif
  OnPlacementUpdate(false, &normal, destruction_receiver);
}

void WindowSDL::FollowDisplayInFullscreen(WindowDestructionReceiver& destruction_receiver) {
  // A fullscreen window moved to another display (Win+Shift+arrow) takes its windowed place
  // along: leaving fullscreen, or opening next time, shows it on that display.
  if (!sdl_window_ || !IsFullscreen()) {
    return;
  }
  NormalPlacement normal = {};
  if (NormalPlacementOnDisplay(SDL_GetDisplayForWindow(sdl_window_), normal)) {
    OnPlacementUpdate(IsDesiredMaximized(), &normal, destruction_receiver);
  }
}

void WindowSDL::ApplyNewDesiredPosition() {
  if (!sdl_window_ || IsFullscreen() ||
      (SDL_GetWindowFlags(sdl_window_) &
       (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) {
    return;
  }
  SDL_SetWindowPosition(sdl_window_, GetDesiredX(), GetDesiredY());
  SDL_SyncWindow(sdl_window_);
  FitWindowOnDisplay(false);
}

void WindowSDL::ApplyNewDesiredMaximized() {
  ApplyWindowedPlacement();
}

void WindowSDL::ApplyNewMonitor() {
  if (!sdl_window_) {
    return;
  }
  const bool was_fullscreen = IsFullscreen();
  if (was_fullscreen) {
    SDL_SetWindowFullscreen(sdl_window_, false);
    SDL_SyncWindow(sdl_window_);
  }
  CenterOnConfiguredDisplay();
  if (was_fullscreen) {
    ApplyFullscreenModeNow();
    SDL_SetWindowFullscreen(sdl_window_, true);
  }
}

void WindowSDL::ApplyNewDesiredLogicalSize() {
  if (!sdl_window_ || (SDL_GetWindowFlags(sdl_window_) &
                       (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) {
    return;
  }
  int width = 0, height = 0;
  DesiredWindowSize(0, width, height);
  SDL_SetWindowSize(sdl_window_, width, height);
  SDL_SyncWindow(sdl_window_);
  // The window keeps its corner where it was put, moving only as far as the new size needs to fit
  // on the display; one never placed is centered.
  FitWindowOnDisplay(!HasDesiredPosition());
}

void WindowSDL::CenterOnConfiguredDisplay() {
  const int32_t monitor_index = GetMonitor();
  if (!sdl_window_ || monitor_index <= 0) {
    return;
  }
  int display_count = 0;
  SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
  if (!displays) {
    return;
  }
  if (monitor_index <= display_count) {
    SDL_DisplayID display = displays[monitor_index - 1];
    SDL_SetWindowPosition(sdl_window_, SDL_WINDOWPOS_CENTERED_DISPLAY(display),
                          SDL_WINDOWPOS_CENTERED_DISPLAY(display));
  } else {
    REXLOG_WARN("monitor cvar is {} but only {} display(s) present; using default", monitor_index,
                display_count);
  }
  SDL_free(displays);
}

void WindowSDL::ApplyFullscreenModeNow() {
  if (!sdl_window_) {
    return;
  }
  if (!REXCVAR_GET(fullscreen_exclusive)) {
    SDL_SetWindowFullscreenMode(sdl_window_, nullptr);
    return;
  }

  const SDL_DisplayID display = SDL_GetDisplayForWindow(sdl_window_);
  int32_t width = 0;
  int32_t height = 0;
  if ((!rex::graphics::video_mode_util::TryParseResolutionPreset(REXCVAR_GET(fullscreen_mode),
                                                                 width, height) ||
       width <= 0 || height <= 0) &&
      (!rex::graphics::video_mode_util::TryGetResolutionPresetFromCVar(width, height) ||
       width <= 0 || height <= 0)) {
    const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(display);
    if (!desktop) {
      REXLOG_WARN("No desktop mode for display {}: staying borderless", uint32_t(display));
      SDL_SetWindowFullscreenMode(sdl_window_, nullptr);
      return;
    }
    width = desktop->w;
    height = desktop->h;
  }

  SDL_DisplayMode mode = {};
  if (!SDL_GetClosestFullscreenDisplayMode(display, width, height, 0.0f, true, &mode)) {
    REXLOG_WARN("Display {} has no mode near {}x{}: staying borderless", uint32_t(display), width,
                height);
    SDL_SetWindowFullscreenMode(sdl_window_, nullptr);
    return;
  }
  if (!SDL_SetWindowFullscreenMode(sdl_window_, &mode)) {
    REXLOG_WARN("SDL_SetWindowFullscreenMode({}x{}) failed: {}", mode.w, mode.h, SDL_GetError());
    return;
  }
  REXLOG_INFO("Exclusive fullscreen mode {}x{} @ {:.3g}Hz on display {}", mode.w, mode.h,
              mode.refresh_rate, uint32_t(display));
}

void WindowSDL::ApplyNewTitle() {
  if (!sdl_window_) {
    return;
  }
  SDL_SetWindowTitle(sdl_window_, GetTitle().c_str());
}

void WindowSDL::ApplyNewMouseCapture() {
  SDL_CaptureMouse(true);
}

void WindowSDL::ApplyNewMouseRelease() {
  SDL_CaptureMouse(false);
}

void WindowSDL::ApplyNewTextInputActive() {
  ApplyTextInputActiveNow();
}

void WindowSDL::ApplyTextInputActiveNow() {
  if (!sdl_window_) {
    return;
  }
  if (IsTextInputActive()) {
    SDL_StartTextInput(sdl_window_);
  } else {
    SDL_StopTextInput(sdl_window_);
  }
}

void WindowSDL::ApplyNewCursorVisibility(CursorVisibility old_cursor_visibility) {
  (void)old_cursor_visibility;
  ApplyCursorVisibilityNow();
}

void WindowSDL::ApplyCursorVisibilityNow() {
  switch (GetCursorVisibility()) {
    case CursorVisibility::kVisible:
      if (cursor_hide_timer_) {
        SDL_RemoveTimer(cursor_hide_timer_);
        cursor_hide_timer_ = 0;
      }
      SDL_ShowCursor();
      break;
    case CursorVisibility::kHidden:
      if (cursor_hide_timer_) {
        SDL_RemoveTimer(cursor_hide_timer_);
        cursor_hide_timer_ = 0;
      }
      SDL_HideCursor();
      break;
    case CursorVisibility::kAutoHidden:
      // Hide immediately (see the contract in window.h: switching to
      // kAutoHidden hides instantly, e.g. when entering fullscreen); the
      // mouse-motion handler reveals the cursor and re-arms the timer.
      SDL_HideCursor();
      break;
  }
}

void WindowSDL::RearmCursorAutoHideTimer() {
  if (cursor_hide_timer_) {
    SDL_RemoveTimer(cursor_hide_timer_);
  }
  cursor_hide_timer_ = SDL_AddTimer(GetCursorAutoHideDelayMs(), CursorAutoHideTimerCallback, this);
}

void WindowSDL::FocusImpl() {
  if (!sdl_window_) {
    return;
  }
  SDL_RaiseWindow(sdl_window_);
}

std::unique_ptr<Surface> WindowSDL::CreateSurfaceImpl(Surface::TypeFlags allowed_types) {
  if (!sdl_window_) {
    return nullptr;
  }
#if REX_PLATFORM_WIN32
  SDL_PropertiesID props = SDL_GetWindowProperties(sdl_window_);
  if (allowed_types & Surface::kTypeFlag_Win32Hwnd) {
    HWND hwnd = static_cast<HWND>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    HINSTANCE hinstance = static_cast<HINSTANCE>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr));
    if (hwnd) {
      return std::make_unique<Win32HwndSurface>(hinstance, hwnd);
    }
  }
#elif REX_PLATFORM_MAC
  if (allowed_types & Surface::kTypeFlag_CAMetalLayer) {
    SDL_MetalView metal_view = SDL_Metal_CreateView(sdl_window_);
    if (metal_view) {
      void* layer = SDL_Metal_GetLayer(metal_view);
      if (layer) {
        return std::make_unique<CAMetalLayerSurface>(sdl_window_, metal_view, layer);
      }
      SDL_Metal_DestroyView(metal_view);
    }
  }
#else
  SDL_PropertiesID props = SDL_GetWindowProperties(sdl_window_);
  if (allowed_types & Surface::kTypeFlag_WaylandSurface) {
    auto* wl_display_ptr = static_cast<struct wl_display*>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    auto* wl_surface_ptr = static_cast<struct wl_surface*>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    if (wl_display_ptr && wl_surface_ptr) {
      return std::make_unique<WaylandSurface>(wl_display_ptr, wl_surface_ptr, sdl_window_);
    }
  }
  if (allowed_types & Surface::kTypeFlag_XcbWindow) {
    auto* display = static_cast<Display*>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    auto x11_window = static_cast<xcb_window_t>(
        SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    if (display && x11_window) {
      return std::make_unique<XcbWindowSurface>(XGetXCBConnection(display), x11_window);
    }
  }
#endif
  return nullptr;
}

void WindowSDL::RequestPaintImpl() {
  // Coalesce: at most one queued paint event at a time. Callable from non-UI
  // threads; SDL_PushEvent is thread-safe.
  if (paint_pending_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  SDL_Event event{};
  event.type = sdl_app_context().paint_event_type();
  event.user.windowID = sdl_window_id_;
  SDL_PushEvent(&event);
}

void WindowSDL::HandlePaintEvent() {
  paint_pending_.store(false, std::memory_order_release);
  OnPaint();
}

void WindowSDL::HandleDisplayChange() {
  // The same monitor as far as the window knows (a new one comes with
  // SDL_EVENT_WINDOW_DISPLAY_CHANGED); the presenter finds what its surface offers again.
  MonitorUpdateEvent e(this, false);
  OnMonitorUpdate(e);
}

void WindowSDL::HandleWindowEvent(SDL_Event& event) {
  WindowDestructionReceiver destruction_receiver(this);
  switch (event.type) {
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      OnActualSizeUpdate(uint32_t(event.window.data1), uint32_t(event.window.data2),
                         destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_MOVED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_MAXIMIZED:
      // The user-driven position, size and maximized state, as the desired
      // state for the normal windowed state (mirrors the Win32 WM_SIZE
      // handling). Read from the window as it is now rather than from the
      // event: the events of a drag queue up until it ends, and those of a
      // move into or out of fullscreen describe the way there.
      TrackPlacement(destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: {
      UISetupEvent e(this);
      OnDpiChanged(e, destruction_receiver);
      break;
    }
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED: {
      MonitorUpdateEvent e(this, true);
      OnMonitorUpdate(e);
      FollowDisplayInFullscreen(destruction_receiver);
      break;
    }
    case SDL_EVENT_WINDOW_HDR_STATE_CHANGED:
      // The window's display turned HDR on or off (Windows: Use HDR, seen at WM_DISPLAYCHANGE).
      HandleDisplayChange();
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
      OnFocusUpdate(true, destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      OnFocusUpdate(false, destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_EXPOSED:
      // The platform cannot retain the previous image; force the paint.
      OnPaint(true);
      break;
    case SDL_EVENT_WINDOW_MINIMIZED:
      OnMinimized(destruction_receiver);
      break;
    case SDL_EVENT_WINDOW_RESTORED:
      OnRestored(destruction_receiver);
      if (!destruction_receiver.IsWindowDestroyed()) {
        TrackPlacement(destruction_receiver);
      }
      break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      // SDL destroys nothing on its own; this is the veto point.
      if (SendCloseRequestToListeners(destruction_receiver)) {
        if (!destruction_receiver.IsWindowDestroyed()) {
          PerformClose();
        }
      }
      break;
    default:
      break;
  }
}

void WindowSDL::HandleDropEvent(SDL_Event& event) {
  WindowDestructionReceiver destruction_receiver(this);
  FileDropEvent e(this, std::filesystem::path(event.drop.data));
  OnFileDrop(e, destruction_receiver);
}

void WindowSDL::HandleKeyEvent(SDL_Event& event) {
  VirtualKey virtual_key = TranslateSDLScancode(event.key.scancode);
  if (virtual_key == VirtualKey::kNone) {
    return;
  }
  SDL_Keymod mod = event.key.mod;
  KeyEvent e(this, virtual_key, /*repeat_count=*/1,
             /*prev_state=*/event.key.repeat,
             /*modifier_shift_pressed=*/(mod & SDL_KMOD_SHIFT) != 0,
             /*modifier_ctrl_pressed=*/(mod & SDL_KMOD_CTRL) != 0,
             /*modifier_alt_pressed=*/(mod & SDL_KMOD_ALT) != 0,
             /*modifier_super_pressed=*/(mod & SDL_KMOD_GUI) != 0);
  WindowDestructionReceiver destruction_receiver(this);
  if (event.type == SDL_EVENT_KEY_DOWN) {
    OnKeyDown(e, destruction_receiver);
  } else {
    OnKeyUp(e, destruction_receiver);
  }
}

void WindowSDL::HandleTextInputEvent(SDL_Event& event) {
  // Replicate the Win32 WM_CHAR behavior: one OnKeyChar per codepoint with
  // the character code in the virtual key slot.
  const char* text = event.text.text;
  if (!text || !*text) {
    return;
  }
  WindowDestructionReceiver destruction_receiver(this);
  const char* it = text;
  const char* end = text + std::strlen(text);
  while (it < end) {
    uint32_t codepoint = utf8::unchecked::next(it);
    KeyEvent e(this, VirtualKey(codepoint), 1, false, false, false, false, false);
    OnKeyChar(e, destruction_receiver);
    if (destruction_receiver.IsWindowDestroyed()) {
      return;
    }
  }
}

void WindowSDL::HandleMouseEvent(SDL_Event& event) {
  // SDL3 reports float window coordinates; listeners expect physical pixels.
  float density = GetPixelDensity();
  WindowDestructionReceiver destruction_receiver(this);
  switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION: {
      if (GetCursorVisibility() == CursorVisibility::kAutoHidden) {
        SDL_ShowCursor();
        RearmCursorAutoHideTimer();
      }
      MouseEvent e(this, MouseEvent::Button::kNone, int32_t(event.motion.x * density),
                   int32_t(event.motion.y * density), 0, 0, event.motion.xrel * density,
                   event.motion.yrel * density);
      OnMouseMove(e, destruction_receiver);
      break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
      MouseEvent e(this, TranslateSDLMouseButton(event.button.button),
                   int32_t(event.button.x * density), int32_t(event.button.y * density));
      if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        OnMouseDown(e, destruction_receiver);
      } else {
        OnMouseUp(e, destruction_receiver);
      }
      break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
      MouseEvent e(this, MouseEvent::Button::kNone, int32_t(event.wheel.mouse_x * density),
                   int32_t(event.wheel.mouse_y * density),
                   int32_t(event.wheel.x * float(MouseEvent::kScrollPerDetent)),
                   int32_t(event.wheel.y * float(MouseEvent::kScrollPerDetent)));
      OnMouseWheel(e, destruction_receiver);
      break;
    }
    default:
      break;
  }
}

}  // namespace rex::ui
