/**
 * @file        base_types.h
 * @brief       The fixed-width type aliases alone, with no C++ library: what the
 *              PPC context and the generated code need (rex/types.h has the rest)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rex {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

using i8 = int8_t;
using i16 = int16_t;
using i32 = int32_t;
using i64 = int64_t;

using f32 = float;
using f64 = double;

}  // namespace rex

using u8 = rex::u8;
using i8 = rex::i8;
using u16 = rex::u16;
using i16 = rex::i16;
using u32 = rex::u32;
using i32 = rex::i32;
using u64 = rex::u64;
using i64 = rex::i64;
using f32 = rex::f32;
using f64 = rex::f64;

// Memory copies in headers the freestanding generated code includes (no <cstring>).
#if defined(__clang__) || defined(__GNUC__)
#define REX_MEMCPY(dst, src, size) __builtin_memcpy((dst), (src), (size))
#define REX_MEMSET(dst, value, size) __builtin_memset((dst), (value), (size))
#else
#include <string.h>
#define REX_MEMCPY(dst, src, size) memcpy((dst), (src), (size))
#define REX_MEMSET(dst, value, size) memset((dst), (value), (size))
#endif
