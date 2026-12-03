/**
 * @file        tests/unit/core/clock_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// The guest clock read without the tick lock: tick counts stay monotonic across threads and a
// change of the scalar, and exact under frequent reads.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <latch>
#include <thread>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <rex/chrono/clock.h>

using rex::chrono::Clock;

namespace {

bool NoScaling() {
  return REXCVAR_GET(clock_no_scaling);
}

// Puts the guest frequency, scalar and system time base back as they were.
struct ClockRestore {
  uint64_t frequency = Clock::guest_tick_frequency();
  double scalar = Clock::guest_time_scalar();
  uint64_t base = Clock::guest_system_time_base();
  ~ClockRestore() {
    Clock::set_guest_time_scalar(scalar);
    Clock::set_guest_tick_frequency(frequency);
    Clock::set_guest_system_time_base(base);
  }
};

struct PollResult {
  uint64_t guest_ticks;
  uint64_t expected_ticks;
  uint64_t calls;
};

// Reads the guest tick count about once a microsecond for half a second and returns how far it
// moved against the host.
PollResult PollGuestTicks(uint64_t guest_frequency) {
  Clock::set_guest_time_scalar(1.0);
  Clock::set_guest_tick_frequency(guest_frequency);
  const uint64_t host_frequency = Clock::QueryHostTickFrequency();
  const uint64_t step = std::max<uint64_t>(host_frequency / 1000000, 1);
  const uint64_t host_start = Clock::QueryHostTickCount();
  const uint64_t guest_start = Clock::QueryGuestTickCount();
  uint64_t calls = 0;
  uint64_t next = host_start;
  uint64_t host_now = host_start;
  while (host_now - host_start < host_frequency / 2) {
    if (host_now >= next) {
      Clock::QueryGuestTickCount();
      ++calls;
      next = host_now + step;
    }
    host_now = Clock::QueryHostTickCount();
  }
  const uint64_t host_end = Clock::QueryHostTickCount();
  const uint64_t guest_end = Clock::QueryGuestTickCount();
  const auto expected = static_cast<uint64_t>(static_cast<double>(host_end - host_start) *
                                              static_cast<double>(guest_frequency) /
                                              static_cast<double>(host_frequency));
  return {guest_end - guest_start, expected, calls};
}

}  // namespace

TEST_CASE("guest tick counts never decrease across threads while the scalar changes",
          "[clock][threads]") {
  ClockRestore restore;
  Clock::set_guest_tick_frequency(50000000);
  constexpr size_t kThreads = 8;
  constexpr size_t kReads = 50000;
  std::atomic<size_t> backwards{0};
  std::atomic<size_t> below_published{0};
  std::atomic<uint64_t> published{0};
  std::atomic<uint64_t> published_time{0};
  std::atomic<bool> readers_done{false};
  std::atomic<size_t> rebases{0};
  const bool rescale = !NoScaling();
  {
    std::jthread retuner([&] {
      for (int i = 0; rescale && !readers_done.load(); ++i) {
        Clock::set_guest_time_scalar(i % 2 ? 1.0 : 2.0);
        ++rebases;
      }
    });
    std::latch start(kThreads);
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (size_t t = 0; t < kThreads; ++t) {
      threads.emplace_back([&] {
        start.arrive_and_wait();
        uint64_t last = 0;
        uint64_t last_time = 0;
        for (size_t i = 0; i < kReads; ++i) {
          // A count published by any thread before this read began: this read must not be lower.
          const uint64_t before = published.load();
          const uint64_t before_time = published_time.load();
          const uint64_t count = Clock::QueryGuestTickCount();
          const uint64_t time = Clock::QueryGuestSystemTime();
          backwards += count < last || time < last_time;
          below_published += count < before || time < before_time;
          uint64_t seen = published.load();
          while (count > seen && !published.compare_exchange_weak(seen, count)) {
          }
          uint64_t seen_time = published_time.load();
          while (time > seen_time && !published_time.compare_exchange_weak(seen_time, time)) {
          }
          last = count;
          last_time = time;
        }
      });
    }
    threads.clear();
    readers_done = true;
  }
  CHECK(backwards.load() == 0);
  CHECK(below_published.load() == 0);
  CHECK((!rescale || rebases.load() > 100));
}

TEST_CASE("the guest tick count follows the host under frequent polling", "[clock]") {
  if (NoScaling()) {
    SKIP("clock_no_scaling is set");
  }
  ClockRestore restore;
  // 50 MHz is the console's; 33,333,333 Hz makes a ratio with a remainder on any host frequency
  // that is a multiple of 10 MHz, which a count that drops the remainder of each read loses.
  for (const uint64_t frequency : {uint64_t{50000000}, uint64_t{33333333}}) {
    const PollResult result = PollGuestTicks(frequency);
    CAPTURE(frequency, result.guest_ticks, result.expected_ticks, result.calls);
    CHECK(result.calls > 1000);
    CHECK(result.guest_ticks + result.expected_ticks / 1000 >= result.expected_ticks);
    CHECK(result.guest_ticks <= result.expected_ticks + result.expected_ticks / 1000);
  }
}

TEST_CASE("the guest time scalar scales durations and the tick ratio", "[clock]") {
  if (NoScaling()) {
    SKIP("clock_no_scaling is set");
  }
  ClockRestore restore;
  Clock::set_guest_tick_frequency(50000000);
  Clock::set_guest_time_scalar(2.0);
  CHECK(Clock::guest_time_scalar() == 2.0);
  CHECK(Clock::ScaleGuestDurationMillis(16) == 32);
  const auto ratio = Clock::guest_tick_ratio();
  CHECK(static_cast<double>(ratio.first) / static_cast<double>(ratio.second) ==
        Catch::Approx(100000000.0 / static_cast<double>(Clock::QueryHostTickFrequency())));
  // Twice as fast after the change: about 2 x 50 guest ticks a microsecond.
  const uint64_t host_start = Clock::QueryHostTickCount();
  const uint64_t guest_start = Clock::QueryGuestTickCount();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const uint64_t guest_end = Clock::QueryGuestTickCount();
  const uint64_t host_end = Clock::QueryHostTickCount();
  const double expected = static_cast<double>(host_end - host_start) * 100000000.0 /
                          static_cast<double>(Clock::QueryHostTickFrequency());
  CHECK(static_cast<double>(guest_end - guest_start) == Catch::Approx(expected).epsilon(0.01));
}

TEST_CASE("guest system time tracks the host after the setters run", "[clock]") {
  if (NoScaling()) {
    SKIP("clock_no_scaling is set");
  }
  ClockRestore restore;
  Clock::set_guest_time_scalar(1.0);
  Clock::set_guest_tick_frequency(50000000);
  Clock::SetGuestSystemTime(Clock::QueryHostSystemTime());
  CHECK(Clock::guest_tick_frequency() == 50000000);
  const uint64_t guest = Clock::QueryGuestSystemTime();
  const uint64_t host = Clock::QueryHostSystemTime();
  constexpr uint64_t kWindow = 10000000;  // 1 s
  CHECK(guest + kWindow > host);
  CHECK(guest < host + kWindow);
  // The uptime is the system time's offset from the base.
  const uint64_t offset_ms = (Clock::QueryGuestSystemTime() - Clock::guest_system_time_base()) / 10000;
  const uint32_t uptime = Clock::QueryGuestUptimeMillis();
  CHECK(uptime + 1000 > offset_ms);
  CHECK(uptime < offset_ms + 1000);
}
