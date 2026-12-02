/**
 * @file        graphics/gpu_writes.h
 * @brief       A wake counter for the GPU side's writes to guest memory
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Guest code waits for the GPU by polling memory that the command processor writes
 *              (fences written back by EVENT_WRITE_SHD / MEM_WRITE, the ring buffer's read
 *              pointer, scratch registers) or that the guest's GPU interrupt callback writes
 *              (the vblank and swap counters). The command processor and the interrupt dispatch
 *              notify this counter after each such write, so a host hook can sleep a polling
 *              guest thread until the next one (rex/thread/wake_counter.h).
 */

#pragma once

#include <rex/thread/wake_counter.h>

namespace rex::graphics {

/// Notified after every command-processor write to guest memory (packets, the read pointer and
/// scratch register write-backs) and after every guest interrupt callback returns.
rex::thread::WakeCounter& GpuWrites();

}  // namespace rex::graphics
