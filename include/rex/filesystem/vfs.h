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
#include <unordered_set>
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

/// One QueryAttributes call, for an observer (development tools: a trace, the verify count).
struct AttributeQueryEvent {
  std::string_view path;
  std::string_view device;  // the mount path the path resolved to; empty when from the cache
  bool cacheable = false;   // that device is query_cacheable
  PathAttributes answer;
  bool from_cache = false;  // answered from the cache (kOn)
  bool verified = false;    // kVerify: a kept answer was compared with the resolved one
  bool mismatch = false;    // ... and they differed
  // The kept answer was "not found" because a folder of the path is kept as missing (kOn:
  // answered by it; kVerify: checked against it).
  bool missing_folder = false;
  uint64_t elapsed_ns = 0;
};

/// One OpenFile call, for an observer (a log of slow opens).
struct OpenFileEvent {
  std::string_view path;
  X_STATUS status = 0;
  uint64_t elapsed_ns = 0;    // the whole call, waits for the global critical region included
  uint64_t host_open_ns = 0;  // the host file's open, when it ran outside the region (else 0)
  bool host_open_unlocked = false;  // the host open ran outside the global critical region
};

struct AttributeCacheStats {
  uint64_t queries = 0, hits = 0, stores = 0, verified = 0, mismatches = 0, flushes = 0;
  // Missing folders: queries answered by one (kOn), folders kept, and kVerify's checks of the
  // queries under one, and how many of those found the path after all.
  uint64_t folder_hits = 0, folders_kept = 0, folder_verified = 0, folder_mismatches = 0;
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
  ///
  /// A miss whose cause is a missing folder keeps that folder instead: the shallowest folder of
  /// the path, by its exact text, that the device does not hold. Any later path under it (that
  /// text, a backslash, then names without "." or "..") is answered "not found" without the
  /// global lock, a new name included. Kept only when resolving the folder alone takes the same
  /// symbolic links and device as any path under it (no longer link or mount path starts with
  /// it), on a query_cacheable device that resolves by walking (Device::resolves_by_walk), for an
  /// ASCII path in canonical form; dropped with the answers when ContentGeneration moves.
  PathAttributes QueryAttributes(const std::string_view path);
  /// Also sets the host-path devices' memory of missing names (HostPathDevice::ResolvePath).
  void set_attribute_cache_mode(AttributeCacheMode mode);
  AttributeCacheMode attribute_cache_mode() const { return attribute_cache_mode_.load(); }
  /// The missing folders on or off (on by default; only while the mode is not kOff). Off: each
  /// missing path is kept by itself, as before (a development comparison).
  void set_missing_folder_cache(bool enabled) { missing_folder_cache_.store(enabled); }
  /// Called after every QueryAttributes, outside the VFS's locks. Set before the guest runs.
  void set_attribute_query_observer(std::function<void(const AttributeQueryEvent&)> observer) {
    attribute_query_observer_ = std::move(observer);
  }
  AttributeCacheStats attribute_cache_stats();

  Entry* CreatePath(const std::string_view path, uint32_t attributes);
  bool DeletePath(const std::string_view path);

  /// Opens or creates @p path. An existing file on a host-path device opened as it is (kOpen,
  /// kOpenIf) has its host file opened outside the global critical region: the entry is pinned
  /// under the region (Entry::PinOpen), the host open runs without it, and the File is made under
  /// it again. Everything else, and any open whose host part fails or whose entry went meanwhile,
  /// runs wholly under the region as before.
  X_STATUS OpenFile(Entry* root_entry, const std::string_view path,
                    FileDisposition creation_disposition, uint32_t desired_access,
                    bool is_directory, bool is_non_directory, File** out_file,
                    FileAction* out_action);
  /// Called after every OpenFile, outside the VFS's locks. Set before the guest runs.
  void set_open_observer(std::function<void(const OpenFileEvent&)> observer) {
    open_observer_ = std::move(observer);
  }
  /// Called on the opening thread just before a host file is opened outside the global critical
  /// region, with the guest path (tests and test aids: a slow host open). Set before the guest
  /// runs.
  void set_before_unlocked_host_open(std::function<void(std::string_view path)> hook) {
    before_unlocked_host_open_ = std::move(hook);
  }

