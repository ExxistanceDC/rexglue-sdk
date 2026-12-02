/**
 * @file        graphics/register_line_stats.h
 * @brief       Register line statistics behind a developer test switch
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     TestSwitch::kRegisterLines (FM4_DEBUG_REGISTER_LINES): the register file is seen as
 *              lines of 16 dwords (64 bytes). Every path that writes the register file notes the
 *              lines it wrote; at each draw the command processor counts the lines written since
 *              the previous draw and those whose values changed, and writes the counts per draw to
 *              the file the switch names (one record a frame). How much a draw's register state
 *              differs from the last draw's, for a host that would hand draws to another thread.
 *              Every 64th draw the whole file is compared with the copy kept, so writes the notes
 *              missed are counted too. Read-only: nothing the command processor does changes.
 *              With the switch unset nothing is noted (one test of a flag per write).
 */

#pragma once

#include <atomic>
#include <cstdint>

#include <rex/graphics/register_file.h>

namespace rex::graphics::register_line_stats {

inline constexpr uint32_t kLineDwords = 16;
inline constexpr uint32_t kLines =
    uint32_t((RegisterFile::kRegisterCount + kLineDwords - 1) / kLineDwords);
inline constexpr uint32_t kWords = (kLines + 63) / 64;

// Set once, before the command processor's thread starts (Start).
extern bool g_on;
// Lines written since the last draw (the command processor's thread; NoteFromCpu from others).
extern uint64_t g_written[kWords];

// [first, first + count) of the register file was written (the command processor's thread).
inline void Note(uint32_t first, uint32_t count) {
  if (!g_on || !count || first >= RegisterFile::kRegisterCount) return;
  uint32_t last = first + count - 1;
  if (last >= RegisterFile::kRegisterCount) last = uint32_t(RegisterFile::kRegisterCount - 1);
  for (uint32_t line = first / kLineDwords; line <= last / kLineDwords; ++line) {
    g_written[line >> 6] |= uint64_t(1) << (line & 63);
  }
}

// A register written by the CPU (MMIO), on a guest thread.
inline void NoteFromCpu(uint32_t index) {
  if (!g_on || index >= RegisterFile::kRegisterCount) return;
  const uint32_t line = index / kLineDwords;
  std::atomic_ref<uint64_t>(g_written[line >> 6])
      .fetch_or(uint64_t(1) << (line & 63), std::memory_order_relaxed);
}

// Reads the switch (CommandProcessor::Initialize).
void Start();
// A draw the observers see: counts and clears the notes (the command processor's thread).
void OnDraw(const uint32_t* registers);
// A swap: the frame's record goes to the file.
void OnSwap();

}  // namespace rex::graphics::register_line_stats
