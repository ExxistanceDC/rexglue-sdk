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

#include <rex/filesystem/vfs.h>
#include <rex/logging.h>
#include <rex/string.h>

#include <chrono>

#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/devices/host_path_entry.h>

REXCVAR_DEFINE_BOOL(allow_game_relative_writes, false, "Filesystem",
                    "Not useful to non-developers. Allows code to write to paths "
                    "relative to game://. Used for "
                    "generating test data to compare with original hardware.");

namespace rex::filesystem {

VirtualFileSystem::VirtualFileSystem() {}

VirtualFileSystem::~VirtualFileSystem() {
  // Delete all devices.
  // This will explode if anyone is still using data from them.
  devices_.clear();
  symlinks_.clear();
}

bool VirtualFileSystem::RegisterDevice(std::unique_ptr<Device> device) {
  auto global_lock = global_critical_region_.Acquire();
  devices_.emplace_back(std::move(device));
  NoteContentChange();
  return true;
}

bool VirtualFileSystem::UnregisterDevice(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  for (auto it = devices_.begin(); it != devices_.end(); ++it) {
    if ((*it)->mount_path() == path) {
      REXFS_DEBUG("Unregistered device: {}", (*it)->mount_path());
      devices_.erase(it);
      NoteContentChange();
      return true;
    }
  }
  return false;
}

bool VirtualFileSystem::RegisterSymbolicLink(const std::string_view path,
                                             const std::string_view target) {
  auto global_lock = global_critical_region_.Acquire();
  symlinks_.insert({std::string(path), std::string(target)});
  NoteContentChange();
  REXFS_DEBUG("Registered symbolic link: {} => {}", path, target);

  return true;
}

bool VirtualFileSystem::UnregisterSymbolicLink(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::find_if(symlinks_.cbegin(), symlinks_.cend(), [&](const auto& s) {
    return rex::string::utf8_equal_case(path, s.first);
  });
  if (it == symlinks_.end()) {
    return false;
  }
  REXFS_DEBUG("Unregistered symbolic link: {} => {}", it->first, it->second);

  symlinks_.erase(it);
  NoteContentChange();
  return true;
}

bool VirtualFileSystem::FindSymbolicLink(const std::string_view path, std::string& target) {
  auto it = std::find_if(symlinks_.cbegin(), symlinks_.cend(), [&](const auto& s) {
    return rex::string::utf8_starts_with_case(path, s.first);
  });
  if (it == symlinks_.cend()) {
    return false;
  }
  target = (*it).second;
  return true;
}

bool VirtualFileSystem::ResolveSymbolicLink(const std::string_view path, std::string& result) {
  result = path;
  bool was_resolved = false;
  while (true) {
    auto it = std::find_if(symlinks_.cbegin(), symlinks_.cend(), [&](const auto& s) {
      return rex::string::utf8_starts_with_case(result, s.first);
    });
    if (it == symlinks_.cend()) {
      break;
    }
    // Found symlink!
    auto target_path = (*it).second;
    auto relative_path = result.substr((*it).first.size());
    result = target_path + relative_path;
    was_resolved = true;
  }
  return was_resolved;
}

Entry* VirtualFileSystem::ResolvePath(const std::string_view path) {
  return ResolvePathOnDevice(path, nullptr, nullptr);
}

namespace {
// More distinct paths than a game asks about: past it the cache starts again.
constexpr size_t kAttributeCacheMaxEntries = size_t(1) << 16;

PathAttributes AttributesOf(const Entry* entry) {
  PathAttributes a;
  if (!entry) {
    return a;
  }
  a.create_timestamp = entry->create_timestamp();
  a.access_timestamp = entry->access_timestamp();
  a.write_timestamp = entry->write_timestamp();
  a.allocation_size = entry->allocation_size();
  a.size = entry->size();
  a.attributes = entry->attributes();
  a.found = true;
  return a;
}

// A guest path the missing folders may answer: ASCII, backslashes only, and no "." or ".."
// name. Under a kept folder F (canonical: its names joined by single backslashes) such a path is
// F, a backslash and names that canonicalization keeps as they are (empty names dropped), so it
// resolves through F's symbolic links and device to a walk that passes F's missing name first.
bool PlainGuestPath(std::string_view path) {
  if (path.empty()) {
    return false;
  }
  size_t name_start = 0;
  for (size_t i = 0; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '\\') {
      const std::string_view name = path.substr(name_start, i - name_start);
      if (name == "." || name == "..") {
        return false;
      }
      name_start = i + 1;
      continue;
    }
    const unsigned char c = static_cast<unsigned char>(path[i]);
    if (c >= 0x80 || c == '/') {
      return false;
    }
  }
  return true;
}
}  // namespace

