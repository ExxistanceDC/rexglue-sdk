/**
 * @file        tests/unit/kernel/tool_runtime.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// A runtime set up in tool mode for the kernel_sync_tests executable (one per process, shared by
// its files), and a caller of exports with its own context, usable from any thread.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace rex::test {

// Stops the process: Catch2's assertions are for the test's own thread, and these checks run on
// worker threads too.
inline void Expect(bool condition) {
  if (!condition) {
    std::abort();
  }
}

// One runtime for the process (its kernel state is a process-wide singleton), never torn down:
// its subsystems log while shutting down, which is unsafe during static destruction.
inline rex::Runtime& ToolRuntime() {
  static std::filesystem::path root = [] {
    auto path = std::filesystem::temp_directory_path() /
                ("rexglue_kernel_sync_" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
    return path;
  }();
  static rex::Runtime* runtime = [] {
    rex::InitLogging();
    auto* r = new rex::Runtime(root);
    rex::RuntimeConfig config;
    config.tool_mode = true;
    return r->Setup(std::move(config)) == X_STATUS_SUCCESS ? r : nullptr;
  }();
  Expect(runtime != nullptr);
  return *runtime;
}

// Calls exports with its own context and guest allocations. One per thread.
class Caller {
 public:
  Caller() : memory_(ToolRuntime().memory()) {
    stack_ = memory_->SystemHeapAlloc(0x1000);
    Expect(stack_ != 0);
  }
  ~Caller() {
    for (uint32_t address : allocations_) memory_->SystemHeapFree(address);
    memory_->SystemHeapFree(stack_);
  }
  Caller(const Caller&) = delete;
  Caller& operator=(const Caller&) = delete;

  // Zeroed guest memory, freed with the caller.
  uint32_t Alloc(uint32_t size) {
    const uint32_t address = memory_->SystemHeapAlloc(size);
    Expect(address != 0);
    std::memset(memory_->TranslateVirtual(address), 0, size);
    allocations_.push_back(address);
    return address;
  }
  void Store32(uint32_t address, uint32_t value) {
    const uint32_t swapped = __builtin_bswap32(value);
    std::memcpy(memory_->TranslateVirtual(address), &swapped, 4);
  }
  uint32_t Load32(uint32_t address) {
    uint32_t value;
    std::memcpy(&value, memory_->TranslateVirtual(address), 4);
    return __builtin_bswap32(value);
  }
  // A 64-bit value (an NT time or interval), big-endian.
  uint32_t AllocQuad(int64_t value) {
    const uint32_t address = Alloc(8);
    const uint64_t swapped = __builtin_bswap64(static_cast<uint64_t>(value));
    std::memcpy(memory_->TranslateVirtual(address), &swapped, 8);
    return address;
  }
  void* Host(uint32_t address) { return memory_->TranslateVirtual(address); }

  uint32_t Kernel(PPCFunc* function, std::initializer_list<uint64_t> args) {
    PPCContext ctx{};
    ctx.r1.u32 = stack_ + 0x1000 - 0x100;
    PPCRegister* const registers[] = {&ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6,
                                      &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10};
    size_t i = 0;
    for (uint64_t value : args) {
      Expect(i < 8);
      registers[i++]->u64 = value;
    }
    function(ctx, memory_->virtual_membase());
    return ctx.r3.u32;
  }

 private:
  rex::memory::Memory* memory_;
  uint32_t stack_ = 0;
  std::vector<uint32_t> allocations_;
};

}  // namespace rex::test
