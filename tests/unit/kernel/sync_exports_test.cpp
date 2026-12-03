/**
 * @file        tests/unit/kernel/sync_exports_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Guest objects found from their headers and handles while other threads change the object
// table, called as the generated code calls the exports.

#include <array>
#include <atomic>
#include <cstdint>
#include <latch>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/system/kernel_state.h>
#include <rex/system/util/object_table.h>
#include <rex/system/xobject.h>

#include "kernel/tool_runtime.h"

REX_EXTERN(__imp__KeSetEvent);
REX_EXTERN(__imp__KeResetEvent);
REX_EXTERN(__imp__KeWaitForSingleObject);
REX_EXTERN(__imp__NtCreateEvent);
REX_EXTERN(__imp__NtSetEvent);
REX_EXTERN(__imp__NtClose);

using rex::test::Caller;

TEST_CASE("native objects: threads that use one new guest event together get one object",
          "[kernel][sync]") {
  Caller c;
  auto* kernel_state = rex::system::kernel_state();
  constexpr int kThreads = 8;
  constexpr int kRounds = 300;
  for (int round = 0; round < kRounds; ++round) {
    // A synchronization event the title initialised itself (type 1, not signalled).
    const uint32_t event = c.Alloc(0x10);
    c.Store32(event, 0x01000000);
    std::array<rex::system::XObject*, kThreads> seen{};
    std::latch start(kThreads);
    {
      std::vector<std::jthread> threads;
      for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
          start.arrive_and_wait();
          auto object = rex::system::XObject::GetNativeObject<rex::system::XObject>(kernel_state,
                                                                                    c.Host(event));
          seen[t] = object.get();
        });
      }
    }
    CAPTURE(round);
    REQUIRE(seen[0] != nullptr);
    for (int t = 1; t < kThreads; ++t) {
      CHECK(seen[t] == seen[0]);
    }
    // The header names that object.
    auto named = kernel_state->object_table()->LookupObject<rex::system::XObject>(
        c.Load32(event + 12));
    CHECK(named.get() == seen[0]);
  }
}

TEST_CASE("native objects: an event in use keeps working while handles come and go",
          "[kernel][sync]") {
  Caller c;
  const uint32_t event = c.Alloc(0x10);
  c.Store32(event, 0x01000000);
  const uint32_t poll = c.AllocQuad(0);
  std::atomic<bool> stop{false};
  std::atomic<uint32_t> failures{0};
  std::atomic<uint32_t> uses{0};
  std::vector<std::jthread> users;
  // Users: set and take the event through its header, and set it through its handle.
  for (int t = 0; t < 4; ++t) {
    users.emplace_back([&] {
      Caller u;
      while (!stop.load()) {
        if (u.Kernel(__imp__KeSetEvent, {event, 0, 0}) != 1) failures.fetch_add(1);
        const uint32_t wait = u.Kernel(__imp__KeWaitForSingleObject, {event, 3, 1, 0, poll});
        if (wait != 0 && wait != 0x102) failures.fetch_add(1);  // success or STATUS_TIMEOUT
        const uint32_t handle = u.Load32(event + 12);
        if (u.Kernel(__imp__NtSetEvent, {handle, 0}) != 0) failures.fetch_add(1);
        u.Kernel(__imp__KeResetEvent, {event});
        uses.fetch_add(1);
      }
    });
  }
  // Churn: thousands of events made and closed, so the table grows past its first size.
  {
    std::vector<std::jthread> churn;
    for (int t = 0; t < 2; ++t) {
      churn.emplace_back([&] {
        Caller u;
        const uint32_t handle_ptr = u.Alloc(4);
        std::vector<uint32_t> held;
        for (int round = 0; round < 3; ++round) {
          for (int n = 0; n < 12000; ++n) {
            if (u.Kernel(__imp__NtCreateEvent, {handle_ptr, 0, 0, 0}) != 0) {
              failures.fetch_add(1);
              continue;
            }
            held.push_back(u.Load32(handle_ptr));
          }
          for (uint32_t handle : held) {
            if (u.Kernel(__imp__NtClose, {handle}) != 0) failures.fetch_add(1);
          }
          held.clear();
        }
      });
    }
  }
  stop.store(true);
  users.clear();
  CHECK(failures.load() == 0);
  CHECK(uses.load() > 100);
}
