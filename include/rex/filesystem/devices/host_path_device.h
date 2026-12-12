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
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <rex/filesystem.h>
#include <rex/filesystem/device.h>

namespace rex::filesystem {

class HostPathEntry;

class HostPathDevice : public Device {
 public:
  HostPathDevice(const std::string_view mount_path, const std::filesystem::path& host_path,
                 bool read_only, bool allow_share_delete = false);
  ~HostPathDevice() override;

  bool Initialize() override;
  void Dump(string::StringBuffer* string_buffer) override;
  Entry* ResolvePath(const std::string_view path) override;

  bool is_read_only() const override { return read_only_; }
  bool resolves_by_walk() const override { return true; }
  // NOTE(tomc): When true, host file handles open with FILE_SHARE_DELETE so an open read
  // handle (e.g. a save-slot preview) does not block an overwrite's
  // delete+recreate. Opt-in per device: content/save devices set it; game-data
  // and read-only devices leave it off (see a5c3a963 ghost-file fix).
  bool allow_share_delete() const { return allow_share_delete_; }
  const std::filesystem::path& host_path() const { return host_path_; }

  const std::string& name() const override { return name_; }
  uint32_t attributes() const override { return 0; }
  uint32_t component_name_max_length() const override { return 255; }

  uint32_t total_allocation_units() const override { return 128 * 1024; }
  uint32_t available_allocation_units() const override { return 128 * 1024; }
  uint32_t sectors_per_allocation_unit() const override { return 1; }
  uint32_t bytes_per_sector() const override { return 0x200; }

  /// Missing names on query_cacheable devices (ResolvePath): kOn answers a name already found in
  /// none of a directory's host entries without asking the host again, while ContentGeneration
  /// stays put; kOff always asks; kVerify always asks and compares. For every HostPathDevice;
  /// VirtualFileSystem::set_attribute_cache_mode sets it.
  static void set_missing_name_mode(AttributeCacheMode mode);
  static AttributeCacheMode missing_name_mode();
  struct MissingNameStats {
    uint64_t answered = 0;    // lookups answered from a kept missing name (kOn)
    uint64_t kept = 0;        // missing names kept
    uint64_t verified = 0;    // kVerify: kept missing names checked against the host
    uint64_t mismatches = 0;  // ... and found there after all
  };
  static MissingNameStats missing_name_stats();

 private:
  void PopulateEntry(HostPathEntry* parent_entry);

  // The case-insensitive fallback of ResolvePath: the entry of `directory` whose name equals
  // `name` ignoring ASCII case. From an index of the directory's host entries, listed once and
  // listed again only when the directory's write time changes (an entry added, removed or
  // renamed), so a name looked up again - a miss most of all - costs no directory listing.
  std::optional<FileInfo> FindCaseInsensitive(const std::filesystem::path& directory,
                                              std::string_view name);
  struct DirectoryIndex {
    bool built = false;
    uint64_t write_timestamp = 0;
    std::unordered_map<std::string, FileInfo> by_folded_name;  // utf8_lower_ascii(name)
    // Names (utf8_lower_ascii) ResolvePath looked up here and found neither as given nor in any
    // casing, valid while ContentGeneration() is missing_generation (query_cacheable devices).
    uint64_t missing_generation = 0;
    std::unordered_set<std::string> missing;
  };
  // ResolvePath's fallback for a name the in-memory tree lacks under `parent`: the host entry, or
  // nullptr. Answers from, and adds to, the directory's missing names.
  Entry* ResolveMissingChild(HostPathEntry* parent, std::string_view part);
  std::mutex directory_index_mutex_;
  std::unordered_map<std::string, DirectoryIndex> directory_index_;  // by host path (UTF-8)

  std::string name_;
  std::filesystem::path host_path_;
  std::unique_ptr<Entry> root_entry_;
  bool read_only_;
  bool allow_share_delete_;
};

}  // namespace rex::filesystem
