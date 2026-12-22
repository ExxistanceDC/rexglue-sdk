// ReXApp::OnDestroy closes a window that is still open once the app has quit, so that its listeners
// (the runtime's input drivers, which outlive it) let go of it in their OnClosing: the close must
// reach them, at once, after the message loop has ended.

#include <cstdlib>
#include <memory>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include <rex/cvar.h>
#include <rex/ui/flags.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>
#include <rex/ui/windowed_app_context_sdl.h>

namespace {

// As an input driver: removes itself and runs the rest of its detaching in the UI thread.
class DetachingListener : public rex::ui::WindowListener {
 public:
  explicit DetachingListener(rex::ui::Window* window) : window_(window) {
    window_->AddListener(this);
  }

  void OnClosing(rex::ui::UIEvent&) override {
    window_->app_context().CallInUIThreadSynchronous([this] {
      window_->RemoveListener(this);
      window_ = nullptr;
    });
  }

  bool attached() const { return window_ != nullptr; }

 private:
  rex::ui::Window* window_;
};

}  // namespace

TEST_CASE("Window: a close after the app quit still detaches the listeners", "[ui][sdl]") {
  // See sdl_quit_watch_test.cpp: the environment SDL reads once per process.
#if defined(_WIN32)
  _putenv_s("SDL_AUDIO_DRIVER", "rex-no-such-audio-driver");
#else
  setenv("SDL_AUDIO_DRIVER", "rex-no-such-audio-driver", 1);
#endif
  const std::string saved_driver = REXCVAR_GET(video_driver);
  REXCVAR_SET(video_driver, std::string("offscreen"));
  {
    rex::ui::SDLWindowedAppContext context;
    if (!context.Initialize()) {
      REXCVAR_SET(video_driver, saved_driver);
      SKIP("SDL's offscreen video driver is not available");
    }
    std::unique_ptr<rex::ui::Window> window = rex::ui::Window::Create(context, "unit test window");
    REQUIRE(window);
    REQUIRE(window->Open());
    DetachingListener listener(window.get());

    context.CallInUIThreadDeferred([&context] { context.QuitFromUIThread(); });
    context.RunMainMessageLoop();
    REQUIRE(listener.attached());

    window->RequestClose();
    CHECK_FALSE(listener.attached());
    CHECK(window->phase() == rex::ui::Window::Phase::kClosedOpenable);
    window.reset();
  }
  REXCVAR_SET(video_driver, saved_driver);
}
