/**
 * @file        tests/unit/audio/thread_priority_test.cpp
 * @brief       The audio and background thread priorities (FM4ever)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include <rex/audio/thread_priority.h>
#include <rex/platform.h>
#include <rex/thread.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#elif REX_PLATFORM_LINUX
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

TEST_CASE("LowerCurrentThreadPriority lowers only the calling thread", "[thread][priority]") {
  std::string result;
  int priority = 0;
  std::thread([&] {
    result = rex::thread::LowerCurrentThreadPriority();
#if REX_PLATFORM_WIN32
    priority = GetThreadPriority(GetCurrentThread());
#elif REX_PLATFORM_LINUX
    priority = getpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)));
#endif
  }).join();
#if REX_PLATFORM_WIN32
  CHECK(result == "below normal");
  CHECK(priority == THREAD_PRIORITY_BELOW_NORMAL);
  CHECK(GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_NORMAL);
#elif REX_PLATFORM_LINUX
  CHECK(result.rfind("nice 5", 0) == 0);
  CHECK(priority >= 5);
#endif
}

TEST_CASE("RaiseCurrentThreadForAudio raises only the calling thread", "[thread][priority]") {
  std::string result;
  int priority = 0;
  std::thread([&] {
    result = rex::audio::RaiseCurrentThreadForAudio();
#if REX_PLATFORM_WIN32
    priority = GetThreadPriority(GetCurrentThread());
#endif
  }).join();
  INFO(result);
  CHECK(!result.empty());
#if REX_PLATFORM_WIN32
  CHECK(result.rfind("above normal", 0) == 0);
  // MMCSS may move the thread into its own band; never below above normal.
  CHECK(priority >= THREAD_PRIORITY_ABOVE_NORMAL);
  CHECK(GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_NORMAL);
#endif
}