bool VirtualFileSystem::FolderSet::Insert(std::string_view text) {
  auto& texts = texts_[Hash(text)];
  for (const std::string& t : texts) {
    if (t == text) {
      return false;
    }
  }
  texts.emplace_back(text);
  ++size_;
  return true;
}

bool VirtualFileSystem::FolderSet::Erase(std::string_view text) {
  auto it = texts_.find(Hash(text));
  if (it == texts_.end()) {
    return false;
  }
  auto& texts = it->second;
  for (auto t = texts.begin(); t != texts.end(); ++t) {
    if (*t == text) {
      texts.erase(t);
      if (texts.empty()) {
        texts_.erase(it);
      }
      --size_;
      return true;
    }
  }
  return false;
}

bool VirtualFileSystem::FolderSet::Contains(uint64_t hash, std::string_view text) const {
  auto it = texts_.find(hash);
  if (it == texts_.end()) {
    return false;
  }
  for (const std::string& t : it->second) {
    if (t == text) {
      return true;
    }
  }
  return false;
}

size_t VirtualFileSystem::KeptMissingFolder(std::string_view path) const {
  // The path's folders from the shortest, as before; each folder's hash extends the one before it,
  // so the path's bytes are hashed once in all instead of once per folder.
  uint64_t hash = FolderSet::kBasis;
  size_t hashed = 0;
  for (size_t pos = path.find('\\', 1); pos != std::string_view::npos;
       pos = path.find('\\', pos + 1)) {
    hash = FolderSet::Extend(hash, path.substr(hashed, pos - hashed));
    hashed = pos;
    if (missing_folders_.Contains(hash, path.substr(0, pos))) {
      return pos;
    }
  }
  return 0;
}

bool VirtualFileSystem::ResolveFolderSymbolicLinks(std::string_view folder, std::string& result) {
  // ResolveSymbolicLink's loop (the first link in symlinks_' order that the text starts with,
  // ignoring ASCII case), with one more test per step. The comparison is byte-length preserving
  // (the fold is ASCII-only), so a link no longer than the text matches the text followed by
  // anything exactly when it matches the text; only a longer link could tell a path under the
  // folder from the folder, and a longer one that could match starts with the text.
  result = folder;
  for (int step = 0; step < 64; ++step) {
    for (const auto& link : symlinks_) {
      if (link.first.size() > result.size() &&
          rex::string::utf8_starts_with_case(link.first, result)) {
        return false;
      }
    }
    auto it = std::find_if(symlinks_.cbegin(), symlinks_.cend(), [&](const auto& s) {
      return rex::string::utf8_starts_with_case(result, s.first);
    });
    if (it == symlinks_.cend()) {
      return true;
    }
    result = it->second + result.substr(it->first.size());
  }
  return false;  // a chain of links this long: nothing kept
}

