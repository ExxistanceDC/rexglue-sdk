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

#include <rex/thread/mutex.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <unordered_map>

#include <rex/thread.h>
#include <rex/thread/global_lock_stats.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define REX_LOCK_CALLER() _ReturnAddress()
#else
#define REX_LOCK_CALLER() __builtin_return_address(0)
#endif

namespace rex::thread {

namespace {

thread_local GlobalLockSite t_site = GlobalLockSite::kHost;
thread_local uint32_t t_thread_id = 0;

uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

bool IsGuestSite(GlobalLockSite site) {
  return site == GlobalLockSite::kGuest || site == GlobalLockSite::kGuestCheck;
}

int Bucket(uint64_t ns) {
  int b = 0;
  while (b < kGlobalLockBuckets - 1 && ns >= kGlobalLockBucketLimitsNs[b]) ++b;
  return b;
}

size_t Mix(size_t h, size_t v) { return h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2)); }

struct WaitKey {
  uint32_t waiter;
  uint8_t waiter_site;
  const void* waiter_address;
  uint32_t holder;
  uint8_t holder_site;
  const void* holder_address;
  bool operator==(const WaitKey&) const = default;
};
struct WaitKeyHash {
  size_t operator()(const WaitKey& k) const {
    size_t h = std::hash<const void*>()(k.waiter_address);
    h = Mix(h, std::hash<const void*>()(k.holder_address));
    h = Mix(h, (size_t(k.waiter) << 8) | k.waiter_site);
    return Mix(h, (size_t(k.holder) << 8) | k.holder_site);
  }
};

struct HoldKey {
  uint32_t thread;
  uint8_t site;
  const void* address;
  bool operator==(const HoldKey&) const = default;
};
struct HoldKeyHash {
  size_t operator()(const HoldKey& k) const {
    return Mix(std::hash<const void*>()(k.address), (size_t(k.thread) << 8) | k.site);
  }
};

}  // namespace

uint32_t GlobalLockThreadId() {
  if (!t_thread_id) t_thread_id = current_thread_system_id();
  return t_thread_id;
}

struct GlobalMutex::CountState {
  static constexpr uint32_t kDepth = 8;
  // The holder, for a waiter to read without the region.
  std::atomic<uint32_t> holder_thread{0};
  std::atomic<uint8_t> holder_site{0};
  std::atomic<const void*> holder_address{nullptr};
  std::atomic<uint64_t> acquisitions{0};  // outermost
  // The owner's (under the region).
  GlobalLockSite sites[kDepth] = {};
  const void* addresses[kDepth] = {};
  uint64_t acquired_ns = 0;
  // The counters (under the region).
  uint64_t since_ns = 0;
  uint64_t since_acquisitions = 0;
  std::unordered_map<WaitKey, GlobalLockWaitStats, WaitKeyHash> waits;
  std::unordered_map<HoldKey, GlobalLockHoldStats, HoldKeyHash> holds;
  uint64_t guest_holds[2] = {};  // kGuest, kGuestCheck: counted only
};

GlobalMutex& global_critical_region::mutex() {
  static GlobalMutex global_mutex;
  return global_mutex;
}

void GlobalMutex::LockCounted(GlobalLockSite site, const void* address) {
  if (!address) address = REX_LOCK_CALLER();
  if (site == GlobalLockSite::kHost) site = t_site;
  CountState* s = state_.load(std::memory_order_acquire);
  if (!s) {
    mutex_.lock();
    return;
  }
  if (mutex_.try_lock()) {
    Acquired(site, address, 0);
    return;
  }
  const uint32_t holder = s->holder_thread.load(std::memory_order_relaxed);
  const uint8_t holder_site = s->holder_site.load(std::memory_order_relaxed);
  const void* holder_address = s->holder_address.load(std::memory_order_relaxed);
  const uint64_t before = s->acquisitions.load(std::memory_order_relaxed);
  const uint64_t start = NowNs();
  mutex_.lock();
  const uint64_t now = NowNs();
  Acquired(site, address, now);
  const uint64_t ns = now - start;
  const WaitKey key{GlobalLockThreadId(), uint8_t(site), address, holder, holder_site, holder_address};
  GlobalLockWaitStats& w = s->waits[key];
  if (!w.count) {
    w.waiter_thread = key.waiter;
    w.waiter_site = site;
    w.waiter_address = address;
    w.holder_thread = holder;
    w.holder_site = GlobalLockSite(holder_site);
    w.holder_address = holder_address;
  }
  ++w.count;
  w.total_ns += ns;
  if (ns > w.max_ns) w.max_ns = ns;
  ++w.buckets[Bucket(ns)];
  // Ours is counted too; any other acquisition since the wait began got in ahead of it.
  const uint64_t after = s->acquisitions.load(std::memory_order_relaxed);
  if (after > before + 1) w.overtaken += after - before - 1;
}

