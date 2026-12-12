/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace rex::thread {

// What a thread does while it holds the global critical region, for the region's development
// counters (global_lock_stats.h). kHost unless the taking code says otherwise; the code address the
// region was taken from tells host sites apart.
enum class GlobalLockSite : uint8_t {
  kHost = 0,        // host code
  kGuest = 1,       // a guest interrupts-off region (rexrt_global_lock_enter); the address is guest code
  kGuestCheck = 2,  // the guest's read of its interrupt state (rexrt_global_lock_check)
  kWriteFault = 3,  // a watched page's access fault (MMIOHandler, and the callbacks it runs)
};
constexpr int kGlobalLockSiteCount = 4;

struct GlobalLockStats;  // global_lock_stats.h

// The global critical region's mutex: a recursive mutex whose acquisitions and waits can be counted
// for development (global_lock_stats.h; off unless switched on). Off, lock / try_lock / unlock are the
// recursive mutex's own behind one relaxed load (lock, try_lock) or a read of the owner's depth
// (unlock): the same exclusion, the same order.
class GlobalMutex {
 public:
  void lock() {
    if (counting_.load(std::memory_order_relaxed)) {
      LockCounted(GlobalLockSite::kHost, nullptr);
    } else {
      mutex_.lock();
    }
  }
  // lock() for code that names what it is and the code address it takes the region for.
  void lock(GlobalLockSite site, const void* address) {
    if (counting_.load(std::memory_order_relaxed)) {
      LockCounted(site, address);
    } else {
      mutex_.lock();
    }
  }
  bool try_lock() {
    if (!mutex_.try_lock()) return false;
    if (counting_.load(std::memory_order_relaxed)) Acquired(GlobalLockSite::kHost, nullptr, 0);
    return true;
  }
  void unlock() {
    // Counted acquisitions raise the owner's depth; only the owner unlocks, so it reads its own.
    if (depth_) {
      UnlockCounted();
    } else {
      mutex_.unlock();
    }
  }
  bool counting() const { return counting_.load(std::memory_order_relaxed); }

  // The counters (global_lock_stats.h: EnableGlobalLockStats, TakeGlobalLockStats).
  void EnableCounting();
  void TakeCounts(GlobalLockStats* out);

  struct CountState;

 private:
  // Out of line (never inlined into the taking code): a null address is taken as the return
  // address, the code that locked.
  void LockCounted(GlobalLockSite site, const void* address);
  void Acquired(GlobalLockSite site, const void* address, uint64_t now_ns);
  void UnlockCounted();

  std::recursive_mutex mutex_;
  std::atomic<bool> counting_{false};
  std::atomic<CountState*> state_{nullptr};
  uint32_t depth_ = 0;  // counted acquisitions by the owner (read and written only by it)
};

// A lock of the global critical region.
using GlobalLock = std::unique_lock<GlobalMutex>;

// The global critical region mutex singleton.
// This must guard any operation that may suspend threads or be sensitive to
// being suspended such as global table locks and such.
// To prevent deadlocks this should be the first lock acquired and be held
// for the entire duration of the critical region (longer than any other lock).
//
// As a general rule if some code can only be accessed from the guest you can
// guard it with only the global critical region and be assured nothing else
// will touch it. If it will be accessed from non-guest threads you may need
// some additional protection.
//
// You can think of this as disabling interrupts in the guest. The thread in the
// global critical region has exclusive access to the entire system and cannot
// be preempted. This also means that all activity done while in the critical
// region must be extremely fast (no IO!), as it has the chance to block any
// other thread until its done.
//
// For example, in the following situation thread 1 will not be able to suspend
// thread 0 until it has exited its critical region, preventing it from being
// suspended while holding the table lock:
//   [thread 0]:
//     DoKernelStuff():
//       auto global_lock = global_critical_region_.Acquire();
//       std::lock_guard<std::mutex> table_lock(table_mutex_);
//       table_->InsertStuff();
//   [thread 1]:
//     MySuspendThread():
//       auto global_lock = global_critical_region_.Acquire();
//       ::SuspendThread(thread0);
//
// To use the region it's strongly recommended that you keep an instance near
// the data requiring it. This makes it clear to those reading that the data
// is protected by the global critical region. For example:
// class MyType {
//   // Implies my_list_ is protected:
//   xe::global_critical_region global_critical_region_;
//   std::list<...> my_list_;
// };
class global_critical_region {
 public:
  static GlobalMutex& mutex();

  // Acquires a lock on the global critical section.
  // Use this when keeping an instance is not possible. Otherwise, prefer
  // to keep an instance of global_critical_region near the members requiring
  // it to keep things readable.
  static GlobalLock AcquireDirect() { return GlobalLock(mutex()); }

  // Acquires a lock on the global critical section.
  inline GlobalLock Acquire() { return GlobalLock(mutex()); }

  // Acquires a deferred lock on the global critical section.
  inline GlobalLock AcquireDeferred() { return GlobalLock(mutex(), std::defer_lock); }

  // Tries to acquire a lock on the glboal critical section.
  // Check owns_lock() to see if the lock was successfully acquired.
  inline GlobalLock TryAcquire() { return GlobalLock(mutex(), std::try_to_lock); }
};

}  // namespace rex::thread
