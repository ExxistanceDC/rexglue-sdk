/**
 * @file        audio/sdl/endpoint_watch.cpp
 * @brief       The SDL audio driver's endpoint watcher: when to reopen, rebuild or wait
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/audio/sdl/endpoint_watch.h>

namespace rex::audio::sdl {

EndpointWatch::Clock::duration EndpointWatch::HoldAfter(int failures) {
  if (failures <= 1) {
    return Clock::duration::zero();
  }
  if (failures - 2 >= 4) {
    return kMaxHold;
  }
  const Clock::duration hold = std::chrono::seconds(5) * (1 << (failures - 2));
  return hold < kMaxHold ? hold : kMaxHold;
}

void EndpointWatch::Start(bool open, Clock::time_point now) {
  open_ = open;
  opened_at_ = now;
  unpulled_checks_ = 0;
  failures_ = 0;
  hold_until_ = now;
  rebuild_wanted_ = false;
  // SDL has just listed its endpoints.
  next_rebuild_ = now + kRebuildInterval;
}

void EndpointWatch::Opened(Clock::time_point now) {
  open_ = true;
  opened_at_ = now;
  unpulled_checks_ = 0;
  rebuild_wanted_ = false;
}

void EndpointWatch::Drop(Port& port, Clock::time_point now) {
  port.WatchClose();
  open_ = false;
  unpulled_checks_ = 0;
  failures_ = now - opened_at_ >= kSettle ? 1 : failures_ + 1;
  hold_until_ = now + HoldAfter(failures_);
}

bool EndpointWatch::TryOpen(Port& port, Clock::time_point now) {
  switch (port.WatchOpen()) {
    case OpenResult::kOpened:
      Opened(now);
      return true;
    case OpenResult::kUnlisted:
      if (!rebuild_wanted_) {
        port.WatchNote(Event::kUnlisted, Clock::duration::zero());
      }
      rebuild_wanted_ = true;
      return false;
    case OpenResult::kFailed:
      break;
  }
  return false;
}

void EndpointWatch::Step(Port& port, Clock::time_point now) {
  const bool was_open = open_;
  bool dropped = false;
  bool tried = false;
  if (open_) {
    const bool listed = port.WatchListed();
    const bool pulled = port.WatchPulled();
    if (!listed) {
      port.WatchNote(Event::kLost, Clock::duration::zero());
      Drop(port, now);
      dropped = true;
      // The default again at once: SDL may have moved it to another endpoint already.
      if (now >= hold_until_) {
        tried = true;
        TryOpen(port, now);
      }
    } else if (pulled) {
      unpulled_checks_ = 0;
    } else if (++unpulled_checks_ >= kStallChecks) {
      port.WatchNote(Event::kStalled, Clock::duration::zero());
      Drop(port, now);
      dropped = true;
      rebuild_wanted_ = true;
    }
    if (!dropped) {
      return;
    }
  }

  if (!open_ && now >= hold_until_) {
    // While a rebuild is wanted, SDL's default is not trusted: only an open after the rebuild.
    if (!rebuild_wanted_ && !tried && port.WatchCountEndpoints() > 0) {
      TryOpen(port, now);
    }
    if (!open_ && now >= next_rebuild_ && (rebuild_wanted_ || port.WatchCountEndpoints() == 0)) {
      next_rebuild_ = now + kRebuildInterval;
      rebuild_wanted_ = false;
      port.WatchRebuild();
      if (port.WatchCountEndpoints() > 0) {
        TryOpen(port, now);
      }
    }
  }

  if (dropped) {
    if (open_) {
      port.WatchNote(Event::kReopened, Clock::duration::zero());
    } else {
      port.WatchNote(Event::kSilent, Clock::duration::zero());
      if (now < hold_until_) {
        port.WatchNote(Event::kHeld, hold_until_ - now);
      }
    }
  } else if (!was_open && open_) {
    port.WatchNote(Event::kAvailable, Clock::duration::zero());
  }
}

}  // namespace rex::audio::sdl
