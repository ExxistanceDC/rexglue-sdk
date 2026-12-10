/**
 * @file        system/concurrent_function_map.h
 * @brief       Guest address -> host function map read without a lock
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include <rex/ppc/func.h>

namespace rex::runtime {

/**
 * The function dispatcher's lookup (FM4ever). Any number of threads call Find at any
 * time without a lock; writes (Set, Erase) come from one thread at a time, which the caller
 * guarantees (FunctionDispatcher holds its dispatch mutex). A module's register or unregister,
 * thousands of writes under that mutex, therefore no longer holds up a guest callback that only
 * looks up its function - the audio worker's runs every 5.33 ms.
 *
 * Open addressing with linear probing. A slot's key, once written, never changes while its table
 * is in use; an erase leaves the key with a null value (a tombstone), so no probe chain is cut.
 * Keys are published after their value (release / acquire). When keys and tombstones reach half a
 * table, the live entries are copied into a new table (never smaller, with room for four times
 * them), which one atomic store makes current. Old tables are kept until the map is destroyed, so
 * a reader still walking one never touches freed memory. A slot is 16 bytes: Forza Motorsport 4
 * (about 60,000 functions with its modules) ends with 256K slots (4 MB) and 1.4 MB of old tables.
 * Re-registering a module reuses its own tombstones, so loads that unload and reload the same
 * modules add none.
 *
 * A reader on a table being replaced sees that table's last state, which was the map's state at
 * the moment of the replacement: within the reader's own call, so a lookup returns either the
 * value before or the value after any write it overlaps, never anything else.
 *
 * Address 0 is the empty-slot mark: it is never stored and never found.
 */
class ConcurrentFunctionMap {
 public:
  ConcurrentFunctionMap();
  ~ConcurrentFunctionMap();
  ConcurrentFunctionMap(const ConcurrentFunctionMap&) = delete;
  ConcurrentFunctionMap& operator=(const ConcurrentFunctionMap&) = delete;

  // Any thread, no lock. nullptr when the address has no function.
  ::PPCFunc* Find(uint32_t guest_address) const;

  // Writer only. Adds or replaces; a null function erases.
  void Set(uint32_t guest_address, ::PPCFunc* func);
  // Writer only.
  void Erase(uint32_t guest_address) { Set(guest_address, nullptr); }

  // Writer only: addresses with a function, and the current table's slots (for tests).
  size_t size() const { return live_; }
  size_t capacity() const;

 private:
  struct Slot {
    std::atomic<uint32_t> key{0};
    std::atomic<::PPCFunc*> value{nullptr};
  };
  struct Table {
    explicit Table(uint32_t bits);
    uint32_t bits;
    size_t mask;
    std::unique_ptr<Slot[]> slots;
  };

  static size_t Home(uint32_t guest_address, uint32_t bits);
  void Grow();

  std::atomic<Table*> current_;
  // Every table made, the current one last; freed with the map.
  std::vector<std::unique_ptr<Table>> tables_;
  size_t used_ = 0;  // keys in the current table, tombstones included
  size_t live_ = 0;  // keys with a function
};

}  // namespace rex::runtime
