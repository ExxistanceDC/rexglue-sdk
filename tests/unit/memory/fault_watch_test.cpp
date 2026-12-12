/**
 * @file        fault_watch_test.cpp
 * @brief       The write-watch fault's race check: the heap's records first, the host's query where
 *              they do not answer (runtime::WatchQueryMode)
 *
 * Real faults on the shared test Memory: a page of the 4 KB physical view is committed, write-watched
 * (EnablePhysicalMemoryAccessCallbacks) and written from host code, so the MMIO handler's exception
 * callback runs as it does for the guest.
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/memory.h>
#include <rex/system/mmio_handler.h>
#include <rex/system/xmemory.h>
#include <rex/thread/mutex.h>

#include "test_memory.h"

namespace {

using rex::memory::PageAccess;
using rex::runtime::WatchQueryMode;
using rex::testing::GetTestMemory;

// The invalidation callbacks' calls: (physical address, length).
std::vector<std::pair<uint32_t, uint32_t>> g_told;

std::pair<uint32_t, uint32_t> TellCallback(void*, uint32_t physical_address, uint32_t length, bool) {
  g_told.emplace_back(physical_address, length);
  return {physical_address, length};
}

struct FaultSums {
  uint64_t count = 0, host_queries = 0, cleared = 0, records_protected = 0, mismatches = 0;
};

FaultSums TakeFaults() {
  FaultSums s;
  for (const auto& f : rex::runtime::TakeWriteFaultStats()) {
    s.count += f.count;
    s.host_queries += f.host_queries;
    s.cleared += f.cleared;
    s.records_protected += f.records_protected;
    s.mismatches += f.query_mismatches;
  }
  return s;
}

// A committed read-write page of the 4 KB physical view (0xE0000000, its host pages 0x1000 off),
// watched for writes; released (and the mode put back) at the end.
struct WatchedPage {
  rex::memory::Memory& memory = GetTestMemory();
  rex::memory::PhysicalHeap* heap = nullptr;
  uint32_t address = 0;
  uint32_t physical = 0;
  void* callback = nullptr;

  WatchedPage() {
    heap = static_cast<rex::memory::PhysicalHeap*>(
        const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xE0000000)));
    REQUIRE(heap != nullptr);
    REQUIRE(heap->Alloc(4096, 4096,
                        rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
                        rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
                        &address));
    physical = heap->GetPhysicalAddress(address);
    rex::runtime::EnableWriteFaultStats({});
    TakeFaults();
    g_told.clear();
    callback = memory.RegisterPhysicalMemoryInvalidationCallback(TellCallback, nullptr);
    memory.EnablePhysicalMemoryAccessCallbacks(physical, 4096, true, false);
  }
  ~WatchedPage() {
    rex::runtime::SetWatchQueryMode(WatchQueryMode::kRecords);
    memory.UnregisterPhysicalMemoryInvalidationCallback(callback);
    heap->Release(address, nullptr);
  }
  volatile uint32_t* host() const {
    return reinterpret_cast<volatile uint32_t*>(memory.TranslateVirtual(address + 0x40));
  }
  PageAccess HostAccess() const {
    size_t length = rex::memory::page_size();
    PageAccess access = PageAccess::kNoAccess;
    rex::memory::QueryProtect(const_cast<uint32_t*>(host()), length, access);
    return access;
  }
  // The callbacks told of exactly this page, once.
  bool ToldOnce() const {
    return g_told.size() == 1 && g_told[0].first <= physical &&
           uint64_t(physical) + 4096 <= uint64_t(g_told[0].first) + g_told[0].second;
  }
};

}  // namespace

TEST_CASE("Write-watched page: the records answer, the host is not asked", "[fault-watch]") {
  WatchedPage page;
  REQUIRE(page.HostAccess() == PageAccess::kReadOnly);
  CHECK(page.heap->WatchFaults(page.address, true));
  CHECK_FALSE(page.heap->WatchFaults(page.address, false));

  *page.host() = 0x12345678u;

  CHECK(*page.host() == 0x12345678u);
  CHECK(page.ToldOnce());
  CHECK(page.HostAccess() == PageAccess::kReadWrite);
  CHECK_FALSE(page.heap->WatchFaults(page.address, true));
  const FaultSums s = TakeFaults();
  CHECK(s.count == 1);
  CHECK(s.records_protected == 1);
  CHECK(s.host_queries == 0);
  CHECK(s.cleared == 0);
}

TEST_CASE("Write-watched page, kHost: the host asked, the same callbacks", "[fault-watch]") {
  WatchedPage page;
  rex::runtime::SetWatchQueryMode(WatchQueryMode::kHost);

  *page.host() = 0x2468ACE0u;

  CHECK(*page.host() == 0x2468ACE0u);
  CHECK(page.ToldOnce());
  CHECK(page.HostAccess() == PageAccess::kReadWrite);
  const FaultSums s = TakeFaults();
  CHECK(s.count == 1);
  CHECK(s.records_protected == 0);
  CHECK(s.host_queries == 1);
  CHECK(s.cleared == 0);
}

TEST_CASE("Write-watched page, kVerify: both asked, they agree", "[fault-watch]") {
  WatchedPage page;
  rex::runtime::SetWatchQueryMode(WatchQueryMode::kVerify);

  *page.host() = 0x13579BDFu;

  CHECK(*page.host() == 0x13579BDFu);
  CHECK(page.ToldOnce());
  const FaultSums s = TakeFaults();
  CHECK(s.count == 1);
  CHECK(s.records_protected == 1);
  CHECK(s.host_queries == 1);
  CHECK(s.mismatches == 0);
  CHECK(s.cleared == 0);
}

TEST_CASE("A page read-only by the guest's own protection is left to the host's answer",
          "[fault-watch]") {
  WatchedPage page;
  // Made writable again through the guest: the watch's callbacks are told first, the flag goes.
  REQUIRE(page.heap->Protect(page.address, 4096,
                             rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite,
                             nullptr));
  CHECK(page.ToldOnce());
  CHECK_FALSE(page.heap->WatchFaults(page.address, true));
  CHECK(page.HostAccess() == PageAccess::kReadWrite);
  // Then read-only by the guest: the host page is read-only, but no watch is on it, so a write
  // fault there (a real access violation, not made here) asks the host as before.
  REQUIRE(page.heap->Protect(page.address, 4096, rex::memory::kMemoryProtectRead, nullptr));
  CHECK(page.HostAccess() == PageAccess::kReadOnly);
  CHECK(page.heap->ExpectedHostAccess(page.address) == PageAccess::kReadOnly);
  CHECK_FALSE(page.heap->WatchFaults(page.address, true));
  CHECK_FALSE(page.heap->WatchFaults(page.address, false));
  // A watch is not armed on a guest read-only page either (EnableAccessCallbacks).
  page.memory.EnablePhysicalMemoryAccessCallbacks(page.physical, 4096, true, false);
  CHECK_FALSE(page.heap->WatchFaults(page.address, true));
  CHECK(TakeFaults().count == 0);
}

TEST_CASE("A watch cleared while the fault waits for the lock: retried, no second callback",
          "[fault-watch]") {
  for (const WatchQueryMode mode : {WatchQueryMode::kRecords, WatchQueryMode::kVerify}) {
    WatchedPage page;
    rex::runtime::SetWatchQueryMode(mode);
    std::atomic<bool> writing{false};
    std::thread writer;
    {
      auto lock = rex::thread::global_critical_region::AcquireDirect();
      writer = std::thread([&] {
        writing = true;
        *page.host() = 0xCAFEF00Du;  // faults, then waits for the lock in the handler
      });
      while (!writing) std::this_thread::yield();
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      // Another thread's write to the page announced (as the SDK's file reads do): callbacks told,
      // the watch cleared, the page unprotected - all before the waiting fault gets the lock.
      page.heap->TriggerCallbacks(std::move(lock), page.address, 4096, true, true);
    }
    writer.join();

    CHECK(*page.host() == 0xCAFEF00Du);
    CHECK(page.ToldOnce());
    const FaultSums s = TakeFaults();
    CHECK(s.count == 1);
    CHECK(s.records_protected == 0);  // the records say the watch is gone
    CHECK(s.host_queries == 1);       // so the host is asked, as before
    CHECK(s.cleared == 1);            // and the fault retried without the callback
    CHECK(s.mismatches == 0);
  }
}

TEST_CASE("kVerify counts a page the records call watched that the host lets through",
          "[fault-watch]") {
  // A watch lost behind the records' back (the host page made writable directly, its flag left):
  // never done by the SDK under the lock, made here to show what verify mode catches.
  for (const WatchQueryMode mode : {WatchQueryMode::kVerify, WatchQueryMode::kRecords}) {
    WatchedPage page;
    rex::runtime::SetWatchQueryMode(mode);
    std::atomic<bool> writing{false};
    std::thread writer;
    {
      auto lock = rex::thread::global_critical_region::AcquireDirect();
      writer = std::thread([&] {
        writing = true;
        *page.host() = 0x0BADF00Du;
      });
      while (!writing) std::this_thread::yield();
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      void* host_page = reinterpret_cast<void*>(
          reinterpret_cast<uintptr_t>(page.host()) & ~uintptr_t(rex::memory::page_size() - 1));
      REQUIRE(rex::memory::Protect(host_page, rex::memory::page_size(), PageAccess::kReadWrite,
                                   nullptr));
    }
    writer.join();

    CHECK(*page.host() == 0x0BADF00Du);
    const FaultSums s = TakeFaults();
    CHECK(s.count == 1);
    CHECK(s.records_protected == 1);
    if (mode == WatchQueryMode::kVerify) {
      // The host's answer decides: retried as before, the divergence counted.
      CHECK(s.host_queries == 1);
      CHECK(s.mismatches == 1);
      CHECK(s.cleared == 1);
      CHECK(g_told.empty());
      CHECK(page.heap->WatchFaults(page.address, true));  // the flag is still there
    } else {
      // The records decide: the watch fires and is cleared, the page's writer told of.
      CHECK(s.host_queries == 0);
      CHECK(page.ToldOnce());
      CHECK_FALSE(page.heap->WatchFaults(page.address, true));
    }
  }
}
