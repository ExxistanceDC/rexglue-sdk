/**
 * @file        tests/unit/core/wake_counter_test.cpp
 * @brief       Unit tests for rex::thread::WakeCounter
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/thread/wake_counter.h>

using namespace std::chrono_literals;
using rex::thread::WakeCounter;

TEST_CASE("WakeCounter: a moved count returns at once", "[wake_counter]") {
  WakeCounter counter;
  const uint32_t seen = counter.count();
  counter.Notify();
  const auto start = std::chrono::steady_clock::now();
  REQUIRE(counter.Wait(seen, 1s));
  REQUIRE(std::chrono::steady_clock::now() - start < 100ms);
  REQUIRE(counter.stats().waits == 0);
}

TEST_CASE("WakeCounter: the timeout ends a wait nobody notifies", "[wake_counter]") {
  WakeCounter counter;
  const auto start = std::chrono::steady_clock::now();
  REQUIRE_FALSE(counter.Wait(counter.count(), 2ms));
  const auto took = std::chrono::steady_clock::now() - start;
  REQUIRE(took >= 1ms);
  REQUIRE(took < 500ms);
  REQUIRE(counter.stats().timeouts == 1);
}

TEST_CASE("WakeCounter: Notify wakes a sleeping waiter", "[wake_counter]") {
  WakeCounter counter;
  const uint32_t seen = counter.count();
  std::atomic<bool> woke{false};
  std::thread waiter([&] { woke = counter.Wait(seen, 10s); });
  // Until the waiter sleeps (or it gives up after 2 s).
  for (int i = 0; i < 2000 && counter.stats().waits == 0; ++i) std::this_thread::sleep_for(1ms);
  const auto start = std::chrono::steady_clock::now();
  counter.Notify();
  waiter.join();
  REQUIRE(woke);
  REQUIRE(std::chrono::steady_clock::now() - start < 1s);
  REQUIRE(counter.stats().timeouts == 0);
}

TEST_CASE("WakeCounter: no notification is lost between the read and the wait", "[wake_counter]") {
  // A consumer waits for each of a producer's notifications by the count it saw before testing;
  // a lost wake would leave it asleep until the (long) timeout.
  WakeCounter counter;
  std::atomic<uint32_t> produced{0};
  constexpr uint32_t kItems = 20000;
  std::thread producer([&] {
    for (uint32_t i = 1; i <= kItems; ++i) {
      produced.store(i, std::memory_order_release);
      counter.Notify();
      if (i % 64 == 0) std::this_thread::yield();
    }
  });
  uint32_t consumed = 0;
  while (consumed < kItems) {
    const uint32_t seen = counter.count();
    const uint32_t now = produced.load(std::memory_order_acquire);
    if (now != consumed) {
      consumed = now;
      continue;
    }
    counter.Wait(seen, 5s);
  }
  producer.join();
  REQUIRE(counter.stats().timeouts == 0);
}

TEST_CASE("WakeCounter: one Notify wakes every waiter", "[wake_counter]") {
  WakeCounter counter;
  const uint32_t seen = counter.count();
  constexpr int kThreads = 4;
  std::atomic<int> woke{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      if (counter.Wait(seen, 10s)) woke.fetch_add(1);
    });
  }
  for (int i = 0; i < 2000 && counter.stats().waits < kThreads; ++i) std::this_thread::sleep_for(1ms);
  counter.Notify();
  for (auto& t : threads) t.join();
  REQUIRE(woke == kThreads);
}
