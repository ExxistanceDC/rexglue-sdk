/**
 * @file        tests/unit/audio/sdl_audio_driver_test.cpp
 * @brief       Unit tests for rex::audio::sdl::SDLAudioDriver without an audio endpoint
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/thread.h>

using namespace std::chrono_literals;

namespace {

class TestDriver : public rex::audio::sdl::SDLAudioDriver {
 public:
  using SDLAudioDriver::SDLAudioDriver;
  bool silent() const { return sdl_stream_ == nullptr; }
  void Queue(int count) {
    std::lock_guard<std::mutex> guard(frames_mutex_);
    for (int i = 0; i < count; ++i) {
      frames_queued_.push(new float[frame_samples_]());
    }
  }
  size_t queued() {
    std::lock_guard<std::mutex> guard(frames_mutex_);
    return frames_queued_.size();
  }
};

void SetEnv(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

}  // namespace

// No endpoint (a Remote Desktop session with no client connected; here an audio driver SDL does
// not have): Initialize still succeeds, so the title's render driver client is registered, and the
// queued frames are taken at one per 256 samples at 48 kHz, each freeing a semaphore count, as an
// endpoint would.
TEST_CASE("SDLAudioDriver: without an endpoint the frames play silent at the frame pace",
          "[sdl_audio]") {
  SetEnv("SDL_AUDIO_DRIVER", "rex-no-such-audio-driver");
  auto semaphore = rex::thread::Semaphore::Create(0, 64);
  TestDriver driver(nullptr, semaphore.get());
  REQUIRE(driver.Initialize());
  if (!driver.silent()) {
    driver.Shutdown();
    SKIP("SDL read its environment before this test; an endpoint opened");
  }

  constexpr int kFrames = 16;
  const auto start = std::chrono::steady_clock::now();
  driver.Queue(kFrames);
  std::this_thread::sleep_for(40ms);
  const size_t left_early = driver.queued();
  CHECK(left_early >= 4);              // not drained at once
  CHECK(left_early < size_t(kFrames));  // but the clock runs

  while (driver.queued() > 0 && std::chrono::steady_clock::now() - start < 2s) {
    std::this_thread::sleep_for(1ms);
  }
  const auto drained = std::chrono::steady_clock::now() - start;
  REQUIRE(driver.queued() == 0);
  // 16 frames are 15 frame periods (80 ms) apart at the least.
  CHECK(drained >= 79ms);

  int released = 0;
  while (rex::thread::Wait(semaphore.get(), false, 0ms) == rex::thread::WaitResult::kSuccess) {
    ++released;
  }
  CHECK(released == kFrames);

  // Nothing queued: nothing more freed.
  std::this_thread::sleep_for(30ms);
  CHECK(rex::thread::Wait(semaphore.get(), false, 0ms) == rex::thread::WaitResult::kTimeout);

  driver.Shutdown();
}
