/**
 * @file        tests/unit/kernel/xnet_random_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

// The export as the generated code calls it: (caller, buffer, length) in r3..r5, the result in r3.
REX_EXTERN(__imp__NetDll_XNetRandom);

namespace {

constexpr uint32_t kBuffer = 0x1001;  // odd on purpose: titles pass unaligned buffers
constexpr uint8_t kFill = 0xBB;       // the old constant fill, and the guard past the end

// Guest memory for the calls; guest addresses below 0xE0000000 are base + address.
alignas(64) uint8_t g_guest[0x4000] = {};

uint64_t Call(uint32_t buffer, uint32_t length) {
  PPCContext ctx{};
  ctx.r1.u32 = 0x3F00;
  ctx.r3.u64 = 1;
  ctx.r4.u64 = buffer;
  ctx.r5.u64 = length;
  __imp__NetDll_XNetRandom(ctx, g_guest);
  return ctx.r3.u64;
}

}  // namespace

TEST_CASE("XNetRandom: two calls give different bytes", "[kernel][xam]") {
  constexpr uint32_t kLength = 16;
  uint8_t first[kLength];
  std::memset(g_guest + kBuffer, kFill, kLength);
  CHECK(Call(kBuffer, kLength) == 0);
  std::memcpy(first, g_guest + kBuffer, kLength);
  std::memset(g_guest + kBuffer, kFill, kLength);
  CHECK(Call(kBuffer, kLength) == 0);
  CHECK(std::memcmp(first, g_guest + kBuffer, kLength) != 0);
  // Not the old constant fill either.
  uint8_t constant[kLength];
  std::memset(constant, kFill, kLength);
  CHECK(std::memcmp(first, constant, kLength) != 0);
}

TEST_CASE("XNetRandom: every byte is written, nothing past the end", "[kernel][xam]") {
  // Lengths around the 4-byte step, the tail included. Over 16 calls a written byte keeps the
  // fill value every time with odds of 256^-16; a byte never written always does.
  for (uint32_t length : {1u, 2u, 3u, 4u, 5u, 7u, 16u, 17u, 31u, 64u}) {
    CAPTURE(length);
    bool changed[64] = {};
    for (int call = 0; call < 16; ++call) {
      std::memset(g_guest + kBuffer, kFill, length + 8);
      REQUIRE(Call(kBuffer, length) == 0);
      for (uint32_t i = 0; i < length; ++i) {
        changed[i] = changed[i] || g_guest[kBuffer + i] != kFill;
      }
      for (uint32_t i = length; i < length + 8; ++i) {
        REQUIRE(g_guest[kBuffer + i] == kFill);
      }
    }
    for (uint32_t i = 0; i < length; ++i) {
      CAPTURE(i);
      CHECK(changed[i]);
    }
  }
}

TEST_CASE("XNetRandom: an empty or null request writes nothing", "[kernel][xam]") {
  std::memset(g_guest, kFill, 0x2000);
  CHECK(Call(kBuffer, 0) == 0);
  CHECK(Call(0, 16) == 0);
  for (uint32_t i = 0; i < 0x2000; ++i) {
    REQUIRE(g_guest[i] == kFill);
  }
}
