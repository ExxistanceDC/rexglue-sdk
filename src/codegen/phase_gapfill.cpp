/**
 * @file        codegen/phase_gapfill.cpp
 * @brief       GapFill phase: find uncovered code regions and register them as functions
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "ppc/instruction.h"

#include <algorithm>
#include <unordered_set>
#include <vector>

#include <rex/codegen/phases.h>
#include "phase_helpers.h"

#include <rex/logging.h>

#include "codegen_logging.h"
#include <rex/memory/utils.h>

#include <ppc.h>

using rex::codegen::ppc::decode_instruction;
using rex::codegen::ppc::Opcode;
using rex::memory::load_and_swap;

namespace rex::codegen {

namespace {

//=============================================================================
// GapFill to register uncovered code regions
//=============================================================================

// What GapFill reads from the code itself, the same in every pass: decoded once per GapFill call
// instead of once per pass (the scan decoded every instruction twice per pass, and GapFill repeats
// until nothing new appears).
struct GapScanCache {
  // Per code region, in address order, each blr and each `b` with a target, up to the first
  // address that does not translate (where the old per-pass walk stopped).
  struct Terminator {
    uint32_t addr;
    bool isReturn;
    uint32_t target;  // the `b`'s target when !isReturn
  };
  std::vector<std::vector<Terminator>> terminators;
  // Targets of non-linking branches (b/bc) anywhere in code.
  std::unordered_set<uint32_t> jumpTargets;
};

GapScanCache buildGapScanCache(const std::vector<CodeRegion>& regions, const BinaryView& binary) {
  GapScanCache cache;
  cache.terminators.resize(regions.size());
  for (size_t r = 0; r < regions.size(); ++r) {
    const auto& region = regions[r];
    for (uint32_t addr = region.start; addr < region.end; addr += 4) {
      const uint8_t* data = binary.translate(addr);
      if (!data)
        break;
      auto insn = decode_instruction(addr, load_and_swap<uint32_t>(data));
      if (insn.is_return()) {
        cache.terminators[r].push_back({addr, true, 0});
      } else if (insn.opcode == Opcode::b && insn.branch_target.has_value()) {
        cache.terminators[r].push_back({addr, false, insn.branch_target.value()});
      }
      if (insn.branch_target.has_value() && !insn.is_call() &&
          (insn.opcode == Opcode::b || insn.is_conditional())) {
        cache.jumpTargets.insert(insn.branch_target.value());
      }
    }
  }
  return cache;
}

// Split a code region into function segments based on terminators (blr, tail calls).
std::vector<CodeRegion> splitRegionOnTerminators(
    const CodeRegion& region, const std::vector<GapScanCache::Terminator>& terminators,
    const std::unordered_set<uint32_t>& knownCallables) {
  std::vector<CodeRegion> segments;
  uint32_t segmentStart = region.start;

  for (const auto& t : terminators) {
    const uint32_t addr = t.addr;
    bool shouldSplit = false;
    const char* reason = nullptr;

    // Check for terminators
    if (t.isReturn) {
      shouldSplit = true;
      reason = "blr";
    } else {
      uint32_t target = t.target;
      // Don't split on tail recursion (branch to own segment start)
      if (target != segmentStart && knownCallables.contains(target)) {
        shouldSplit = true;
        reason = "tail call";
      }
    }

    if (shouldSplit) {
      uint32_t segmentEnd = addr + 4;
      if (segmentEnd > segmentStart) {
        segments.push_back({segmentStart, segmentEnd});
        REXCODEGEN_TRACE("GapFill: split segment 0x{:08X}-0x{:08X} ({} at 0x{:08X})", segmentStart,
                         segmentEnd, reason, addr);
      }
      segmentStart = segmentEnd;
    }
  }

  // Handle remaining code after last terminator
  if (segmentStart < region.end) {
    segments.push_back({segmentStart, region.end});
  }

  return segments;
}

// Check if address looks like exception handler data (handler ptr + rdata ptr)
bool looksLikeExceptionData(const BinaryView& binary, const FunctionGraph& graph, uint32_t addr) {
  const uint8_t* data = binary.translate(addr);
  if (!data)
    return false;

  // Exception handler data pattern:
  // [addr+0]: pointer to __C_specific_handler (entry point)
  // [addr+4]: pointer to scope table in .rdata
  uint32_t firstDword = load_and_swap<uint32_t>(data);
  uint32_t secondDword = load_and_swap<uint32_t>(data + 4);

  // Check if first dword is a known entry point (like __C_specific_handler)
  if (!graph.isEntryPoint(firstDword)) {
    return false;
  }

  // Check if second dword points to .rdata section
  auto* rdataSection = binary.findSectionByName(".rdata");
  if (!rdataSection)
    return false;

  uint32_t rdataStart = rdataSection->baseAddress;
  uint32_t rdataEnd = rdataStart + rdataSection->size;

  if (secondDword >= rdataStart && secondDword < rdataEnd) {
    REXCODEGEN_TRACE(
        "GapFill: 0x{:08X} looks like exception data (handler=0x{:08X}, scope=0x{:08X}), skipping",
        addr, firstDword, secondDword);
    return true;
  }

  return false;
}

size_t gapFillCodeRegions(CodegenContext& ctx, const GapScanCache& cache) {
  REXCODEGEN_TRACE("Analyze: checking for uncovered code regions...");

  auto& graph = ctx.graph;
  auto& binary = ctx.binary();
  auto& scan = ctx.scan;

  // Build set of known callables for tail call detection
  std::unordered_set<uint32_t> knownCallables;
  for (const auto& [addr, node] : graph.functions()) {
    knownCallables.insert(addr);
  }

  // Targets of non-linking branches (b/bc) anywhere in code. Such an address is a label inside
  // some function (often right after an unconditional `b`), never a function a pointer reaches.
  const auto& jumpTargets = cache.jumpTargets;

  // Jump tables stored inline in code (right after the bctr) are data owned by their function
  // even though no block covers them. Collect those whose 32-bit entries match the recovered
  // targets so the gap walk below never mistakes a table for an unowned function.
  std::unordered_set<uint32_t> inlineTableWords;
  for (const auto& [addr, node] : graph.functions()) {
    for (const auto& jt : node->jumpTables()) {
      bool matches = !jt.targets.empty();
      for (size_t i = 0; matches && i < jt.targets.size(); ++i) {
        const uint8_t* entry = binary.translate(jt.tableAddress + static_cast<uint32_t>(i) * 4);
        matches = entry && load_and_swap<uint32_t>(entry) == jt.targets[i];
      }
      if (!matches)
        continue;
      for (size_t i = 0; i < jt.targets.size(); ++i) {
        inlineTableWords.insert(jt.tableAddress + static_cast<uint32_t>(i) * 4);
      }
    }
  }
  auto owned = [&](uint32_t a) {
    return graph.isEntryPoint(a) || graph.getFunctionContaining(a) != nullptr ||
           inlineTableWords.contains(a);
  };

  size_t gapsFound = 0;
  size_t segmentsCreated = 0;

  for (size_t r = 0; r < scan.codeRegions.size(); ++r) {
    const auto& region = scan.codeRegions[r];
    // Split region on terminators (blr, tail calls), then check each segment
    auto segments = splitRegionOnTerminators(region, cache.terminators[r], knownCallables);

    for (const auto& segment : segments) {
      // Start at the first address no function owns. A segment that begins inside an existing
      // function can still end in unowned code after that function's last block: a frameless
      // leaf with no .pdata that is only reached through a function pointer. Skipping the whole
      // segment left such code unregistered, and calling it through the pointer was fatal.
      uint32_t start = segment.start;
      while (start < segment.end && owned(start)) {
        start += 4;
      }
      if (start >= segment.end)
        continue;
      // Past an owned prefix, only a boundary right after a terminator that nothing jumps to can
      // start a function; anything else is the unowned middle of real code and is better
      // reported than guessed.
      if (start != segment.start &&
          (!startsAfterTerminator(binary, start) || jumpTargets.contains(start)))
        continue;

      // Skip if this looks like exception handler data (handler ptr + rdata ptr)
      if (looksLikeExceptionData(binary, graph, start))
        continue;

      uint32_t segmentSize = segment.end - start;
      graph.addFunction(start, segmentSize, FunctionAuthority::GAP_FILL, false);

      REXCODEGEN_TRACE("GapFill: registered sub_{:08X} (0x{:08X}-0x{:08X}, {} bytes)", start,
                       start, segment.end, segmentSize);
      segmentsCreated++;
    }

    gapsFound++;
  }

  if (segmentsCreated > 0) {
    REXCODEGEN_TRACE("Analyze: registered {} gap functions from {} regions", segmentsCreated,
                     gapsFound);
  } else {
    REXCODEGEN_TRACE("Analyze: no uncovered regions found");
  }
  return segmentsCreated;
}

//=============================================================================
// Cleanup absorbed GAP_FILL functions
//=============================================================================

void cleanupAbsorbedGapFills(CodegenContext& ctx) {
  auto& graph = ctx.graph;
  std::vector<uint32_t> toRemove;

  // A GAP_FILL function is removed when another function's blocks contain its entry: absorbed by a
  // higher authority, or by a GAP_FILL function at a lower address. containsAddress needs
  // base <= addr, and another function's base is never addr, so both cases come to "a function
  // with a lower base contains addr". Instead of asking every function for every GAP_FILL entry
  // (once per gap-fill pass), the functions are sorted by base with the running maximum of their
  // ends: only those whose range can still reach addr are asked, with the same containsAddress.
  std::vector<const FunctionNode*> byBase;
  byBase.reserve(graph.functions().size());
  for (const auto& [addr, node] : graph.functions()) {
    byBase.push_back(node.get());
  }
  std::sort(byBase.begin(), byBase.end(),
            [](const FunctionNode* a, const FunctionNode* b) { return a->base() < b->base(); });
  std::vector<uint64_t> reach(byBase.size());
  uint64_t farthest = 0;
  for (size_t i = 0; i < byBase.size(); ++i) {
    farthest = std::max(farthest, uint64_t(byBase[i]->base()) + byBase[i]->size());
    reach[i] = farthest;
  }

  for (const auto& [addr, node] : graph.functions()) {
    if (node->authority() != FunctionAuthority::GAP_FILL)
      continue;

    // The functions with a base below addr are [0, i); walk back while one can still reach addr.
    size_t i = std::lower_bound(byBase.begin(), byBase.end(), addr,
                                [](const FunctionNode* f, uint32_t a) { return f->base() < a; }) -
               byBase.begin();
    while (i > 0) {
      --i;
      if (reach[i] <= addr)
        break;
      if (byBase[i]->containsAddress(addr)) {
        toRemove.push_back(addr);
        break;
      }
    }
  }

  for (uint32_t addr : toRemove) {
    graph.removeFunction(addr);
  }

  if (!toRemove.empty()) {
    REXCODEGEN_TRACE("Analyze: removed {} absorbed GAP_FILL functions", toRemove.size());
  }
}

}  // anonymous namespace

namespace phases {

VoidResult GapFill(CodegenContext& ctx, ProgressReporter* reporter) {
  (void)reporter;
  // One pass registers at most the first unowned address of each segment; discovering it can
  // leave more unowned code behind it (e.g. a run of C++ dynamic-initializer stubs that each end
  // in a tail call to a routine not yet known as a function). Repeat until nothing new appears.
  constexpr int kMaxPasses = 64;
  const GapScanCache cache = buildGapScanCache(ctx.scan.codeRegions, ctx.binary());
  for (int pass = 0; pass < kMaxPasses; ++pass) {
    size_t created = gapFillCodeRegions(ctx, cache);
    if (created == 0)
      break;

    // Discover blocks for gap-filled functions
    auto known = buildKnownFunctions(ctx.graph, /*excludeGapFill=*/true);
    size_t discovered = discoverPendingFunctions(ctx, known);
    REXCODEGEN_TRACE("Analyze: gap-fill pass {}: discovered blocks for {} gap-filled functions",
                     pass, discovered);

    cleanupAbsorbedGapFills(ctx);
  }

  return Ok();
}

}  // namespace phases

}  // namespace rex::codegen
