/**
 * @file        thread/wake_counter.h
 * @brief       A count that writers move and waiters sleep on (the host side of a guest spin)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Guest code often waits by polling memory in a loop (a fence the GPU writes back,
 *              a queue another thread fills), which burns a host core. A host hook can put the
 *              poller to sleep between two tests instead, without changing what it tests: the
 *              code that writes the polled memory calls Notify() after its write, and the
 *              waiter, holding the count it read before its last test, calls Wait(seen) when
 *              the test failed. Wait returns as soon as the count differs from `seen` (at once
 *              if it already does), so no write that happened after that read can be slept
 *              through; the guest's own test then runs again and decides. The timeout is only a
 *              safety net (a writer that does not notify): it uses a high-resolution timer on
 *              Windows, not the system tick.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace rex::thread {

class WakeCounter {
 public:
  WakeCounter() = default;
  WakeCounter(const WakeCounter&) = delete;
  WakeCounter& operator=(const WakeCounter&) = delete;

  /// The count of notifications so far (wraps). Read it before testing the condition.
  uint32_t count() const { return count_.load(std::memory_order_seq_cst); }

  /// After a write a waiter may be polling for: moves the count and wakes every thread in
  /// Wait() on this counter. Costs an atomic add while no thread waits.
  void Notify();

  /// Sleeps until the count differs from `seen` (true; at once when it already does) or until
  /// `timeout` passes (false). A thread waits on one counter at a time.
  bool Wait(uint32_t seen, std::chrono::microseconds timeout);

  struct Stats {
    uint64_t waits = 0;     // Wait() calls that slept
    uint64_t timeouts = 0;  // of them, ended by the timeout
    uint64_t wakes = 0;     // threads woken by Notify()
  };
  Stats stats() const {
    return {waits_.load(std::memory_order_relaxed), timeouts_.load(std::memory_order_relaxed),
            wakes_.load(std::memory_order_relaxed)};
  }

 private:
  std::atomic<uint32_t> count_{0};
  std::atomic<uint32_t> armed_{0};  // threads inside Wait() on this counter
  std::atomic<uint64_t> waits_{0}, timeouts_{0}, wakes_{0};
};

}  // namespace rex::thread
