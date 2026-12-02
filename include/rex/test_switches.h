/**
 * @file        test_switches.h
 * @brief       Developer test switches, read through a reader the host installs
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     A few runtime paths keep a test aid that a developer sets in the environment (an
 *              earlier code form for timing comparisons, a driver statistics dump). The runtime
 *              knows them by number only and asks the host's reader for their values. The host's
 *              rex_app.cpp installs a reader that maps each switch to its environment variable
 *              (rex/test_switch_names.h) where the host's build has test switches on
 *              (REXGLUE_TEST_SWITCHES, rexglue_configure_target; on unless the host turns it off).
 *              A host built with them off installs none: every switch reads as unset and no
 *              switch name is in its binaries. The runtime libraries are the same either way.
 */

#pragma once

#include <cstdint>

namespace rex {

enum class TestSwitch : uint32_t {
  // rex::thread::TimerQueue: the dispatch thread's spinning wait, instead of the timed wait.
  kTimerSpin,
  // DxbcShaderTranslator: texture fetches in the earlier form (the unsigned sample in an `if` of
  // its own, every component's sign switch unguarded); a non-zero number turns it on.
  kFetchSignBranches,
  // VulkanDevice: VK_KHR_pipeline_executable_properties enabled where the device has it.
  kVulkanPipelineStats,
  // VulkanDevice: VK_KHR_fragment_shader_barycentric enabled unless set to a number other than 1.
  kVulkanWrapPs,
  // XmaContext: count stream starts, ends and error-4 stays and log the totals every 10 s; the
  // decoder's output is unchanged.
  kXmaStreamStats,
  // SDLAudioDriver: the number of seconds after the start at which SDL marks every audio device
  // lost while the system keeps them, as its WASAPI backend does after a device error (the endpoint
  // watcher must find the endpoint again); once a run.
  kAudioEndpointLoss,
  // CommandProcessor: per draw, the register file's 64-byte lines written and changed since the
  // previous draw, into the file the switch names (graphics/register_line_stats.h); read-only.
  kRegisterLines,
  kCount,
};

// Returns the switch's value (a C string the reader keeps alive), or nullptr when it is unset.
using TestSwitchReader = const char* (*)(TestSwitch which);

// Installs the reader (nullptr removes it). Before the runtime starts: some switches are read
// once a process.
void SetTestSwitchReader(TestSwitchReader reader);

// The switch's value, or nullptr: unset, or no reader installed.
const char* GetTestSwitch(TestSwitch which);

}  // namespace rex
