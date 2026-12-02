/**
 * @file        codegen/phase_merge.cpp
 * @brief       Merge phase: resolve jumps and seal functions
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "codegen_flags.h"

#include <rex/codegen/phases.h>

#include <rex/logging.h>

#include "codegen_logging.h"
#include "phase_helpers.h"
#include "ppc/instruction.h"
#include <rex/memory/utils.h>

#include <algorithm>

using rex::codegen::ppc::decode_instruction;
using rex::codegen::ppc::Opcode;
using rex::memory::load_and_swap;

namespace rex::codegen {

namespace {

// True if the word before `addr` ends whatever precedes it (blr, bctr, unconditional b, or zero
// padding), so `addr` can begin a function rather than sit in the middle of one.
bool startsAfterTerminator(const BinaryView& binary, uint32_t addr) {
  const uint8_t* prev = binary.translate(addr - 4);
  if (!prev)
    return true;
  uint32_t raw = load_and_swap<uint32_t>(prev);
  if (raw == 0)
    return true;
  auto insn = decode_instruction(addr - 4, raw);
  if (insn.is_call() || insn.is_conditional())
    return false;
  return insn.is_return() || insn.is_indirect_branch() || insn.opcode == Opcode::b;
}

// Frameless leaf functions (this-adjusting thunks, accessor stubs) have no .pdata entry, and when
// they are only ever reached by tail branches nothing registers them, leaving the branch
// unresolved. Promote unconditional tail-branch targets that land in unowned code right after a
// terminator to function entries. Targets in the middle of other code are left alone: those point
// at a missing function start and need a [functions] entry.
size_t promoteTailBranchTargets(CodegenContext& ctx) {
  auto& graph = ctx.graph;
  auto& binary = ctx.binary();
  const auto& regions = ctx.scan.codeRegions;

  std::vector<uint32_t> targets;
  for (const auto* node : graph.getPendingFunctions()) {
    for (const auto& jump : node->unresolvedJumps()) {
      uint32_t t = jump.target;
      if (jump.isCall || jump.isConditional || (t & 3))
        continue;
      if (graph.isEntryPoint(t) || graph.isImport(t) || binary.isInImportExportRange(t))
        continue;
      if (graph.getFunctionContaining(t))
        continue;
      bool inCode = std::any_of(regions.begin(), regions.end(),
                                [t](const CodeRegion& r) { return r.contains(t); });
      if (!inCode || !startsAfterTerminator(binary, t))
        continue;
      targets.push_back(t);
    }
  }
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  for (uint32_t t : targets) {
    graph.addFunction(t, 4, FunctionAuthority::DISCOVERED, true);
    REXCODEGEN_DEBUG("Analyze: promoted tail-branch target 0x{:08X} to a function", t);
  }
  return targets.size();
}

//=============================================================================
// Merge to resolve jumps then seal functions
//=============================================================================
void mergeAndSeal(CodegenContext& ctx) {
  REXCODEGEN_TRACE("Analyze: resolving jumps and sealing functions...");

  auto& graph = ctx.graph;
  auto& binary = ctx.binary();

  graph.setMemoryReader([&binary](uint32_t addr) -> std::optional<uint32_t> {
    auto* section = binary.findSection(addr);
    if (!section || !section->data) {
      return std::nullopt;
    }
    uint32_t offset = addr - section->baseAddress;
    if (offset + 4 > section->size) {
      return std::nullopt;
    }
    return load_and_swap<uint32_t>(section->data + offset);
  });

  size_t iteration = 0;
  size_t totalResolved = 0;
  size_t totalPromoted = 0;
  const size_t maxResolveIterations = REXCVAR_GET(max_resolve_iterations);

  while (iteration < maxResolveIterations) {
    iteration++;
    size_t changesThisIteration = 0;

    std::vector<uint32_t> pendingAddrs;
    for (const auto* node : graph.getPendingFunctions()) {
      pendingAddrs.push_back(node->base());
    }

    for (uint32_t funcAddr : pendingAddrs) {
      size_t resolved = graph.tryResolveFunction(funcAddr);
      changesThisIteration += resolved;
      totalResolved += resolved;
    }

    if (changesThisIteration == 0) {
      // Nothing left to resolve against known entries: register tail-branch targets as new
      // functions, discover them, and resolve again. Each promotion can expose further stubs.
      size_t promoted = promoteTailBranchTargets(ctx);
      if (promoted == 0)
        break;
      totalPromoted += promoted;
      discoverPendingFunctions(ctx, buildKnownFunctions(graph));
    }
  }
  if (totalPromoted > 0) {
    REXCODEGEN_DEBUG("Analyze: promoted {} tail-branch targets to functions", totalPromoted);
  }

  size_t sharedRegs = graph.markFuncletRegisterSharing();
  if (sharedRegs > 0) {
    REXCODEGEN_DEBUG("Analyze: {} functions share registers with an SEH funclet", sharedRegs);
  }

  size_t totalSealed = graph.sealAllReady();
  size_t stillPending = graph.pendingCount();

  REXCODEGEN_TRACE("Analyze: {} iterations, resolved={}, sealed={}/{}", iteration, totalResolved,
                   totalSealed, graph.functionCount());

  if (stillPending > 0) {
    REXCODEGEN_DEBUG("Analyze: {} functions still PENDING with unresolved jumps", stillPending);
  }
}

}  // anonymous namespace

namespace phases {

VoidResult Merge(CodegenContext& ctx, ProgressReporter* reporter) {
  (void)reporter;
  mergeAndSeal(ctx);
  return Ok();
}

}  // namespace phases

}  // namespace rex::codegen
