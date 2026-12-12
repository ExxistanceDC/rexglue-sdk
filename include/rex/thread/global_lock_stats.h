/**
 * @file        thread/global_lock_stats.h
 * @brief       Development counters of the global critical region: who holds it, who waits
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Off unless EnableGlobalLockStats is called; then on for the rest of the process.
 *              On, every outermost acquisition by host code is timed (its hold, by thread, site and
 *              the code address it was taken from; the guest's own regions are counted only) and
 *              every acquisition that had to wait notes whom it found
 *              holding the region (thread, site, code address), how long it waited and how many other
 *              acquisitions got in before it. The counters are kept under the region itself.
 */

#pragma once

#include <cstdint>
#include <vector>

#include <rex/thread/mutex.h>

namespace rex::thread {

// Wait and hold lengths by bucket: under 10 us, 50 us, 200 us, 1 ms, 5 ms, and longer.
constexpr int kGlobalLockBuckets = 6;
constexpr uint64_t kGlobalLockBucketLimitsNs[kGlobalLockBuckets - 1] = {10'000, 50'000, 200'000,
                                                                         1'000'000, 5'000'000};

// The waits of one thread for one holder (the holder found when each wait began).
struct GlobalLockWaitStats {
  uint32_t waiter_thread = 0;  // host thread (system id)
  GlobalLockSite waiter_site = GlobalLockSite::kHost;
  const void* waiter_address = nullptr;  // the code that waited (guest code for kGuest / kGuestCheck)
  uint32_t holder_thread = 0;            // 0: not known (released between the try and the look)
  GlobalLockSite holder_site = GlobalLockSite::kHost;
  const void* holder_address = nullptr;  // the code the holder took the region from (innermost)
  uint64_t count = 0, total_ns = 0, max_ns = 0;
  uint64_t buckets[kGlobalLockBuckets] = {};
  // Acquisitions by other threads during these waits, beyond the one the wait began behind: a
  // waiter woken and beaten to the region again and again (a convoy) counts many.
  uint64_t overtaken = 0;
};

// The holds of one thread from one place (outermost acquisitions; nested ones belong to them). The
// guest's own regions (kGuest, kGuestCheck: many, short) are counted only: one entry per site, with
// no thread, place or time.
struct GlobalLockHoldStats {
  uint32_t thread = 0;
  GlobalLockSite site = GlobalLockSite::kHost;
  const void* address = nullptr;
  uint64_t count = 0, total_ns = 0, max_ns = 0;
  uint64_t buckets[kGlobalLockBuckets] = {};
};

struct GlobalLockStats {
  uint64_t ns = 0;            // the time these counters cover
  uint64_t acquisitions = 0;  // outermost
  std::vector<GlobalLockWaitStats> waits;
  std::vector<GlobalLockHoldStats> holds;
};

// Switches the counters on (for the rest of the process).
void EnableGlobalLockStats();
bool GlobalLockStatsEnabled();
// The counters since the previous call (or since they were switched on); they start again from
// zero. Takes the region briefly (that hold is counted too). Empty while off.
GlobalLockStats TakeGlobalLockStats();

// The site the calling thread's acquisitions get while in scope (default kHost); nests.
class GlobalLockSiteScope {
 public:
  explicit GlobalLockSiteScope(GlobalLockSite site);
  ~GlobalLockSiteScope();
  GlobalLockSiteScope(const GlobalLockSiteScope&) = delete;
  GlobalLockSiteScope& operator=(const GlobalLockSiteScope&) = delete;

 private:
  GlobalLockSite previous_;
};

// The calling thread's system id, cached.
uint32_t GlobalLockThreadId();

}  // namespace rex::thread
