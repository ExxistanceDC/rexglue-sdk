// The SDL app context's quit request and SDL's event-watch lock. SDL calls event watchers with that
// lock held, and every SDL_PushEvent (CallInUIThread, from any thread) waits for it. A window close
// run inside the watcher therefore deadlocked with any thread that held a lock the close needs while
// it posted to the UI thread (the keyboard and mouse driver's mutex: the process never quit after its
// window closed). Off macOS the quit request is handled from the event queue instead, so a close
// listener can take a lock another thread holds across a post.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include <rex/cvar.h>
#include <rex/platform.h>
#include <rex/ui/flags.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>
#include <rex/ui/windowed_app_context_sdl.h>

#if !REX_PLATFORM_MAC

namespace {

using namespace std::chrono_literals;

// Closing, another thread takes a lock and posts to the UI thread while holding it; the listener then
// takes the same lock, as an input driver's focus and close handling does.
class LockingCloseListener : public rex::ui::WindowListener {
 public:
  explicit LockingCloseListener(rex::ui::WindowedAppContext& context) : context_(context) {}

  void OnClosing(rex::ui::UIEvent&) override {
    closed_ = true;
    std::atomic<bool> locked{false};
    poster_ = std::thread([this, &locked] {
      std::lock_guard lock(mutex_);
      locked.store(true);
      context_.CallInUIThreadDeferred([] {});
    });
    while (!locked.load()) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(50ms);  // the poster into SDL_PushEvent
    closing_took_lock_ = mutex_.try_lock_for(2s);
    if (closing_took_lock_) {
      mutex_.unlock();
    }
    context_.QuitFromUIThread();
  }

  // After the close: a poster stuck behind SDL's lock is free once the close has returned.
  void JoinPoster() {
    if (poster_.joinable()) {
      poster_.join();
    }
  }

  bool closed() const { return closed_; }
  bool closing_took_lock() const { return closing_took_lock_; }

 private:
  rex::ui::WindowedAppContext& context_;
  std::timed_mutex mutex_;
  std::thread poster_;
  bool closed_ = false;
  bool closing_took_lock_ = false;
};

}  // namespace

TEST_CASE("SDL app context: a quit request closes the window outside SDL's event-watch lock",
          "[ui][sdl]") {
  // SDL reads the environment once per process, at its first use: the audio driver test
  // (sdl_audio_driver_test.cpp) needs that read to name no audio driver, whichever test runs first.
#if defined(_WIN32)
  _putenv_s("SDL_AUDIO_DRIVER", "rex-no-such-audio-driver");
#else
  setenv("SDL_AUDIO_DRIVER", "rex-no-such-audio-driver", 1);
#endif
  // SDL's offscreen video driver: a window without a display, nothing on the desktop.
  const std::string saved_driver = REXCVAR_GET(video_driver);
  REXCVAR_SET(video_driver, std::string("offscreen"));
  {
    rex::ui::SDLWindowedAppContext context;
    if (!context.Initialize()) {
      REXCVAR_SET(video_driver, saved_driver);
      SKIP("SDL's offscreen video driver is not available");
    }
    // SDL turns SIGTERM into its quit request (SDL_SendQuit, from the next event pump, on the UI
    // thread): the path of the last window's close request. The SDK's own SDL is reached that way;
    // the test's SDL symbols may be another copy.
    auto handler = std::signal(SIGTERM, SIG_IGN);
    std::signal(SIGTERM, handler);
    if (handler == SIG_DFL || handler == SIG_IGN || handler == SIG_ERR) {
      REXCVAR_SET(video_driver, saved_driver);
      SKIP("SDL's signal handler is not installed");
    }
    LockingCloseListener listener(context);
    std::unique_ptr<rex::ui::Window> window = rex::ui::Window::Create(context, "unit test window");
    REQUIRE(window);
    window->AddListener(&listener);
    REQUIRE(window->Open());

    std::raise(SIGTERM);
    context.RunMainMessageLoop();
    listener.JoinPoster();

    CHECK(listener.closed());
    CHECK(listener.closing_took_lock());
    window->RemoveListener(&listener);
    window.reset();
  }
  REXCVAR_SET(video_driver, saved_driver);
}

#endif  // !REX_PLATFORM_MAC
