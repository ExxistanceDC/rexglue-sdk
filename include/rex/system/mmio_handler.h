/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2014 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <memory>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/platform.h>
#include <rex/thread/mutex.h>

namespace rex::arch {
class Exception;
class HostThreadContext;
}  // namespace rex::arch

namespace rex::runtime {

typedef uint32_t (*MMIOReadCallback)(void* ppc_context, void* callback_context, uint32_t addr);
typedef void (*MMIOWriteCallback)(void* ppc_context, void* callback_context, uint32_t addr,
                                  uint32_t value);

// Development counters of the access faults on watched pages (the write watches of the GPU's
// shared memory and the texture cache, handled under the global critical region). Off unless
// EnableWriteFaultStats is called; then on for the rest of the process. Kept per host thread and
// faulting instruction.
struct WriteFaultStats {
  uint32_t thread = 0;  // host thread (system id)
  bool is_write = true;
  const void* pc = nullptr;  // the faulting instruction
  // The guest code it was for: `pc` when that is guest code, else (Windows) the innermost return
  // address on the thread's stack inside guest code - a guest copy done by host code; null: none.
  const void* guest_frame = nullptr;
  // (Windows) the next guest code return address on the stack beyond guest_frame: the guest
  // function that called the writer (a copy routine's caller); null: none.
  const void* caller = nullptr;
  uint64_t count = 0, total_ns = 0, max_ns = 0;  // time in the handler
  uint64_t host_queries = 0;  // faults that asked the host for the page's protection
  uint64_t host_query_ns = 0;  // time in those queries (under the global critical region)
  uint64_t cleared = 0;       // faults whose watch another thread had cleared meanwhile
  // Faults the memory system's records answered "still protected" (in WatchQueryMode::kRecords the
  // host is then not asked).
  uint64_t records_protected = 0;
  // WatchQueryMode::kVerify: faults the records called still protected that the host called
  // accessible (the records would have sent a cleared watch to the access violation callback).
  uint64_t query_mismatches = 0;
};
// `guest_code`: the address ranges [first, end) of the recompiled guest code's modules.
void EnableWriteFaultStats(std::vector<std::pair<uintptr_t, uintptr_t>> guest_code);
// The ranges again, once more modules are loaded (a few times a process: each list is kept).
void SetWriteFaultGuestCode(std::vector<std::pair<uintptr_t, uintptr_t>> guest_code);
bool WriteFaultStatsEnabled();
// The counters since the previous call (or since they were switched on); they start again.
std::vector<WriteFaultStats> TakeWriteFaultStats();

// How a fault on a watched page checks, under the global critical region, that the watch it hit is
// still there (another thread may have cleared it between the fault and the lock):
//   kRecords  the memory system's records first (MMIOHandler::SetWatchQuery: the write and read
//             watches of the guest physical views); the host's query only where they say the watch
//             is gone or do not know the page. The default, on every platform.
//   kHost     the host's query on every fault (VirtualQuery, mach_vm_region, /proc/self/maps), as
//             Windows and macOS did before; for comparisons.
//   kVerify   both on every fault, the host's answer decides (as kHost); a fault the records call
//             still protected and the host accessible is counted (WriteFaultStats::query_mismatches).
// Any thread, any time; read once per fault.
enum class WatchQueryMode : uint8_t { kRecords, kHost, kVerify };
void SetWatchQueryMode(WatchQueryMode mode);
WatchQueryMode GetWatchQueryMode();

struct MMIORange {
  uint32_t address;
  uint32_t mask;
  uint32_t size;
  void* callback_context;
  MMIOReadCallback read;
  MMIOWriteCallback write;
};

// NOTE: only one can exist at a time!
class MMIOHandler {
 public:
  virtual ~MMIOHandler();

  typedef uint32_t (*HostToGuestVirtual)(const void* context, const void* host_address);
  typedef bool (*AccessViolationCallback)(
      rex::thread::GlobalLock global_lock_locked_once, void* context,
      void* host_address, bool is_write);

  // access_violation_callback is called with global_critical_region locked once
  // on the thread, so if multiple threads trigger an access violation in the
  // same page, the callback will be called only once.
  static std::unique_ptr<MMIOHandler> Install(uint8_t* virtual_membase, uint8_t* physical_membase,
                                              uint8_t* membase_end,
                                              HostToGuestVirtual host_to_guest_virtual,
                                              const void* host_to_guest_virtual_context,
                                              AccessViolationCallback access_violation_callback,
                                              void* access_violation_callback_context);
  static MMIOHandler* global_handler();

