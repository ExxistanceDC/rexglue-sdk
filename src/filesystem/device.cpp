/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/filesystem/device.h>
#include <rex/logging.h>

#include <atomic>

namespace rex::filesystem {

namespace {
std::atomic<uint64_t> g_content_generation{0};
}  // namespace

uint64_t ContentGeneration() {
  return g_content_generation.load(std::memory_order_acquire);
}

void NoteContentChange() {
  g_content_generation.fetch_add(1, std::memory_order_acq_rel);
}

Device::Device(const std::string_view mount_path) : mount_path_(mount_path) {}
Device::~Device() = default;

}  // namespace rex::filesystem
