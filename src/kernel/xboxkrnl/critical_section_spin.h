/**
 * @file        kernel/xboxkrnl/critical_section_spin.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>

namespace rex::kernel::xboxkrnl {

// Measures the cost of one host block and wake across 2 processors, once per process, and sets
// the spin bound of contended critical sections to it. Later calls do nothing.
void MeasureCriticalSectionSpinBound();

// The longest a waiter on a contended critical section spins for the section before it blocks;
// 0 for no spin (a host with 1 logical processor, or before the measurement).
std::chrono::nanoseconds GetCriticalSectionSpinBound();

// Replaces the spin bound (tests).
void SetCriticalSectionSpinBoundForTest(std::chrono::nanoseconds bound);

}  // namespace rex::kernel::xboxkrnl
