/**
 * @file        tests/unit/audio/xma_loop_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include <rex/audio/xma/context.h>

using rex::audio::XMA_CONTEXT_DATA;
using rex::audio::XmaContext;

TEST_CASE("An XMA loop end inside the packet header is no loop end", "[audio][xma]") {
  const std::array<uint8_t, sizeof(XMA_CONTEXT_DATA)> zeros{};
  XMA_CONTEXT_DATA data(zeros.data());
  data.loop_count = 255;
  data.loop_start = 0;
  data.loop_end = 0;
  // The first frame of an input buffer: the read offset just past the packet header.
  data.input_buffer_read_offset = XmaContext::kBitsPerPacketHeader;
  CHECK_FALSE(XmaContext::IsAtLoopEnd(data));

  data.loop_end = XmaContext::kBitsPerPacketHeader - 1;
  CHECK_FALSE(XmaContext::IsAtLoopEnd(data));

  data.loop_end = XmaContext::kBitsPerPacketHeader;
  CHECK(XmaContext::IsAtLoopEnd(data));

  data.loop_count = 0;
  CHECK_FALSE(XmaContext::IsAtLoopEnd(data));
}

TEST_CASE("An XMA loop end is reached only at its own read offset", "[audio][xma]") {
  const std::array<uint8_t, sizeof(XMA_CONTEXT_DATA)> zeros{};
  XMA_CONTEXT_DATA data(zeros.data());
  data.loop_count = 3;
  data.loop_start = XmaContext::kBitsPerPacketHeader;
  data.loop_end = XmaContext::kBitsPerPacket + 1000;
  data.input_buffer_read_offset = XmaContext::kBitsPerPacketHeader;
  CHECK_FALSE(XmaContext::IsAtLoopEnd(data));
  data.input_buffer_read_offset = XmaContext::kBitsPerPacket + 1000;
  CHECK(XmaContext::IsAtLoopEnd(data));
}
