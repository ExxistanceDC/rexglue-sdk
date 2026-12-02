/**
 * @file        core/test_switches.cpp
 * @brief       Developer test switches, read through a reader the host installs
 *              (rex/test_switches.h)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/test_switches.h>

#include <atomic>

namespace rex {

namespace {
// Constant-initialized: a host may install its reader from its own static initializers.
std::atomic<TestSwitchReader> g_reader{nullptr};
}  // namespace

void SetTestSwitchReader(TestSwitchReader reader) {
  g_reader.store(reader, std::memory_order_release);
}

const char* GetTestSwitch(TestSwitch which) {
  if (uint32_t(which) >= uint32_t(TestSwitch::kCount)) {
    return nullptr;
  }
  TestSwitchReader reader = g_reader.load(std::memory_order_acquire);
  return reader ? reader(which) : nullptr;
}

}  // namespace rex
