/**
 * @file        tests/unit/kernel/xekeys_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

// The exports as the generated code calls them: arguments in r3..r5, the result in r3.
REX_EXTERN(__imp__XeKeysConsolePrivateKeySign);
REX_EXTERN(__imp__XeKeysConsoleSignatureVerification);

namespace {

constexpr uint32_t kCertificateSize = 0x1A8;
constexpr uint32_t kHash = 0x1000;
constexpr uint32_t kCertificate = 0x2000;

// Guest memory for the calls; guest addresses below 0xE0000000 are base + address.
alignas(64) uint8_t g_guest[0x4000] = {};

uint32_t Load32(uint32_t address) {
  uint32_t value;
  std::memcpy(&value, g_guest + address, 4);
  return __builtin_bswap32(value);
}

uint64_t Call(PPCFunc* func, uint32_t r3, uint32_t r4, uint32_t r5 = 0) {
  PPCContext ctx{};
  ctx.r1.u32 = 0x3F00;
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  ctx.r5.u64 = r5;
  func(ctx, g_guest);
  return ctx.r3.u64;
}

}  // namespace

TEST_CASE("xekeys: the console sign export fills a certificate", "[kernel][crypt]") {
  std::memset(g_guest + kCertificate, 0xCD, kCertificateSize + 4);
  CHECK(Call(__imp__XeKeysConsolePrivateKeySign, kHash, kCertificate) == 1);
  CHECK(Load32(kCertificate) == 0x00009301);
  CHECK(Load32(kCertificate + 4) == 0x64E60700);
  CHECK(Load32(kCertificate + 0x18) == 2);
  CHECK(Load32(kCertificate + 0x1C) == 0x02000005);
  CHECK(Load32(kCertificate + 0x20) == 0x01010202);
  CHECK(Load32(kCertificate + 0x24) == 0);
  CHECK(Load32(kCertificate + 0x1A4) == 0);
  // Nothing past the certificate is written (the signature that follows it in the caller's
  // XE_CONSOLE_SIGNATURE keeps its bytes).
  CHECK(Load32(kCertificate + kCertificateSize) == 0xCDCDCDCD);
}

TEST_CASE("xekeys: the console sign export returns 0 for a null pointer", "[kernel][crypt]") {
  CHECK(Call(__imp__XeKeysConsolePrivateKeySign, kHash, 0) == 0);
  CHECK(Call(__imp__XeKeysConsolePrivateKeySign, 0, kCertificate) == 0);
}

TEST_CASE("xekeys: the console signature verification export accepts a signature",
          "[kernel][crypt]") {
  CHECK(Call(__imp__XeKeysConsoleSignatureVerification, kHash, kCertificate, kCertificate) == 1);
}
