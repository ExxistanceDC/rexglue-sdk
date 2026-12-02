/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <queue>
#include <stack>
#include <thread>

#include <rex/audio/audio_driver.h>
#include <rex/audio/sdl/endpoint_watch.h>
#include <rex/thread.h>

#include <SDL3/SDL.h>

namespace rex::audio::sdl {

class SDLAudioDriver : public AudioDriver, protected EndpointWatch::Port {
 public:
  SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore);
  ~SDLAudioDriver() override;

  bool Initialize();
  void SubmitFrame(uint32_t frame_ptr) override;
  void Shutdown();

 protected:
  static void SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                          int total_amount);

  // Opens the default playback endpoint into sdl_stream_ and starts it. Anything but kOpened
  // leaves nothing open: kFailed when there is no endpoint or it cannot be opened, kUnlisted when
  // SDL put it on an endpoint missing from its live list (see EndpointWatch). `quiet` keeps a
  // retry out of the log.
  EndpointWatch::OpenResult OpenEndpoint(bool quiet);
  void CloseEndpoint();
  // The SDL device id of the physical endpoint sdl_stream_ plays on, 0 when it is not in SDL's
  // live list.
  SDL_AudioDeviceID FindStreamEndpoint() const;
  // Whether `endpoint` is among SDL's live (not disconnected) playback endpoints.
  static bool EndpointLive(SDL_AudioDeviceID endpoint);
  int CountEndpoints();
  // Watches the endpoint (EndpointWatch): with none open it plays the queued frames to nowhere at
  // the endpoint's pace, so the title's audio clock keeps running, and opens one when it appears;
  // with one open it notices the endpoint going away (a Remote Desktop session disconnecting) or
  // no longer asking for audio.
  void EndpointThreadMain();
  // Takes one queued frame as an endpoint would and frees its semaphore count.
  void ConsumeFrameSilently();

  // EndpointWatch::Port, on the endpoint thread.
  EndpointWatch::OpenResult WatchOpen() override;
  void WatchClose() override;
  bool WatchListed() override;
  bool WatchPulled() override;
  int WatchCountEndpoints() override;
  void WatchRebuild() override;
  void WatchNote(EndpointWatch::Event event, EndpointWatch::Clock::duration hold) override;

  rex::thread::Semaphore* semaphore_ = nullptr;

  SDL_AudioStream* sdl_stream_ = nullptr;
  bool sdl_initialized_ = false;
  uint8_t sdl_device_channels_ = 0;
  // Owned by the endpoint thread once it runs; Shutdown joins it before touching sdl_stream_.
  SDL_AudioDeviceID stream_endpoint_ = 0;
  EndpointWatch watch_;
  // SDLCallback's calls, and the count the watcher last saw.
  std::atomic<uint32_t> stream_pulls_{0};
  uint32_t stream_pulls_seen_ = 0;
  std::thread endpoint_thread_;
  std::atomic<bool> endpoint_thread_stop_{false};

  static const uint32_t frame_frequency_ = 48000;
  static const uint32_t frame_channels_ = 6;
  static const uint32_t channel_samples_ = 256;
  static const uint32_t frame_samples_ = frame_channels_ * channel_samples_;
  static const uint32_t frame_size_ = sizeof(float) * frame_samples_;
  std::queue<float*> frames_queued_ = {};
  std::stack<float*> frames_unused_ = {};
  std::mutex frames_mutex_ = {};
};

}  // namespace rex::audio::sdl