size_t VirtualFileSystem::MissingFolderOf(std::string_view path, std::string_view resolved,
                                          Device* device, std::string_view relative) {
  // The shallowest folder of the path whose own walk on the device fails. Its device-relative
  // text is `relative` less the names after it, as long as the device's mount path ends inside
  // the folder's resolved text (checked below).
  for (size_t pos = path.find('\\', 1); pos != std::string_view::npos;
       pos = path.find('\\', pos + 1)) {
    const std::string_view rest = path.substr(pos);
    if (relative.size() < rest.size() ||
        relative.substr(relative.size() - rest.size()) != rest) {
      continue;
    }
    if (device->ResolvePath(relative.substr(0, relative.size() - rest.size()))) {
      continue;  // the device holds it: a deeper folder, or the name itself, is missing
    }
    // Proof that every path under the folder resolves as the folder does, then further down:
    // the same symbolic links (none longer than the text at any step can match),
    const std::string_view folder = path.substr(0, pos);
    std::string folder_resolved;
    if (!ResolveFolderSymbolicLinks(folder, folder_resolved) ||
        folder_resolved.size() + rest.size() != resolved.size() ||
        resolved.substr(0, folder_resolved.size()) != folder_resolved) {
      return 0;
    }
    // and the same device (the first in devices_' order; no longer mount path can match).
    Device* first = nullptr;
    for (const auto& d : devices_) {
      const std::string& mount = d->mount_path();
      if (mount.size() > folder_resolved.size() &&
          rex::string::utf8_starts_with_case(mount, folder_resolved)) {
        return 0;
      }
      if (!first && rex::string::utf8_starts_with_case(folder_resolved, mount)) {
        first = d.get();
      }
    }
    if (first != device || device->mount_path().size() > folder_resolved.size()) {
      return 0;
    }
    return pos;
  }
  return 0;
}

PathAttributes VirtualFileSystem::QueryAttributes(const std::string_view path) {
  const AttributeCacheMode mode = attribute_cache_mode_.load(std::memory_order_relaxed);
  const bool observed = static_cast<bool>(attribute_query_observer_);
  const auto start = observed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  AttributeQueryEvent event;
  event.path = path;
  auto notify = [&]() {
    if (observed) {
      event.elapsed_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - start)
                                      .count());
      attribute_query_observer_(event);
    }
  };

  // The kept answer, if any. ContentGeneration is read under the cache's lock: a change counted
  // after it makes the store below give up, and the next lookup drops everything kept.
  PathAttributes kept;
  bool have_kept = false;
  size_t kept_folder = 0;  // the length of a kept missing folder of the path, if any
  uint64_t generation = 0;
  const bool folders = mode != AttributeCacheMode::kOff &&
                       missing_folder_cache_.load(std::memory_order_relaxed) &&
                       PlainGuestPath(path);
  {
    std::lock_guard lock(attribute_cache_mutex_);
    ++attribute_cache_stats_.queries;
    if (mode != AttributeCacheMode::kOff) {
      generation = ContentGeneration();
      if (attribute_cache_generation_ != generation) {
        if (!attribute_cache_.empty() || !missing_folders_.empty()) {
          attribute_cache_.clear();
          missing_folders_.clear();
          ++attribute_cache_stats_.flushes;
        }
        attribute_cache_generation_ = generation;
      }
      auto it = attribute_cache_.find(path);
      if (it != attribute_cache_.end()) {
        kept = it->second;
        have_kept = true;
        if (mode == AttributeCacheMode::kOn) {
          ++attribute_cache_stats_.hits;
        }
      } else if (folders && !missing_folders_.empty()) {
        kept_folder = KeptMissingFolder(path);
        if (kept_folder && mode == AttributeCacheMode::kOn) {
          ++attribute_cache_stats_.folder_hits;
        }
      }
    }
  }
  if (have_kept && mode == AttributeCacheMode::kOn) {
    event.answer = kept;
    event.from_cache = true;
    notify();
    return kept;
  }
  if (kept_folder && mode == AttributeCacheMode::kOn) {
    event.answer = PathAttributes{};
    event.from_cache = true;
    event.missing_folder = true;
    notify();
    return PathAttributes{};
  }

  // As NtQueryFullAttributesFile always did: resolve, then read the entry's fields.
  bool cacheable = false;
  std::string mount;
  size_t missing_folder = 0;
  const bool find_folder = folders && !have_kept && !kept_folder;
  Entry* entry = ResolvePathOnDevice(path, &cacheable, observed ? &mount : nullptr,
                                     find_folder ? &missing_folder : nullptr);
  const PathAttributes answer = AttributesOf(entry);
  event.device = mount;
  event.cacheable = cacheable;
  event.answer = answer;

  if (mode != AttributeCacheMode::kOff && (have_kept || kept_folder || cacheable)) {
    std::lock_guard lock(attribute_cache_mutex_);
    const bool unchanged =
        ContentGeneration() == generation && attribute_cache_generation_ == generation;
    if (have_kept) {
      // kVerify: the kept answer must be the one just resolved, unless something changed
      // meanwhile (then the kept answer is dropped at the next lookup anyway).
      if (unchanged) {
        ++attribute_cache_stats_.verified;
        event.verified = true;
        if (kept != answer) {
          ++attribute_cache_stats_.mismatches;
          event.mismatch = true;
        }
      }
    } else if (kept_folder) {
      // kVerify: a path under a kept missing folder must resolve to nothing. A folder found to
      // hold it after all is dropped, so the lookups after it resolve.
      event.missing_folder = true;
      if (unchanged) {
        ++attribute_cache_stats_.folder_verified;
        event.verified = true;
        if (answer.found) {
          ++attribute_cache_stats_.folder_mismatches;
          event.mismatch = true;
          missing_folders_.Erase(path.substr(0, kept_folder));
        }
      }
    } else if (unchanged && missing_folder) {
      // Kept as its folder: the next names asked there are answered without resolving.
      if (missing_folders_.size() >= kAttributeCacheMaxEntries) {
        missing_folders_.clear();
        ++attribute_cache_stats_.flushes;
      }
      if (missing_folders_.Insert(path.substr(0, missing_folder))) {
        ++attribute_cache_stats_.folders_kept;
      }
    } else if (unchanged) {
      if (attribute_cache_.size() >= kAttributeCacheMaxEntries) {
        attribute_cache_.clear();
        ++attribute_cache_stats_.flushes;
      }
      attribute_cache_.emplace(std::string(path), answer);
      ++attribute_cache_stats_.stores;
    }
  }
  notify();
  return answer;
}

