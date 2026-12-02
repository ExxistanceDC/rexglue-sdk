/**
 * @file        graphics/register_line_stats.h
 * @brief       Register lines written between draws: statistics and observers
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     The register file is seen as lines of 16 dwords (64 bytes). While notes are on,
 *              every path that writes the register file notes the lines it wrote, and at each draw
 *              the observers see the command processor takes the notes made since the previous one.
 *              Notes are on for two users:
 *              - TestSwitch::kRegisterLines (FM4_DEBUG_REGISTER_LINES): the lines written and
 *                those whose values changed, counted per draw into the file the switch names (one
 *                record a frame); every 64th draw the whole file is compared with the copy kept, so
 *                writes the notes missed are counted too. Read-only.
 *              - An observer that asks for them (IGpuObserver::WantsWrittenRegisterLines): the lines
 *                written since the previous draw go with each draw (GpuDrawInfo::
 *                written_register_lines), for a host that keeps its own copy of the register file
 *                up to date line by line.
 *              With neither, nothing is noted: one test of a flag per write.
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

// Whether writes are noted (the statistics' switch, or an observer that asked); set before the
// command processor's thread starts or when such an observer is added.
extern std::atomic<bool> g_on;
// Lines written since the last draw by the command processor's thread.
extern uint64_t g_written[kWords];
// Lines written since the last draw by other threads (the CPU's MMIO writes).
extern std::atomic<uint64_t> g_written_cpu[kWords];

// [first, first + count) of the register file was written (the command processor's thread).
inline void Note(uint32_t first, uint32_t count) {
  if (!g_on.load(std::memory_order_relaxed) || !count || first >= RegisterFile::kRegisterCount) {
    return;
  }
  uint32_t last = first + count - 1;
  if (last >= RegisterFile::kRegisterCount) last = uint32_t(RegisterFile::kRegisterCount - 1);
  for (uint32_t line = first / kLineDwords; line <= last / kLineDwords; ++line) {
    g_written[line >> 6] |= uint64_t(1) << (line & 63);
  }
}

// A register written by the CPU (MMIO), on a guest thread.
inline void NoteFromCpu(uint32_t index) {
  if (!g_on.load(std::memory_order_relaxed) || index >= RegisterFile::kRegisterCount) return;
  const uint32_t line = index / kLineDwords;
  g_written_cpu[line >> 6].fetch_or(uint64_t(1) << (line & 63), std::memory_order_relaxed);
}

// Reads the statistics' switch (CommandProcessor::Initialize).
void Start();
// An observer asked for the written lines (GraphicsSystem::AddObserver): notes on from now on.
void EnableForObservers();
// Whether draws carry the written lines to the observers.
bool ForObservers();
// At a draw the observers see (the command processor's thread): the lines written since the
// previous one into `written`, and the notes cleared. False (and `written` untouched) when notes
// are off.
bool TakeWritten(uint64_t written[kWords]);
// The statistics of a draw, from TakeWritten's lines; nothing without the switch.
void OnDraw(const uint32_t* registers, const uint64_t* written);
// A swap: the frame's statistics record goes to the file.
void OnSwap();

}  // namespace rex::graphics::register_line_stats
