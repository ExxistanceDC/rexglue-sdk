/**
 * @file        core/wake_counter.cpp
 * @brief       A count that writers move and waiters sleep on (rex/thread/wake_counter.h)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Each thread that waits gets a waiter (an auto-reset event and a high-resolution
 *              timer on Windows; a mutex and condition variable elsewhere) from a fixed table
 *              that is only ever appended to: a waiter is handed back for reuse when its thread
 *              exits, never freed, so Notify() can scan the table without locks. A waiter is
 *              armed for one counter while its thread is inside Wait(); Notify() disarms it
 *              (a compare-exchange, so exactly one side does) and wakes it. The waiter arms
 *              itself before it reads the count and the notifier moves the count before it
 *              looks for armed waiters (both sequentially consistent), so a notification that
 *              Wait() did not see in the count always finds the waiter armed.
 */

#include <rex/thread/wake_counter.h>

#include <array>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#else
#include <condition_variable>
#include <mutex>
#endif

namespace rex::thread {

namespace {

struct Waiter {
  std::atomic<WakeCounter*> armed_for{nullptr};
  std::atomic<bool> in_use{false};
#if defined(_WIN32)
  HANDLE event = nullptr;
  HANDLE timer = nullptr;

  Waiter() {
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                   TIMER_ALL_ACCESS);
    if (!timer) {
      // Before Windows 10 1803: a plain timer (the system tick; the safety net only).
      timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
  }
  void Signal() { SetEvent(event); }
  // Blocks until Signal() or the timeout; true when signalled.
  bool Block(std::chrono::microseconds timeout) {
    LARGE_INTEGER due;
    due.QuadPart = -int64_t(timeout.count()) * 10;  // 100 ns units, relative
    if (timer && SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
      HANDLE handles[2] = {event, timer};
      return WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0;
    }
    const DWORD ms = DWORD((timeout.count() + 999) / 1000);
    return WaitForSingleObject(event, ms) == WAIT_OBJECT_0;
  }
  void Consume() { WaitForSingleObject(event, INFINITE); }
#else
  std::mutex mutex;
  std::condition_variable cv;
  bool signalled = false;

  void Signal() {
    {
      std::lock_guard lock(mutex);
      signalled = true;
    }
    cv.notify_one();
  }
  bool Block(std::chrono::microseconds timeout) {
    std::unique_lock lock(mutex);
    const bool woken = cv.wait_for(lock, timeout, [this] { return signalled; });
    signalled = false;
    return woken;
  }
  void Consume() {
    std::unique_lock lock(mutex);
    cv.wait(lock, [this] { return signalled; });
    signalled = false;
  }
#endif
};

constexpr size_t kMaxWaiters = 64;
std::array<std::atomic<Waiter*>, kMaxWaiters> g_waiters{};
std::atomic<uint32_t> g_waiter_count{0};

// The calling thread's waiter: a free one from the table, or a new one appended to it.
struct ThreadWaiter {
  Waiter* waiter = nullptr;
  ~ThreadWaiter() {
    if (waiter) waiter->in_use.store(false, std::memory_order_release);
  }
};
thread_local ThreadWaiter t_waiter;

Waiter* ThisThreadWaiter() {
  if (t_waiter.waiter) return t_waiter.waiter;
  const uint32_t count = g_waiter_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    Waiter* w = g_waiters[i].load(std::memory_order_acquire);
    bool free = false;
    if (w && w->in_use.compare_exchange_strong(free, true)) {
      t_waiter.waiter = w;
      return w;
    }
  }
  auto* w = new Waiter();
  w->in_use.store(true, std::memory_order_relaxed);
  for (size_t i = 0; i < kMaxWaiters; ++i) {
    Waiter* empty = nullptr;
    if (g_waiters[i].compare_exchange_strong(empty, w)) {
      uint32_t n = g_waiter_count.load(std::memory_order_relaxed);
      while (n < i + 1 && !g_waiter_count.compare_exchange_weak(n, uint32_t(i + 1))) {
      }
      t_waiter.waiter = w;
      return w;
    }
  }
  delete w;  // the table is full: this thread yields instead of sleeping
  return nullptr;
}

}  // namespace

void WakeCounter::Notify() {
  count_.fetch_add(1, std::memory_order_seq_cst);
  if (armed_.load(std::memory_order_seq_cst) == 0) return;
  const uint32_t count = g_waiter_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    Waiter* w = g_waiters[i].load(std::memory_order_acquire);
    if (!w || w->armed_for.load(std::memory_order_relaxed) != this) continue;
    WakeCounter* expected = this;
    if (w->armed_for.compare_exchange_strong(expected, nullptr)) {
      armed_.fetch_sub(1, std::memory_order_relaxed);
      wakes_.fetch_add(1, std::memory_order_relaxed);
      w->Signal();
    }
  }
}

bool WakeCounter::Wait(uint32_t seen, std::chrono::microseconds timeout) {
  if (count_.load(std::memory_order_seq_cst) != seen) return true;
  Waiter* w = ThisThreadWaiter();
  if (!w) {
    std::this_thread::yield();
    return count_.load(std::memory_order_seq_cst) != seen;
  }
  w->armed_for.store(this, std::memory_order_seq_cst);
  armed_.fetch_add(1, std::memory_order_seq_cst);
  // Disarms this thread; false when a Notify() already did (its Signal() is then on the way).
  auto disarm = [&] {
    WakeCounter* expected = this;
    if (w->armed_for.compare_exchange_strong(expected, nullptr)) {
      armed_.fetch_sub(1, std::memory_order_relaxed);
      return true;
    }
    return false;
  };
  if (count_.load(std::memory_order_seq_cst) != seen) {
    if (!disarm()) w->Consume();
    return true;
  }
  waits_.fetch_add(1, std::memory_order_relaxed);
  if (w->Block(timeout)) return true;
  if (!disarm()) {
    w->Consume();
    return true;
  }
  timeouts_.fetch_add(1, std::memory_order_relaxed);
  return count_.load(std::memory_order_seq_cst) != seen;
}

}  // namespace rex::thread