AttributeCacheStats VirtualFileSystem::attribute_cache_stats() {
  std::lock_guard lock(attribute_cache_mutex_);
  return attribute_cache_stats_;
}

void VirtualFileSystem::set_attribute_cache_mode(AttributeCacheMode mode) {
  attribute_cache_mode_.store(mode);
  // The same rule for the names a host-path device was found not to hold.
  HostPathDevice::set_missing_name_mode(mode);
}

Entry* VirtualFileSystem::ResolvePathOnDevice(const std::string_view path, bool* out_cacheable,
                                              std::string* out_mount,
                                              size_t* out_missing_folder) {
  auto global_lock = global_critical_region_.Acquire();
  if (out_missing_folder) {
    *out_missing_folder = 0;
  }

  // Resolve relative paths
  auto normalized_path(rex::string::utf8_canonicalize_guest_path(path));
  // A missing folder is kept by the text asked for, so only a path canonicalization leaves as it
  // is: its folders are then canonical too, and resolve as their text says.
  const bool canonical = normalized_path == path;

  // Resolve symlinks.
  std::string resolved_path;
  bool had_symlink = ResolveSymbolicLink(normalized_path, resolved_path);
  if (had_symlink) {
    normalized_path = resolved_path;
  }

  // Find the device.
  auto it = std::find_if(devices_.cbegin(), devices_.cend(), [&](const auto& d) {
    return rex::string::utf8_starts_with_case(normalized_path, d->mount_path());
  });
  if (it == devices_.cend()) {
    REXFS_WARN("VFS: '{}' -> [no device]", path);
    // Supress logging the error for ShaderDumpxe:\CompareBackEnds as this is
    // not an actual problem nor something we care about.
    if (path != "ShaderDumpxe:\\CompareBackEnds") {
      REXFS_ERROR("ResolvePath({}) failed - device not found", path);
    }
    return nullptr;
  }

  const auto& device = *it;
  if (out_cacheable) {
    *out_cacheable = device->query_cacheable();
  }
  if (out_mount) {
    *out_mount = device->mount_path();
  }
  auto relative_path = normalized_path.substr(device->mount_path().size());
  auto* entry = device->ResolvePath(relative_path);

  if (entry) {
    if (had_symlink) {
      REXFS_TRACE("VFS resolved '{}' via symlink '{}' on device '{}' -> '{}'", path,
                  normalized_path, device->mount_path(), entry->absolute_path());
    } else {
      REXFS_TRACE("VFS resolved '{}' on device '{}' -> '{}'", path, device->mount_path(),
                  entry->absolute_path());
    }
  } else {
    if (had_symlink) {
      REXFS_DEBUG("VFS: entry not found for '{}' (via symlink '{}') on device '{}'", path,
                  normalized_path, device->mount_path());
    } else {
      REXFS_DEBUG("VFS: entry not found for '{}' on device '{}'", path, device->mount_path());
    }
    if (out_missing_folder && canonical && device->query_cacheable() &&
        device->resolves_by_walk()) {
      *out_missing_folder = MissingFolderOf(path, normalized_path, device.get(), relative_path);
    }
  }

  return entry;
}

