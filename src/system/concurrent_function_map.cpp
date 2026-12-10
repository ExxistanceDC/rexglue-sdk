/**
 * @file        system/concurrent_function_map.cpp
 * @brief       Guest address -> host function map read without a lock
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/system/concurrent_function_map.h>

namespace rex::runtime {

namespace {
constexpr uint32_t kInitialBits = 10;  // 1,024 slots
}  // namespace

ConcurrentFunctionMap::Table::Table(uint32_t bits_in)
    : bits(bits_in), mask((size_t(1) << bits_in) - 1), slots(new Slot[size_t(1) << bits_in]) {}

ConcurrentFunctionMap::ConcurrentFunctionMap() {
  tables_.push_back(std::make_unique<Table>(kInitialBits));
  current_.store(tables_.back().get(), std::memory_order_release);
}

ConcurrentFunctionMap::~ConcurrentFunctionMap() = default;

size_t ConcurrentFunctionMap::Home(uint32_t guest_address, uint32_t bits) {
  // Fibonacci hashing: the top bits of the product. Function addresses are 4-byte aligned and
  // dense in a few ranges; the multiply spreads them over the whole table.
  return size_t((uint64_t(guest_address) * 0x9E3779B97F4A7C15ull) >> (64 - bits));
}

size_t ConcurrentFunctionMap::capacity() const {
  return current_.load(std::memory_order_relaxed)->mask + 1;
}

::PPCFunc* ConcurrentFunctionMap::Find(uint32_t guest_address) const {
  if (!guest_address) {
    return nullptr;
  }
  const Table* table = current_.load(std::memory_order_acquire);
  size_t i = Home(guest_address, table->bits);
  for (size_t probes = 0; probes <= table->mask; ++probes) {
    const Slot& slot = table->slots[i];
    const uint32_t key = slot.key.load(std::memory_order_acquire);
    if (key == guest_address) {
      return slot.value.load(std::memory_order_acquire);
    }
    if (!key) {
      return nullptr;
    }
    i = (i + 1) & table->mask;
  }
  return nullptr;
}

void ConcurrentFunctionMap::Set(uint32_t guest_address, ::PPCFunc* func) {
  if (!guest_address) {
    return;
  }
  Table* table = current_.load(std::memory_order_relaxed);
  size_t i = Home(guest_address, table->bits);
  for (;;) {
    Slot& slot = table->slots[i];
    const uint32_t key = slot.key.load(std::memory_order_relaxed);
    if (key == guest_address) {
      ::PPCFunc* old = slot.value.load(std::memory_order_relaxed);
      if (old && !func) {
        --live_;
      } else if (!old && func) {
        ++live_;
      }
      slot.value.store(func, std::memory_order_release);
      return;
    }
    if (!key) {
      break;
    }
    i = (i + 1) & table->mask;
  }
  if (!func) {
    return;  // erasing an address that has no entry
  }
  // A new key: at most half of the table in use, so every probe ends at an empty slot.
  if ((used_ + 1) * 2 > table->mask + 1) {
    Grow();
    table = current_.load(std::memory_order_relaxed);
    i = Home(guest_address, table->bits);
    while (table->slots[i].key.load(std::memory_order_relaxed)) {
      i = (i + 1) & table->mask;
    }
  }
  Slot& slot = table->slots[i];
  slot.value.store(func, std::memory_order_relaxed);
  // The key last: a reader that sees it sees the value.
  slot.key.store(guest_address, std::memory_order_release);
  ++used_;
  ++live_;
}

void ConcurrentFunctionMap::Grow() {
  const Table* old_table = current_.load(std::memory_order_relaxed);
  // Room for four times the live entries after the copy (tombstones are dropped); never smaller
  // than the table it replaces.
  uint32_t bits = old_table->bits;
  while ((size_t(1) << bits) < (live_ + 1) * 4) {
    ++bits;
  }
  auto table = std::make_unique<Table>(bits);
  for (size_t i = 0; i <= old_table->mask; ++i) {
    const Slot& from = old_table->slots[i];
    const uint32_t key = from.key.load(std::memory_order_relaxed);
    ::PPCFunc* value = from.value.load(std::memory_order_relaxed);
    if (!key || !value) {
      continue;
    }
    size_t j = Home(key, bits);
    while (table->slots[j].key.load(std::memory_order_relaxed)) {
      j = (j + 1) & table->mask;
    }
    table->slots[j].value.store(value, std::memory_order_relaxed);
    table->slots[j].key.store(key, std::memory_order_relaxed);
  }
  used_ = live_;
  tables_.push_back(std::move(table));
  // Publishes the copy: everything stored into it above happens-before a reader's acquire load.
  current_.store(tables_.back().get(), std::memory_order_release);
}

}  // namespace rex::runtime
