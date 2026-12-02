/**
 * @file        test_switch_names.h
 * @brief       The environment variable of each test switch, for a host's reader
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Included only where a host reads the test switches (rex_app.cpp with
 *              REX_TEST_SWITCHES on): the names are in a binary only where it does.
 */

#pragma once

#include <cstdlib>

#include <rex/test_switches.h>

namespace rex {

inline const char* TestSwitchVariable(TestSwitch which) {
  switch (which) {
    case TestSwitch::kTimerSpin:
      return "FM4_DEBUG_TIMER_SPIN";
    case TestSwitch::kFetchSignBranches:
      return "FM4_DEBUG_FETCH_SIGN_BRANCHES";
    case TestSwitch::kVulkanPipelineStats:
      return "FM4_VULKAN_PIPELINE_STATS";
    case TestSwitch::kVulkanWrapPs:
      return "FM4_VULKAN_WRAP_PS";
    case TestSwitch::kAudioEndpointLoss:
      return "FM4_DEBUG_AUDIO_ENDPOINT_LOSS";
    case TestSwitch::kXmaStreamStats:
      return "FM4_DEBUG_XMA_STREAM_STATS";
    case TestSwitch::kRegisterLines:
      return "FM4_DEBUG_REGISTER_LINES";
    case TestSwitch::kCount:
      break;
  }
  return nullptr;
}

// A TestSwitchReader: the switch's environment variable.
inline const char* ReadTestSwitchFromEnvironment(TestSwitch which) {
  const char* variable = TestSwitchVariable(which);
  return variable ? std::getenv(variable) : nullptr;
}

}  // namespace rex
