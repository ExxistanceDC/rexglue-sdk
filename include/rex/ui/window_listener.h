#pragma once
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

#include <rex/ui/ui_event.h>

namespace rex {
namespace ui {

// Virtual interfaces for types that want to listen for Window events.
// Use Window::Add[Input]Listener and Window::Remove[Input]Listener to manage
// active listeners.

class WindowListener {
 public:
  virtual ~WindowListener() = default;

  // OnOpened will be followed by various initial setup listeners.
  virtual void OnOpened(UISetupEvent&) {}
  virtual void OnClosing(UIEvent&) {}

  // Called when the user asks to close the window (close button, Alt+F4).
  // Return false to veto: the window stays open and the vetoing party is
  // expected to close it explicitly later (Window::RequestClose) once it is
  // safe (renderers drained, guest threads stopped). Default accepts.
  virtual bool OnCloseRequested(UIEvent&) { return true; }

  virtual void OnMinimized(UIEvent&) {}
  virtual void OnRestored(UIEvent&) {}

  virtual void OnDpiChanged(UISetupEvent&) {}
  virtual void OnResize(UISetupEvent&) {}
  // The window's place outside fullscreen has changed - the user moved,
  // resized, maximized or restored it: Window::HasDesiredPosition /
  // GetDesiredX / GetDesiredY, GetDesiredLogicalWidth / Height and
  // IsDesiredMaximized give the new one. On Windows a drag usually ends in one
  // (the events wait for the end of the move / size loop); elsewhere it may
  // come many times during a drag, so a listener that writes files should wait
  // for the changes to stop.
  virtual void OnPlacementChanged(UIEvent&) {}

  virtual void OnGotFocus(UISetupEvent&) {}
  virtual void OnLostFocus(UISetupEvent&) {}

  virtual void OnFileDrop(FileDropEvent&) {}
};

class WindowInputListener {
 public:
  virtual ~WindowInputListener() = default;

  virtual void OnKeyDown(KeyEvent&) {}
  virtual void OnKeyUp(KeyEvent&) {}
  virtual void OnKeyChar(KeyEvent&) {}

  virtual void OnMouseDown(MouseEvent&) {}
  virtual void OnMouseMove(MouseEvent&) {}
  virtual void OnMouseUp(MouseEvent&) {}
  virtual void OnMouseWheel(MouseEvent&) {}

  virtual void OnTouchEvent(TouchEvent&) {}
};

}  // namespace ui
}  // namespace rex
