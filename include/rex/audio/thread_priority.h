/**
 * @file        audio/thread_priority.h
 * @brief       Raising a thread that makes sound above the title's other threads
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

namespace rex::audio {

// Raises the calling thread above the process's normal threads, for a thread on the path from
// the title's mixer to the speakers (the Audio Worker, the XMA decoder, a title's own mixer
// thread found by the app). On the console these threads ran at a high priority on a hardware
// thread of their own; on a PC whose processor is busy loading, a normal-priority mixer is not
// given the processor in time and the title hands over a block it has not refilled.
// - Windows: THREAD_PRIORITY_ABOVE_NORMAL, then the MMCSS task "Audio" (avrt.dll; its Medium
//   category runs the thread in the real-time band while it uses less than the share MMCSS keeps
//   for other threads, below SDL's device thread, which uses "Pro Audio").
// - Linux: SDL's high thread priority, nice -10 (setpriority where the limits allow it, else
//   RealtimeKit or the desktop portal over D-Bus). No real-time policy: guest code runs here.
// - Elsewhere SDL's high thread priority.
// Returns what was set, or why not, for the log.
std::string RaiseCurrentThreadForAudio();

}  // namespace rex::audio
