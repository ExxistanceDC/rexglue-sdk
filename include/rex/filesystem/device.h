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

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <rex/filesystem/entry.h>
#include <rex/string/buffer.h>
#include <rex/thread/mutex.h>

namespace rex::filesystem {

/// A count of the changes that can alter what a guest path resolves to or the attributes it
/// reports: devices and symbolic links registered or removed, entries created, deleted, renamed,
/// resized or given new attributes or times, writes to a device whose answers may be cached, and
/// host-side changes to mounted content. VirtualFileSystem's attribute cache and missing folders
/// and HostPathDevice's missing names are dropped whenever it moves.
uint64_t ContentGeneration();
void NoteContentChange();

/// What may be kept about query_cacheable devices while ContentGeneration stays put:
/// VirtualFileSystem's file-attribute answers and HostPathDevice's missing names.
enum class AttributeCacheMode : uint8_t {
  kOff,     // every query resolved
  kOn,      // answers on query_cacheable devices kept until ContentGeneration moves
  kVerify,  // every query resolved and compared with the kept answer (a development check)
};

class Device {
 public:
  explicit Device(const std::string_view mount_path);
  virtual ~Device();

  virtual bool Initialize() = 0;

  const std::string& mount_path() const { return mount_path_; }
  virtual bool is_read_only() const { return true; }

  /// Whether VirtualFileSystem may cache answers about this device's paths: a read-only device,
  /// or one its owner never writes through (a marketplace content package). Writes through the
  /// VFS still count as changes (NoteContentChange), so a cached answer is never stale.
  bool query_cacheable() const { return query_cacheable_ || is_read_only(); }
  void set_query_cacheable(bool cacheable) { query_cacheable_ = cacheable; }

  /// Whether ResolvePath walks the path one name at a time from the device root (Entry::ResolvePath,
  /// HostPathDevice's host fallback), so that a path under a folder it does not find is not found
  /// either. VirtualFileSystem's memory of missing folders relies on it; false keeps it off.
  virtual bool resolves_by_walk() const { return false; }

  virtual void Dump(string::StringBuffer* string_buffer) = 0;
  /// Resolves a guest-relative path against the device. An empty @p path is
  /// the documented alias for the device root and returns the root entry.
  virtual Entry* ResolvePath(const std::string_view path) = 0;

  virtual const std::string& name() const = 0;
  virtual uint32_t attributes() const = 0;
  virtual uint32_t component_name_max_length() const = 0;

  virtual uint32_t total_allocation_units() const = 0;
  virtual uint32_t available_allocation_units() const = 0;
  virtual uint32_t sectors_per_allocation_unit() const = 0;
  virtual uint32_t bytes_per_sector() const = 0;

 protected:
  rex::thread::global_critical_region global_critical_region_;
  std::string mount_path_;
  bool query_cacheable_ = false;
};

}  // namespace rex::filesystem