Entry* VirtualFileSystem::CreatePath(const std::string_view path, uint32_t attributes) {
  // Create all required directories recursively.
  auto path_parts = rex::string::utf8_split_path(path);
  if (path_parts.empty()) {
    return nullptr;
  }
  auto partial_path = std::string(path_parts[0]);
  auto partial_entry = ResolvePath(partial_path);
  if (!partial_entry) {
    return nullptr;
  }
  auto parent_entry = partial_entry;
  for (size_t i = 1; i < path_parts.size() - 1; ++i) {
    partial_path = rex::string::utf8_join_guest_paths(partial_path, path_parts[i]);
    auto child_entry = ResolvePath(partial_path);
    if (!child_entry) {
      child_entry = parent_entry->CreateEntry(path_parts[i], kFileAttributeDirectory);
    }
    if (!child_entry) {
      return nullptr;
    }
    parent_entry = child_entry;
  }
  return parent_entry->CreateEntry(path_parts[path_parts.size() - 1], attributes);
}

bool VirtualFileSystem::DeletePath(const std::string_view path) {
  auto entry = ResolvePath(path);
  if (!entry) {
    return false;
  }
  auto parent = entry->parent();
  if (!parent) {
    // Can't delete root.
    return false;
  }
  return parent->Delete(entry);
}

X_STATUS VirtualFileSystem::OpenFile(Entry* root_entry, const std::string_view path,
                                     FileDisposition creation_disposition, uint32_t desired_access,
                                     bool is_directory, bool is_non_directory, File** out_file,
                                     FileAction* out_action) {
  // TODO(gibbed): should 'is_directory' remain as a bool or should it be
  // flipped to a generic FileAttributeFlags?

  // Cleanup access.
  if (desired_access & FileAccess::kGenericRead) {
    desired_access |= FileAccess::kFileReadData;
  }
  if (desired_access & FileAccess::kGenericWrite) {
    desired_access |= FileAccess::kFileWriteData;
  }
  if (desired_access & FileAccess::kGenericAll) {
    desired_access |= FileAccess::kFileReadData | FileAccess::kFileWriteData;
  }

  const bool observed = static_cast<bool>(open_observer_);
  const auto start =
      observed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  OpenFileEvent event;
  event.path = path;
  X_STATUS status = X_STATUS_SUCCESS;
  if (!OpenFileUnlocked(root_entry, path, creation_disposition, desired_access, is_directory,
                        is_non_directory, out_file, out_action, &status, &event)) {
    status = OpenFileLocked(root_entry, path, creation_disposition, desired_access, is_directory,
                            is_non_directory, out_file, out_action);
  }
  if (observed) {
    event.status = status;
    event.elapsed_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count());
    open_observer_(event);
  }
  return status;
}

bool VirtualFileSystem::LookupForOpen(Entry* root_entry, const std::string_view path,
                                      Entry** out_parent, Entry** out_entry) {
  auto global_lock = global_critical_region_.Acquire();
  *out_parent = nullptr;
  *out_entry = nullptr;
  auto base_path = rex::string::utf8_find_base_guest_path(path);
  if (!base_path.empty()) {
    *out_parent = !root_entry ? ResolvePath(base_path) : root_entry->ResolvePath(base_path);
    if (!*out_parent) {
      return false;
    }
    auto file_name = rex::string::utf8_find_name_from_guest_path(path);
    *out_entry = (*out_parent)->GetChild(file_name);
  } else {
    *out_entry = !root_entry ? ResolvePath(path) : root_entry->GetChild(path);
  }
  return true;
}

