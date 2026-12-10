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

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <rex/filesystem.h>
#include <rex/filesystem/wildcard.h>
#include <rex/memory/mapped_memory.h>
#include <rex/string/buffer.h>
#include <rex/system/xtypes.h>
#include <rex/thread/mutex.h>

namespace rex::system {
class KernelState;
class XFile;
}  // namespace rex::system

namespace rex::filesystem {

class Device;
class Entry;
class File;

// Matches https://source.winehq.org/source/include/winternl.h#1591.
enum class FileAction {
  kSuperseded = 0,
  kOpened = 1,
  kCreated = 2,
  kOverwritten = 3,
  kExists = 4,
  kDoesNotExist = 5,
};

enum class FileDisposition {
  // If exist replace, else create.
  kSuperscede = 0,
  // If exist open, else error.
  kOpen = 1,
  // If exist error, else create.
  kCreate = 2,
  // If exist open, else create.
  kOpenIf = 3,
  // If exist open and overwrite, else error.
  kOverwrite = 4,
  // If exist open and overwrite, else create.
  kOverwriteIf = 5,
};

// Reuse rex::filesystem definition.
using FileAccess = rex::filesystem::FileAccess;

enum FileAttributeFlags : uint32_t {
  kFileAttributeNone = 0x0000,
  kFileAttributeReadOnly = 0x0001,
  kFileAttributeHidden = 0x0002,
  kFileAttributeSystem = 0x0004,
  kFileAttributeDirectory = 0x0010,
  kFileAttributeArchive = 0x0020,
  kFileAttributeDevice = 0x0040,
  kFileAttributeNormal = 0x0080,
  kFileAttributeTemporary = 0x0100,
  kFileAttributeCompressed = 0x0800,
  kFileAttributeEncrypted = 0x4000,
};

// The files open on an entry. Each File holds it, so a File closed after its entry is gone (its
// device unmounted under an open handle) finds `entry` null instead of reading a freed Entry.
// `entry` is cleared, and read for a delete on close, under the global critical region; a File's
// close lowers `open_files` under it too (File::~File), as VirtualFileSystem::OpenFile holds it
// until its File has raised the count. `open_files` also counts the opens in progress whose host
// part runs outside the region (Entry::PinOpen): a pending delete waits for them as for a File.
struct EntryOpenState {
  std::atomic<uint32_t> open_files{0};
  Entry* entry = nullptr;
};

class Entry {
 public:
  virtual ~Entry();

  void Dump(rex::string::StringBuffer* string_buffer, int indent);

  Device* device() const { return device_; }
  Entry* parent() const { return parent_; }
  const std::string& path() const { return path_; }
  const std::string& absolute_path() const { return absolute_path_; }
  const std::string& name() const { return name_; }
  uint32_t attributes() const { return attributes_; }
  size_t size() const { return size_; }
  size_t allocation_size() const { return allocation_size_; }
  uint64_t create_timestamp() const { return create_timestamp_; }
  uint64_t access_timestamp() const { return access_timestamp_; }
  uint64_t write_timestamp() const { return write_timestamp_; }
  bool delete_on_close() const { return delete_on_close_; }

  virtual bool SetAttributes([[maybe_unused]] uint64_t attributes) { return false; }
  virtual bool SetCreateTimestamp([[maybe_unused]] uint64_t timestamp) { return false; }
  virtual bool SetAccessTimestamp([[maybe_unused]] uint64_t timestamp) { return false; }
  virtual bool SetWriteTimestamp([[maybe_unused]] uint64_t timestamp) { return false; }
  // NT delete on close (FileDispositionInformation, FILE_DELETE_ON_CLOSE): the entry is deleted
  // when the last File open on it is destroyed (File::~File). A directory goes only if empty then.
  void SetForDeletion(bool delete_on_close) {
    auto global_lock = global_critical_region_.Acquire();
    delete_on_close_ = delete_on_close;
  }
  // Files open on this entry now (and opens in progress, PinOpen).
  uint32_t open_files() const { return open_state_->open_files.load(std::memory_order_acquire); }

  // An open whose slow host part runs outside the global critical region
  // (VirtualFileSystem::OpenFile): counted as a file open on the entry from here, so the last close
  // of a file set for deletion leaves the entry (and its host file) alone until the open is done.
  // Called under the global critical region. The state outlives the entry: `entry` turns null when
  // the entry goes (an unmount, a delete by path).
  std::shared_ptr<EntryOpenState> PinOpen() {
    open_state_->open_files.fetch_add(1, std::memory_order_acq_rel);
    return open_state_;
  }
  // The end of a PinOpen, or of a File: the count goes down, and a pending delete is carried out
  // by the last one, under the global critical region (taken here).
  static void ReleaseOpen(const std::shared_ptr<EntryOpenState>& state);

  bool is_read_only() const;

  Entry* GetChild(const std::string_view name);
  /// Walks @p path component-by-component starting from this entry.
  /// Returns this entry when @p path is empty (i.e. zero path components),
  /// nullptr if any intermediate component does not exist.
  Entry* ResolvePath(const std::string_view path);

  const std::vector<std::unique_ptr<Entry>>& children() const { return children_; }
  size_t child_count() const { return children_.size(); }
  Entry* IterateChildren(const rex::filesystem::WildcardEngine& engine, size_t* current_index);

  Entry* CreateEntry(const std::string_view name, uint32_t attributes);
  bool Delete(Entry* entry);
  bool Delete();
  // A directory with nothing in it: no child entries (and, on a host device, nothing on the host).
  virtual bool IsEmptyDirectory() const {
    return (attributes_ & kFileAttributeDirectory) && children_.empty();
  }
  virtual bool Truncate() { return false; }
  X_STATUS Rename(const std::filesystem::path& file_path);
  void Touch();

  // If successful, out_file points to a new file. When finished, call
  // file->Destroy()
  virtual X_STATUS Open(uint32_t desired_access, File** out_file) = 0;

  virtual bool can_map() const { return false; }
  virtual std::unique_ptr<memory::MappedMemory> OpenMapped(memory::MappedMemory::Mode mode,
                                                           size_t offset = 0, size_t length = 0) {
    (void)mode;
    (void)offset;
    (void)length;
    return nullptr;
  }
  virtual void update() { return; }

 protected:
  friend class File;

  Entry(Device* device, Entry* parent, const std::string_view path);

  // The last File open on this entry was destroyed with the entry set for deletion: delete it
  // (this object with it, on success). Called under the global critical region.
  void DeleteOnClose();

  virtual std::unique_ptr<Entry> CreateEntryInternal(const std::string_view name,
                                                     uint32_t attributes) {
    (void)name;
    (void)attributes;
    return nullptr;
  }
  virtual bool DeleteEntryInternal(Entry* entry) {
    (void)entry;
    return false;
  }
  virtual X_STATUS RenameEntryInternal(const std::vector<std::string_view>& path_parts) {
    (void)path_parts;
    return X_STATUS_NOT_SUPPORTED;
  }

  rex::thread::global_critical_region global_critical_region_;
  Device* device_;
  Entry* parent_;
  std::string path_;
  std::string absolute_path_;
  std::string name_;
  uint32_t attributes_;  // FileAttributeFlags
  size_t size_;
  size_t allocation_size_;
  uint64_t create_timestamp_;
  uint64_t access_timestamp_;
  uint64_t write_timestamp_;
  std::vector<std::unique_ptr<Entry>> children_;
  bool delete_on_close_ = false;
  std::shared_ptr<EntryOpenState> open_state_;
};

}  // namespace rex::filesystem
