/**
 * @file        tests/unit/kernel/critical_section_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Critical sections under contention on kernel threads: handed from owner to waiter by permit (a
// spinning waiter) and by event (a sleeping one), with and without a spin count of their own.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>

#include "kernel/tool_runtime.h"
#include "kernel/xboxkrnl/critical_section_spin.h"

REX_EXTERN(__imp__RtlInitializeCriticalSection);
REX_EXTERN(__imp__RtlInitializeCriticalSectionAndSpinCount);
REX_EXTERN(__imp__RtlEnterCriticalSection);
REX_EXTERN(__imp__RtlTryEnterCriticalSection);
REX_EXTERN(__imp__RtlLeaveCriticalSection);

using rex::X_STATUS;
using rex::kernel::xboxkrnl::GetCriticalSectionSpinBound;
using rex::kernel::xboxkrnl::SetCriticalSectionSpinBoundForTest;
using rex::test::Caller;

namespace {

constexpr uint32_t kSignalState = 4;
constexpr uint32_t kLockCount = 16;
constexpr uint32_t kRecursionCount = 20;
constexpr uint32_t kOwningThread = 24;

// lock_count is host-endian, changed with interlocked operations.
int32_t LoadLockCount(Caller& c, uint32_t section) {
  return std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(c.Host(section + kLockCount)))
      .load();
}

// Runs each function on its own kernel thread (an XHostThread, so the exports see a current
// XThread) and returns once all have returned.
void RunOnKernelThreads(std::vector<std::function<void()>> functions) {
  auto* kernel_state = rex::system::kernel_state();
  std::atomic<size_t> finished{0};
  std::vector<rex::system::object_ref<rex::system::XHostThread>> threads;
  for (auto& function : functions) {
    auto thread = rex::system::object_ref<rex::system::XHostThread>(
        new rex::system::XHostThread(kernel_state, 64 * 1024, 0, [&finished, &function]() {
          function();
          finished.fetch_add(1);
          return 0;
        }));
    REQUIRE(thread->Create() == X_STATUS_SUCCESS);
    threads.push_back(std::move(thread));
  }
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (finished.load() < functions.size() && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(finished.load() == functions.size());
  // Let the threads leave Exit before their objects go.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

// Sets the critical sections' spin bound for a scope and restores it after.
class SpinBoundScope {
 public:
  explicit SpinBoundScope(std::chrono::nanoseconds bound) : saved_(GetCriticalSectionSpinBound()) {
    SetCriticalSectionSpinBoundForTest(bound);
  }
  ~SpinBoundScope() { SetCriticalSectionSpinBoundForTest(saved_); }

 private:
  std::chrono::nanoseconds saved_;
};

// No spin (every handoff through the event), the measured spin, and a long one (handoffs by
// permit to a spinning waiter).
std::vector<std::chrono::nanoseconds> SpinBounds() {
  // (The xboxkrnl module measures it when it loads; tool mode loads none.)
  rex::kernel::xboxkrnl::MeasureCriticalSectionSpinBound();
  return {std::chrono::nanoseconds(0), GetCriticalSectionSpinBound(),
          std::chrono::nanoseconds(200000)};
}

}  // namespace

TEST_CASE("critical sections: mutual exclusion, every waiter served, fields restored",
          "[kernel][sync]") {
  Caller c;
  constexpr int kThreads = 4;
  constexpr int kRounds = 5000;
  const auto bounds = SpinBounds();
  WARN("measured spin bound: " << bounds[1].count() << " ns");
  for (const std::chrono::nanoseconds bound : bounds) {
    for (const uint32_t spin_count : {0u, 4000u}) {
      CAPTURE(bound.count(), spin_count);
      SpinBoundScope scope(bound);
      const uint32_t section = c.Alloc(28);
      if (spin_count) {
        c.Kernel(__imp__RtlInitializeCriticalSectionAndSpinCount, {section, spin_count});
      } else {
        c.Kernel(__imp__RtlInitializeCriticalSection, {section});
      }
      std::atomic<uint32_t> inside{0};
      std::atomic<uint32_t> overlaps{0};
      std::atomic<uint32_t> foreign_owner{0};
      uint32_t guarded = 0;
      std::vector<std::function<void()>> functions;
      for (int t = 0; t < kThreads; ++t) {
        functions.push_back([&] {
          Caller u;
          const uint32_t self = rex::system::XThread::GetCurrentThread()->guest_object();
          for (int n = 0; n < kRounds; ++n) {
            // Every eighth entry nested once, every 16th by TryEnter.
            const bool nested = n % 8 == 0;
            if (n % 16 == 1) {
              while (!u.Kernel(__imp__RtlTryEnterCriticalSection, {section})) {
                std::this_thread::yield();
              }
            } else {
              u.Kernel(__imp__RtlEnterCriticalSection, {section});
            }
            if (nested) u.Kernel(__imp__RtlEnterCriticalSection, {section});
            if (inside.fetch_add(1) != 0) overlaps.fetch_add(1);
            if (u.Load32(section + kOwningThread) != self) foreign_owner.fetch_add(1);
            ++guarded;
            inside.fetch_sub(1);
            if (nested) u.Kernel(__imp__RtlLeaveCriticalSection, {section});
            u.Kernel(__imp__RtlLeaveCriticalSection, {section});
          }
        });
      }
      RunOnKernelThreads(std::move(functions));
      CHECK(guarded == static_cast<uint32_t>(kThreads * kRounds));
      CHECK(overlaps.load() == 0);
      CHECK(foreign_owner.load() == 0);
      CHECK(LoadLockCount(c, section) == -1);
      CHECK(c.Load32(section + kRecursionCount) == 0);
      CHECK(c.Load32(section + kOwningThread) == 0);
      // Every permit was taken.
      CHECK(c.Load32(section + kSignalState) == 0);
    }
  }
}

TEST_CASE("critical sections: waiters queue in lock_count and each gets the section",
          "[kernel][sync]") {
  Caller c;
  for (const std::chrono::nanoseconds bound : SpinBounds()) {
    for (const int waiters : {1, 3}) {
      CAPTURE(bound.count(), waiters);
      SpinBoundScope scope(bound);
      const uint32_t section = c.Alloc(28);
      c.Kernel(__imp__RtlInitializeCriticalSection, {section});
      std::atomic<bool> owner_holds{false};
      std::atomic<bool> release{false};
      std::atomic<int> entered{0};
      std::atomic<int> lock_count_seen{-2};
      std::vector<std::function<void()>> functions;
      // The owner holds the section until every waiter is counted in lock_count.
      functions.push_back([&] {
        Caller u;
        u.Kernel(__imp__RtlEnterCriticalSection, {section});
        owner_holds.store(true);
        while (!release.load()) std::this_thread::yield();
        lock_count_seen.store(LoadLockCount(u, section));
        u.Kernel(__imp__RtlLeaveCriticalSection, {section});
      });
      for (int w = 0; w < waiters; ++w) {
        functions.push_back([&] {
          Caller u;
          while (!owner_holds.load()) std::this_thread::yield();
          u.Kernel(__imp__RtlEnterCriticalSection, {section});
          entered.fetch_add(1);
          u.Kernel(__imp__RtlLeaveCriticalSection, {section});
        });
      }
      std::jthread releaser([&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!(owner_holds.load() && LoadLockCount(c, section) == waiters) &&
               std::chrono::steady_clock::now() < until) {
          std::this_thread::yield();
        }
        // Long enough for every waiter to have gone to sleep when the bound is short.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        release.store(true);
      });
      RunOnKernelThreads(std::move(functions));
      CHECK(lock_count_seen.load() == waiters);
      CHECK(entered.load() == waiters);
      CHECK(LoadLockCount(c, section) == -1);
      CHECK(c.Load32(section + kOwningThread) == 0);
      CHECK(c.Load32(section + kSignalState) == 0);
    }
  }
}