bool VirtualFileSystem::OpenFileUnlocked(Entry* root_entry, const std::string_view path,
                                         FileDisposition creation_disposition,
                                         uint32_t desired_access, bool is_directory,
                                         bool is_non_directory, File** out_file,
                                         FileAction* out_action, X_STATUS* out_status,
                                         OpenFileEvent* event) {
  (void)is_non_directory;
  // An existing file opened as it is: nothing to create, truncate or replace.
  if (is_directory || (creation_disposition != FileDisposition::kOpen &&
                       creation_disposition != FileDisposition::kOpenIf)) {
    return false;
  }
  std::shared_ptr<EntryOpenState> pin;
  Entry* entry = nullptr;
  HostPathEntry* host_entry = nullptr;
  std::filesystem::path host_path;
  bool allow_share_delete = false;
  {
    auto global_lock = global_critical_region_.Acquire();
    Entry* parent_entry = nullptr;
    if (!LookupForOpen(root_entry, path, &parent_entry, &entry) || !entry) {
      return false;  // no parent, or a file to create: the locked open answers
    }
    host_entry = dynamic_cast<HostPathEntry*>(entry);
    if (!host_entry || (entry->attributes() & kFileAttributeDirectory)) {
      return false;
    }
    // A pending delete: refused by the locked open.
    if (entry->delete_on_close() && entry->open_files() > 0) {
      return false;
    }
    // As the locked open: a write to a read-only file or directory is opened for reading.
    const bool wants_write = desired_access & FileAccess::kFileWriteData ||
                             desired_access & FileAccess::kFileAppendData;
    if (wants_write && ((parent_entry && parent_entry->is_read_only()) || entry->is_read_only())) {
      REXFS_WARN("Attempted to open read-only file/dir for write: {}", path);
      desired_access = FileAccess::kGenericRead | FileAccess::kFileReadData;
    }
    // Counted as open from here: a close of the entry's last file, set for deletion, leaves the
    // entry and its host file in place until this open is done (it then deletes at the last close,
    // as for any open made before the delete was set).
    pin = entry->PinOpen();
    host_path = host_entry->host_path();
    allow_share_delete = host_entry->allow_share_delete();
  }

  // The host open, which the rest of the runtime no longer waits for. Its existence check is the
  // open itself: a file gone from the host fails here, and the locked open below then finds it
  // gone and drops the entry, as it always did.
  const auto host_start = std::chrono::steady_clock::now();
  if (before_unlocked_host_open_) {
    before_unlocked_host_open_(path);
  }
  auto file_handle = HostPathEntry::OpenHostFile(host_path, desired_access, allow_share_delete);
  const uint64_t host_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - host_start)
                                        .count());
  if (file_handle) {
    auto global_lock = global_critical_region_.Acquire();
    // The entry is still there (the pin's state is its own: an entry gone meanwhile, by an
    // unmount or a delete by path, left it null) and its host file was not renamed meanwhile.
    if (pin->entry == entry && host_entry->host_path() == host_path) {
      *out_status = host_entry->OpenWithHostFile(desired_access, std::move(file_handle), out_file);
      *out_action = XSUCCEEDED(*out_status) ? FileAction::kOpened : FileAction::kDoesNotExist;
      Entry::ReleaseOpen(pin);  // the new File holds the entry's count up: no delete here
      event->host_open_ns = host_ns;
      event->host_open_unlocked = true;
      return true;
    }
  }
  // The host file is closed before the pin goes: the pin's release may delete it.
  file_handle.reset();
  Entry::ReleaseOpen(pin);
  return false;
}