void GlobalMutex::Acquired(GlobalLockSite site, const void* address, uint64_t now_ns) {
  CountState* s = state_.load(std::memory_order_acquire);
  if (!s) return;  // not counted: depth_ stays 0, unlock is the plain one
  if (!address) address = REX_LOCK_CALLER();
  if (site == GlobalLockSite::kHost) site = t_site;
  const uint32_t d = depth_++;
  if (d < CountState::kDepth) {
    s->sites[d] = site;
    s->addresses[d] = address;
  }
  if (d == 0) {
    // The guest's own regions are many and short (hundreds of thousands a second on a game thread):
    // counted, not timed, so the counting costs that thread little.
    s->acquired_ns = IsGuestSite(site) ? 0 : now_ns ? now_ns : NowNs();
    s->acquisitions.fetch_add(1, std::memory_order_relaxed);
    s->holder_thread.store(GlobalLockThreadId(), std::memory_order_relaxed);
  }
  s->holder_site.store(uint8_t(site), std::memory_order_relaxed);
  s->holder_address.store(address, std::memory_order_relaxed);
}

void GlobalMutex::UnlockCounted() {
  CountState* s = state_.load(std::memory_order_relaxed);
  const uint32_t d = --depth_;
  if (d == 0) {
    if (IsGuestSite(s->sites[0])) {
      // Counted only (Acquired): by site, no thread, time or place.
      ++s->guest_holds[s->sites[0] == GlobalLockSite::kGuest ? 0 : 1];
    } else {
      const uint64_t ns = NowNs() - s->acquired_ns;
      const HoldKey key{GlobalLockThreadId(), uint8_t(s->sites[0]), s->addresses[0]};
      GlobalLockHoldStats& h = s->holds[key];
      if (!h.count) {
        h.thread = key.thread;
        h.site = s->sites[0];
        h.address = key.address;
      }
      ++h.count;
      h.total_ns += ns;
      if (ns > h.max_ns) h.max_ns = ns;
      ++h.buckets[Bucket(ns)];
    }
    s->holder_thread.store(0, std::memory_order_relaxed);
    s->holder_site.store(0, std::memory_order_relaxed);
    s->holder_address.store(nullptr, std::memory_order_relaxed);
  } else if (d <= CountState::kDepth) {
    // Back to the enclosing acquisition's site.
    s->holder_site.store(uint8_t(s->sites[d - 1]), std::memory_order_relaxed);
    s->holder_address.store(s->addresses[d - 1], std::memory_order_relaxed);
  }
  mutex_.unlock();
}

void GlobalMutex::EnableCounting() {
  if (state_.load(std::memory_order_acquire)) return;
  auto* s = new CountState;
  s->since_ns = NowNs();
  CountState* expected = nullptr;
  if (!state_.compare_exchange_strong(expected, s, std::memory_order_acq_rel)) {
    delete s;
    return;
  }
  counting_.store(true, std::memory_order_release);
}

void GlobalMutex::TakeCounts(GlobalLockStats* out) {
  CountState* s = state_.load(std::memory_order_acquire);
  if (!s) return;
  decltype(s->waits) waits;
  decltype(s->holds) holds;
  uint64_t guest_holds[2];
  {
    GlobalLock lock(*this);
    waits.swap(s->waits);
    holds.swap(s->holds);
    guest_holds[0] = s->guest_holds[0];
    guest_holds[1] = s->guest_holds[1];
    s->guest_holds[0] = s->guest_holds[1] = 0;
    const uint64_t now = NowNs();
    out->ns = now - s->since_ns;
    s->since_ns = now;
    const uint64_t acquisitions = s->acquisitions.load(std::memory_order_relaxed);
    out->acquisitions = acquisitions - s->since_acquisitions;
    s->since_acquisitions = acquisitions;
  }
  out->waits.reserve(waits.size());
  for (auto& [key, w] : waits) out->waits.push_back(w);
  out->holds.reserve(holds.size() + 2);
  for (auto& [key, h] : holds) out->holds.push_back(h);
  for (int i = 0; i < 2; ++i) {
    if (!guest_holds[i]) continue;
    GlobalLockHoldStats h;
    h.site = i ? GlobalLockSite::kGuestCheck : GlobalLockSite::kGuest;
    h.count = guest_holds[i];
    out->holds.push_back(h);
  }
}

void EnableGlobalLockStats() { global_critical_region::mutex().EnableCounting(); }

bool GlobalLockStatsEnabled() { return global_critical_region::mutex().counting(); }

GlobalLockStats TakeGlobalLockStats() {
  GlobalLockStats stats;
  global_critical_region::mutex().TakeCounts(&stats);
  return stats;
}

GlobalLockSiteScope::GlobalLockSiteScope(GlobalLockSite site) : previous_(t_site) { t_site = site; }

GlobalLockSiteScope::~GlobalLockSiteScope() { t_site = previous_; }

}  // namespace rex::thread
