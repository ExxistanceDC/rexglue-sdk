/**
 * @file        audio/thread_priority.cpp
 * @brief       Raising a thread that makes sound above the title's other threads
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/audio/thread_priority.h>

#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#else
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_thread.h>
#endif

namespace rex::audio {

#if REX_PLATFORM_WIN32

namespace {

using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);

AvSetMmThreadCharacteristicsWFn LoadAvSetMmThreadCharacteristics() {
  // avrt.dll ships with every Windows since Vista; loaded here so nothing links it.
  static const AvSetMmThreadCharacteristicsWFn fn = [] {
    HMODULE avrt = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return avrt ? reinterpret_cast<AvSetMmThreadCharacteristicsWFn>(
                      GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"))
                : nullptr;
  }();
  return fn;
}

}  // namespace

std::string RaiseCurrentThreadForAudio() {
  std::string result = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)
                           ? "above normal"
                           : "above normal failed (error " + std::to_string(GetLastError()) + ")";
  auto av_set = LoadAvSetMmThreadCharacteristics();
  if (!av_set) {
    return result + ", no MMCSS (avrt.dll)";
  }
  // The task handle stays with the thread: MMCSS lets go of it when the thread ends.
  DWORD task_index = 0;
  if (!av_set(L"Audio", &task_index)) {
    return result + ", MMCSS Audio failed (error " + std::to_string(GetLastError()) + ")";
  }
  return result + ", MMCSS Audio";
}

#else

std::string RaiseCurrentThreadForAudio() {
  if (!SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH)) {
    return std::string("high priority failed (") + SDL_GetError() + ")";
  }
#if REX_PLATFORM_LINUX
  return "nice -10";
#else
  return "high priority";
#endif
}

#endif

}  // namespace rex::audio
