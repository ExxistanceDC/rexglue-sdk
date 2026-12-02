/**
 * @file        graphics/gpu_writes.cpp
 * @brief       A wake counter for the GPU side's writes to guest memory (rex/graphics/gpu_writes.h)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     In rexruntime (rexcore), so the GPU plugin that notifies it and the app that waits
 *              on it share one instance.
 */

#include <rex/graphics/gpu_writes.h>

namespace rex::graphics {

rex::thread::WakeCounter& GpuWrites() {
  static rex::thread::WakeCounter counter;
  return counter;
}

}  // namespace rex::graphics
