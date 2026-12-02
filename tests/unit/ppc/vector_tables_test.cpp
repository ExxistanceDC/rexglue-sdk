/**
 * @file        tests/unit/ppc/vector_tables_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include <rex/ppc/intrinsics.h>

namespace {

bool IsAligned16(const void* address) {
  return (reinterpret_cast<std::uintptr_t>(address) & 15) == 0;
}

// Expected byte of each table at row r (the address's low 4 bits), column c.
uint8_t MaskL(int r, int c) {
  return c < r ? 0xFF : static_cast<uint8_t>(0x0F - (c - r));
}
uint8_t MaskR(int r, int c) {
  return c < r ? static_cast<uint8_t>(r - 1 - c) : 0xFF;
}
uint8_t ShiftL(int r, int c) {
  return static_cast<uint8_t>(0x0F + r - c);
}
uint8_t ShiftR(int r, int c) {
  return static_cast<uint8_t>(0x1F - r - c);
}

// Reads every row as the generated code does (an aligned 16-byte load) and checks its bytes.
void CheckRows(const uint8_t* table, uint8_t (*expected)(int, int)) {
  for (int r = 0; r < 16; ++r) {
    alignas(16) uint8_t row[16];
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(row),
                         simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(&table[r * 16])));
    for (int c = 0; c < 16; ++c) {
      CHECK(row[c] == expected(r, c));
    }
  }
}

}  // namespace

TEST_CASE("The vector mask and shift tables are 16 byte aligned", "[ppc][simd]") {
  CHECK(IsAligned16(rex::ppc::VectorMaskL));
  CHECK(IsAligned16(rex::ppc::VectorMaskR));
  CHECK(IsAligned16(rex::ppc::VectorShiftTableL));
  CHECK(IsAligned16(rex::ppc::VectorShiftTableR));
  // The global aliases the generated code names.
  CHECK(IsAligned16(VectorMaskL));
  CHECK(IsAligned16(VectorShiftTableR));
}

TEST_CASE("Aligned loads of every vector table row give the lvlx / lvrx / lvsl / lvsr bytes",
          "[ppc][simd]") {
  CheckRows(rex::ppc::VectorMaskL, MaskL);
  CheckRows(rex::ppc::VectorMaskR, MaskR);
  CheckRows(rex::ppc::VectorShiftTableL, ShiftL);
  CheckRows(rex::ppc::VectorShiftTableR, ShiftR);
}
