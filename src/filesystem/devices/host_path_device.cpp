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

#include <rex/filesystem/devices/host_path_entry.h>

#include <algorithm>
#include <atomic>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/string/utf8.h>

namespace rex::filesystem {

HostPathDevice::HostPathDevice(const std::string_view mount_path,
                               const std::filesystem::path& host_path, bool read_only,
                               bool allow_share_delete)
    : Device(mount_path),
      name_("STFS"),
      host_path_(host_path),
      read_only_(read_only),
      allow_share_delete_(allow_share_delete) {}

HostPathDevice::~HostPathDevice() = default;

bool HostPathDevice::Initialize() {
  if (!std::filesystem::exists(host_path_)) {
    if (!read_only_) {
      // Create the path.
      std::filesystem::create_directories(host_path_);
    } else {
      REXFS_ERROR("Host path does not exist");
      return false;
    }
  }

  auto root_entry = new HostPathEntry(this, nullptr, "", host_path_);
  root_entry->attributes_ = kFileAttributeDirectory;
  root_entry_ = std::unique_ptr<Entry>(root_entry);
  PopulateEntry(root_entry);

  return true;
}

void HostPathDevice::Dump(string::StringBuffer* string_buffer) {
  auto global_lock = global_critical_region_.Acquire();
  root_entry_->Dump(string_buffer, 0);
}

std::optional<FileInfo> HostPathDevice::FindCaseInsensitive(const std::filesystem::path& directory,
                                                            std::string_view name) {
  FileInfo directory_info;
  if (!rex::filesystem::GetInfo(directory, &directory_info)) {
    return std::nullopt;
  }
  std::lock_guard lock(directory_index_mutex_);
  DirectoryIndex& index = directory_index_[rex::path_to_utf8(directory)];
  if (!index.built || index.write_timestamp != directory_info.write_timestamp) {
    index.by_folded_name.clear();
    for (auto& info : rex::filesystem::ListFiles(directory)) {
      index.by_folded_name.emplace(rex::string::utf8_lower_ascii(rex::path_to_utf8(info.name)),
                                   std::move(info));
    }
    index.write_timestamp = directory_info.write_timestamp;
    index.built = true;
  }
  auto it = index.by_folded_name.find(rex::string::utf8_lower_ascii(name));
  if (it == index.by_folded_name.end()) {
    return std::nullopt;
  }
  return it->second;
}

namespace {
std::atomic<AttributeCacheMode> g_missing_name_mode{AttributeCacheMode::kOn};
std::atomic<uint64_t> g_missing_answered{0};
std::atomic<uint64_t> g_missing_kept{0};
std::atomic<uint64_t> g_missing_verified{0};
std::atomic<uint64_t> g_missing_mismatches{0};
}  // namespace

void HostPathDevice::set_missing_name_mode(AttributeCacheMode mode) {
  g_missing_name_mode.store(mode);
}

AttributeCacheMode HostPathDevice::missing_name_mode() {
  return g_missing_name_mode.load();
}

HostPathDevice::MissingNameStats HostPathDevice::missing_name_stats() {
  MissingNameStats s;
  s.answered = g_missing_answered.load(std::memory_order_relaxed);
  s.kept = g_missing_kept.load(std::memory_order_relaxed);
  s.verified = g_missing_verified.load(std::memory_order_relaxed);
  s.mismatches = g_missing_mismatches.load(std::memory_order_relaxed);
  return s;
}

Entry* HostPathDevice::ResolveMissingChild(HostPathEntry* parent, std::string_view part) {
  // A name this directory was already found not to hold. The in-memory tree is the host's listing
  // at mount plus what came through the VFS, so a name it lacks is asked of the host below - each
  // time, before, and a miss costs two host queries (~200 us on Windows). A query_cacheable
  // device's content does not change behind the VFS (the rule VirtualFileSystem's attribute cache
  // keeps), and anything that could add a name - a mount, an unmount, a write, a host-side change
  // to content - moves ContentGeneration, which drops every name kept. So while it stays put, a
  // name found missing is missing still. Forza Motorsport 4 asks each of a profile's ~220 content
  // packages for each of its ~220 database patches by name
  // (`<package>\media\db\patch\<n>_merge.slt`, under a folder holding no `media`): ~25,000 such
  // misses, ~6 s of its profile load.
  const AttributeCacheMode mode = query_cacheable()
                                      ? g_missing_name_mode.load(std::memory_order_relaxed)
                                      : AttributeCacheMode::kOff;
  std::string folded;
  std::string directory_key;
  uint64_t generation = 0;
  bool kept_missing = false;
  if (mode != AttributeCacheMode::kOff) {
    folded = rex::string::utf8_lower_ascii(part);
    directory_key = rex::path_to_utf8(parent->host_path());
    generation = ContentGeneration();
    std::lock_guard lock(directory_index_mutex_);
    DirectoryIndex& index = directory_index_[directory_key];
    if (index.missing_generation != generation) {
      index.missing.clear();
      index.missing_generation = generation;
    }
    kept_missing = index.missing.count(folded) != 0;
  }
  if (kept_missing && mode == AttributeCacheMode::kOn) {
    g_missing_answered.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  // Stat the exact name first: enumerating a directory of hundreds of
  // archives costs milliseconds a walk. Only casing mismatch (and a
  // missing name) reaches the index below.
  Entry* found = nullptr;
  const auto exact_path = parent->host_path() / rex::to_path(part);
  rex::filesystem::FileInfo exact_info;
  if (rex::filesystem::GetInfo(exact_path, &exact_info)) {
    auto* exact_child = HostPathEntry::Create(this, parent, exact_path, exact_info);
    if (!exact_child) {
      return nullptr;
    }
    parent->children_.push_back(std::unique_ptr<Entry>(exact_child));
    found = exact_child;
  } else {
    // Casing differs (or the name is missing): the directory's cached index, not a listing per
    // lookup. Listing on every miss enumerated whole directories under the VFS lock - with a
    // profile's ~180 content packages, Forza Motorsport 4's per-package probes slowed race
    // loads by 30 % and doubled the boot.
    const std::optional<FileInfo> match = FindCaseInsensitive(parent->host_path(), part);
    if (match) {
      auto* new_child =
          HostPathEntry::Create(this, parent, parent->host_path() / match->name, *match);
      if (!new_child) {
        return nullptr;
      }
      parent->children_.push_back(std::unique_ptr<Entry>(new_child));
      found = new_child;
    }
  }

  if (mode != AttributeCacheMode::kOff) {
    std::lock_guard lock(directory_index_mutex_);
    // Kept or compared only if nothing changed meanwhile (else the next lookup drops it anyway).
    DirectoryIndex& index = directory_index_[directory_key];
    if (ContentGeneration() == generation && index.missing_generation == generation) {
      if (kept_missing) {
        g_missing_verified.fetch_add(1, std::memory_order_relaxed);
        if (found) {
          if (g_missing_mismatches.fetch_add(1, std::memory_order_relaxed) < 20) {
            REXFS_ERROR("HostPathDevice verify: '{}' in '{}' was kept as missing, the host has it",
                        part, directory_key);
          }
          index.missing.erase(folded);
        }
      } else if (!found && index.missing.insert(folded).second) {
        g_missing_kept.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
  return found;
}

Entry* HostPathDevice::ResolvePath(const std::string_view path) {
  // The filesystem will have stripped our prefix off already, so the path will
  // be in the form:
  // some\PATH.foo
  auto* resolved = root_entry_->ResolvePath(path);
  if (resolved) {
    return resolved;
  }

  // Fallback to a lazy case-insensitive host lookup when an entry is missing
  // from the in-memory tree (for example because casing differs on Linux).
  auto* current_entry = static_cast<HostPathEntry*>(root_entry_.get());
  for (const auto& part : rex::string::utf8_split_path(path)) {
    if (part.empty()) {
      continue;
    }

    auto* child = current_entry->GetChild(part);
    if (!child) {
      child = ResolveMissingChild(current_entry, part);
      if (!child) {
        return nullptr;
      }
    }

    current_entry = static_cast<HostPathEntry*>(child);
  }

  return current_entry;
}

void HostPathDevice::PopulateEntry(HostPathEntry* parent_entry) {
  auto child_infos = rex::filesystem::ListFiles(parent_entry->host_path());
  for (auto& child_info : child_infos) {
    auto child = HostPathEntry::Create(this, parent_entry,
                                       parent_entry->host_path() / child_info.name, child_info);
    parent_entry->children_.push_back(std::unique_ptr<Entry>(child));

    if (child_info.type == rex::filesystem::FileInfo::Type::kDirectory) {
      PopulateEntry(child);
    }
  }
}

}  // namespace rex::filesystem
