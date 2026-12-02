/**
 * @file        rex/audio/sdl/endpoint_watch.h
 * @brief       The SDL audio driver's endpoint watcher: when to reopen, rebuild or wait
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>

namespace rex::audio::sdl {

// The decisions of SDLAudioDriver's endpoint thread, kept apart from SDL so a test can drive them
// with a scripted device list. Step runs once a check interval (a second).
//
// SDL keeps a playback endpoint it has marked lost (a backend error, an unplug) as a "zombie": out
// of its live list, still taking a stream's data at the endpoint's pace while a stream stays open
// on it. When the system still has the endpoint, no notification brings it back, and SDL's default
// stays on the zombie: a new open of the default lands on it, succeeds at once, and, as nothing of
// it is open any more, has no device thread - the stream is never asked for data, so the title's
// audio queue stops. Only rebuilding SDL's device list (restarting its audio subsystem) finds the
// endpoint again. The watcher therefore:
//   - takes an open as good only when its endpoint is in SDL's live list;
//   - closes an open endpoint that leaves the list (lost) or stops asking for data (stalled), and
//     plays the title's frames silent meanwhile;
//   - after a loss reopens the default at once (a default SDL has moved to a new endpoint); an open
//     that lands on an endpoint missing from the list, a stall, or no endpoint at all leads to a
//     rebuild of SDL's device list, at most every kRebuildInterval;
//   - holds further tries off for a while when an endpoint keeps failing soon after it opens.
class EndpointWatch {
 public:
  using Clock = std::chrono::steady_clock;

  enum class OpenResult {
    kOpened,    // open, on an endpoint in SDL's live list
    kFailed,    // nothing opened (no endpoint, or the backend refused it)
    kUnlisted,  // SDL opened it on an endpoint missing from its live list; closed again
  };

  enum class Event {
    kAvailable,  // an endpoint opened while the audio ran silent
    kLost,       // the open endpoint left SDL's live list
    kStalled,    // the open endpoint stopped asking for audio
    kUnlisted,   // the default opened on an endpoint SDL has lost: its device list is rebuilt
    kReopened,   // after a loss or a stall, an endpoint opened within the same check
    kSilent,     // after a loss or a stall, nothing open: the audio runs silent
    kHeld,       // the endpoint keeps failing: the next try waits (hold)
  };

  // What the watcher acts on: the driver's SDL calls, or a test's script.
  class Port {
   public:
    virtual ~Port() = default;
    // Opens the default playback endpoint (see OpenResult).
    virtual OpenResult WatchOpen() = 0;
    virtual void WatchClose() = 0;
    // Whether the open endpoint is in SDL's live list.
    virtual bool WatchListed() = 0;
    // Whether SDL asked the open endpoint's stream for data since the last call.
    virtual bool WatchPulled() = 0;
    // The number of endpoints in SDL's live list.
    virtual int WatchCountEndpoints() = 0;
    // Rebuilds SDL's device list; nothing of the driver is open.
    virtual void WatchRebuild() = 0;
    virtual void WatchNote(Event event, Clock::duration hold) = 0;
  };

  static constexpr Clock::duration kRebuildInterval = std::chrono::seconds(5);
  // An endpoint that stays this long resets the count of failures in a row.
  static constexpr Clock::duration kSettle = std::chrono::seconds(30);
  // Checks in a row without a request for data that make an open endpoint stalled.
  static constexpr int kStallChecks = 2;
  static constexpr Clock::duration kMaxHold = std::chrono::seconds(60);

  // The pause before the next try after `failures` failures in a row: none after the first, then
  // 5 s, doubling up to kMaxHold.
  static Clock::duration HoldAfter(int failures);

  // The state Initialize left: an endpoint open (from the live list) or none.
  void Start(bool open, Clock::time_point now);
  // One check.
  void Step(Port& port, Clock::time_point now);

  bool open() const { return open_; }
  int failures() const { return failures_; }

 private:
  void Drop(Port& port, Clock::time_point now);
  void Opened(Clock::time_point now);
  // Opens the default; true when open. Notes an endpoint SDL has lost and asks for a rebuild.
  bool TryOpen(Port& port, Clock::time_point now);

  bool open_ = false;
  Clock::time_point opened_at_{};
  int unpulled_checks_ = 0;
  int failures_ = 0;
  Clock::time_point hold_until_{};
  bool rebuild_wanted_ = false;
  Clock::time_point next_rebuild_{};
};

}  // namespace rex::audio::sdl
