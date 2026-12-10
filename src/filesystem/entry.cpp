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

#include <algorithm>

#include <rex/filesystem.h>
#include <rex/filesystem/device.h>  // NoteContentChange
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>
#include <rex/logging.h>
#include <rex/string.h>

namespace rex::filesystem {

Entry::Entry(Device* device, Entry* parent, const std::string_view path)
    : device_(device),
      parent_(parent),
      path_(path),
      attributes_(0),
      size_(0),
      allocation_size_(0),
      create_timestamp_(0),
      access_timestamp_(0),
      write_timestamp_(0),
      open_state_(std::make_shared<EntryOpenState>()) {
  assert_not_null(device);
  absolute_path_ = rex::string::utf8_join_guest_paths(device->mount_path(), path);
  name_ = rex::string::utf8_find_name_from_guest_path(path);
  open_state_->entry = this;
}

Entry::~Entry() {
  auto global_lock = global_critical_region_.Acquire();
  open_state_->entry = nullptr;
}

void Entry::DeleteOnClose() {
  delete_on_close_ = false;  // one attempt: a file made again under this name is not deleted
  if (!parent_) {
    return;
  }
  if ((attributes_ & kFileAttributeDirectory) && !IsEmptyDirectory()) {
    // NT refuses to set a non-empty directory for deletion; it is kept here instead.
    REXFS_WARN("Delete on close: '{}' is a directory that is not empty; kept", absolute_path_);
    return;
  }
  const std::string path = absolute_path_;
  if (!parent_->Delete(this)) {  // on success `this` is gone
    REXFS_WARN("Delete on close: '{}' could not be deleted", path);
  }
}

File::File(uint32_t file_access, Entry* entry) : file_access_(file_access), entry_(entry) {
  if (entry) {
    open_state_ = entry->open_state_;
    open_state_->open_files.fetch_add(1, std::memory_order_acq_rel);
  }
}

File::~File() {
  if (!open_state_) {
    return;
  }
  // Its subclass's host handle is closed by now (members go before the base), so a host file can
  // be removed.
  Entry::ReleaseOpen(open_state_);
}

void Entry::ReleaseOpen(const std::shared_ptr<EntryOpenState>& state) {
  // The count goes down and a pending delete is carried out in one step under the global
  // critical region, which VirtualFileSystem::OpenFile holds from its lookup until its File (or
  // its pin, PinOpen) is counted: an open never sees the last handle gone with the entry still
  // there, so it never takes an entry this close is about to delete, nor reopens one set for
  // deletion (its own close would then delete what it wrote).
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();
  if (state->open_files.fetch_sub(1, std::memory_order_acq_rel) != 1) {
    return;
  }
  // The last file open on the entry.
  Entry* entry = state->entry;
  if (entry && entry->delete_on_close()) {
    entry->DeleteOnClose();
  }
}

void Entry::Dump(rex::string::StringBuffer* string_buffer, int indent) {
  for (int i = 0; i < indent; ++i) {
    string_buffer->Append(' ');
  }
  string_buffer->Append(name());
  string_buffer->Append('\n');
  for (auto& child : children_) {
    child->Dump(string_buffer, indent + 2);
  }
}

bool Entry::is_read_only() const {
  return device_->is_read_only();
}

Entry* Entry::GetChild(const std::string_view name) {
  auto global_lock = global_critical_region_.Acquire();
  // The size test is exact, not just a hint: the fold is ASCII-only, so any two
  // names it calls equal hold the same bytes per codepoint. It skips the UTF-8
  // decode for nearly every child, and a game directory can hold thousands.
  auto it = std::find_if(children_.cbegin(), children_.cend(), [&](const auto& child) {
    return child->name().size() == name.size() && rex::string::utf8_equal_case(child->name(), name);
  });
  if (it == children_.cend()) {
    return nullptr;
  }
  return (*it).get();
}

Entry* Entry::ResolvePath(const std::string_view path) {
  // Walk the path, one separator at a time.
  Entry* entry = this;
  for (auto& part : rex::string::utf8_split_path(path)) {
    entry = entry->GetChild(part);
    if (!entry) {
      // Not found.
      return nullptr;
    }
  }
  return entry;
}

Entry* Entry::IterateChildren(const rex::filesystem::WildcardEngine& engine,
                              size_t* current_index) {
  auto global_lock = global_critical_region_.Acquire();
  while (*current_index < children_.size()) {
    auto& child = children_[*current_index];
    *current_index = *current_index + 1;
    if (engine.Match(child->name())) {
      return child.get();
    }
  }
  return nullptr;
}

Entry* Entry::CreateEntry(const std::string_view name, uint32_t attributes) {
  auto global_lock = global_critical_region_.Acquire();
  if (is_read_only()) {
    return nullptr;
  }
  if (GetChild(name)) {
    // Already exists.
    return nullptr;
  }
  auto entry = CreateEntryInternal(name, attributes);
  if (!entry) {
    NoteContentChange();  // the host may hold it all the same
    return nullptr;
  }
  children_.push_back(std::move(entry));
  NoteContentChange();
  // TODO(benvanik): resort? would break iteration?
  Touch();
  return children_.back().get();
}

bool Entry::Delete(Entry* entry) {
  auto global_lock = global_critical_region_.Acquire();
  if (is_read_only()) {
    return false;
  }
  if (entry->parent() != this) {
    return false;
  }
  if (!DeleteEntryInternal(entry)) {
    NoteContentChange();  // the host may have removed part of it
    return false;
  }
  for (auto it = children_.begin(); it != children_.end(); ++it) {
    if (it->get() == entry) {
      children_.erase(it);
      break;
    }
  }
  NoteContentChange();
  Touch();
  return true;
}

bool Entry::Delete() {
  assert_not_null(parent_);
  return parent_->Delete(this);
}

X_STATUS Entry::Rename(const std::filesystem::path& file_path) {
  // Store the string so split path string_views remain valid.
  const std::string path_str = rex::path_to_utf8(file_path);
  std::vector<std::string_view> path_parts = rex::string::utf8_split_path(path_str);
  if (!path_parts.empty()) {
    // Drop root path (for example, "game:").
    path_parts.erase(path_parts.begin());
  }

  X_STATUS status = RenameEntryInternal(path_parts);
  // Even a failed host rename may have moved something.
  NoteContentChange();
  if (status != X_STATUS_SUCCESS) {
    return status;
  }

  const std::string guest_path = rex::string::utf8_join_guest_paths(path_parts);
  absolute_path_ = rex::string::utf8_join_guest_paths(device_->mount_path(), guest_path);
  path_ = guest_path;
  name_ = rex::path_to_utf8(file_path.filename());
  NoteContentChange();
  return X_STATUS_SUCCESS;
}

void Entry::Touch() {
  // TODO(benvanik): update timestamps.
}

}  // namespace rex::filesystem
