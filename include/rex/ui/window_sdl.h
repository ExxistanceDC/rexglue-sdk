/**
 * @file        ui/window_sdl.h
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

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string_view>

#include <SDL3/SDL.h>

#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context_sdl.h>

namespace rex::ui {

class WindowSDL final : public Window {
 public:
  WindowSDL(WindowedAppContext& app_context, const std::string_view title,
            uint32_t desired_logical_width, uint32_t desired_logical_height);
  ~WindowSDL() override;

  void* GetNativeWindowHandle() const override;
  bool SetRelativeMouseMode(bool enable) override;
  bool WarpMouseToCenter(int32_t& x_out, int32_t& y_out) override;
  bool GetDisplayPixelSize(uint32_t& width, uint32_t& height) const override;

  // Called by SDLWindowedAppContext on the UI thread.
  void HandleWindowEvent(SDL_Event& event);
  void HandleKeyEvent(SDL_Event& event);
  void HandleTextInputEvent(SDL_Event& event);
  void HandleMouseEvent(SDL_Event& event);
  void HandleDropEvent(SDL_Event& event);
  void HandlePaintEvent();
  // A display changed (added, removed, moved, a mode change; or this window's display's HDR
  // state).
  void HandleDisplayChange();

 protected:
  uint32_t GetLatestDpiImpl() const override;

  bool OpenImpl() override;
  void RequestCloseImpl() override;

  void ApplyNewFullscreen() override;
  void ApplyNewMonitor() override;
  void ApplyNewDesiredLogicalSize() override;
  void ApplyNewDesiredPosition() override;
  void ApplyNewDesiredMaximized() override;
  void ApplyNewTitle() override;
  void ApplyNewMouseCapture() override;
  void ApplyNewMouseRelease() override;
  void ApplyNewCursorVisibility(CursorVisibility old_cursor_visibility) override;
  void ApplyNewTextInputActive() override;
  void FocusImpl() override;

  std::unique_ptr<Surface> CreateSurfaceImpl(Surface::TypeFlags allowed_types) override;
  void RequestPaintImpl() override;

 private:
  SDLWindowedAppContext& sdl_app_context() const {
    return static_cast<SDLWindowedAppContext&>(app_context());
  }

  // Performs the common close choreography (OnBeforeClose, native destroy,
  // OnAfterClose). Used by both RequestCloseImpl and the close-requested
  // event handler.
  void PerformClose();
  void DestroySDLWindow();

  void ApplyFullscreenModeNow();
  void CenterOnConfiguredDisplay();
  // The desired logical size in SDL window coordinates on `display` (at its DPI; 0 = the window's
  // own).
  void DesiredWindowSize(SDL_DisplayID display, int& width, int& height) const;
  // Windowed: the desired place - maximized, or the desired size at the desired position (centered
  // without one) - inside the display's usable area.
  void ApplyWindowedPlacement();
  void PlaceNormalWindow();
  // Windowed: keeps the whole window, frame and title bar, inside the display's usable area
  // (shrinking a client area too large for it); `center` centers it there, else it moves only as
  // far as it must.
  void FitWindowOnDisplay(bool center);
  // If the desired normal place is on another display than `display`: that place centered on
  // `display` (true).
  bool NormalPlacementOnDisplay(SDL_DisplayID display, NormalPlacement& placement) const;
  // The window's place as the user left it, as the desired state (outside fullscreen).
  void TrackPlacement(WindowDestructionReceiver& destruction_receiver);
  void FollowDisplayInFullscreen(WindowDestructionReceiver& destruction_receiver);
  void ApplyCursorVisibilityNow();
  void ApplyTextInputActiveNow();
  void RearmCursorAutoHideTimer();

  // Ratio between SDL window coordinates and the physical pixels listeners
  // expect. Never zero.
  float GetPixelDensity() const;

  SDL_Window* sdl_window_ = nullptr;
  SDL_WindowID sdl_window_id_ = 0;
  std::atomic<bool> paint_pending_{false};
  // Auto-hide cursor bookkeeping (CursorVisibility::kAutoHidden).
  SDL_TimerID cursor_hide_timer_ = 0;
};

}  // namespace rex::ui
