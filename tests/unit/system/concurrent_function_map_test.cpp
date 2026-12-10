/**
 * @file        tests/unit/system/concurrent_function_map_test.cpp
 * @brief       The function dispatcher's lock-free lookup (FM4ever)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>
#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/system/concurrent_function_map.h>

namespace {

void FnA(PPCContext&, uint8_t*) {}
void FnB(PPCContext&, uint8_t*) {}
void FnC(PPCContext&, uint8_t*) {}

constexpr uint32_t kBase = 0x82000000u;

// Deterministic pseudo-random numbers (xorshift32).
uint32_t Next(uint32_t& state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

}  // namespace

using rex::runtime::ConcurrentFunctionMap;

TEST_CASE("ConcurrentFunctionMap: set, replace, erase, set again", "[runtime][function_map]") {
  ConcurrentFunctionMap map;
  CHECK(map.Find(kBase) == nullptr);
  map.Set(kBase, &FnA);
  CHECK(map.Find(kBase) == &FnA);
  CHECK(map.size() == 1);
  map.Set(kBase, &FnB);
  CHECK(map.Find(kBase) == &FnB);
  CHECK(map.size() == 1);
  map.Erase(kBase);
  CHECK(map.Find(kBase) == nullptr);
  CHECK(map.size() == 0);
  map.Erase(kBase);  // again: nothing to erase
  map.Erase(kBase + 4);
  CHECK(map.size() == 0);
  map.Set(kBase, &FnC);
  CHECK(map.Find(kBase) == &FnC);
  CHECK(map.size() == 1);
}

TEST_CASE("ConcurrentFunctionMap: address 0 is never stored", "[runtime][function_map]") {
  ConcurrentFunctionMap map;
  map.Set(0, &FnA);
  CHECK(map.Find(0) == nullptr);
  CHECK(map.size() == 0);
}

TEST_CASE("ConcurrentFunctionMap: matches a reference map through growth and churn",
          "[runtime][function_map]") {
  // A game's worth of functions (dense, 4-byte aligned, in two images), then random erases and
  // re-adds, checked against std::unordered_map after every phase.
  ConcurrentFunctionMap map;
  std::unordered_map<uint32_t, ::PPCFunc*> reference;
  ::PPCFunc* const fns[] = {&FnA, &FnB, &FnC};
  for (uint32_t i = 0; i < 60000; ++i) {
    const uint32_t address = (i < 50000 ? kBase : 0x8F000000u) + i * 4;
    map.Set(address, fns[i % 3]);
    reference[address] = fns[i % 3];
  }
  CHECK(map.size() == reference.size());
  CHECK(map.capacity() >= 2 * map.size());
  uint32_t state = 0x1234567u;
  for (int round = 0; round < 200000; ++round) {
    const uint32_t i = Next(state) % 70000;
    const uint32_t address = (i < 50000 ? kBase : 0x8F000000u) + i * 4;
    if (Next(state) & 1) {
      map.Erase(address);
      reference.erase(address);
    } else {
      ::PPCFunc* fn = fns[Next(state) % 3];
      map.Set(address, fn);
      reference[address] = fn;
    }
  }
  CHECK(map.size() == reference.size());
  for (uint32_t i = 0; i < 70000; ++i) {
    const uint32_t address = (i < 50000 ? kBase : 0x8F000000u) + i * 4;
    auto it = reference.find(address);
    REQUIRE(map.Find(address) == (it == reference.end() ? nullptr : it->second));
  }
  CHECK(map.Find(kBase + 2) == nullptr);  // not 4-aligned, never set
  CHECK(map.Find(0x90000000u) == nullptr);
}

TEST_CASE("ConcurrentFunctionMap: tombstones do not grow the table when the same keys come back",
          "[runtime][function_map]") {
  // A module unloaded and loaded again at the same addresses (FM4's speech and media facades,
  // every event load) reuses its slots.
  ConcurrentFunctionMap map;
  for (uint32_t i = 0; i < 6800; ++i) map.Set(kBase + i * 4, &FnA);
  const size_t capacity = map.capacity();
  for (int load = 0; load < 50; ++load) {
    for (uint32_t i = 0; i < 6800; ++i) map.Erase(kBase + i * 4);
    for (uint32_t i = 0; i < 6800; ++i) map.Set(kBase + i * 4, &FnB);
  }
  CHECK(map.capacity() == capacity);
  CHECK(map.size() == 6800);
}

TEST_CASE("ConcurrentFunctionMap: readers during writes see the old or the new value, never another",
          "[runtime][function_map]") {
  // Stable keys always map to FnA. Churned keys are added (FnB), switched to FnC and erased by
  // the one writer, in waves of new addresses so the table grows several times while the
  // readers run. A reader may see a churned key as absent, FnB or FnC - never FnA, and a stable
  // key always as FnA.
  ConcurrentFunctionMap map;
  constexpr uint32_t kStable = 2000;
  for (uint32_t i = 0; i < kStable; ++i) map.Set(kBase + i * 4, &FnA);

  std::atomic<bool> stop{false};
  std::atomic<uint64_t> lookups{0};
  std::atomic<int> wrong{0};
  std::vector<std::thread> readers;
  const unsigned reader_count = std::max(2u, std::min(6u, std::thread::hardware_concurrency()));
  for (unsigned r = 0; r < reader_count; ++r) {
    readers.emplace_back([&, r] {
      uint32_t state = 0x9E3779B9u + r;
      uint64_t n = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        const uint32_t stable = kBase + (Next(state) % kStable) * 4;
        if (map.Find(stable) != &FnA) wrong.fetch_add(1);
        const uint32_t churned = 0x84000000u + (Next(state) % 200000) * 4;
        ::PPCFunc* got = map.Find(churned);
        if (got != nullptr && got != &FnB && got != &FnC) wrong.fetch_add(1);
        n += 2;
      }
      lookups.fetch_add(n);
    });
  }

  size_t peak_capacity = 0;
  for (uint32_t wave = 0; wave < 20; ++wave) {
    const uint32_t first = 0x84000000u + wave * 10000 * 4;
    for (uint32_t i = 0; i < 10000; ++i) map.Set(first + i * 4, &FnB);
    for (uint32_t i = 0; i < 10000; i += 2) map.Set(first + i * 4, &FnC);
    peak_capacity = std::max(peak_capacity, map.capacity());
    for (uint32_t i = 0; i < 10000; ++i) map.Erase(first + i * 4);
  }
  stop = true;
  for (auto& t : readers) t.join();

  CHECK(wrong.load() == 0);
  CHECK(lookups.load() > 0);
  CHECK(map.size() == kStable);
  CHECK(peak_capacity > 1024);  // the table was replaced while the readers ran
  for (uint32_t i = 0; i < kStable; ++i) REQUIRE(map.Find(kBase + i * 4) == &FnA);
}
