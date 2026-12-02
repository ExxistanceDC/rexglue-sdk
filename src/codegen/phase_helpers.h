/**
 * @file        codegen/phase_helpers.h
 * @brief       Shared helpers for analysis phase files
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <unordered_set>

#include <rex/codegen/codegen_context.h>
#include <rex/memory/utils.h>

#include "ppc/instruction.h"

namespace rex::codegen {

/// True if the word before `addr` ends whatever precedes it (blr, bctr, unconditional b, or zero
/// padding), so `addr` can begin a function rather than sit in the middle of one.
inline bool startsAfterTerminator(const BinaryView& binary, uint32_t addr) {
  const uint8_t* prev = binary.translate(addr - 4);
  if (!prev)
    return true;
  uint32_t raw = rex::memory::load_and_swap<uint32_t>(prev);
  if (raw == 0)
    return true;
  auto insn = ppc::decode_instruction(addr - 4, raw);
  if (insn.is_call() || insn.is_conditional())
    return false;
  return insn.is_return() || insn.is_indirect_branch() || insn.opcode == ppc::Opcode::b;
}

/// Build set of non-helper function entry points for boundary detection.
/// @param graph The function graph to scan
/// @param excludeGapFill If true, also exclude GAP_FILL authority functions
inline std::unordered_set<uint32_t> buildKnownFunctions(const FunctionGraph& graph,
                                                        bool excludeGapFill = false) {
  std::unordered_set<uint32_t> result;
  for (const auto& [addr, node] : graph.functions()) {
    auto auth = node->authority();
    if (auth == FunctionAuthority::HELPER)
      continue;
    if (excludeGapFill && auth == FunctionAuthority::GAP_FILL)
      continue;
    result.insert(addr);
  }
  return result;
}

/// Discover blocks for all pending functions.
size_t discoverPendingFunctions(CodegenContext& ctx,
                                const std::unordered_set<uint32_t>& knownFunctions);

}  // namespace rex::codegen
