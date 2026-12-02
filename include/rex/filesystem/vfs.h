/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <rex/filesystem/device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>
#include <rex/cvar.h>
#include <rex/thread/mutex.h>

REXCVAR_DECLARE(bool, allow_game_relative_writes);

namespace rex::filesystem {

/// A path's attributes as NtQueryFullAttributesFile reports them (its change time is the write
/// time).
struct PathAttributes {
  uint64_t create_timestamp = 0;
  uint64_t access_timestamp = 0;
  uint64_t write_timestamp = 0;
  uint64_t allocation_size = 0;
  uint64_t size = 0;
  uint32_t attributes = 0;
  bool found = false;

  bool operator==(const PathAttributes&) const = default;
};

enum class AttributeCacheMode : uint8_t {
  kOff,     // every query resolved
  kOn,      // answers on query_cacheable devices kept until ContentGeneration moves
  kVerify,  // every query resolved and compared with the kept answer (a development check)
};

/// One QueryAttributes call, for an observer (development tools: a trace, the verify count).
struct AttributeQueryEvent {
  std::string_view path;
  std::string_view device;  // the mount path the path resolved to; empty when from the cache
  bool cacheable = false;   // that device is query_cacheable
  PathAttributes answer;
  bool from_cache = false;  // answered from the cache (kOn)
  bool verified = false;    // kVerify: a kept answer was compared with the resolved one
  bool mismatch = false;    // ... and they differed
  uint64_t elapsed_ns = 0;
};

struct AttributeCacheStats {
  uint64_t queries = 0, hits = 0, stores = 0, verified = 0, mismatches = 0, flushes = 0;
};

class VirtualFileSystem {
 public:
  VirtualFileSystem();
  ~VirtualFileSystem();

  bool RegisterDevice(std::unique_ptr<Device> device);
  bool UnregisterDevice(const std::string_view path);

  bool RegisterSymbolicLink(const std::string_view path, const std::string_view target);
  bool UnregisterSymbolicLink(const std::string_view path);
  bool FindSymbolicLink(const std::string_view path, std::string& target);

  Entry* ResolvePath(const std::string_view path);

  /// Resolves @p path (as ResolvePath) and returns its attributes, or found = false. Answers for
  /// paths on a query_cacheable device are kept, keyed on the exact path text, until
  /// ContentGeneration moves (a mount, an unmount, a change through the VFS); a kept answer is
  /// returned without the global lock. A miss is kept as well: a game asking again whether a
  /// file exists on the disc or in a content package costs no host query.
  PathAttributes QueryAttributes(const std::string_view path);
  void set_attribute_cache_mode(AttributeCacheMode mode) { attribute_cache_mode_.store(mode); }
  AttributeCacheMode attribute_cache_mode() const { return attribute_cache_mode_.load(); }
  /// Called after every QueryAttributes, outside the VFS's locks. Set before the guest runs.
  void set_attribute_query_observer(std::function<void(const AttributeQueryEvent&)> observer) {
    attribute_query_observer_ = std::move(observer);
  }
  AttributeCacheStats attribute_cache_stats();

  Entry* CreatePath(const std::string_view path, uint32_t attributes);
  bool DeletePath(const std::string_view path);

  X_STATUS OpenFile(Entry* root_entry, const std::string_view path,
                    FileDisposition creation_disposition, uint32_t desired_access,
                    bool is_directory, bool is_non_directory, File** out_file,
                    FileAction* out_action);

 private:
  rex::thread::global_critical_region global_critical_region_;
  std::vector<std::unique_ptr<Device>> devices_;
  std::unordered_map<std::string, std::string> symlinks_;

  bool ResolveSymbolicLink(const std::string_view path, std::string& result);
  // ResolvePath, also telling whether the device found is query_cacheable and, when
  // @p out_mount is given, its mount path (both taken under the global lock).
  Entry* ResolvePathOnDevice(const std::string_view path, bool* out_cacheable,
                             std::string* out_mount);

  struct PathHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
  };
  std::atomic<AttributeCacheMode> attribute_cache_mode_{AttributeCacheMode::kOn};
  std::function<void(const AttributeQueryEvent&)> attribute_query_observer_;
  std::mutex attribute_cache_mutex_;  // the members below
  std::unordered_map<std::string, PathAttributes, PathHash, std::equal_to<>> attribute_cache_;
  uint64_t attribute_cache_generation_ = 0;
  AttributeCacheStats attribute_cache_stats_;
};

}  // namespace rex::filesystem