  // Whether the page at host_address still has the protection that makes this access fault, as the
  // memory system's own records say (false: not known there). A fault's race check asks this first
  // (WatchQueryMode): the host's own query is slow on Linux (QueryProtect reads /proc/self/maps) and
  // a system call elsewhere, both made while holding the global critical region.
  typedef bool (*WatchQuery)(void* context, void* host_address, bool is_write, bool* still_protected);
  void SetWatchQuery(WatchQuery query, void* context) {
    watch_query_ = query;
    watch_query_context_ = context;
  }

  bool RegisterRange(uint32_t virtual_address, uint32_t mask, uint32_t size, void* context,
                     MMIOReadCallback read_callback, MMIOWriteCallback write_callback);
  MMIORange* LookupRange(uint32_t virtual_address);

  bool CheckLoad(uint32_t virtual_address, uint32_t* out_value);
  bool CheckStore(uint32_t virtual_address, uint32_t value);

 protected:
  MMIOHandler(uint8_t* virtual_membase, uint8_t* physical_membase, uint8_t* membase_end,
              HostToGuestVirtual host_to_guest_virtual, const void* host_to_guest_virtual_context,
              AccessViolationCallback access_violation_callback,
              void* access_violation_callback_context);

  static bool ExceptionCallbackThunk(arch::Exception* ex, void* data);
  bool ExceptionCallback(arch::Exception* ex);

  uint8_t* virtual_membase_;
  uint8_t* physical_membase_;
  uint8_t* memory_end_;

  std::vector<MMIORange> mapped_ranges_;

  HostToGuestVirtual host_to_guest_virtual_;
  const void* host_to_guest_virtual_context_;

  AccessViolationCallback access_violation_callback_;
  void* access_violation_callback_context_;
  WatchQuery watch_query_ = nullptr;
  void* watch_query_context_ = nullptr;

  static MMIOHandler* global_handler_;

  rex::thread::global_critical_region global_critical_region_;

 private:
  struct DecodedLoadStore {
    // Matches the Xn/Wn register number for 0 reads and ignored writes in many
    // usage cases.
    static constexpr uint8_t kArm64RegZero = 31;

    // Matches the actual register number encoding for an SP base in AArch64
    // load and store instructions.
    static constexpr uint8_t kArm64MemBaseRegSp = kArm64RegZero;

    static constexpr uint8_t kArm64ValueRegX0 = 0;
    static constexpr uint8_t kArm64ValueRegZero = kArm64ValueRegX0 + kArm64RegZero;
    static constexpr uint8_t kArm64ValueRegV0 = 32;

    size_t length;
    // Inidicates this is a load (or conversely a store).
    bool is_load;
    // Indicates the memory must be swapped.
    bool byte_swap;
    // Source (for store) or target (for load) register.
    // For x86-64:
    // AX  CX  DX  BX  SP  BP  SI  DI   // REX.R=0
    // R8  R9  R10 R11 R12 R13 R14 R15  // REX.R=1
    // For AArch64:
    // - kArm64ValueRegX0 + [0...30]: Xn (Wn for 32 bits - upper 32 bits of Xn
    //   are zeroed on Wn write).
    // - kArm64ValueRegZero: Zero constant for register read, ignored register
    //   write (though memory must still be accessed - a MMIO load may have side
    //   effects even if the result is discarded).
    // - kArm64ValueRegV0 + [0...31]: Vn (Sn for 32 bits).
    uint8_t value_reg;
    // [base + (index * scale) + displacement]
    bool mem_has_base;
    // On AArch64, if mem_base_reg is kArm64MemBaseRegSp, the base register is
    // SP, not Xn.
    uint8_t mem_base_reg;
    // For AArch64 pre- and post-indexing. In case of a load, the base register
    // is written back after the loaded data is written to the register,
    // overwriting the value register if it's the same.
    bool mem_base_writeback;
    int32_t mem_base_writeback_offset;
    bool mem_has_index;
    uint8_t mem_index_reg;
    uint8_t mem_index_size;
    bool mem_index_sign_extend;
    uint8_t mem_scale;
    ptrdiff_t mem_displacement;
    bool is_constant;
    int32_t constant;
  };

  static bool TryDecodeLoadStore(const uint8_t* p, DecodedLoadStore& decoded_out);
};

}  // namespace rex::runtime
