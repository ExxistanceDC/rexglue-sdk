/**
 * @file        rex/ui/overlay/achievement_toast.h
 * @brief       Thread-safe achievement unlock toast - bottom-right corner,
 *              auto-dismisses after a few seconds.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <rex/ui/overlay/achievement_notification.h>
#include <rex/ui/overlay/achievement_icon_cache.h>

namespace rex {
class Runtime;
}  // namespace rex

namespace rex::ui {

class ImmediateDrawer;

class AchievementToastDialog : public AchievementNotificationDialog {
 public:
  AchievementToastDialog(ImGuiDrawer* drawer, ImmediateDrawer* immediate_drawer,
                         rex::Runtime* runtime);
  ~AchievementToastDialog() override;

  // Thread-safe: safe to call from any thread, including guest threads.
  void Push(const rex::system::AchievementEvent& event) override;

 protected:
  void OnDraw(ImGuiIO& io) override;

 private:
  static constexpr float kDisplaySeconds = 4.5f;

  struct PendingToast {
    rex::system::AchievementEvent event;
    std::chrono::steady_clock::time_point arrived;
    std::optional<std::chrono::steady_clock::time_point> visible_since;
  };

  std::mutex mutex_;
  std::deque<PendingToast> queue_;
  AchievementIconCache icon_cache_;

  // The dialog is in the ImGui drawer only while a toast is queued. Any dialog there makes the
  // presenter paint from the UI thread at every display refresh, on top of each guest frame (180
  // presents a second on a 120 Hz display), where it would otherwise present each guest frame once.
  // attach_requested_ (under mutex_): queued toasts, the dialog added or about to be. handle_: this
  // dialog for the UI thread call that adds it, cleared when it is destroyed (UI thread both).
  bool attach_requested_ = false;
  std::shared_ptr<AchievementToastDialog*> handle_;
};

}  // namespace rex::ui