 private:
  // The open wholly under the global critical region.
  X_STATUS OpenFileLocked(Entry* root_entry, const std::string_view path,
                          FileDisposition creation_disposition, uint32_t desired_access,
                          bool is_directory, bool is_non_directory, File** out_file,
                          FileAction* out_action);
  // The open of an existing host file with its host part outside the region; false (nothing
  // done) when the open is not one of those, or must be done again under the region.
  bool OpenFileUnlocked(Entry* root_entry, const std::string_view path,
                        FileDisposition creation_disposition, uint32_t desired_access,
                        bool is_directory, bool is_non_directory, File** out_file,
                        FileAction* out_action, X_STATUS* out_status, OpenFileEvent* event);
  // The parent and the entry @p path names (either may be null), under the global critical
  // region. False: no parent where the path needs one.
  bool LookupForOpen(Entry* root_entry, const std::string_view path, Entry** out_parent,
                     Entry** out_entry);
  std::function<void(const OpenFileEvent&)> open_observer_;
  std::function<void(std::string_view)> before_unlocked_host_open_;

  rex::thread::global_critical_region global_critical_region_;
  std::vector<std::unique_ptr<Device>> devices_;
  std::unordered_map<std::string, std::string> symlinks_;

  bool ResolveSymbolicLink(const std::string_view path, std::string& result);
  // ResolvePath, also telling whether the device found is query_cacheable and, when
  // @p out_mount is given, its mount path (both taken under the global lock). With
  // @p out_missing_folder, a miss on a query_cacheable device that resolves by walking also
  // reports the length of the shallowest folder of @p path proven missing for every path under
  // it (MissingFolderOf), or 0.
  Entry* ResolvePathOnDevice(const std::string_view path, bool* out_cacheable,
                             std::string* out_mount, size_t* out_missing_folder = nullptr);
  // Under the global lock, after @p path (canonical) resolved through its symbolic links to
  // @p resolved, then to nothing at @p relative on @p device: the length of its shallowest
  // folder the device does not hold, where resolving that folder alone takes the same links and
  // device as any path under it; else 0.
  size_t MissingFolderOf(std::string_view path, std::string_view resolved, Device* device,
                         std::string_view relative);
  // ResolveSymbolicLink for a folder, refusing (false) when a symbolic link longer than the text
  // reached at any step starts with it: that link could catch a path under the folder and not
  // the folder itself.
  bool ResolveFolderSymbolicLinks(std::string_view folder, std::string& result);
  // The length of a kept missing folder of @p path, or 0 (attribute_cache_mutex_ held).
  size_t KeptMissingFolder(std::string_view path) const;

  struct PathHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
  };

 public:
  /// The kept missing folders: a set of exact texts, looked up by a hash the caller extends one
  /// folder at a time along a path (FNV-1a over the bytes), so a lookup of every folder of a path
  /// reads each byte of it once. Equal texts only: a hash shared by two texts compares the texts.
  class FolderSet {
   public:
    static constexpr uint64_t kBasis = 14695981039346656037ull;
    static uint64_t Extend(uint64_t hash, std::string_view bytes) {
      for (const char c : bytes) {
        hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
      }
      return hash;
    }
    static uint64_t Hash(std::string_view text) { return Extend(kBasis, text); }
    /// @p text kept; false when it already was.
    bool Insert(std::string_view text);
    /// @p text dropped; false when it was not kept.
    bool Erase(std::string_view text);
    /// Whether @p text is kept, @p hash being Hash(text).
    bool Contains(uint64_t hash, std::string_view text) const;
    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }
    void clear() {
      texts_.clear();
      size_ = 0;
    }

   private:
    std::unordered_map<uint64_t, std::vector<std::string>> texts_;
    size_t size_ = 0;
  };

 private:
  std::atomic<AttributeCacheMode> attribute_cache_mode_{AttributeCacheMode::kOn};
  std::function<void(const AttributeQueryEvent&)> attribute_query_observer_;
  std::mutex attribute_cache_mutex_;  // the members below
  std::unordered_map<std::string, PathAttributes, PathHash, std::equal_to<>> attribute_cache_;
  // Folders (exact text) no path under which exists; QueryAttributes says when one is kept.
  FolderSet missing_folders_;
  std::atomic<bool> missing_folder_cache_{true};
  uint64_t attribute_cache_generation_ = 0;
  AttributeCacheStats attribute_cache_stats_;
};

}  // namespace rex::filesystem
