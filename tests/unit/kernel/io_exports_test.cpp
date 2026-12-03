/**
 * @file        tests/unit/kernel/io_exports_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// The xboxkrnl file exports called as the generated code calls them (arguments in r3..r10, the
// result in r3), on a runtime set up in tool mode: guest memory, the object table and a VFS whose
// game: is a scratch folder.

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/util/object_table.h>
#include <rex/system/xfile.h>
#include <rex/system/xmemory.h>
#include <rex/system/xtypes.h>

REX_EXTERN(__imp__NtOpenFile);
REX_EXTERN(__imp__NtClose);
REX_EXTERN(__imp__NtCreateIoCompletion);
REX_EXTERN(__imp__NtSetIoCompletion);
REX_EXTERN(__imp__NtRemoveIoCompletion);

using rex::X_STATUS;

namespace {

constexpr uint32_t kShareRead = 0x1;
constexpr uint32_t kShareAll = 0x7;  // read, write, delete
constexpr uint32_t kSynchronousIoNonAlert = 0x20;
constexpr uint32_t kNonDirectoryFile = 0x40;
constexpr uint32_t kOpenForBackupIntent = 0x4000;
constexpr uint32_t kGenericReadSynchronize = 0x80100000;
constexpr uint32_t kDelete = 0x00010000;

// The scratch folder mounted as game:, removed at exit.
class ScratchRoot {
 public:
  ScratchRoot() {
    path_ = std::filesystem::temp_directory_path() /
            ("rexglue_io_exports_" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path_ / "folder");
    std::ofstream(path_ / "data.bin", std::ios::binary).put(0);
  }
  ~ScratchRoot() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// One runtime for the process (its kernel state is a process-wide singleton). It is never torn
// down: its subsystems log while shutting down, which is unsafe during static destruction.
rex::Runtime& TestRuntime() {
  static ScratchRoot root;
  static rex::Runtime* runtime = [] {
    rex::InitLogging();
    auto* r = new rex::Runtime(root.path());
    rex::RuntimeConfig config;
    config.tool_mode = true;
    return r->Setup(std::move(config)) == X_STATUS_SUCCESS ? r : nullptr;
  }();
  REQUIRE(runtime != nullptr);
  return *runtime;
}

class Caller {
 public:
  Caller() : memory_(TestRuntime().memory()) {
    stack_ = memory_->SystemHeapAlloc(0x1000);
    REQUIRE(stack_ != 0);
  }
  ~Caller() {
    for (uint32_t i = 0; i < count_; ++i) memory_->SystemHeapFree(allocations_[i]);
    memory_->SystemHeapFree(stack_);
  }

  uint32_t Alloc(uint32_t size) {
    REQUIRE(count_ < kMaxAllocations);
    const uint32_t address = memory_->SystemHeapAlloc(size);
    REQUIRE(address != 0);
    allocations_[count_++] = address;
    return address;
  }

  void Store32(uint32_t address, uint32_t value) {
    const uint32_t swapped = __builtin_bswap32(value);
    std::memcpy(memory_->TranslateVirtual(address), &swapped, 4);
  }
  void Store16(uint32_t address, uint16_t value) {
    const uint16_t swapped = __builtin_bswap16(value);
    std::memcpy(memory_->TranslateVirtual(address), &swapped, 2);
  }
  // A 64-bit value (an NT time or interval), big-endian.
  uint32_t AllocQuad(int64_t value) {
    const uint32_t address = Alloc(8);
    const uint64_t swapped = __builtin_bswap64(static_cast<uint64_t>(value));
    std::memcpy(memory_->TranslateVirtual(address), &swapped, 8);
    return address;
  }
  uint32_t Load32(uint32_t address) {
    uint32_t value;
    std::memcpy(&value, memory_->TranslateVirtual(address), 4);
    return __builtin_bswap32(value);
  }

  // An X_OBJECT_ATTRIBUTES naming `path` (an ANSI string, no root directory).
  uint32_t AllocAttributes(std::string_view path) {
    const uint32_t text = Alloc(static_cast<uint32_t>(path.size()) + 1);
    std::memcpy(memory_->TranslateVirtual(text), path.data(), path.size());
    const uint32_t name = Alloc(8);
    Store16(name, static_cast<uint16_t>(path.size()));
    Store16(name + 2, static_cast<uint16_t>(path.size() + 1));
    Store32(name + 4, text);
    const uint32_t attributes = Alloc(12);
    Store32(attributes + 4, name);
    return attributes;
  }

  uint32_t Kernel(PPCFunc* function, std::initializer_list<uint64_t> args) {
    PPCContext ctx{};
    ctx.r1.u32 = stack_ + 0x1000 - 0x100;
    PPCRegister* const registers[] = {&ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6,
                                      &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10};
    size_t i = 0;
    for (uint64_t value : args) {
      REQUIRE(i < 8);
      registers[i++]->u64 = value;
    }
    function(ctx, memory_->virtual_membase());
    return ctx.r3.u32;
  }

 private:
  static constexpr uint32_t kMaxAllocations = 32;
  rex::memory::Memory* memory_;
  uint32_t stack_ = 0;
  uint32_t allocations_[kMaxAllocations] = {};
  uint32_t count_ = 0;
};

}  // namespace

TEST_CASE("files: NtOpenFile takes the share access and then the open options",
          "[kernel][files]") {
  Caller c;
  const uint32_t handle_ptr = c.Alloc(4);
  const uint32_t status_block = c.Alloc(8);
  CHECK(c.Kernel(__imp__NtOpenFile, {handle_ptr, kGenericReadSynchronize,
                                     c.AllocAttributes("game:\\folder"), status_block, kShareRead,
                                     kNonDirectoryFile}) == X_STATUS_FILE_IS_A_DIRECTORY);
  REQUIRE(c.Kernel(__imp__NtOpenFile,
                   {handle_ptr, kGenericReadSynchronize, c.AllocAttributes("game:\\data.bin"),
                    status_block, kShareRead, kSynchronousIoNonAlert | kNonDirectoryFile}) == 0);
  const uint32_t handle = c.Load32(handle_ptr);
  // The open options' synchronous flag reaches the file (the share access has no such bit).
  auto file = rex::system::kernel_state()->object_table()->LookupObject<rex::system::XFile>(handle);
  REQUIRE(file);
  CHECK(file->is_synchronous());
  file.reset();
  CHECK(c.Kernel(__imp__NtClose, {handle}) == 0);
}

TEST_CASE("files: NtOpenFile as a title's DeleteFile opens refuses a folder", "[kernel][files]") {
  // DeleteFile opens with DELETE, every share bit and FILE_NON_DIRECTORY_FILE.
  Caller c;
  const uint32_t handle_ptr = c.Alloc(4);
  const uint32_t status_block = c.Alloc(8);
  CHECK(c.Kernel(__imp__NtOpenFile,
                 {handle_ptr, kDelete, c.AllocAttributes("game:\\folder"), status_block, kShareAll,
                  kNonDirectoryFile | kOpenForBackupIntent}) == X_STATUS_FILE_IS_A_DIRECTORY);
  REQUIRE(c.Kernel(__imp__NtOpenFile,
                   {handle_ptr, kDelete, c.AllocAttributes("game:\\data.bin"), status_block,
                    kShareAll, kNonDirectoryFile | kOpenForBackupIntent}) == 0);
  CHECK(c.Kernel(__imp__NtClose, {c.Load32(handle_ptr)}) == 0);
}

TEST_CASE("io completion: set remove and timeout", "[kernel][files]") {
  Caller c;
  const uint32_t port_ptr = c.Alloc(4);
  REQUIRE(c.Kernel(__imp__NtCreateIoCompletion, {port_ptr, 0, 0, 0}) == 0);
  const uint32_t port = c.Load32(port_ptr);
  const uint32_t key = c.Alloc(4);
  const uint32_t context = c.Alloc(4);
  const uint32_t status_block = c.Alloc(8);
  CHECK(c.Kernel(__imp__NtSetIoCompletion, {port, 11, 22, 0, 33}) == 0);
  CHECK(c.Kernel(__imp__NtRemoveIoCompletion,
                 {port, key, context, status_block, c.AllocQuad(-500000)}) == 0);
  CHECK(c.Load32(key) == 11);
  CHECK(c.Load32(context) == 22);
  CHECK(c.Load32(status_block + 4) == 33);
  // A relative timeout is negative and waits its whole length on an empty port.
  const auto start = std::chrono::steady_clock::now();
  CHECK(c.Kernel(__imp__NtRemoveIoCompletion,
                 {port, key, context, status_block, c.AllocQuad(-500000)}) == X_STATUS_TIMEOUT);
  CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(40));
  CHECK(c.Kernel(__imp__NtClose, {port}) == 0);
}
