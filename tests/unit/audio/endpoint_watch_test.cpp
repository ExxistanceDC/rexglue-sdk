/**
 * @file        tests/unit/audio/endpoint_watch_test.cpp
 * @brief       Unit tests for rex::audio::sdl::EndpointWatch against a scripted SDL device list
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/audio/sdl/endpoint_watch.h>

using rex::audio::sdl::EndpointWatch;
using Event = EndpointWatch::Event;
using OpenResult = EndpointWatch::OpenResult;
using namespace std::chrono_literals;

namespace {

// SDL's playback devices as SDL 3 keeps them (measured on WASAPI): a device SDL marks
// lost becomes a "zombie" - out of the live list, kept as the default until the system names a
// new default. A stream open on a device when it is lost keeps being asked for data at the
// device's pace. A new open of the default on a zombie succeeds at once and, with nothing else open
// on it, has no device thread: its stream is never asked for data. Rebuilding the list (restarting
// SDL's audio subsystem) lists what the system has, with new ids.
class FakeSdl : public EndpointWatch::Port {
 public:
  struct Device {
    int id;
    std::string name;
    bool zombie;
    bool threaded;  // a device thread runs (opened before it became a zombie)
  };

  explicit FakeSdl(std::vector<std::string> system) : system_(std::move(system)) { Rebuild(); }

  // --- what the system and SDL do ---

  // SDL marks the default device lost; the system still has it (a backend error).
  void LoseDefaultInSdlOnly() { Find(default_)->zombie = true; }
  // SDL also lists the lost endpoint again under a new id (it came back), the default unmoved.
  void RelistLostDefault() { devices_.push_back({next_id_++, Find(default_)->name, false, false}); }
  // The system removes `name`; it names `new_default` (if any) the default and SDL moves the
  // streams opened as default there.
  void Unplug(const std::string& name, const std::string& new_default) {
    std::erase(system_, name);
    for (auto& device : devices_) {
      if (device.name == name && !device.zombie) {
        device.zombie = true;
      }
    }
    if (!new_default.empty()) {
      for (auto& device : devices_) {
        if (device.name == new_default && !device.zombie) {
          default_ = device.id;
          if (stream_open_) {
            stream_device_ = device.id;
            stream_threaded_ = true;
          }
        }
      }
    }
  }
  // The system gets a new endpoint SDL does not hear about (only a rebuild lists it).
  void PlugUnnotified(const std::string& name) { system_.push_back(name); }

  // --- EndpointWatch::Port ---

  OpenResult WatchOpen() override {
    ++opens;
    Device* device = Find(default_);
    if (!device) {
      return OpenResult::kFailed;
    }
    // The driver's check: the stream's endpoint name among the live devices.
    if (!ListedByName(device->name)) {
      return OpenResult::kUnlisted;
    }
    stream_open_ = true;
    stream_device_ = device->id;
    endpoint_ = LiveIdByName(device->name);
    stream_threaded_ = !device->zombie || device->threaded;
    if (!device->zombie) {
      device->threaded = true;
    }
    return OpenResult::kOpened;
  }
  void WatchClose() override {
    stream_open_ = false;
    if (Device* device = Find(stream_device_)) {
      device->threaded = false;  // the last logical device closed: the thread is joined
    }
  }
  bool WatchListed() override {
    const Device* device = Find(endpoint_);
    return device && !device->zombie;
  }
  bool WatchPulled() override { return stream_open_ && stream_threaded_; }
  int WatchCountEndpoints() override {
    int count = 0;
    for (const auto& device : devices_) {
      count += device.zombie ? 0 : 1;
    }
    return count;
  }
  void WatchRebuild() override {
    ++rebuilds;
    Rebuild();
  }
  void WatchNote(Event event, EndpointWatch::Clock::duration) override { events.push_back(event); }

  bool playing() const { return stream_open_ && stream_threaded_; }
  std::string playing_on() {
    const Device* device = Find(stream_device_);
    return stream_open_ && device ? device->name : std::string();
  }

  int opens = 0;
  int rebuilds = 0;
  std::vector<Event> events;

 private:
  void Rebuild() {
    devices_.clear();
    for (const auto& name : system_) {
      devices_.push_back({next_id_++, name, false, false});
    }
    default_ = devices_.empty() ? 0 : devices_.front().id;
  }
  Device* Find(int id) {
    for (auto& device : devices_) {
      if (device.id == id) {
        return &device;
      }
    }
    return nullptr;
  }
  bool ListedByName(const std::string& name) const { return LiveIdByName(name) != 0; }
  int LiveIdByName(const std::string& name) const {
    for (const auto& device : devices_) {
      if (!device.zombie && device.name == name) {
        return device.id;
      }
    }
    return 0;
  }

  std::vector<std::string> system_;
  std::vector<Device> devices_;
  int next_id_ = 1;
  int default_ = 0;
  bool stream_open_ = false;
  int stream_device_ = 0;
  int endpoint_ = 0;
  bool stream_threaded_ = false;
};

struct Run {
  FakeSdl& sdl;
  EndpointWatch watch;
  EndpointWatch::Clock::time_point now{};
  // Checks once a second as the driver's thread does; counts the seconds the stream was open but
  // not asked for data (the title's audio queue stopped).
  int stalled_seconds = 0;

  explicit Run(FakeSdl& fake) : sdl(fake) {
    now = EndpointWatch::Clock::time_point{} + 1000s;
    REQUIRE(sdl.WatchOpen() == OpenResult::kOpened);
    sdl.opens = 0;
    watch.Start(true, now);
  }
  void Seconds(int seconds) {
    for (int i = 0; i < seconds; ++i) {
      now += 1s;
      watch.Step(sdl, now);
      if (watch.open() && !sdl.playing()) {
        ++stalled_seconds;
      }
    }
  }
};

const std::vector<std::string> kPcEndpoints = {
    "Speakers (High Definition Audio Device)", "Headphones (USB Audio Device)",
    "Monitor 1 (High Definition Audio Device)", "Monitor 2 (High Definition Audio Device)"};

}  // namespace

TEST_CASE("EndpointWatch: hold-off after repeated failures", "[sdl_audio]") {
  CHECK(EndpointWatch::HoldAfter(0) == 0s);
  CHECK(EndpointWatch::HoldAfter(1) == 0s);
  CHECK(EndpointWatch::HoldAfter(2) == 5s);
  CHECK(EndpointWatch::HoldAfter(3) == 10s);
  CHECK(EndpointWatch::HoldAfter(4) == 20s);
  CHECK(EndpointWatch::HoldAfter(5) == 40s);
  CHECK(EndpointWatch::HoldAfter(6) == 60s);
  CHECK(EndpointWatch::HoldAfter(100) == 60s);
}

// Seen in benchmark runs: SDL marked the open endpoint lost while Windows kept it. The earlier
// watcher closed the stream and opened the default again, which landed on the lost device: the open
// succeeded at once, the endpoint was not listed, so a second later it was "lost" again - about
// 100 times a run - and the reopened stream was never asked for data, so the title's audio stopped.
// Now the open on the lost device is refused, SDL's device list is rebuilt and the endpoint opens
// again, once.
TEST_CASE("EndpointWatch: an endpoint SDL loses while the system keeps it opens again once",
          "[sdl_audio]") {
  FakeSdl sdl(kPcEndpoints);
  Run run(sdl);
  run.Seconds(17);
  CHECK(sdl.events.empty());

  sdl.LoseDefaultInSdlOnly();
  run.Seconds(120);
  CHECK(sdl.events == std::vector<Event>{Event::kLost, Event::kUnlisted, Event::kReopened});
  CHECK(sdl.rebuilds == 1);
  CHECK(sdl.opens == 2);  // the refused one on the lost device, then the one after the rebuild
  CHECK(run.watch.open());
  CHECK(sdl.playing());
  CHECK(sdl.playing_on() == kPcEndpoints[0]);
  CHECK(run.stalled_seconds == 0);
}

// A loss 2 s after the start (seen in the second such run): SDL's device list is rebuilt no
// sooner than 5 s after the start; the frames play silent until then.
TEST_CASE("EndpointWatch: a loss right after the start waits for the first rebuild",
          "[sdl_audio]") {
  FakeSdl sdl(kPcEndpoints);
  Run run(sdl);
  run.Seconds(1);
  sdl.LoseDefaultInSdlOnly();
  run.Seconds(1);
  CHECK(sdl.events == std::vector<Event>{Event::kLost, Event::kUnlisted, Event::kSilent});
  CHECK_FALSE(run.watch.open());
  run.Seconds(60);
  CHECK(sdl.events ==
        std::vector<Event>{Event::kLost, Event::kUnlisted, Event::kSilent, Event::kAvailable});
  CHECK(sdl.rebuilds == 1);
  CHECK(sdl.playing());
  CHECK(run.stalled_seconds == 0);
}

// The lost endpoint was the only one: the same, through the no-endpoint path.
TEST_CASE("EndpointWatch: the only endpoint lost in SDL while the system keeps it", "[sdl_audio]") {
  FakeSdl sdl({kPcEndpoints[0]});
  Run run(sdl);
  run.Seconds(10);
  sdl.LoseDefaultInSdlOnly();
  run.Seconds(60);
  CHECK(sdl.events == std::vector<Event>{Event::kLost, Event::kUnlisted, Event::kReopened});
  CHECK(sdl.rebuilds == 1);
  CHECK(sdl.playing());
  CHECK(run.stalled_seconds == 0);
}

// SDL lists the lost endpoint again under a new id while its default stays on the lost one: the
// name check passes, but the stream on the lost device is never asked for data. It is closed as
// stalled and SDL's device list rebuilt.
TEST_CASE("EndpointWatch: a stream that is never asked for data is closed and the list rebuilt",
          "[sdl_audio]") {
  FakeSdl sdl(kPcEndpoints);
  Run run(sdl);
  run.Seconds(10);
  sdl.LoseDefaultInSdlOnly();
  sdl.RelistLostDefault();
  run.Seconds(60);
  CHECK(sdl.events == std::vector<Event>{Event::kLost, Event::kReopened, Event::kStalled,
                                         Event::kSilent, Event::kHeld, Event::kAvailable});
  CHECK(sdl.rebuilds == 1);
  CHECK(sdl.playing());
  // The seconds before the stall verdict.
  CHECK(run.stalled_seconds == EndpointWatch::kStallChecks);
}

// A real loss, the system naming another default (headphones unplugged): SDL moves the stream to
// the new default; the watcher reopens once, on the new default (as before).
TEST_CASE("EndpointWatch: an unplugged default reopens on the new default", "[sdl_audio]") {
  FakeSdl sdl(kPcEndpoints);
  Run run(sdl);
  run.Seconds(10);
  sdl.Unplug(kPcEndpoints[0], kPcEndpoints[2]);
  run.Seconds(60);
  CHECK(sdl.events == std::vector<Event>{Event::kLost, Event::kReopened});
  CHECK(sdl.rebuilds == 0);
  CHECK(sdl.playing_on() == kPcEndpoints[2]);
  CHECK(run.stalled_seconds == 0);
}

// Remote Desktop: the session's only endpoint goes away with the client (as before): the frames
// play silent, SDL's list is rebuilt every 5 s, quietly, and the endpoint a client brings is
// opened.
TEST_CASE("EndpointWatch: no endpoint plays silent and opens the one that appears", "[sdl_audio]") {
  FakeSdl sdl({"Remote Audio"});
  Run run(sdl);
  run.Seconds(10);
  sdl.Unplug("Remote Audio", "");
  run.Seconds(60);
  CHECK(sdl.events == std::vector<Event>{Event::kLost, Event::kUnlisted, Event::kSilent});
  CHECK_FALSE(run.watch.open());
  CHECK(sdl.rebuilds >= 11);
  CHECK(sdl.rebuilds <= 13);
  sdl.PlugUnnotified("Remote Audio");
  run.Seconds(6);
  CHECK(sdl.events.back() == Event::kAvailable);
  CHECK(sdl.playing());
  CHECK(run.stalled_seconds == 0);
}

// An endpoint that keeps failing soon after each open (another program taking it, a driver
// resetting): the tries spread out to one a minute instead of one a second.
TEST_CASE("EndpointWatch: an endpoint that keeps failing is tried less and less often",
          "[sdl_audio]") {
  FakeSdl sdl(kPcEndpoints);
  Run run(sdl);
  int lost = 0;
  int open_for = 0;
  for (int second = 0; second < 600; ++second) {
    // Lost two seconds after every open.
    open_for = run.watch.open() ? open_for + 1 : 0;
    if (open_for >= 2) {
      open_for = 0;
      sdl.LoseDefaultInSdlOnly();
      ++lost;
    }
    run.Seconds(1);
  }
  CHECK(lost <= 16);  // one a second for 10 minutes was 600
  CHECK(run.watch.failures() >= 6);
  CHECK(run.stalled_seconds == 0);
  bool held = false;
  for (Event event : sdl.events) {
    held = held || event == Event::kHeld;
  }
  CHECK(held);
}

// An endpoint that ran a while counts as a fresh start: its loss reopens at once again.
TEST_CASE("EndpointWatch: an endpoint that stayed resets the failure count", "[sdl_audio]") {
  FakeSdl sdl(kPcEndpoints);
  Run run(sdl);
  for (int i = 0; i < 3; ++i) {
    run.Seconds(40);
    sdl.LoseDefaultInSdlOnly();
    run.Seconds(1);
    CHECK(run.watch.failures() == 1);
    CHECK(run.watch.open());
  }
  CHECK(sdl.rebuilds == 3);
}