X_STATUS VirtualFileSystem::OpenFileLocked(Entry* root_entry, const std::string_view path,
                                           FileDisposition creation_disposition,
                                           uint32_t desired_access, bool is_directory,
                                           bool is_non_directory, File** out_file,
                                           FileAction* out_action) {
  // The whole open under the global critical region: the entry found below is a plain pointer,
  // and the last close of an entry set for deletion (File::~File) deletes it under the same
  // region. Held from the lookup until the new File counts itself open on the entry, so the
  // entry cannot go meanwhile, and a pending delete is either still pending (refused below) or
  // done (the name is free).
  auto global_lock = global_critical_region_.Acquire();

  // Lookup host device/parent path.
  // If no device or parent, fail.
  Entry* parent_entry = nullptr;
  Entry* entry = nullptr;
  if (!LookupForOpen(root_entry, path, &parent_entry, &entry)) {
    *out_action = FileAction::kDoesNotExist;
    return X_STATUS_NO_SUCH_FILE;
  }

  if (entry) {
    if (entry->attributes() & kFileAttributeDirectory && is_non_directory) {
      return X_STATUS_FILE_IS_A_DIRECTORY;
    }

    // If the cached entry does not exist on host anymore, invalidate it. (The error_code form: a
    // host that cannot be asked keeps the entry, where the throwing form left through guest code.)
    // An entry a File still holds stays (its Files point at it); a create then makes the host
    // file again under it (Truncate), an open finds none.
    if (parent_entry && entry->open_files() == 0) {
      const auto* host_path_entry = dynamic_cast<const HostPathEntry*>(parent_entry);
      if (host_path_entry) {
        const auto file_path = host_path_entry->host_path() / rex::to_path(entry->name());
        std::error_code exists_ec;
        if (!std::filesystem::exists(file_path, exists_ec) && !exists_ec && entry->Delete()) {
          entry = nullptr;
        }
      }
    }
  }

  // Set for deletion and still open: NT refuses a new open until the last handle closes and the
  // file is gone, so a file made again under the name is never the one deleted.
  if (entry && entry->delete_on_close() && entry->open_files() > 0) {
    *out_action = FileAction::kDoesNotExist;
    return X_STATUS_DELETE_PENDING;
  }

  // Check if exists (if we need it to), or that it doesn't (if it shouldn't).
  switch (creation_disposition) {
    case FileDisposition::kOpen:
    case FileDisposition::kOverwrite:
      // Must exist.
      if (!entry) {
        *out_action = FileAction::kDoesNotExist;
        return X_STATUS_NO_SUCH_FILE;
      }
      break;
    case FileDisposition::kCreate:
      // Must not exist.
      if (entry) {
        *out_action = FileAction::kExists;
        return X_STATUS_OBJECT_NAME_COLLISION;
      }
      break;
    default:
      // Either way, ok.
      break;
  }

  // Verify permissions.
  bool wants_write =
      desired_access & FileAccess::kFileWriteData || desired_access & FileAccess::kFileAppendData;
  if (wants_write &&
      ((parent_entry && parent_entry->is_read_only()) || (entry && entry->is_read_only()))) {
    // Match Xenia behavior: downgrade to read access instead of failing.
    REXFS_WARN("Attempted to open read-only file/dir for write: {}", path);
    desired_access = FileAccess::kGenericRead | FileAccess::kFileReadData;
  }

  bool created = false;
  if (!entry) {
    // Remember that we are creating this new, instead of replacing.
    created = true;
    *out_action = FileAction::kCreated;
  } else {
    // May need to delete, if it exists.
    switch (creation_disposition) {
      case FileDisposition::kCreate:
        // Shouldn't be possible to hit this.
        assert_always();
        return X_STATUS_ACCESS_DENIED;
      case FileDisposition::kSuperscede:
        if (!entry->Truncate()) {
          if (!entry->Delete()) {
            return X_STATUS_ACCESS_DENIED;
          }
          entry = nullptr;
        }
        *out_action = FileAction::kSuperseded;
        break;
      case FileDisposition::kOpen:
      case FileDisposition::kOpenIf:
        // Normal open.
        *out_action = FileAction::kOpened;
        break;
      case FileDisposition::kOverwrite:
      case FileDisposition::kOverwriteIf:
        if (!entry->Truncate()) {
          if (!entry->Delete()) {
            return X_STATUS_ACCESS_DENIED;
          }
          entry = nullptr;
        }
        *out_action = FileAction::kOverwritten;
        break;
    }
  }
  if (!entry) {
    // Create if needed (either new or as a replacement).
    entry = CreatePath(path, !is_directory ? kFileAttributeNormal : kFileAttributeDirectory);
    if (!entry) {
      return X_STATUS_ACCESS_DENIED;
    }
  }

  // Open.
  auto result = entry->Open(desired_access, out_file);
  if (XFAILED(result)) {
    *out_action = FileAction::kDoesNotExist;
  }
  return result;
}

}  // namespace rex::filesystem
